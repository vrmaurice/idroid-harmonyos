// SPDX-License-Identifier: GPL-3.0-or-later

#include "proc.h"
#include "swap_in.h"
#include "swap_record.h"

#include "battery.h"
#include "bsd_aio.h"
#include "fileport.h"
#include "gpu.h"
#include "hostlink.h"
#include "identity.h"
#include "iokit.h"
#include "iosurface.h"
#include "torch.h"
#include "wifi.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "commpage.h"
#include "darwin.h"
#include "ipc.h"
#include "kevent.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "vm.h"

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::proc {
const char* g_guest_env[16];
bool g_guest_env_all[16];
int g_nguest_env = 0;
const char* g_panel_env = nullptr;
namespace {

namespace d = idroid::darwin;

pid_t fork_guest() {
  battery::before_fork();
  hostlink::battery_before_fork();
  hostlink::volume_before_fork();
  torch::before_fork();
  hostlink::torch_before_fork();
  wifi::before_fork();
  hostlink::wifi_before_fork();
  fileport::before_fork();
  trap::necp_before_fork();
  trap::codesign_before_fork();
  pid_t child = ::fork();
  const int saved_errno = errno;
  if (child == 0) path::fork_child();
  swapin::after_fork(child == 0);
  trap::codesign_after_fork();
  trap::necp_after_fork();
  fileport::after_fork(child == 0);
  hostlink::wifi_after_fork(child == 0);
  wifi::after_fork(child == 0);
  hostlink::torch_after_fork(child == 0);
  torch::after_fork(child == 0);
  hostlink::volume_after_fork(child == 0);
  hostlink::battery_after_fork(child == 0);
  battery::after_fork(child == 0);
  errno = saved_errno;
  return child;
}

}  // namespace

// For the swapper thread in launchd's process: a restore child (swap_in.cpp), forked as a
// spawn is.
pid_t fork_for_restore() { return fork_guest(); }


namespace {

struct Proc {
  bool used;
  bool exited;
  int32_t pid;
  int32_t ppid;
  int32_t pgid;
  int32_t sid;
  int32_t host_pid;
  int32_t host_pgid;
  int32_t task;
  int32_t status;
  int32_t suspend_count;          // > 0: held before entering guest code
  std::atomic<uint32_t> suspend_seq;
  uint32_t execs;                 // EVFILT_PROC: images entered (NOTE_EXEC)
  uint32_t forks;                 // children created (NOTE_FORK)
  char path[512];
  ExecImage image;                // the file the executable was mapped from (see proc.h)
  char comm[17];                  // the executable's name (p_comm, MAXCOMLEN), from its full path
  Cred cred;                      // inherited by spawned children
  uint32_t persona;               // kNoPersona, or the persona it was spawned into (inherited)
  int32_t asid;                   // audit session id (default 100000, inherited)
  bool task_gone;                 // its task (port space) has been destroyed
  bool sandboxed;                 // a sandbox profile was applied to it (inherited); see set_sandboxed
  uint32_t child_exited;          // nonzero when a child exited (for lock-free SIGCHLD autoreap)
  char container[512];            // sandbox data container path, if containerized
  char pending_container[512];    // issued to this pid, not inherited on fork or spawn
  uint64_t start_abstime;         // mach_absolute_time when this process started
  int64_t start_steady_ns;        // host steady_clock ns when this process started
  int64_t budget_shed_ns;         // when the process budget sent it SIGKILL (0 = not shed);
                                  // it stays live until reaped but is never picked again
  uint64_t budget_cpu_ticks;      // its host process's utime+stime when the budget last looked
  int64_t budget_busy_ns;         // when the budget last saw those ticks grow (0 = not yet)
  uint8_t dirty;                  // dirty tracking (kDirty*): see dirty_control
  int64_t clean_since_ns;         // when it was last tracked or became clean (its idle deferral)
  uint64_t tcp_rx_bytes, tcp_tx_bytes, tcp_rx_packets, tcp_tx_packets;
  uint64_t udp_rx_bytes, udp_tx_bytes, udp_rx_packets, udp_tx_packets;
  bool swap_keep;  // being swapped (swap_in.cpp): the budget never sheds it meanwhile
  bool swapped;    // swapped out (swap_in.cpp): no host process (host_pid 0), not exited; its
                   // task and ports stay, and launchd's process holds what it needs to come back
  uint64_t swap_sigs;      // host signals sent to it while swapped out, raised when it is back
  int32_t swap_mem[kSwapMem];  // swapped out: the memobj entries it maps (mem-<id>), which
  int32_t nswap_mem;           // memobj's collector counts as mapped meanwhile
  bool came_back;          // was swapped out before: up long ago, whatever start_steady_ns says
  int64_t swap_refused_ns; // when it last stayed after a swap-out request (the budget then kills)
  int64_t boot_keep_ns;    // started for SpringBoard's or backboardd's message: left alone until then
  bool boot_service;       // one of the tuning's `boot`, started before the first app opened
  bool boot_asked;         // started for a message of SpringBoard's or backboardd's
  int64_t swap_asked_ns;   // when the budget asked it to swap out and has not heard back (its
                           // budget_shed_ns is set meanwhile: room being made, not to pick again)
};

// One program the process budget has shed (by path hash), kept in the arena so every host
// process that sheds (launchd, and any guest that spawns) sees the same history. A program
// that is back soon after being shed is in demand: each return doubles how long it is left
// alone, so the budget stops killing what launchd starts again straight away.
struct BudgetShed {
  uint64_t hash;
  int64_t at_ns;
  int32_t strikes;
};
constexpr int kBudgetShedHistory = 96;

// A deferrable spawn launchd keeps asking for (by job label or path hash): since when it has
// waited for a free slot, so that waiting has an end (see ensure_proc_budget_before_spawn).
struct BudgetWait {
  uint64_t hash;
  int64_t first_ns;
  int64_t last_ns;
};
constexpr int kBudgetWaits = 48;

// The process budget's knobs, changeable while iOS runs (docs/process-swapping-plan.md, "Tuning
// the budget live"): launchd's process reads budget.conf beside ikernel.log once a second
// (reload_budget_tune) and every process reads these. Set by `devlink.py budget k=v ...`.
struct BudgetTune {
  uint32_t gen;                // bumped on every change
  int32_t wait_app_ms;         // how long a spawn may wait for a slot: an app
  int32_t wait_vip_ms;         //   a service SpringBoard, backboardd or the app waits on
  int32_t wait_demand_ms;      //   a service with messages waiting
  int32_t swap_answer_ms;      // a swap-out not done in this long: the process stays
  int32_t swap_after_s;        // a process younger than this is not swapped out
  int32_t app_vip_s;           // an app opened this long ago still counts as waited on
  int32_t served_vip_s;        // a daemon messaged by one of those this recently is left alone
  int32_t cooldown_base_ms;    // left alone this long after a first shed (doubling per strike)
  int32_t swap_core;           // 1: core daemons and background apps may swap out for an app
  char keep[640];              // never swapped out for an app (comma-separated program names)
  char spare[640];             // never shed at all, and their spawns make room as the app's do
  char boot[640];              // until the first app opens, started at the first message from anyone
  int32_t left_apps;           // apps left (not in front for app_vip_s), when an app opens:
                               // 0 kept, 1 ended (as jetsam does), 2 swapped out
  int32_t app_first;           // 1: for an app's own spawn, a spare's, or a service the app has
                               // messaged, a daemon SpringBoard or backboardd messaged is not
                               // kept for that (the app is what is waited on)
};
// What apps' main threads were found waiting on while these were killed or not let start:
// PlugInKit's pkd (extension lookups), icons, data containers, MobileGestalt (device facts,
// asked by name from xpcproxy's job label, so both names), accounts (Notes asks at launch),
// privacy (tccd: Photos asks before it shows), app installs (installcoordinationd: SpringBoard's
// main thread asks it, through AppRestrictions, at every app launch; deferred, the screen froze).
// Each is a slot no app can have: with linkd and calaccessd as well, 22 of the 29 were never shed
// and nothing opened past Settings.
const char kDefaultSpare[] =
    "pkd,iconservicesagent,containermanagerd,containermanagerd_system,MobileGestaltHelper,com.apple.mobilegestalt.xpc,"
    "accountsd,tccd,installcoordinationd,"
    // The media server: SpringBoard's main thread waits on its lock (MediaExperience) at boot.
    "audiomxd,"
    // iDroid's own daemons. idroid-installd says when the Home Screen is up (HomeReady.java)
    // and installs IPAs: shed as idle 2 s after its start, it never said it, on every boot.
    // idroid-dns is iOS's resolver here: it was shed up to 23 times a boot.
    "idroid-installd,idroid-dns";
const char kDefaultKeep[] =
    "notifyd,configd,cfprefsd,distnoted,lsd,containermanagerd,containermanagerd_system,usermanagerd,"
    "securityd,trustd,iconservicesagent,tccd,profiled,fontservicesd,pasteboardd,MobileGestaltHelper,"
    // The wallpaper and the keyboard: swapped out while an app opened, SpringBoard froze on the
    // launch animation, and apps wait on InputUI as they start.
    "PosterBoard,InputUI";
// What SpringBoard's main thread was found waiting on, one after another, before it drew the Home
// Screen (its stacks through three boots of the phone, 2026-12-22). A spawn put off is not tried
// again when SpringBoard asks, but when launchd's throttle for the job has run out (10 s for most):
// asked for by some other daemon first and put off, each stopped the boot for the rest of that.
const char kDefaultBoot[] =
    "mobileactivationd,chronod,systemstatusd,"
    "bluetoothd,biometrickitd,com.apple.biometrickitd.pearl,profiled,"
    // AppRestrictions asks these on a queue the main thread waits for (not seen as blocking).
    "installcoordinationd,manageddeviced,"
    // chronod asks it, off its main thread, before it answers SpringBoard: put off every 3 s, it had the main
    // thread stand still for 29 s.
    "accountsd,"
    // Started for SpringBoard, it was ended 3 or 4 times a boot before it had answered: Home Screen at 74 to
    // 136 s (3 boots), at 35 to 89 s with it here (4 boots).
    "liveactivitiesd";

struct Table {
  Transfers transfers;
  shm::Lock lock;
  std::atomic<uint32_t> events;  // bumped on every exec, fork and exit (EVFILT_PROC)
  void* slots[8];                // shared kernel objects other modules keep (by name below)
  int32_t next_pid;
  std::atomic<int32_t> mem_level;  // host memory pressure for every guest process (in the arena,
                                   // so forks and other processes read pid 1's live value)
  int32_t max_procs;               // soft live-process cap for 32-proc capped hosts (0 = off)
  int32_t restoring;               // under lock: restore children (swap_in.cpp), live processes too
  std::atomic<int64_t> alarm_sound_ns;  // steady ns: a program of kSoundPrograms was last asked for while mobiletimerd ran
  std::atomic<int64_t> sound_ns;       // steady ns: the audio server last wrote sound for the speaker (note_speaker_sound)
  std::atomic<int64_t> sound_from_ns;  // ... and since when, without a pause of kSoundPauseNs
  std::atomic<int64_t> first_app_ns;  // steady ns of this boot's first app spawn (0: none yet)
  std::atomic<int64_t> app_asked_ns;  // steady ns: an app that opens in front was last asked for
  std::atomic<int64_t> search_ns;     // steady ns: Search was last seen pulled down (note_search_asked)
  BudgetShed budget_shed[kBudgetShedHistory];  // under lock
  BudgetWait budget_wait[kBudgetWaits];        // under lock
  BudgetTune tune;                             // written under lock, read without
  Proc procs[kMaxProcs];  // a slot stays taken until the process is reaped
};

Table* g;
int g_self = 0;  // slot (== task) of this process

Proc& self() { return g->procs[g_self]; }

// Where iOS has the apps that are installed, its own and others', each with its extensions.
constexpr char kAppsDir[] = "/var/containers/Bundle/Application/";

// Whether the Sandbox policy lets this process make another one (XNU asks it in fork1(), for
// fork() and for posix_spawn()). The profile of apps does not. They rely on it: many call fork()
// to see whether it fails, and a child that was made all the same cannot use the frameworks of its
// parent and ends on a fault. An app whose signature asks for no sandbox may.
bool may_fork() {
  if (!strstr(self().path, kAppsDir)) return true;
  char value[16];
  return trap::entitlement(self().path, "com.apple.private.security.no-sandbox", value, sizeof value);
}

// This process's host descriptor on its executable (ExecImage::fd), at a high number the
// guest does not use (as fileports keep theirs). A fork's child inherits it with the image.
int g_image_fd = -1;
swaprec::Static s_image_fd{"image_fd", &g_image_fd, sizeof g_image_fd};

// At exec: holds the executable at guest path `gpath` open and records which file it is,
// for csops to read its signature from that file for as long as the process runs.
void hold_image(const char* gpath) {
  ExecImage img = {};
  img.host_pid = getpid();
  img.fd = -1;
  char hp[path::kMax];
  int fd = path::resolve(gpath, true, hp) == 0 ? open(hp, O_RDONLY | O_CLOEXEC) : -1;
  struct stat st;
  if (fd >= 0 && fstat(fd, &st) == 0) {
    img.dev = st.st_dev;
    img.ino = st.st_ino;
    img.size = static_cast<uint64_t>(st.st_size);
    img.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    img.fd = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  }
  if (fd >= 0) close(fd);
  if (g_image_fd >= 0) close(g_image_fd);
  g_image_fd = img.fd;
  shm::Hold h(g->lock);
  self().image = img;
}

// Under the process lock, claim the task once. The IPC slot and the process
// table entry have independent lifetimes. Destroy the task after unlocking.
int take_task(Proc& p) {
  if (p.task_gone) return -1;
  p.task_gone = true;
  return p.task;
}

// A failed fork (host == 0), or a child reaped after a failed spawn. A watcher
// or a concurrent wait4 may already have retired the task or the process.
void discard_child(int pslot, int slot, int32_t pid, pid_t host) {
  int task;
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    if (!p.used || p.pid != pid || p.host_pid != host || p.task != slot) return;
    p.exited = true;
    p.used = false;
    task = take_task(p);
  }
  if (task >= 0) ipc::task_destroy(task, pid);
}

// p_comm as XNU sets it at exec: the last component of the full path, before `path` may
// cut it off.
void set_comm(Proc& p, const char* full_path) {
  const char* base = strrchr(full_path, '/');
  snprintf(p.comm, sizeof p.comm, "%s", base ? base + 1 : full_path);
}

// An exec of a running process (not a spawned child's first image): NOTE_EXEC.
void note_exec() {
  {
    shm::Hold h(g->lock);
    self().execs++;
  }
  shm::wake_all(&g->events);
}

Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs)
    if (p.used && p.pid == pid) return &p;
  return nullptr;
}

// posix_spawn's persona attributes (_posix_spawn_persona_info: id, flags, uid, gid): the
// process enters the persona, with the ids the flags name (POSIX_SPAWN_PERSONA_UID/GID).
void adopt_persona(Proc& p, const uint32_t* info) {
  p.persona = info[0];
  if (info[1] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[2];
  if (info[1] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[3];
}

Proc* by_host_pid(int32_t hp) {
  for (auto& p : g->procs)
    if (p.used && p.host_pid == hp) return &p;
  return nullptr;
}

// Copies a NULL-terminated guest string array into the host heap.
// True when --only names this program (or is not given).
bool only_matches(const char* gpath) {
  if (!g_log_only[0]) return true;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) return true;
    p += len + (e ? 1 : 0);
  }
  return false;
}

// The strings added to a program's environment, into `out` (room for 17): the --system-env
// ones, the --guest-env ones unless --only names other programs (some daemons do not survive
// a changed environment), and the panel's, which every program gets. Returns how many.
int guest_env(const char* gpath, const char** out) {
  int n = 0;
  const bool traced = only_matches(gpath);
  for (int i = 0; i < g_nguest_env; ++i) {
    if (!g_guest_env_all[i] && !traced) continue;
    // A later one of the same name that this program gets replaces this one (ikernel.args,
    // which follows the app's options, overrides them): a guest's getenv finds the first.
    const char* eq = strchr(g_guest_env[i], '=');
    size_t len = eq ? static_cast<size_t>(eq - g_guest_env[i]) + 1 : strlen(g_guest_env[i]) + 1;
    bool replaced = false;
    for (int j = i + 1; j < g_nguest_env && !replaced; ++j)
      replaced = (g_guest_env_all[j] || traced) && strncmp(g_guest_env[i], g_guest_env[j], len) == 0;
    if (!replaced) out[n++] = g_guest_env[i];
  }
  if (g_panel_env) out[n++] = g_panel_env;
  return n;
}

// `extra`: strings appended to the copy (--guest-env, for every program's environment).
char** copy_strings(uint64_t arr, const char* const* extra = nullptr, int nextra = 0) {
  const uint64_t* v = reinterpret_cast<const uint64_t*>(arr);
  size_t n = 0;
  while (v && v[n]) ++n;
  char** r = static_cast<char**>(calloc(n + nextra + 1, sizeof(char*)));
  for (size_t i = 0; i < n; ++i) r[i] = strdup(reinterpret_cast<const char*>(v[i]));
  for (int i = 0; i < nextra; ++i) r[n + i] = strdup(extra[i]);
  return r;
}

const int kSigMap[][2] = {  // Darwin, Linux (those that differ)
    {7, 0} /*SIGEMT*/, {10, SIGBUS}, {12, SIGSYS}, {16, SIGURG}, {17, SIGSTOP}, {18, SIGTSTP},
    {19, SIGCONT}, {20, SIGCHLD}, {23, SIGIO}, {29, 0} /*SIGINFO*/, {30, SIGUSR1}, {31, SIGUSR2},
    {21, SIGTTIN}, {22, SIGTTOU}, {24, SIGXCPU}, {25, SIGXFSZ}, {26, SIGVTALRM}, {27, SIGPROF},
    {28, SIGWINCH}};

int wait_status_to_darwin(int st) {
  if (WIFSIGNALED(st)) return (st & ~0x7f) | (linux_signal_to_darwin(WTERMSIG(st)) & 0x7f);
  if (WIFSTOPPED(st)) return (linux_signal_to_darwin(WSTOPSIG(st)) << 8) | 0x7f;
  return st;
}

}  // namespace

int darwin_signal_to_linux(int sig) {
  for (auto& m : kSigMap)
    if (m[0] == sig) return m[1];
  return sig;
}

int linux_signal_to_darwin(int sig) {
  for (auto& m : kSigMap)
    if (m[1] == sig && m[1]) return m[0];
  return sig;
}

namespace {
const char* const kSlotNames[8] = {"personas", "audit"};
}

void* shared_slot(const char* name, size_t size) {
  for (int i = 0; i < 8; ++i)
    if (kSlotNames[i] && strcmp(kSlotNames[i], name) == 0) {
      // Made by the first process (before any fork), so every process has the same pointer.
      if (!g->slots[i]) g->slots[i] = shm::alloc(size);
      return g->slots[i];
    }
  return nullptr;
}

void init_first(int32_t pid) {
  g = shm::make<Table>();
  g->next_pid = pid + 1;
  g->mem_level = 80;  // until the first pressure look, as this level always answered
  shared_slot("personas", 32 * 1024);
  shared_slot("audit", 16 * 1024);
  Proc& p = g->procs[0];
  p.used = true;
  p.pid = pid;
  p.ppid = 0;
  p.pgid = pid;
  p.sid = pid;
  p.host_pid = getpid();
  p.host_pgid = static_cast<int32_t>(getpgrp());
  p.task = 0;
  p.persona = kNoPersona;
  p.asid = 100000;
  p.start_abstime = commpage::absolute_time();
  p.start_steady_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  g_self = 0;
}

char g_tune_path[512];  // budget.conf beside ikernel.log (launchd's process reads it)

void budget_tune_defaults(BudgetTune& t) {
  const uint32_t gen = t.gen;
  t = BudgetTune{};
  t.gen = gen + 1;
  t.wait_app_ms = 3000;
  t.wait_vip_ms = 600;
  t.wait_demand_ms = 300;
  t.swap_answer_ms = 2000;
  t.swap_after_s = 15;
  t.app_vip_s = 40;  // 120 kept the two apps opened before as "opening": nothing left to shed
  t.served_vip_s = 20;
  t.cooldown_base_ms = 4000;
  t.swap_core = 1;
  t.left_apps = 1;
  t.app_first = 1;
  snprintf(t.keep, sizeof t.keep, "%s", kDefaultKeep);
  snprintf(t.spare, sizeof t.spare, "%s", kDefaultSpare);
  snprintf(t.boot, sizeof t.boot, "%s", kDefaultBoot);
}

const BudgetTune& tune() { return g->tune; }

// Whether `name` is one of the comma-separated names in `list`.
bool in_name_list(const char* list, std::string_view name) {
  for (const char* at = list; *at;) {
    const char* end = strchr(at, ',');
    const size_t len = end ? static_cast<size_t>(end - at) : strlen(at);
    if (std::string_view(at, len) == name) return true;
    if (!end) break;
    at = end + 1;
  }
  return false;
}

std::string_view base_name(const char* path) {
  const std::string_view p(path ? path : "");
  return p.substr(p.rfind('/') + 1);
}

// Whether a spawn (the program's path, or for xpcproxy its job label) is one of `list`.
bool spawn_in_list(const char* list, const char* path, const char* label) {
  const char* slash = path ? strrchr(path, '/') : nullptr;
  const char* dot = label ? strrchr(label, '.') : nullptr;
  return (slash && in_name_list(list, slash + 1)) || (label && in_name_list(list, label)) ||
         (dot && in_name_list(list, dot + 1));
}

// Until the person opens the first app. The `boot` list, and the slots kept for a time only, end with
// it. What holds the screen up (ipc::blocking_at) counts afterwards too: SpringBoard's main thread
// waited 30 s for manageddeviced (AppRestrictions -> InstallCoordination), which was put off every
// 10 s, and the tap on Notes in the meantime was not even seen. But the app being opened takes the
// slot of a service like that all the same (with them kept from it, Notes got none and did not open).
bool booting() { return g->first_app_ns.load(std::memory_order_relaxed) == 0; }

bool is_boot_service(const char* path, const char* label) {
  return booting() && spawn_in_list(tune().boot, path, label);
}

void log_budget_tune(const char* why) {
  const BudgetTune& t = g->tune;
  logf("ikernel: proc-budget: tuning %s (gen %u): wait_app_ms=%d wait_vip_ms=%d wait_demand_ms=%d swap_answer_ms=%d "
       "swap_after_s=%d app_vip_s=%d served_vip_s=%d cooldown_base_ms=%d swap_core=%d left_apps=%d app_first=%d keep=%s spare=%s boot=%s",
       why, t.gen, t.wait_app_ms, t.wait_vip_ms, t.wait_demand_ms, t.swap_answer_ms, t.swap_after_s, t.app_vip_s,
       t.served_vip_s, t.cooldown_base_ms, t.swap_core, t.left_apps, t.app_first, t.keep[0] ? t.keep : "-", t.spare[0] ? t.spare : "-",
       t.boot[0] ? t.boot : "-");
}

// launchd's process, once a second: budget.conf changed (or went away) -> the knobs follow.
// Lines "key=value"; unknown keys are logged and ignored; a missing file means the defaults.
void reload_budget_tune() {
  if (!g_tune_path[0]) return;
  static int64_t last_look = 0;
  static struct timespec last_mtime = {};
  static off_t last_size = -1;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
  if (now - last_look < 1000000000LL) return;
  last_look = now;
  struct stat st;
  const bool have = stat(g_tune_path, &st) == 0;
  if (!have) {
    if (last_size < 0) return;
    last_size = -1;
    {
      shm::Hold h(g->lock);
      budget_tune_defaults(g->tune);
    }
    log_budget_tune("back to the defaults");
    return;
  }
  if (st.st_size == last_size && st.st_mtim.tv_sec == last_mtime.tv_sec && st.st_mtim.tv_nsec == last_mtime.tv_nsec)
    return;
  last_size = st.st_size;
  last_mtime = st.st_mtim;
  char buf[4096];
  int fd = open(g_tune_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  const ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n < 0) return;
  buf[n] = 0;
  BudgetTune t;
  budget_tune_defaults(t);  // what the file does not name is the default
  for (char* line = strtok(buf, "\n"); line; line = strtok(nullptr, "\n")) {
    while (*line == ' ' || *line == '\t') ++line;
    char* eq = strchr(line, '=');
    if (!*line || *line == '#' || !eq) continue;
    *eq = 0;
    const char* key = line;
    char* val = eq + 1;
    for (char* e = val + strlen(val); e > val && (e[-1] == ' ' || e[-1] == '\r'); --e) e[-1] = 0;
    struct { const char* name; int32_t* field; } ints[] = {
        {"wait_app_ms", &t.wait_app_ms},       {"wait_vip_ms", &t.wait_vip_ms},
        {"wait_demand_ms", &t.wait_demand_ms}, {"swap_answer_ms", &t.swap_answer_ms},
        {"swap_after_s", &t.swap_after_s},     {"app_vip_s", &t.app_vip_s},
        {"served_vip_s", &t.served_vip_s},     {"cooldown_base_ms", &t.cooldown_base_ms},
        {"swap_core", &t.swap_core},           {"left_apps", &t.left_apps},
        {"app_first", &t.app_first}};
    bool known = false;
    for (auto& f : ints)
      if (!strcmp(key, f.name)) {
        *f.field = std::max(0, atoi(val));
        known = true;
      }
    if (!strcmp(key, "keep")) {
      snprintf(t.keep, sizeof t.keep, "%s", strcmp(val, "-") ? val : "");
      known = true;
    }
    if (!strcmp(key, "spare")) {
      snprintf(t.spare, sizeof t.spare, "%s", strcmp(val, "-") ? val : "");
      known = true;
    }
    if (!strcmp(key, "boot")) {
      snprintf(t.boot, sizeof t.boot, "%s", strcmp(val, "-") ? val : "");
      known = true;
    }
    if (!known) logf("ikernel: proc-budget: budget.conf: unknown key %s", key);
  }
  {
    shm::Hold h(g->lock);
    t.gen = g->tune.gen + 1;
    g->tune = t;
  }
  log_budget_tune("now");
}

void set_max_procs(int n) {
  if (!g) return;
  {
    shm::Hold h(g->lock);
    budget_tune_defaults(g->tune);
  }
  {
    char link[512];
    const ssize_t len = readlink("/proc/self/fd/2", link, sizeof link - 1);
    if (len > 0) {
      link[len] = 0;
      if (char* slash = strrchr(link, '/')) {
        *slash = 0;
        snprintf(g_tune_path, sizeof g_tune_path, "%s/budget.conf", link);
      }
    }
  }
  g->max_procs = n > 0 ? n : 0;
  if (g->max_procs > 0) logf("ikernel: constrained process budget active (max_procs=%d)", g->max_procs);
  if (g->max_procs > 0) log_budget_tune(g_tune_path[0] ? "defaults, until budget.conf says otherwise" : "defaults");
}

int32_t self_pid() { return self().pid; }
Transfers& transfers() { return g->transfers; }

std::atomic<uint32_t>* events_word() { return g ? &g->events : nullptr; }

bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *execs = p->execs;
  *forks = p->forks;
  *exited = p->exited;
  *status = p->status;
  return true;
}

int task_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && !p->exited ? p->task : -1;
}

void exec_image(const char* path_in, const char* const* argv_in, const char* const* envp_in) {
  // Copy everything that may live in the old image first.
  char path_buf[1024];
  snprintf(path_buf, sizeof path_buf, "%s", path_in);
  int argc = 0, nenv = 0;
  while (argv_in && argv_in[argc]) ++argc;
  while (envp_in && envp_in[nenv]) ++nenv;
  char** argv = static_cast<char**>(calloc(argc + 1, sizeof(char*)));
  char** envp = static_cast<char**>(calloc(nenv + 1, sizeof(char*)));
  for (int i = 0; i < argc; ++i) argv[i] = strdup(argv_in[i]);
  for (int i = 0; i < nenv; ++i) envp[i] = strdup(envp_in[i]);

  snprintf(g_exe_path, 1024, "%s", path_buf);
  snprintf(self().path, sizeof self().path, "%s", path_buf);
  set_comm(self(), path_buf);
  hold_image(path_buf);
  {
    // The host thread name shows the guest program in ps/top (15 characters).
    const char* base = strrchr(path_buf, '/');
    prctl(PR_SET_NAME, base ? base + 1 : path_buf, 0, 0, 0);
    log_program(base ? base + 1 : path_buf);
  }

  ILOG(kLoad, "exec %s: fd0 %s", path_buf, fcntl(0, F_GETFD) >= 0 ? "open" : "closed");
  bsd_aio::reset();
  iosurface::reset();
  gpu::reset();
  loader::reset_and_map_shared_cache(loader::shared_cache_dir());
  boot_stage("shared cache: ready");
  commpage::install();
  loader::Image exe;
  if (int e = loader::map_executable(path_buf, &exe)) {
    logf("ikernel: cannot load %s: errno %d", path_buf, e);
    on_exit(127 << 8);
    _exit(127);
  }
  // The Sandbox policy puts a program into a sandbox as it is entered when its signature
  // names a profile, or when it is an app (those run in containers; see may_fork). "temporary-sandbox"
  // is the profile of daemons that have none of their own yet: it restricts nothing, and
  // such a process does not count as sandboxed (LaunchServices lets it map its database).
  static const char* const kProfileKeys[] = {"com.apple.private.sandbox.profile:embedded",
                                             "com.apple.private.sandbox.profile", "seatbelt-profiles"};
  bool profile = strstr(path_buf, kAppsDir) != nullptr;
  char value[128];
  for (const char* key : kProfileKeys)
    if (trap::entitlement(path_buf, key, value, sizeof value) && strcmp(value, "temporary-sandbox")) profile = true;
  if (trap::entitlement(path_buf, "com.apple.private.security.container-required", value, sizeof value)) profile = true;
  if (profile) set_sandboxed();
  probes_enable(only_matches(path_buf));
  ThreadHost* th = current_thread();
  if (!th) th = thread_prepare();
  th->host_tid = static_cast<int32_t>(gettid());
  if (th->thread_port && ipc::kobject_of(th->thread_port) == mig::Kobj::kThread) {
    ipc::kobject_destroy(th->thread_port);
    ipc::port_deallocate(th->thread_port);
  }
  th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
  th->reply_port = 0;
  // An execve's call does not return to the old image: the thread is in no call.
  th->in_call = nullptr;
  th->call_state = 0;
  th->suspend_count = 0;
  th->stopped = 0;
  guest_signals_on_exec(th);

  uint64_t lo, hi;
  uint64_t sp = loader::build_stack(exe, path_buf, argc, argv, envp, &lo, &hi, th->thread_port);
  loader::Image dyld;
  if (int e = loader::map_dylinker("/usr/lib/dyld", &dyld)) fatal("cannot load dyld: errno %d", e);

  // posix_spawn with START_SUSPENDED: hold until task_resume/pid_resume.
  while (true) {
    uint32_t seq = self().suspend_seq.load();
    if (__atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) <= 0) break;
    shm::wait(&self().suspend_seq, seq, -1);
  }

  ILOG(kLoad, "exec %s: dyld %#llx sp %#llx", path_buf, (unsigned long long)dyld.entry,
       (unsigned long long)sp);
  start_swap_drill();
  boot_stage("first program entered");
  boot_stages_done();
  threads::GuestRegs r{};
  r.pc = dyld.entry;
  r.sp = sp;
  idroid_enter_guest_regs(&r.x[0]);
}

// The host thread that ends this process, 0 while it lives. What on_exit() takes apart, the other
// threads still use until the host has ended them: a wait of theirs would return that its semaphore
// is gone, and libdispatch ends on a breakpoint of its own then, so that the log showed that crash
// in place of the process's own end, or the parent was told of a signal for an exit. On XNU none
// of them gets back to its program once exit() has begun.
static std::atomic<int> g_ending{0};

void stay_if_ending() {
  const int by = g_ending.load(std::memory_order_acquire);
  if (by == 0 || by == gettid()) return;
  while (true) pause();  // (until the host ends the process)
}

void on_exit(int status) {
  int none = 0;
  if (!g_ending.compare_exchange_strong(none, gettid(), std::memory_order_acq_rel)) stay_if_ending();
  if (!g) return;
  if (self().pid == 1 || (self().pid <= 32 && status != 0) || log_on(Log::kLoad))
    logf("ikernel: pid %d (%s) exits, status %#x", self().pid, self().path, status);
  {
    shm::Hold h(g->lock);
    self().status = status;
    self().exited = true;  // its task slot may be reused; the entry waits for the reaper
    if (Proc* parent = by_pid(self().ppid))
      __atomic_store_n(&parent->child_exited, 1, __ATOMIC_RELEASE);
  }
  shm::wake_all(&g->events);
  torch::on_process_exit();
  ipc::task_destroy(self().task, self().pid);
  shm::Hold h(g->lock);
  self().task_gone = true;
}

// Host memory pressure as the guest's memorystatus level (kern.memorystatus_level,
// memorystatus_get_level): XNU exposes available memory as a percentage of total memory
// (0..100, falling as pressure rises; the base answered a constant 80). iOS sheds processes
// itself when memory runs out, lowest priority first; ikernel has no memorystatus daemon,
// and until now the first thing to die under Android pressure was the panel app whole
// (LMK-killed, every guest process in it). So pid 1, from poll_children, watches the host's
// MemAvailable and under pressure kills restartable guest processes: on-demand extensions
// (widget and poster .appex processes, which launchd starts again when asked) below 12%,
// and non-core system daemons below 6%. Core daemons (including iDroid's own installer and
// DNS daemons), active camera capture, and foreground apps are never shed.
int32_t memorystatus_level() { return g ? g->mem_level.load() : 80; }

namespace {
constexpr uint8_t kDirtyTracked = 0x1, kDirtyIdleExit = 0x2, kDirtyIsDirty = 0x4, kDirtyLaunching = 0x8;
int64_t steady_now_ns();
}

int dirty_control_locked(int32_t pid, int flavor, uint64_t arg, int32_t* retval, char* tracked_path);

int dirty_control(int32_t pid, int flavor, uint64_t arg, int32_t* retval) {
  if (!g) return d::ESRCH_;
  char tracked[96] = {};
  int e;
  {
    shm::Hold h(g->lock);
    e = dirty_control_locked(pid, flavor, arg, retval, tracked);
  }
  if (tracked[0])
    logf("ikernel: dirty tracking: pid %d (%s)%s", pid, tracked, (arg & 0x2) ? " allows idle exit" : "");
  return e;
}

int dirty_control_locked(int32_t pid, int flavor, uint64_t arg, int32_t* retval, char* tracked_path) {
  Proc* p = nullptr;
  for (auto& e : g->procs)
    if (e.used && !e.exited && e.pid == pid) {
      p = &e;
      break;
    }
  if (!p) return d::ESRCH_;
  switch (flavor) {
    case 1: {  // PROC_DIRTYCONTROL_TRACK: PROC_DIRTY_TRACK 1, ALLOW_IDLE_EXIT 2, DEFER 4, LAUNCH_IN_PROGRESS 8
      if (!(p->dirty & kDirtyTracked)) {
        const char* b = strrchr(p->path, '/');
        snprintf(tracked_path, 96, "%s", b ? b + 1 : p->path);
      }
      uint8_t f = kDirtyTracked;
      if (arg & 0x2) f |= kDirtyIdleExit;
      if (arg & 0x8) f |= kDirtyLaunching;
      p->dirty = static_cast<uint8_t>(f | (p->dirty & kDirtyIsDirty));
      p->clean_since_ns = steady_now_ns();
      return 0;
    }
    case 2:  // PROC_DIRTYCONTROL_SET: 1 dirty, 0 clean
      if (!(p->dirty & kDirtyTracked)) return d::EINVAL_;
      if (arg) {
        p->dirty |= kDirtyIsDirty;
      } else {
        if (p->dirty & kDirtyIsDirty) p->clean_since_ns = steady_now_ns();
        p->dirty &= static_cast<uint8_t>(~kDirtyIsDirty);
      }
      return 0;
    case 3:  // PROC_DIRTYCONTROL_GET: TRACKED 1, ALLOWS_IDLE_EXIT 2, IS_DIRTY 4, LAUNCH_IS_IN_PROGRESS 8
      if (retval) *retval = p->dirty;
      return 0;
    case 4:  // PROC_DIRTYCONTROL_CLEAR: PROC_DIRTY_LAUNCH_IN_PROGRESS
      if (arg & 0x8) p->dirty &= static_cast<uint8_t>(~kDirtyLaunching);
      return 0;
    default:
      return d::EINVAL_;
  }
}

namespace {

// Read MemTotal/MemFree/MemAvailable from /proc/meminfo using raw POSIX open/read/close
// (never fopen/FILE*): Bionic's __sfp() locks global sglue_mutex which fork() does not
// synchronize, so calling fopen() from launchd risks deadlocking forked children.
void read_proc_meminfo(long* total_kb, long* free_kb, long* avail_kb,
                       bool* have_free, bool* have_avail) {
  int fd = ::open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  char buf[2048];
  ssize_t n = ::read(fd, buf, sizeof buf - 1);
  ::close(fd);
  if (n <= 0) return;
  buf[n] = '\0';
  for (const char* p = buf; *p; ) {
    const char* nl = strchr(p, '\n');
    long v = 0;
    if (total_kb && sscanf(p, "MemTotal: %ld", &v) == 1) *total_kb = v;
    else if (avail_kb && sscanf(p, "MemAvailable: %ld", &v) == 1) {
      *avail_kb = v;
      if (have_avail) *have_avail = true;
    } else if (free_kb && sscanf(p, "MemFree: %ld", &v) == 1) {
      *free_kb = v;
      if (have_free) *have_free = true;
    }
    if (!nl) break;
    p = nl + 1;
  }
}

}  // namespace

bool host_mem_available_bytes(uint64_t* out) {
  if (!out) return false;
  long avail_kb = 0, free_kb = 0;
  bool have_avail = false, have_free = false;
  read_proc_meminfo(nullptr, &free_kb, &avail_kb, &have_free, &have_avail);
  if (have_avail) {
    *out = avail_kb > 0 ? static_cast<uint64_t>(avail_kb) * 1024ull : 0;
    return true;
  }
  if (have_free) {
    *out = free_kb > 0 ? static_cast<uint64_t>(free_kb) * 1024ull : 0;
    return true;
  }
  struct sysinfo si{};
  if (sysinfo(&si) == 0) {
    *out = static_cast<uint64_t>(si.freeram) * si.mem_unit;
    return true;
  }
  return false;
}

bool is_protected_daemon(const char* path) {
  if (!path || !*path) return false;
  static constexpr std::string_view kProtectedPaths[] = {
      "/usr/libexec/idroid-installd",
      "/usr/libexec/idroid-dns",
      "/usr/libexec/cameracaptured",
  };
  const std::string_view p(path);
  for (std::string_view prot : kProtectedPaths)
    if (p == prot) return true;
  // Core system daemons matching fwprep's launchdCoreKeepLabels and macCoreDaemons sets,
  // matched by full executable basename rather than 16-byte truncated p.comm (which would
  // truncate containermanagerd, iconservicesagent, MobileFileIntegrity, etc.).
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  static constexpr std::string_view kCore[] = {
      "launchd",              "SpringBoard",         "backboardd",       "runningboardd",
      "configd",              "logd",                "tccd",             "securityd",
      "notifyd",              "distnoted",           "fseventsd",        "containermanagerd",
      "cfprefsd",             "lsd",                 "trustd",           "timed",
      "powerd",               "powerexceptionsd",    "UserEventAgent",   "mDNSResponder",
      "audiomxd",             "iconservicesagent",   "pkd",              "fontservicesd",
      "keybagd",              "usermanagerd",        "MobileFileIntegrity", "apfs_iosd",
      "syslogd",              "bluetoothd",          "wifid",            "WirelessRadioManager",
      "PerfPowerServices",    "seld",                "aonsensed",        "dhcp6d",
      "sntpd",                "ClarityBoard",        "checkerboard",     "idroid-installd",
      "idroid-dns",           "cameracaptured",
      // macOS core session, input, display, directory, and sandbox daemons.
      "WindowServer",         "hidd",                "opendirectoryd",   "diskarbitrationd",
      "logind",               "loginwindow",         "coreaudiod",       "iconservicesd",
      "launchservicesd",      "coreservicesd",       "secinitd",         "coreauthd",
      "amfid",                "pboard",              "xpcproxy",
  };
  for (std::string_view k : kCore)
    if (base == k) return true;
  return false;
}

namespace {

int64_t steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Strict minimal core set (~16 processes) that shed_for_proc_budget() never kills on
// 32-process-capped hosts. Keeps only the mandatory Home Screen / display / XPC /
// sandbox / security kernel daemons permanently pinned so there are always >=12 working
// slots below hard_cap (29) for first-boot migration (never shed) and on-demand services.
bool is_budget_core_daemon(const char* path) {
  if (!path || !*path) return true;
  const std::string_view p(path);
  if (gpu::present() && p == "/usr/libexec/cameracaptured") return true;
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  static constexpr std::string_view kCore[] = {
      "launchd",              "SpringBoard",       "backboardd",       "runningboardd",
      "configd",              "logd",              "securityd",        "notifyd",
      "distnoted",            "containermanagerd", "cfprefsd",         "lsd",
      "powerd",               "keybagd",           "usermanagerd",
      // PosterBoard: SpringBoard leaves the Apple logo only once it has the Lock Screen's
      // poster from it, so shedding it there only starts the wait over. Not amfid: ikernel
      // checks code signatures itself and never asks it, so an idle one only holds a slot.
      "PosterBoard",
  };
  for (std::string_view k : kCore)
    if (base == k) return true;
  if (identity::mac()) {
    static constexpr std::string_view kMacCore[] = {
        "WindowServer", "hidd", "opendirectoryd", "diskarbitrationd", "logind", "loginwindow",
        "coreaudiod", "iconservicesd", "launchservicesd", "coreservicesd", "secinitd", "coreauthd",
        "pboard", "mDNSResponder",
    };
    for (std::string_view k : kMacCore)
      if (base == k) return true;
  }
  return false;
}

bool is_budget_firstboot_daemon(const char* path) {
  if (!path || !*path) return false;
  const std::string_view p(path);
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  static constexpr std::string_view kBoot[] = {
      "installd",
      "MobileInstallationHelperService",
      "com.apple.MobileInstallationHelperService",  // the XPC service's own executable name
      "containermanagerd_system",
      "MobileGestaltHelper",
      "profiled",
      "com.apple.datamigrator",
  };
  for (std::string_view k : kBoot)
    if (base == k) return true;
  return false;
}

bool is_budget_deferrable_daemon(const char* path) {
  if (!path || !*path) return false;
  const std::string_view p(path);
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  if (!gpu::present() && base == "cameracaptured") return true;
  if (!identity::mac() && (base == "coreauthd" || base == "mDNSResponder")) return true;
  static constexpr std::string_view kDefer[] = {
      "bluetoothd",       "wifid",              "WirelessRadioManager", "WirelessRadioManagerd",
      "PerfPowerServices", "seld",              "aonsensed",          "powerexceptionsd",
      "locationd",        "idroid-location",    "fseventsd",          "logd_helper",
      "timed",            "sntpd",              "dhcp6d",             "syslogd",
      "apfs_iosd",        "ClarityBoard",       "checkerboard",
      "devicerecoveryassistant", "idroid-installd", "bookdatastored", "nanoregistryd",
      "nanoregistrylaunchd", "dasd",            "geod",               "biometrickitd",
      "appprotectiond",   "mediaremoted",       "liveactivitiesd",    "donotdisturbd",
      "usernotificationsd", "WiFiCloudAssetsXPCService",
      "ACCHWComponentAuthService",              "PerfPowerTelemetryClientRegistrationService",
      // Not accountsd or mobileactivationd: SpringBoard asks both, and waits for the answer,
      // before it leaves the Apple logo.
      "nsurlsessiond",    "mobileassetd",       "nehelper",
      "AudioConverterService", "diskarbitrationd", "coreservicesd",
      "localizationswitcherd",
  };
  for (std::string_view k : kDefer)
    if (base == k) return true;
  return false;
}

// Whether a spawn is of a deferrable daemon or an extension: such a spawn only takes a free
// slot and never has another process shed for it. Shedding wifid to start accountsd and then
// accountsd to start wifid again only spends the slots that SpringBoard's own services (its
// wallpaper, icons, status bar) wait for. For xpcproxy the job's label names the program
// (com.apple.mDNSResponder.reloaded, com.apple.audio.AudioConverterService): any of its
// dot-separated parts may be the program's name.
// An app the user opens (its own executable, not an extension): what the person waits for, as
// the Apple logo waits for the boot path.
// SpringBoard's own helper apps (the keyboard, widgets, wallpaper, search, Siri, calls): they
// serve the home screen and whatever app is in front, are started again at once when they end,
// and are never "left" by the person (left_apps ended them every 40 s, ten times a round).
bool is_system_ui_app(const char* what) {
  if (!what) return false;
  const char* b = strrchr(what, '/');
  b = b ? b + 1 : what;
  static const char* const kNames[] = {"InputUI", "WidgetRenderer_Default", "PosterBoard", "Spotlight",
                                       "SystemVoiceAssistant", "InCallService"};
  for (const char* n : kNames)
    if (!strcmp(b, n)) return true;
  return false;
}

// Whether the person has Search pulled down, as far as is seen here: SpringBoard asked for Spotlight as it does
// for one on screen, in the last app_vip_s, and no app has been opened since. No lock: read while shedding.
bool search_shown(int64_t now) {
  const int64_t at = g ? g->search_ns.load(std::memory_order_relaxed) : 0;
  return at && at > g->app_asked_ns.load(std::memory_order_relaxed) && now - at < tune().app_vip_s * 1000000000LL;
}

// Spotlight is asked for. Refused, SpringBoard asks again about twice a second as long as nobody needs it (3
// times in 0.4 s at most in 13 of 14 boots on the phone), and 8 to 12 times a second while Search is pulled down,
// with a blurred Home Screen and no field to type in. Also where a slot is free: started for that by chance, it
// was ended again 2 s later. Only launchd's spawns come here, one at a time (the spawn gate).
void note_search_asked() {
  constexpr int kAsks = 4;
  static int64_t asked[kAsks];
  static int next = 0;
  const int64_t now = steady_now_ns();
  const int64_t first = asked[next];  // kAsks - 1 asks after it, this is the kAsks-th
  asked[next] = now;
  next = (next + 1) % kAsks;
  if (!first || now - first > 400000000LL) return;
  if (!search_shown(now)) logf("ikernel: proc-budget: Search is pulled down: Spotlight opens as an app does");
  g->search_ns.store(now, std::memory_order_relaxed);
}

// One of SpringBoard's helpers that the tuning's `keep` does not hold (Spotlight, Siri, widgets;
// not the wallpaper or the keyboard): nothing the person waits on waits on it.
// Only once the person has opened an app this boot: during boot SpringBoard waits on them (a
// deferred WidgetRenderer_Default launch is a failed one RunningBoard does not retry, and the
// Home Screen never came up).
bool is_yielding_helper(const char* path) {
  if (!is_system_ui_app(path) || !g || g->first_app_ns.load(std::memory_order_relaxed) == 0) return false;
  const char* b = strrchr(path, '/');
  if (!strcmp(b ? b + 1 : path, "Spotlight") && search_shown(steady_now_ns())) return false;
  return !in_name_list(tune().keep, b ? b + 1 : path);
}

// For a spawn SpringBoard, backboardd or an app opening waits for (`for_boot_path`): a yielding
// helper gives its slot up although SpringBoard messages it all the time; SpringBoard, waiting on
// the spawn, reads none of its answers meanwhile. Swapped out where it can be; it cannot, mostly
// (on the phone Spotlight and WidgetRenderer refused: "maps shared memory (anonymous)", the
// render server's), and then it is ended. Its next start waits for a free slot (see
// is_deferrable_spawn), not taking one back as an app the person opens would.
bool helper_yields(bool for_boot_path, int tier, const char* path) {
  return for_boot_path && tier == 4 && is_yielding_helper(path);
}

bool is_user_app(const char* what) {
  if (!what) return false;
  const std::string_view w(what);
  if (w.find(".appex/") != std::string_view::npos || w.find(".app/") == std::string_view::npos) return false;
  return w.starts_with("/Applications/") || w.find("/Bundle/Application/") != std::string_view::npos;
}

// An app that comes to the front when it opens. ClockAngel does not: the Clock starts it with a timer,
// to show its alert, and the Clock, taken for an app left behind, was ended on screen. Nor do the hidden apps that
// draw a part of another one (StickerPickerService, the keyboard's): Search, which has it started, was ended for it.
bool opens_in_front(const char* path) {
  return is_user_app(path) && !is_system_ui_app(path) && base_name(path) != "ClockAngel" &&
         !base_name(path).ends_with("Service");
}

// What rings the Clock's timers and alarms. mobiletimerd, which launchd starts for one that is due, asks
// powerd and chronod, posts a notification and has the alert drawn (liveactivitiesd, ClockAngel) and its
// sound played (kSoundPrograms, audiomxd). Most run for nothing else, and each was ended for
// another within seconds of its start (wifid and bluetoothd, which SpringBoard waits on, take each other's
// slot in turn): the alert came 10 to 18 s late, or not at all, and without a sound.
constexpr char kAlarmPrograms[] =
    "mobiletimerd,liveactivitiesd,usernotificationsd,ClockAngel,chronod,powerd";
// What plays a ringtone through the media server: itunesstored, which ToneLibrary asks about bought ones
// first, the player, which has mediaparserd read the file, and the decoder. Each waits for the next, which
// nothing here sees as anyone waiting: mediaparserd was put off for 160 s, and a ringtone's preview, like
// the timer's alert, stayed silent.
constexpr char kSoundPrograms[] = "itunesstored,mediaplaybackd,mediaparserd,AudioConverterService";
// And what those ask in synchronous requests, held while an alarm rings only: there is no radio here, but
// audiomxd asks bluetoothd and wifid for its routes, and with them ended just then stood still for 28 s.
// mediaplaybackd reports the file it opens to PowerLog, and asks for its container and for a paired watch
// before it plays, and last mediaaccessibilityd: ended 2 s after its start, it left the timer silent.
constexpr char kAlarmAskedPrograms[] =
    "bluetoothd,wifid,accountsd,tccd,linkd,containermanagerd_system,nanoregistryd,"
    // containermanagerd_system by its job's label, whose last part does not name it: taken for something the
    // alarm does not need, it had no place for 60 s, and the player stood waiting for it.
    "com.apple.containermanagerd.system,"
    // ToneLibrary, in SpringBoard, asks AttentionAwareness before it has the player start whether someone looks
    // at the phone, which backboardd asks Face ID's daemon: refused the slots kept for the alarm, it did not run,
    // and the player, loaded within 7 s, was never told to play (9 rings; the 2 that played had it start just before).
    "biometrickitd,com.apple.biometrickitd.pearl,"
    "PerfPowerTelemetryClientRegistrationService,com.apple.accessibility.mediaaccessibilityd";
// Of those, the ones that give way to the player's once the alert is up, though SpringBoard waits for them
// too: held to the end they left its helpers no slot. launchd starts them again for the same messages. But
// audiomxd asks bluetoothd (its BluetoothAudio plug-in, a synchronous request) and waited 60 s and more for it
// when it did not run: it is started for the alarm as the player's are, and each has kRouteAnswerNs to answer.
constexpr char kAlarmRoutePrograms[] = "bluetoothd,wifid";
// launchd starts a job again 10 s after its last start at the earliest, put off or ended (fwprep has it wait
// less for the alarm's daemons, launchdConstrainedRetryLabels). Not this XPC service, whose interval is not in
// the job cache: ended 1.5 s before the time, it had the player wait until 6 s after it.
constexpr char kAlarmSlowPrograms[] = "PerfPowerTelemetryClientRegistrationService";
constexpr int64_t kLaunchdRetryNs = 10000000000LL;
// Asked for with the event and again as the alert shows, just before the player is told to start: ended in
// between to make room, it was started again 4 to 8 s after the time, and the sound came 2 to 3 s after that.
// And what linkd and the player ask for their containers: swapped out 6 s before the time, it was wanted at once.
constexpr char kAlarmReadyPrograms[] = "biometrickitd,containermanagerd_system";
// The decoder, asked for once the player has been told to start, for audiomxd as well: the last of them all.
// Put off, launchd tries this XPC service again 10 s later, and audiomxd gives up on it as late, aborts
// (_ReportRPCTimeout) and takes the player's sound with it (3 silent rings of 10 on APKs 614 to 616, each this
// way). It waits as an app does, and what the alarm asked before it, answered by then, goes for it.
constexpr char kAlarmLastPrograms[] = "AudioConverterService";
constexpr int64_t kRouteAnswerNs = 4000000000LL;
// Of the tuning's `keep`, the wallpaper and the keyboard: swapped out for the alarm, last of all. Without them
// 29 of 29 slots were held, and mediaplaybackd was put off until the ringing was over. Not usermanagerd and
// containermanagerd, which runningboardd asks before it starts any app: swapped out, usermanagerd had no
// place again for 108 s, and no app opened (3 boots of 3).
// Only until it is heard (alarm_sound_locked): SpringBoard asks for both as the alert shows, and kept out until
// the next app opened, 50 to 58 s, InputUI was given up by RunningBoard (3 timers of 4 on a phone).
constexpr char kAlarmYields[] = "PosterBoard,InputUI";
// Of kAlarmPrograms, those done once ClockAngel shows the alert.
constexpr char kAlarmDrewPrograms[] = "liveactivitiesd,usernotificationsd,chronod";
// How long they keep their slots: from the last sign of an alarm on (alarm_start_ns_locked). The sound comes
// some 23 s after the alert on the phone: with 25 s here the player was ended 36 and 48 s after the timer's
// end, the alert still up and nothing heard yet.
constexpr int64_t kAlarmHoldNs = 60000000000LL;
// Slots made free before it rings (make_alarm_room), and kept from what it does not need: the alert's
// (ClockAngel), the player's, its parser's, and linkd's, which SpringBoard asks before it has the sound
// played (put off once, the player started 10 s late).
constexpr int kAlarmRoom = 4;
constexpr int64_t kAlarmNoticeNs = 10000000000LL;  // how long before the time mobiletimerd gets its event

// The last sign of an alarm or timer that rings (steady ns; 0: none, or iOS still boots): launchd or
// UserEventAgent sent mobiletimerd a message, the event for one that is due. Within a minute of that, that
// ClockAngel started or what plays a sound was asked for tells that it still rings. Neither of these alone,
// nor what mobiletimerd is sent as it starts: that is its subscriptions coming up, and SpringBoard starts
// ClockAngel for the next alert. Each was taken for an alarm as the first app of the boot opened (8 boots of
// 8), and that app's services gave way to programs that rang nothing. Under g->lock.
int64_t alarm_start_ns_locked(const char** why = nullptr, int64_t* event_ns = nullptr) {
  if (booting()) return 0;
  constexpr int64_t kStartsUpNs = 10000000000LL;
  static std::atomic<int64_t> due{0};  // the last such event, kept while the ones above follow it
  int64_t event = due.load(std::memory_order_relaxed), angel = 0;
  bool runs = false;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited) continue;
    const std::string_view base = base_name(p.path);
    if (base == "mobiletimerd") {
      runs = true;
      const int64_t at = ipc::event_in_ns(p.pid);
      if (at - p.start_steady_ns >= kStartsUpNs) event = std::max(event, at);
    } else if (base == "ClockAngel") {
      angel = std::max(angel, p.start_steady_ns);
    }
  }
  if (!event || !runs) return 0;
  due.store(event, std::memory_order_relaxed);
  if (event_ns) *event_ns = event;
  int64_t newest = event;
  if (why) *why = "an event for mobiletimerd";
  auto follows = [&](int64_t at, const char* what) {
    if (at <= newest || at - event >= kAlarmHoldNs) return;
    newest = at;
    if (why) *why = what;
  };
  follows(angel, "ClockAngel started");
  follows(g->alarm_sound_ns.load(std::memory_order_relaxed), "a sound asked for");
  return newest;
}

// The alarm's sound, as the speaker's link sees it: heard, once it has played for 2 s (all that plays it runs
// then), and over, once it has stopped (the person has dismissed it). Only sound that began at the alarm's time
// counts, not music that played before. Under g->lock.
constexpr int64_t kSoundPauseNs = 4000000000LL;
enum class AlarmSound { kNone, kHeard, kOver };
AlarmSound alarm_sound_locked(int64_t now) {
  int64_t event = 0;
  if (!alarm_start_ns_locked(nullptr, &event) || !event) return AlarmSound::kNone;
  const int64_t from = g->sound_from_ns.load(std::memory_order_relaxed);
  const int64_t last = g->sound_ns.load(std::memory_order_relaxed);
  if (from < event + kAlarmNoticeNs - 1000000000LL || last - from < 2000000000LL) return AlarmSound::kNone;
  return now - last >= kSoundPauseNs ? AlarmSound::kOver : AlarmSound::kHeard;
}

bool alarm_rings_locked(int64_t now) {
  static std::atomic<int64_t> seen{0}, over{0};
  const char* why = "";
  const int64_t at = alarm_start_ns_locked(&why);
  // An app opened since: for 60 s of an alarm Notes had no slot for what it asks as it opens (2 boots of 3).
  int64_t opened = 0;
  for (const auto& p : g->procs)
    if (p.used && !p.exited && opens_in_front(p.path)) opened = std::max(opened, p.start_steady_ns);
  if (at && alarm_sound_locked(now) == AlarmSound::kOver) {
    if (over.exchange(at) != at) logf("ikernel: proc-budget: the alarm has rung: its programs give their slots back");
    return false;
  }
  if (at && now - at < (opened > at ? 10000000000LL : kAlarmHoldNs)) {
    if (at - seen.exchange(at) > 5000000000LL)
      logf("ikernel: proc-budget: an alarm or timer may ring (%s): its programs keep their slots", why);
    return true;
  }
  return false;
}

// Whether the alert of an alarm that rings is up: ClockAngel, started for it, has had a second to draw it.
// From then on its sound comes first. Under g->lock.
bool alarm_shown_locked(int64_t now) {
  int64_t event = 0;
  if (!alarm_rings_locked(now) || !alarm_start_ns_locked(nullptr, &event)) return false;
  for (const auto& p : g->procs)
    if (p.used && !p.exited && !p.swapped && base_name(p.path) == "ClockAngel" && p.start_steady_ns > event &&
        now - p.start_steady_ns >= 1000000000LL)
      return true;
  return false;
}

// When the app opened last started (steady ns; 0: none): the one in front. Only an app started
// before it has been left (an app ended once app_vip_s had passed was still on screen).
int64_t newest_app_start_ns() {
  int64_t newest = 0;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && opens_in_front(p.path) && p.start_steady_ns > newest)
      newest = p.start_steady_ns;
  return newest;
}

bool is_deferrable_spawn(const char* what, char* const* argv) {
  if (!what || !*what) return false;
  const std::string_view w(what);
  if (w.find(".appex/") != std::string_view::npos) return true;
  if (is_yielding_helper(what)) return true;  // ended for the boot path: it does not take its slot back
  const size_t slash = w.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? w : w.substr(slash + 1);
  if (base != "xpcproxy") return is_budget_deferrable_daemon(what);
  if (!argv || !argv[0] || !argv[1]) return false;
  const std::string_view label(argv[1]);
  size_t at = 0;
  while (at <= label.size()) {
    size_t dot = label.find('.', at);
    if (dot == std::string_view::npos) dot = label.size();
    char part[128];
    const size_t len = std::min(dot - at, sizeof part - 1);
    memcpy(part, label.data() + at, len);
    part[len] = '\0';
    if (len > 0 && is_budget_deferrable_daemon(part)) return true;
    at = dot + 1;
  }
  return false;
}

// A host process's CPU time so far (utime + stime, in clock ticks), from /proc/PID/stat, read
// with raw open/read (no stdio: see read_proc_meminfo).
bool host_cpu_ticks(pid_t host, uint64_t* out) {
  char path[48];
  snprintf(path, sizeof path, "/proc/%d/stat", static_cast<int>(host));
  int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[1024];
  ssize_t n = ::read(fd, buf, sizeof buf - 1);
  ::close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  const char* q = strrchr(buf, ')');  // the name may hold spaces and parentheses
  if (!q) return false;
  // After ") ": state (field 3) ... utime (field 14), stime (field 15).
  unsigned long long utime = 0, stime = 0;
  if (sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2)
    return false;
  *out = utime + stime;
  return true;
}

// The processes the person waits on: SpringBoard and backboardd (the Apple logo, the Home
// Screen), an app opened in the last 2 minutes (its scene must be up within RunningBoard's
// 20 s, and its first screen needs its services), and what rings the Clock's alarms. What they
// ask for comes first in the process budget (see ensure_proc_budget_before_spawn), and a daemon
// answering them is not shed.
int boot_path_pids(int32_t* out, int cap, int* nsystem = nullptr) {
  // SpringBoard and backboardd first, then the apps opened most recently: iOS's own helper apps
  // (InputUI, PosterBoard, WidgetRenderer, Spotlight) start again and again, and taken in slot
  // order they filled the list and left out the app just opened (Calendar, ended as a left
  // app 2 s after it started).
  const int64_t kAppOpeningNs = tune().app_vip_s * 1000000000LL;
  const int64_t now = steady_now_ns();
  int n = 0;
  struct App { int32_t pid; int64_t start; } apps[kMaxProcs];
  int napps = 0;
  // The app in front, however long ago it opened: the person waits on it all the same (the Clock's list
  // of sounds waited 60 s for itunesstored).
  const int64_t front = newest_app_start_ns();
  {
    shm::Hold h(g->lock);
    const bool rings = alarm_rings_locked(now);
    // kbd runs once a keyboard has been asked for.
    bool keyboard = false;
    for (const auto& p : g->procs) keyboard = keyboard || (p.used && !p.exited && base_name(p.path) == "kbd");
    for (const auto& p : g->procs) {
      if (!p.used || p.exited) continue;
      const char* b = strrchr(p.path, '/');
      b = b ? b + 1 : p.path;
      if (!strcmp(b, "SpringBoard") || !strcmp(b, "backboardd")) {
        if (n < cap) out[n++] = p.pid;
      } else if (!booting() && (!strcmp(b, "mobiletimerd") || (rings && in_name_list(kSoundPrograms, b)))) {
        // The Clock's timers and alarms: to ring one it asks powerd, chronod and liveactivitiesd in turn.
        // powerd, swapped out, came back after 49 s, and the timer had not rung. While one rings, what plays
        // its sound too: mediaplaybackd's request to containermanagerd_system lay for a minute.
        apps[napps++] = {p.pid, now};
      } else if (!booting() && !strcmp(b, "Spotlight") && search_shown(now)) {
        apps[napps++] = {p.pid, p.start_steady_ns};  // what is asked for to search with
      } else if (!booting() && keyboard && (!strcmp(b, "InputUI") || !strcmp(b, "kbd"))) {
        // The app's main thread waits for them as its keyboard comes up, and is not seen to: both stood 45 s
        // behind containermanagerd_system, swapped out as they asked it, and the app behind them.
        apps[napps++] = {p.pid, p.start_steady_ns};
      } else if (is_user_app(p.path) && !is_system_ui_app(p.path) && p.start_steady_ns > 0 &&
                 (now - p.start_steady_ns < kAppOpeningNs || p.start_steady_ns == front)) {
        // SpringBoard's own helpers are no app the person opened, though they start again all
        // the time: counted here, they were never shed and their requests (Siri's and Spotlight's
        // to assistantd) were the boot path's, so SpringBoard, frozen on an app tap waiting for
        // manageddeviced (AppRestrictions -> InstallCoordination), found nothing to make room.
        apps[napps++] = {p.pid, p.start_steady_ns};
      }
    }
  }
  if (nsystem) *nsystem = n;  // SpringBoard and backboardd come first; the apps follow
  std::sort(apps, apps + napps, [](const App& x, const App& y) { return x.start > y.start; });
  for (int i = 0; i < napps && n < cap; ++i) out[n++] = apps[i].pid;
  ipc::set_vip_pids(out, n);
  return n;
}

std::atomic<bool> g_in_budget_shed{false};
std::atomic<bool> g_spawn_gate{false};

// A swap-out the budget asked for and never heard back about (2 s): the process stays, and is
// treated as one that refused (killed rather than asked again for a while). Under g->lock.
void expire_swap_asks_locked(int64_t now) {
  const int64_t kSwapAnswerNs = tune().swap_answer_ms * 1000000LL;
  for (auto& p : g->procs) {
    if (!p.used || !p.swap_asked_ns || now - p.swap_asked_ns < kSwapAnswerNs) continue;
    p.swap_asked_ns = 0;
    if (p.swapped || p.exited) continue;
    p.swap_refused_ns = now;
    p.budget_shed_ns = 0;
  }
}

int count_live_procs(int* shedding = nullptr) {
  int live = 0, dying = 0;
  shm::Hold h(g->lock);
  expire_swap_asks_locked(steady_now_ns());
  live += g->restoring;  // host processes with no slot of their own, counted by the host's cap
  for (const auto& p : g->procs)
    if (p.used && !p.exited && !p.swapped) {
      ++live;
      if (p.budget_shed_ns != 0) ++dying;
    }
  if (shedding) *shedding = dying;
  return live;
}

// Sheds idle non-core daemons and on-demand extensions when live guest processes exceed
// target_live (active only when --max-procs N is set, 0 on standard Android).
//
// A shed daemon that something still uses is started again by launchd straight away, so
// shedding it again the moment its grace runs out turns the budget into a kill-and-respawn
// loop: hundreds of SIGKILLs a minute and a boot that never settles. Three things keep that
// from happening:
// - a process already sent SIGKILL (it stays live until its parent reaps it) is neither
//   picked again nor counted as still to be shed, so one slot is never paid for twice;
// - a program back within a minute of its last cooldown ending is in demand, and each such
//   return doubles how long it is left alone (4 s, 8 s, ... up to 128 s), so what is used
//   stays and what is not makes the room;
// - an urgent shed (a spawn at the hard cap) still leaves a process 2 s to start, so nothing
//   is killed before it answers what it was started for.
// Only deferrable daemons and extensions (tiers 0 and 1) are shed just to keep headroom
// below the soft cap; the others (tier 2) only to make room for a spawn at the hard cap, and
// there the deferrable ones give their slot up after the base cooldown, whatever their
// strikes, since a spawn launchd is waiting on matters more than wifid or accountsd.
// First-boot daemons are shed only once all of them have stopped using CPU for 45 s.
// When nothing can be shed the spawn is deferred (EAGAIN) and launchd tries it again later.
// `for_boot_path`: the spawn is one SpringBoard or backboardd waits for, which may take the slot
// of any process not serving them, busy or not (past its grace).
// The swapper thread makes room for a swap-in by killing only: a swap-out needs that very
// thread to take the handover.
thread_local bool t_no_swap_shed = false;
thread_local bool t_app_spawn = false;  // shedding for an app's own spawn (app_first)
thread_local bool t_own_app_spawn = false;  // the app itself, not yet started: every app running is left
// SpringBoard or backboardd has waited long for this spawn: the tuning's `spare` gives way too.
// On the phone (2026-12-21) the 29 slots were all spare, core or busy while SpringBoard's main
// thread waited on audiomxd, bluetoothd and mobileactivationd in turn, 80-140 s each.
thread_local bool t_boot_starved = false;
// Shedding for a spawn that holds the person up right now (ipc::blocking_at).
thread_local bool t_blocking = false;
// A spawn (or swap-in) of what draws an alarm's alert (kAlarmPrograms): its sound gives way.
thread_local bool t_alert_spawn = false;
// A spawn (or swap-in) that a ringing alarm waits for: kAlarmYields give way as well.
thread_local bool t_ring_spawn = false;
// One of kAlarmLastPrograms, for a ringing alarm.
thread_local bool t_last_spawn = false;
// Shedding for one of SpringBoard's helpers (PosterBoard, InputUI) that was refused before in this
// boot. RunningBoard asks a few times in 10 s and then never again: without PosterBoard the icon
// service waits for it for good, and SpringBoard's main thread for the icon service, at the first app
// whose icon it has not drawn yet (on the phone, 4 boots of 5 without it, none of 4 with it).
thread_local bool t_helper_again = false;
constexpr int64_t kSwapRefusedNs = 300000000000LL;  // a process that stayed is killed for 5 min
// SpringBoard asks it at each app launch (AppRestrictions). Ended, it was started again at once or, more often
// than not, put off for launchd's 10 s, in which no app opened: swapped out only.
//
// And the keyboard's service. InputUI, which draws the keyboard, asks it, and the app's main thread waits for
// InputUI: with no slot for it a tap on Settings' search field froze Settings for good (6 taps of 6 on a phone),
// and so did its end 10 s after a tap that had worked, once Settings was in front again.
constexpr char kLaunchPrograms[] = "manageddeviced,kbd";
// SpringBoard, the apps and each other ask these all the time: ended 23 times a boot, mostly for one another, each
// was asked for again within 9 s, and SpringBoard stood waiting for it. No swap-out helps, a timer of theirs is
// always due within seconds. Once the first app has opened they are the last to go, and only where `spare` gives
// way too: for what holds the screen up or an app being opened. (Never, on APKs 622 to 624: 5 app launches were
// refused, and a swap-in that held the screen up found no place for 5 s.) A ringing alarm has its own rules
// (kAlarmRoutePrograms).
constexpr char kResidentPrograms[] = "bluetoothd,wifid";
// backboardd reports to PowerLog as it draws, in a synchronous request, and not on its main thread, the only one
// ipc::serves_blocking goes by. Swapped out and wanted back, PowerLog's service had no place for 20 to 131 s in
// most boots (APKs 621 to 628), and for as long the screen could stand still: no app opened at all in one.
constexpr char kScreenPrograms[] = "PerfPowerTelemetryClientRegistrationService";

// The budget's first choice: a child of launchd swaps out instead of dying (swap_in.cpp). The
// process decides whether it can. Nothing waits for it here: whoever shed it waits for the slot
// (count_live_procs) if it needs one, and launchd's spawns never wait long (see
// ensure_proc_budget_before_spawn). Until it is out (swap_mark_out) or stays
// (swap_note_refused, or no answer in kSwapAnswerNs) it counts as being shed.
bool try_swap_out(int slot, int32_t pid, int32_t host) {
  if (t_no_swap_shed || !swapin::available()) return false;
  const int64_t now = steady_now_ns();
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[slot];
    if (!p.used || p.pid != pid || p.host_pid != host || p.ppid != 1) return false;
    // kAlarmYields stay for a moment's reason (a timer about to fire, a message just come) and are never
    // killed: asked once per alarm, one or both kept their slots all through it (its sound 18 s late, or none).
    const int64_t refused_for = t_ring_spawn && in_name_list(kAlarmYields, base_name(p.path)) ? 1500000000LL
                                : in_name_list(kLaunchPrograms, base_name(p.path))            ? 5000000000LL
                                                                                              : kSwapRefusedNs;
    if (p.swap_refused_ns && now - p.swap_refused_ns < refused_for) return false;
    // Still starting up: it would be wanted back at once (killed, launchd starts it on demand). Not one that
    // was swapped out before, whose age counts from its return: 15 a boot were killed for it, seconds after
    // someone had wanted them back.
    if (!p.came_back && p.start_steady_ns > 0 && now - p.start_steady_ns < tune().swap_after_s * 1000000000LL) return false;
    p.swap_refused_ns = 0;
  }
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[slot];
    if (!p.used || p.pid != pid) return false;
    p.swap_asked_ns = now;
  }
  if (::kill(host, kSwapOutSignal) != 0) {
    shm::Hold h(g->lock);
    Proc& p = g->procs[slot];
    if (p.used && p.pid == pid) p.swap_asked_ns = 0;
    return false;
  }
  return true;
}

// for_app: the person waits (an app opening, or a service SpringBoard, backboardd or that app
// waits on): only what they wait on, what is still starting and the core daemons are spared,
// and a daemon in its cooldown may still be swapped out (no restart to pay for), not killed.
int shed_for_proc_budget(int target_live, bool urgent, bool force = false, bool for_boot_path = false,
                         bool for_app = false) {
  if (!g || g->max_procs <= 0) return 0;
  const int64_t now = steady_now_ns();
  if (!urgent) {
    static std::atomic<int64_t> last_ns{0};
    int64_t last = last_ns.load();
    if (now - last < 500000000LL) return 0;
    if (!last_ns.compare_exchange_strong(last, now)) return 0;
  }
  // Serialize within this host process using a lock-free atomic flag (reset after fork) so
  // concurrent launchd threads do not shed at once; across processes, budget_shed_ns (in
  // the arena, set under the lock) keeps two shedders from taking the same victim.
  if (g_in_budget_shed.exchange(true, std::memory_order_acquire)) return 0;
  struct Release {
    std::atomic<bool>& flag;
    ~Release() { flag.store(false, std::memory_order_release); }
  } release{g_in_budget_shed};

  struct Victim {
    int slot;
    int32_t pid;
    int32_t host;
    int tier;
    int64_t start_ns;
    int64_t busy_ns;  // first-boot daemons: when it last used CPU
    int64_t boot_keep_ns;  // Proc's
    bool boot_service, boot_asked;
    bool last;  // still owes SpringBoard an answer: goes only when no other can (t_helper_again)
    bool resident;  // one of kResidentPrograms: goes after all others (last)
    bool held;  // kept for a ringing alarm: goes after all others (last), and only once it has answered
    bool route;  // one of kAlarmRoutePrograms, for the alarm's sound: goes although it serves SpringBoard
    char path[256];
  };
  static thread_local Victim victims[kMaxProcs];
  // Why nothing could be shed for a spawn someone waits for (logged now and then): the
  // candidates each reason kept.
  char why_waited[160] = {}, why_serves[160] = {}, why_asked[160] = {}, why_grace[160] = {}, why_cool[160] = {}, why_boot[160] = {};
  auto note = [](char* list, const char* path) {
    const char* b = strrchr(path, '/');
    b = b ? b + 1 : path;
    const size_t len = strlen(list);
    if (len + strlen(b) + 2 < 160) snprintf(list + len, 160 - len, "%s%s", len ? "," : "", b);
  };
  const pid_t my_host = getpid();
  int live = 0;
  int shedding = 0;
  int n = 0;
  // Opening an app: idle core daemons and background apps may be swapped out too (tier 4: never
  // killed), all but those the person waits on and those everything waits on.
  int32_t spared[12];
  const int nspared = for_app ? boot_path_pids(spared, 12) : 0;
  // What every app calls while it opens (preferences, notifications, Launch Services, its data
  // container, configuration, icons, privacy checks, managed configuration): swapped out for an
  // app, each was wanted back by that very app seconds later and its launch waited for the
  // restore (on the phone: lsd 10 times, cfprefsd, distnoted, containermanagerd 8 in one run).
  // The list is the tuning's `keep` (kDefaultKeep); swap_core=0 turns tier 4 off.
  bool heard = false;
  if (t_ring_spawn) {
    shm::Hold h(g->lock);
    heard = alarm_sound_locked(now) != AlarmSound::kNone;
  }
  auto swappable = [&](const Proc& p, std::string_view base) {
    if (!for_app || !tune().swap_core || base == "launchd" || base == "runningboardd" || base == "logd" ||
        base == "xpcproxy")
      return false;
    if (in_name_list(tune().keep, base) && !(t_ring_spawn && !heard && in_name_list(kAlarmYields, base))) return false;
    for (int i = 0; i < nspared; ++i)
      if (spared[i] == p.pid) return false;
    return true;
  };
  // The app in front (opened last) is never shed or swapped out, but for the spawn of the app
  // the person opens next: swapped out as it was being left, SpringBoard froze switching apps.
  const int64_t front_start = t_own_app_spawn ? 0 : newest_app_start_ns();
  {
    shm::Hold h(g->lock);
    int64_t alarm_event_ns = 0;
    const int64_t alarm_ns = t_own_app_spawn ? 0 : alarm_start_ns_locked(nullptr, &alarm_event_ns);
    const bool rings = alarm_rings_locked(now);
    const bool shown = rings && alarm_shown_locked(now);
    for (int k = 0; k < kMaxProcs; ++k) {
      const Proc& p = g->procs[k];
      if (!p.used || p.exited || p.swapped) continue;  // a swapped-out process has no host process
      ++live;
      if (p.budget_shed_ns != 0) {
        ++shedding;
        continue;
      }
      if (p.host_pid <= 0 || p.pid == 1 || p.host_pid == my_host || p.swap_keep) continue;
      const std::string_view gp(p.path);
      if (gp.empty()) continue;
      int tier = -1;
      const size_t slash = gp.rfind('/');
      const std::string_view base = slash == std::string_view::npos ? gp : gp.substr(slash + 1);
      // Never shed (the tuning's `spare`), but for a boot that is stuck. iDroid's installer not even
      // then: it says when the Home Screen is up, and without it the boot animation stays over it.
      // Once it has said so it only waits for an IPA to install: a ringing alarm may have its slot.
      if (in_name_list(tune().spare, base) && (!t_boot_starved || (booting() && base == "idroid-installd")) &&
          !(t_ring_spawn && !booting() && base == "idroid-installd"))
        continue;
      const bool resident = !booting() && !rings && in_name_list(kResidentPrograms, base);
      if (resident && !t_boot_starved) continue;
      if (front_start && p.start_steady_ns == front_start && is_user_app(p.path) && !is_system_ui_app(p.path))
        continue;  // the app in front
      // What the alarm has asked already, and chronod: the last to go, for something else it waits for.
      // Held to the end, they and the rest were all 29, and containermanagerd_system, which the player
      // stood waiting for, had no place while the timer rang.
      // Started before the time, for the player to come.
      if (rings && !t_last_spawn && p.start_steady_ns < alarm_event_ns + kAlarmNoticeNs &&
          ((in_name_list(kAlarmSlowPrograms, base) && now - p.start_steady_ns < kLaunchdRetryNs) ||
           (in_name_list(kAlarmReadyPrograms, base) && now - alarm_event_ns < 2 * kAlarmNoticeNs)))
        continue;
      const bool route = shown && in_name_list(kAlarmRoutePrograms, base);
      if (route && t_ring_spawn && now - p.start_steady_ns < kRouteAnswerNs) continue;
      const bool asked = !route && in_name_list(kAlarmAskedPrograms, base);
      // And once the alert is up, what had it drawn: with these held on, the player had no place for 11 s.
      const bool drew = base == "chronod" || (shown && in_name_list(kAlarmDrewPrograms, base));
      const bool held = rings && t_ring_spawn && !t_alert_spawn && (asked || drew);
      // One just started has not answered the player yet: for bluetoothd too.
      if (held && asked && shown && !t_last_spawn && now - p.start_steady_ns < kRouteAnswerNs) continue;
      // ClockAngel, started for this alert, for 2 minutes: ended after 47 s, it was just starting again as its X
      // was tapped, and the alert stayed. Not once an app has opened since, nor one left from before
      // (make_alarm_room).
      if (!held && alarm_ns && in_name_list(kAlarmPrograms, base) &&
          (base == "ClockAngel" ? p.start_steady_ns > alarm_event_ns && p.start_steady_ns > front_start &&
                                      now - p.start_steady_ns < 120000000000LL
                                : rings))
        continue;
      // The alert before its sound: held from what draws it as well, these left it no slot, and
      // liveactivitiesd, without which mobiletimerd starts no timer, was put off for two minutes.
      if (rings && !t_alert_spawn && !held && (in_name_list(kSoundPrograms, base) || asked)) continue;
      // The media server cannot be swapped out (it has the host's audio link), and what it was ended for,
      // though `spare`, was mostly wifid or bluetoothd: no sound until it was back, and every client's
      // player gone.
      if (!booting() && !t_own_app_spawn &&
          (base == "audiomxd" ||
           (!t_alert_spawn && now - p.start_steady_ns < 25000000000LL && in_name_list(kSoundPrograms, base))))
        continue;
      // XNU's idle deferral: a daemon just started, or just clean again, is not idle yet (it is
      // clean until its first request makes it dirty), so jetsam leaves it 10 s.
      constexpr int64_t kIdleDeferralNs = 10000000000LL;
      const bool clean = (p.dirty & (kDirtyTracked | kDirtyIdleExit | kDirtyIsDirty | kDirtyLaunching)) ==
                             (kDirtyTracked | kDirtyIdleExit) &&
                         p.clean_since_ns > 0 && now - p.clean_since_ns >= kIdleDeferralNs &&
                         p.start_steady_ns > 0 && now - p.start_steady_ns >= kIdleDeferralNs;
      if (clean && !is_budget_core_daemon(p.path)) {
        // Tracked, allows idle exit, clean and launched: it holds no transaction, which is what
        // XNU's jetsam takes first, and launchd starts it again when it is asked for.
        tier = 0;
      } else if (base == "xpcproxy") {
        // Protect fresh in-flight xpcproxy spawns for 20 s; reclaim only if stalled.
        const int64_t age_ns = p.start_steady_ns > 0 ? (now - p.start_steady_ns) : 0;
        if (age_ns < 20000000000LL) continue;
        tier = 0;
      } else if (gp.find(".appex/") != std::string_view::npos) {
        tier = 0;
      } else if (is_budget_deferrable_daemon(p.path)) {
        tier = 1;
      } else if (is_budget_firstboot_daemon(p.path)) {
        // First-boot migration/registration daemons (datamigrator, installd, ...) are the
        // path past the Apple logo: a fresh Data volume takes minutes to migrate, and each
        // kill starts the work over. They are shed only once all of them have been idle
        // (no CPU) for a while: decided below, from their CPU time.
        tier = 3;
      } else if (!is_budget_core_daemon(p.path) && gp.find(".app/") == std::string_view::npos) {
        tier = 2;
      } else if (swappable(p, base)) {
        tier = 4;
      } else {
        continue;
      }
      victims[n].slot = k;
      victims[n].pid = p.pid;
      victims[n].host = p.host_pid;
      victims[n].tier = tier;
      victims[n].start_ns = p.start_steady_ns;
      victims[n].busy_ns = 0;
      victims[n].boot_keep_ns = p.boot_keep_ns;
      victims[n].boot_service = p.boot_service;
      victims[n].boot_asked = p.boot_asked;
      victims[n].last = victims[n].held = held;
      victims[n].resident = resident;
      victims[n].route = route && t_ring_spawn && !t_alert_spawn;
      snprintf(victims[n].path, sizeof victims[n].path, "%s", p.path);
      ++n;
    }
  }
  const int need = live - shedding - target_live;
  if (need <= 0 || n == 0) return 0;
  // For the app's own spawn it is the newest, not yet in the table: every app running was left.
  const int64_t newest_app = !for_app ? 0 : t_own_app_spawn ? INT64_MAX : newest_app_start_ns();

  // A process with messages waiting for it (queued in the last 30 s) is answering someone, or
  // about to: one that launchd has just started for a client, whose messages came along with
  // the service ports, among them. Shedding it gives that client nothing but a longer wait,
  // and launchd would start it again for the same messages (two daemons a client each waits
  // for took each other's slot in turn that way). But only while it reads them: one whose
  // oldest message has waited 15 s unread is stuck, most often on a service that has no slot
  // because it holds one (wifid waiting on a daemon that cannot start), so its slot goes. Its
  // messages go back to launchd with its ports (MACH_NOTIFY_PORT_DESTROYED), which starts it
  // again for them later. A stalled xpcproxy is no one's answer.
  {
    constexpr int64_t kWaitingNs = 30000000000LL;
    constexpr int64_t kStuckNs = 15000000000LL;
    int32_t vip[12];
    const int nvip = boot_path_pids(vip, 12);
    int kept = 0;
    // A daemon just started for a client has no messages of its own yet: launchd holds its ports
    // until it checks in, seconds later on a busy phone. It was shed as idle at 2 s, before it
    // had answered, then started again for the same messages: bluetoothd 10 times a boot. A spawn
    // that holds the person up takes the slot all the same, but not from another such service.
    // One of the `boot` services SpringBoard has asked, for as long as it has not sent it anything
    // back (60 s at most): its queue may wait for an answer that no thread of it sleeps for.
    auto owes_answer = [&](const Victim& v) {
      return v.boot_service && now - v.start_ns < 60000000000LL && (v.boot_asked || ipc::vip_in_ns(v.pid) > 0) &&
             ipc::vip_out_ns(v.pid) == 0;
    };
    for (int i = 0; i < n; ++i) {
      const bool boot_keeps = booting() && (owes_answer(victims[i]) ||
                                            (now < victims[i].boot_keep_ns && (!t_blocking || victims[i].boot_service)));
      // For the app's own spawn first of what is not idle: ended, they are back on their own.
      victims[i].last = boot_keeps || victims[i].held || (victims[i].resident && !t_own_app_spawn);
      if ((!t_own_app_spawn && !victims[i].route && ipc::serves_blocking(victims[i].pid)) ||
          (boot_keeps && !t_helper_again)) {
        note(boot_keeps ? why_waited : why_serves, victims[i].path);
        continue;
      }
      const std::string_view vp(victims[i].path);
      const bool proxy = vp.size() >= 8 && vp.substr(vp.size() - 8) == "xpcproxy";
      int64_t oldest = 0;
      int from_vip = 0;
      const int recent = proxy ? 0 : ipc::waiting_for(victims[i].pid, now - kWaitingNs, &oldest, vip, nvip, &from_vip);
      const bool appex = vp.find(".appex/") != std::string_view::npos;
      // Someone types: the keyboard goes for the next app only.
      if (!t_own_app_spawn && base_name(victims[i].path) == "kbd" &&
          now - ipc::vip_in_ns(victims[i].pid) < tune().served_vip_s * 1000000000LL) {
        note(why_asked, victims[i].path);
        continue;
      }
      // One held for the alarm goes only once it has answered: nothing sent to it for 2 s. What it left
      // unread longer than that it is not about to answer.
      if (victims[i].held && !t_last_spawn && now - ipc::vip_in_ns(victims[i].pid) < 2000000000LL) {
        note(why_asked, victims[i].path);
        continue;
      }
      // Serving SpringBoard or backboardd: kept, always. Otherwise a process reading its
      // messages is kept too, except from a spawn the boot path waits for, and an extension
      // never is (widgets are not what the Apple logo waits on).
      const bool draining = recent > 0 && !(oldest > 0 && now - oldest >= kStuckNs);
      // An app the person has left: SpringBoard messages it all the time, which would keep it
      // forever. When another app opens it gives its slot up (the tuning's left_apps).
      const bool left = for_app && tune().left_apps && victims[i].tier == 4 && is_user_app(victims[i].path) &&
                        !is_system_ui_app(victims[i].path) && victims[i].start_ns < newest_app;
      const bool vip_keeps = from_vip > 0 && !(t_app_spawn && tune().app_first) &&
                             !helper_yields(for_boot_path, victims[i].tier, victims[i].path);
      if (!left && (vip_keeps || (draining && !for_boot_path && !appex && !for_app))) {
        note(why_waited, victims[i].path);
        continue;
      }
      victims[kept++] = victims[i];
    }
    n = kept;
  }

  // The first-boot daemons work together (datamigrator waits on installd, which waits on its
  // helper), so they are judged as one: while any of them has used CPU in the last 45 s none
  // is shed; once all have been idle that long, migration is over and their slots are as
  // free as a deferrable daemon's (after a boot that migrated nothing they sit idle from the
  // start, holding six of the few slots SpringBoard has).
  constexpr int64_t kFirstbootIdleNs = 45000000000LL;
  int64_t firstboot_busy_ns = 0;
  bool any_firstboot = false;
  for (int i = 0; i < n; ++i) {
    if (victims[i].tier != 3) continue;
    any_firstboot = true;
    uint64_t ticks = 0;
    const bool have = host_cpu_ticks(victims[i].host, &ticks);
    shm::Hold h(g->lock);
    Proc& p = g->procs[victims[i].slot];
    if (!p.used || p.exited || p.pid != victims[i].pid || p.host_pid != victims[i].host) continue;
    if (!have || ticks != p.budget_cpu_ticks || p.budget_busy_ns == 0) {
      p.budget_cpu_ticks = ticks;
      p.budget_busy_ns = now;  // first look, or it ran since the last one
    }
    firstboot_busy_ns = std::max(firstboot_busy_ns, p.budget_busy_ns);
    victims[i].busy_ns = p.budget_busy_ns;
  }
  if (any_firstboot) {
    const bool idle = now - firstboot_busy_ns >= kFirstbootIdleNs;
    // For a spawn someone waits for (force), one that has itself used no CPU for 30 s and has
    // no messages waiting (above) is doing nothing: its slot serves the waiting client better.
    // 5 s for a spawn that holds the person up.
    const int64_t kFirstbootOwnIdleNs = (t_blocking ? 5 : 30) * 1000000000LL;
    int kept = 0;
    for (int i = 0; i < n; ++i) {
      if (victims[i].tier == 3) {
        if (!idle && !(force && victims[i].busy_ns > 0 && now - victims[i].busy_ns >= kFirstbootOwnIdleNs)) {
          note(why_boot, victims[i].path);
          continue;
        }
        victims[i].tier = 1;
      }
      victims[kept++] = victims[i];
    }
    n = kept;
  }
  auto explain = [&](int killed) {
    if (!force || killed > 0) return;
    static std::atomic<int64_t> last_ns{0};
    int64_t prev = last_ns.load();
    if (!for_app && (now - prev < 10000000000LL || !last_ns.compare_exchange_strong(prev, now))) return;
    logf("ikernel: proc-budget: nothing to shed [live %d, shedding %d]: messages waiting [%s], answering [%s], "
         "just asked [%s], starting [%s], cooling down [%s], first-boot work [%s]",
         live, shedding, why_waited, why_serves, why_asked, why_grace, why_cool, why_boot);
  };
  if (n == 0) {
    explain(0);
    return 0;
  }

  // Sort by (tier asc, start_ns asc) so oldest extensions/daemons are shed first.
  for (int i = 1; i < n; ++i) {
    Victim cur = victims[i];
    int j = i - 1;
    while (j >= 0 && (victims[j].last != cur.last   ? victims[j].last
                      : victims[j].tier != cur.tier ? victims[j].tier > cur.tier
                                                    : victims[j].start_ns > cur.start_ns)) {
      victims[j + 1] = victims[j];
      --j;
    }
    victims[j + 1] = cur;
  }

  const bool critical = force || (urgent && live >= g->max_procs + 2);
  const int64_t kCooldownBaseNs = tune().cooldown_base_ms * 1000000LL;  // left alone 4 s after a first shed
  constexpr int kMaxStrikes = 5;                       // ... doubling up to 4 s << 5 = 128 s
  constexpr int64_t kReturnWindowNs = 60000000000LL;   // back within this of its cooldown: in demand
  constexpr int64_t kCriticalGraceNs = 2000000000LL;

  int killed = 0;
  for (int i = 0; i < n && killed < need; ++i) {
    const Victim& v = victims[i];
    if (!critical && v.tier >= 2) break;  // sorted by tier: headroom alone never costs tier 2
    const int64_t age_ns = v.start_ns > 0 ? (now - v.start_ns) : 0;
    int64_t grace_ns = v.tier == 0 ? 3000000000LL : v.tier == 1 ? 5000000000LL : 15000000000LL;
    if (critical && grace_ns > kCriticalGraceNs) grace_ns = kCriticalGraceNs;
    if (age_ns < grace_ns) {
      note(why_grace, v.path);
      continue;
    }

    uint64_t vh = 1469598103934665603ull;
    for (const char* s = v.path; *s; ++s) {
      vh ^= static_cast<uint8_t>(*s);
      vh *= 1099511628211ull;
    }
    if (vh == 0) vh = 1;
    int strikes = 0;
    // Left alone: one that SpringBoard, backboardd or the app being opened sent a message in the
    // last 20 s (it is answering them, or will be asked again: swapped out, it would only have
    // to come back). Swapped out or left alone, never killed: a core daemon or background app
    // (tier 4), and one in its cooldown while the person waits (below).
    const int64_t kServedVipNs = tune().served_vip_s * 1000000000LL;
    const int64_t vip_in = ipc::vip_in_ns(v.pid);
    // An app left behind (left_apps): 1 ends it, as jetsam ends background apps on a phone (a
    // swapped-out one would come back at SpringBoard's next message); 2 swaps it out.
    const bool left = for_app && tune().left_apps && v.tier == 4 && is_user_app(v.path) && !is_system_ui_app(v.path) &&
                      v.start_ns < newest_app;
    // And ClockAngel, which SpringBoard has started afresh for the next alert: swapped out, it waited for a
    // place when a timer ended, RunningBoard gave it up after 20 s, and the alert came late or never (each
    // of 5 boots; within 4 s of its time where it had been ended).
    const bool end_left = (left && tune().left_apps == 1) || base_name(v.path) == "ClockAngel";
    if (!left && !(t_app_spawn && tune().app_first) && !helper_yields(for_boot_path, v.tier, v.path) && vip_in > 0 &&
        now - vip_in < kServedVipNs) {
      note(why_waited, v.path);
      continue;
    }
    // A yielding helper is ended where it cannot be swapped out (see helper_yields).
    const bool helper = helper_yields(for_boot_path, v.tier, v.path);
    bool swap_only = v.tier == 4 && !end_left && !helper;
    // UserEventAgent keeps the time of the Clock's alarms and timers (launchd's com.apple.alarm event
    // stream) and tells launchd when one is due. Swapped out, it wakes for its next timer; killed, it
    // had no slot again (nothing waits for it), and nothing ever rang.
    // And mobiletimerd: ended while its alert was up, it did not hear of the tap that closes it.
    // And liveactivitiesd, which SpringBoard listens to for the alert: ended and started again only once the
    // alarm was due, it played its sound on the Home Screen with nothing there to stop it with.
    if (!booting() && in_name_list("UserEventAgent,mobiletimerd,liveactivitiesd", base_name(v.path))) swap_only = true;
    if (in_name_list(kLaunchPrograms, base_name(v.path))) swap_only = true;
    if (v.held && base_name(v.path) == "usernotificationsd") swap_only = true;  // it has the alert's notification
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[v.slot];
      if (!p.used || p.exited || p.pid != v.pid || p.host_pid != v.host || p.budget_shed_ns != 0)
        continue;  // gone, or another process shed it meanwhile
      BudgetShed* rec = nullptr;
      BudgetShed* oldest = &g->budget_shed[0];
      for (BudgetShed& r : g->budget_shed) {
        if (r.hash == vh) {
          rec = &r;
          break;
        }
        if (r.at_ns < oldest->at_ns) oldest = &r;  // unused entries (at_ns 0) go first
      }
      if (rec) {
        const int64_t cooldown_ns = kCooldownBaseNs << rec->strikes;
        const int64_t since_ns = now - rec->at_ns;
        // Still in its cooldown: what launchd started again is wanted. At the hard cap a
        // stalled spawn or an extension (tier 0) may be taken back at once, and a deferrable
        // daemon (tier 1) after the base cooldown.
        const int64_t floor_ns = !critical ? cooldown_ns : v.tier == 0 ? 0 : v.tier == 1 ? kCooldownBaseNs : cooldown_ns;
        if (since_ns < floor_ns) {
          if (!for_app) {
            note(why_cool, v.path);
            continue;
          }
          // The person waits: no restart cost is spared for it. Where a swap-out is possible
          // it is swapped out; where none is (the swapper making room), killed.
          if (!t_no_swap_shed && !end_left && !helper && !v.resident) swap_only = true;
        }
        strikes = since_ns < cooldown_ns + kReturnWindowNs ? std::min(rec->strikes + 1, kMaxStrikes) : 0;
      } else {
        rec = oldest;
        rec->hash = vh;
      }
      if (!swap_only) {  // a swap-out alone is no strike: nothing is started again for it
        rec->at_ns = now;
        rec->strikes = strikes;
      }
      p.budget_shed_ns = now;
    }
    // One of kResidentPrograms would refuse, 0.4 s later.
    if (!end_left && !v.resident && try_swap_out(v.slot, v.pid, v.host)) {  // its budget_shed_ns stays set until it is out
      ++killed;
      logf("ikernel: proc-budget: swapping out pid %d (%s, tier %d, age %lld s) [live %d, target %d, cap %d]", v.pid,
           v.path, v.tier, static_cast<long long>(age_ns / 1000000000LL), live, target_live, g->max_procs);
      continue;
    }
    if (swap_only || ::kill(v.host, SIGKILL) != 0) {
      shm::Hold h(g->lock);
      Proc& p = g->procs[v.slot];
      if (p.used && p.pid == v.pid && p.host_pid == v.host) p.budget_shed_ns = 0;
      continue;
    }
    ++killed;
    logf("ikernel: proc-budget: shed pid %d (%s, host %d, tier %d, age %lld s, strike %d, next cooldown %lld s) "
         "[live %d, shedding %d, target %d, cap %d]",
         v.pid, v.path, v.host, v.tier, static_cast<long long>(age_ns / 1000000000LL), strikes,
         static_cast<long long>((kCooldownBaseNs << strikes) / 1000000000LL), live, shedding + killed,
         target_live, g->max_procs);
  }
  explain(killed);
  return killed;
}

void shed_under_pressure() {
  static std::atomic<int64_t> last_ns{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  // Claim this second's look only when actually taking it: poll_children runs on every
  // process event, and stamping the time on every call would push the next look out forever
  // exactly while events churn.
  int64_t last = last_ns.load();
  if (now - last < 1000000000LL) return;
  if (!last_ns.compare_exchange_strong(last, now)) return;

  long total_kb = 0, avail_kb = 0;
  read_proc_meminfo(&total_kb, nullptr, &avail_kb, nullptr, nullptr);
  if (total_kb <= 0) return;
  long pct = avail_kb * 100 / total_kb;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  g->mem_level = static_cast<int32_t>(pct);
  if (pct >= 12) return;
  const bool severe = pct < 6;

  struct Victim {
    int32_t pid;
    int32_t host;
    int tier;
    char path[256];
  };
  static thread_local Victim victims[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs) {
      if (!p.used || p.exited || p.host_pid <= 0 || p.pid == 1) continue;
      const std::string_view gp(p.path);
      int tier;
      if (gp.find(".appex/") != std::string_view::npos)
        tier = 0;  // on-demand extension: shed first, restarted when asked again
      else if (severe && !is_protected_daemon(p.path) &&
               gp.find(".app/") == std::string_view::npos &&
               (gp.starts_with("/usr/libexec/") || gp.starts_with("/System/Library/")))
        tier = 1;  // a non-core system daemon binary, never an app or protected daemon
      else
        continue;
      victims[n].pid = p.pid;
      victims[n].host = p.host_pid;
      victims[n].tier = tier;
      snprintf(victims[n].path, sizeof victims[n].path, "%s", p.path);
      ++n;
    }
  }
  // A batch a tick, lowest tier first. Shed processes come back (chronod respawns a shed
  // widget extension), so not the same path twice in 20 s: re-killing it each second is churn,
  // not relief. Capacity 512 (> 20 s * 16 severe kills/s = 320), only expired slots reused,
  // and entries are recorded only after a successful kill.
  constexpr int kCooldownCap = 512;
  constexpr int64_t kCooldownNs = 20000000000LL;
  static struct {
    uint64_t hash;
    int64_t at_ns;
  } shed[kCooldownCap];
  const int budget = severe ? 16 : 8;
  int killed = 0;
  for (int tier = 0; tier <= 1 && killed < budget; ++tier) {
    for (int i = 0; i < n && killed < budget; ++i) {
      if (victims[i].tier != tier) continue;
      uint64_t vh = 1469598103934665603ull;
      for (const char* s = victims[i].path; *s; ++s) {
        vh ^= static_cast<uint8_t>(*s);
        vh *= 1099511628211ull;
      }
      if (vh == 0) vh = 1;
      bool recent = false;
      int free_slot = -1;
      for (int j = 0; j < kCooldownCap; ++j) {
        if (shed[j].hash == vh && now - shed[j].at_ns < kCooldownNs) {
          recent = true;
          break;
        }
        if (free_slot < 0 && (shed[j].hash == 0 || now - shed[j].at_ns >= kCooldownNs))
          free_slot = j;
      }
      if (recent) continue;
      if (::kill(victims[i].host, SIGKILL) != 0) continue;
      ++killed;
      if (free_slot >= 0) {
        shed[free_slot].hash = vh;
        shed[free_slot].at_ns = now;
      }
      logf("ikernel: jetsam: pid %d (%s, host %d) shed at memory level %d (available %ld of %ld kB)",
           victims[i].pid, victims[i].path, victims[i].host, g->mem_level.load(), avail_kb, total_kb);
    }
  }
}

}  // namespace

// A process that is killed (SIGKILL from another guest, from Android, a crash inside the
// kernel) never gets to say so. Its parent finds out here: called from time to time in
// every process that has children, it marks those that have died exited (EVFILT_PROC
// then tells the guest, which reaps them) and ends their tasks. Returns whether this
// process has children that run.
bool poll_children_status() {
  struct Child { int slot; pid_t host; int32_t pid; };
  static thread_local Child kids[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (!p.used || p.exited || p.ppid != self().pid || p.host_pid <= 0) continue;
      kids[n++] = {k, p.host_pid, p.pid};
    }
  }
  bool running = false;
  for (int i = 0; i < n; ++i) {
    siginfo_t si{};
    // WNOWAIT: the guest's wait4 collects it.
    if (waitid(P_PID, static_cast<id_t>(kids[i].host), &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid == 0) {
      running = true;
      continue;
    }
    int task = -1;
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[kids[i].slot];
      if (!p.used || p.exited || p.pid != kids[i].pid || p.host_pid != kids[i].host) continue;
      // It ended without saying so: by a signal of the host's (the guest's own faults and
      // exits are reported by the process itself).
      logf("ikernel: pid %d (%s, host %d) ended without notice: %s %d", p.pid, p.path, kids[i].host,
           si.si_code == CLD_EXITED ? "exit status" : "host signal", si.si_status);
      p.status = si.si_code == CLD_EXITED ? (si.si_status & 0xff) << 8 : linux_signal_to_darwin(si.si_status) & 0x7f;
      p.exited = true;
      task = take_task(p);
    }
    if (task >= 0) ipc::task_destroy(task, kids[i].pid);
    torch::release_process(static_cast<int32_t>(kids[i].host));
    shm::wake_all(&g->events);
  }
  return running;
}

// Detects an xpcproxy child stuck inside exec_image() (not intentionally held by
// POSIX_SPAWN_START_SUSPENDED) for >12 s, dumps its host stack via SIGPWR for root-cause
// diagnosis, and terminates it so launchd can respawn the daemon instead of stalling boot.
void check_stalled_xpcproxy() {
  if (!g || g->max_procs <= 0) return;
  const int64_t now = steady_now_ns();
  static std::atomic<int64_t> last_ns{0};
  int64_t last = last_ns.load();
  if (now - last < 2000000000LL) return;
  if (!last_ns.compare_exchange_strong(last, now)) return;

  struct Stalled { int32_t pid; pid_t host; int32_t suspend; int64_t age_ms; };
  Stalled found[8];
  int nf = 0;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs) {
      if (!p.used || p.exited || p.host_pid <= 0 || p.pid == 1) continue;
      if (strcmp(p.path, "/usr/libexec/xpcproxy") != 0) continue;
      const int64_t age_ns = p.start_steady_ns > 0 ? (now - p.start_steady_ns) : 0;
      if (age_ns < 12000000000LL) continue;
      const int32_t susp = __atomic_load_n(&p.suspend_count, __ATOMIC_ACQUIRE);
      if (nf < 8) found[nf++] = {p.pid, p.host_pid, susp, age_ns / 1000000LL};
    }
  }
  for (int i = 0; i < nf; ++i) {
    logf("ikernel: stalled xpcproxy pid %d (host %d, age %lld ms, suspend=%d) -- dumping host stack",
         found[i].pid, found[i].host, (long long)found[i].age_ms, found[i].suspend);
    ::kill(found[i].host, SIGPWR);
  }
  if (nf > 0) {
    usleep(100000);
    for (int i = 0; i < nf; ++i) ::kill(found[i].host, SIGKILL);
  }
}

// mobiletimerd gets its event 10 s before the alarm or timer is due (each of 7 on the phone): time to make
// room. With 29 of 29 slots taken at the time itself, the player's parser waited 36 s for one, and the timer
// was silent. And ClockAngel left from before goes now: ended for a slot 0.3 s after the time, it had
// SpringBoard's request already, and no alert ever showed.
void make_alarm_room() {
  constexpr int64_t kNoticeNs = 12000000000LL;
  static int64_t last_ns = 0;
  const int64_t now = steady_now_ns();
  if (now - last_ns < 500000000LL) return;
  last_ns = now;
  const int64_t opened = newest_app_start_ns();
  int64_t event = 0;
  {
    shm::Hold h(g->lock);
    alarm_start_ns_locked(nullptr, &event);
    if (!event || now - event >= kNoticeNs || opened > event) return;
    for (auto& p : g->procs) {
      if (!p.used || p.exited || base_name(p.path) != "ClockAngel") continue;
      if (p.start_steady_ns > event) return;  // it rings
      if (p.swapped || p.budget_shed_ns || p.host_pid <= 0) continue;
      p.budget_shed_ns = now;
      ::kill(p.host_pid, SIGKILL);
      logf("ikernel: proc-budget: an alarm or timer is due soon: pid %d (%s) ends, for a new one to draw it", p.pid, p.path);
    }
  }
  t_app_spawn = t_blocking = t_ring_spawn = true;
  shed_for_proc_budget(g->max_procs + 2 - kAlarmRoom, true, true, true, true);
  t_app_spawn = t_blocking = t_ring_spawn = false;
}

bool poll_children() {
  bool running = poll_children_status();
  if (self().pid == 1) {
    reload_budget_tune();
    if (g->max_procs > 0) make_alarm_room();
    shed_under_pressure();
    check_stalled_xpcproxy();
    if (g->max_procs > 0 && shed_for_proc_budget(g->max_procs, false) > 0) {
      usleep(10000);
      running = poll_children_status();
    }
  }
  return running;
}

namespace {

struct SpawnGateGuard {
  bool held = false;
  void lock() {
    while (g_spawn_gate.exchange(true, std::memory_order_acquire)) usleep(2000);
    held = true;
  }
  void release() {
    if (held) {
      held = false;
      g_spawn_gate.store(false, std::memory_order_release);
    }
  }
  ~SpawnGateGuard() { release(); }
};

// Enforces a hard live-process ceiling (g->max_procs + 2, strictly below Android's 32-proc
// PhantomProcessList limit) while holding SpawnGateGuard so concurrent launchd spawn threads
// cannot burst past the ceiling together.
//
// `demand`: messages waiting at the service ports launchd hands the job it starts (its watch
// ports), since `demand_since_ns`. Each is a client that waits for this process to start (an
// XPC connection's first message, with the client's synchronous request queued behind it), so
// such a spawn makes room at once, whatever its program: it is what boot waits on. Spawns
// nobody waits for (an extension, a daemon launchd starts at load or for an event) take only a
// free slot, unless one has waited a minute.
// `blocking`: one of the messages holds the person up right now (ipc::blocking_at). Deferred, it is
// tried again only 3 or 10 s later, with SpringBoard's main thread stopped all the while (nearly the
// whole boot, on the phone, one service after another): it waits up to 1 s for its slot, and
// when nothing else gives way the spares and the daemons SpringBoard merely messages do.
bool ensure_proc_budget_before_spawn(const char* what, char* const* argv = nullptr, int demand = 0,
                                     int64_t demand_since_ns = 0, int boot_demand = 0, int app_demand = 0,
                                     bool blocking = false) {
  if (!g || g->max_procs <= 0) return true;
  const int hard_cap = g->max_procs + 2;
  if (opens_in_front(what) && g->first_app_ns.load(std::memory_order_relaxed) == 0) {
    int64_t none = 0;
    g->first_app_ns.compare_exchange_strong(none, steady_now_ns());
  }
  if (opens_in_front(what)) g->app_asked_ns.store(steady_now_ns(), std::memory_order_relaxed);
  const bool spotlight = is_system_ui_app(what) && base_name(what) == "Spotlight";
  if (spotlight && !booting()) note_search_asked();
  if (self().pid == 1) poll_children_status();
  int live = count_live_procs();
  // The last slots are the alarm's while one rings: videocodecd and datamigrator, for which nobody waited,
  // took the two just made for liveactivitiesd. launchd asks for them again. Nor are they for the Home Screen's
  // widgets, started again every 2 to 3 s while the player's helpers were put off, nor for wifid, which some
  // queues of SpringBoard's wait for but neither the alert nor its sound.
  const bool no_radio = argv && argv[0] && argv[1] && spawn_in_list("wifid", what, argv[1]);
  if (app_demand == 0 && (!blocking || no_radio) && (!is_user_app(what) || is_yielding_helper(what)) &&
      live >= hard_cap - kAlarmRoom) {
    bool rings;
    {
      shm::Hold h(g->lock);
      rings = alarm_rings_locked(steady_now_ns());
    }
    const char* job = argv && argv[0] && argv[1] ? argv[1] : (what ? what : "fork");
    if (rings && !spawn_in_list(kAlarmPrograms, what, job) && !spawn_in_list(kSoundPrograms, what, job) &&
        (no_radio || !spawn_in_list(kAlarmAskedPrograms, what, job)) &&
        !spawn_in_list("UserEventAgent,UserEventAgent-System", what, job)) {
      logf("ikernel: proc-budget: %s waits until the alarm has rung (live %d, %d message%s waiting)", job, live, demand,
           demand == 1 ? "" : "s");
      return false;
    }
  }
  // Below the hard cap a spawn costs nothing: poll_children trims back to the soft cap as
  // processes outlive their grace. Shedding down to the soft cap here instead made every
  // spawn past it cost a kill, whose victim launchd then started again (an endless loop).
  if (live < hard_cap) return true;

  const bool search = spotlight && !booting() && search_shown(steady_now_ns());

  const char* label = argv && argv[0] && argv[1] ? argv[1] : (what ? what : "fork");
  bool spare_spawn = false, alert = false, ring = false;
  {
    // One of the tuning's `spare` programs (by its path's last component, or for xpcproxy by its
    // job label's last component): it makes room as a service the app waits on does.
    // So does manageddeviced: SpringBoard's main thread asks it (AppRestrictions) at each app launch,
    // on a queue, which ipc::blocking_at does not see. Put off, it came 10 to 30 s after the tap and
    // the app never opened (Clock, 3 boots of 9). It is not one of `spare`: the slot is not kept for it.
    // And the keyboard's service (kLaunchPrograms).
    // And while an alarm rings what it rings with: put off, they rang 10 s late. And what plays its sound
    // (kSoundPrograms). UserEventAgent, which tells launchd that an alarm is due, and mobiletimerd were put
    // off for as long as iOS ran (see shed_for_proc_budget); they can wait until an app just opened has what
    // it needs, but for one that asks mobiletimerd itself (the Clock).
    if (!booting() && spawn_in_list(kSoundPrograms, what, label))
      g->alarm_sound_ns.store(steady_now_ns(), std::memory_order_relaxed);
    bool rings, shown;
    {
      shm::Hold h(g->lock);
      rings = alarm_rings_locked(steady_now_ns());
      shown = rings && alarm_shown_locked(steady_now_ns());
    }
    const bool alarm = rings && !shown && spawn_in_list(kAlarmPrograms, what, label);
    const bool first = !booting() && (alarm || spawn_in_list(kLaunchPrograms, what, label) ||
                                      spawn_in_list(kSoundPrograms, what, label) ||
                                      (spawn_in_list("UserEventAgent,UserEventAgent-System,mobiletimerd", what, label) &&
                                       steady_now_ns() - newest_app_start_ns() >= 15000000000LL));
    // For the keyboard's service the app's main thread stands still, though ipc::blocking_at does not see it:
    // refused at once with nothing to shed, it came 5 s after the tap, while pasted, asked for next, got a slot.
    blocking = blocking || alarm || (!booting() && spawn_in_list("kbd", what, label));
    alert = alarm;
    if (spawn_in_list(tune().spare, what, label) || first) {
      demand = std::max(demand, 1);
      boot_demand = std::max(boot_demand, 1);
      spare_spawn = true;
    }
    // While an alarm rings, all that its programs ask (tccd, linkd, itunesstored, accountsd) or its sound
    // needs: put off, each came 10 to 20 s later, one after another, and the alert was gone by then. Once the
    // alert is up whoever asks: the player, just started, was not yet among those the person waits on, and
    // PowerLog's service, which it stood waiting for, was put off five times in a row as wanted by nobody.
    // Or once the player has been started, which may be a moment before the alert counts as up (0.2 s: the
    // same service put off for 10 s).
    const bool plays = steady_now_ns() - g->alarm_sound_ns.load(std::memory_order_relaxed) < 10000000000LL;
    ring = alarm || (rings && (boot_demand > 0 || shown || plays) &&
                     (spawn_in_list(kSoundPrograms, what, label) || spawn_in_list(kAlarmAskedPrograms, what, label)) &&
                     !(shown && spawn_in_list("wifid", what, label)));
    if (ring) {
      demand = std::max(demand, 1);
      boot_demand = std::max(boot_demand, 1);
    }
    blocking = blocking || ring;
  }
  if (demand > 0) {
    const int64_t waited = demand_since_ns > 0 ? steady_now_ns() - demand_since_ns : 0;
    logf("ikernel: proc-budget: %s is waited for (%d message%s, %d from SpringBoard, backboardd or an app opening, %d "
         "from the app, oldest %lld s%s): making room", label, demand, demand == 1 ? "" : "s", boot_demand, app_demand,
         static_cast<long long>(waited / 1000000000LL), blocking ? ", holding the screen up" : "");
  } else if (is_deferrable_spawn(what, argv)) {
    // A deferrable daemon or an extension nobody waits for yet takes a free slot only, but
    // not forever: what launchd has asked for for a minute may make room.
    const char* key = argv && argv[0] && argv[1] ? argv[1] : (what ? what : "fork");
    uint64_t kh = 1469598103934665603ull;
    for (const char* s = key; *s; ++s) {
      kh ^= static_cast<uint8_t>(*s);
      kh *= 1099511628211ull;
    }
    if (kh == 0) kh = 1;
    constexpr int64_t kAgeNs = 60000000000LL;    // waited this long: may make room
    constexpr int64_t kStaleNs = 20000000000LL;  // not asked for this long: starts over
    const int64_t now = steady_now_ns();
    int64_t waited_ns = 0;
    {
      shm::Hold h(g->lock);
      BudgetWait* w = nullptr;
      BudgetWait* oldest = &g->budget_wait[0];
      for (BudgetWait& e : g->budget_wait) {
        if (e.hash == kh) {
          w = &e;
          break;
        }
        if (e.last_ns < oldest->last_ns) oldest = &e;
      }
      if (!w) {
        w = oldest;
        w->hash = kh;
        w->first_ns = now;
      } else if (now - w->last_ns > kStaleNs) {
        w->first_ns = now;
      }
      w->last_ns = now;
      waited_ns = now - w->first_ns;
    }
    if (waited_ns < kAgeNs) {
      logf("ikernel: proc-budget: deferred spawn of %s%s%s (deferrable: waits for a free slot; live %d, cap %d)",
           what ? what : "fork", argv && argv[0] && argv[1] ? " " : "", argv && argv[0] && argv[1] ? argv[1] : "",
           live, hard_cap);
      return false;
    }
    logf("ikernel: proc-budget: %s waited %lld s for a slot: making room", key,
         static_cast<long long>(waited_ns / 1000000000LL));
  }

  // At the hard cap: make room for this one, then give what was shed a moment to end (a
  // SIGKILLed process stays live until its parent reaps it, which can take a while for a
  // process with a large address space).
  // An app being opened makes room at once, even from daemons that are reading messages (they
  // are not what the person waits for), as a spawn the boot path waits for does.
  // SpringBoard's yielding helpers start again on their own: no app the person opens.
  const bool app = is_user_app(what) && !is_yielding_helper(what);
  if (app) logf("ikernel: proc-budget: opening %s: making room", what);
  // launchd makes these spawns, and while it waits here it answers no lookup and starts no
  // other service, so everything opening behind this spawn waits too (apps' main threads stuck
  // in launchd lookups until RunningBoard's watchdog). So room is made without waiting for it:
  // swap-outs are asked for and kills sent, and the spawn waits only briefly for a slot to
  // come free, longest for an app (a deferred app is a failed launch: RunningBoard does not
  // retry it), then is deferred; launchd tries it again, and the room is there by then.
  // What is already on its way out counts: nothing more is shed for it.
  // Until the first app opens, SpringBoard's own helpers (InputUI, PosterBoard) and what holds the
  // screen up wait 1 s at most: the services those slots are kept for cannot check in with launchd
  // meanwhile. RunningBoard asks again for a helper, but only a few times: from the second on it waits
  // as an app does, and takes the slot of a service that does not hold the screen up (t_helper_again).
  const bool helper = app && booting() && is_system_ui_app(what);
  // By name; only launchd's spawns come here for these, one at a time (the spawn gate).
  static uint64_t refused_helpers[8];
  const uint64_t helper_hash = helper ? std::hash<std::string_view>{}(what) | 1 : 0;
  const bool helper_again =
      helper && std::find(std::begin(refused_helpers), std::end(refused_helpers), helper_hash) != std::end(refused_helpers);
  if (helper_again) logf("ikernel: proc-budget: %s was refused before in this boot: boot services give way", what);
  // What draws an alarm's alert waits as an app does: put off after 1 s, liveactivitiesd missed a slot by
  // 0.2 s and came 11 s later, with the alert given up. Not what its sound asks: launchd answers no one
  // meanwhile, and mediaparserd, started just before, could not check in for 3 s.
  // (Tried for kAlarmSlowPrograms on APK 615: the same again.) But for the last of them.
  const bool last = ring && spawn_in_list(kAlarmLastPrograms, what, label);
  const int64_t wait_ns = (alert || last ? tune().wait_app_ms
                           : blocking || (helper && !helper_again) ? std::min(tune().wait_app_ms, 1000)
                           : app ? tune().wait_app_ms : boot_demand > 0 ? tune().wait_vip_ms
                                                   : demand > 0 ? tune().wait_demand_ms : 0) * 1000000LL;
  // For the alarm, what is on its way out as that time ends is waited for a little longer: PowerLog's service
  // was put off for 10 s with bluetoothd, killed for it, gone 20 ms later.
  auto wait_for = [&](int ending) { return wait_ns + (ring && ending > 0 ? 500000000LL : 0); };
  const int64_t began = steady_now_ns();
  // Not at 20 s for one that holds nothing up: sleepd, wifid and siriactionsd took the slots of accountsd,
  // audiomxd and installcoordinationd over and over, which SpringBoard did wait on. In the boot, and after it
  // (siriactionsd, chronod, usernotificationsd and sleepd: 22 times a boot with four apps opened).
  const int64_t kBootStarvedNs = (blocking ? 20 : 60) * 1000000000LL;
  const bool starved = boot_demand > 0 && demand_since_ns > 0 && began - demand_since_ns >= kBootStarvedNs;
  if (starved)
    logf("ikernel: proc-budget: %s waited %lld s on the boot path: spare programs give way", label,
         static_cast<long long>((began - demand_since_ns) / 1000000000LL));
  int shedding = 0;
  live = count_live_procs(&shedding);
  for (int round = 0; live >= hard_cap; ++round) {
    if (live - shedding >= hard_cap) {
      // A spare service is what an app waits on: SpringBoard's messages keep no daemon from it
      // either (calaccessd, deferred while chronod and audiomxd answered SpringBoard).
      // And a service an app being opened has sent its first message to (app_demand): Calendar
      // waited on calaccessd while chronod and audiomxd kept their slots for SpringBoard.
      t_app_spawn = app || spare_spawn || app_demand > 0 || (blocking && round > 0);
      t_blocking = blocking;
      t_alert_spawn = alert;
      t_ring_spawn = ring;
      t_last_spawn = last;
      // A helper leaves no app behind, but Search does: the app opened last is not in front of it. It goes only
      // where nothing else does.
      t_own_app_spawn = app && (opens_in_front(what) || (search && round > 0));
      // Nor does an app the person opens go without: put off, it is a failed launch (5 in 20 on APK 623, with
      // nothing left that might go).
      // And it asks for no more swap-outs then: five in turn refused, each after 0.4 s, and its 3 s were gone
      // (Photos on APK 626).
      const bool app_starved = t_own_app_spawn && round > 1;
      t_boot_starved = starved || (blocking && round > 0) || app_starved;
      t_no_swap_shed = app_starved;
      t_helper_again = helper_again;
      const int shed = shed_for_proc_budget(hard_cap - 1, true, round > 0 || demand > 0 || app,
                                            boot_demand > 0 || app, app || boot_demand > 0);
      t_app_spawn = false;
      t_own_app_spawn = false;
      t_boot_starved = t_no_swap_shed = false;
      t_blocking = t_alert_spawn = t_ring_spawn = t_last_spawn = false;
      t_helper_again = false;
      live = count_live_procs(&shedding);
      (void)shed;
    }
    // Waiting pays only while something is on its way out (a swap-out asked for, a kill not
    // yet reaped): with nothing ending, the spawn is deferred at once (on the phone, 627 of 716
    // waits that did not check this ended deferred anyway, 262 s of launchd answering nothing).
    // An app still tries again for its whole wait: its launch fails for good when deferred.
    if (live >= hard_cap && shedding == 0 && !app && !blocking) break;
    if (steady_now_ns() - began >= wait_for(shedding)) break;
    if (live >= hard_cap && shedding == 0) {  // an app or a blocking spawn, and nothing to shed yet: look again shortly
      usleep(200000);
      if (self().pid == 1) poll_children_status();
      live = count_live_procs(&shedding);
      continue;
    }
    // A slot comes free when a swap-out is done or a killed process is reaped: look every 20 ms,
    // and shed again every 300 ms if nothing is on its way out by then.
    for (int w = 0; w < 15 && live >= hard_cap && steady_now_ns() - began < wait_for(shedding); ++w) {
      usleep(20000);
      if (self().pid == 1) poll_children_status();
      live = count_live_procs(&shedding);
      if (shedding == 0) break;  // what was ending has ended (or stayed): look again now
    }
  }
  const int64_t waited_ms = (steady_now_ns() - began) / 1000000LL;
  if (waited_ms >= 200)
    logf("ikernel: proc-budget: spawn of %s waited %lld ms for a slot (%s)", label, static_cast<long long>(waited_ms),
         live < hard_cap ? "got one" : "deferred");
  if (live >= hard_cap) {
    if (helper && !helper_again)
      for (uint64_t& h : refused_helpers)
        if (!h) {
          h = helper_hash;
          break;
        }
    // Which program waits: for xpcproxy, its arguments name the job launchd is starting.
    char args[256] = {};
    if (argv) {
      size_t pos = 0;
      for (int i = 0; argv[i] && i < 4; ++i) {
        int w = snprintf(args + pos, sizeof args - pos, " %s", argv[i]);
        if (w <= 0 || pos + static_cast<size_t>(w) >= sizeof args) break;
        pos += static_cast<size_t>(w);
      }
    }
    logf("ikernel: proc-budget: deferred spawn of %s%s%s%s (live %d, cap %d)", what ? what : "fork",
         args[0] ? " [" : "", args[0] ? args + 1 : "", args[0] ? "]" : "", live, hard_cap);
    static std::atomic<int64_t> last_snap_ns{0};
    const int64_t now = steady_now_ns();
    int64_t prev = last_snap_ns.load();
    if (now - prev >= 10000000000LL && last_snap_ns.compare_exchange_strong(prev, now)) {
      char list[512] = {};
      size_t pos = 0;
      shm::Hold h(g->lock);
      for (const auto& p : g->procs) {
        if (!p.used || p.exited) continue;
        const char* base = strrchr(p.path, '/');
        int w = snprintf(list + pos, sizeof list - pos, "%s%s", pos ? "," : "", base ? base + 1 : p.path);
        if (w > 0 && pos + static_cast<size_t>(w) < sizeof list) pos += static_cast<size_t>(w);
      }
      logf("ikernel: proc-budget: hard cap %d reached (live=%d, deferring %s): [%s]",
           hard_cap, live, what ? what : "fork", list);
    }
    return false;
  }
  return true;
}

}  // namespace

// posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* adesc,
//             char** argv, char** envp)
trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a) {
  if (!may_fork()) {
    // Asked before the program is looked for, as XNU makes the process first. With SETEXEC
    // (psa_flags, as below) no process is made.
    const uint64_t attr = a[2] ? reinterpret_cast<const uint64_t*>(a[2])[1] : 0;
    short psa_flags = 0;
    if (attr) memcpy(&psa_flags, reinterpret_cast<void*>(attr), 2);
    if (!(psa_flags & 0x40)) return trap::Sys::fail(d::EPERM_);
  }
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[1]);
  if (int e = path::resolve(gpath, true, hpath)) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));

  short flags = 0;
  uint64_t fa = 0, pa = 0;
  uint32_t sigdefault = 0;
  uint32_t sigmask = 0;
  int32_t spawn_pgroup = 0;
  uint32_t persona[4] = {};
  bool have_persona = false;
  bool spawn_sandbox = false;
  char spawn_container[512] = {};
  if (a[2]) {
    const uint64_t* desc = reinterpret_cast<const uint64_t*>(a[2]);
    uint64_t attr = desc[1];
    fa = desc[3];
    pa = desc[5];
    if (desc[6] >= 8 && desc[7] && !identity::mac()) {
      // _posix_spawn_mac_policy_extensions: {alloc, count, {policy name[128], data, length}...}.
      // Data for the "Sandbox" policy is sandbox_spawnattrs_t: container length at +0x0c and
      // null-terminated container path at +0x50 (_sandbox_spawnattrs_setcontainer).
      // On macOS, Seatbelt profiles live as .sb files compiled in user space (secinitd /
      // libsandbox) rather than built-in kernel profiles applied at exec; skipping
      // sandbox_spawnattrs_t lets secinitd + user containermanagerd assign the user's
      // container and apply App Sandbox after exec.
      const uint8_t* mx = reinterpret_cast<const uint8_t*>(desc[7]);
      int32_t count;
      memcpy(&count, mx + 4, 4);
      for (int32_t i = 0; i < count && 8 + (i + 1) * 144ull <= desc[6]; ++i) {
        const uint8_t* ent = mx + 8 + i * 144ull;
        if (!strncmp(reinterpret_cast<const char*>(ent), "Sandbox", 128)) {
          spawn_sandbox = true;
          uint64_t sdata = 0, slen = 0;
          memcpy(&sdata, ent + 128, 8);
          memcpy(&slen, ent + 136, 8);
          if (sdata && slen > 0x50 && vm::range_in_guest(sdata, 0x51)) {
            uint32_t clen = 0;
            memcpy(&clen, reinterpret_cast<const void*>(sdata + 0x0c), 4);
            if (clen > 0 && clen < sizeof(spawn_container) && 0x50ull + clen <= slen &&
                vm::range_in_guest(sdata + 0x50, clen)) {
              memcpy(spawn_container, reinterpret_cast<const void*>(sdata + 0x50), clen);
              spawn_container[clen] = 0;
            } else {
              const char* cp = reinterpret_cast<const char*>(sdata + 0x50);
              if (cp[0] == '/') {
                uint64_t maxn = slen - 0x50;
                if (maxn >= sizeof(spawn_container)) maxn = sizeof(spawn_container) - 1;
                size_t n = strnlen(cp, static_cast<size_t>(maxn));
                memcpy(spawn_container, cp, n);
                spawn_container[n] = 0;
              }
            }
          }
        }
      }
    }
    if (desc[10] >= 16 && desc[11]) {
      // _posix_spawn_persona_info: id, flags, uid, gid, ...
      memcpy(persona, reinterpret_cast<void*>(desc[11]), 16);
      have_persona = true;
      ILOG(kLoad, "posix_spawn %s: persona id %u flags %#x uid %u gid %u", gpath, persona[0], persona[1],
           persona[2], persona[3]);
    }
    if (attr) {
      // Darwin _posix_spawnattr: psa_flags (+0), psa_sigdefault (+4), psa_sigmask (+8), psa_pgroup (+12).
      memcpy(&flags, reinterpret_cast<void*>(attr), 2);
      memcpy(&sigdefault, reinterpret_cast<uint8_t*>(attr) + 4, 4);
      memcpy(&sigmask, reinterpret_cast<uint8_t*>(attr) + 8, 4);
      memcpy(&spawn_pgroup, reinterpret_cast<uint8_t*>(attr) + 12, 4);
    }
  }
  bool setexec = flags & 0x40;
  const bool want_setpgroup = (flags & 0x02) && !(flags & 0x400);
  if (want_setpgroup) {
    if (spawn_pgroup < 0) return trap::Sys::fail(d::EINVAL_);
    if (setexec) {
      // XNU ends the process when SETEXEC cannot set the group (tests/abi/spawn_group.c).
      // Check before changing credentials, ports or files, and never enter the new image.
      if (proc::setpgid(0, spawn_pgroup).err) trap::guest_crashed(SIGKILL);
    } else if (spawn_pgroup > 0) {
      shm::Hold h(g->lock);
      int32_t self_sid = self().sid ? self().sid : kProcessGroup;
      bool found = false;
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == spawn_pgroup &&
            (p.sid ? p.sid : kProcessGroup) == self_sid && p.host_pgid > 0) {
          found = true;
          break;
        }
      }
      if (!found) {
        Proc* leader = by_pid(spawn_pgroup);
        if (leader && !leader->exited &&
            (leader->sid ? leader->sid : kProcessGroup) == self_sid && leader->host_pid > 0)
          found = true;
      }
      if (!found) return trap::Sys::fail(d::EPERM_);
    }
  }
  char** argv = copy_strings(a[3]);
  const char* added[17];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[4], added, nadded);
  if (!spawn_container[0] && envp) {
    // Fallback when launchd/runningboardd passes the app's Data container via
    // CFFIXED_USER_HOME or HOME without sandbox_spawnattrs_setcontainer.
    auto is_container_home = [](const char* v) {
      return strncmp(v, "/private/var/mobile/Containers/Data/", 36) == 0 ||
             strncmp(v, "/var/mobile/Containers/Data/", 28) == 0 ||
             strncmp(v, "/private/var/containers/Data/", 29) == 0;
    };
    const char* found = nullptr;
    for (char** s = envp; *s; ++s) {
      if (strncmp(*s, "CFFIXED_USER_HOME=", 18) == 0 && is_container_home(*s + 18)) {
        found = *s + 18;
        break;
      }
      if (!found && strncmp(*s, "HOME=", 5) == 0 && is_container_home(*s + 5)) found = *s + 5;
    }
    if (found) snprintf(spawn_container, sizeof spawn_container, "%s", found);
  }

  int32_t pid;
  int slot;   // the child's task
  int pslot;  // its process table slot
  int32_t blocking_pid = 0;  // whose message it is started for that holds the person up (ipc::blocking_at)
  bool for_boot = false, boot_service = false, boot_asked = false;  // Proc's fields
  SpawnGateGuard spawn_gate;
  if (setexec) {
    pid = self().pid;
    slot = self().task;
    pslot = g_self;
    if (have_persona) {
      shm::Hold h(g->lock);
      adopt_persona(self(), persona);
    }
    if (spawn_sandbox) self().sandboxed = true;
    if (spawn_container[0]) {
      shm::Hold h(g->lock);
      snprintf(self().container, sizeof self().container, "%s", spawn_container);
    }
  } else {
    if (g->max_procs > 0) {
      // Widget extensions, on a host with a process budget: chronod starts each of them over
      // and over (for its timeline, its descriptors, every widget on the Home Screen), each
      // one a process the slots cannot hold, so the budget's refusals cost launchd a retry
      // every few seconds for each, and the widgets stay blank anyway. Refused as a code
      // signature would be, which launchd and RunningBoard take as final for the launch.
      {
        const std::string_view gp(gpath);
        const size_t appex = gp.find(".appex/");
        if (appex != std::string_view::npos) {
          const size_t start = gp.rfind('/', appex);
          const std::string_view bundle = gp.substr(start == std::string_view::npos ? 0 : start + 1,
                                                    appex - (start == std::string_view::npos ? 0 : start + 1));
          if (bundle.find("Widget") != std::string_view::npos) {
            uint64_t h = 1469598103934665603ull;
            for (char ch : bundle) {
              h ^= static_cast<uint8_t>(ch);
              h *= 1099511628211ull;
            }
            static thread_local uint64_t said[64];
            bool seen = false;
            for (uint64_t x : said) seen = seen || x == h;
            if (!seen) {
              for (uint64_t& x : said)
                if (!x) { x = h; break; }
              logf("ikernel: proc-budget: widget extension %.*s not started (no slots for widgets)",
                   static_cast<int>(bundle.size()), bundle.data());
            }
            for (char** s = argv; *s; ++s) free(*s);
            for (char** s = envp; *s; ++s) free(*s);
            free(argv);
            free(envp);
            return trap::Sys::fail(d::EPERM_);
          }
        }
      }
      // The job's service ports (PSPA_IMP_WATCHPORTS, which launchd passes for importance
      // donation): messages waiting there are clients waiting for this process.
      int demand = 0, boot_demand = 0, app_demand = 0;
      int64_t demand_since = 0;
      bool blocking = false;
      if (pa) {
        static thread_local uint32_t watch[1024];
        int nwatch = 0, count = 0;
        memcpy(&count, reinterpret_cast<uint8_t*>(pa) + 4, 4);
        for (int i = 0; i < count && i < 4096 && nwatch < 1024; ++i) {
          const uint8_t* act = reinterpret_cast<const uint8_t*>(pa) + 8 + i * 24;
          int type;
          memcpy(&type, act, 4);
          if (type == 3) memcpy(&watch[nwatch++], act + 8, 4);
        }
        int32_t vip[12];
        int nsys = 0;
        const int nvip = nwatch ? boot_path_pids(vip, 12, &nsys) : 0;
        if (nwatch) demand = ipc::queued_at(watch, nwatch, &demand_since, vip, nvip, &boot_demand);
        if (demand > 0) blocking_pid = ipc::blocking_at(watch, nwatch);
        // Until the first app opens, a service known to stop SpringBoard's main thread (the tuning's
        // `boot`) is started for anyone's message as for that one.
        boot_service = is_boot_service(gpath, argv && argv[0] ? argv[1] : nullptr);
        blocking = blocking_pid || (demand > 0 && boot_service);
        boot_asked = boot_demand > 0 || blocking_pid;
        if (blocking) boot_demand = std::max(boot_demand, 1);
        for_boot = boot_demand > 0;
        // Of those, the messages from the apps being opened alone (not SpringBoard's).
        if (boot_demand > 0 && nvip > nsys) ipc::queued_at(watch, nwatch, nullptr, vip + nsys, nvip - nsys, &app_demand);
        if (nwatch) ipc::note_job_ports(watch, nwatch, argv && argv[0] && argv[1] ? argv[1] : gpath);
      }
      spawn_gate.lock();
      if (!ensure_proc_budget_before_spawn(gpath, argv, demand, demand_since, boot_demand, app_demand, blocking)) {
        for (char** s = argv; *s; ++s) free(*s);
        for (char** s = envp; *s; ++s) free(*s);
        free(argv);
        free(envp);
        return trap::Sys::fail(d::EAGAIN_);
      }
    }
    if (guest_sigchld_autoreap()) reap_auto_reaped_children();
    shm::Hold h(g->lock);
    pslot = -1;
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.start_abstime = commpage::absolute_time();
    p.start_steady_ns = steady_now_ns();
    if (for_boot) p.boot_keep_ns = p.start_steady_ns + (boot_service ? 20 : 10) * 1000000000LL;
    p.boot_service = boot_service;
    p.boot_asked = boot_asked;
    p.sandboxed = self().sandboxed || spawn_sandbox;
    if (spawn_container[0]) snprintf(p.container, sizeof p.container, "%s", spawn_container);
    else memcpy(p.container, self().container, sizeof p.container);
    if (have_persona) adopt_persona(p, persona);
    self().forks++;
    shm::wake_all(&g->events);
    p.task = slot;
    p.suspend_count = (flags & 0x80) ? 1 : 0;  // POSIX_SPAWN_START_SUSPENDED
    snprintf(p.path, sizeof p.path, "%s", gpath);
    set_comm(p, gpath);
  }

  if (blocking_pid) ipc::start_serving(slot, blocking_pid);
  if (!setexec && self().pid == 1) ipc::note_job_started(argv && argv[0] && argv[1] ? argv[1] : gpath, pid);

  // Port actions: special ports for the child (TASK_BOOTSTRAP_PORT, ...).
  if (pa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(pa) + 4, 4);
    for (int i = 0; i < count && i < 4096; ++i) {  // a job with many services has hundreds (watch ports)
      const uint8_t* act = reinterpret_cast<const uint8_t*>(pa) + 8 + i * 24;
      int type, which;
      uint32_t port;
      memcpy(&type, act, 4);
      memcpy(&port, act + 8, 4);
      memcpy(&which, act + 20, 4);
      ILOG(kLoad, "posix_spawn %s: port action type %d port %#x which %d", gpath, type, port, which);
      if (type == 0) ipc::special_port_set(slot, which, port);          // PSPA_SPECIAL
      else if (type == 2) {                                             // PSPA_AU_SESSION
        uint64_t asid = 0;
        if (ipc::kobject_of(port, &asid) == mig::Kobj::kAuditSession && asid) {
          shm::Hold h(g->lock);
          g->procs[pslot].asid = static_cast<int32_t>(asid);
        }
      } else if (type == 4) ipc::registered_set(slot, which, port);     // PSPA_REGISTERED_PORTS
      else if (type == 3) {}  // PSPA_IMP_WATCHPORTS: importance only (and the budget's demand, above)
      else ILOG(kMissing, "posix_spawn port action type %d", type);
    }
  }

  auto finish = [&](trap::Sys result) {
    for (char** s = argv; *s; ++s) free(*s);
    for (char** s = envp; *s; ++s) free(*s);
    free(argv);
    free(envp);
    return result;
  };
  pid_t host = setexec ? 0 : fork_guest();
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid, 0);
    spawn_gate.release();
    return finish(trap::Sys::fail(d::err(e)));
  }
  if (host > 0) {
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[pslot];
      if (p.used && p.pid == pid) p.host_pid = host;
    }
    spawn_gate.release();
    if (want_setpgroup) {
      trap::Sys pr = proc::setpgid(pid, spawn_pgroup);
      if (pr.err) {
        int32_t want_pgid = spawn_pgroup ? spawn_pgroup : pid;
        if (proc::pgid_of(pid) != want_pgid) {
          ::kill(host, SIGKILL);
          int st = 0;
          while (waitpid(host, &st, 0) < 0 && errno == EINTR) {}
          discard_child(pslot, slot, pid, host);
          return finish(pr);
        }
      }
    }
    if (a[0]) memcpy(reinterpret_cast<void*>(a[0]), &pid, 4);
    ILOG(kTrap, "  posix_spawn %s -> pid %d (host %d, task %d)", gpath, pid, host, slot);
    return finish(trap::Sys::ok());
  }

  // Child (or exec in place).
  if (!setexec) {
    spawn_gate.release();
    g_self = pslot;
    {
      shm::Hold h(g->lock);
      g->procs[pslot].host_pid = getpid();
    }
    ipc::become_task(slot);
    threads::reset_after_fork();
    g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
    g_in_budget_shed.store(false, std::memory_order_relaxed);
    kevent::reset_after_fork();
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    iokit::reset_after_fork();
    trap::reset_sync_after_fork();
    guest_signals_on_fork(current_thread());
    trap::necp_reset(trap::NecpReset::Spawn);
  }
  // File actions.
  bool keep[1025] = {};
  if (fa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(fa) + 4, 4);
    for (int i = 0; i < count && i < 256; ++i) {
      const uint8_t* act = reinterpret_cast<const uint8_t*>(fa) + 8 + i * 1040;
      int type, fd;
      memcpy(&type, act, 4);
      memcpy(&fd, act + 4, 4);
      if (type >= 0 && type <= 3 && (fileport::is_endpoint(fd) || is_image_fd(fd))) continue;
      if (type == 2) {
        int nfd;
        memcpy(&nfd, act + 8, 4);
        if (fileport::is_endpoint(nfd) || is_image_fd(nfd)) continue;
        if (nfd >= 0 && nfd < 1024) keep[nfd] = true;
      } else if (fd >= 0 && fd < 1024 && type != 1) keep[fd] = true;
      // POSIX_SPAWN_SETEXEC keeps this process's kevent state (no reset_after_fork): the
      // descriptor an action closes or replaces is no longer the socket it held back.
      if (type == 1) {
        if (setexec) kevent::socket_gone(fd);
        trap::net_fd_closed(fd);
      }
      switch (type) {
        case 0: {  // OPEN
          int oflag;
          uint16_t mode;
          memcpy(&oflag, act + 8, 4);
          memcpy(&mode, act + 12, 2);
          char hp[path::kMax];
          const char* gpth = reinterpret_cast<const char*>(act + 14);
          if (path::resolve(gpth, !(oflag & (d::O_NOFOLLOW_ | d::O_SYMLINK_)), hp) == 0) {
            int lflags = d::open_flags_to_linux(oflag, hp);
            if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
            int nfd = open(hp, lflags, mode);
            if (nfd >= 0 && nfd != fd) {
              if (dup2(nfd, fd) >= 0) {
                if (setexec) kevent::socket_gone(fd);
                trap::net_fd_closed(fd);
              }
              close(nfd);
            }
          }
          break;
        }
        case 1: close(fd); break;                                      // CLOSE
        case 2: {  // DUP2
          int nfd;
          memcpy(&nfd, act + 8, 4);
          if (dup2(fd, nfd) >= 0 && fd != nfd) {
            if (setexec) kevent::socket_duplicated(fd, nfd);
            trap::net_fd_closed(nfd);
            trap::necp_duplicated(fd, nfd);
          }
          break;
        }
        case 3: { int fl = fcntl(fd, F_GETFD); if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC); break; }
        case 5: path::chdir(reinterpret_cast<const char*>(act + 8)); break;  // CHDIR
        default: ILOG(kMissing, "posix_spawn file action %d", type); break;
      }
    }
  }
  if (flags & 0x4000) {  // CLOEXEC_DEFAULT: descriptors no action named are closed
    for (int fd = 0; fd < 1024; ++fd)
      if (!keep[fd] && fd != kLogFd) {
        if (setexec) kevent::socket_gone(fd);
        trap::net_fd_closed(fd);
        close(fd);
      }
  }
  if (flags & 0x400) (void)proc::setsid();  // POSIX_SPAWN_SETSID
  else if (want_setpgroup && !setexec) (void)proc::setpgid(0, spawn_pgroup);  // also set by the parent
  if (flags & 0x04) {  // POSIX_SPAWN_SETSIGDEF: reset specified signals to SIG_DFL
    guest_signals_reset_default(sigdefault);
  }
  if (flags & 0x08) {  // POSIX_SPAWN_SETSIGMASK: apply signal mask
    guest_signals_set_mask(current_thread(), sigmask);
  }
  if (setexec) note_exec();
  trap::necp_reset(trap::NecpReset::Exec);
  fpac_after_exec();
  exec_image(gpath, argv, envp);
}

// fork(): the child is a copy of this process (the host's fork) with only the calling
// thread, as a new task with an empty port space that inherits the special ports.
// Returns the child's pid and 0 to the parent, and (anything, 1) to the child.
trap::Sys fork() {
  if (!may_fork()) return trap::Sys::fail(d::EPERM_);
  SpawnGateGuard spawn_gate;
  if (g->max_procs > 0) {
    spawn_gate.lock();
    if (!ensure_proc_budget_before_spawn(self().path)) return trap::Sys::fail(d::EAGAIN_);
  }
  if (guest_sigchld_autoreap()) reap_auto_reaped_children();
  int32_t pid;
  int slot, pslot = -1;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.start_abstime = commpage::absolute_time();
    p.start_steady_ns = steady_now_ns();
    p.sandboxed = self().sandboxed;
    memcpy(p.container, self().container, sizeof p.container);
    p.task = slot;
    snprintf(p.path, sizeof p.path, "%s", self().path);
    p.image = self().image;  // the same image, and the descriptor on it is inherited
    memcpy(p.comm, self().comm, sizeof p.comm);
    self().forks++;
    shm::wake_all(&g->events);
  }
  pid_t host = fork_guest();
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid, 0);
    spawn_gate.release();
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    if (p.used && p.pid == pid) p.host_pid = host;
    spawn_gate.release();
    ILOG(kTrap, "  fork -> pid %d (host %d, task %d)", pid, host, slot);
    return trap::Sys::ok(static_cast<uint64_t>(pid), 0);
  }
  spawn_gate.release();
  g_self = pslot;
  {
    shm::Hold h(g->lock);
    g->procs[pslot].host_pid = getpid();
  }
  ipc::become_task(slot);
  threads::reset_after_fork();
  g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
  g_in_budget_shed.store(false, std::memory_order_relaxed);
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  if (ThreadHost* th = current_thread()) {
    th->host_tid = static_cast<int32_t>(gettid());
    th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
    th->reply_port = 0;
    guest_signals_on_fork(th);
  }
  trap::necp_reset(trap::NecpReset::Fork);
  return trap::Sys::ok(static_cast<uint64_t>(pid), 1);
}

// execve(path, argv, envp)
trap::Sys execve(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[0]);
  if (int e = path::resolve(gpath, true, hpath)) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
  char path_copy[1024];
  snprintf(path_copy, sizeof path_copy, "%s", gpath);
  char** argv = copy_strings(a[1]);
  const char* added[17];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[2], added, nadded);
  // Other threads of the old image end with it (exec keeps only the calling thread).
  stay_if_ending();
  threads::kill_others();
  threads::reset_after_fork();
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  note_exec();
  trap::necp_reset(trap::NecpReset::Exec);
  fpac_after_exec();
  exec_image(path_copy, argv, envp);
}

// The identity the calling thread has assumed (settid), if any: that of the process whose
// pid is t_assumed_by. A fork's child (another pid) acts as its process again: XNU takes
// the child's credentials from the process, not from the forking thread.
static thread_local int32_t t_assumed_by;  // 0: none
static thread_local Cred t_cred;

static bool assumed() { return t_assumed_by && t_assumed_by == self().pid; }

Cred& cred() { return assumed() ? t_cred : self().cred; }

bool assumed_identity() { return assumed(); }

void thread_identity_slots(int32_t** assumed_by, void** cred) {
  *assumed_by = &t_assumed_by;
  *cred = &t_cred;
}

int assume_identity(uint32_t uid, uint32_t gid) {
  if (self().cred.euid != 0) return d::EPERM_;
  if (uid == kAuthIdNone) {
    if (!assumed()) return d::EPERM_;
    t_assumed_by = 0;
    return 0;
  }
  if (assumed()) return d::EPERM_;
  t_cred = {uid, uid, uid, gid, gid, gid};
  t_assumed_by = self().pid;
  return 0;
}

// The Sandbox policy. Profiles are not evaluated here, so nothing is ever denied; what is
// kept is whether a process has had one applied, which programs ask about themselves
// (sandbox_check with no operation) and some insist on.
void set_sandboxed() { self().sandboxed = true; }

bool sandboxed(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->sandboxed;
}

void set_container(int32_t pid, const char* path) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p) return;
  if (path && path[0]) snprintf(p->container, sizeof p->container, "%s", path);
  else p->container[0] = 0;
}

void issue_container(int32_t pid, const char* path) {
  if (pid <= 0 || path[0] != '/' || strlen(path) >= sizeof(Proc::pending_container)) return;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (p) snprintf(p->pending_container, sizeof p->pending_container, "%s", path);
}

void consume_container(const char* path) {
  shm::Hold h(g->lock);
  Proc& p = self();
  if (!p.pending_container[0] || strcmp(path, p.pending_container)) return;
  snprintf(p.container, sizeof p.container, "%s", p.pending_container);
  p.pending_container[0] = 0;
}

bool container_of_pid(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || !p->container[0]) return false;
  snprintf(out, cap, "%s", p->container);
  return true;
}

uint32_t persona_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return kNoPersona;
  if (p->persona == kNoPersona && identity::watch()) return kSystemPersona;
  return p->persona;
}

int32_t asid() {
  int32_t v = self().asid;
  return v ? v : 100000;
}

void set_asid(int32_t id) {
  shm::Hold h(g->lock);
  self().asid = id ? id : 100000;
}

int32_t asid_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && p->asid) ? p->asid : 100000;
}

bool cred_of_pid(int32_t pid, Cred* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *out = p->cred;
  return true;
}

int host_pids(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0 && n < cap) out[n++] = p.host_pid;
  return n;
}

int guest_pids(int32_t (&out)[kMaxProcs]) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && (p.host_pid > 0 || p.swapped)) out[n++] = p.pid;
  return n;
}

int32_t host_pid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->host_pid : -1;
}

bool is_named(int32_t pid, const char* name) {
  shm::Hold h(g->lock);
  const Proc* p = by_pid(pid);
  return p && base_name(p->path) == name;
}

void record_net(bool tcp, bool send, bool loopback, uint64_t bytes, uint64_t packets) {
  if (!g) return;
  auto& t = g->transfers;
  if (loopback) {
    (send ? t.lo_sent : t.lo_received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.lo_packets_out : t.lo_packets_in).fetch_add(packets, std::memory_order_relaxed);
  } else {
    (send ? t.sent : t.received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.packets_out : t.packets_in).fetch_add(packets, std::memory_order_relaxed);
  }
  Proc& p = self();
  if (tcp) {
    __atomic_fetch_add(send ? &p.tcp_tx_bytes : &p.tcp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.tcp_tx_packets : &p.tcp_rx_packets, packets, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(send ? &p.udp_tx_bytes : &p.udp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.udp_tx_packets : &p.udp_rx_packets, packets, __ATOMIC_RELAXED);
  }
}

int snapshot_net(NetSnapshot* out, int max_out) {
  if (!g || max_out <= 0) return 0;
  shm::Hold h(g->lock);
  int n = 0;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    uint64_t trxb = __atomic_load_n(&p.tcp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t ttxb = __atomic_load_n(&p.tcp_tx_bytes, __ATOMIC_RELAXED);
    uint64_t urxb = __atomic_load_n(&p.udp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t utxb = __atomic_load_n(&p.udp_tx_bytes, __ATOMIC_RELAXED);
    if (!(trxb | ttxb | urxb | utxb)) continue;
    if (n >= max_out) break;
    auto& s = out[n++];
    s.pid = p.pid;
    s.uid = p.cred.euid;
    memcpy(s.comm, p.comm, sizeof s.comm);
    s.tcp_rx_bytes = trxb;
    s.tcp_tx_bytes = ttxb;
    s.tcp_rx_packets = __atomic_load_n(&p.tcp_rx_packets, __ATOMIC_RELAXED);
    s.tcp_tx_packets = __atomic_load_n(&p.tcp_tx_packets, __ATOMIC_RELAXED);
    s.udp_rx_bytes = urxb;
    s.udp_tx_bytes = utxb;
    s.udp_rx_packets = __atomic_load_n(&p.udp_rx_packets, __ATOMIC_RELAXED);
    s.udp_tx_packets = __atomic_load_n(&p.udp_tx_packets, __ATOMIC_RELAXED);
  }
  return n;
}

uint64_t start_abstime_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && !p->exited) ? p->start_abstime : 0;
}

trap::Sys setsid() {
  pid_t r = ::setsid();
  if (r < 0) {
    // Allow best-effort fallback only when the first guest process (pid 1) inherited host
    // process-group leadership from its launcher; real forked children get POSIX EPERM if
    // already a process group leader.
    shm::Hold h(g->lock);
    if (self().pid != 1 && self().pgid == self().pid) return trap::Sys::fail(d::EPERM_);
    self().sid = self().pid;
    self().pgid = self().pid;
    self().host_pgid = static_cast<int32_t>(::getpgrp());
    return trap::Sys::ok(static_cast<uint64_t>(self().pid));
  }
  shm::Hold h(g->lock);
  self().sid = self().pid;
  self().pgid = self().pid;
  self().host_pgid = static_cast<int32_t>(r);
  return trap::Sys::ok(static_cast<uint64_t>(self().pid));
}

trap::Sys getsid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->sid ? p->sid : kProcessGroup));
}

trap::Sys setpgid(int32_t gpid, int32_t gpgid) {
  if (gpid < 0 || gpgid < 0) return trap::Sys::fail(d::EINVAL_);
  int32_t target_gpid = gpid ? gpid : self().pid;
  int32_t target_gpgid = gpgid ? gpgid : target_gpid;
  pid_t target_hpid = -1;
  pid_t target_hpgid = -1;
  {
    shm::Hold h(g->lock);
    Proc* target = by_pid(target_gpid);
    if (!target || target->exited) return trap::Sys::fail(d::ESRCH_);
    // The first guest process can lead a session without leading its host's.
    if (target->sid == target->pid) return trap::Sys::fail(d::EPERM_);
    target_hpid = target->host_pid;
    if (target_gpgid == target_gpid) {
      target_hpgid = target->host_pid;
    } else {
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == target_gpgid && p.sid == target->sid && p.host_pgid > 0) {
          target_hpgid = p.host_pgid;
          break;
        }
      }
      if (target_hpgid <= 0) {
        Proc* leader = by_pid(target_gpgid);
        if (leader && !leader->exited && leader->sid == target->sid && leader->host_pid > 0)
          target_hpgid = leader->host_pid;
      }
      if (target_hpgid <= 0) return trap::Sys::fail(d::EPERM_);
    }
  }
  if (::setpgid(target_hpid, target_hpgid) != 0) return trap::Sys::fail(d::err(errno));
  shm::Hold h(g->lock);
  if (Proc* target = by_pid(target_gpid)) {
    target->pgid = target_gpgid;
    target->host_pgid = static_cast<int32_t>(target_hpgid);
  }
  return trap::Sys::ok();
}

trap::Sys getpgid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->pgid ? p->pgid : kProcessGroup));
}

int32_t pgid_of(int32_t gpid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  return (p && p->pgid) ? p->pgid : kProcessGroup;
}

int32_t host_pgid_of_guest(int32_t guest_pgid) {
  if (guest_pgid <= 0) return -1;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.pgid == guest_pgid && p.host_pgid > 0) return p.host_pgid;
  Proc* leader = by_pid(guest_pgid);
  if (leader && !leader->exited && leader->host_pid > 0) return leader->host_pid;
  return -1;
}

int32_t guest_pgid_of_host(int32_t host_pgid) {
  if (host_pgid <= 0) return kProcessGroup;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  for (const auto& p : g->procs)
    if (p.used && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  if (Proc* leader = by_host_pid(host_pgid)) return leader->pgid ? leader->pgid : leader->pid;
  return kProcessGroup;
}

int32_t guest_pid_of(int32_t host_pid) {
  shm::Hold h(g->lock);
  Proc* p = by_host_pid(host_pid);
  return p ? p->pid : -1;
}

int32_t guest_pid_of_signal_safe(int32_t host_pid) {
  if (!g || host_pid <= 0) return -1;
  for (int i = 0; i < kMaxProcs; ++i) {
    if (!__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE)) continue;
    if (__atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid) {
      int32_t pid = __atomic_load_n(&g->procs[i].pid, __ATOMIC_RELAXED);
      if (__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid)
        return pid;
    }
  }
  return -1;
}

bool take_child_exited() {
  return g && __atomic_exchange_n(&self().child_exited, 0, __ATOMIC_ACQ_REL) != 0;
}

void reap_auto_reaped_children() {
  int st = 0;
  for (;;) {
    pid_t r = waitpid(-1, &st, WNOHANG);
    if (r <= 0) break;
    int32_t out_pid = 0;
    int reap_task = -1;
    {
      shm::Hold h(g->lock);
      Proc* p = by_host_pid(r);
      if (p) {
        out_pid = p->pid;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          p->exited = true;
          p->used = false;
          reap_task = take_task(*p);
        }
      }
    }
    if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);
    if (WIFEXITED(st) || WIFSIGNALED(st)) torch::release_process(static_cast<int32_t>(r));
  }
}

// wait4(pid, status*, options, rusage*)
trap::Sys wait4(trap::Ctx& c, const uint64_t* a) {
  const bool autoreap = guest_sigchld_autoreap();
  if (autoreap) reap_auto_reaped_children();
  int32_t gpid = static_cast<int32_t>(a[0]);
  pid_t hpid = -1;
  if (gpid > 0) {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p || p->ppid != self().pid) return trap::Sys::fail(d::ECHILD_);
    hpid = p->host_pid;
    if (hpid <= 0) {
      // Swapped out: no host process to wait for. It has ended only if its restore failed.
      if (!p->exited) {
        if (static_cast<int>(a[2]) & WNOHANG) return trap::Sys::ok(0);
        return trap::Sys::fail(d::EINTR_);  // (the guest waits again; launchd waits on EVFILT_PROC)
      }
      const int dst = p->status;
      p->used = false;
      if (a[1]) memcpy(reinterpret_cast<void*>(a[1]), &dst, 4);
      if (a[3]) memset(reinterpret_cast<void*>(a[3]), 0, 144);
      return trap::Sys::ok(static_cast<uint64_t>(gpid));
    }
  }
  int options = static_cast<int>(a[2]) & (WNOHANG | WUNTRACED);
  for (;;) {
    int st = 0;
    pid_t r;
    do {
      r = waitpid(hpid, &st, options);
      if (r < 0 && errno == EINTR && guest_signal_has_pending(c.th))
        return trap::Sys::fail(d::EINTR_);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return trap::Sys::fail(d::err(errno));
    if (r == 0) return trap::Sys::ok(0);
    int32_t out_pid = 0;
    int reap_task = -1;
    {
      shm::Hold h(g->lock);
      Proc* p = by_host_pid(r);
      if (p) {
        out_pid = p->pid;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          p->exited = true;
          p->used = false;
          reap_task = take_task(*p);
        }
      }
    }
    if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);  // when the child could not (killed)
    if (WIFEXITED(st) || WIFSIGNALED(st)) torch::release_process(static_cast<int32_t>(r));
    if (!out_pid) continue;  // a host child that is no guest process (swap_in.cpp's)
    if (autoreap && (WIFEXITED(st) || WIFSIGNALED(st))) continue;
    int dst = wait_status_to_darwin(st);
    if (a[1]) memcpy(reinterpret_cast<void*>(a[1]), &dst, 4);
    if (a[3]) memset(reinterpret_cast<void*>(a[3]), 0, 144);
    return trap::Sys::ok(static_cast<uint64_t>(out_pid));
  }
}

// kill(pid, signum, posix)
trap::Sys kill(trap::Ctx& c, const uint64_t* a) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  int sig = darwin_signal_to_linux(static_cast<int>(a[1]));
  if (gpid == -1) {
    ILOG(kMissing, "kill to all processes (-1)");
    return trap::Sys::ok();
  }
  if (gpid <= 0) {
    // Signal a guest process group: gpid == 0 targets self's group; gpid < -1 targets -gpid.
    // Deliver individually to live guest host_pids in the group so host processes are never hit.
    int32_t target_gpgid = (gpid == 0) ? self().pgid : -gpid;
    pid_t targets[kMaxProcs];
    int ntargets = 0;
    {
      shm::Hold h(g->lock);
      for (auto& p : g->procs) {
        if (!p.used || p.exited || p.pgid != target_gpgid || p.host_pid <= 0) continue;
        if (sig == SIGCONT && p.suspend_count > 0) {
          __atomic_store_n(&p.suspend_count, 0, __ATOMIC_RELEASE);
          shm::wake_all(&p.suspend_seq);
        }
        if (p.pid == self().pid && sig != 0 && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT &&
            !guest_signal_is_caught(static_cast<int>(a[1])))
          continue;
        targets[ntargets++] = p.host_pid;
      }
    }
    if (ntargets == 0) return trap::Sys::fail(d::ESRCH_);
    if (sig == 0) return trap::Sys::ok();
    int sent = 0;
    int last_err = 0;
    for (int i = 0; i < ntargets; ++i) {
      if (::kill(targets[i], sig) == 0) ++sent;
      else last_err = errno;
    }
    if (sent == 0 && last_err) return trap::Sys::fail(d::err(last_err));
    return trap::Sys::ok();
  }
  pid_t hpid;
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p) return trap::Sys::fail(d::ESRCH_);
    hpid = p->host_pid;
  }
  if (sig == 0) return trap::Sys::ok();
  if (sig == SIGCONT) {
    // Also releases a child held by POSIX_SPAWN_START_SUSPENDED.
    Proc* p;
    {
      shm::Hold h(g->lock);
      p = by_pid(gpid);
    }
    if (p && p->suspend_count > 0) {
      __atomic_store_n(&p->suspend_count, 0, __ATOMIC_RELEASE);
      shm::wake_all(&p->suspend_seq);
    }
  }
  if (gpid == self().pid && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT &&
      !guest_signal_is_caught(static_cast<int>(a[1]))) {
    ILOG(kMissing, "kill(self, %d): guest signal has no handler", static_cast<int>(a[1]));
    return trap::Sys::ok();
  }
  if (hpid <= 0) {
    // Swapped out (swap_in.cpp): SIGKILL ends it where it is; any other signal waits in its
    // Proc and brings it back, which raises it again.
    if (sig == SIGKILL) {
      swap_lost(gpid);
      logf("ikernel: kill(%d, SIGKILL): swapped out; ended there", gpid);
      return trap::Sys::ok();
    }
    int task = -1;
    {
      shm::Hold h(g->lock);
      Proc* p = by_pid(gpid);
      if (p && p->swapped && sig > 0 && sig <= 64) {
        p->swap_sigs |= 1ull << (sig - 1);
        task = p->task;
      }
    }
    if (task >= 0) ipc::task_set_wanted(task);
    return trap::Sys::ok();
  }
  if (sig == SIGKILL && gpid != self().pid) {
    char who[256] = "?";
    {
      shm::Hold h(g->lock);
      for (const auto& p : g->procs)
        if (p.used && p.pid == gpid) snprintf(who, sizeof who, "%s", p.path);
    }
    logf("ikernel: kill: pid %d (%s) sends SIGKILL to pid %d (%s)", self().pid, g_exe_path, gpid, who);
  }
  if (::kill(hpid, sig) != 0) return trap::Sys::fail(d::err(errno));
  if (sig == SIGKILL) {
    // Its parent looks for dead children when the process events change: tell it once
    // the process is gone (a moment; not waited for longer).
    for (int i = 0; i < 50; ++i) {
      char path[40], buf[128];
      snprintf(path, sizeof path, "/proc/%d/stat", hpid);
      int fd = open(path, O_RDONLY | O_CLOEXEC);
      if (fd < 0) break;
      ssize_t n = read(fd, buf, sizeof buf - 1);
      close(fd);
      if (n <= 0) break;
      buf[n] = 0;
      const char* paren = strrchr(buf, ')');
      if (paren && (paren[2] == 'Z' || paren[2] == 'X')) break;
      usleep(2000);
    }
    shm::wake_all(&g->events);
  }
  return trap::Sys::ok();
}

bool path_of(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (out && cap) snprintf(out, cap, "%s", p->path);
  return true;
}

bool image_of(int32_t pid, char* path, size_t cap, ExecImage* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (path && cap) snprintf(path, cap, "%s", p->path);
  *out = p->image;
  out->host_pid = p->host_pid;  // a fork's child holds the descriptor its parent did
  return true;
}

bool is_image_fd(int fd) { return fd >= 0 && fd == g_image_fd; }

int32_t ppid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->ppid : -1;
}

bool info_of_pid(int32_t pid, Info* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  memcpy(out->comm, p->comm, sizeof out->comm);
  out->ppid = p->ppid;
  out->cred = p->cred;
  out->exited = p->exited;
  return true;
}

trap::Sys getppid() { return trap::Sys::ok(static_cast<uint64_t>(self().ppid)); }

trap::Sys suspend_resume(int32_t pid, bool suspend) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return trap::Sys::fail(d::ESRCH_);
  if (suspend) {
    __atomic_add_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
  } else if (p->suspend_count > 0) {
    __atomic_sub_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
    shm::wake_all(&p->suspend_seq);
  }
  return trap::Sys::ok();
}

int task_suspend_resume(int task, bool suspend) {
  int32_t pid = -1;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs)
      if (p.used && !p.exited && p.task == task) pid = p.pid;
    if (pid < 0) return 4;
  }
  trap::Sys r = suspend_resume(pid, suspend);
  return r.err ? 4 : 0;
}

void give_restore_place();

// A restore child is a host process like any other, and the host's cap counts it: it takes a
// place in the budget first, never the last one (a spawn at the hard cap would have none). With
// none free it makes room as a spawn at the cap does (an idle daemon shed, never `keep_pid`, the
// process being swapped), and waits up to 2 s for it to be reaped.
bool take_restore_place(int32_t keep_pid, int tries, long long waited_ms) {
  if (!g) return false;
  if (g->max_procs > 0 && !ipc::serves_blocking(keep_pid)) {
    // The slots kept for an alarm that rings (see ensure_proc_budget_before_spawn): the keyboard and the
    // wallpaper, swapped out to make them, were back in 1 to 6 s later. The swapper asks again, and has them back
    // once the alarm is heard.
    shm::Hold h(g->lock);
    const Proc* p = by_pid(keep_pid);
    const std::string_view base = p ? base_name(p->path) : std::string_view();
    int live = g->restoring;
    for (const auto& q : g->procs) live += q.used && !q.exited && !q.swapped;
    if (p && live >= g->max_procs + 2 - kAlarmRoom && alarm_rings_locked(steady_now_ns()) &&
        !(in_name_list(kAlarmYields, base) && alarm_sound_locked(steady_now_ns()) == AlarmSound::kHeard) &&
        !opens_in_front(p->path) && base != "UserEventAgent" && !in_name_list(kAlarmPrograms, base) &&
        !in_name_list(kSoundPrograms, base) && (base == "wifid" || !in_name_list(kAlarmAskedPrograms, base)))
      return false;
  }
  auto try_take = [] {
    shm::Hold h(g->lock);
    if (g->max_procs > 0) {
      int live = g->restoring;
      for (const auto& p : g->procs) live += p.used && !p.exited && !p.swapped;
      if (live + 1 >= g->max_procs + 2) return false;
    }
    ++g->restoring;
    return true;
  };
  if (try_take()) return true;
  auto mark = [keep_pid](bool on) {
    shm::Hold h(g->lock);
    for (auto& p : g->procs)
      if (p.used && p.pid == keep_pid) p.swap_keep = on;
  };
  // Claimed first, then made room for: a spawn waiting for a free slot counts the claim (in
  // count_live_procs) and goes on waiting, instead of taking the slot the shed frees.
  int claims;
  {
    shm::Hold h(g->lock);
    claims = ++g->restoring;
  }
  auto room = [] {
    shm::Hold h(g->lock);
    int live = g->restoring;
    for (const auto& p : g->procs) live += p.used && !p.exited && !p.swapped;
    return live <= g->max_procs + 2;  // the claim included: at most the hard cap
  };
  mark(true);
  bool took = false;
  // Wanted by SpringBoard, backboardd or an app opening: room is made as for them.
  const int64_t vip_in = ipc::vip_in_ns(keep_pid);
  // Until it is back: 30 s after the last message liveactivitiesd was no longer asked for, and came back 43 s
  // later by chance, with SpringBoard's main thread behind it (through bluetoothd) for 47 s (APK 648).
  const bool for_vip = vip_in > 0 && steady_now_ns() - vip_in < 30000000000LL + waited_ms * 1000000LL;
  // Or by one of the services those wait for (chronod asked PowerLog's, swapped out a second before,
  // and SpringBoard waited for chronod: 60 s without a place): as its start would, it takes one.
  // Or while an alarm rings (see ensure_proc_budget_before_spawn): ClockAngel, swapped out just before a
  // timer ended, waited 24 s for a place, and its alert never showed.
  // Once the alert is up its sound's programs do not give way to it any more: for UserEventAgent's next timer
  // mediaplaybackd was swapped out 17 s into the ringing, and nothing was heard.
  // What gave way to the alarm takes its slot back from what the alarm has asked and drawn with (yielded).
  bool rings, alert = false, ring = false, yielded = false;
  // Once the first app has opened, what those wait for makes room as an app does: manageddeviced at once, as its
  // start would, any other after 3 s. Swapped out rather than ended, manageddeviced had no place for 15 s after a
  // tap in the mean, and 97 s at worst (APKs 621 to 625).
  // Before that, after 8 tries: nothing was to be shed for liveactivitiesd above, as every other program had
  // messages waiting.
  bool launch = false, screen = false;
  {
    shm::Hold h(g->lock);
    rings = alarm_rings_locked(steady_now_ns());
    if (const Proc* q = by_pid(keep_pid); q && for_vip) {
      launch = !rings && (booting() ? tries >= 8
                                    : tries >= 3 || in_name_list(kLaunchPrograms, base_name(q->path)));
      screen = in_name_list(kScreenPrograms, base_name(q->path));
    }
    const bool shown = rings && alarm_shown_locked(steady_now_ns());
    const Proc* p = by_pid(keep_pid);
    alert = rings && !shown && p && in_name_list(kAlarmPrograms, base_name(p->path));
    // Woken by its timer, which nobody is seen to wait for, UserEventAgent had no place for 32 s, and only
    // then told launchd that a timer was due.
    alert = alert || (!booting() && !shown && p && base_name(p->path) == "UserEventAgent");
    // The sound's own whoever asks: mediaparserd, wanted by a player just started, waited 32 s for a place.
    // And what those ask: containermanagerd_system, wanted by linkd, which SpringBoard waited for, had none
    // for as long as the alert was up, and nothing was heard (1 ring of 11 on APK 619).
    ring = alert || (rings && p &&
                     (in_name_list(kSoundPrograms, base_name(p->path)) ||
                      (in_name_list(kAlarmAskedPrograms, base_name(p->path)) &&
                       !in_name_list(kAlarmRoutePrograms, base_name(p->path))) ||
                      (for_vip && !in_name_list(kAlarmYields, base_name(p->path)) &&
                       !(shown && base_name(p->path) == "wifid"))));
    // Whoever asks: with SpringBoard's requests alone it came back after the sound only (2 timers of 2 on APK 669).
    // It still does where all the slots serve the alert (2 of 3 on APK 670).
    yielded = rings && p && in_name_list(kAlarmYields, base_name(p->path)) &&
              alarm_sound_locked(steady_now_ns()) == AlarmSound::kHeard;
  }
  const bool blocking = ipc::serves_blocking(keep_pid) || ring || screen;
  if (blocking) logf("ikernel: proc-budget: pid %d is wanted back, holding the screen up", keep_pid);
  else if (for_vip) logf("ikernel: proc-budget: pid %d is wanted back by a process the person waits on", keep_pid);
  else if (yielded && tries % 10 == 0)
    logf("ikernel: proc-budget: pid %d gave way to the alarm, which is heard now: it asks for its slot again", keep_pid);
  t_app_spawn = blocking || launch;
  t_boot_starved = blocking || (launch && tries >= 3);
  t_blocking = blocking;
  t_alert_spawn = alert;
  t_ring_spawn = ring || yielded;
  t_no_swap_shed = true;
  // What room() asks and no more: the shed counts the processes alone, without the claims.
  const bool person = for_vip || blocking || yielded;
  const int shed = shed_for_proc_budget(g->max_procs + 2 - claims, true, true, person, person);
  t_no_swap_shed = false;
  t_app_spawn = t_boot_starved = t_blocking = t_alert_spawn = t_ring_spawn = false;
  if (shed > 0) {
    for (int waited = 0; waited < 2000 && !took; waited += 50) {
      if (self().pid == 1) poll_children_status();
      took = room();
      if (!took) {
        struct timespec ts = {0, 50 * 1000 * 1000};
        nanosleep(&ts, nullptr);
      }
    }
  }
  mark(false);
  if (!took) give_restore_place();
  return took;
}

// The audio server wrote sound for the speaker (some 100 times a second while there is any).
void note_speaker_sound() {
  if (!g) return;
  const int64_t now = steady_now_ns();
  if (now - g->sound_ns.load(std::memory_order_relaxed) >= kSoundPauseNs)
    g->sound_from_ns.store(now, std::memory_order_relaxed);
  g->sound_ns.store(now, std::memory_order_relaxed);
}

void give_restore_place() {
  shm::Hold h(g->lock);
  if (g->restoring > 0) --g->restoring;
}

// ---- process swapping (swap_in.cpp) ---------------------------------------------------------

// The swapping process, just before it exits: it has no host process from now on. Its old host
// process is then no guest process to launchd's waits and to the budget.
void swap_mark_out(const int32_t* mem, int nmem) {
  shm::Hold h(g->lock);
  Proc& p = self();
  p.nswap_mem = std::min(nmem, kSwapMem);
  for (int k = 0; k < p.nswap_mem; ++k) p.swap_mem[k] = mem[k];
  p.swapped = true;
  p.swap_keep = false;
  p.swap_asked_ns = 0;
  p.budget_shed_ns = 0;
  if (p.image.host_pid == p.host_pid) p.image.host_pid = -1;
  p.host_pid = 0;
  p.swap_sigs = 0;
  ipc::task_set_swapped(p.task, true);
}

// The swapping process stays (refused, no freeze, memory changed): the budget kills it instead
// for a while rather than asking again.
void swap_note_refused() {
  shm::Hold h(g->lock);
  self().swap_refused_ns = steady_now_ns();
  self().swap_asked_ns = 0;
  self().budget_shed_ns = 0;  // it stays: no longer room being made
}

// A restore child becomes process `pid`: its slot, its host pid; the place in the budget it
// took as a restore child is now the process's own. Returns its task (-1: not swapped out).
int swap_become(int32_t pid, uint64_t* sigs) {
  int slot = -1, task = -1;
  *sigs = 0;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (p.used && p.pid == pid && p.swapped && !p.exited) {
        slot = k;
        task = p.task;
        p.host_pid = getpid();
        *sigs = p.swap_sigs;
        p.swap_sigs = 0;
        if (p.image.host_pid == -1 && p.image.fd >= 0) p.image.host_pid = getpid();  // (same descriptor number)
        p.swapped = false;
        // Brought back because it is wanted: the budget gives it the grace of a new process.
        p.start_steady_ns = steady_now_ns();
        p.came_back = true;
        p.budget_busy_ns = 0;
        if (g->restoring > 0) --g->restoring;
        break;
      }
    }
  }
  if (slot < 0) return -1;
  ipc::task_set_swapped(task, false);
  g_self = slot;
  char comm[sizeof g->procs[slot].comm];
  {
    shm::Hold h(g->lock);
    snprintf(g_exe_path, sizeof g_exe_path, "%s", g->procs[slot].path);
    memcpy(comm, g->procs[slot].comm, sizeof comm);
  }
  comm[sizeof comm - 1] = 0;
  prctl(PR_SET_NAME, comm, 0, 0, 0);  // as at exec (threads started after take it)
  g_ending.store(0, std::memory_order_relaxed);
  g_in_budget_shed.store(false, std::memory_order_relaxed);
  return task;
}

// A swapped-out process that cannot come back: it ends as killed, and its parent hears of it.
void swap_lost(int32_t pid) {
  int task = -1;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs)
      if (p.used && p.pid == pid && p.swapped && !p.exited) {
        p.swapped = false;
        p.exited = true;
        p.status = 9;  // as SIGKILL
        task = take_task(p);
      }
  }
  if (task >= 0) ipc::task_destroy(task, pid);
  shm::wake_all(&g->events);
}

int swapped_mem(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (const auto& p : g->procs)
    if (p.used && p.swapped && !p.exited)
      for (int k = 0; k < p.nswap_mem && n < cap; ++k) out[n++] = p.swap_mem[k];
  return n;
}

bool any_swapped() {
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && p.swapped && !p.exited) return true;
  return false;
}

// The task slot of a swapped-out process (-1: none).
int swapped_task(int32_t pid) {
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && p.pid == pid && p.swapped && !p.exited) return p.task;
  return -1;
}

}  // namespace idroid::proc

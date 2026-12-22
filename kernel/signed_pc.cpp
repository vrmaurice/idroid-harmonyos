// SPDX-License-Identifier: GPL-3.0-or-later

#include "signed_pc.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <initializer_list>

#include "log.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"

namespace idroid::signed_pc {
namespace {

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

// A small /proc file whole, with raw calls (this runs beside threads that fork: no stdio).
bool read_file(const char* path, char* buf, size_t cap) {
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  size_t at = 0;
  for (ssize_t n; at < cap - 1 && (n = read(fd, buf + at, cap - 1 - at)) > 0;) at += static_cast<size_t>(n);
  close(fd);
  buf[at] = '\0';
  return at > 0;
}

int nudge(int32_t pid, int sig) {
  char path[64];
  snprintf(path, sizeof path, "/proc/%d/task", pid);
  const int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return 0;
  int sent = 0;
  char buf[2048], status[4096];
  for (long n; (n = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0;) {
    for (long at = 0; at < n;) {
      uint16_t len;  // linux_dirent64: ino, off, reclen (u16 at 16), type, name (at 19)
      memcpy(&len, buf + at + 16, 2);
      const int tid = atoi(buf + at + 19);
      at += len;
      if (tid <= 0) continue;
      snprintf(path, sizeof path, "/proc/%d/task/%d/status", pid, tid);
      // Not to a thread that blocks it (ikernel's own): it would only queue there.
      if (!read_file(path, status, sizeof status) || !runs_and_takes(status, sig)) continue;
      if (syscall(SYS_tgkill, pid, tid, sig) == 0) ++sent;
    }
  }
  close(fd);
  return sent;
}

bool faults_of(int32_t pid, uint64_t* out) {
  char path[40], stat[1024];
  snprintf(path, sizeof path, "/proc/%d/stat", pid);
  return read_file(path, stat, sizeof stat) && stat_field(stat, 10, out);  // minflt
}

struct Shared {
  std::atomic<uint32_t> rescues{0};
};
Shared* g_shared;

void* watch_main(void* arg) {
  const int delay_s = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  if (delay_s > 0) sleep(static_cast<unsigned>(delay_s));
  static Watch watch;
  static int32_t pids[proc::kMaxProcs];
  uint32_t rescues = 0;
  int64_t quick_until = 0;
  while (true) {
    const int64_t now = monotonic_ns();
    const int n = proc::host_pids(pids, proc::kMaxProcs);
    watch.look(pids, n, now, kSuspendSignal);
    // A boot whose keys give such a pointer has many processes stop at it, once or more each:
    // they wait a tenth as long.
    if (const uint32_t r = g_shared->rescues.load(std::memory_order_relaxed); r != rescues) {
      rescues = r;
      quick_until = now + 30 * 1000000000ll;
    }
    const long ms = now < quick_until ? 100 : 1000;
    const timespec ts{ms / 1000, ms % 1000 * 1000000};
    nanosleep(&ts, nullptr);
  }
  return nullptr;
}

// PACIA of `ptr` with modifier 0.
uint64_t sign_a_zero(uint64_t ptr) {
  register uint64_t x16 asm("x16") = ptr;
  register uint64_t x17 asm("x17") = 0;
  asm volatile(".inst 0xdac10230" : "+r"(x16) : "r"(x17));  // PACIA X16, X17
  return x16;
}

// try_branch's: what the handlers saw.
volatile sig_atomic_t g_signal;
volatile uint64_t g_pc;
void on_branch_signal(int sig, siginfo_t*, void* ucv) {
  auto& m = static_cast<ucontext_t*>(ucv)->uc_mcontext;
  if (!g_signal) {
    g_signal = sig;
    g_pc = m.pc;
  }
  m.pc &= kAddress;  // an ordinary pc of this program (linked below 2^39) stays as it is
}

}  // namespace

bool cpu_time(int32_t pid, int64_t* out) {
  // The process's CPU clock (clock_getcpuclockid's, without its extra call to check the pid).
  const clockid_t clock = static_cast<clockid_t>((~static_cast<uint32_t>(pid) << 3) | 2);
  timespec ts;
  if (clock_gettime(clock, &ts) == 0) {
    *out = ts.tv_sec * 1000000000ll + ts.tv_nsec;
    return true;
  }
  // No such process, or a host without these clocks: utime and stime, in clock ticks.
  char path[40], stat[1024];
  snprintf(path, sizeof path, "/proc/%d/stat", pid);
  uint64_t user, system;
  if (!read_file(path, stat, sizeof stat) || !stat_field(stat, 14, &user) || !stat_field(stat, 15, &system)) return false;
  *out = static_cast<int64_t>(user + system) * (1000000000ll / sysconf(_SC_CLK_TCK));
  return true;
}

bool stat_field(const char* stat, int number, uint64_t* out) {
  const char* q = strrchr(stat, ')');  // the name may hold spaces and parentheses
  if (!q) return false;
  // After ")": state (field 3), and so on.
  for (int field = 2; field < number; ++field) {
    q = strchr(q, ' ');
    if (!q) return false;
    ++q;
  }
  char* end;
  *out = strtoull(q, &end, 10);
  return end != q;
}

bool runs_and_takes(const char* status, int sig) {
  const char* s = strstr(status, "\nState:");
  if (!s) return false;
  s += 7;
  while (*s == ' ' || *s == '\t') ++s;
  if (*s != 'R') return false;
  const char* b = strstr(status, "\nSigBlk:");
  return b && !(strtoull(b + 8, nullptr, 16) >> (sig - 1) & 1);
}

int Watch::look(const int32_t* pids, int n, int64_t now_ns, int sig) {
  const int64_t passed = now_ns - at_ns_;
  Seen now[kMax], busy[kMax];
  int nnow = 0, nbusy = 0, sent = 0;
  for (int i = 0; i < n && nnow < kMax; ++i) {
    int64_t cpu;
    if (!cpu_time(pids[i], &cpu)) continue;
    now[nnow++] = {pids[i], cpu};
    int64_t before = 0;  // (one started since the last look)
    for (int k = 0; k < nseen_; ++k)
      if (seen_[k].pid == pids[i]) before = seen_[k].count;
    uint64_t faults;
    if (cpu - before >= passed / kBusyPart && faults_of(pids[i], &faults))
      busy[nbusy++] = {pids[i], static_cast<int64_t>(faults)};
  }
  memcpy(seen_, now, sizeof(Seen) * static_cast<size_t>(nnow));
  nseen_ = nnow;
  at_ns_ = now_ns;
  if (!nbusy) return 0;
  const int64_t from = monotonic_ns();
  const timespec ts{0, 20 * 1000000};
  nanosleep(&ts, nullptr);
  for (int i = 0; i < nbusy; ++i) {
    uint64_t faults;
    if (!faults_of(busy[i].pid, &faults)) continue;
    const uint64_t us = static_cast<uint64_t>(monotonic_ns() - from) / 1000;
    if ((faults - static_cast<uint64_t>(busy[i].count)) * 1000000 >= kFaultRate * us) sent += nudge(busy[i].pid, sig);
  }
  return sent;
}

void init() { g_shared = shm::make<Shared>(); }

void start_watch(int delay_s) {
  pthread_t t;
  if (create_host_thread(&t, nullptr, watch_main, reinterpret_cast<void*>(static_cast<intptr_t>(delay_s))) != 0) {
    logf("ikernel: signed pc: no thread to watch for stuck branches");
    return;
  }
  pthread_detach(t);
}

void rescued() {
  if (g_shared) g_shared->rescues.fetch_add(1, std::memory_order_relaxed);
}

bool pick_keys(uint64_t addr, char** argv) {
  constexpr int kPrPacResetKeys = 54;  // PR_PAC_RESET_KEYS
  constexpr unsigned long kKeyIa = 1;  // PR_PAC_APIAKEY
  constexpr char kTries[] = "IDROID_PAC_TRIES";
  for (int i = 0; i < 100000; ++i) {
    const uint64_t s = sign_a_zero(addr);
    if (only_top_byte(s)) {
      const char* execs = getenv(kTries);
      logf("ikernel: test: keys picked: %#llx is signed %#llx (%d resets, %s starts)", (unsigned long long)addr,
           (unsigned long long)s, i, execs ? execs : "0");
      unsetenv(kTries);
      return true;
    }
    if (prctl(kPrPacResetKeys, kKeyIa, 0, 0, 0) != 0) {
      const int e = errno;
      const char* execs = getenv(kTries);
      const int tries = execs ? atoi(execs) : 0;
      if (tries < 3000) {
        char next[16];
        snprintf(next, sizeof next, "%d", tries + 1);
        setenv(kTries, next, 1);
        execv("/proc/self/exe", argv);
      }
      logf("ikernel: test: no keys: PR_PAC_RESET_KEYS errno %d, %d starts, exec errno %d", e, tries, errno);
      return false;
    }
  }
  logf("ikernel: test: no keys give %#llx the signature looked for", (unsigned long long)addr);
  return false;
}

void try_branch(uint64_t tag, char* out, size_t n) {
  void* page = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page == MAP_FAILED) {
    snprintf(out, n, "no executable memory (errno %d)", errno);
    return;
  }
  auto* code = static_cast<uint32_t*>(page);
  code[0] = 0x52800540u;  // mov w0, #42
  code[1] = 0xd65f03c0u;  // ret
  __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + 2));
  struct sigaction sa{};
  sa.sa_sigaction = on_branch_signal;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGALRM}) sigaction(s, &sa, nullptr);
  g_signal = 0;
  rusage before, after;
  getrusage(RUSAGE_SELF, &before);
  const itimerval in{{0, 0}, {0, 300000}}, off{};
  setitimer(ITIMER_REAL, &in, nullptr);
  const int64_t t0 = monotonic_ns();
  const uint64_t to = reinterpret_cast<uint64_t>(page) | tag;
  register uint64_t x0 asm("x0") = 0;
  register uint64_t x16 asm("x16") = to;
  asm volatile("blr x16" : "+r"(x0), "+r"(x16)::"x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
               "x12", "x13", "x14", "x15", "x17", "x30", "cc", "memory");
  const uint64_t got = x0;
  const int64_t took = monotonic_ns() - t0;
  setitimer(ITIMER_REAL, &off, nullptr);
  getrusage(RUSAGE_SELF, &after);
  const int sig = g_signal;
  snprintf(out, n, "%s (pc %#llx, %ld minor faults, %lld us, returned %llu)",
           !sig ? "runs" : sig == SIGALRM ? "spins until another signal" : sig == SIGSEGV ? "SIGSEGV" : "another fault",
           (unsigned long long)(sig ? g_pc : to), after.ru_minflt - before.ru_minflt, (long long)(took / 1000),
           (unsigned long long)got);
  munmap(page, 0x4000);
}

void log_branches() {
  int64_t cpu = 0;
  const bool have = cpu_time(getppid(), &cpu);
  logf("ikernel: test: another process's CPU clock: %s (%lld us)", have ? "read" : strerror(errno), (long long)(cpu / 1000));
  for (uint64_t tag : {0ull, 0x2dull << 56, 0x771bull << 48, 0x001bull << 48}) {
    const pid_t pid = fork();
    if (pid == 0) {
      char line[200];
      try_branch(tag, line, sizeof line);
      logf("ikernel: test: branch with bits %#018llx set: %s", (unsigned long long)tag, line);
      _exit(0);
    }
    while (pid > 0 && waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
  }
}

}  // namespace idroid::signed_pc

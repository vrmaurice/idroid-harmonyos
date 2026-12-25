// SPDX-License-Identifier: GPL-3.0-or-later
// Process swapping, phase 3: handing a frozen process to launchd's process, and the restore
// child that rebuilds it (swap_in.h).
//
// No socket is inherited (on HongMeng a socketpair every process holds a copy of disconnected
// when children closed theirs), and pidfd_getfd answers ENOSYS in launchd's process there. A
// swapping process listens on an abstract SOCK_SEQPACKET socket under a name of its own and
// leaves a request in the arena (its host pid and that name's nonce); the swapper thread
// connects, reads the hello and answers "go". A process that hears nothing soon gives up and
// thaws, so a busy swapper never leaves it frozen. Over its own pair it sends its descriptors
// (each with its number, file identity and close-on-exec flag), then its memory memfds and a
// memfd holding its record. The swapper thread in launchd's process forks a restore child,
// which takes everything over: it puts the descriptors back at their numbers, replaces
// launchd's guest memory with the swapped process's, loads every module's section, and (in a
// dry run) writes everything again and compares, then answers over the session pair.
#include "swap_in.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <climits>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <linux/futex.h>
#include <poll.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "battery.h"
#include "commpage.h"
#include "ipc.h"
#include "wifi.h"
#include "iokit.h"
#include "iosurface.h"
#include "kevent.h"
#include "trap.h"
#include "fileport.h"
#include "log.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"
#include "swap_record.h"
#include "threads.h"
#include "vm.h"

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::swapin {
namespace {

constexpr uint32_t kMagic = 0x50415753;  // "SWAP"
constexpr int kBatch = 16;  // descriptors a message (Linux takes 253; HongMeng fewer)
constexpr int kHigh = 3000;               // where a restore child parks what it received

// The request a swapping process leaves for the swapper thread, in the arena.
struct Rendezvous {
  shm::Lock lock;
  std::atomic<uint32_t> seq;  // bumped for each request (a shared futex the swapper waits on)
  int32_t busy;               // under lock: a request is waiting
  int32_t host_pid;           // under lock: who asks, and the name it listens under
  int64_t nonce;
};
Rendezvous* g_rv = nullptr;
constexpr char kGo[] = "go";

// The abstract socket a swapping process listens under for its session.
socklen_t session_address(int32_t host_pid, int64_t nonce, sockaddr_un* a) {
  memset(a, 0, sizeof *a);
  a->sun_family = AF_UNIX;
  const int n = snprintf(a->sun_path + 1, sizeof a->sun_path - 1, "idroid-swap-%d-%lld", host_pid,
                         static_cast<long long>(nonce));
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n);
}

long futex_shared(std::atomic<uint32_t>* w, int op, uint32_t v, const timespec* ts) {
  return syscall(SYS_futex, reinterpret_cast<uint32_t*>(w), op, v, ts, nullptr, 0);
}

struct Hello {
  uint32_t magic;
  int32_t pid, host_pid;
  uint32_t nfds, nmemfds;  // nmemfds: the memory memfds, then one more: the record
  uint8_t dry;
  uint32_t wake_ms;  // a real swap: its next EVFILT_TIMER, in ms (kNoWake: none)
};
constexpr uint32_t kNoWake = UINT32_MAX;

struct FdInfo {
  int32_t num;
  uint32_t mode;
  uint64_t dev, ino;
  uint8_t cloexec;
};

long long mono_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool send_fds(int sock, const void* data, size_t n, const int* fds, int nfds) {
  iovec iov{const_cast<void*>(data), n};
  msghdr m{};
  m.msg_iov = &iov;
  m.msg_iovlen = 1;
  alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int) * kBatch)];
  if (nfds > 0) {
    m.msg_control = ctl;
    m.msg_controllen = CMSG_SPACE(sizeof(int) * static_cast<size_t>(nfds));
    cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * static_cast<size_t>(nfds));
    memcpy(CMSG_DATA(c), fds, sizeof(int) * static_cast<size_t>(nfds));
  }
  for (;;) {
    const ssize_t w = sendmsg(sock, &m, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    return w == static_cast<ssize_t>(n);
  }
}

// One message: its bytes (at most `cap`) and its descriptors. -1 on error or timeout.
ssize_t recv_fds(int sock, void* data, size_t cap, std::vector<int>& fds) {
  iovec iov{data, cap};
  msghdr m{};
  m.msg_iov = &iov;
  m.msg_iovlen = 1;
  alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int) * 253)];
  m.msg_control = ctl;
  m.msg_controllen = sizeof ctl;
  ssize_t r;
  do r = recvmsg(sock, &m, MSG_CMSG_CLOEXEC);
  while (r < 0 && errno == EINTR);
  if (r < 0) return -1;
  for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
    const size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    const int* p = reinterpret_cast<const int*>(CMSG_DATA(c));
    fds.insert(fds.end(), p, p + k);
  }
  if (m.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) return -1;
  return r;
}

void set_timeout(int sock, int which, int seconds) {
  timeval tv{seconds, 0};
  setsockopt(sock, SOL_SOCKET, which, &tv, sizeof tv);
}

// The open descriptors, from /proc/self/fd.
// What each descriptor is, as /proc/self/fd says: "4=anon_inode:[eventpoll] 5=socket:[..]".
std::string fd_names(const std::vector<int>& fds) {
  std::string out;
  for (int fd : fds) {
    char link[64], target[96] = "";
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const ssize_t k = readlink(link, target, sizeof target - 1);
    if (k > 0) target[k] = 0;
    out += " " + std::to_string(fd) + "=" + target;
  }
  return out;
}

std::vector<int> open_fds() {
  std::vector<int> out;
  DIR* d = opendir("/proc/self/fd");
  if (!d) return out;
  const int self = dirfd(d);
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    const int fd = atoi(e->d_name);
    if (fd != self) out.push_back(fd);
  }
  closedir(d);
  std::sort(out.begin(), out.end());
  return out;
}

// A descriptor every process holds as launchd's process made it: never handed over.
bool shared_by_all(int fd) { return fd == kLogFd || fileport::is_endpoint(fd); }

// The sections a module writes and loads (swap_record.h), in loading order.
struct Half {
  const char* name;
  uint32_t tag;
  bool (*save)(swaprec::Writer&, char*, size_t);
  bool (*load)(const uint8_t*, size_t, char*, size_t);
};
const Half kHalves[] = {
    {"vm", swaprec::tag("VMAP"), vm::swap_save, vm::swap_load},
    {"loader", swaprec::tag("LOAD"), loader::swap_save, loader::swap_load},
    {"workq", swaprec::tag("WORK"), threads::swap_save, threads::swap_load},
    {"kevent", swaprec::tag("KEVT"), kevent::swap_save, kevent::swap_load},
    {"ipc", swaprec::tag("IPCT"), ipc::swap_save, ipc::swap_load},
    {"psynch", swaprec::tag("BSDS"), trap::bsd_swap::swap_save, trap::bsd_swap::swap_load},
    {"iokit", swaprec::tag("IOKT"), iokit::swap_save, iokit::swap_load},
    {"memobj", swaprec::tag("MOBJ"), memobj::swap_save, memobj::swap_load},
    {"iosurface", swaprec::tag("IOSF"), iosurface::swap_save, iosurface::swap_load},
    {"net", swaprec::tag("NETS"), trap::net_swap::swap_save, trap::net_swap::swap_load},
    {"battery", swaprec::tag("BATT"), battery::swap_save, battery::swap_load},
    {"wifi", swaprec::tag("WIFI"), wifi::swap_save, wifi::swap_load},
    {"statics", swaprec::tag("STAT"), swaprec::swap_save, swaprec::swap_load},
};

// The bytes of section `tag` in a record, header included; empty where there is none.
std::vector<uint8_t> section(const uint8_t* rec, size_t n, uint32_t tag) {
  for (size_t at = 0; at + 8 <= n;) {
    uint32_t have, len;
    memcpy(&have, rec + at, 4);
    memcpy(&len, rec + at + 4, 4);
    if (at + 8 + len > n) break;
    if (have == tag) return std::vector<uint8_t>(rec + at, rec + at + 8 + len);
    at += 8 + len;
  }
  return {};
}

// Where two writings of a section part: for STAT the statics that differ, by name; for the
// others the first byte that differs.
std::string where_differs(uint32_t tag, const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  char out[160];
  if (tag == swaprec::tag("STAT") && a.size() >= 8 && b.size() >= 8) {
    auto items = [](const std::vector<uint8_t>& s) {
      std::vector<std::pair<std::string, std::vector<uint8_t>>> v;
      size_t at = 8;
      while (at + 4 <= s.size()) {
        uint32_t len;
        memcpy(&len, s.data() + at, 4);
        if (at + 4 + len + 8 > s.size()) break;
        std::string name(reinterpret_cast<const char*>(s.data() + at + 4), len);
        uint64_t u;
        memcpy(&u, s.data() + at + 4 + len, 8);
        at += 4 + len + 8;
        if (at + u > s.size()) break;
        v.emplace_back(name, std::vector<uint8_t>(s.data() + at, s.data() + at + u));
        at += u;
      }
      return v;
    };
    const auto x = items(a), y = items(b);
    std::string names;
    for (const auto& [name, bytes] : x) {
      bool same = false;
      for (const auto& [n2, b2] : y)
        if (n2 == name) same = b2 == bytes;
      if (!same) names += (names.empty() ? "" : " ") + name;
    }
    return names.empty() ? std::string("(the list)") : names;
  }
  size_t i = 0;
  while (i < a.size() && i < b.size() && a[i] == b[i]) ++i;
  snprintf(out, sizeof out, "byte %zu of %zu/%zu", i, a.size(), b.size());
  return out;
}

// ---- the restore child ----------------------------------------------------------------------

struct Session {
  Hello h;
  long long due = 0;  // held: when it comes back at the latest (its next timer; LLONG_MAX: none)
  int tries = 0;      // held: attempts that found no place in the budget
  int task = -1;      // held: its task, whose `wanted` flag a message or a signal sets
  bool want = false;  // held: wanted now
  long long out_at = 0;
  long long retry_at = 0;  // held, no place: when to try again
  long long wanted_at = 0;  // when it was first tried to bring it back
  int pair = -1;
  std::vector<FdInfo> infos;
  std::vector<int> fds;     // the process's descriptors, as received
  std::vector<int> memfds;  // its memory, then the record
};

void answer(int pair, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void answer(int pair, const char* fmt, ...) {
  char text[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(text, sizeof text, fmt, ap);
  va_end(ap);
  send_fds(pair, text, strlen(text) + 1, nullptr, 0);
}

// Moves a descriptor to `floor` or above, out of the way of the numbers it puts back.
int park_high(int fd, int floor = kHigh) {
  const int moved = fcntl(fd, F_DUPFD_CLOEXEC, floor);
  if (moved < 0) return fd;
  close(fd);
  return moved;
}

bool map_memory(const swapout::Image& img, const std::vector<int>& memfds, char* why, size_t len) {
  const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  // launchd's guest memory goes, but for the read-only cache this process keeps too.
  std::vector<vm::Range> keep;
  for (const swapout::Region& r : img.table)
    if (r.kind == swapout::Kind::kCache) keep.push_back({r.lo, r.hi});
  {
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) {
      snprintf(why, len, "no maps");
      return false;
    }
    std::vector<vm::Range> drop;
    char line[512];
    while (fgets(line, sizeof line, f)) {
      unsigned long long lo, hi;
      if (sscanf(line, "%llx-%llx", &lo, &hi) != 2 || !vm::in_guest(lo)) continue;
      hi = std::min<unsigned long long>(hi, vm::guest_hi());
      if (vm::overlaps_host_hole(lo, hi - lo)) continue;
      drop.push_back({lo, hi});
    }
    fclose(f);
    for (const vm::Range& d : drop) {
      // What of it no kept range covers.
      uint64_t at = d.lo;
      for (const vm::Range& k : keep) {
        if (k.hi <= at || k.lo >= d.hi) continue;
        if (k.lo > at) munmap(reinterpret_cast<void*>(at), k.lo - at);
        at = std::max(at, k.hi);
      }
      if (at < d.hi) munmap(reinterpret_cast<void*>(at), d.hi - at);
    }
  }
  commpage::install();
  const int patch = memfds.empty() ? -1 : memfds[0];
  for (size_t i = 0; i < img.table.size(); ++i) {
    const swapout::Region& r = img.table[i];
    const std::vector<uint32_t>& pages = img.lists[i];
    void* at = reinterpret_cast<void*>(r.lo);
    const size_t n = r.hi - r.lo;
    const int prot = static_cast<int>(r.prot);
    auto fail = [&](const char* what) {
      snprintf(why, len, "%s at %#llx-%#llx (errno %d)", what, (unsigned long long)r.lo, (unsigned long long)r.hi, errno);
      return false;
    };
    auto put_pages = [&](int from, uint64_t base) {  // the saved pages, over what is mapped
      if (pages.empty()) return true;
      if (!(prot & PROT_WRITE) && mprotect(at, n, prot | PROT_READ | PROT_WRITE) != 0) return false;
      for (size_t k = 0; k < pages.size(); ++k) {
        const uint64_t off = base + (from == patch ? k * ps : static_cast<uint64_t>(pages[k]) * ps);
        if (pread(from, reinterpret_cast<void*>(r.lo + static_cast<uint64_t>(pages[k]) * ps), ps,
                  static_cast<off_t>(off)) != static_cast<ssize_t>(ps))
          return false;
      }
      if (!(prot & PROT_WRITE) && mprotect(at, n, prot) != 0) return false;
      if (prot & PROT_EXEC) __builtin___clear_cache(static_cast<char*>(at), static_cast<char*>(at) + n);
      return true;
    };
    switch (r.kind) {
      case swapout::Kind::kReserved:
        if (mmap(at, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
          return fail("reservation");
        break;
      case swapout::Kind::kAnon: {
        if (mmap(at, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) ==
            MAP_FAILED)
          return fail("anonymous memory");
        if (!pages.empty()) {
          if (r.memfd < 0 || static_cast<size_t>(r.memfd) >= memfds.size()) return fail("no memfd for");
          const int from = memfds[static_cast<size_t>(r.memfd)];
          for (size_t k = 0; k < pages.size();) {  // runs of pages
            size_t j = k + 1;
            while (j < pages.size() && pages[j] == pages[j - 1] + 1) ++j;
            const uint64_t off = static_cast<uint64_t>(pages[k]) * ps, run = (j - k) * ps;
            if (pread(from, reinterpret_cast<void*>(r.lo + off), run, static_cast<off_t>(off)) !=
                static_cast<ssize_t>(run))
              return fail("anonymous pages");
            k = j;
          }
        }
        if (prot != (PROT_READ | PROT_WRITE) && mprotect(at, n, prot) != 0) return fail("protection");
        break;
      }
      case swapout::Kind::kFile: {
        const int f = open(img.paths[static_cast<size_t>(r.path)].c_str(), O_RDONLY | O_CLOEXEC);
        if (f < 0) return fail("open");
        const bool ok = mmap(at, n, prot, MAP_PRIVATE | MAP_FIXED, f, static_cast<off_t>(r.offset)) != MAP_FAILED;
        close(f);
        if (!ok) return fail("file mapping");
        if (!put_pages(patch, r.patch_at)) return fail("changed file pages");
        break;
      }
      case swapout::Kind::kCache:
        if (mprotect(at, n, prot) != 0) return fail("cache protection");
        if (!put_pages(patch, r.patch_at)) return fail("changed cache pages");
        break;
      case swapout::Kind::kTwice: {
        if (r.memfd < 0 || static_cast<size_t>(r.memfd) >= memfds.size()) return fail("no memfd for");
        if (mmap(at, n, prot, MAP_SHARED | MAP_FIXED, memfds[static_cast<size_t>(r.memfd)],
                 static_cast<off_t>(r.offset)) == MAP_FAILED)
          return fail("mapped-twice memory");
        break;
      }
      case swapout::Kind::kShared: {
        const int f = open(img.paths[static_cast<size_t>(r.path)].c_str(),
                           ((prot & PROT_WRITE) ? O_RDWR : O_RDONLY) | O_CLOEXEC);
        if (f < 0) return fail("open shared file");
        const bool ok = mmap(at, n, prot, MAP_SHARED | MAP_FIXED, f, static_cast<off_t>(r.offset)) != MAP_FAILED;
        close(f);
        if (!ok) return fail("shared file mapping");
        break;
      }
      case swapout::Kind::kCommpage:
        break;  // installed above
    }
  }
  return true;
}

[[noreturn]] void restore_child(Session& s) {
  const long long t0 = mono_ms();
  // Everything received out of the way of the numbers it puts back.
  int floor = kHigh;
  for (const FdInfo& f : s.infos) floor = std::max(floor, f.num + 64);
  s.pair = park_high(s.pair, floor);
  for (int& fd : s.fds) fd = park_high(fd, floor);
  for (int& fd : s.memfds) fd = park_high(fd, floor);
  const int recfd = s.memfds.back();
  s.memfds.pop_back();
  struct stat st;
  const uint8_t* rec = nullptr;
  size_t nrec = 0;
  if (fstat(recfd, &st) == 0 && st.st_size > 0) {
    void* p = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, recfd, 0);
    if (p != MAP_FAILED) rec = static_cast<const uint8_t*>(p), nrec = static_cast<size_t>(st.st_size);
  }
#define quit(...)                 \
  do {                            \
    answer(s.pair, __VA_ARGS__);  \
    syscall(SYS_exit_group, 0);   \
    __builtin_unreachable();      \
  } while (0)
  if (!rec) quit("restore: no record");
  swapout::Image img;
  uint32_t nmem = 0;
  if (!swapout::parse(rec, nrec, img, &nmem) || nmem != s.memfds.size()) quit("restore: memory table unreadable");

  // Descriptors: launchd's go, but for those every process shares; the process's come back.
  std::vector<int> mine(s.fds);
  mine.push_back(s.pair);
  mine.push_back(recfd);
  mine.insert(mine.end(), s.memfds.begin(), s.memfds.end());
  for (int fd : open_fds())
    if (!shared_by_all(fd) && std::find(mine.begin(), mine.end(), fd) == mine.end()) close(fd);
  // What a spawn's child resets: module state and locks that other threads of launchd's process
  // may have held at the fork (one hung a restore in the workqueue's). Before the process's
  // descriptors come back, since kevent's reset closes descriptors by number.
  threads::reset_after_fork();
  kevent::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  vm::reset_lock_after_fork();
  swap_forget_threads();
  for (size_t i = 0; i < s.infos.size(); ++i) {
    const FdInfo& f = s.infos[i];
    if (dup3(s.fds[i], f.num, f.cloexec ? O_CLOEXEC : 0) != f.num) quit("restore: descriptor %d (errno %d)", f.num, errno);
    close(s.fds[i]);
  }

  // Memory, then every module's section.
  {
    std::vector<int> nums;
    for (const FdInfo& f : s.infos) nums.push_back(f.num);
    logf("ikernel: restore child of pid %d: descriptors in place:%s", s.h.pid, fd_names(nums).c_str());
  }
  char why[160] = "";
  if (!map_memory(img, s.memfds, why, sizeof why)) quit("restore: memory: %s", why);
  const long long t_mem = mono_ms();
  logf("ikernel: restore child of pid %d: memory in place", s.h.pid);
  // The helper-thread flags it inherited are launchd's process's: none of those threads is here.
  ipc::become_task(proc::swapped_task(s.h.pid));
  for (const Half& m : kHalves) {
    if (!m.load(rec, nrec, why, sizeof why)) quit("restore: %s: %s", m.name, why);
    logf("ikernel: restore child of pid %d: %s loaded", s.h.pid, m.name);
  }
  SwapThreads threads;
  if (!signals_swap_load(rec, nrec, why, sizeof why, &threads)) quit("restore: signals: %s", why);
  const long long t_load = mono_ms();

  // The checks: memory as it was saved, the descriptors as they were, and every section
  // written again as it came.
  char bad[96] = "";
  const size_t nbad = swapout::check(img, bad, sizeof bad);
  if (nbad) quit("restore: %zu memory regions differ, first %s", nbad, bad);
  for (const FdInfo& f : s.infos) {
    struct stat now;
    if (fstat(f.num, &now) != 0 || static_cast<uint64_t>(now.st_dev) != f.dev ||
        static_cast<uint64_t>(now.st_ino) != f.ino)
      quit("restore: descriptor %d is not the same file", f.num);
  }
  std::string differ;
  for (const Half& m : kHalves) {
    swaprec::Writer again;
    const std::vector<uint8_t> was = section(rec, nrec, m.tag);
    const bool saved = m.save(again, why, sizeof why);
    const bool same = m.tag == swaprec::tag("WORK") ? threads::swap_same_work(was, again.bytes()) : again.bytes() == was;
    if (!saved || !same) {
      if (!differ.empty()) differ += ", ";
      differ += std::string(m.name) + " (" + where_differs(m.tag, was, again.bytes()) + ")";
    }
  }
  if (!differ.empty()) quit("restore: sections written differently: %s", differ.c_str());
  if (s.h.dry)
    quit("restore: ok: %zu regions, %zu descriptors, %zu sections, %d threads (%d dormant), "
         "memory %lld ms, sections %lld ms, checks %lld ms",
         img.regions, s.infos.size(), std::size(kHalves), threads.standing, threads.dormant, t_mem - t0,
         t_load - t_mem, mono_ms() - t_load);

  // A real swap: this process becomes the swapped one and goes on where it stood.
  uint64_t sigs = 0;
  if (proc::swap_become(s.h.pid, &sigs) < 0) quit("restore: pid %d is not swapped out", s.h.pid);
  for (int fd : s.memfds) close(fd);  // (their mappings keep them)
  swap_reinstall_dispositions();
  kevent::swap_resume();
  ipc::swap_resume();
  battery::swap_resume();
  wifi::swap_resume();
  threads::swap_resume();
  start_swap_drill();
  void* here = nullptr;
  const int made = swap_recreate_threads(rec, nrec, s.h.host_pid, &here, why, sizeof why);
  if (made < 0) quit("restore: threads: %s", why);  // (the swapper then ends it)
  // Signals sent while it was out: pending for its threads, as sent.
  for (int n = 1; n <= 64; ++n)
    if (sigs & (1ull << (n - 1))) kill(getpid(), n);
  {
    // Whether this process can read its own memory through the host (sysctl and memobj do).
    uint64_t probe = 0x5a5a, back = 0;
    iovec l{&back, 8}, rm{&probe, 8};
    const ssize_t pr = process_vm_readv(getpid(), &l, 1, &rm, 1, 0);
    logf("ikernel: restore of pid %d: process_vm_readv on itself %s (errno %d), dumpable %d", s.h.pid,
         pr == 8 && back == probe ? "works" : "FAILS", pr == 8 ? 0 : errno, prctl(PR_GET_DUMPABLE));
  }
  logf("ikernel: restore of pid %d: resumed as host %d with %d of %d threads (%lld ms)", s.h.pid, getpid(), made,
       threads.standing, mono_ms() - t0);
  answer(s.pair, "restore: resumed: %d of %d threads, %zu regions, %zu descriptors, %lld ms", made, threads.standing,
         img.regions, s.infos.size(), mono_ms() - t0);
  close(s.pair);
  munmap(const_cast<uint8_t*>(rec), nrec);
  close(recfd);
  if (here) swap_resume_here(here);  // the process's main thread (or another) goes on here
  // No thread stood (all were idle): this one stays, doing nothing, since with its first thread
  // gone a process's /proc/<pid>/maps and smaps read empty.
  sigset_t all;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, nullptr);
  for (;;) pause();
#undef quit
}

// ---- the swapper thread in launchd's process ------------------------------------------------

bool receive_session(Session& s) {
  auto take = [&](uint32_t count, bool with_info, std::vector<int>& into) {
    while (into.size() < count) {
      std::vector<uint8_t> buf(sizeof(uint32_t) + sizeof(FdInfo) * kBatch);
      std::vector<int> got;
      const ssize_t r = recv_fds(s.pair, buf.data(), buf.size(), got);
      uint32_t k = 0;
      if (r >= 4) memcpy(&k, buf.data(), 4);
      const size_t want = 4 + (with_info ? k * sizeof(FdInfo) : 0);
      if (r < 0 || k == 0 || k > kBatch || static_cast<size_t>(r) != want || got.size() != k) {
        for (int fd : got) close(fd);
        return false;
      }
      if (with_info) {
        const auto* p = reinterpret_cast<const FdInfo*>(buf.data() + 4);
        s.infos.insert(s.infos.end(), p, p + k);
      }
      into.insert(into.end(), got.begin(), got.end());
    }
    return into.size() == count;
  };
  return take(s.h.nfds, true, s.fds) && take(s.h.nmemfds + 1, false, s.memfds);
}

void close_session(Session& s) {
  for (int fd : s.fds) close(fd);
  for (int fd : s.memfds) close(fd);
  if (s.pair >= 0) close(s.pair);
  s.fds.clear();
  s.memfds.clear();
  s.pair = -1;
}

// Swapped-out processes, with all they need to come back, and an epoll over their sockets.
std::vector<Session*> g_held;
int g_held_ep = -1;

void unwatch(Session& s) {
  if (g_held_ep < 0) return;
  for (int fd : s.fds) epoll_ctl(g_held_ep, EPOLL_CTL_DEL, fd, nullptr);
}

// A real swap: the process has handed everything over. It checks its memory once more and,
// unchanged, marks itself swapped out and exits; or it stays (then it is not swapped out).
void hold(Session* s) {
  send_fds(s->pair, "held", 5, nullptr, 0);
  set_timeout(s->pair, SO_RCVTIMEO, 5);
  char said[16] = "";
  std::vector<int> none;
  const ssize_t r = recv_fds(s->pair, said, sizeof said - 1, none);
  for (int fd : none) close(fd);
  if (proc::swapped_task(s->h.pid) < 0) {
    logf("ikernel: swapper: pid %d stays (%s)", s->h.pid, r > 0 ? said : "it said nothing");
    close_session(*s);
    delete s;
    return;
  }
  // Its old host process: launchd's own wait may reap it first.
  for (int waited = 0; waited < 3000; waited += 10) {
    const pid_t w = waitpid(s->h.host_pid, nullptr, WNOHANG);
    if (w == s->h.host_pid || (w < 0 && errno == ECHILD)) break;
    struct timespec ts = {0, 10 * 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
  close(s->pair);
  s->pair = -1;
  s->task = proc::swapped_task(s->h.pid);
  s->out_at = mono_ms();
  long long wake = s->h.wake_ms == kNoWake ? -1 : static_cast<long long>(s->h.wake_ms);
  const long long mk = kevent::abs_to_ms_from_now(ipc::task_next_timer(s->task));
  if (mk >= 0 && (wake < 0 || mk < wake)) wake = mk;
  s->due = wake < 0 ? LLONG_MAX : s->out_at + wake;
  // Its sockets and pipes: data arriving at one (a client connecting, a datagram) wants it back.
  int watched = 0;
  if (g_held_ep < 0) g_held_ep = epoll_create1(EPOLL_CLOEXEC);
  for (size_t i = 0; i < s->infos.size() && g_held_ep >= 0; ++i) {
    if (!S_ISSOCK(s->infos[i].mode) && !S_ISFIFO(s->infos[i].mode)) continue;
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.ptr = s;
    watched += epoll_ctl(g_held_ep, EPOLL_CTL_ADD, s->fds[i], &ev) == 0;
  }
  if (wake < 0)
    logf("ikernel: swapper: pid %d swapped out (host %d gone): holding %zu descriptors (%d watched) and %zu memfds; "
         "no timer",
         s->h.pid, s->h.host_pid, s->fds.size(), watched, s->memfds.size());
  else
    logf("ikernel: swapper: pid %d swapped out (host %d gone): holding %zu descriptors (%d watched) and %zu memfds; "
         "its next timer in %lld ms",
         s->h.pid, s->h.host_pid, s->fds.size(), watched, s->memfds.size(), wake);
  g_held.push_back(s);
}

// Brings a held process back. False: no place in the budget yet (it is tried again).
bool bring_back(Session& s) {
  const long long t0 = mono_ms();
  if (!s.tries) s.wanted_at = t0;
  if (!proc::take_restore_place(s.h.pid, s.tries, t0 - s.wanted_at)) {
    if (++s.tries == 1) logf("ikernel: swapper: pid %d waits for a place in the process budget", s.h.pid);
    s.retry_at = t0 + 1000;
    return false;
  }
  int ans[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ans) != 0) {
    proc::give_restore_place();
    s.retry_at = t0 + 1000;
    return false;
  }
  const pid_t child = proc::fork_for_restore();
  if (child == 0) {
    close(ans[0]);
    s.pair = ans[1];
    restore_child(s);
  }
  close(ans[1]);
  char text[512] = "";
  ssize_t r = -1;
  if (child > 0) {
    set_timeout(ans[0], SO_RCVTIMEO, 10);
    std::vector<int> none;
    r = recv_fds(ans[0], text, sizeof text - 1, none);
    for (int fd : none) close(fd);
    if (r > 0) text[r] = 0;
  }
  close(ans[0]);
  const bool resumed = r > 0 && strncmp(text, "restore: resumed", 16) == 0;
  logf("ikernel: swapper: pid %d back in (restore child %d): %s (%lld ms)", s.h.pid, child,
       r > 0 ? text : child < 0 ? "no fork" : "no answer", mono_ms() - t0);
  if (!resumed) {
    // A failed restore is the process's crash: it ends as killed, and launchd hears of it.
    if (child > 0) {
      kill(child, SIGKILL);
      waitpid(child, nullptr, 0);
    }
    proc::give_restore_place();
    proc::swap_lost(s.h.pid);
  }
  return true;
}

void bring_back_due() {
  if (g_held_ep >= 0 && !g_held.empty()) {
    epoll_event evs[16];
    const int n = epoll_wait(g_held_ep, evs, 16, 0);
    for (int k = 0; k < n; ++k) {
      auto* s = static_cast<Session*>(evs[k].data.ptr);
      if (std::find(g_held.begin(), g_held.end(), s) == g_held.end()) continue;
      if (!s->want) logf("ikernel: swapper: pid %d is wanted (a descriptor is readable)", s->h.pid);
      s->want = true;
    }
  }
  const long long now = mono_ms();
  for (size_t i = 0; i < g_held.size();) {
    Session* s = g_held[i];
    if (proc::swapped_task(s->h.pid) < 0) {  // ended while out (SIGKILL)
      logf("ikernel: swapper: pid %d ended while swapped out (%lld s)", s->h.pid, (now - s->out_at) / 1000);
      unwatch(*s);
      close_session(*s);
      delete s;
      g_held.erase(g_held.begin() + static_cast<long>(i));
      continue;
    }
    if (!s->want && ipc::task_take_wanted(s->task)) {
      logf("ikernel: swapper: pid %d is wanted (a message or a signal)", s->h.pid);
      s->want = true;
    }
    if (!s->want && now >= s->due) {
      logf("ikernel: swapper: pid %d: its timer is due", s->h.pid);
      s->want = true;
    }
    if (!s->want || now < s->retry_at || !bring_back(*s)) {
      ++i;
      continue;
    }
    unwatch(*s);
    close_session(*s);
    delete s;
    g_held.erase(g_held.begin() + static_cast<long>(i));
  }
}

void* swapper_main(void*) {
  for (;;) {
    bring_back_due();
    Session s;
    int32_t host_pid = 0;
    int64_t nonce = 0;
    {
      const uint32_t seen = g_rv->seq.load(std::memory_order_acquire);
      bool have = false;
      {
        shm::Hold h(g_rv->lock);
        if (g_rv->busy) {
          host_pid = g_rv->host_pid, nonce = g_rv->nonce;
          g_rv->busy = 0;
          have = true;
        }
      }
      if (!have) {
        // Held processes: their timers, and every 200 ms their sockets and `wanted` flags (a
        // message also wakes this futex at once).
        long long wait_ms = g_held.empty() ? 1000 : 200;
        for (const Session* held : g_held)
          if (held->due != LLONG_MAX) wait_ms = std::min(wait_ms, std::max(10LL, held->due - mono_ms()));
        const timespec ts = {static_cast<time_t>(wait_ms / 1000), static_cast<long>(wait_ms % 1000) * 1000000};
        futex_shared(&g_rv->seq, FUTEX_WAIT, seen, &ts);
        continue;
      }
    }
    sockaddr_un addr;
    const socklen_t alen = session_address(host_pid, nonce, &addr);
    s.pair = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s.pair < 0 || connect(s.pair, reinterpret_cast<sockaddr*>(&addr), alen) != 0) {
      logf("ikernel: swapper: cannot reach host %d's session socket (errno %d)", host_pid, errno);
      if (s.pair >= 0) close(s.pair);
      continue;
    }
    std::vector<int> got;
    set_timeout(s.pair, SO_RCVTIMEO, 2);
    const ssize_t r = recv_fds(s.pair, &s.h, sizeof s.h, got);
    for (int fd : got) close(fd);
    if (r != static_cast<ssize_t>(sizeof s.h) || s.h.magic != kMagic || s.h.host_pid != host_pid) {
      close(s.pair);
      continue;
    }
    set_timeout(s.pair, SO_RCVTIMEO, 5);
    set_timeout(s.pair, SO_SNDTIMEO, 5);
    if (!send_fds(s.pair, kGo, sizeof kGo, nullptr, 0)) {
      close(s.pair);
      continue;
    }
    const long long t0 = mono_ms();
    if (!receive_session(s)) {
      logf("ikernel: swapper: pid %d: handover incomplete (%zu of %u descriptors, %zu of %u memfds)", s.h.pid,
           s.fds.size(), s.h.nfds, s.memfds.size(), s.h.nmemfds + 1);
      answer(s.pair, "restore: handover incomplete");
    } else if (!s.h.dry) {
      logf("ikernel: swapper: pid %d (host %d): %zu descriptors and %zu memfds in %lld ms", s.h.pid, s.h.host_pid,
           s.fds.size(), s.memfds.size(), mono_ms() - t0);
      hold(new Session(std::move(s)));
      continue;
    } else if (!proc::take_restore_place(s.h.pid)) {
      answer(s.pair, "restore: no room in the process budget");
    } else {
      const pid_t child = proc::fork_for_restore();
      if (child == 0) restore_child(s);
      if (child < 0) answer(s.pair, "restore: no fork (errno %d)", errno);
      logf("ikernel: swapper: pid %d (host %d): %zu descriptors and %zu memfds in %lld ms, restore child %d", s.h.pid,
           s.h.host_pid, s.fds.size(), s.memfds.size(), mono_ms() - t0, child);
      // The child answers the swapping process itself. Reap it, or end it if it hangs (it may
      // be reaped by launchd's own waitpid first: then there is nothing to wait for).
      for (int waited = 0; child > 0; waited += 10) {
        const pid_t w = waitpid(child, nullptr, WNOHANG);
        if (w == child || (w < 0 && errno == ECHILD)) break;
        if (waited >= 8000) {
          logf("ikernel: swapper: restore child %d hung; ending it", child);
          kill(child, SIGKILL);
          waitpid(child, nullptr, 0);
          break;
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, nullptr);
      }
      proc::give_restore_place();
    }
    for (int fd : s.fds) close(fd);
    for (int fd : s.memfds) close(fd);
    close(s.pair);
  }
}

}  // namespace

void init() {
  g_rv = shm::make<Rendezvous>();
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 1024 * 1024);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (!g_rv || create_host_thread(&t, &attr, swapper_main, nullptr) != 0) {
    logf("ikernel: swapper: no swapper thread");
    g_rv = nullptr;
  }
  pthread_attr_destroy(&attr);
}

void after_fork(bool) {}

bool available() { return g_rv != nullptr; }

void wake_swapper() {
  if (!g_rv) return;
  g_rv->seq.fetch_add(1, std::memory_order_release);
  futex_shared(&g_rv->seq, FUTEX_WAKE, 1, nullptr);
}

bool build_record(const swapout::Image& img, std::vector<uint8_t>& out, char* why, size_t len) {
  swaprec::Writer w;
  for (const Half& m : kHalves)
    if (!m.save(w, why, len)) return false;
  signals_swap_save(w);
  out = w.bytes();
  out.insert(out.end(), img.memr.begin(), img.memr.end());
  return true;
}

namespace {
// The memobj entries (mem-<id> files) its shared regions map.
std::vector<int32_t> memobj_ids(const swapout::Image& img) {
  std::vector<int32_t> ids;
  for (const swapout::Region& r : img.table) {
    if (r.kind != swapout::Kind::kShared || r.path < 0) continue;
    const std::string& path = img.paths[static_cast<size_t>(r.path)];
    const size_t at = path.rfind("/mem-");
    if (at == std::string::npos) continue;
    const int id = atoi(path.c_str() + at + 5);
    if (id > 0 && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
  }
  return ids;
}

bool hand_over(const swapout::Image& img, const std::vector<uint8_t>& record, bool dry, int64_t frozen_ns,
               uint32_t wake_ms, char* text, size_t len) {
  if (!g_rv) {
    snprintf(text, len, "no swapper");
    return false;
  }
  // The session: this process listens under a name of its own, and the swapper connects.
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  const int64_t nonce = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
  sockaddr_un addr;
  const socklen_t alen = session_address(getpid(), nonce, &addr);
  const int ls = park_high(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&addr), alen) != 0 || listen(ls, 1) != 0) {
    snprintf(text, len, "no session socket (errno %d)", errno);
    if (ls >= 0) close(ls);
    return false;
  }
  struct Closer {
    int fd;
    ~Closer() {
      if (fd >= 0) close(fd);
    }
  } listener{ls};
  const int rec = static_cast<int>(syscall(SYS_memfd_create, "ikernel-swap-record", 1 /*MFD_CLOEXEC*/));
  if (rec < 0) {
    snprintf(text, len, "no record memfd (errno %d)", errno);
    return false;
  }
  Closer closer2{rec};
  for (size_t at = 0; at < record.size();) {
    const ssize_t w = pwrite(rec, record.data() + at, record.size() - at, static_cast<off_t>(at));
    if (w <= 0) {
      snprintf(text, len, "record write (errno %d)", errno);
      return false;
    }
    at += static_cast<size_t>(w);
  }
  std::vector<FdInfo> infos;
  std::vector<int> fds;
  for (int fd : open_fds()) {
    if (fd == ls || fd == rec || shared_by_all(fd)) continue;
    // The snapshot's own memfds go over as memory, not as the process's descriptors (a restored
    // process kept every earlier snapshot's).
    if (std::find(img.memfds.begin(), img.memfds.end(), fd) != img.memfds.end()) continue;
    struct stat st;
    if (fstat(fd, &st) != 0) continue;
    const int fl = fcntl(fd, F_GETFD);
    infos.push_back({fd, static_cast<uint32_t>(st.st_mode), static_cast<uint64_t>(st.st_dev),
                     static_cast<uint64_t>(st.st_ino), static_cast<uint8_t>(fl >= 0 && (fl & FD_CLOEXEC))});
    fds.push_back(fd);
  }
  {
    shm::Hold hold(g_rv->lock);
    if (g_rv->busy) {
      snprintf(text, len, "launchd's process is busy (another request waits)");
      return false;
    }
    g_rv->host_pid = getpid();
    g_rv->nonce = nonce;
    g_rv->busy = 1;
    g_rv->seq.fetch_add(1, std::memory_order_release);
  }
  futex_shared(&g_rv->seq, FUTEX_WAKE, 1, nullptr);
  auto withdraw = [&] {
    shm::Hold hold(g_rv->lock);  // if the swapper never took it
    if (g_rv->busy && g_rv->host_pid == getpid() && g_rv->nonce == nonce) g_rv->busy = 0;
  };
  pollfd pf{ls, POLLIN, 0};
  int mine = -1;
  if (poll(&pf, 1, 3000) == 1) mine = park_high(accept4(ls, nullptr, nullptr, SOCK_CLOEXEC));
  if (mine < 0) {
    withdraw();
    snprintf(text, len, "launchd's process is busy (no connection)");
    return false;
  }
  Closer closer{mine};
  close(ls);
  listener.fd = -1;
  set_timeout(mine, SO_RCVTIMEO, 3);
  set_timeout(mine, SO_SNDTIMEO, 5);
  Hello h{kMagic, proc::self_pid(), getpid(), static_cast<uint32_t>(fds.size()),
          static_cast<uint32_t>(img.memfds.size()), static_cast<uint8_t>(dry), wake_ms};
  if (!send_fds(mine, &h, sizeof h, nullptr, 0)) {
    snprintf(text, len, "no hello (errno %d)", errno);
    return false;
  }
  {
    char go[8] = "";
    std::vector<int> none;
    const ssize_t r = recv_fds(mine, go, sizeof go, none);
    for (int fd : none) close(fd);
    if (r != static_cast<ssize_t>(sizeof kGo) || memcmp(go, kGo, sizeof kGo) != 0) {
      snprintf(text, len, "no go from launchd's process (errno %d)", errno);
      return false;
    }
  }
  set_timeout(mine, SO_RCVTIMEO, 12);
  auto batches = [&](const std::vector<int>& list, const FdInfo* info) {
    for (size_t at = 0; at < list.size(); at += kBatch) {
      const uint32_t k = static_cast<uint32_t>(std::min<size_t>(kBatch, list.size() - at));
      std::vector<uint8_t> buf(4 + (info ? k * sizeof(FdInfo) : 0));
      memcpy(buf.data(), &k, 4);
      if (info) memcpy(buf.data() + 4, info + at, k * sizeof(FdInfo));
      if (!send_fds(mine, buf.data(), buf.size(), list.data() + at, static_cast<int>(k))) return false;
    }
    return true;
  };
  std::vector<int> memfds(img.memfds);
  memfds.push_back(rec);
  if (!batches(fds, infos.data()) || !batches(memfds, nullptr)) {
    const int err = errno;
    // Which descriptor the host refuses to pass: each one alone, over a scratch pair.
    int t[2];
    std::string refused;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, t) == 0) {
      const uint32_t one = 1;
      for (int fd : fds) {
        if (send_fds(t[0], &one, 4, &fd, 1)) {
          std::vector<int> back;
          uint32_t got;
          recv_fds(t[1], &got, 4, back);
          for (int b : back) close(b);
          continue;
        }
        char link[64], target[128] = "";
        snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
        const ssize_t k = readlink(link, target, sizeof target - 1);
        if (k > 0) target[k] = 0;
        char item[200];
        snprintf(item, sizeof item, "%s%d=%s (errno %d)", refused.empty() ? "" : ", ", fd, target, errno);
        refused += item;
      }
      close(t[0]);
      close(t[1]);
    }
    // And the most descriptors one message takes, over the same kind of pair.
    int most = 0;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, t) == 0) {
      const uint32_t one = 1;
      std::vector<int> same(kBatch, fds.empty() ? kLogFd : fds[0]);
      for (int k = 1; k <= kBatch; ++k) {
        if (!send_fds(t[0], &one, 4, same.data(), k)) break;
        std::vector<int> back;
        uint32_t got;
        recv_fds(t[1], &got, 4, back);
        for (int b : back) close(b);
        most = k;
      }
      close(t[0]);
      close(t[1]);
    }
    snprintf(text, len, "handover cut short (errno %d); refused: %s; one message takes up to %d", err,
             refused.empty() ? "none alone" : refused.c_str(), most);
    return false;
  }
  std::vector<int> none;
  const ssize_t r = recv_fds(mine, text, len - 1, none);
  for (int fd : none) close(fd);
  if (r <= 0) {
    snprintf(text, len, "no answer from launchd's process (errno %d)", errno);
    return false;
  }
  text[std::min<size_t>(static_cast<size_t>(r), len - 1)] = 0;
  if (dry) return true;
  std::vector<int32_t> mem = memobj_ids(img);
  // A real swap: launchd's process holds everything. A frozen thread counted as idle may still
  // have taken a message or a work item since the snapshot: the memory is checked once more.
  if (strcmp(text, "held") != 0) return false;
  char bad[96] = "";
  if (const size_t nbad = swapout::check(img, bad, sizeof bad)) {
    send_fds(mine, "abort", 6, nullptr, 0);
    snprintf(text, len, "memory changed after the snapshot (%zu regions, first %s)", nbad, bad);
    return false;
  }
  // The threads have stood still for some 0.4 s: a message that came meanwhile lies unread, and nothing would
  // bring the process back for it. mediaplaybackd's to PowerLog's service, sent 1 ms after that was asked to
  // swap out, lay there for 60 s, and a timer rang without a sound (APK 627).
  if (const int came = ipc::waiting_for(proc::self_pid(), frozen_ns); came > 0) {
    send_fds(mine, "abort", 6, nullptr, 0);
    snprintf(text, len, "%d message%s came meanwhile", came, came == 1 ? "" : "s");
    return false;
  }
  {
    std::string anon;
    for (const swapout::Region& r : img.table)
      if (r.kind == swapout::Kind::kAnon) {
        char one[64];
        snprintf(one, sizeof one, " %llx-%llx", (unsigned long long)r.lo, (unsigned long long)r.hi);
        anon += one;
      }
    logf("ikernel: swap out: pid %d: anonymous regions:%s", proc::self_pid(), anon.c_str());
    logf("ikernel: swap out: pid %d: descriptors:%s", proc::self_pid(), fd_names(fds).c_str());
  }
  logf("ikernel: swap out: pid %d (%s): swapped out", proc::self_pid(), g_exe_path);
  const int32_t pid = proc::self_pid();
  const int task = proc::task_of_pid(pid);
  proc::swap_mark_out(mem.data(), static_cast<int>(mem.size()));
  // Only from the mark on does a message ask for it back: one that came since the look above has not.
  if (ipc::waiting_for(pid, frozen_ns) > 0) ipc::task_set_wanted(task);
  send_fds(mine, "gone", 5, nullptr, 0);
  syscall(SYS_exit_group, 0);  // silently: no on_exit, the task and its ports stay
  __builtin_unreachable();
}
}  // namespace

bool dry_run(const swapout::Image& img, const std::vector<uint8_t>& record, char* text, size_t len) {
  return hand_over(img, record, true, 0, 0, text, len);
}

bool swap_out(const swapout::Image& img, const std::vector<uint8_t>& record, int64_t frozen_ns, char* text, size_t len) {
  if (proc::ppid_of(proc::self_pid()) != 1) {
    snprintf(text, len, "not launchd's child");
    return false;
  }
  long long next = kevent::ms_to_next_timer();
  const long long mk = kevent::abs_to_ms_from_now(ipc::task_next_timer(proc::task_of_pid(proc::self_pid())));
  if (mk >= 0 && (next < 0 || mk < next)) next = mk;
  if (next >= 0 && next < 10000) {  // it would be back at once
    snprintf(text, len, "its next timer is in %lld ms", next);
    return false;
  }
  if (memobj_ids(img).size() > static_cast<size_t>(proc::kSwapMem)) {
    snprintf(text, len, "it maps more than %d memory entries", proc::kSwapMem);
    return false;
  }
  return hand_over(img, record, false, frozen_ns,
                   next < 0 ? kNoWake : static_cast<uint32_t>(std::min(next, 0x7fffffffLL)), text, len);
}

}  // namespace idroid::swapin

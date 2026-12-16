// SPDX-License-Identifier: GPL-3.0-or-later

#include "census.h"
#include "bsd_aio.h"
#include "hostlink.h"
#include "torch.h"
#include "swap_record.h"

#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "log.h"
#include "proc.h"
#include "vm.h"

namespace idroid {

extern char g_exe_path[1024];

void Census::add(const char* key, long long value) {
  if (n >= sizeof buf) return;
  int w = snprintf(buf + n, sizeof buf - n, " %s=%lld", key, value);
  if (w > 0) n += static_cast<size_t>(w);
}

void Census::text(const char* key, const char* value) {
  if (n >= sizeof buf) return;
  int w = snprintf(buf + n, sizeof buf - n, " %s=%s", key, value);
  if (w > 0) n += static_cast<size_t>(w);
}

namespace {

// Calls line(text, len) for each line of a /proc file, read in pieces.
template <class F>
void each_line(const char* path, F line) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  char buf[16384];
  size_t have = 0;
  for (;;) {
    ssize_t r = read(fd, buf + have, sizeof buf - have);
    if (r <= 0) break;
    have += static_cast<size_t>(r);
    size_t start = 0;
    for (size_t i = 0; i < have; ++i)
      if (buf[i] == '\n') { buf[i] = 0; line(buf + start, i - start); start = i + 1; }
    if (start == 0 && have == sizeof buf) { have = 0; continue; }  // an overlong line: dropped
    memmove(buf, buf + start, have - start);
    have -= start;
  }
  close(fd);
}

long long kb_field(const char* s, const char* key) {
  size_t k = strlen(key);
  if (strncmp(s, key, k) != 0) return -1;
  return atoll(s + k);
}

// Guest memory by what a swap does with it.
//   copy:   private and dirty (or swapped out): heaps, stacks, written data, rewritten code;
//           the bytes a swap would keep.
//   cache:  private pages of the read-only shared cache (ikernel's patches): the restored
//           process inherits them from launchd's process.
//   shared: MAP_SHARED (memory entries, IOSurfaces, POSIX shm): mapped again by name.
void memory(Census& c) {
  long long copy = 0, cache = 0, shared = 0, maps = 0;
  int kind = -1;  // of the mapping whose fields follow: 0 copy, 1 cache, 2 shared, -1 not guest
  each_line("/proc/self/smaps", [&](const char* s, size_t) {
    if ((s[0] >= '0' && s[0] <= '9') || (s[0] >= 'a' && s[0] <= 'f')) {
      char* e;
      unsigned long long lo = strtoull(s, &e, 16);
      if (*e != '-') return;  // a field line ("Rss:" etc. start with capitals)
      unsigned long long hi = strtoull(e + 1, &e, 16);
      const char* perms = e + 1;
      if (!vm::in_guest(lo)) { kind = -1; return; }
      ++maps;
      kind = perms[3] == 's' ? 2 : vm::in_ro_cache(lo, hi - lo) ? 1 : 0;
      return;
    }
    if (kind < 0) return;
    long long v;
    if (kind == 2) {
      if ((v = kb_field(s, "Rss:")) >= 0) shared += v;
    } else if ((v = kb_field(s, "Private_Dirty:")) >= 0 || (v = kb_field(s, "Swap:")) >= 0) {
      (kind == 0 ? copy : cache) += v;
    }
  });
  c.add("guest_maps", maps);
  c.add("copy_kb", copy);
  c.add("cache_kb", cache);
  c.add("shared_kb", shared);
}

// Guest fds (below ikernel's own numbers) by kind.
void fds(Census& c) {
  long long files = 0, sockets = 0, pipes = 0, eventfds = 0, epolls = 0, devs = 0, memfds = 0, other = 0;
  int fd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  char buf[4096];
  for (long n; fd >= 0 && (n = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0;) {
    for (long at = 0; at < n;) {
      uint16_t len;
      memcpy(&len, buf + at + 16, 2);
      const char* name = buf + at + 19;
      at += len;
      if (name[0] < '0' || name[0] > '9') continue;
      int num = atoi(name);
      if (num == fd || num >= 1000) continue;  // the listing itself; ikernel's log, fileports, images
      char path[64], target[256];
      snprintf(path, sizeof path, "/proc/self/fd/%d", num);
      ssize_t r = readlink(path, target, sizeof target - 1);
      if (r <= 0) continue;
      target[r] = 0;
      if (!strncmp(target, "socket:", 7)) ++sockets;
      else if (!strncmp(target, "pipe:", 5)) ++pipes;
      else if (strstr(target, "[eventfd]")) ++eventfds;
      else if (strstr(target, "[eventpoll]")) ++epolls;
      else if (!strncmp(target, "/memfd:", 7)) ++memfds;
      else if (!strncmp(target, "/dev/", 5)) ++devs;
      else if (target[0] == '/') ++files;
      else ++other;
    }
  }
  if (fd >= 0) close(fd);
  c.add("fd_files", files);
  c.add("fd_sockets", sockets);
  c.add("fd_pipes", pipes);
  c.add("fd_eventfds", eventfds);
  c.add("fd_epolls", epolls);
  c.add("fd_devs", devs);
  c.add("fd_memfds", memfds);
  c.add("fd_other", other);
}

// Host state no handover carries: POSIX record locks and an armed interval timer.
void host_state(Census& c) {
  long long locks = 0;
  char me[16];
  snprintf(me, sizeof me, " %d ", static_cast<int>(getpid()));
  each_line("/proc/locks", [&](const char* s, size_t) {
    if (strstr(s, "POSIX") && strstr(s, me)) ++locks;  // "1: POSIX ADVISORY WRITE <pid> ..."
  });
  c.add("posix_locks", locks);
  struct itimerval it;
  c.add("itimer", getitimer(ITIMER_REAL, &it) == 0 && (it.it_value.tv_sec || it.it_value.tv_usec));
}

}  // namespace

void swap_census() {
  Census c;
  memory(c);
  fds(c);
  host_state(c);
  ipc::census(c);
  kevent::census(c);
  iokit::census(c);
  gpu::census(c);
  memobj::census(c);
  fileport::census(c);
  signals_census(c);
  logf("ikernel: swap census pid %d (%s) host %d:%.*s", proc::self_pid(), g_exe_path, static_cast<int>(getpid()),
       static_cast<int>(c.n), c.buf);
}


swaprec::RoundTrip swap_eligibility_round_trip(swaprec::Writer& w) {
  swaprec::RoundTrip t{"eligible", false, 0, ""};
  Census c;
  gpu::census(c);
  fileport::census(c);
  host_state(c);
  auto value = [&](const char* key) {
    char k[48];
    snprintf(k, sizeof k, " %s=", key);
    const char* at = strstr(c.buf, k);
    return at ? atoll(at + strlen(k)) : 0;
  };
  struct Hold {
    const char* what;
    long long n;
  } holds[] = {
      {"a GPU context", value("gpu_context")}, {"fileports", value("fileports_held")},
      {"POSIX locks", value("posix_locks")},   {"an itimer", value("itimer")},
      {"asynchronous I/O", bsd_aio::swap_holds()}, {"the torch", torch::swap_holds()},
      {"the audio link", hostlink::swap_holds()},
  };
  const size_t at = w.size();
  w.begin(swaprec::tag("ELIG"));
  int n = 0;
  for (const Hold& h : holds) {
    w.put(h.n);
    if (h.n && !n++) snprintf(t.why, sizeof t.why, "holds %s", h.what);
  }
  w.end();
  t.bytes = w.size() - at;
  t.ok = n == 0;
  return t;
}
}  // namespace idroid

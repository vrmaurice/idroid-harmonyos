// SPDX-License-Identifier: GPL-3.0-or-later

#include "log.h"

#include <sys/stat.h>

#include <cstring>

#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace idroid {

// Silent by default (pass --log missing,trap,... to enable): unbuffered kMissing writes
// otherwise emit hundreds of thousands of lines per boot. Fatal/crash/dump logf() lines
// are unconditional.
uint32_t g_log_mask = 0;
char g_log_only[256];
int64_t g_log_origin_ns = -1;
namespace {
uint32_t g_full = 0;
// The first program's process only, on its one thread; forks come after boot_stages_done().
bool g_stages_done = false;
int64_t g_stage_ns = 0, g_stage_cpu_ns = 0;

int64_t clock_ns(clockid_t clock) {
  struct timespec ts;
  clock_gettime(clock, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
}
uint32_t g_log_full_mask() { return g_full; }

void log_program(const char* base) {
  if (!g_log_only[0]) return;
  if (!g_full) g_full = g_log_mask;
  constexpr uint32_t kDetail = static_cast<uint32_t>(Log::kTrap) | static_cast<uint32_t>(Log::kEnter) |
                               static_cast<uint32_t>(Log::kVm) | static_cast<uint32_t>(Log::kPath) |
                               static_cast<uint32_t>(Log::kCaller);
  bool match = false;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) match = true;
    p += len + (e ? 1 : 0);
  }
  g_log_mask = match ? g_full : (g_full & ~kDetail);
}

void log_init() {
  // Its own open file description in append mode when stderr is a file: guests share
  // stdout/stderr's offset and may seek it (or write over the kernel's lines).
  char link[64], path[512];
  snprintf(link, sizeof link, "/proc/self/fd/2");
  ssize_t n = readlink(link, path, sizeof path - 1);
  struct stat st;
  if (n > 0 && fstat(2, &st) == 0 && S_ISREG(st.st_mode)) {
    path[n] = 0;
    int fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
      dup3(fd, kLogFd, O_CLOEXEC);
      close(fd);
      return;
    }
  }
  dup3(2, kLogFd, O_CLOEXEC);
}

bool is_log_file(int fd, const char* path) {
  struct stat a, b;
  if (fstat(kLogFd, &a) != 0 || !S_ISREG(a.st_mode)) return false;
  int r = path ? stat(path, &b) : fstat(fd, &b);
  return r == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

void vlogf(const char* fmt, va_list ap) {
  char buf[4608];
  int at = 0;
  if (g_log_origin_ns >= 0) {
    const int64_t ms = (clock_ns(CLOCK_BOOTTIME) - g_log_origin_ns) / 1000000;
    at = snprintf(buf, sizeof buf, "[%lld.%03lld] ", static_cast<long long>(ms / 1000), static_cast<long long>(ms % 1000));
  }
  int n = vsnprintf(buf + at, sizeof buf - 1 - at, fmt, ap);
  if (n < 0) return;
  n += at;
  if (n > static_cast<int>(sizeof buf) - 2) n = sizeof buf - 2;
  if (n == 0 || buf[n - 1] != '\n') buf[n++] = '\n';
  ssize_t ignored = write(kLogFd, buf, n);
  (void)ignored;
}

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(fmt, ap);
  va_end(ap);
}

void boot_stage(const char* what) {
  if (g_stages_done || g_log_origin_ns < 0) return;
  const int64_t now = clock_ns(CLOCK_BOOTTIME), cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
  logf("ikernel: boot stage: %s (+%lld ms, cpu %lld ms)", what,
       static_cast<long long>(g_stage_ns ? (now - g_stage_ns) / 1000000 : 0),
       static_cast<long long>((cpu - g_stage_cpu_ns) / 1000000));
  g_stage_ns = now;
  g_stage_cpu_ns = cpu;
}

void boot_stages_done() { g_stages_done = true; }

void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  logf("ikernel: fatal:");
  vlogf(fmt, ap);
  va_end(ap);
  _exit(134);
}

}  // namespace idroid

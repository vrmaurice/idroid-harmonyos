// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the watch for threads the host leaves spinning on a branch to a signed pointer
// (kernel/signed_pc.h): which pcs have that shape, the /proc lines it reads, and that it sends
// its signal to a process that takes minor faults without end, once its thread runs and takes
// the signal, and to no other. Prints what a branch to a tagged pointer does here.
//   scripts/test-host.sh
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdarg>
#include <initializer_list>

#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/signed_pc.h"

using namespace idroid;

// What signed_pc.cpp takes from the rest of the kernel, for its thread and its log.
namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
  fflush(stdout);  // (log_branches' children end with _exit)
}
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { return 1; }
namespace proc {
int host_pids(int32_t*, int) { return 0; }
}
namespace shm {
void* alloc(size_t) { return nullptr; }
}
}  // namespace idroid

static int g_failed = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++g_failed; } } while (0)

static int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void wait_ms(long ms) {
  timespec ts{ms / 1000, ms % 1000 * 1000000};
  nanosleep(&ts, nullptr);
}

constexpr int kSig = kSuspendSignal;

static void on_signal(int) { _exit(7); }

// A child that takes minor faults without end (or sleeps), until the signal ends it with 7.
static pid_t child(bool faults, bool blocked) {
  const pid_t pid = fork();
  if (pid) return pid;
  prctl(PR_SET_PDEATHSIG, SIGKILL);
  signal(kSig, on_signal);
  if (blocked) {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, kSig);
    sigprocmask(SIG_BLOCK, &s, nullptr);
  }
  if (!faults)
    while (true) pause();
  constexpr size_t kLen = 64 * 4096;
  auto* p = static_cast<volatile char*>(mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  while (true) {
    for (size_t at = 0; at < kLen; at += 4096) p[at] = 1;
    madvise(const_cast<char*>(p), kLen, MADV_DONTNEED);
  }
}

static bool ended_by_signal(pid_t pid) {
  int st = 0;
  return waitpid(pid, &st, WNOHANG) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 7;
}

int main() {
  // The hung boot's pc, and pcs whose faults were delivered.
  CHECK(signed_pc::only_top_byte(0x2d000001d3899458));
  CHECK(!signed_pc::only_top_byte(0x771b0001d3899458));
  CHECK(!signed_pc::only_top_byte(0x001b0001d3899458));
  CHECK(!signed_pc::only_top_byte(0x00000001d3899458));
  CHECK(!signed_pc::only_top_byte(0x2d00f001d3899458));
  CHECK(!signed_pc::only_top_byte(0x0000007e44d00000));

  uint64_t f = 0;
  CHECK(signed_pc::stat_field("42189 (launchd) R 41930 154 0 0 0 4194304 69635564 69635564 1372 1372 3326 47773 1", 10, &f) &&
        f == 69635564);
  CHECK(signed_pc::stat_field("42189 (launchd) R 41930 154 0 0 0 4194304 69635564 69635564 1372 1372 3326 47773 1", 15, &f) &&
        f == 47773);
  CHECK(signed_pc::stat_field("7 (a) b (c) S 1 2 0 0 0 64 12 0 0", 10, &f) && f == 12);
  CHECK(!signed_pc::stat_field("7 (a) S 1 2", 10, &f));
  CHECK(!signed_pc::stat_field("", 10, &f));

  CHECK(signed_pc::runs_and_takes("Name:\tx\nState:\tR (running)\nSigBlk:\t0000000080001204\n", 63));
  CHECK(!signed_pc::runs_and_takes("Name:\tx\nState:\tS (sleeping)\nSigBlk:\t0000000000000000\n", 63));
  CHECK(!signed_pc::runs_and_takes("Name:\tx\nState:\tR (running)\nSigBlk:\t4000000000000000\n", 63));
  CHECK(!signed_pc::runs_and_takes("Name:\tx\nState:\tR (running)\n", 63));

  int64_t cpu = 0;
  CHECK(signed_pc::cpu_time(getpid(), &cpu) && cpu > 0);
  CHECK(!signed_pc::cpu_time(0x7ffffff0, &cpu));

  const pid_t busy = child(true, false), idle = child(false, false), deaf = child(true, true);
  const int32_t pids[] = {busy, idle, deaf, 0x7ffffff0};
  static signed_pc::Watch w;
  wait_ms(100);
  CHECK(w.look(pids, 4, now_ns(), kSig) == 0);  // nothing to compare with yet
  wait_ms(500);
  const int64_t t0 = now_ns();
  int sent = 0;
  for (int i = 0; i < 20 && !sent; ++i) {  // (it may be caught between two of its faults, not running)
    sent = w.look(pids, 4, now_ns(), kSig);
    if (!sent) wait_ms(100);
  }
  printf("signedpctest: a look took %lld us\n", static_cast<long long>((now_ns() - t0) / 1000));
  CHECK(sent == 1);
  wait_ms(200);
  CHECK(ended_by_signal(busy));
  CHECK(!ended_by_signal(idle));
  CHECK(!ended_by_signal(deaf));
  // One started since the last look is found at the next.
  w.look(pids + 1, 1, now_ns(), kSig);
  const pid_t late = child(true, false);
  wait_ms(400);
  sent = 0;
  for (int i = 0; i < 3 && !sent; ++i) sent = w.look(&late, 1, now_ns(), kSig);
  CHECK(sent == 1);
  wait_ms(200);
  CHECK(ended_by_signal(late));
  for (pid_t p : {busy, idle, deaf, late}) kill(p, SIGKILL);
  while (waitpid(-1, nullptr, 0) > 0) {}

  fflush(stdout);
  signed_pc::log_branches();
  fflush(stdout);
  printf(g_failed ? "signedpctest: %d failed\n" : "signedpctest: ok\n", g_failed);
  return g_failed != 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later

#include "compat/host_probe.h"

#ifdef __ANDROID__
#include <android/api-level.h>
#endif
#include <asm/sigcontext.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/netlink.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <string>
#include <vector>

#include "signed_pc.h"
#include "vm.h"

namespace idroid::compat {
namespace {

constexpr int kProbeTimeoutMs = 4000;

#ifndef PR_PAC_SET_ENABLED_KEYS
constexpr int kPrPacSetEnabledKeys = 60;
#else
constexpr int kPrPacSetEnabledKeys = PR_PAC_SET_ENABLED_KEYS;
#endif

#ifndef MFD_CLOEXEC
constexpr unsigned int kMfdCloexec = 1u;
#else
constexpr unsigned int kMfdCloexec = MFD_CLOEXEC;
#endif

#ifndef FALLOC_FL_KEEP_SIZE
constexpr int kFallocKeepSize = 0x01;
#else
constexpr int kFallocKeepSize = FALLOC_FL_KEEP_SIZE;
#endif

#ifndef FALLOC_FL_PUNCH_HOLE
constexpr int kFallocPunchHole = 0x02;
#else
constexpr int kFallocPunchHole = FALLOC_FL_PUNCH_HOLE;
#endif

const char* sig_name(int sig) {
  switch (sig) {
    case SIGILL: return "SIGILL";
    case SIGTRAP: return "SIGTRAP";
    case SIGABRT: return "SIGABRT";
    case SIGBUS: return "SIGBUS";
    case SIGFPE: return "SIGFPE";
    case SIGKILL: return "SIGKILL";
    case SIGSEGV: return "SIGSEGV";
    case SIGPIPE: return "SIGPIPE";
    case SIGALRM: return "SIGALRM";
    case SIGTERM: return "SIGTERM";
    case SIGSYS: return "SIGSYS";
    default: return "SIG?";
  }
}

void write_all(int fd, const char* data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, data + off, len - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
}

void replyf(int fd, const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n > 0) write_all(fd, buf, static_cast<size_t>(n < static_cast<int>(sizeof buf) ? n : sizeof buf - 1));
}

// Per-child signal catchers so catchable SIGSYS/SIGILL/SIGSEGV report exact details
// (si_syscall / si_code / si_addr) instead of just an exit signal.
int g_child_out_fd = -1;
sigjmp_buf g_child_jmp;
volatile int g_caught_sig = 0;
volatile int g_caught_code = 0;
volatile int g_caught_syscall = 0;
volatile uint64_t g_caught_addr = 0;

void child_sig_handler(int sig, siginfo_t* si, void*) {
  g_caught_sig = sig;
  g_caught_code = si ? si->si_code : 0;
  g_caught_syscall = (sig == SIGSYS && si) ? si->si_syscall : 0;
  g_caught_addr = si ? reinterpret_cast<uint64_t>(si->si_addr) : 0;
  siglongjmp(g_child_jmp, sig ? sig : 1);
}

void install_child_trap_handlers() {
  struct sigaction sa{};
  sa.sa_sigaction = child_sig_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for (int s : {SIGSYS, SIGILL, SIGSEGV, SIGBUS, SIGTRAP, SIGFPE}) sigaction(s, &sa, nullptr);
}

template <typename Fn>
void run_isolated(const char* name, Fn&& fn, int timeout_ms = kProbeTimeoutMs) {
  fflush(stdout);
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) != 0) {
    printf("%s=probe_error (pipe2 errno=%d %s)\n", name, errno, strerror(errno));
    return;
  }
  pid_t pid = fork();
  if (pid < 0) {
    int err = errno;
    close(pipefd[0]);
    close(pipefd[1]);
    printf("%s=probe_error (fork errno=%d %s)\n", name, err, strerror(err));
    return;
  }
  if (pid == 0) {
    close(pipefd[0]);
    g_child_out_fd = pipefd[1];
    install_child_trap_handlers();
    int trapped = sigsetjmp(g_child_jmp, 1);
    if (trapped != 0) {
      if (g_caught_sig == SIGSYS) {
        replyf(pipefd[1], "sigsys (syscall=%d code=%d)", g_caught_syscall, g_caught_code);
      } else {
        replyf(pipefd[1], "signal (%s sig=%d code=%d addr=%#llx)",
               sig_name(g_caught_sig), g_caught_sig, g_caught_code,
               static_cast<unsigned long long>(g_caught_addr));
      }
      _exit(0);
    }
    fn(pipefd[1]);
    _exit(0);
  }

  close(pipefd[1]);
  std::string out;
  char buf[512];
  struct timespec start{};
  clock_gettime(CLOCK_MONOTONIC, &start);
  bool timed_out = false;

  for (;;) {
    struct timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L + (now.tv_nsec - start.tv_nsec) / 1000000L;
    int remain = timeout_ms - static_cast<int>(elapsed_ms);
    if (remain <= 0) {
      timed_out = true;
      break;
    }
    struct pollfd pfd{pipefd[0], POLLIN, 0};
    int pr = poll(&pfd, 1, remain);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) {
      timed_out = true;
      break;
    }
    ssize_t n = read(pipefd[0], buf, sizeof buf);
    if (n > 0) {
      out.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      break;
    }
  }
  close(pipefd[0]);

  if (timed_out) kill(pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  if (timed_out) {
    printf("%s=timeout (%d ms)%s%s\n", name, timeout_ms, out.empty() ? "" : " partial=", out.c_str());
  } else if (WIFSIGNALED(status)) {
    int s = WTERMSIG(status);
    printf("%s=killed (%s sig=%d)%s%s\n", name, sig_name(s), s, out.empty() ? "" : " partial=", out.c_str());
  } else if (!out.empty()) {
    printf("%s=%s\n", name, out.c_str());
  } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
    printf("%s=exit (%d)\n", name, WEXITSTATUS(status));
  } else {
    printf("%s=empty\n", name);
  }
}

void print_system_section() {
  printf("[system]\n");
  struct utsname u{};
  if (uname(&u) == 0) {
    printf("uname_sysname=%s\n", u.sysname);
    printf("uname_release=%s\n", u.release);
    printf("uname_version=%s\n", u.version);
    printf("uname_machine=%s\n", u.machine);
  } else {
    printf("uname=fail (errno=%d %s)\n", errno, strerror(errno));
  }
  printf("page_size=%ld\n", sysconf(_SC_PAGESIZE));
  printf("ncpu_conf=%ld\n", sysconf(_SC_NPROCESSORS_CONF));
  printf("ncpu_onln=%ld\n", sysconf(_SC_NPROCESSORS_ONLN));
  printf("uid=%u euid=%u pid=%d\n", static_cast<unsigned>(getuid()),
         static_cast<unsigned>(geteuid()), static_cast<int>(getpid()));
#ifdef __ANDROID__
  printf("android_api_level=%d\n", android_get_device_api_level());
#else
  printf("android_api_level=non-android\n");
#endif
  struct sysinfo si{};
  if (sysinfo(&si) == 0) {
    uint64_t total = static_cast<uint64_t>(si.totalram) * si.mem_unit;
    uint64_t free_ram = static_cast<uint64_t>(si.freeram) * si.mem_unit;
    printf("sysinfo_totalram_mb=%llu\n", static_cast<unsigned long long>(total >> 20));
    printf("sysinfo_freeram_mb=%llu\n", static_cast<unsigned long long>(free_ram >> 20));
  } else {
    printf("sysinfo=fail (errno=%d %s)\n", errno, strerror(errno));
  }

  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    printf("rlimit_nofile_init=cur:%llu max:%llu\n",
           static_cast<unsigned long long>(rl.rlim_cur),
           static_cast<unsigned long long>(rl.rlim_max));
  } else {
    printf("rlimit_nofile_init=fail (errno=%d %s)\n", errno, strerror(errno));
  }
  if (getrlimit(RLIMIT_STACK, &rl) == 0) {
    printf("rlimit_stack_init=cur:%llu max:%llu\n",
           static_cast<unsigned long long>(rl.rlim_cur),
           static_cast<unsigned long long>(rl.rlim_max));
  }
  if (getrlimit(RLIMIT_AS, &rl) == 0) {
    printf("rlimit_as_init=cur:%llu max:%llu\n",
           static_cast<unsigned long long>(rl.rlim_cur),
           static_cast<unsigned long long>(rl.rlim_max));
  }
  void* probe_anon = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (probe_anon != MAP_FAILED) {
    printf("mmap_null_addr=%p\n", probe_anon);
    munmap(probe_anon, 4096);
  }
  printf("sbrk_0=%p\n", sbrk(0));
  run_isolated("rlimit_nofile_raise_16384", [](int fd) {
    struct rlimit cur{};
    if (getrlimit(RLIMIT_NOFILE, &cur) != 0) {
      replyf(fd, "fail (getrlimit errno=%d %s)", errno, strerror(errno));
      return;
    }
    struct rlimit want{16384, cur.rlim_max > 16384 ? cur.rlim_max : 16384};
    int r = setrlimit(RLIMIT_NOFILE, &want);
    if (r != 0 && cur.rlim_max < 16384) {
      want = {cur.rlim_max, cur.rlim_max};
      r = setrlimit(RLIMIT_NOFILE, &want);
    }
    struct rlimit after{};
    getrlimit(RLIMIT_NOFILE, &after);
    replyf(fd, "%s (cur:%llu max:%llu errno=%d)", r == 0 ? "ok" : "capped",
           static_cast<unsigned long long>(after.rlim_cur),
           static_cast<unsigned long long>(after.rlim_max), r == 0 ? 0 : errno);
  });

  run_isolated("pr_get_dumpable", [](int fd) {
    int v = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
    if (v < 0) replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
    else replyf(fd, "ok (%d)", v);
  });

  {
    int fd = open("/proc/sys/kernel/yama/ptrace_scope", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      char c = 0;
      ssize_t n = read(fd, &c, 1);
      close(fd);
      printf("yama_ptrace_scope=%c\n", n == 1 ? c : '?');
    } else {
      printf("yama_ptrace_scope=unreadable (errno=%d)\n", errno);
    }
  }
  {
    int fd = open("/proc/self/auxv", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      char buf[4096];
      ssize_t total = 0, n;
      while ((n = read(fd, buf, sizeof buf)) > 0) total += n;
      close(fd);
      printf("proc_self_auxv=ok (%zd bytes)\n", total);
    } else {
      printf("proc_self_auxv=fail (errno=%d %s)\n", errno, strerror(errno));
    }
  }
  {
    char exe[512] = {};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
      exe[n] = 0;
      printf("proc_self_exe=%s\n", exe);
    } else {
      printf("proc_self_exe=fail (errno=%d %s)\n", errno, strerror(errno));
    }
  }
  {
    int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      uint64_t entry = 0;
      uint64_t vpn = reinterpret_cast<uint64_t>(&entry) / static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
      ssize_t n = pread(fd, &entry, sizeof entry, static_cast<off_t>(vpn * sizeof entry));
      int err = errno;
      close(fd);
      if (n == sizeof entry) printf("proc_self_pagemap=ok (entry=%#llx)\n", static_cast<unsigned long long>(entry));
      else printf("proc_self_pagemap=read_fail (n=%zd errno=%d %s)\n", n, err, strerror(err));
    } else {
      printf("proc_self_pagemap=fail (errno=%d %s)\n", errno, strerror(errno));
    }
  }
  {
    DIR* d = opendir("/proc/self/task");
    if (d) {
      int count = 0;
      while (dirent* e = readdir(d))
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9') ++count;
      closedir(d);
      printf("proc_self_task=ok (%d threads)\n", count);
    } else {
      printf("proc_self_task=fail (errno=%d %s)\n", errno, strerror(errno));
    }
  }
  {
    FILE* f = fopen("/proc/self/maps", "r");
    if (f) {
      char line[512];
      int lines = 0, guest_overlaps = 0;
      uint64_t min_lo = UINT64_MAX, max_hi = 0;
      std::string overlap_sample;
      while (fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;
        if (sscanf(line, "%llx-%llx", &lo, &hi) == 2) {
          ++lines;
          if (lo < min_lo) min_lo = lo;
          if (hi > max_hi) max_hi = hi;
          if (hi > vm::kGuestLo && lo < vm::kGuestHiDefault) {
            ++guest_overlaps;
            if (overlap_sample.size() < 240) {
              if (!overlap_sample.empty()) overlap_sample += "; ";
              size_t len = strlen(line);
              while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
              overlap_sample += line;
            }
          }
        }
      }
      fclose(f);
      printf("proc_self_maps=ok (lines=%d range=%#llx..%#llx guest_overlaps=%d)\n",
             lines, static_cast<unsigned long long>(min_lo),
             static_cast<unsigned long long>(max_hi), guest_overlaps);
      if (!overlap_sample.empty()) printf("proc_self_maps_guest_overlaps=%s\n", overlap_sample.c_str());
    } else {
      printf("proc_self_maps=fail (errno=%d %s)\n", errno, strerror(errno));
    }
  }
  // Dump full /proc/self/maps (capped at 80 lines) so VA layout and Scudo placement are exact.
  {
    FILE* f = fopen("/proc/self/maps", "r");
    if (f) {
      printf("[maps_full]\n");
      char line[512];
      int n = 0;
      while (n < 80 && fgets(line, sizeof line, f)) {
        printf("%s", line);
        ++n;
      }
      fclose(f);
    }
  }
  {
    FILE* f = fopen("/proc/cpuinfo", "r");
    if (f) {
      char line[1024];
      bool found = false;
      while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "Features", 8) == 0) {
          char* colon = strchr(line, ':');
          if (colon) {
            char* s = colon + 1;
            while (*s == ' ' || *s == '\t') ++s;
            size_t len = strlen(s);
            while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) s[--len] = 0;
            printf("proc_cpuinfo_features=%s\n", s);
            found = true;
            break;
          }
        }
      }
      fclose(f);
      if (!found) printf("proc_cpuinfo_features=none\n");
    } else {
      printf("proc_cpuinfo_features=fail (errno=%d %s)\n", errno, strerror(errno));
    }
  }
}

void print_isa_section() {
  printf("\n[isa]\n");
  const unsigned long hw = getauxval(AT_HWCAP);
  const unsigned long hw2 = getauxval(AT_HWCAP2);
  printf("at_hwcap=%#lx\n", hw);
  printf("at_hwcap2=%#lx\n", hw2);
  printf("hwcap_decoded=atomics:%d lrcpc:%d jscvt:%d paca:%d pacg:%d sha3:%d uscat_lse2:%d fp16:%d dotprod:%d\n",
         (hw & HWCAP_ATOMICS) != 0, (hw & HWCAP_LRCPC) != 0, (hw & HWCAP_JSCVT) != 0,
         (hw & HWCAP_PACA) != 0, (hw & HWCAP_PACG) != 0, (hw & HWCAP_SHA3) != 0,
         (hw & HWCAP_USCAT) != 0, (hw & HWCAP_FPHP) != 0, (hw & HWCAP_ASIMDDP) != 0);

  run_isolated("insn_lse_cas_ldadd", [](int fd) {
    uint64_t v = 1, w = 2;
    uint64_t* p = &v;
    asm volatile(".arch_extension lse\n cas %0, %1, [%2]" : "+r"(w) : "r"(w), "r"(p) : "memory");
    asm volatile(".arch_extension lse\n ldadd %1, %0, [%2]" : "=r"(w) : "r"(w), "r"(p) : "memory");
    replyf(fd, "ok");
  });
  run_isolated("insn_rcpc_ldapr", [](int fd) {
    uint64_t v = 1, w = 0;
    uint64_t* p = &v;
    asm volatile(".arch_extension rcpc\n ldapr %0, [%1]" : "=r"(w) : "r"(p) : "memory");
    replyf(fd, "ok");
  });
  run_isolated("insn_jscvt_fjcvtzs", [](int fd) {
    asm volatile(".arch armv8.3-a\n fmov d0, #1.0\n fjcvtzs w9, d0" ::: "d0", "x9");
    replyf(fd, "ok");
  });
  run_isolated("insn_sha3_eor3", [](int fd) {
    asm volatile(".arch armv8.2-a+sha3\n eor3 v0.16b, v1.16b, v2.16b, v3.16b" ::: "v0", "v1", "v2", "v3");
    replyf(fd, "ok");
  });
  run_isolated("insn_pacia_autia_default", [](int fd) {
    uint64_t orig = 0x0000000123456780ull;
    uint64_t mod = 0x1122334455667788ull;
    uint64_t signed_v = orig;
    asm volatile(".arch armv8.3-a\n pacia %0, %1" : "+r"(signed_v) : "r"(mod));
    uint64_t aut_unsigned = orig;
    asm volatile(".arch armv8.3-a\n autia %0, %1" : "+r"(aut_unsigned) : "r"(mod));
    bool keys_active = (signed_v != orig) || (aut_unsigned != orig);
    replyf(fd, "ok (pacia_changed=%d autia_unsigned_unchanged=%d keys_active=%d)",
           signed_v != orig, aut_unsigned == orig, keys_active);
  });
  run_isolated("insn_ldraa_unsigned_default", [](int fd) {
    uint64_t v = 0x55aa;
    uint64_t* p = &v;
    uint64_t out = 0;
    asm volatile(".arch armv8.3-a\n ldraa %0, [%1]" : "=r"(out) : "r"(p) : "memory");
    replyf(fd, "ok (val=%#llx)", static_cast<unsigned long long>(out));
  });
  // A branch to a signed pointer: with bits 48-54 clear, does its fault arrive (signed_pc.h)?
  run_isolated("branch_tag_top_byte", [](int fd) {
    char line[200];
    signed_pc::try_branch(0x2dull << 56, line, sizeof line);
    replyf(fd, "%s", line);
  });
  run_isolated("branch_tag_bits_48_up", [](int fd) {
    char line[200];
    signed_pc::try_branch(0x771bull << 48, line, sizeof line);
    replyf(fd, "%s", line);
  });
  run_isolated("insn_pacga", [](int fd) {
    uint64_t a = 0x0123456789abcdefull, b = 0xfedcba9876543210ull, out = 0;
    asm volatile(".arch armv8.3-a\n pacga %0, %1, %2" : "=r"(out) : "r"(a), "r"(b));
    replyf(fd, "ok (code=%#llx)", static_cast<unsigned long long>(out));
  });
  run_isolated("pr_pac_set_enabled_keys_noop", [](int fd) {
    int r = prctl(kPrPacSetEnabledKeys, 0, 0, 0, 0);
    if (r == 0) replyf(fd, "ok");
    else replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
  });
  run_isolated("pr_pac_set_enabled_keys_disable", [](int fd) {
    int r = prctl(kPrPacSetEnabledKeys, 0xf, 0, 0, 0);
    if (r != 0) {
      replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
      return;
    }
    uint64_t orig = 0x1234ull, mod = 0x5678ull;
    uint64_t v = orig;
    asm volatile(".arch armv8.3-a\n autia %0, %1" : "+r"(v) : "r"(mod));
    uint64_t target = 0xfeed;
    uint64_t* p = &target;
    uint64_t out = 0;
    asm volatile(".arch armv8.3-a\n ldraa %0, [%1]" : "=r"(out) : "r"(p) : "memory");
    replyf(fd, "ok (autia_unchanged=%d ldraa_ok=%d)", v == orig, out == target);
  });
  run_isolated("pacga_per_core", [](int fd) {
    int ran = 0, trapped = 0, differ = 0;
    uint64_t first = 0;
    bool have_first = false;
    for (int cpu = 0; cpu < 16; ++cpu) {
      cpu_set_t set;
      CPU_ZERO(&set);
      CPU_SET(cpu, &set);
      if (sched_setaffinity(0, sizeof set, &set) != 0) continue;
      if (sigsetjmp(g_child_jmp, 1) != 0) {
        ++trapped;
        continue;
      }
      register uint64_t v asm("x0") = 0x0123456789abcdefull;
      register uint64_t m asm("x1") = 0xfedcba9876543210ull;
      asm volatile(".inst 0x9ac13000" : "+r"(v) : "r"(m));
      ++ran;
      if (!have_first) { first = v; have_first = true; }
      else if (v != first) differ = 1;
    }
    replyf(fd, "ok (ran=%d trapped=%d differ=%d)", ran, trapped, differ);
  });
  run_isolated("sysreg_counters", [](int fd) {
    uint64_t frq = 0, t0 = 0, t1 = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    struct timespec s0{}, s1{};
    clock_gettime(CLOCK_MONOTONIC_RAW, &s0);
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(t0));
    struct timespec pause{0, 20 * 1000 * 1000};
    nanosleep(&pause, nullptr);
    clock_gettime(CLOCK_MONOTONIC_RAW, &s1);
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(t1));
    uint64_t ns = static_cast<uint64_t>((s1.tv_sec - s0.tv_sec) * 1000000000LL + (s1.tv_nsec - s0.tv_nsec));
    uint64_t measured = ns > 0 && t1 > t0 ? static_cast<uint64_t>(static_cast<double>(t1 - t0) * 1e9 / ns) : 0;
    struct timespec bt{};
    int bt_ok = clock_gettime(CLOCK_BOOTTIME, &bt) == 0;
    replyf(fd, "ok (cntfrq=%llu measured_hz=%llu boottime=%d)",
           static_cast<unsigned long long>(frq), static_cast<unsigned long long>(measured), bt_ok);
  });
  run_isolated("sysreg_cntpct_el0", [](int fd) {
    uint64_t v = 0;
    asm volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
    replyf(fd, "ok (%llu)", static_cast<unsigned long long>(v));
  });
  run_isolated("sysreg_tpidr_el0_rw", [](int fd) {
    uint64_t orig = 0, got = 0;
    constexpr uint64_t kMagic = 0x123456789abcde00ull;
    asm volatile("mrs %0, tpidr_el0" : "=r"(orig));
    asm volatile("msr tpidr_el0, %0" :: "r"(kMagic));
    asm volatile("mrs %0, tpidr_el0" : "=r"(got));
    asm volatile("msr tpidr_el0, %0" :: "r"(orig));
    replyf(fd, got == kMagic ? "ok" : "mismatch");
  });
  run_isolated("sysreg_tpidrro_el0", [](int fd) {
    uint64_t v = 0;
    asm volatile("mrs %0, tpidrro_el0" : "=r"(v));
    replyf(fd, "ok (%#llx)", static_cast<unsigned long long>(v));
  });
}

volatile int g_seccomp_seen = 0;
volatile int g_seccomp_nr = -1;
volatile uint64_t g_seccomp_pc = 0;
void probe_seccomp_handler(int, siginfo_t* si, void* ucv) {
  g_seccomp_seen = 1;
  g_seccomp_nr = si ? si->si_syscall : -1;
  auto* uc = static_cast<ucontext_t*>(ucv);
  g_seccomp_pc = uc->uc_mcontext.pc;
  uc->uc_mcontext.regs[0] = 42;
}

void probe_seccomp_mode(int fd, bool use_tsync) {
  // Allocate at a non-colliding address via mmap(nullptr) so we never overwrite Scudo's heap.
  void* code = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (code == MAP_FAILED) {
    replyf(fd, "fail (mmap code errno=%d %s)", errno, strerror(errno));
    return;
  }
  auto* c = static_cast<uint32_t*>(code);
  c[0] = 0xd2800030u;  // mov x16, #1
  c[1] = 0xd4001001u;  // svc #0x80
  c[2] = 0xd65f03c0u;  // ret
  __builtin___clear_cache(reinterpret_cast<char*>(c), reinterpret_cast<char*>(c + 3));

  const uint64_t lo = reinterpret_cast<uint64_t>(code);
  const uint64_t hi = lo + 0x4000;
  const uint32_t lo_hi = static_cast<uint32_t>(lo >> 32);
  const uint32_t lo_lo = static_cast<uint32_t>(lo & 0xffffffffu);
  const uint32_t hi_lo = static_cast<uint32_t>(hi & 0xffffffffu);
  // Match exact 64-bit IP in [lo, hi) (same upper 32 bits, lower 32 bits in [lo_lo, hi_lo)).
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, lo_hi, 0, 4),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer)),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_lo, 0, 2),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, hi_lo, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  struct sigaction sa{};
  sa.sa_sigaction = probe_seccomp_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGSYS, &sa, nullptr) != 0) {
    replyf(fd, "fail (sigaction errno=%d %s)", errno, strerror(errno));
    return;
  }
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    replyf(fd, "fail (no_new_privs errno=%d %s)", errno, strerror(errno));
    return;
  }
  long r = use_tsync
               ? syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog)
               : prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0);
  if (r != 0) {
    replyf(fd, "fail (install errno=%d %s)", errno, strerror(errno));
    return;
  }
  g_seccomp_seen = 0;
  g_seccomp_nr = -1;
  g_seccomp_pc = 0;
  long ans = reinterpret_cast<long (*)(void)>(code)();
  pid_t p = getpid();
  replyf(fd, (g_seccomp_seen && ans == 42 && p > 0) ? "ok (code=%p seen=%d nr=%d pc=%#llx ret=%ld host_pid=%d)"
                                                    : "unexpected (code=%p seen=%d nr=%d pc=%#llx ret=%ld host_pid=%d)",
         code, g_seccomp_seen, g_seccomp_nr, static_cast<unsigned long long>(g_seccomp_pc), ans, static_cast<int>(p));
}

volatile int g_alt_ran = 0;
volatile int g_alt_on_stack = 0;
volatile int g_alt_fpsimd_found = 0;
volatile uint64_t g_alt_tpidr_seen = 0;
volatile uint64_t g_alt_stack_lo = 0;
volatile uint64_t g_alt_stack_hi = 0;
uint64_t g_recover_pc = 0;

void probe_alt_sig_handler(int, siginfo_t*, void* ucv) {
  g_alt_ran = 1;
  uint64_t sp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
  g_alt_on_stack = (sp >= g_alt_stack_lo && sp < g_alt_stack_hi) ? 1 : 0;
  uint64_t tp = 0;
  asm volatile("mrs %0, tpidr_el0" : "=r"(tp));
  g_alt_tpidr_seen = tp;
  auto* uc = static_cast<ucontext_t*>(ucv);
  auto* p = uc->uc_mcontext.__reserved;
  auto* end = p + sizeof uc->uc_mcontext.__reserved;
  while (static_cast<size_t>(end - p) >= sizeof(_aarch64_ctx)) {
    auto* hdr = reinterpret_cast<_aarch64_ctx*>(p);
    if (hdr->size < sizeof *hdr || (hdr->size & 15) || hdr->size > end - p) break;
    if (hdr->magic == FPSIMD_MAGIC && hdr->size == sizeof(fpsimd_context)) {
      g_alt_fpsimd_found = 1;
      break;
    }
    p += hdr->size;
  }
  if (g_recover_pc) uc->uc_mcontext.pc = g_recover_pc;
}

extern "C" void probe_fault_insn();
extern "C" void probe_fault_recover();
asm(
    ".text\n"
    ".p2align 2\n"
    "probe_fault_insn:\n"
    "  mov x9, #0\n"
    "  ldr w0, [x9]\n"
    "  mov w0, #0\n"
    "  ret\n"
    "probe_fault_recover:\n"
    "  mov w0, #77\n"
    "  ret\n"
);

void print_seccomp_signals_section() {
  printf("\n[seccomp_signals]\n");
  run_isolated("pr_set_no_new_privs", [](int fd) {
    int r = prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    if (r == 0) replyf(fd, "ok");
    else replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
  });
  run_isolated("seccomp_tsync_ip_trap", [](int fd) { probe_seccomp_mode(fd, true); });
  run_isolated("seccomp_prctl_ip_trap", [](int fd) { probe_seccomp_mode(fd, false); });
  // Distinguish: (1) does HMKernel dispatch svc #0x80 at all?
  // (2) does SECCOMP_RET_TRAP fire on nr==9999 for svc #0 vs svc #0x80?
  // (3) is seccomp_data.instruction_pointer populated or zero?
  run_isolated("svc80_raw_getpid", [](int fd) {
    void* code = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) { replyf(fd, "fail (mmap)"); return; }
    auto* c = static_cast<uint32_t*>(code);
    c[0] = 0xd2801588u;  // mov x8, #172 (SYS_getpid)
    c[1] = 0xd4001001u;  // svc #0x80
    c[2] = 0xd65f03c0u;  // ret
    __builtin___clear_cache(reinterpret_cast<char*>(c), reinterpret_cast<char*>(c + 3));
    long r = reinterpret_cast<long (*)(void)>(code)();
    replyf(fd, "ret=%ld expected_pid=%d", r, static_cast<int>(getpid()));
  });
  run_isolated("seccomp_svc0_nr_trap", [](int fd) {
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9999, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {sizeof f / sizeof f[0], f};
    struct sigaction sa{};
    sa.sa_sigaction = probe_seccomp_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSYS, &sa, nullptr);
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    long ir = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (ir != 0) { replyf(fd, "fail (install errno=%d)", errno); return; }
    g_seccomp_seen = 0; g_seccomp_nr = -1; g_seccomp_pc = 0;
    long ans = syscall(9999);
    replyf(fd, "seen=%d nr=%d pc=%#llx ret=%ld errno=%d", g_seccomp_seen, g_seccomp_nr,
           static_cast<unsigned long long>(g_seccomp_pc), ans, errno);
  });
  run_isolated("seccomp_svc80_nr_trap", [](int fd) {
    void* code = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) { replyf(fd, "fail (mmap)"); return; }
    auto* c = static_cast<uint32_t*>(code);
    c[0] = 0xd284e1e8u;  // mov x8, #9999 (0x270f)
    c[1] = 0xd4001001u;  // svc #0x80
    c[2] = 0xd65f03c0u;  // ret
    __builtin___clear_cache(reinterpret_cast<char*>(c), reinterpret_cast<char*>(c + 3));
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9999, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {sizeof f / sizeof f[0], f};
    struct sigaction sa{};
    sa.sa_sigaction = probe_seccomp_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSYS, &sa, nullptr);
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    long ir = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (ir != 0) { replyf(fd, "fail (install errno=%d)", errno); return; }
    g_seccomp_seen = 0; g_seccomp_nr = -1; g_seccomp_pc = 0;
    long ans = reinterpret_cast<long (*)(void)>(code)();
    replyf(fd, "seen=%d nr=%d pc=%#llx ret=%ld", g_seccomp_seen, g_seccomp_nr,
           static_cast<unsigned long long>(g_seccomp_pc), ans);
  });
  run_isolated("seccomp_svc0_ip_check", [](int fd) {
    void* code = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) { replyf(fd, "fail (mmap)"); return; }
    auto* c = static_cast<uint32_t*>(code);
    c[0] = 0xd284e1e8u;  // mov x8, #9999
    c[1] = 0xd4000001u;  // svc #0
    c[2] = 0xd65f03c0u;  // ret
    __builtin___clear_cache(reinterpret_cast<char*>(c), reinterpret_cast<char*>(c + 3));
    const uint64_t lo = reinterpret_cast<uint64_t>(code);
    const uint32_t lo_hi = static_cast<uint32_t>(lo >> 32);
    const uint32_t lo_lo = static_cast<uint32_t>(lo & 0xffffffffu);
    const uint32_t hi_lo = static_cast<uint32_t>((lo + 0x4000) & 0xffffffffu);
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9999, 0, 6),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, lo_hi, 0, 4),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_lo, 0, 2),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, hi_lo, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {sizeof f / sizeof f[0], f};
    struct sigaction sa{};
    sa.sa_sigaction = probe_seccomp_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSYS, &sa, nullptr);
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    long ir = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (ir != 0) { replyf(fd, "fail (install errno=%d)", errno); return; }
    g_seccomp_seen = 0; g_seccomp_nr = -1; g_seccomp_pc = 0;
    long ans = reinterpret_cast<long (*)(void)>(code)();
    replyf(fd, "code=%p seen=%d nr=%d pc=%#llx ret=%ld", code, g_seccomp_seen, g_seccomp_nr,
           static_cast<unsigned long long>(g_seccomp_pc), ans);
  });
  run_isolated("vdso_mremap", [](int fd) {
    uint64_t vdso = getauxval(AT_SYSINFO_EHDR);
    if (!vdso) { replyf(fd, "no_vdso"); return; }
    void* dst = mmap(nullptr, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (dst == MAP_FAILED) { replyf(fd, "fail (mmap)"); return; }
    void* r = mremap(reinterpret_cast<void*>(vdso), 0x4000, 0x4000, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
    if (r == dst) replyf(fd, "ok (vdso=%#llx -> %p)", static_cast<unsigned long long>(vdso), dst);
    else replyf(fd, "fail (vdso=%#llx errno=%d %s)", static_cast<unsigned long long>(vdso), errno, strerror(errno));
  });
  run_isolated("sigaltstack_ucontext_tpidr", [](int fd) {
    constexpr size_t kSize = 256 * 1024;
    void* mem = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
      replyf(fd, "fail (mmap errno=%d)", errno);
      return;
    }
    g_alt_stack_lo = reinterpret_cast<uint64_t>(mem);
    g_alt_stack_hi = g_alt_stack_lo + kSize;
    stack_t ss{};
    ss.ss_sp = mem;
    ss.ss_size = kSize;
    if (sigaltstack(&ss, nullptr) != 0) {
      replyf(fd, "fail (sigaltstack errno=%d %s)", errno, strerror(errno));
      return;
    }
    struct sigaction sa{};
    sa.sa_sigaction = probe_alt_sig_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, nullptr) != 0) {
      replyf(fd, "fail (sigaction errno=%d)", errno);
      return;
    }
    g_recover_pc = reinterpret_cast<uint64_t>(&probe_fault_recover);
    uint64_t orig_tp = 0, after_tp = 0;
    constexpr uint64_t kGuestTp = 0x0000cafe12340000ull;
    asm volatile("mrs %0, tpidr_el0" : "=r"(orig_tp));
    asm volatile("msr tpidr_el0, %0" :: "r"(kGuestTp));
    int rv = reinterpret_cast<int (*)(void)>(&probe_fault_insn)();
    asm volatile("mrs %0, tpidr_el0" : "=r"(after_tp));
    asm volatile("msr tpidr_el0, %0" :: "r"(orig_tp));
    bool ok = g_alt_ran && g_alt_on_stack && g_alt_fpsimd_found && rv == 77 &&
              g_alt_tpidr_seen == kGuestTp && after_tp == kGuestTp;
    replyf(fd, "%s (on_stack=%d fpsimd=%d pc_redirect=%d tpidr_in_sig=%d tpidr_after=%d)",
           ok ? "ok" : "partial", g_alt_on_stack, g_alt_fpsimd_found, rv == 77,
           g_alt_tpidr_seen == kGuestTp, after_tp == kGuestTp);
  });
  run_isolated("tgkill_self", [](int fd) {
    long r = syscall(SYS_tgkill, getpid(), gettid(), 0);
    if (r == 0) replyf(fd, "ok");
    else replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
  });
}

void print_vm_shm_section(const char* scratch) {
  printf("\n[vm_shm]\n");
  run_isolated("va_reserve_92g_noreplace", [](int fd) {
    void* r = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kGuestHiDefault - vm::kGuestLo,
                   PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (r == reinterpret_cast<void*>(vm::kGuestLo)) {
      munmap(r, vm::kGuestHiDefault - vm::kGuestLo);
      replyf(fd, "ok");
    } else {
      replyf(fd, "fail (ret=%p errno=%d %s)", r, errno, strerror(errno));
    }
  });
  run_isolated("va_reserve_carve", [](int fd) {
    replyf(fd, vm::try_reserve_all() ? "ok" : "fail");
  });
  run_isolated("va_reserve_shared_cache_base", [](int fd) {
    void* r = mmap(reinterpret_cast<void*>(vm::kSharedRegionBase), 0x40000000ull,
                   PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (r == reinterpret_cast<void*>(vm::kSharedRegionBase)) {
      munmap(r, 0x40000000ull);
      replyf(fd, "ok");
    } else {
      replyf(fd, "fail (ret=%p errno=%d %s)", r, errno, strerror(errno));
    }
  });
  run_isolated("va_reserve_high_sizes", [](int fd) {
    auto try_sz = [](uint64_t addr, uint64_t sz) -> int {
      void* r = mmap(reinterpret_cast<void*>(addr), sz, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
      if (r == reinterpret_cast<void*>(addr)) { munmap(r, sz); return 0; }
      return errno;
    };
    int e1 = try_sz(0x2000000000ull, 1ull << 30);
    int e32 = try_sz(0x2000000000ull, 32ull << 30);
    int e92 = try_sz(0x2000000000ull, 92ull << 30);
    replyf(fd, "1g=%d 32g=%d 92g=%d (0=ok)", e1, e32, e92);
  });
  run_isolated("mmap_rwx_and_rx_anon", [](int fd) {
    void* rwx = mmap(nullptr, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    bool rwx_ok = (rwx != MAP_FAILED);
    int rwx_err = rwx_ok ? 0 : errno;
    if (rwx_ok) munmap(rwx, 16384);
    void* rw = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    bool rx_ok = false;
    int rx_err = 0;
    if (rw != MAP_FAILED) {
      auto* ins = static_cast<uint32_t*>(rw);
      ins[0] = 0x528000e0u;  // mov w0, #7
      ins[1] = 0xd65f03c0u;  // ret
      __builtin___clear_cache(reinterpret_cast<char*>(ins), reinterpret_cast<char*>(ins + 2));
      if (mprotect(rw, 16384, PROT_READ | PROT_EXEC) == 0) {
        rx_ok = (reinterpret_cast<int (*)(void)>(rw)() == 7);
      } else {
        rx_err = errno;
      }
      munmap(rw, 16384);
    }
    replyf(fd, "%s (rwx=%d err=%d rw_to_rx_exec=%d err=%d)",
           rx_ok ? "ok" : "fail", rwx_ok, rwx_err, rx_ok, rx_err);
  });
  run_isolated("mprotect_file_rx_and_execmod", [scratch](int fd) {
    std::string p = std::string(scratch) + "/.probe-exec";
    int f = open(p.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0700);
    if (f < 0) { replyf(fd, "fail (open errno=%d)", errno); return; }
    uint32_t code[4096] = {};
    code[0] = 0x52800120u;  // mov w0, #9
    code[1] = 0xd65f03c0u;  // ret
    (void)!write(f, code, sizeof code);
    void* m = mmap(nullptr, sizeof code, PROT_READ | PROT_EXEC, MAP_PRIVATE, f, 0);
    bool rx_ok = false, rwx_ok = false;
    int rx_err = 0, rwx_err = 0;
    if (m != MAP_FAILED) {
      rx_ok = (reinterpret_cast<int (*)(void)>(m)() == 9);
      if (mprotect(m, sizeof code, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) rwx_ok = true;
      else rwx_err = errno;
      munmap(m, sizeof code);
    } else {
      rx_err = errno;
    }
    close(f);
    unlink(p.c_str());
    replyf(fd, "%s (file_rx=%d err=%d file_rwx=%d err=%d)",
           rx_ok ? "ok" : "fail", rx_ok, rx_err, rwx_ok, rwx_err);
  });
  run_isolated("mremap_fixed", [](int fd) {
    void* a = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* b = mmap(nullptr, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED || b == MAP_FAILED) { replyf(fd, "fail (mmap)"); return; }
    *static_cast<uint32_t*>(a) = 0x13572468u;
    void* r = mremap(a, 16384, 16384, MREMAP_MAYMOVE | MREMAP_FIXED, b);
    if (r == b && *static_cast<uint32_t*>(b) == 0x13572468u) replyf(fd, "ok");
    else replyf(fd, "fail (ret=%p errno=%d %s)", r, errno, strerror(errno));
  });
  run_isolated("memfd_create_8g_and_mremap_alias", [](int fd) {
    int mfd = static_cast<int>(syscall(SYS_memfd_create, "idroid-probe", kMfdCloexec));
    if (mfd < 0) {
      replyf(fd, "fail (memfd_create errno=%d %s)", errno, strerror(errno));
      return;
    }
    constexpr off_t kArena = 8LL << 30;
    bool trunc8g = (ftruncate(mfd, kArena) == 0);
    int trunc_err = trunc8g ? 0 : errno;
    void* map8g = trunc8g ? mmap(nullptr, static_cast<size_t>(kArena), PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_NORESERVE, mfd, 0) : MAP_FAILED;
    bool map8g_ok = (map8g != MAP_FAILED);
    int map8g_err = map8g_ok ? 0 : errno;
    bool madv_rm = false;
    if (map8g_ok) {
      static_cast<volatile uint32_t*>(map8g)[0] = 0xdeadbeefu;
      madv_rm = (madvise(map8g, 4096, MADV_REMOVE) == 0);
      munmap(map8g, static_cast<size_t>(kArena));
    }
    // Also test mremap(src, 0, len, MREMAP_MAYMOVE|MREMAP_FIXED, dst) used by vm::share_at
    int mfd2 = static_cast<int>(syscall(SYS_memfd_create, "idroid-alias", kMfdCloexec));
    bool alias_ok = false;
    int alias_err = 0;
    if (mfd2 >= 0 && ftruncate(mfd2, 16384) == 0) {
      void* s = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, mfd2, 0);
      void* d = mmap(nullptr, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (s != MAP_FAILED && d != MAP_FAILED) {
        *static_cast<volatile uint32_t*>(s) = 0xabcddcbau;
        void* r = mremap(s, 0, 16384, MREMAP_MAYMOVE | MREMAP_FIXED, d);
        if (r == d && *static_cast<volatile uint32_t*>(d) == 0xabcddcbau) {
          *static_cast<volatile uint32_t*>(d) = 0x11223344u;
          alias_ok = (*static_cast<volatile uint32_t*>(s) == 0x11223344u);
        } else {
          alias_err = errno;
        }
      }
      if (mfd2 >= 0) close(mfd2);
    }
    close(mfd);
    replyf(fd, "%s (trunc8g=%d err=%d map8g=%d err=%d madv_remove=%d mremap0_alias=%d err=%d)",
           (trunc8g && map8g_ok) ? "ok" : "partial",
           trunc8g, trunc_err, map8g_ok, map8g_err, madv_rm, alias_ok, alias_err);
  });
  run_isolated("unlinked_file_8g_sparse", [scratch](int fd) {
    std::string p = std::string(scratch) + "/.probe-shm";
    int f = open(p.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (f < 0) { replyf(fd, "fail (open errno=%d %s)", errno, strerror(errno)); return; }
    unlink(p.c_str());
    constexpr off_t kArena = 8LL << 30;
    if (ftruncate(f, kArena) != 0) {
      replyf(fd, "fail (ftruncate8g errno=%d %s)", errno, strerror(errno));
      close(f);
      return;
    }
    void* m = mmap(nullptr, static_cast<size_t>(kArena), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_NORESERVE, f, 0);
    if (m == MAP_FAILED) {
      replyf(fd, "fail (mmap errno=%d %s)", errno, strerror(errno));
      close(f);
      return;
    }
    static_cast<volatile uint32_t*>(m)[0] = 0x42424242u;
    bool ok = (static_cast<volatile uint32_t*>(m)[0] == 0x42424242u);
    munmap(m, static_cast<size_t>(kArena));
    close(f);
    replyf(fd, ok ? "ok" : "fail");
  });
  run_isolated("shared_futex_cross_fork", [](int fd) {
    auto* a = static_cast<std::atomic<uint32_t>*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    if (a == MAP_FAILED) { replyf(fd, "fail (mmap errno=%d)", errno); return; }
    a[0].store(0);
    a[1].store(0);
    pid_t c = fork();
    if (c == 0) {
      a[1].store(0xc0ffeeu, std::memory_order_relaxed);
      a[0].store(1, std::memory_order_release);
      syscall(SYS_futex, &a[0], FUTEX_WAKE, 1, nullptr, nullptr, 0);
      _exit(0);
    }
    if (c < 0) { replyf(fd, "fail (fork errno=%d)", errno); return; }
    struct timespec ts{2, 0};
    while (a[0].load(std::memory_order_acquire) == 0) {
      long r = syscall(SYS_futex, &a[0], FUTEX_WAIT, 0, &ts, nullptr, 0);
      if (r < 0 && errno == ETIMEDOUT) break;
    }
    int st = 0;
    waitpid(c, &st, 0);
    replyf(fd, a[1].load() == 0xc0ffeeu ? "ok" : "fail (val=%#x)", a[1].load());
  });
  run_isolated("madvise_free", [](int fd) {
    void* p = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { replyf(fd, "fail (mmap)"); return; }
    int r = madvise(p, 16384, 8 /*MADV_FREE*/);
    if (r == 0) replyf(fd, "ok");
    else replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
    munmap(p, 16384);
  });
  run_isolated("process_vm_readv_writev_self", [](int fd) {
    uint64_t src = 0x1122334455667788ull, dst = 0;
    iovec l{&dst, sizeof dst}, r{&src, sizeof src};
    ssize_t nr = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
    int rerr = errno;
    uint64_t wval = 0x8877665544332211ull;
    iovec wl{&wval, sizeof wval}, wr{&dst, sizeof dst};
    ssize_t nw = process_vm_writev(getpid(), &wl, 1, &wr, 1, 0);
    int werr = errno;
    replyf(fd, (nr == sizeof dst && nw == sizeof dst && dst == wval)
                   ? "ok"
                   : "fail (read=%zd err=%d write=%zd err=%d)",
           nr, nr == sizeof dst ? 0 : rerr, nw, nw == sizeof dst ? 0 : werr);
  });
  run_isolated("process_vm_readv_child", [](int fd) {
    uint64_t magic = 0xfeedfacecafebeefull;
    int p[2];
    if (pipe(p) != 0) { replyf(fd, "fail (pipe)"); return; }
    pid_t c = fork();
    if (c == 0) {
      close(p[1]);
      char b;
      (void)!read(p[0], &b, 1);
      _exit(0);
    }
    close(p[0]);
    uint64_t got = 0;
    iovec l{&got, sizeof got}, r{&magic, sizeof magic};
    ssize_t nr = process_vm_readv(c, &l, 1, &r, 1, 0);
    int err = errno;
    (void)!write(p[1], "x", 1);
    close(p[1]);
    int st = 0;
    waitpid(c, &st, 0);
    replyf(fd, (nr == sizeof got && got == magic) ? "ok" : "fail (nr=%zd errno=%d %s)",
           nr, err, strerror(err));
  });
}

void print_ipc_fs_procs_section(const char* scratch) {
  printf("\n[ipc_fs_procs]\n");
  run_isolated("pidfd_open_and_getfd", [](int fd) {
    int pfd = static_cast<int>(syscall(SYS_pidfd_open, getpid(), 0u));
    if (pfd < 0) {
      replyf(fd, "fail (pidfd_open errno=%d %s)", errno, strerror(errno));
      return;
    }
    int dupfd = static_cast<int>(syscall(SYS_pidfd_getfd, pfd, fd, 0u));
    int gerr = errno;
    if (dupfd >= 0) close(dupfd);
    close(pfd);
    if (dupfd >= 0) replyf(fd, "ok");
    else replyf(fd, "open_ok_getfd_fail (errno=%d %s)", gerr, strerror(gerr));
  });
  run_isolated("unix_seqpacket_scm_rights_peek", [](int fd) {
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) != 0) {
      replyf(fd, "fail (socketpair errno=%d %s)", errno, strerror(errno));
      return;
    }
    int sample[2];
    if (pipe2(sample, O_CLOEXEC) != 0) {
      replyf(fd, "fail (pipe2)");
      return;
    }
    char byte = 'A';
    iovec iov{&byte, 1};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    auto* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &sample[0], sizeof(int));
    if (sendmsg(sp[0], &msg, MSG_NOSIGNAL) != 1) {
      replyf(fd, "fail (sendmsg errno=%d %s)", errno, strerror(errno));
      return;
    }
    int peeked[2] = {-1, -1};
    for (int i = 0; i < 2; ++i) {
      char rbyte = 0;
      iovec riov{&rbyte, 1};
      alignas(cmsghdr) char rcbuf[CMSG_SPACE(sizeof(int))] = {};
      msghdr rmsg{};
      rmsg.msg_iov = &riov;
      rmsg.msg_iovlen = 1;
      rmsg.msg_control = rcbuf;
      rmsg.msg_controllen = sizeof rcbuf;
      ssize_t n = recvmsg(sp[1], &rmsg, MSG_PEEK | MSG_DONTWAIT);
      if (n != 1) {
        replyf(fd, "fail (peek#%d n=%zd errno=%d %s)", i, n, errno, strerror(errno));
        return;
      }
      auto* rc = CMSG_FIRSTHDR(&rmsg);
      if (rc && rc->cmsg_level == SOL_SOCKET && rc->cmsg_type == SCM_RIGHTS) {
        memcpy(&peeked[i], CMSG_DATA(rc), sizeof(int));
      }
    }
    bool ok = (peeked[0] >= 0 && peeked[1] >= 0);
    if (peeked[0] >= 0) close(peeked[0]);
    if (peeked[1] >= 0) close(peeked[1]);
    close(sample[0]);
    close(sample[1]);
    close(sp[0]);
    close(sp[1]);
    replyf(fd, ok ? "ok" : "fail (no SCM_RIGHTS on peek)");
  });
  run_isolated("unix_seqpacket_scm_rights_consume", [](int fd) {
    int sp[2], sample[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) != 0 || pipe2(sample, O_CLOEXEC) != 0) {
      replyf(fd, "fail (setup errno=%d)", errno);
      return;
    }
    char byte = 'B';
    iovec iov{&byte, 1};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    auto* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &sample[0], sizeof(int));
    if (sendmsg(sp[0], &msg, MSG_NOSIGNAL) != 1) {
      replyf(fd, "fail (sendmsg errno=%d)", errno);
      return;
    }
    char rbyte = 0;
    iovec riov{&rbyte, 1};
    alignas(cmsghdr) char rcbuf[CMSG_SPACE(sizeof(int))] = {};
    msghdr rmsg{};
    rmsg.msg_iov = &riov;
    rmsg.msg_iovlen = 1;
    rmsg.msg_control = rcbuf;
    rmsg.msg_controllen = sizeof rcbuf;
    ssize_t n = recvmsg(sp[1], &rmsg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    int got = -1;
    if (n == 1) {
      auto* rc = CMSG_FIRSTHDR(&rmsg);
      if (rc && rc->cmsg_level == SOL_SOCKET && rc->cmsg_type == SCM_RIGHTS) {
        memcpy(&got, CMSG_DATA(rc), sizeof(int));
      }
    }
    bool ok = (n == 1 && got >= 0);
    if (got >= 0) close(got);
    close(sample[0]);
    close(sample[1]);
    close(sp[0]);
    close(sp[1]);
    replyf(fd, ok ? "ok" : "fail (n=%zd got=%d errno=%d)", n, got, errno);
  });
  run_isolated("unix_abstract_socket", [](int fd) {
    int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (ls < 0) { replyf(fd, "fail (socket errno=%d)", errno); return; }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    char name[64];
    int nlen = snprintf(name, sizeof name, "dev.idroid.panel.probe.%d", static_cast<int>(getpid()));
    memcpy(sa.sun_path + 1, name, static_cast<size_t>(nlen));
    socklen_t slen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + nlen);
    if (bind(ls, reinterpret_cast<sockaddr*>(&sa), slen) != 0 || listen(ls, 2) != 0) {
      replyf(fd, "fail (bind/listen errno=%d %s)", errno, strerror(errno));
      close(ls);
      return;
    }
    int cl = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    bool conn = (cl >= 0 && connect(cl, reinterpret_cast<sockaddr*>(&sa), slen) == 0);
    int cerr = errno;
    int ac = conn ? accept(ls, nullptr, nullptr) : -1;
    if (ac >= 0) close(ac);
    if (cl >= 0) close(cl);
    close(ls);
    replyf(fd, (conn && ac >= 0) ? "ok" : "fail (connect errno=%d %s)", cerr, strerror(cerr));
  });
  run_isolated("unix_fs_socket_peercred", [scratch](int fd) {
    std::string p = std::string(scratch) + "/.probe.sock";
    unlink(p.c_str());
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls < 0) { replyf(fd, "fail (socket errno=%d)", errno); return; }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (p.size() >= sizeof sa.sun_path) { replyf(fd, "fail (path_too_long=%zu)", p.size()); close(ls); return; }
    memcpy(sa.sun_path, p.c_str(), p.size() + 1);
    if (bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 2) != 0) {
      replyf(fd, "fail (bind errno=%d %s)", errno, strerror(errno));
      close(ls);
      return;
    }
    int cl = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bool conn = (cl >= 0 && connect(cl, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0);
    int ac = conn ? accept(ls, nullptr, nullptr) : -1;
    struct ucred cred{};
    socklen_t clen = sizeof cred;
    bool cred_ok = (ac >= 0 && getsockopt(ac, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0);
    int perr = errno;
    if (ac >= 0) close(ac);
    if (cl >= 0) close(cl);
    close(ls);
    unlink(p.c_str());
    replyf(fd, (conn && cred_ok) ? "ok (uid=%u pid=%d)" : "fail (conn=%d cred=%d errno=%d)",
           cred.uid, cred.pid, conn, cred_ok, perr);
  });
  run_isolated("epoll_eventfd_inotify", [scratch](int fd) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int ev = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    int wd = (in >= 0) ? inotify_add_watch(in, scratch, IN_MOVED_TO | IN_DELETE) : -1;
    bool ep_ok = false;
    if (ep >= 0 && ev >= 0) {
      epoll_event e{};
      e.events = EPOLLIN | EPOLLET;
      e.data.fd = ev;
      uint64_t one = 1;
      if (epoll_ctl(ep, EPOLL_CTL_ADD, ev, &e) == 0 && write(ev, &one, sizeof one) == sizeof one) {
        epoll_event out{};
        ep_ok = (epoll_wait(ep, &out, 1, 100) == 1 && out.data.fd == ev);
      }
    }
    if (in >= 0) close(in);
    if (ev >= 0) close(ev);
    if (ep >= 0) close(ep);
    replyf(fd, (ep_ok && wd >= 0) ? "ok" : "partial (epoll_eventfd=%d inotify=%d wd=%d)",
           ep_ok, in >= 0, wd >= 0);
  });
  run_isolated("netlink_route", [](int fd) {
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (s >= 0) { close(s); replyf(fd, "ok"); }
    else replyf(fd, "fail (errno=%d %s)", errno, strerror(errno));
  });
  run_isolated("getrandom", [](int fd) {
    uint8_t b[16] = {};
    ssize_t n = getrandom(b, sizeof b, 0);
    if (n == sizeof b) replyf(fd, "ok");
    else replyf(fd, "fail (n=%zd errno=%d %s)", n, errno, strerror(errno));
  });
  run_isolated("xattr_user", [scratch](int fd) {
    std::string p = std::string(scratch) + "/.probe-xattr";
    int f = open(p.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (f < 0) { replyf(fd, "fail (open errno=%d)", errno); return; }
    uint32_t v = 0x12345678u, got = 0;
    int sr = fsetxattr(f, "user.idroid.probe", &v, sizeof v, 0);
    int serr = errno;
    ssize_t gr = (sr == 0) ? fgetxattr(f, "user.idroid.probe", &got, sizeof got) : -1;
    int gerr = errno;
    int rr = (sr == 0) ? fremovexattr(f, "user.idroid.probe") : -1;
    close(f);
    unlink(p.c_str());
    replyf(fd, (sr == 0 && gr == sizeof got && got == v && rr == 0)
                   ? "ok"
                   : "fail (set=%d err=%d %s get=%zd err=%d)",
           sr, serr, strerror(serr), gr, gerr);
  });
  run_isolated("renameat2_noreplace_exchange", [scratch](int fd) {
    std::string a = std::string(scratch) + "/.probe-rn-a";
    std::string b = std::string(scratch) + "/.probe-rn-b";
    int fa = open(a.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    int fb = open(b.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (fa < 0 || fb < 0) { replyf(fd, "fail (open)"); return; }
    (void)!write(fa, "A", 1);
    (void)!write(fb, "B", 1);
    close(fa);
    close(fb);
    long nr = syscall(SYS_renameat2, AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), 1 /*RENAME_NOREPLACE*/);
    bool nr_ok = (nr < 0 && errno == EEXIST);
    int nr_err = errno;
    long ex = syscall(SYS_renameat2, AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), 2 /*RENAME_EXCHANGE*/);
    bool ex_ok = (ex == 0);
    int ex_err = ex_ok ? 0 : errno;
    unlink(a.c_str());
    unlink(b.c_str());
    replyf(fd, (nr_ok && ex_ok) ? "ok" : "partial (noreplace=%d err=%d exchange=%d err=%d)",
           nr_ok, nr_err, ex_ok, ex_err);
  });
  run_isolated("copy_file_range", [scratch](int fd) {
    std::string a = std::string(scratch) + "/.probe-cfr-a";
    std::string b = std::string(scratch) + "/.probe-cfr-b";
    int fa = open(a.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    int fb = open(b.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (fa < 0 || fb < 0) { replyf(fd, "fail (open)"); return; }
    (void)!write(fa, "hello-cfr", 9);
    lseek(fa, 0, SEEK_SET);
    ssize_t n = syscall(SYS_copy_file_range, fa, nullptr, fb, nullptr, static_cast<size_t>(9), 0u);
    int err = errno;
    close(fa);
    close(fb);
    unlink(a.c_str());
    unlink(b.c_str());
    if (n == 9) replyf(fd, "ok");
    else replyf(fd, "fail (n=%zd errno=%d %s)", n, err, strerror(err));
  });
  run_isolated("fallocate_punch_hole", [scratch](int fd) {
    std::string p = std::string(scratch) + "/.probe-falloc";
    int f = open(p.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (f < 0) { replyf(fd, "fail (open)"); return; }
    (void)!ftruncate(f, 8192);
    int r = fallocate(f, kFallocPunchHole | kFallocKeepSize, 0, 4096);
    int err = errno;
    close(f);
    unlink(p.c_str());
    if (r == 0) replyf(fd, "ok");
    else replyf(fd, "fail (errno=%d %s)", err, strerror(err));
  });
  // Spawn 48 simultaneous child processes (exceeding Android's 32 phantom process threshold)
  // and hold them briefly to observe whether the container or phantom killer terminates them.
  run_isolated("fork_48_children", [](int fd) {
    constexpr int kTarget = 48;
    int hold_pipe[2];
    if (pipe2(hold_pipe, O_CLOEXEC) != 0) { replyf(fd, "fail (pipe2)"); return; }
    std::vector<pid_t> kids;
    kids.reserve(kTarget);
    int fork_err = 0;
    for (int i = 0; i < kTarget; ++i) {
      pid_t c = fork();
      if (c == 0) {
        close(hold_pipe[1]);
        char b;
        (void)!read(hold_pipe[0], &b, 1);
        _exit(0);
      }
      if (c < 0) {
        fork_err = errno;
        break;
      }
      kids.push_back(c);
    }
    struct timespec pause{1, 200000000};
    nanosleep(&pause, nullptr);
    int alive = 0, died_early = 0, last_sig = 0;
    for (pid_t c : kids) {
      int st = 0;
      pid_t w = waitpid(c, &st, WNOHANG);
      if (w == 0) {
        ++alive;
      } else {
        ++died_early;
        if (WIFSIGNALED(st)) last_sig = WTERMSIG(st);
      }
    }
    close(hold_pipe[1]);
    close(hold_pipe[0]);
    for (pid_t c : kids) {
      int st = 0;
      while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
    }
    replyf(fd, (static_cast<int>(kids.size()) == kTarget && died_early == 0)
                   ? "ok (spawned=%zu alive_after_1.2s=%d)"
                   : "limited (spawned=%zu alive_after_1.2s=%d died_early=%d last_sig=%d fork_err=%d)",
           kids.size(), alive, died_early, last_sig, fork_err);
  }, 6000);
}

}  // namespace

int run_host_probe(const char* scratch_dir) {
  std::string scratch = (scratch_dir && scratch_dir[0]) ? scratch_dir : ".";
  mkdir(scratch.c_str(), 0700);
  printf("=== iDroid Native Host Capability Probe ===\n");
  print_system_section();
  print_isa_section();
  print_seccomp_signals_section();
  print_vm_shm_section(scratch.c_str());
  print_ipc_fs_procs_section(scratch.c_str());
  printf("\n=== End Native Probe ===\n");
  fflush(stdout);
  return 0;
}

}  // namespace idroid::compat

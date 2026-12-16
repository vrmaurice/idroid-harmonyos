// SPDX-License-Identifier: GPL-3.0-or-later

#include "compat/host_caps.h"

#include <asm/sigcontext.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <vector>

#include "log.h"
#include "vm.h"

namespace idroid::compat {
namespace {

#ifndef PR_PAC_SET_ENABLED_KEYS
constexpr int kPrPacSetEnabledKeys = 60;
#else
constexpr int kPrPacSetEnabledKeys = PR_PAC_SET_ENABLED_KEYS;
#endif

HostCaps g_caps;

sigjmp_buf g_ill_jmp;
volatile int g_ill_code = 0;
void on_probe_ill_info(int, siginfo_t* si, void*) {
  g_ill_code = si ? si->si_code : 0;
  siglongjmp(g_ill_jmp, 1);
}

// Probes whether `pacia` executes without trapping SIGILL.
bool probe_hw_address_pauth() {
  if (!(getauxval(AT_HWCAP) & HWCAP_PACA)) return false;
  struct sigaction sa{}, old{};
  sa.sa_sigaction = on_probe_ill_info;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGILL, &sa, &old);
  bool ok = false;
  if (sigsetjmp(g_ill_jmp, 1) == 0) {
    uint64_t v = 0x12340000ull, m = 0x5678ull;
    asm volatile(".arch armv8.3-a\n pacia %0, %1" : "+r"(v) : "r"(m));
    ok = true;
  }
  sigaction(SIGILL, &old, nullptr);
  return ok;
}

// Probes whether `autia` on an unsigned pointer traps deterministically with
// SIGILL (ILL_ILLOPN) — i.e., ARMv8.6+ FEAT_FPAC with active hardware PAC keys.
bool probe_fpac_trap() {
  struct sigaction sa{}, old{};
  sa.sa_sigaction = on_probe_ill_info;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGILL, &sa, &old);
  bool trapped_fpac = false;
  g_ill_code = 0;
  if (sigsetjmp(g_ill_jmp, 1) == 0) {
    uint64_t v = 0x0000000123456780ull, m = 0x1122334455667788ull;
    asm volatile(".arch armv8.3-a\n autia %0, %1" : "+r"(v) : "r"(m));
  } else {
    trapped_fpac = (g_ill_code == ILL_ILLOPN);
  }
  sigaction(SIGILL, &old, nullptr);
  return trapped_fpac;
}

bool probe_lse() {
  struct sigaction sa{}, old{};
  sa.sa_sigaction = on_probe_ill_info;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGILL, &sa, &old);
  bool ok = false;
  if (sigsetjmp(g_ill_jmp, 1) == 0) {
    uint64_t v = 1, w = 2;
    uint64_t* p = &v;
    asm volatile(".arch_extension lse\n cas %0, %1, [%2]" : "+r"(w) : "r"(w), "r"(p) : "memory");
    ok = true;
  }
  sigaction(SIGILL, &old, nullptr);
  return ok;
}

bool probe_pac_key_ctl() {
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    int r = prctl(kPrPacSetEnabledKeys, 0, 0, 0, 0);
    _exit(r == 0 ? 0 : 1);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

volatile int g_seccomp_trapped = 0;
void on_seccomp_probe_sys(int, siginfo_t*, void* ucv) {
  g_seccomp_trapped = 1;
  auto* uc = static_cast<ucontext_t*>(ucv);
  uc->uc_mcontext.regs[0] = 42;
}

bool probe_seccomp_trap() {
  pid_t pid = fork();
  if (pid < 0) return true;
  if (pid == 0) {
    void* code = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) _exit(2);
    auto* c = static_cast<uint32_t*>(code);
    c[0] = 0xd284e1e8u;  // mov x8, #9999
    c[1] = 0xd4001001u;  // svc #0x80
    c[2] = 0xd65f03c0u;  // ret
    __builtin___clear_cache(reinterpret_cast<char*>(c), reinterpret_cast<char*>(c + 3));

    const uint64_t lo = reinterpret_cast<uint64_t>(code);
    const uint32_t lo_hi = static_cast<uint32_t>(lo >> 32);
    const uint32_t lo_lo = static_cast<uint32_t>(lo & 0xffffffffu);
    const uint32_t hi_lo = static_cast<uint32_t>((lo + 0x4000) & 0xffffffffu);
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
    sa.sa_sigaction = on_seccomp_probe_sys;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, nullptr) != 0) _exit(3);
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) _exit(4);
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0) _exit(5);
    g_seccomp_trapped = 0;
    long ans = reinterpret_cast<long (*)(void)>(code)();
    _exit((g_seccomp_trapped && ans == 42) ? 0 : 6);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

volatile int g_udf_trapped = 0;
void on_udf_probe_ill(int, siginfo_t* si, void* ucv) {
  auto* uc = static_cast<ucontext_t*>(ucv);
  uint32_t insn = 0;
  memcpy(&insn, reinterpret_cast<const void*>(uc->uc_mcontext.pc), sizeof insn);
  if (si && si->si_code == ILL_ILLOPC && insn == kSvcTrapUdf) {
    g_udf_trapped = 1;
    uc->uc_mcontext.regs[0] = 99;
    uc->uc_mcontext.pc += 4;
    return;
  }
  _exit(9);
}

bool probe_udf_svc_trap() {
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    void* code = mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) _exit(2);
    auto* c = static_cast<uint32_t*>(code);
    c[0] = kSvcTrapUdf;  // UDF #0x7F80
    c[1] = 0xd65f03c0u;  // ret
    __builtin___clear_cache(reinterpret_cast<char*>(c), reinterpret_cast<char*>(c + 2));
    struct sigaction sa{};
    sa.sa_sigaction = on_udf_probe_ill;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGILL, &sa, nullptr) != 0) _exit(3);
    g_udf_trapped = 0;
    long ans = reinterpret_cast<long (*)(void)>(code)();
    _exit((g_udf_trapped && ans == 99) ? 0 : 4);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// Tests TWO consecutive MSG_PEEKs on AF_UNIX SOCK_SEQPACKET: some kernels
// (e.g. HarmonyOS NEXT / DroiTong) strip SCM_RIGHTS after the first peek,
// breaking repeated fileport_makefd() calls.
bool probe_scm_rights_peek() {
  int sp[2], p[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) != 0) return true;
  if (pipe2(p, O_CLOEXEC) != 0) {
    close(sp[0]);
    close(sp[1]);
    return true;
  }
  char b = 'P';
  iovec iov{&b, 1};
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
  memcpy(CMSG_DATA(c), &p[0], sizeof(int));

  bool ok = false;
  if (sendmsg(sp[0], &msg, MSG_NOSIGNAL) == 1) {
    int peeks_ok = 0;
    for (int i = 0; i < 2; ++i) {
      char rb = 0;
      iovec riov{&rb, 1};
      alignas(cmsghdr) char rcbuf[CMSG_SPACE(sizeof(int))] = {};
      msghdr rmsg{};
      rmsg.msg_iov = &riov;
      rmsg.msg_iovlen = 1;
      rmsg.msg_control = rcbuf;
      rmsg.msg_controllen = sizeof rcbuf;
      if (recvmsg(sp[1], &rmsg, MSG_PEEK | MSG_DONTWAIT) == 1) {
        auto* rc = CMSG_FIRSTHDR(&rmsg);
        if (rc && rc->cmsg_level == SOL_SOCKET && rc->cmsg_type == SCM_RIGHTS) {
          int got = -1;
          memcpy(&got, CMSG_DATA(rc), sizeof(int));
          if (got >= 0) {
            ++peeks_ok;
            close(got);
          }
        }
      }
    }
    ok = (peeks_ok == 2);
  }
  close(p[0]);
  close(p[1]);
  close(sp[0]);
  close(sp[1]);
  return ok;
}

bool probe_va_reserve() {
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    bool ok = vm::try_reserve_all();
    if (!ok) {
      int err = errno;
      fprintf(stderr, "ikernel: --check-caps va_reserve failed (errno=%d %s)\n", err, strerror(err));
    }
    _exit(ok ? 0 : 1);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

bool probe_shm_futex() {
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    int mfd = static_cast<int>(syscall(SYS_memfd_create, "idroid-cap-shm", 1u));
    if (mfd < 0) _exit(1);
    if (ftruncate(mfd, 4096) != 0) _exit(2);
    auto* a = static_cast<std::atomic<uint32_t>*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0));
    close(mfd);
    if (a == MAP_FAILED) _exit(3);
    a[0].store(0);
    pid_t c = fork();
    if (c == 0) {
      a[0].store(1, std::memory_order_release);
      syscall(SYS_futex, &a[0], FUTEX_WAKE, 1, nullptr, nullptr, 0);
      _exit(0);
    }
    if (c < 0) _exit(4);
    struct timespec ts{2, 0};
    while (a[0].load(std::memory_order_acquire) == 0) {
      if (syscall(SYS_futex, &a[0], FUTEX_WAIT, 0, &ts, nullptr, 0) < 0 && errno == ETIMEDOUT) break;
    }
    int st = 0;
    while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
    _exit(a[0].load() == 1 ? 0 : 5);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

bool probe_fork_48() {
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    constexpr int kTarget = 48;
    int hold[2];
    if (pipe2(hold, O_CLOEXEC) != 0) _exit(1);
    std::vector<pid_t> kids;
    kids.reserve(kTarget);
    for (int i = 0; i < kTarget; ++i) {
      pid_t c = fork();
      if (c == 0) {
        close(hold[1]);
        char b;
        (void)!read(hold[0], &b, 1);
        _exit(0);
      }
      if (c < 0) break;
      kids.push_back(c);
    }
    struct timespec pause{1, 0};
    nanosleep(&pause, nullptr);
    int died = 0;
    for (pid_t c : kids) {
      int st = 0;
      if (waitpid(c, &st, WNOHANG) != 0) ++died;
    }
    close(hold[1]);
    close(hold[0]);
    for (pid_t c : kids) {
      int st = 0;
      while (waitpid(c, &st, 0) < 0 && errno == EINTR) {}
    }
    _exit((static_cast<int>(kids.size()) == kTarget && died == 0) ? 0 : 2);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

}  // namespace

void init_caps() {
  if (g_caps.initialized) return;
  g_caps.has_hw_address_pauth = probe_hw_address_pauth();
  g_caps.has_pac_key_ctl = g_caps.has_hw_address_pauth ? probe_pac_key_ctl() : false;
  g_caps.has_fpac_trap = (g_caps.has_hw_address_pauth && !g_caps.has_pac_key_ctl) ? probe_fpac_trap() : false;
  g_caps.has_seccomp_trap = probe_seccomp_trap();
  g_caps.has_scm_rights_peek = probe_scm_rights_peek();
  g_caps.initialized = true;
  if (!g_caps.has_seccomp_trap || !g_caps.has_scm_rights_peek || g_caps.has_fpac_trap ||
      ((getauxval(AT_HWCAP) & HWCAP_PACA) && !g_caps.has_hw_address_pauth)) {
    logf("ikernel: compat caps: hw_pauth=%d pac_ctl=%d fpac=%d seccomp_trap=%d scm_peek=%d",
         g_caps.has_hw_address_pauth, g_caps.has_pac_key_ctl, g_caps.has_fpac_trap,
         g_caps.has_seccomp_trap, g_caps.has_scm_rights_peek);
  }
}

const HostCaps& caps() {
  if (!g_caps.initialized) init_caps();
  return g_caps;
}

int run_check_caps() {
  init_caps();
  const bool lse = probe_lse();
  const bool udf_trap = probe_udf_svc_trap();
  const bool va_ok = probe_va_reserve();
  const bool shm_ok = probe_shm_futex();
  const bool fork48 = probe_fork_48();
  printf("lse=%d\n", lse ? 1 : 0);
  printf("hw_pauth=%d\n", g_caps.has_hw_address_pauth ? 1 : 0);
  printf("pac_key_ctl=%d\n", g_caps.has_pac_key_ctl ? 1 : 0);
  printf("fpac_trap=%d\n", g_caps.has_fpac_trap ? 1 : 0);
  printf("seccomp_trap=%d\n", g_caps.has_seccomp_trap ? 1 : 0);
  printf("udf_svc_trap=%d\n", udf_trap ? 1 : 0);
  printf("scm_rights_peek=%d\n", g_caps.has_scm_rights_peek ? 1 : 0);
  printf("va_ok=%d\n", va_ok ? 1 : 0);
  printf("shm_ok=%d\n", shm_ok ? 1 : 0);
  printf("fork_48_ok=%d\n", fork48 ? 1 : 0);
  fflush(stdout);
  return 0;
}

}  // namespace idroid::compat

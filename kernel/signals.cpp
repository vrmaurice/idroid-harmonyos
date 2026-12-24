// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "swap_in.h"
#include "swap_out.h"
#include <string>
#include "threads.h"
#include "path.h"
#include "swap_record.h"
#include "census.h"

#include <asm/sigcontext.h>
#include <climits>
#include <cstdio>
#include <cstdint>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <fcntl.h>
#include <time.h>
#include <cstdlib>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <linux/futex.h>

#include "commpage.h"
#include "compat/host_caps.h"
#include "darwin.h"
#include "ipc.h"
#include "isa_compat.h"
#include "kevent.h"
#include "loader.h"
#include "log.h"
#include "memobj.h"
#include "proc.h"
#include "signed_pc.h"
#include "trap.h"
#include "vm.h"

extern "C" void idroid_signal_entry(int, siginfo_t*, void*);
extern "C" __attribute__((visibility("hidden"))) uint32_t g_pending_guest_sigs = 0;
extern "C" __attribute__((visibility("hidden"))) uint8_t g_need_reap_children = 0;
// Read by the clock fast path in entry.S as one byte, like g_need_reap_children.
extern "C" __attribute__((visibility("hidden"))) std::atomic<bool> g_sigchld_autoreap{false};
static_assert(sizeof(std::atomic<bool>) == 1 && std::atomic<bool>::is_always_lock_free);

namespace idroid {
namespace d = darwin;

namespace {
// Host-TLS mirror of this thread's ThreadHost so idroid_enter_guest_regs can load
// ThreadHost* into TPIDR_EL0 even when called from a regular host pthread stack.
thread_local ThreadHost* g_tls_th = nullptr;
}  // namespace

// Darwin POSIX signals that ikernel safely maps to Linux signals for guest delivery/masking.
// Fault signals (SIGILL/SIGTRAP/SIGFPE/SIGBUS/SIGSEGV/SIGSYS), uncatchable signals
// (SIGKILL/SIGSTOP), and ikernel internal signals (kDumpSignal/kSuspendSignal) are excluded.
static constexpr int kDeliverableDarwinSigs[] = {
    1 /*SIGHUP*/,  2 /*SIGINT*/,   3 /*SIGQUIT*/,  6 /*SIGABRT*/,  13 /*SIGPIPE*/,
    14 /*SIGALRM*/, 15 /*SIGTERM*/, 16 /*SIGURG*/,  18 /*SIGTSTP*/, 19 /*SIGCONT*/,
    20 /*SIGCHLD*/, 21 /*SIGTTIN*/, 22 /*SIGTTOU*/, 23 /*SIGIO*/,   24 /*SIGXCPU*/,
    25 /*SIGXFSZ*/, 26 /*SIGVTALRM*/, 27 /*SIGPROF*/, 28 /*SIGWINCH*/, 30 /*SIGUSR1*/,
    31 /*SIGUSR2*/,
};

static bool is_deliverable_darwin_sig(int dsig) {
  for (int s : kDeliverableDarwinSigs)
    if (s == dsig) return true;
  return false;
}

static int deliverable_linux_to_darwin(int lsig) {
  if (lsig == SIGSYS || lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL ||
      lsig == SIGTRAP || lsig == SIGFPE || lsig == kDumpSignal || lsig == kSuspendSignal ||
      lsig == kSwapSignal || lsig == kDrillSignal || lsig == kSwapOutSignal || lsig == kResumeSignal)
    return 0;
  int dsig = proc::linux_signal_to_darwin(lsig);
  return is_deliverable_darwin_sig(dsig) ? dsig : 0;
}

static constexpr uint32_t kUncatchableDarwinMask = (1u << (9 - 1)) | (1u << (17 - 1));

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  sigaddset(&set, kSwapSignal);
  sigaddset(&set, kDrillSignal);
  sigaddset(&set, kSwapOutSignal);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&set, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &set, &old);
  int r = pthread_create(t, attr, main, arg);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  return r;
}

// kDumpSignal reaches guest threads only: the signal entry finds a thread's block from its
// alternate stack, which the kernel's own threads (timers, the panel's link) do not have.
// The process starts with it blocked, and a thread takes it while it can run guest code.
static void dump_signal_mask(int how) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  sigaddset(&set, kSwapSignal);
  sigaddset(&set, kDrillSignal);
  sigaddset(&set, kSwapOutSignal);
  pthread_sigmask(how, &set, nullptr);
}
extern char g_exe_path[1024];
void swap_drill_requested();
void swap_out_requested();
void resume_entry(int, siginfo_t*, void*);

namespace {

// The blocks (a thread's ThreadHost and the stack its traps run on) of threads that have
// ended. A thread cannot unmap the stack it is ending on, so its block waits here until
// the thread is gone and the next new thread takes it over.
struct Retired {
  uint64_t base;
  int32_t tid;
};
constexpr int kMaxRetired = 256;
Retired g_retired[kMaxRetired];
int g_nretired = 0;
std::atomic<int> g_retired_lock{0};

struct RetiredHold {
  RetiredHold() { while (g_retired_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~RetiredHold() { g_retired_lock.store(0, std::memory_order_release); }
};

bool thread_gone(int32_t tid) { return syscall(SYS_tgkill, getpid(), tid, 0) != 0 && errno == ESRCH; }

// A retired block whose thread is gone (0: none).
uint64_t take_retired() {
  RetiredHold h;
  for (int i = 0; i < g_nretired; ++i)
    if (thread_gone(g_retired[i].tid)) {
      uint64_t base = g_retired[i].base;
      g_retired[i] = g_retired[--g_nretired];
      return base;
    }
  return 0;
}

// The threads that can run guest code, for thread_suspend_port to find by their ports.
constexpr int kMaxLive = 1024;
std::atomic<ThreadHost*> g_live[kMaxLive];

void live_add(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* none = nullptr;
    if (slot.compare_exchange_strong(none, th)) return;
  }
  logf("ikernel: more than %d threads: thread_suspend will not find thread %d", kMaxLive, th->host_tid);
}

void live_remove(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* was = th;
    if (slot.compare_exchange_strong(was, nullptr)) return;
  }
}

ThreadHost* live_find(uint32_t port) {
  if (!port) return nullptr;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (th && __atomic_load_n(&th->thread_port, __ATOMIC_ACQUIRE) == port) return th;
  }
  return nullptr;
}

long futex(int32_t* word, int op, int32_t val, const struct timespec* ts = nullptr) {
  return syscall(SYS_futex, word, op, val, ts, nullptr, 0);
}

int32_t load(const int32_t* w) { return __atomic_load_n(w, __ATOMIC_SEQ_CST); }

// Stands still with the guest registers `uc` while the thread is suspended.
void park(ThreadHost* th, ucontext_t* uc) {
  int saved = errno;
  for (;;) {
    th->stopped_uc = uc;
    __atomic_store_n(&th->stopped, 1, __ATOMIC_SEQ_CST);
    futex(&th->stopped, FUTEX_WAKE_PRIVATE, INT32_MAX);
    for (int32_t c; (c = load(&th->suspend_count)) > 0;) futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
    __atomic_store_n(&th->stopped, 0, __ATOMIC_SEQ_CST);
    // A suspend between the count reaching 0 and `stopped` clearing saw the thread stopped:
    // it stays so.
    if (load(&th->suspend_count) == 0) break;
  }
  errno = saved;
}

// Darwin arm64 signal ABI structures (public XNU/Darwin layouts for 64-bit arm64).
struct DarwinSigInfo {
  int32_t signo;
  int32_t err;
  int32_t code;
  int32_t pid;
  uint32_t uid;
  int32_t status;
  uint64_t addr;
  uint64_t value;
  int64_t band;
  uint64_t pad[7];
};
static_assert(sizeof(DarwinSigInfo) == 104);

struct DarwinSigAltStack {
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags;
  int32_t _pad;
};
static_assert(sizeof(DarwinSigAltStack) == 24);

struct DarwinUContext64 {
  int32_t uc_onstack;
  uint32_t uc_sigmask;
  DarwinSigAltStack uc_stack;
  uint64_t uc_link;
  uint64_t uc_mcsize;
  uint64_t uc_mcontext;
};
static_assert(sizeof(DarwinUContext64) == 56);

struct DarwinExceptionState64 {
  uint64_t far;
  uint32_t esr;
  uint32_t exception;
};

struct DarwinThreadState64 {
  uint64_t x[29];
  uint64_t fp;
  uint64_t lr;
  uint64_t sp;
  uint64_t pc;
  uint32_t cpsr;
  uint32_t pad;
};
static_assert(sizeof(DarwinThreadState64) == 272);

struct DarwinNeonState64 {
  uint64_t v[64];
  uint32_t fpsr;
  uint32_t fpcr;
  uint64_t pad;
};
static_assert(sizeof(DarwinNeonState64) == 528);

struct DarwinMContext64 {
  DarwinExceptionState64 es;
  DarwinThreadState64 ss;
  DarwinNeonState64 ns;
};
static_assert(sizeof(DarwinMContext64) == 816);

struct alignas(16) DarwinSigFrame {
  DarwinSigInfo si;
  uint8_t _pad0[8];
  DarwinUContext64 uc;
  uint8_t _pad1[8];
  DarwinMContext64 mc;
};
static_assert(__builtin_offsetof(DarwinSigFrame, uc) == 112);
static_assert(__builtin_offsetof(DarwinSigFrame, mc) == 176);
static_assert((sizeof(DarwinSigFrame) & 15) == 0);

constexpr int kDarwinSaOnstack = 0x0001;
constexpr int kDarwinSaRestart = 0x0002;
constexpr int kDarwinSaResethand = 0x0004;
constexpr int kDarwinSaNocldstop = 0x0008;
constexpr int kDarwinSaNodefer = 0x0010;
constexpr int kDarwinSaNocldwait = 0x0020;
constexpr int kDarwinSaSiginfo = 0x0040;
constexpr int kDarwinSsOnstack = 0x0001;
constexpr int kDarwinSsDisable = 0x0004;
constexpr int kUcTrad = 1;
constexpr int kUcFlavor = 30;
constexpr uint32_t kUcSetAltStack = 0x40000000u;
constexpr uint32_t kUcResetAltStack = 0x80000000u;

struct GuestSigAction {
  uint64_t handler;  // 0 = SIG_DFL, 1 = SIG_IGN, else user handler
  uint64_t tramp;    // _sigtramp address from libsystem_platform
  uint32_t mask;     // Darwin 32-bit sa_mask
  int32_t flags;     // Darwin SA_* flags
};

GuestSigAction g_guest_actions[32];
std::atomic<int> g_sigact_lock{0};
std::atomic<bool> g_sigchld_caught{false};
siginfo_t g_pending_siginfo[32];
int32_t g_pending_sender_pid[32];

int32_t translate_sender_pid(const siginfo_t* lsi) {
  if (!lsi) return 0;
  int32_t gpid = (lsi->si_pid > 0) ? proc::guest_pid_of_signal_safe(lsi->si_pid) : -1;
  return gpid > 0 ? gpid : lsi->si_pid;
}

struct SigActHold {
  SigActHold() { while (g_sigact_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~SigActHold() { g_sigact_lock.store(0, std::memory_order_release); }
};

fpsimd_context* find_fpsimd(mcontext_t& m) {
  auto* p = m.__reserved;
  auto* end = p + sizeof m.__reserved;
  while (static_cast<size_t>(end - p) >= sizeof(_aarch64_ctx)) {
    auto* hdr = reinterpret_cast<_aarch64_ctx*>(p);
    if (hdr->size < sizeof *hdr || (hdr->size & 15) || hdr->size > end - p) break;
    if (hdr->magic == FPSIMD_MAGIC && hdr->size == sizeof(fpsimd_context))
      return reinterpret_cast<fpsimd_context*>(p);
    p += hdr->size;
  }
  return nullptr;
}

void sync_host_sigmask(uint32_t dmask) {
  sigset_t add{}, del{};
  sigemptyset(&add);
  sigemptyset(&del);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(&add, lsig);
    else sigaddset(&del, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &add, nullptr);
  pthread_sigmask(SIG_UNBLOCK, &del, nullptr);
}

uint32_t read_host_sigmask_darwin() {
  sigset_t cur{};
  sigemptyset(&cur);
  pthread_sigmask(SIG_SETMASK, nullptr, &cur);
  uint32_t dmask = 0;
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0 && sigismember(&cur, lsig) == 1) dmask |= 1u << (dsig - 1);
  }
  return dmask;
}

void apply_darwin_mask_to_sigset(uint32_t dmask, sigset_t* set) {
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(set, lsig);
    else sigdelset(set, lsig);
  }
}

bool deliver_guest_signal_frame(ThreadHost* th, ucontext_t* uc, int dsig, const GuestSigAction& act,
                                const siginfo_t* lsi, int32_t sender_pid, uint32_t saved_dmask,
                                bool from_host_signal) {
  if (act.handler <= 1 || !act.tramp || !vm::in_guest(act.tramp)) return false;
  auto& m = uc->uc_mcontext;
  uint64_t frame_sp = 0;
  bool use_alt = false;
  if ((act.flags & kDarwinSaOnstack) && th && !(th->altstack_flags & kDarwinSsDisable) &&
      !th->on_altstack && th->altstack_sp && th->altstack_size >= sizeof(DarwinSigFrame) + 128) {
    frame_sp = (th->altstack_sp + th->altstack_size - sizeof(DarwinSigFrame)) & ~15ull;
    use_alt = true;
  } else {
    if (m.sp < sizeof(DarwinSigFrame) + 128) return false;
    frame_sp = (m.sp - 128 - sizeof(DarwinSigFrame)) & ~15ull;
  }
  if (!vm::range_in_guest(frame_sp, sizeof(DarwinSigFrame))) return false;

  DarwinSigFrame frame{};
  frame.si.signo = dsig;
  if (lsi) {
    frame.si.err = lsi->si_errno ? d::err(lsi->si_errno) : 0;
    frame.si.code = lsi->si_code;
    frame.si.pid = sender_pid;
    frame.si.uid = lsi->si_uid;
    frame.si.status = lsi->si_status;
  }
  frame.uc.uc_onstack = (th && th->on_altstack) ? 1 : 0;
  frame.uc.uc_sigmask = saved_dmask;
  if (th) {
    frame.uc.uc_stack.ss_sp = th->altstack_sp;
    frame.uc.uc_stack.ss_size = th->altstack_size;
    frame.uc.uc_stack.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
  } else {
    frame.uc.uc_stack.ss_flags = kDarwinSsDisable;
  }
  frame.uc.uc_mcsize = sizeof(DarwinMContext64);
  frame.uc.uc_mcontext = frame_sp + offsetof(DarwinSigFrame, mc);

  for (int i = 0; i < 29; ++i) frame.mc.ss.x[i] = m.regs[i];
  frame.mc.ss.fp = m.regs[29];
  frame.mc.ss.lr = m.regs[30];
  frame.mc.ss.sp = m.sp;
  frame.mc.ss.pc = m.pc;
  frame.mc.ss.cpsr = static_cast<uint32_t>(m.pstate & 0xffffffffull);

  if (th && uc == &th->fast_uc) {
    memcpy(frame.mc.ns.v, th->fast_q, sizeof frame.mc.ns.v);
    uint64_t fpsr = 0, fpcr = 0;
    asm volatile("mrs %0, fpsr" : "=r"(fpsr));
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    frame.mc.ns.fpsr = static_cast<uint32_t>(fpsr);
    frame.mc.ns.fpcr = static_cast<uint32_t>(fpcr);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(frame.mc.ns.v, fp->vregs, sizeof frame.mc.ns.v);
    frame.mc.ns.fpsr = fp->fpsr;
    frame.mc.ns.fpcr = fp->fpcr;
  }

  memcpy(reinterpret_cast<void*>(frame_sp), &frame, sizeof frame);

  uint32_t new_dmask = saved_dmask | act.mask;
  if (!(act.flags & kDarwinSaNodefer)) new_dmask |= 1u << (dsig - 1);
  new_dmask &= ~kUncatchableDarwinMask;
  if (th) {
    th->guest_sigmask = new_dmask;
    if (use_alt) th->on_altstack = 1;
  }
  if (from_host_signal) {
    apply_darwin_mask_to_sigset(new_dmask, &uc->uc_sigmask);
  } else {
    sync_host_sigmask(new_dmask);
  }

  const uint64_t orig_pc = m.pc;
  m.regs[0] = act.handler;
  m.regs[1] = (act.flags & kDarwinSaSiginfo) ? kUcFlavor : kUcTrad;
  m.regs[2] = static_cast<uint64_t>(dsig);
  m.regs[3] = frame_sp + offsetof(DarwinSigFrame, si);
  m.regs[4] = frame_sp + offsetof(DarwinSigFrame, uc);
  m.regs[5] = 0;
  m.regs[30] = orig_pc;
  m.sp = frame_sp;
  m.pc = act.tramp;
  m.pstate &= ~0xf0000000ull;
  return true;
}

__attribute__((noinline)) void deliver_pending_guest_signal(ThreadHost* th, ucontext_t* uc) {
  if (__atomic_exchange_n(&g_need_reap_children, 0, __ATOMIC_ACQ_REL) ||
      (g_sigchld_autoreap.load(std::memory_order_acquire) &&
       !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
    proc::reap_auto_reaped_children();
  }
  if (!th) return;
  const bool from_sigsuspend = th->has_sigsuspend_restore != 0;
  const uint32_t check_mask = from_sigsuspend ? th->sigsuspend_temp_mask : th->guest_sigmask;
  const uint32_t restore_mask = from_sigsuspend ? th->sigsuspend_restore_mask : th->guest_sigmask;
  const bool can_restart = th->can_restart != 0;
  th->can_restart = 0;

  uint32_t th_pend = __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE);
  uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
  uint32_t avail = (th_pend | gl_pend) & ~check_mask;
  if (!avail) {
    if (from_sigsuspend) th->has_sigsuspend_restore = 0;
    return;
  }

  for (int dsig = 1; dsig <= 31; ++dsig) {
    uint32_t bit = 1u << (dsig - 1);
    if (!(avail & bit)) continue;
    bool claimed = false;
    if (th_pend & bit) {
      if (__atomic_fetch_and(&th->pending_sigs, ~bit, __ATOMIC_ACQ_REL) & bit) claimed = true;
    }
    if (!claimed && (gl_pend & bit)) {
      if (__atomic_fetch_and(&g_pending_guest_sigs, ~bit, __ATOMIC_ACQ_REL) & bit) claimed = true;
    }
    if (!claimed) continue;

    GuestSigAction act{};
    {
      SigActHold h;
      act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        int lsig = proc::darwin_signal_to_linux(dsig);
        if (lsig > 0) signal(lsig, SIG_DFL);
      }
    }
    siginfo_t si_copy = g_pending_siginfo[dsig];
    int32_t sender_pid = g_pending_sender_pid[dsig];
    if (act.handler > 1 && act.tramp) {
      th->has_sigsuspend_restore = 0;
      if (can_restart && (act.flags & kDarwinSaRestart)) {
        uc->uc_mcontext.pc = th->restart_pc;
        uc->uc_mcontext.regs[0] = th->restart_x0;
        uc->uc_mcontext.regs[16] = th->restart_x16;
        uc->uc_mcontext.pstate = th->restart_pstate;
      }
      if (deliver_guest_signal_frame(th, uc, dsig, act, &si_copy, sender_pid, restore_mask, false)) return;
    }
  }
  if (from_sigsuspend) th->has_sigsuspend_restore = 0;
}

// The system call a thread is in: entered, and left (where it stops if suspended meanwhile).
// call_state is 1 in a call, 2 once a suspender has taken the call's registers as the
// thread's (the thread is then stopped without a signal, which would interrupt the call).
inline void call_enter(ThreadHost* th, ucontext_t* uc) {
  th->in_call = uc;
  __atomic_store_n(&th->call_state, 1, __ATOMIC_SEQ_CST);
}

inline void call_leave(ThreadHost* th, ucontext_t* uc) {
  int32_t was = __atomic_exchange_n(&th->call_state, 0, __ATOMIC_SEQ_CST);
  if (__builtin_expect(was == 2 || load(&th->suspend_count) > 0, 0)) park(th, uc);
  th->in_call = nullptr;
  // Fast path after the SEQ_CST exchange above: skip atomic RMWs and signal delivery when
  // no pending signal, autoreap state, or syscall restart/sigsuspend restore is active.
  const uint32_t work =
      __atomic_load_n(&th->pending_sigs, __ATOMIC_RELAXED) |
      __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_RELAXED) |
      static_cast<uint32_t>(__atomic_load_n(&g_need_reap_children, __ATOMIC_RELAXED)) |
      static_cast<uint32_t>(g_sigchld_autoreap.load(std::memory_order_relaxed)) |
      th->can_restart | th->has_sigsuspend_restore;
  if (__builtin_expect(work != 0, 0)) deliver_pending_guest_signal(th, uc);
}

}  // namespace

// The swap census: guest signal handlers installed, and this process's guest threads.
void signals_census(Census& c) {
  long long handlers = 0, threads = 0;
  for (const auto& a : g_guest_actions)
    if (a.handler > 1) ++handlers;
  for (const auto& t : g_live)
    if (t.load(std::memory_order_relaxed)) ++threads;
  c.add("sig_handlers", handlers);
  c.add("guest_threads", threads);
}

void stop_if_suspended(ThreadHost* th, ucontext_t* uc) {
  if (load(&th->suspend_count) > 0) park(th, uc);
}

int thread_suspend_port(uint32_t port) {
  ThreadHost* th = live_find(port);
  if (!th) {
    logf("ikernel: thread_suspend: no thread of port %#x", port);
    return 4;  // KERN_INVALID_ARGUMENT
  }
  if (th == g_tls_th) return 4;  // suspending oneself: nothing would resume it here
  if (__atomic_fetch_add(&th->suspend_count, 1, __ATOMIC_SEQ_CST) > 0) return 0;
  for (int tries = 0; tries < 500; ++tries) {
    if (load(&th->stopped)) return 0;
    int32_t in = 1;
    if (__atomic_compare_exchange_n(&th->call_state, &in, 2, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ||
        in == 2)
      return 0;
    if (syscall(SYS_tgkill, getpid(), th->host_tid, kSuspendSignal) != 0 && errno == ESRCH) return 0;
    struct timespec ts = {0, 2 * 1000 * 1000};
    futex(&th->stopped, FUTEX_WAIT_PRIVATE, 0, &ts);
  }
  logf("ikernel: thread_suspend: thread %d did not stop in a second", th->host_tid);
  __atomic_fetch_sub(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
  return 5;  // KERN_FAILURE
}

// ---- process swapping, phase 1: freeze and thaw in place ----------------------------------

namespace {

long long mono_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// A thread with no guest state worth keeping: an idle workqueue thread parked in
// workq_kernreturn (THREAD_RETURN, KEVENT_RETURN, WORKLOOP_RETURN), which a request
// restarts with new registers anyway, or a main thread parked in bsdthread_terminate.
bool dormant(const ucontext_t* in) {
  const uint64_t num = in->uc_mcontext.regs[16];
  if (num == 361) return true;  // bsdthread_terminate
  if (num != 368) return false;  // workq_kernreturn
  const uint64_t op = in->uc_mcontext.regs[0];
  return op == 0x4 || op == 0x40 || op == 0x100;
}

std::atomic<uint32_t> g_drill_req{0};
std::atomic<bool> g_swap_for_real{false};  // the next drill swaps the process out (kSwapOutSignal)

pid_t g_drill_pid = 0;

void* drill_main(void*) {
  for (uint32_t seen = 0;;) {
    const uint32_t v = g_drill_req.load(std::memory_order_acquire);
    if (v == seen) {
      syscall(SYS_futex, reinterpret_cast<int32_t*>(&g_drill_req), FUTEX_WAIT_PRIVATE, v, nullptr, nullptr, 0);
      continue;
    }
    seen = v;
    const bool for_real = g_swap_for_real.exchange(false, std::memory_order_acq_rel);
    const long long frozen_ns = mono_ns() - 100000000LL;  // and what a thread was just waking up for
    const FreezeResult r = freeze_threads(500LL * 1000 * 1000);
    if (r.ok && swap_round_trip_all()) {
      // Phase 3, step 1: the memory a swap would write out, taken and thrown away.
      const long long m0 = mono_ns();
      swapout::Image img;
      char why[160] = "";
      if (swapout::take(img, why, sizeof why)) {
        const long long took = mono_ns() - m0;
        char bad[96] = "";
        const size_t nbad = swapout::check(img, bad, sizeof bad);
        logf("ikernel: swap out: pid %d (%s): %zu regions (%zu anon, %zu file, %zu cache, %zu twice, %zu shared, %zu reserved), "
             "%llu pages (%llu KB) in %zu memfds, table %zu bytes, took %lld ms%s%s",
             proc::self_pid(), g_exe_path, img.regions, img.anon, img.file, img.cache, img.twice, img.shared, img.reserved,
             (unsigned long long)img.pages, (unsigned long long)(img.bytes >> 10), img.memfds.size(), img.memr.size(),
             took / 1000000, nbad ? ", CHANGED meanwhile: " : "", bad);
        if (img.unreported)
          logf("ikernel: swap out: pid %d (%s): %zu file mappings had %llu changed pages smaps did not show",
               proc::self_pid(), g_exe_path, img.unreported, (unsigned long long)img.unreported_pages);
        // Phase 3, step 2: launchd's process rebuilds it in a restore child, which checks it
        // and exits; this process goes on (pid 1 is launchd's process itself).
        std::vector<uint8_t> record;
        char text[512];
        if (proc::self_pid() == 1) {
        } else if (!swapin::build_record(img, record, why, sizeof why)) {
          logf("ikernel: swap dry run: pid %d (%s): no record: %s", proc::self_pid(), g_exe_path, why);
        } else if (for_real) {
          // Phase 3, step 3: a real swap. Returns only where the process stays.
          swapin::swap_out(img, record, frozen_ns, text, sizeof text);
          logf("ikernel: swap out: pid %d (%s): stays: %s", proc::self_pid(), g_exe_path, text);
        } else {
          const long long d0 = mono_ns();
          const bool answered = swapin::dry_run(img, record, text, sizeof text);
          logf("ikernel: swap dry run: pid %d (%s): record %zu bytes, %s%s (%lld ms)", proc::self_pid(), g_exe_path,
               record.size(), answered ? "" : "FAILED: ", text, (mono_ns() - d0) / 1000000);
        }
        swapout::drop(img);
      } else {
        logf("ikernel: swap out: pid %d (%s): refused: %s", proc::self_pid(), g_exe_path, why);
      }
    }
    if (r.ok) {
      logf("ikernel: swap drill: pid %d (%s): froze %d threads in %lld ms (%d rewound, %d idle, %d in guest code or "
           "returned), holding 2 s",
           proc::self_pid(), g_exe_path, r.threads, r.took_ns / 1000000, r.rewound, r.dormant, r.returned);
      struct timespec hold = {2, 0};
      if (!for_real) nanosleep(&hold, nullptr);  // a swap that stays thaws at once
    } else {
      logf("ikernel: swap drill: pid %d (%s): no freeze in %lld ms: thread %d is in %s %lld (of %d threads)",
           proc::self_pid(), g_exe_path, r.took_ns / 1000000, r.blocker_tid, r.blocker_call ? "call" : "guest code",
           r.blocker_call, r.threads);
    }
    // Asked to swap out and still here (no freeze, not eligible, memory changed): the budget
    // kills it instead for a while.
    if (for_real) proc::swap_note_refused();
    const long long t0 = mono_ns();
    thaw_threads();
    if (r.ok) logf("ikernel: swap drill: pid %d: thawed in %lld us", proc::self_pid(), (mono_ns() - t0) / 1000);
  }
  return nullptr;
}

}  // namespace

ThreadHost* guest_thread() { return g_tls_th; }

bool swap_abort_requested() {
  ThreadHost* th = g_tls_th;
  return th && __atomic_load_n(&th->swap_abort, __ATOMIC_ACQUIRE);
}

FreezeResult freeze_threads(long long timeout_ns) {
  FreezeResult r{};
  const long long t0 = mono_ns();
  for (int pass = 0;; ++pass) {
    // A thread is signalled at first sight and then every 20 ms: a host call that a signal
    // interrupts but that is not a wait retries, and needs no storm of them.
    const bool nudge = pass % 10 == 0;
    int total = 0, done = 0, dormant_n = 0, rewound = 0, returned = 0;
    ThreadHost* blocker = nullptr;
    for (auto& slot : g_live) {
      ThreadHost* th = slot.load(std::memory_order_acquire);
      if (!th || th == g_tls_th) continue;
      ++total;
      if (!th->swap_frozen) {
        th->swap_frozen = 1;
        th->swap_rewound = 0;
        __atomic_store_n(&th->swap_abort, 1, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
      }
      if (load(&th->stopped)) {
        ++done;
        rewound += th->swap_rewound;
        returned += !th->swap_rewound;
        continue;
      }
      ucontext_t* in = __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
      if (load(&th->call_state) != 0 && in) {
        if (dormant(in)) {
          ++done;
          ++dormant_n;
          continue;
        }
        if (nudge) syscall(SYS_tgkill, getpid(), th->host_tid, kSwapSignal);  // ends the wait it is in
      } else if (nudge) {
        syscall(SYS_tgkill, getpid(), th->host_tid, kSuspendSignal);  // stands it still in guest code
      }
      blocker = th;
    }
    r.threads = total;
    r.took_ns = mono_ns() - t0;
    if (done == total) {
      r.ok = true;
      r.rewound = rewound;
      r.dormant = dormant_n;
      r.returned = returned;
      return r;
    }
    if (r.took_ns > timeout_ns) {
      r.blocker_tid = blocker->host_tid;
      ucontext_t* in = __atomic_load_n(&blocker->in_call, __ATOMIC_ACQUIRE);
      r.blocker_call = in ? static_cast<long long>(in->uc_mcontext.regs[16]) : 0;
      return r;
    }
    struct timespec ts = {0, 2 * 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
}

void thaw_threads() {
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || !th->swap_frozen) continue;
    th->swap_frozen = 0;
    __atomic_store_n(&th->swap_abort, 0, __ATOMIC_SEQ_CST);
    if (__atomic_sub_fetch(&th->suspend_count, 1, __ATOMIC_SEQ_CST) == 0)
      futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
  }
}

void swap_out_requested() {
  g_swap_for_real.store(true, std::memory_order_release);
  swap_drill_requested();
}

void swap_drill_requested() {
  g_drill_req.fetch_add(1, std::memory_order_release);
  syscall(SYS_futex, reinterpret_cast<int32_t*>(&g_drill_req), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

void start_swap_drill() {
  if (g_drill_pid == getpid()) return;  // a forked child has none of its parent's threads
  g_drill_pid = getpid();
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 1024 * 1024);  // the swap snapshot runs on it
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (create_host_thread(&t, &attr, drill_main, nullptr) != 0) logf("ikernel: swap drill: no thread");
  pthread_attr_destroy(&attr);
}

// ---- the swap record (swap_record.h) --------------------------------------------------------

namespace {

// The guest's signal dispositions and the signals pending for it, process-wide.
void sig_save(swaprec::Writer& w) {
  w.begin(swaprec::tag("SIGS"));
  w.put(g_guest_actions);
  w.put(g_pending_siginfo);
  w.put(g_pending_sender_pid);
  w.put(__atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE));
  w.put(__atomic_load_n(&g_need_reap_children, __ATOMIC_ACQUIRE));
  w.put(g_sigchld_autoreap.load());
  w.put(g_sigchld_caught.load());
  w.end();
}

// A frozen thread: its ThreadHost state and the guest registers it stands with, FP/SIMD too
// (from the signal frame, or from the fast-svc frame for a call that came that way).
struct ThreadRec {
  int32_t host_tid;
  uint32_t thread_port, reply_port;
  uint64_t thread_port_key, tsd;
  uint32_t guest_sigmask, pending_sigs, sigsuspend_restore_mask, sigsuspend_temp_mask;
  uint8_t has_sigsuspend_restore, on_altstack, can_restart, swap_keep_changes, fast, has_fp;
  int32_t altstack_flags, swap_wl_knote;
  uint32_t swap_wl_token;
  uint64_t altstack_sp, altstack_size, restart_pc, restart_x0, restart_x16, restart_pstate;
  uint64_t regs[31], sp, pc, pstate;
  __uint128_t q[32];
  uint32_t fpsr, fpcr;
};

bool frozen_standing(const ThreadHost* th) { return th->swap_frozen && load(&th->stopped) && th->stopped_uc; }

void thread_record(ThreadHost* th, ThreadRec* r) {
  memset(r, 0, sizeof *r);
  ucontext_t* uc = th->stopped_uc;
  const auto& m = uc->uc_mcontext;
  r->host_tid = th->host_tid;
  r->thread_port = th->thread_port;
  r->reply_port = th->reply_port;
  r->thread_port_key = th->thread_port_key;
  r->tsd = th->tsd;
  r->guest_sigmask = th->guest_sigmask;
  r->pending_sigs = th->pending_sigs;
  r->sigsuspend_restore_mask = th->sigsuspend_restore_mask;
  r->sigsuspend_temp_mask = th->sigsuspend_temp_mask;
  r->has_sigsuspend_restore = th->has_sigsuspend_restore;
  r->on_altstack = th->on_altstack;
  r->can_restart = th->can_restart;
  r->swap_keep_changes = th->swap_keep_changes;
  r->altstack_flags = th->altstack_flags;
  r->swap_wl_knote = th->swap_wl_knote;
  r->swap_wl_token = th->swap_wl_token;
  r->altstack_sp = th->altstack_sp;
  r->altstack_size = th->altstack_size;
  r->restart_pc = th->restart_pc;
  r->restart_x0 = th->restart_x0;
  r->restart_x16 = th->restart_x16;
  r->restart_pstate = th->restart_pstate;
  memcpy(r->regs, m.regs, sizeof r->regs);
  r->sp = m.sp;
  r->pc = m.pc;
  r->pstate = m.pstate;
  r->fast = uc == &th->fast_uc;
  if (r->fast) {
    memcpy(r->q, th->fast_q, sizeof r->q);
    r->fpsr = th->fast_fpsr;
    r->fpcr = th->fast_fpcr;
    r->has_fp = 1;
  } else if (fpsimd_context* fp = find_fpsimd(uc->uc_mcontext)) {
    memcpy(r->q, fp->vregs, sizeof r->q);
    r->fpsr = fp->fpsr;
    r->fpcr = fp->fpcr;
    r->has_fp = 1;
  }
}

// Puts a record back into a frozen thread (in place: the same thread; a new process will put it
// into a thread it starts for it).
void thread_apply(ThreadHost* th, const ThreadRec& r) {
  ucontext_t* uc = th->stopped_uc;
  auto& m = uc->uc_mcontext;
  th->thread_port = r.thread_port;
  th->reply_port = r.reply_port;
  th->thread_port_key = r.thread_port_key;
  th->tsd = r.tsd;
  th->guest_sigmask = r.guest_sigmask;
  th->pending_sigs = r.pending_sigs;
  th->sigsuspend_restore_mask = r.sigsuspend_restore_mask;
  th->sigsuspend_temp_mask = r.sigsuspend_temp_mask;
  th->has_sigsuspend_restore = r.has_sigsuspend_restore;
  th->on_altstack = r.on_altstack;
  th->can_restart = r.can_restart;
  th->swap_keep_changes = r.swap_keep_changes;
  th->altstack_flags = r.altstack_flags;
  th->swap_wl_knote = r.swap_wl_knote;
  th->swap_wl_token = r.swap_wl_token;
  th->altstack_sp = r.altstack_sp;
  th->altstack_size = r.altstack_size;
  th->restart_pc = r.restart_pc;
  th->restart_x0 = r.restart_x0;
  th->restart_x16 = r.restart_x16;
  th->restart_pstate = r.restart_pstate;
  memcpy(m.regs, r.regs, sizeof r.regs);
  m.sp = r.sp;
  m.pc = r.pc;
  m.pstate = r.pstate;
  if (r.fast) {
    memcpy(th->fast_q, r.q, sizeof r.q);
    th->fast_fpsr = r.fpsr;
    th->fast_fpcr = r.fpcr;
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(fp->vregs, r.q, sizeof r.q);
    fp->fpsr = r.fpsr;
    fp->fpcr = r.fpcr;
  }
}

void scramble(ThreadHost* th) {
  ucontext_t* uc = th->stopped_uc;
  auto& m = uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = 0xdead000000000000ull | static_cast<uint64_t>(i);
  m.sp = m.pc = 0xdead0000000000ffull;
  th->tsd = 0;
  th->thread_port = th->reply_port = 0;
  th->guest_sigmask = 0;
  if (uc == &th->fast_uc) {
    memset(th->fast_q, 0xa5, sizeof th->fast_q);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memset(fp->vregs, 0xa5, sizeof fp->vregs);
  }
}

void contexts_save(swaprec::Writer& w, int* dormant_out) {
  w.begin(swaprec::tag("THRD"));
  int32_t n = 0, dormant_n = 0;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || !th->swap_frozen) continue;
    if (frozen_standing(th)) ++n;
    else ++dormant_n;
  }
  w.put(n);
  w.put(dormant_n);
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || !frozen_standing(th)) continue;
    ThreadRec r;
    thread_record(th, &r);
    w.put(r);
  }
  w.end();
  if (dormant_out) *dormant_out = dormant_n;
}

}  // namespace

namespace {

// Each frozen thread's thread_local state (ThreadHost::tl_*), and the process's working
// directory.
struct TlsRec {
  int32_t host_tid, assumed_by;
  proc::Cred cred;
  int32_t iopol[32];
  uint8_t worker;
  threads::WorkerRec w;
  uint32_t cwd_len;
};

void tls_save(swaprec::Writer& w) {
  w.begin(swaprec::tag("TTLS"));
  const char* pcwd = path::process_cwd_buffer();
  const uint32_t plen = static_cast<uint32_t>(strnlen(pcwd, path::kMax));
  w.put(plen);
  w.put(pcwd, plen);
  int32_t n = 0;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    n += th && frozen_standing(th);
  }
  w.put(n);
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || !frozen_standing(th)) continue;
    TlsRec r;
    memset(&r, 0, sizeof r);
    r.host_tid = th->host_tid;
    r.assumed_by = *th->tl_assumed_by;
    r.cred = *static_cast<proc::Cred*>(th->tl_cred);
    memcpy(r.iopol, th->tl_iopol, sizeof r.iopol);
    if (void* wk = *th->tl_worker) {
      r.worker = 1;
      threads::worker_record(wk, &r.w);
    }
    const std::string& cwd = *static_cast<std::string*>(th->tl_cwd);
    r.cwd_len = static_cast<uint32_t>(cwd.size());
    w.put(r);
    w.put(cwd.data(), cwd.size());
  }
  w.end();
}

}  // namespace

swaprec::RoundTrip thread_locals_round_trip(swaprec::Writer& w) {
  swaprec::RoundTrip t{"tls", false, 0, ""};
  const size_t at = w.size();
  tls_save(w);
  t.bytes = w.size() - at;
  std::vector<uint8_t> first(w.bytes().begin() + static_cast<long>(at), w.bytes().end());
  // Tear down: the process's working directory, and each frozen thread's state.
  char* pcwd = path::process_cwd_buffer();
  char saved_cwd[path::kMax];
  memcpy(saved_cwd, pcwd, path::kMax);
  memset(pcwd, 0, path::kMax);
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th || !frozen_standing(th)) continue;
    static_cast<std::string*>(th->tl_cwd)->clear();
    *th->tl_assumed_by = 0;
    *static_cast<proc::Cred*>(th->tl_cred) = {};
    memset(th->tl_iopol, 0, 32 * sizeof(int32_t));
    if (void* wk = *th->tl_worker) threads::worker_apply(wk, threads::WorkerRec{});
  }
  auto fail = [&](const char* why) {
    snprintf(t.why, sizeof t.why, "%s", why);
    if (!pcwd[0]) memcpy(pcwd, saved_cwd, path::kMax);  // the process must not lose its directory
    return t;
  };
  swaprec::Reader r(first);
  uint32_t plen;
  if (!r.open(swaprec::tag("TTLS")) || !r.get(plen) || plen >= path::kMax || !r.get(pcwd, plen)) return fail("cwd");
  pcwd[plen] = 0;
  int32_t n;
  if (!r.get(n)) return fail("count");
  for (int32_t k = 0; k < n; ++k) {
    TlsRec rec;
    if (!r.get(rec) || rec.cwd_len >= path::kMax) return fail("thread unreadable");
    std::string cwd(rec.cwd_len, '\0');
    if (!r.get(cwd.data(), rec.cwd_len)) return fail("thread cwd");
    ThreadHost* th = nullptr;
    for (auto& slot : g_live) {
      ThreadHost* c = slot.load(std::memory_order_acquire);
      if (c && c->host_tid == rec.host_tid && frozen_standing(c)) th = c;
    }
    if (!th) return fail("thread gone");
    *static_cast<std::string*>(th->tl_cwd) = cwd;
    *th->tl_assumed_by = rec.assumed_by;
    *static_cast<proc::Cred*>(th->tl_cred) = rec.cred;
    memcpy(th->tl_iopol, rec.iopol, sizeof rec.iopol);
    if (rec.worker != (*th->tl_worker != nullptr)) return fail("worker");
    if (rec.worker) threads::worker_apply(*th->tl_worker, rec.w);
  }
  swaprec::Writer again;
  tls_save(again);
  if (again.bytes() != first) return fail("differs after rebuilding");
  t.ok = true;
  return t;
}

swaprec::RoundTrip signals_swap_round_trip(swaprec::Writer& w) {
  swaprec::RoundTrip t{"signals", false, 0, ""};
  SigActHold hold;
  const size_t at = w.size();
  sig_save(w);
  t.bytes = w.size() - at;
  std::vector<uint8_t> first(w.bytes().begin() + static_cast<long>(at), w.bytes().end());
  // Dispositions only: pending signals and the reaping flags are read by every thread at
  // every call's end, so in place they are compared, not torn down.
  memset(g_guest_actions, 0, sizeof g_guest_actions);
  swaprec::Reader r(first);
  if (!r.open(swaprec::tag("SIGS")) || !r.get(g_guest_actions)) {
    snprintf(t.why, sizeof t.why, "unreadable");
    return t;
  }
  swaprec::Writer again;
  sig_save(again);
  if (again.bytes() != first) {
    snprintf(t.why, sizeof t.why, "differs after rebuilding");
    return t;
  }
  t.ok = true;
  return t;
}

swaprec::RoundTrip threads_context_round_trip(swaprec::Writer& w) {
  swaprec::RoundTrip t{"threads", false, 0, ""};
  const size_t at = w.size();
  contexts_save(w, nullptr);
  t.bytes = w.size() - at;
  std::vector<uint8_t> first(w.bytes().begin() + static_cast<long>(at), w.bytes().end());
  swaprec::Reader r(first);
  int32_t n, dormant_n;
  if (!r.open(swaprec::tag("THRD")) || !r.get(n) || !r.get(dormant_n)) {
    snprintf(t.why, sizeof t.why, "unreadable");
    return t;
  }
  int missing_fp = 0;
  for (int32_t k = 0; k < n; ++k) {
    ThreadRec rec;
    if (!r.get(rec)) {
      snprintf(t.why, sizeof t.why, "thread %d unreadable", k);
      return t;
    }
    ThreadHost* th = nullptr;
    for (auto& slot : g_live) {
      ThreadHost* c = slot.load(std::memory_order_acquire);
      if (c && c->host_tid == rec.host_tid && frozen_standing(c)) th = c;
    }
    if (!th) {
      snprintf(t.why, sizeof t.why, "thread %d gone", rec.host_tid);
      return t;
    }
    missing_fp += !rec.has_fp;
    scramble(th);
    thread_apply(th, rec);
  }
  swaprec::Writer again;
  contexts_save(again, nullptr);
  if (again.bytes() != first) {
    snprintf(t.why, sizeof t.why, "differs after rebuilding");
    return t;
  }
  if (missing_fp) {
    snprintf(t.why, sizeof t.why, "%d threads without FP state", missing_fp);
    return t;
  }
  t.ok = true;
  return t;
}

int thread_resume_port(uint32_t port) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  for (int32_t c = load(&th->suspend_count);;) {
    if (c <= 0) return 5;  // KERN_FAILURE: not suspended
    if (__atomic_compare_exchange_n(&th->suspend_count, &c, c - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      if (c == 1) futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
      return 0;
    }
  }
}

int thread_get_state_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  constexpr uint32_t kWords = 68;   // ARM_THREAD_STATE64_COUNT
  constexpr uint32_t kNeonWords = 132;  // ARM_NEON_STATE64_COUNT
  uint32_t head = flavor == 1 ? 2 : 0;
  if (flavor == 17 ? *count < kNeonWords
                   : ((flavor != 6 && flavor != 1) || *count < head + kWords)) {
    logf("ikernel: thread_get_state: flavor %u count %u", flavor, *count);
    return 4;
  }
  ucontext_t* uc = nullptr;
  if (th == g_tls_th) {
    uc = th->in_call;
  } else {
    if (load(&th->suspend_count) <= 0) {
      logf("ikernel: thread_get_state of thread %d, which is not suspended", th->host_tid);
      return 5;
    }
    uc = load(&th->stopped) ? th->stopped_uc : __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
  }
  if (!uc) return 5;
  auto& m = uc->uc_mcontext;
  if (flavor == 17) {  // ARM_NEON_STATE64: v0..v31, fpsr, fpcr, two zero pad words
    fpsimd_context* fp = find_fpsimd(m);
    if (!fp && uc == &th->fast_uc) {
      // A fast svc's frame carries no fpsimd record: entry.S saved the registers in fast_q
      // and the status/control pair beside it.
      memcpy(out, th->fast_q, sizeof th->fast_q);
      out[128] = th->fast_fpsr;
      out[129] = th->fast_fpcr;
    } else if (!fp) {
      return 5;
    } else {
      memcpy(out, fp->vregs, sizeof fp->vregs);
      out[128] = fp->fpsr;
      out[129] = fp->fpcr;
    }
    out[130] = out[131] = 0;
    *count = 132;
    return 0;
  }
  // arm_thread_state64: x0..x28, fp, lr, sp, pc, cpsr, flags (NO_PTRAUTH: plain pointers)
  uint64_t st[34];
  for (int i = 0; i < 29; ++i) st[i] = m.regs[i];
  st[29] = m.regs[29];
  st[30] = m.regs[30];
  st[31] = m.sp;
  st[32] = m.pc;
  uint32_t tail[2] = {static_cast<uint32_t>(m.pstate), 1};
  memcpy(&st[33], tail, 8);
  if (head) {
    out[0] = 6;  // ARM_THREAD_STATE64
    out[1] = kWords;
  }
  memcpy(out + head, st, sizeof st);
  *count = head + kWords;
  return 0;
}

namespace {

enum class ProcStat { kOk, kGone, kError };

ProcStat read_proc_thread_stat(int32_t host_tid, uint64_t* user_us, uint64_t* sys_us, char* state) {
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/stat", host_tid);
  int fd;
  do {
    fd = open(path, O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return (errno == ENOENT || errno == ESRCH) ? ProcStat::kGone : ProcStat::kError;
  char buf[1024];
  size_t total = 0;
  int rerr = 0;
  while (total < sizeof buf - 1) {
    ssize_t n = read(fd, buf + total, sizeof buf - 1 - total);
    if (n > 0) {
      total += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) break;
    if (errno == EINTR) continue;
    rerr = errno;
    break;
  }
  close(fd);
  if (rerr != 0) return (rerr == ENOENT || rerr == ESRCH) ? ProcStat::kGone : ProcStat::kError;
  if (total == 0) return ProcStat::kError;
  buf[total] = 0;
  // comm in (...) may contain spaces or ')': locate the last ')' before field 3 (state).
  const char* rp = strrchr(buf, ')');
  if (!rp) return ProcStat::kError;
  char st = 0;
  unsigned long long ut = 0, kt = 0;
  if (sscanf(rp + 1, " %c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu", &st, &ut, &kt) != 3)
    return ProcStat::kError;
  long hz = sysconf(_SC_CLK_TCK);
  if (hz <= 0) hz = 100;
  const uint64_t h = static_cast<uint64_t>(hz);
  auto ticks_to_us = [h](unsigned long long ticks) -> uint64_t {
    return (ticks / h) * 1000000ull + ((ticks % h) * 1000000ull) / h;
  };
  *user_us = ticks_to_us(ut);
  *sys_us = ticks_to_us(kt);
  *state = st;
  return ProcStat::kOk;
}

void read_proc_thread_comm(int32_t host_tid, char out[64]) {
  memset(out, 0, 64);
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/comm", host_tid);
  int fd;
  do {
    fd = open(path, O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return;
  ssize_t n;
  do {
    n = read(fd, out, 63);
  } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) {
    out[0] = 0;
    return;
  }
  out[n] = 0;
  while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
}

}  // namespace

int thread_info_port(uint32_t port, int32_t flavor, uint32_t* out, uint32_t* count) {
  if (!out || !count) return 4;
  ThreadHost* th = (port && g_tls_th &&
                    __atomic_load_n(&g_tls_th->thread_port, __ATOMIC_ACQUIRE) == port)
                       ? g_tls_th
                       : live_find(port);
  if (!th) return 4;  // KERN_INVALID_ARGUMENT

  const bool self = (th == g_tls_th);
  const int32_t host_tid = th->host_tid;
  const uint64_t tsd = __atomic_load_n(&th->tsd, __ATOMIC_RELAXED);
  const int32_t susp = load(&th->suspend_count);

  if (flavor == 4) {  // THREAD_IDENTIFIER_INFO (6 words)
    constexpr uint32_t kWords = 6;
    if (*count < kWords) return 4;
    if (!self && thread_gone(host_tid)) return 4;
    uint64_t v[3] = {static_cast<uint64_t>(host_tid), tsd, 0};
    memcpy(out, v, sizeof v);
    // XNU's THREAD_IDENTIFIER_INFO does not overwrite *thread_info_outCnt on return.
    return 0;
  }

  if (flavor != 3 && flavor != 5) {
    ILOG(kMissing, "thread_info: flavor %d count %u", flavor, *count);
    return 4;
  }

  const uint32_t need = flavor == 3 ? 10u : 28u;
  if (*count < need) return 4;

  uint64_t user_us = 0, sys_us = 0;
  char st = 'R';
  if (self) {
    struct rusage ru{};
    if (getrusage(RUSAGE_THREAD, &ru) == 0) {
      auto tv_to_us = [](const struct timeval& tv) -> uint64_t {
        if (tv.tv_sec < 0) return 0;
        uint64_t u = tv.tv_usec > 0 ? static_cast<uint64_t>(tv.tv_usec) : 0;
        return static_cast<uint64_t>(tv.tv_sec) * 1000000ull + u;
      };
      user_us = tv_to_us(ru.ru_utime);
      sys_us = tv_to_us(ru.ru_stime);
    } else {
      struct timespec ts{};
      if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 && ts.tv_sec >= 0) {
        uint64_t ns = ts.tv_nsec > 0 ? static_cast<uint64_t>(ts.tv_nsec) : 0;
        user_us = static_cast<uint64_t>(ts.tv_sec) * 1000000ull + ns / 1000ull;
      }
    }
  } else {
    ProcStat ps = read_proc_thread_stat(host_tid, &user_us, &sys_us, &st);
    if (ps == ProcStat::kGone) return 4;  // KERN_INVALID_ARGUMENT
    if (ps != ProcStat::kOk) return thread_gone(host_tid) ? 4 : 5;  // KERN_INVALID_ARGUMENT / KERN_FAILURE
  }

  int32_t run_state = 1;  // TH_STATE_RUNNING
  if (susp > 0 || st == 'T' || st == 't') run_state = 2;       // TH_STATE_STOPPED
  else if (!self && (st == 'S' || st == 'D')) run_state = 3;   // TH_STATE_WAITING

  if (flavor == 3) {  // THREAD_BASIC_INFO (10 words)
    auto split_tv = [](uint64_t us, int32_t* sec, int32_t* usec) {
      uint64_t s = us / 1000000ull;
      *sec = s > static_cast<uint64_t>(INT32_MAX) ? INT32_MAX : static_cast<int32_t>(s);
      *usec = static_cast<int32_t>(us % 1000000ull);
    };
    int32_t info[10] = {};
    split_tv(user_us, &info[0], &info[1]);
    split_tv(sys_us, &info[2], &info[3]);
    info[4] = 0;          // cpu_usage (placeholder)
    info[5] = 1;          // POLICY_TIMESHARE
    info[6] = run_state;  // run_state
    info[7] = 0;          // flags
    info[8] = susp;       // suspend_count
    info[9] = 0;          // sleep_time (placeholder)
    memcpy(out, info, sizeof info);
    *count = 10;
    return 0;
  }

  // THREAD_EXTENDED_INFO (28 words, 112 bytes): measured CPU times plus placeholder
  // cpu_usage/sleep_time (0) and default Mach timeshare priorities (31/31/63).
  uint8_t ext[112] = {};
  uint64_t times_ns[2] = {user_us * 1000ull, sys_us * 1000ull};
  int32_t meta[8] = {0, 1 /*POLICY_TIMESHARE*/, run_state, 0, 0, 31, 31, 63};
  memcpy(ext, times_ns, 16);
  memcpy(ext + 16, meta, 32);
  read_proc_thread_comm(host_tid, reinterpret_cast<char*>(ext + 48));
  memcpy(out, ext, sizeof ext);
  *count = 28;
  return 0;
}

void thread_retire() {
  ThreadHost* th = g_tls_th ? g_tls_th : current_thread();
  if (!th) return;
  g_tls_th = nullptr;
  dump_signal_mask(SIG_BLOCK);
  live_remove(th);
  RetiredHold h;
  if (g_nretired == kMaxRetired) {
    // Full: give back the ones whose threads are gone.
    for (int i = 0; i < g_nretired;) {
      if (thread_gone(g_retired[i].tid)) {
        munmap(reinterpret_cast<void*>(g_retired[i].base), ThreadHost::kStackSize);
        g_retired[i] = g_retired[--g_nretired];
      } else {
        ++i;
      }
    }
  }
  if (g_nretired < kMaxRetired) g_retired[g_nretired++] = {reinterpret_cast<uint64_t>(th), static_cast<int32_t>(gettid())};
}

void threads_retired_reset() {
  // After fork: the list's lock may have been held by a thread that is not here. The
  // blocks listed are threads' of the parent, gone here: the next new threads take them.
  g_retired_lock.store(0);
  // The threads of the parent but this one are not here.
  for (auto& slot : g_live)
    if (slot.load() != g_tls_th) slot.store(nullptr);
}

ThreadHost* thread_prepare() {
  // 256 KiB, aligned to its size so the handler finds the block from sp.
  constexpr uint64_t kSize = ThreadHost::kStackSize;
  uint64_t base = take_retired();
  if (!base) {
    auto* raw = static_cast<uint8_t*>(mmap(nullptr, 2 * kSize, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (raw == MAP_FAILED) fatal("alt stack");
    base = (reinterpret_cast<uint64_t>(raw) + kSize - 1) & ~(kSize - 1);
    if (base > reinterpret_cast<uint64_t>(raw)) munmap(raw, base - reinterpret_cast<uint64_t>(raw));
    uint64_t end = reinterpret_cast<uint64_t>(raw) + 2 * kSize;
    if (end > base + kSize) munmap(reinterpret_cast<void*>(base + kSize), end - base - kSize);
  }
  auto* th = reinterpret_cast<ThreadHost*>(base);
  memset(th, 0, offsetof(ThreadHost, fast_q));
  th->fast_uc.uc_mcontext.fault_address = 0;
  // A retired block keeps old values.
  th->swap_abort = th->swap_rewound = th->swap_frozen = th->swap_keep_changes = 0;
  th->swap_wl_knote = 0;
  th->swap_wl_token = 0;
  th->tl_cwd = path::thread_cwd_slot();
  proc::thread_identity_slots(&th->tl_assumed_by, &th->tl_cred);
  th->tl_iopol = trap::thread_iopol_slot();
  th->tl_worker = threads::thread_worker_slot();
  th->magic = ThreadHost::kMagic;
  uint64_t x18;
  asm volatile("mov %0, x18" : "=r"(x18));
  th->host_x18 = x18;
  uint64_t tpidr;
  asm volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
  th->host_tpidr = tpidr;
  th->host_tid = static_cast<int32_t>(gettid());
  th->suspend_count = 0;
  th->stopped = 0;
  th->stopped_uc = nullptr;
  th->call_state = 0;
  th->pending_sigs = 0;
  th->sigsuspend_restore_mask = 0;
  th->sigsuspend_temp_mask = 0;
  th->has_sigsuspend_restore = 0;
  th->on_altstack = 0;
  th->altstack_sp = 0;
  th->altstack_size = 0;
  th->altstack_flags = kDarwinSsDisable;
  th->can_restart = 0;
  th->thread_port_key = 0;
  g_tls_th = th;
  live_add(th);
  stack_t ss{};
  ss.ss_sp = reinterpret_cast<void*>(base + ThreadHost::kAltStackOffset);
  ss.ss_size = kSize - ThreadHost::kAltStackOffset;
  if (sigaltstack(&ss, nullptr) != 0) fatal("sigaltstack");
  dump_signal_mask(SIG_UNBLOCK);
  if (th->host_tid == getpid()) {
    th->guest_sigmask = read_host_sigmask_darwin();
  } else {
    // Non-leader threads inherit the creator's mask in host_thread_main (threads.cpp).
    th->guest_sigmask = 0;
  }
  // Apple's code signs pointers; with the address keys off every PAC* leaves the
  // pointer as it is and every AUT* passes, as the preprocessed cache expects.
  // A processor without PAuth has no keys (its PAC instructions trap: isa_compat.cpp); one
  // with them cannot run the cache with its keys on, which needs the key-control prctl
  // (Linux 5.13, or a backport such as Android 5.10 GKI) to turn off.
  const auto& hc = compat::caps();
  if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0 &&
      hc.has_hw_address_pauth && !hc.has_fpac_trap)
    fatal("the processor has pointer authentication, and its keys cannot be turned off "
          "(PR_PAC_SET_ENABLED_KEYS needs Linux 5.13 or later, or a kernel with the backport)");
  return th;
}

ThreadHost* current_thread() {
  uint64_t sp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
  auto* th = reinterpret_cast<ThreadHost*>(sp & ~(ThreadHost::kStackSize - 1));
  return th->magic == ThreadHost::kMagic ? th : nullptr;
}

namespace {

// Reads guest memory that may not be mapped: false where any of it is not.
bool read_guest(uint64_t addr, void* out, size_t n) {
  iovec local = {out, n}, remote = {reinterpret_cast<void*>(addr), n};
  return process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(n);
}

// Names for guest code addresses in the logs: the shared-cache image an address falls in
// (its __TEXT segment) and the nearest symbol of that image's symbol table at or below it
// (the cache keeps the exported ones), as "UIKitCore`symbol+0x24". Addresses outside the
// cache (the program's own code) stay bare.
struct CacheImage {
  uint64_t start, end;
  uint32_t index;
};
CacheImage g_cache_images[8192];
std::atomic<int> g_ncache_images{-1};
std::atomic_flag g_sym_busy = ATOMIC_FLAG_INIT;
uint8_t g_sym_cmds[1u << 16];  // under g_sym_busy

// The image list's entry `i`: its mach header's address and its path's offset in the cache.
bool cache_image_info(uint64_t base, uint32_t images_off, uint32_t i, uint64_t* mh_addr, uint32_t* path_off) {
  struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
  if (!read_guest(base + images_off + i * sizeof info, &info, sizeof info)) return false;
  *mh_addr = info.address;
  *path_off = info.path_offset;
  return true;
}

// The load commands of the image at mh_addr into g_sym_cmds: their count, or -1.
int read_load_commands(uint64_t mh_addr, uint32_t* size) {
  uint32_t mh[8];
  if (!read_guest(mh_addr, mh, sizeof mh) || mh[0] != 0xfeedfacf || mh[5] > (1u << 20)) return -1;
  *size = std::min<uint32_t>(mh[5], sizeof g_sym_cmds);
  if (!read_guest(mh_addr + sizeof mh, g_sym_cmds, *size)) return -1;
  return static_cast<int>(mh[4]);
}

// Calls f(cmd, at, len) for each load command in g_sym_cmds.
template <typename F>
void each_load_command(int ncmds, uint32_t size, F f) {
  for (uint32_t at = 0, k = 0; k < static_cast<uint32_t>(ncmds) && at + 8 <= size; ++k) {
    uint32_t cmd, len;
    memcpy(&cmd, g_sym_cmds + at, 4);
    memcpy(&len, g_sym_cmds + at + 4, 4);
    if (len < 8 || len > size - at) break;
    f(cmd, at, len);
    at += len;
  }
}

bool lock_symbols() {
  for (int i = 0; i < 2000; ++i) {
    if (!g_sym_busy.test_and_set(std::memory_order_acquire)) return true;
    struct timespec ts = {0, 1000 * 1000};
    nanosleep(&ts, nullptr);
  }
  return false;
}

// The cache's images and the range of their __TEXT, once per process (the cache is the same
// in all of them). Made before a dump signals the other threads, so that they only read it.
void index_cache_images() {
  if (g_ncache_images.load(std::memory_order_acquire) >= 0) return;
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2];
  int n = 0;
  if (base && read_guest(base + 0x1c0, images, sizeof images) && images[1] <= 20000 && lock_symbols()) {
    for (uint32_t i = 0; i < images[1] && n < static_cast<int>(sizeof g_cache_images / sizeof g_cache_images[0]); ++i) {
      uint64_t mh_addr;
      uint32_t path_off, size;
      if (!cache_image_info(base, images[0], i, &mh_addr, &path_off)) break;
      const int ncmds = read_load_commands(mh_addr, &size);
      if (ncmds < 0) continue;
      each_load_command(ncmds, size, [&](uint32_t cmd, uint32_t at, uint32_t len) {
        if (cmd != 0x19 || len < 72 || strncmp(reinterpret_cast<const char*>(g_sym_cmds + at + 8), "__TEXT", 16) != 0)
          return;
        uint64_t vmaddr, vmsize;
        memcpy(&vmaddr, g_sym_cmds + at + 24, 8);
        memcpy(&vmsize, g_sym_cmds + at + 32, 8);
        g_cache_images[n++] = {vmaddr, vmaddr + vmsize, i};
      });
    }
    g_sym_busy.clear(std::memory_order_release);
  }
  g_ncache_images.store(n, std::memory_order_release);
}

// "Image`symbol+0x..", "Image+0x.." or "" for an address outside the cache.
void describe_guest_pc(uint64_t pc, char* out, size_t cap) {
  out[0] = 0;
  index_cache_images();
  const int n = g_ncache_images.load(std::memory_order_acquire);
  const CacheImage* img = nullptr;
  for (int k = 0; k < n; ++k)
    if (pc >= g_cache_images[k].start && pc < g_cache_images[k].end) {
      img = &g_cache_images[k];
      break;
    }
  if (!img) return;
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2];
  uint64_t mh_addr;
  uint32_t path_off, size;
  if (!read_guest(base + 0x1c0, images, sizeof images) ||
      !cache_image_info(base, images[0], img->index, &mh_addr, &path_off))
    return;
  char path[256] = "";
  if (read_guest(base + path_off, path, sizeof path - 1)) path[sizeof path - 1] = 0;
  const char* name = strrchr(path, '/');
  name = name ? name + 1 : path;
  if (!lock_symbols()) {
    snprintf(out, cap, "%s+%#llx", name, (unsigned long long)(pc - img->start));
    return;
  }
  uint64_t le_vmaddr = 0, le_fileoff = 0;
  uint32_t symoff = 0, nsyms = 0, stroff = 0;
  const int ncmds = read_load_commands(mh_addr, &size);
  if (ncmds >= 0)
    each_load_command(ncmds, size, [&](uint32_t cmd, uint32_t at, uint32_t len) {
      if (cmd == 0x19 && len >= 72 && strncmp(reinterpret_cast<const char*>(g_sym_cmds + at + 8), "__LINKEDIT", 16) == 0) {
        memcpy(&le_vmaddr, g_sym_cmds + at + 24, 8);
        memcpy(&le_fileoff, g_sym_cmds + at + 40, 8);
      } else if (cmd == 0x2 && len >= 24) {  // LC_SYMTAB
        memcpy(&symoff, g_sym_cmds + at + 8, 4);
        memcpy(&nsyms, g_sym_cmds + at + 12, 4);
        memcpy(&stroff, g_sym_cmds + at + 16, 4);
      }
    });
  uint64_t best = 0;
  uint32_t best_strx = 0;
  if (le_vmaddr && nsyms && nsyms < (1u << 22)) {
    const uint64_t symtab = le_vmaddr + symoff - le_fileoff;
    struct Nlist { uint32_t strx; uint8_t type, sect; uint16_t desc; uint64_t value; };
    static_assert(sizeof(Nlist) == 16);
    auto* chunk = reinterpret_cast<Nlist*>(g_sym_cmds);  // the commands are no longer needed
    constexpr uint32_t kChunk = sizeof g_sym_cmds / sizeof(Nlist);
    for (uint32_t at = 0; at < nsyms; at += kChunk) {
      const uint32_t cnt = std::min(kChunk, nsyms - at);
      if (!read_guest(symtab + uint64_t{at} * sizeof(Nlist), chunk, cnt * sizeof(Nlist))) break;
      for (uint32_t k = 0; k < cnt; ++k) {
        const Nlist& s = chunk[k];
        if ((s.type & 0xe0) || (s.type & 0x0e) != 0x0e) continue;  // a stab, or not defined in a section
        if (s.value <= pc && s.value > best) {
          best = s.value;
          best_strx = s.strx;
        }
      }
    }
    if (best) {
      char sym[160] = "";
      const uint64_t at = le_vmaddr + stroff - le_fileoff + best_strx;
      for (size_t k = 0; k + 1 < sizeof sym; k += 16) {
        if (!read_guest(at + k, sym + k, std::min<size_t>(16, sizeof sym - 1 - k))) break;
        if (memchr(sym + k, 0, std::min<size_t>(16, sizeof sym - 1 - k))) break;
      }
      sym[sizeof sym - 1] = 0;
      snprintf(out, cap, "%s`%s+%#llx", name, sym, (unsigned long long)(pc - best));
    }
  }
  g_sym_busy.clear(std::memory_order_release);
  if (!best) snprintf(out, cap, "%s+%#llx", name, (unsigned long long)(pc - img->start));
}

}  // namespace

void log_guest_frames(uint64_t fp) {
  // Frame-pointer walk through guest frames. Use process_vm_readv (read_guest) so an
  // async dump signal (SIGPWR) or a mid-spawn/unmapped frame pointer never faults the host.
  for (int i = 0; i < 32 && vm::in_guest(fp) && (fp & 7) == 0; ++i) {
    uint64_t frame[2];
    if (!read_guest(fp, frame, sizeof frame)) break;
    uint64_t next = frame[0], ret = frame[1];
    char where[224];
    describe_guest_pc(ret & 0x0000007FFFFFFFFFull, where, sizeof where);
    logf("  frame %2d %#llx %s", i, (unsigned long long)(ret & 0x0000007FFFFFFFFFull), where);
    if (next <= fp) break;
    fp = next;
  }
}

void log_host_frames(uint64_t fp) {
  for (int i = 0; i < 12 && fp >= 0x100000000ull && (fp & 7) == 0; ++i) {
    uint64_t frame[2];
    if (!read_guest(fp, frame, sizeof frame)) break;
    uint64_t next = frame[0], ret = frame[1];
    logf("  host frame %2d %#llx", i, (unsigned long long)(ret & 0x0000007FFFFFFFFFull));
    if (next <= fp || next - fp > (8ull << 20)) break;
    fp = next;
  }
}

namespace {

// A C string of the guest's, for the log: up to cap - 1 bytes, as far as it can be read.
void read_guest_string(uint64_t addr, char* out, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    // To the end of the page, so that a string that ends before unmapped memory is read.
    size_t want = std::min<size_t>(cap - 1 - n, vm::kPage - (addr + n) % vm::kPage);
    if (!read_guest(addr + n, out + n, want)) break;
    if (void* nul = memchr(out + n, 0, want)) {
      n = static_cast<char*>(nul) - out;
      break;
    }
    n += want;
  }
  out[n] = 0;
  for (char* c = out; *c; ++c)
    if (*c == '\n') *c = ' ';
}

}  // namespace

// What the process's libraries left for the crash reporter: each image of the shared cache
// may have a __crash_info section (crashreporter_annotations_t: a version, then pointers to
// a message, a signature, a backtrace and a second message), where abort(), assertions,
// the Swift runtime, libdispatch and others put the reason before they stop the process.
// On a phone the reason is in the crash log; here it is logged with the fault.
void log_crash_messages() {
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2];  // imagesOffset, imagesCount
  if (!base || !read_guest(base + 0x1c0, images, sizeof images) || images[1] > 20000) return;
  for (uint32_t i = 0; i < images[1]; ++i) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    if (!read_guest(base + images[0] + i * sizeof info, &info, sizeof info)) return;
    uint32_t mh[8];  // mach_header_64: magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds
    if (!read_guest(info.address, mh, sizeof mh) || mh[0] != 0xfeedfacf || mh[5] > (1u << 20)) continue;
    static uint8_t cmds[1u << 16];
    const uint32_t size = std::min<uint32_t>(mh[5], sizeof cmds);
    if (!read_guest(info.address + sizeof mh, cmds, size)) continue;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= size; ++k) {
      uint32_t cmd, len;
      memcpy(&cmd, cmds + at, 4);
      memcpy(&len, cmds + at + 4, 4);
      if (len < 8 || len > size - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64, its sections after 72 bytes, 80 each
        uint32_t nsects;
        memcpy(&nsects, cmds + at + 64, 4);
        for (uint32_t n = 0; n < nsects && 72 + (n + 1) * 80ull <= len; ++n) {
          const uint8_t* sect = cmds + at + 72 + n * 80;
          if (strncmp(reinterpret_cast<const char*>(sect), "__crash_info", 16) != 0) continue;
          uint64_t addr, fields[5];
          memcpy(&addr, sect + 32, 8);
          if (!read_guest(addr, fields, sizeof fields)) continue;
          static const char* const kNames[] = {nullptr, "message", "signature", "backtrace", "message 2"};
          for (int f = 1; f < 5; ++f) {
            if (!fields[f]) continue;
            char text[1024], path[256];
            read_guest_string(fields[f], text, sizeof text);
            read_guest_string(base + info.path_offset, path, sizeof path);
            const char* name = strrchr(path, '/');
            if (text[0]) logf("  %s's %s: %s", name ? name + 1 : path, kNames[f], text);
          }
        }
      }
      at += len;
    }
  }
}

namespace {

// --probe: debugging breakpoints in guest code. A probe logs the registers when its
// address is reached, up to its hit limit. The instruction is put back to run; a second
// breakpoint on the next instruction re-arms the probe (not after a branch: one hit).
struct Probe {
  uint64_t addr;
  uint32_t orig, next_orig;
  int hits_left;
  bool armed, rearm_armed;
  int reg;         // -1, or: also log the 8 bytes at x[reg] + off
  int64_t off;
  int64_t off2;    // INT64_MIN, or: and the 8 bytes at that value + off2
};
Probe g_probes[64];
int g_nprobes = 0;
constexpr uint32_t kProbeBrk = 0xD420FA00, kRearmBrk = 0xD420FA20;  // brk #0x7d0 / #0x7d1

bool poke(uint64_t addr, uint32_t insn) { return vm::write_code(addr, &insn, 4); }

bool is_branch(uint32_t i) {
  return (i & 0x7C000000) == 0x14000000 ||  // b, bl
         (i & 0xFF000010) == 0x54000000 ||  // b.cond
         (i & 0x7E000000) == 0x34000000 ||  // cbz, cbnz
         (i & 0x7E000000) == 0x36000000 ||  // tbz, tbnz
         (i & 0xFE000000) == 0xD6000000;    // br, blr, ret (and the authenticated forms)
}

bool probe_hit(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    if (m.pc == p.addr && p.armed) {
      logf("probe %#llx tid %d: x0 %#llx x1 %#llx x2 %#llx x3 %#llx x8 %#llx x9 %#llx x19 %#llx x20 %#llx lr %#llx",
           (unsigned long long)p.addr, static_cast<int>(gettid()), (unsigned long long)m.regs[0],
           (unsigned long long)m.regs[1], (unsigned long long)m.regs[2], (unsigned long long)m.regs[3],
           (unsigned long long)m.regs[8], (unsigned long long)m.regs[9], (unsigned long long)m.regs[19],
           (unsigned long long)m.regs[20], (unsigned long long)m.regs[30]);
      if (p.reg >= 0) {
        uint64_t a = m.regs[p.reg] + p.off, v = 0, v2 = 0;
        if (vm::range_in_guest(a, 8)) memcpy(&v, reinterpret_cast<void*>(a), 8);
        if (p.off2 != INT64_MIN && vm::range_in_guest(v + p.off2, 8))
          memcpy(&v2, reinterpret_cast<void*>(v + p.off2), 8);
        logf("  [x%d+%#llx] = %#llx%s%#llx", p.reg, (unsigned long long)p.off, (unsigned long long)v,
             p.off2 != INT64_MIN ? " -> " : " ", (unsigned long long)v2);
      }
      poke(p.addr, p.orig);
      p.armed = false;
      if (--p.hits_left > 0 && !is_branch(p.orig)) {
        memcpy(&p.next_orig, reinterpret_cast<void*>(p.addr + 4), 4);
        p.rearm_armed = poke(p.addr + 4, kRearmBrk);
      }
      return true;
    }
    if (m.pc == p.addr + 4 && p.rearm_armed) {
      poke(p.addr + 4, p.next_orig);
      p.rearm_armed = false;
      p.armed = poke(p.addr, kProbeBrk);
      return true;
    }
  }
  return false;
}

size_t read_guest_some(uint64_t at, void* out, size_t n);

void crash_report(int sig, siginfo_t* si, ucontext_t* uc, const char* why) {
  auto& m = uc->uc_mcontext;
  if (sig == SIGTRAP || sig == SIGSEGV) kevent::dump_recent();
  logf("ikernel: guest %s (%s pid %d): signal %d code %d pc %#llx lr %#llx sp %#llx fault %#llx", why,
       g_exe_path, proc::self_pid(), sig, si->si_code, (unsigned long long)m.pc, (unsigned long long)m.regs[30],
       (unsigned long long)m.sp, (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr));
  for (int i = 0; i < 30; i += 4)
    logf("  x%-2d %016llx x%-2d %016llx x%-2d %016llx x%-2d %016llx", i,
         (unsigned long long)m.regs[i], i + 1, (unsigned long long)m.regs[i + 1], i + 2,
         (unsigned long long)(i + 2 < 31 ? m.regs[i + 2] : 0), i + 3,
         (unsigned long long)(i + 3 < 31 ? m.regs[i + 3] : 0));
  if (sig == SIGTRAP) {
    // A guest trap (__builtin_trap after a failed check): the code that led to it, and what its
    // first arguments point to, which the check was most likely about.
    // Read directly, the pages checked mapped first (mincore): process_vm_readv is the thing
    // in doubt in a restored process.
    auto mapped_read = [](uint64_t at, void* out, size_t n) -> size_t {
      if (!vm::range_in_guest(at, n)) return 0;
      const uint64_t ps = 4096;
      for (uint64_t pg = at & ~(ps - 1); pg < at + n; pg += ps) {
        unsigned char v;
        if (mincore(reinterpret_cast<void*>(pg), ps, &v) != 0) return 0;
      }
      memcpy(out, reinterpret_cast<const void*>(at), n);
      return n;
    };
    uint32_t code[9] = {};
    const size_t got = mapped_read(m.pc - 32, code, sizeof code);
    char words[9 * 9 + 1] = "";
    for (size_t k = 0; k < got / 4; ++k) snprintf(words + k * 9, 10, " %08x", code[k]);
    uint64_t at[3] = {};
    for (int k = 0; k < 3; ++k) mapped_read(m.regs[k], &at[k], 8);
    logf("  code from pc-32:%s; [x0] %#llx [x1] %#llx [x2] %#llx", words, (unsigned long long)at[0],
         (unsigned long long)at[1], (unsigned long long)at[2]);
  }
  log_guest_frames(m.regs[29]);
  log_crash_messages();
}

// Apple implementation-defined system registers some cache code touches; emulated
// here because the host CPU has none of them.
bool emulate_sysreg(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  uint32_t insn;
  memcpy(&insn, reinterpret_cast<void*>(m.pc), 4);
  if ((insn & 0xFFD00000) != 0xD5100000) return false;  // MSR/MRS (op0=2/3)
  bool read = insn & (1u << 21);
  uint32_t reg = (insn >> 5) & 0xFFFF;
  uint32_t rt = insn & 31;
  uint64_t value = 0;
  switch (reg) {
    case 0xF78D:  // S3_6_C15_C1_5: SPRR/TPRO permission (JIT write protect): no-op
    case 0xDE85:  // S3_3_C13_C0_5: TPIDR2_EL0 (SME) when the host lacks it
      break;
    case 0xE7D6:  // S3_4_C15_C10_6: ACNTPCT_EL0
    case 0xE7D5:  // S3_4_C15_C10_5
      value = commpage::absolute_time() - *reinterpret_cast<const uint64_t*>(vm::kCommpage + 0x88);
      break;
    default:
      return false;
  }
  if (read && rt != 31) m.regs[rt] = value;
  m.pc += 4;
  return true;
}

// kDumpSignal. The thread the process's signal reaches sends it on to each of the others,
// one at a time so that their lines do not mix, and then answers for itself.
void dump_guest_threads(siginfo_t* si, ucontext_t* uc) {
  int saved = errno;
  int self = static_cast<int>(gettid());
  {
    const uint64_t sp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
    const uint64_t left = sp & (ThreadHost::kStackSize - 1);
    if (left < 0x20000)
      logf("ikernel: dump: thread %d enters with %llu KB of its signal stack left (sp %#llx, interrupted pc %#llx sp %#llx)",
           self, (unsigned long long)(left >> 10), (unsigned long long)sp, (unsigned long long)uc->uc_mcontext.pc,
           (unsigned long long)uc->uc_mcontext.sp);
  }
  if (si->si_code == SI_USER) {
    index_cache_images();  // before the other threads read it
    int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char buf[4096];
    for (long n; fd >= 0 && (n = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0;) {
      for (long at = 0; at < n;) {
        // linux_dirent64: ino, off, reclen (u16 at 16), type, name (at 19)
        uint16_t len;
        memcpy(&len, buf + at + 16, 2);
        int tid = atoi(buf + at + 19);
        at += len;
        if (tid <= 0 || tid == self) continue;
        if (syscall(SYS_tgkill, syscall(SYS_getpid), tid, kDumpSignal) == 0) {
          struct timespec ts = {0, 20 * 1000 * 1000};
          nanosleep(&ts, nullptr);
        }
      }
    }
    if (fd >= 0) close(fd);
    swap_census();
  }
  ThreadHost* th = current_thread();
  ucontext_t* g = vm::in_guest(uc->uc_mcontext.pc) ? uc : th ? th->in_call : nullptr;
  if (!g) {
    logf("ikernel: thread %d (%s pid %d): not in guest code (host pc %#llx lr %#llx)",
         self, g_exe_path, proc::self_pid(),
         (unsigned long long)uc->uc_mcontext.pc, (unsigned long long)uc->uc_mcontext.regs[30]);
    log_host_frames(uc->uc_mcontext.regs[29]);
  } else {
    auto& m = g->uc_mcontext;
    logf("ikernel: thread %d (%s pid %d): %s pc %#llx lr %#llx x16 %lld x0 %#llx x1 %#llx x2 %#llx (host pc %#llx lr %#llx)",
         self, g_exe_path, proc::self_pid(), g == uc ? "running" : "in a call",
         (unsigned long long)m.pc, (unsigned long long)m.regs[30], (long long)m.regs[16],
         (unsigned long long)m.regs[0], (unsigned long long)m.regs[1], (unsigned long long)m.regs[2],
         (unsigned long long)uc->uc_mcontext.pc, (unsigned long long)uc->uc_mcontext.regs[30]);
    char pc_at[224], lr_at[224];
    describe_guest_pc(m.pc, pc_at, sizeof pc_at);
    describe_guest_pc(m.regs[30] & 0x0000007FFFFFFFFFull, lr_at, sizeof lr_at);
    if (pc_at[0] || lr_at[0]) logf("  at %s, from %s", pc_at[0] ? pc_at : "?", lr_at[0] ? lr_at : "?");
    if (g != uc) log_host_frames(uc->uc_mcontext.regs[29]);
    // In mach_msg (traps -31 and -47): what it last sent, and to whom. A thread waiting on a
    // reply is waiting on that process (pid 1: launchd still holds the port, the service
    // has not been started).
    const ipc::LastSend& ls = ipc::last_send();
    if ((m.regs[16] == static_cast<uint64_t>(-31) || m.regs[16] == static_cast<uint64_t>(-47) ||
         m.regs[16] == 375 /* kevent_id: a workloop's synchronous XPC reply */) && ls.at_ns) {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
      logf("ikernel: thread %d last sent msgh_id %u to pid %d (queued there: %u) %lld ms ago", self, ls.msg_id,
           ls.recv_pid, ls.backlog, static_cast<long long>((now - ls.at_ns) / 1000000LL));
    }
    log_guest_frames(m.regs[29]);
  }
  errno = saved;
}

}  // namespace

extern "C" ThreadHost* idroid_thread_host_for_enter() {
  // Always prefer host TLS (set in thread_prepare): calling current_thread() from a
  // regular bionic pthread stack could probe its guard page at (sp & ~(256KiB - 1)).
  if (g_tls_th) return g_tls_th;
  return current_thread();
}

extern "C" void idroid_fast_svc_dispatch(ThreadHost* th, ucontext_t* uc) {
  call_enter(th, uc);
  trap::dispatch(uc);
  call_leave(th, uc);
}

namespace {

// ---- branches to signed pointers ---------------------------------------------------------
// fwprep and the loader rewrite the cache's authenticated branches to plain ones (BLRAA Xn, Xm
// to BLR Xn) and apply its authenticated pointers unsigned, but not corecrypto's code (its
// FIPS self-test hashes it), which signs some pointers itself (its RNG's generate function,
// which every arc4random and UUID reaches). A plain branch to one faults on the PAC bits,
// and the fault handler resumes at the stripped address: a signal round trip a call, which
// makes busy processes (securityd) spend minutes in the kernel. Such a pointer was signed in
// this process, with its keys: so a branch site that takes one kFpacRewriteAfter times gets its
// authenticated form back, found by signing the target with each register (as the branch
// left them), zero or SP as modifier under keys A and B until one gives the pointer. A
// pointer signed so is then checked by the hardware at no cost; an unsigned one through the
// same site fails and is resumed as before. This process's copy of the page only; never in
// corecrypto, nor in launchd's process (a cache it wrote makes every spawn from it map the
// cache again).
// A branch the host kept retrying instead of delivering its fault (signed_pc.h) gets its form
// back at once, as each later one through it would stop its thread again. In launchd's process
// too, as code the programs it starts keep: their keys are the same, and so is the pointer.
std::atomic<uint64_t> g_fpac_strips{0};
std::atomic<uint32_t> g_fpac_rewrites{0};
struct FpacSite {
  std::atomic<uint64_t> site;
  std::atomic<uint32_t> n;
};
constexpr int kFpacSites = 128;
constexpr uint32_t kFpacRewriteAfter = 8;
FpacSite g_fpac_sites[kFpacSites];

// Guest memory read without faulting (this runs in the fault handler, and an address taken
// from a register may be anything): the bytes read, 0 where none is mapped.
size_t read_guest_some(uint64_t at, void* out, size_t n) {
  if (!vm::range_in_guest(at, n)) return 0;
  iovec local{out, n};
  iovec remote{reinterpret_cast<void*>(at), n};
  const int saved = errno;
  const ssize_t got = process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &local, 1, &remote, 1, 0);
  errno = saved;
  return got > 0 ? static_cast<size_t>(got) : 0;
}

uint32_t code_word(uint64_t at) {
  uint32_t w = 0;
  if ((at & 3) || read_guest_some(at, &w, 4) != 4) return 0;
  return w;
}

// The function a call to `to` lands in: through a branch island (ADRP X16; ADD X16; BR X16)
// or a stub (ADRP X17; ADD X17; LDR X16, [X17]; BR X16), or `to` itself.
uint64_t call_lands(uint64_t to) {
  const uint32_t w0 = code_word(to), w1 = code_word(to + 4), w2 = code_word(to + 8), w3 = code_word(to + 12);
  auto adrp_add = [&](unsigned rd) -> uint64_t {
    if ((w0 & 0x9f00001fu) != (0x90000000u | rd) || (w1 & 0xffc003ffu) != (0x91000000u | rd << 5 | rd)) return 0;
    const int64_t immhi = static_cast<int64_t>(static_cast<int32_t>(w0 << 8) >> 13);
    const int64_t pages = (immhi << 2) | ((w0 >> 29) & 3);
    return (to & ~0xfffull) + static_cast<uint64_t>(pages * 4096) + ((w1 >> 10) & 0xfff);
  };
  if (w2 == 0xd61f0200u) {  // BR X16
    if (uint64_t at = adrp_add(16)) return at;
  }
  if (w2 == 0xf9400230u && w3 == 0xd61f0200u) {  // LDR X16, [X17]; BR X16
    if (uint64_t slot = adrp_add(17); slot && vm::range_in_guest(slot, 8)) {
      uint64_t v;
      memcpy(&v, reinterpret_cast<const void*>(slot), 8);
      return v & 0x0000007FFFFFFFFFull;
    }
  }
  return to;
}

// PACIA/PACIB of `ptr` with `mod`, by this process's keys (the guest's).
uint64_t sign_ia(uint64_t ptr, uint64_t mod) {
  register uint64_t x16 asm("x16") = ptr;
  register uint64_t x17 asm("x17") = mod;
  asm volatile(".inst 0xdac10230" : "+r"(x16) : "r"(x17));  // PACIA X16, X17
  return x16;
}
uint64_t sign_ib(uint64_t ptr, uint64_t mod) {
  register uint64_t x16 asm("x16") = ptr;
  register uint64_t x17 asm("x17") = mod;
  asm volatile(".inst 0xdac10630" : "+r"(x16) : "r"(x17));  // PACIB X16, X17
  return x16;
}

// The authenticated form of the plain branch `plain` (BLR/BR Xn) that `signed_ptr` (whose
// address is `target`) passes, or 0: BLRAA/BLRAB/BRAA/BRAB Xn, Xm (SP too), or the Z forms.
uint32_t authenticated_form(uint32_t plain, const mcontext_t& m, uint64_t target, uint64_t signed_ptr) {
  const bool link = (plain & 0x00200000u) != 0;
  const unsigned n = (plain >> 5) & 31;
  for (int key = 0; key < 2; ++key) {
    auto sign = key ? sign_ib : sign_ia;
    const uint32_t k = key ? 0x400u : 0;
    if (sign(target, 0) == signed_ptr)
      return (link ? 0xd63f081fu : 0xd61f081fu) | k | n << 5;  // BLRAAZ/BRAAZ (B: BLRABZ/BRABZ)
    for (unsigned r = 0; r < 32; ++r) {
      const uint64_t mod = r == 31 ? m.sp : m.regs[r];
      if (sign(target, mod) == signed_ptr) return (link ? 0xd73f0800u : 0xd71f0800u) | k | n << 5 | r;
    }
  }
  return 0;
}

void fpac_recovered(const mcontext_t& m, uint64_t target, uint64_t raw_pc, bool stuck) {
  const uint64_t count = g_fpac_strips.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint64_t lr = m.regs[30];
  // The branch that took the signed pointer still holds it in its register: a BLR at lr - 4,
  // or a BR (a tail call) in the function that call went to, or after the call in its caller.
  uint64_t site = 0;
  unsigned reg = 31;
  const uint32_t call = code_word(lr - 4);
  // A BR Xn holding the pointer in [from, from + len); a direct B there (a tail call to a stub
  // elsewhere: LDR X16, [X17]; BR X16) is followed, a few of them.
  int follows = 0;
  auto find_br = [&](auto& self, uint64_t from, uint64_t len) -> void {
    uint64_t jumps[4];
    int njumps = 0;
    uint32_t chunk[256];
    uint64_t chunk_at = 0, chunk_end = 0;
    for (uint64_t at = from; !site && at && at < from + len; at += 4) {
      if (at >= chunk_end) {
        const size_t got = (at & 3) ? 0 : read_guest_some(at, chunk, std::min<uint64_t>(sizeof chunk, from + len - at));
        if (got < 4) break;
        chunk_at = at, chunk_end = at + (got & ~size_t{3});
      }
      const uint32_t w = chunk[(at - chunk_at) / 4];
      if (!w) break;
      if ((w & 0xfffffc1fu) == 0xd61f0000u && m.regs[(w >> 5) & 31] == raw_pc) {  // BR Xn
        site = at;
        reg = (w >> 5) & 31;
      } else if ((w & 0xfc000000u) == 0x14000000u && njumps < 4) {  // B imm26
        const int64_t off = static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4;
        const uint64_t to = at + static_cast<uint64_t>(off);
        if (to < from || to >= from + len) jumps[njumps++] = to;
      }
    }
    for (int j = 0; j < njumps && !site && follows < 12; ++j) {
      ++follows;
      self(self, jumps[j], 64);
    }
  };
  if ((call & 0xfffffc1fu) == 0xd63f0000u) {  // BLR Xn
    if (m.regs[(call >> 5) & 31] == raw_pc) {
      site = lr - 4;
      reg = (call >> 5) & 31;
    } else {
      find_br(find_br, m.regs[(call >> 5) & 31] & 0x0000007FFFFFFFFFull & ~3ull, 4096);  // what it called
    }
  } else if ((call & 0xfc000000u) == 0x94000000u) {  // BL
    const int64_t off = static_cast<int64_t>(static_cast<int32_t>(call << 6) >> 6) * 4;
    find_br(find_br, call_lands(lr - 4 + static_cast<uint64_t>(off)), 4096);
  }
  if (!site && call) find_br(find_br, lr, 4096);  // the caller's tail call, after the call returned
  const char* what = "";
  uint64_t cc_lo = 0, cc_hi = 0;
  loader::corecrypto_text(&cc_lo, &cc_hi);
  if (site && reg != 31 && !(site >= cc_lo && site < cc_hi)) {
    FpacSite* slot = nullptr;
    for (auto& s : g_fpac_sites) {
      uint64_t cur = s.site.load(std::memory_order_acquire);
      if (cur == site) { slot = &s; break; }
      if (!cur && s.site.compare_exchange_strong(cur, site)) { slot = &s; break; }
      if (cur == site) { slot = &s; break; }
    }
    const bool often = slot && slot->n.fetch_add(1, std::memory_order_relaxed) + 1 == kFpacRewriteAfter;
    if (often || stuck) {
      const uint32_t plain = code_word(site);
      const uint32_t form = authenticated_form(plain, m, target, raw_pc);
      const bool launchd = proc::self_pid() == 1;
      if (launchd && !stuck) {
        what = ", kept (launchd)";
      } else if (!form) {
        what = ", kept (no key and modifier give the pointer)";
      } else if (vm::write_code(site, &form, sizeof form, launchd)) {
        g_fpac_rewrites.fetch_add(1, std::memory_order_relaxed);
        what = ", authenticated form put back";
      } else {
        what = ", not writable";
      }
    }
  }
  if (!site && (count & (count - 1)) == 0) {
    // Not found: the call, where it went, and the first indirect branch there.
    uint64_t entry = 0, at_br = 0;
    uint32_t br = 0;
    if ((call & 0xfc000000u) == 0x94000000u) {
      const int64_t off = static_cast<int64_t>(static_cast<int32_t>(call << 6) >> 6) * 4;
      entry = call_lands(lr - 4 + static_cast<uint64_t>(off));
      for (uint64_t at = entry; at && at < entry + 4096; at += 4) {
        const uint32_t w = code_word(at);
        if (!w) break;
        if ((w & 0xfe9ff000u) == 0xd61f0000u) { at_br = at; br = w; break; }  // BR/BLR/RET and their A/B forms
      }
    }
    logf("ikernel: fpac: pid %d: unresolved: call %#x at %#llx, lands %#llx, branch %#x at %#llx (x%u %#llx)",
         proc::self_pid(), call, (unsigned long long)(lr - 4), (unsigned long long)entry, br,
         (unsigned long long)at_br, (br >> 5) & 31, (unsigned long long)m.regs[(br >> 5) & 31]);
  }
  if (*what || stuck || (count & (count - 1)) == 0)
    logf("ikernel: fpac: pid %d (%s): %llu branches to signed pointers recovered, %u sites fixed (pc %#llx lr %#llx "
         "site %#llx [%08x %08x])%s%s",
         proc::self_pid(), g_exe_path, (unsigned long long)count, g_fpac_rewrites.load(), (unsigned long long)raw_pc,
         (unsigned long long)lr, (unsigned long long)site, code_word(site - 4), code_word(site),
         stuck ? ", the host was retrying the fault" : "", what);
}

// A thread at a branch to a signed pointer (its fetch faulted, or the host keeps retrying it:
// `stuck`): resumes it at the address without the signature. False where it is no such thing.
bool resume_signed_pc(ucontext_t* uc, bool stuck) {
  const uint64_t pc = uc->uc_mcontext.pc;
  const uint64_t stripped_pc = pc & signed_pc::kAddress;
  if (stripped_pc == pc || (stripped_pc & 3) != 0 || !vm::in_guest(uc->uc_mcontext.sp) || !code_word(stripped_pc))
    return false;
  uc->uc_mcontext.pc = stripped_pc;
  if (stuck) signed_pc::rescued();
  fpac_recovered(uc->uc_mcontext, stripped_pc, pc, stuck);
  return true;
}

}  // namespace

void fpac_after_exec() {
  g_fpac_strips.store(0, std::memory_order_relaxed);
  g_fpac_rewrites.store(0, std::memory_order_relaxed);
  for (auto& s : g_fpac_sites) {
    s.site.store(0, std::memory_order_relaxed);
    s.n.store(0, std::memory_order_relaxed);
  }
}

extern "C" void idroid_signal_dispatch(int sig, siginfo_t* si, void* ctx) {
  auto* uc = static_cast<ucontext_t*>(ctx);
  uint64_t pc = uc->uc_mcontext.pc;
  // Any signal but the fault itself, to a thread whose fault the host never delivers
  // (signed_pc.h; the watch there sends kSuspendSignal for this).
  if (sig != SIGSEGV && signed_pc::only_top_byte(pc) && compat::caps().has_fpac_trap && resume_signed_pc(uc, true))
    pc = uc->uc_mcontext.pc;
  if (sig == kDumpSignal) {
    dump_guest_threads(si, uc);
    return;
  }
  if (sig == kSwapSignal) return;  // it has ended the futex wait or host call it came in
  if (sig == kDrillSignal) {
    swap_drill_requested();
    return;
  }
  if (sig == kSwapOutSignal) {
    swap_out_requested();
    return;
  }
  if (sig == kSuspendSignal) {
    // thread_suspend_port: in guest code the thread stands here; in a call the suspender
    // takes the call's registers (call_state); elsewhere (on the way in or out of a call)
    // the suspender sends again.
    ThreadHost* th = current_thread();
    if (th && vm::in_guest(pc)) stop_if_suspended(th, uc);
    return;
  }
  if (int dsig = deliverable_linux_to_darwin(sig)) {
    // Capture guest sender PID before signalling autoreap, so deferred delivery still sees
    // the child's guest PID even if automatic reaping retires its Proc slot first.
    const int32_t sender_pid = translate_sender_pid(si);
    if (dsig == 20 /*SIGCHLD*/ && g_sigchld_autoreap.load(std::memory_order_acquire)) {
      __atomic_store_n(&g_need_reap_children, 1, __ATOMIC_RELEASE);
    }
    ThreadHost* th = current_thread();
    if (!th) th = g_tls_th;
    if (vm::in_guest(pc) && th && g_sigact_lock.exchange(1, std::memory_order_acquire) == 0) {
      GuestSigAction act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        signal(sig, SIG_DFL);
      }
      g_sigact_lock.store(0, std::memory_order_release);
      if (act.handler > 1 && act.tramp) {
        uint32_t saved_mask = th->guest_sigmask;
        if (deliver_guest_signal_frame(th, uc, dsig, act, si, sender_pid, saved_mask, true)) return;
      }
      return;
    }
    if (dsig == 20 && g_sigchld_autoreap.load(std::memory_order_acquire) &&
        !g_sigchld_caught.load(std::memory_order_acquire)) {
      return;
    }
    if (si) g_pending_siginfo[dsig] = *si;
    g_pending_sender_pid[dsig] = sender_pid;
    uint32_t bit = 1u << (dsig - 1);
    if (th) __atomic_fetch_or(&th->pending_sigs, bit, __ATOMIC_RELEASE);
    else __atomic_fetch_or(&g_pending_guest_sigs, bit, __ATOMIC_RELEASE);
    return;
  }
  // A write into memory that is being made shareable: it waited, and goes again.
  if (sig == SIGSEGV && vm::write_held(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // Lazily realize a cross-task mach_vm_map / mach_vm_remap published into this task.
  if (sig == SIGSEGV && memobj::on_remote_fault(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A write into a write-protected CoW snapshot range: restore writability and retry.
  if (sig == SIGSEGV &&
      memobj::handle_write_fault(sig, si->si_code, pc, reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A fault accessing a guest word in store32 or cas32 returns -1.
  if ((sig == SIGSEGV || sig == SIGBUS) &&
      pc >= reinterpret_cast<uint64_t>(idroid_guest_word_fault_lo) &&
      pc < reinterpret_cast<uint64_t>(idroid_guest_word_fault_hi)) {
    uc->uc_mcontext.pc = reinterpret_cast<uint64_t>(idroid_guest_word_recover);
    return;
  }
  // On ARMv8.6 FEAT_FPAC hosts without FEAT_FPACCOMBINE (e.g., Kirin 9020 under
  // HarmonyOS NEXT), authenticated branch/return instructions (BLRAA/BRAA/RETAA/RETAB)
  // in unmodified code (such as libcorecrypto.dylib, kept intact for its FIPS hash)
  // fail authentication on unsigned shared-cache pointers by setting error bits in
  // bits 54:53 (or carrying an unstripped PAC tag in bits 63:39) and jumping there,
  // raising an instruction-fetch SIGSEGV at a non-canonical PC while SP stays in guest
  // memory. Strip the PAC/error bits and resume at the canonical guest instruction.
  if (sig == SIGSEGV && compat::caps().has_fpac_trap && !vm::in_guest(pc)) {
    const uint64_t fault_addr = reinterpret_cast<uint64_t>(si->si_addr);
    const bool same_fetch =
        ((fault_addr ^ pc) & 0x00FFFFFFFFFFFFFFull) == 0;  // ignore TBI top byte (63:56)
    if (same_fetch && resume_signed_pc(uc, false)) return;
  }
  if (!vm::in_guest(pc)) {
    // A fault in the kernel itself: report and die with the default action.
    logf("ikernel: host fault signal %d pc %#llx lr %#llx sp %#llx addr %#llx (%s)", sig,
         (unsigned long long)pc, (unsigned long long)uc->uc_mcontext.regs[30],
         (unsigned long long)uc->uc_mcontext.sp,
         (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr), g_exe_path);
    // Host frame chain (symbolize with llvm-addr2line -e build/android/ikernel).
    uint64_t fp = uc->uc_mcontext.regs[29];
    for (int i = 0; i < 12 && fp && !(fp & 7); ++i) {
      uint64_t f[2];
      memcpy(f, reinterpret_cast<void*>(fp), 16);
      logf("  host frame %d %#llx", i, (unsigned long long)f[1]);
      if (f[0] <= fp) break;
      fp = f[0];
    }
    if (si->si_code <= 0) {
      // Sent by kill(1): dump guest stacks of threads waiting in syscalls and recent kevents.
      for (auto& slot : g_live) {
        ThreadHost* lt = slot.load(std::memory_order_acquire);
        if (!lt) continue;
        ucontext_t* guc = lt->in_call;
        if (guc && vm::in_guest(guc->uc_mcontext.pc)) {
          logf("  guest tid %d pc %#llx lr %#llx", lt->host_tid,
               (unsigned long long)guc->uc_mcontext.pc,
               (unsigned long long)guc->uc_mcontext.regs[30]);
          log_guest_frames(guc->uc_mcontext.regs[29]);
        }
      }
      kevent::dump_recent();
    }
    signal(sig, SIG_DFL);
    return;
  }
  proc::stay_if_ending();  // (nor does a fault of such a thread count)
  switch (sig) {
    case SIGSYS: {
      ThreadHost* th = current_thread();
      if (th) call_enter(th, uc);
      trap::dispatch(uc);
      if (th) {
        call_leave(th, uc);
        // Linux rt_sigreturn restores uc_sigmask on return from SIGSYS; mirror the
        // thread's final Darwin mask so sigprocmask/sigreturn/signal delivery persist.
        apply_darwin_mask_to_sigset(th->guest_sigmask, &uc->uc_sigmask);
      }
      return;
    }
    case SIGILL: {
      if (!compat::caps().has_seccomp_trap && si->si_code == ILL_ILLOPC) {
        uint32_t insn = 0;
        memcpy(&insn, reinterpret_cast<const void*>(uc->uc_mcontext.pc), sizeof insn);
        if (insn == compat::kSvcTrapUdf) {
          uc->uc_mcontext.pc += 4;
          ThreadHost* th = current_thread();
          if (th) call_enter(th, uc);
          trap::dispatch(uc);
          if (th) {
            call_leave(th, uc);
            apply_darwin_mask_to_sigset(th->guest_sigmask, &uc->uc_sigmask);
          }
          return;
        }
      }
      const bool can_emulate_ill = (si->si_code == ILL_ILLOPC) ||
                                   (si->si_code == ILL_ILLOPN && compat::caps().has_fpac_trap);
      if (can_emulate_ill && isa_compat::emulate(uc)) return;
      if (emulate_sysreg(uc)) return;
      crash_report(sig, si, uc, "illegal instruction");
      break;
    }
    case SIGTRAP:
      if (probe_hit(uc)) return;
      crash_report(sig, si, uc, "breakpoint (brk)");
      break;
    default:
      crash_report(sig, si, uc, "fault");
      break;
  }
  trap::guest_crashed(sig);
}

void probe_add(uint64_t addr, int hits, int reg, int64_t off, int64_t off2) {
  if (g_nprobes < 64) g_probes[g_nprobes++] = {addr, 0, 0, hits, false, false, reg, off, off2};
}

bool g_probes_on = false;
std::atomic<uint32_t> g_probe_traps{0};
uint32_t g_probe_after = 2000;  // --probe-after N: arm at the program's Nth trap
extern int g_npokes;
void probes_arm();
void probes_enable(bool on) {
  g_probes_on = on;
  g_probe_traps = 0;  // counted from this program's start
}
bool probes_configured() { return g_nprobes > 0 || g_npokes > 0; }
void probe_tick() {
  if (g_probes_on && (g_nprobes || g_npokes) && g_probe_traps.fetch_add(1) == g_probe_after) probes_arm();
}

// --poke ADDR=INSN: an instruction written over guest code (experiments before a patch
// goes into tools/fwprep/cache.go); applied with the probes.
struct Poke { uint64_t addr; uint32_t insn; };
Poke g_pokes[16];
int g_npokes = 0;
void poke_add(uint64_t addr, uint32_t insn) {
  if (g_npokes < 16) g_pokes[g_npokes++] = {addr, insn};
}

void probes_arm() {
  for (int k = 0; k < g_npokes; ++k)
    logf("ikernel: poke %#llx = %#x: %s", (unsigned long long)g_pokes[k].addr, g_pokes[k].insn,
         poke(g_pokes[k].addr, g_pokes[k].insn) ? "done" : "cannot write");
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    memcpy(&p.orig, reinterpret_cast<void*>(p.addr), 4);
    p.armed = poke(p.addr, kProbeBrk);
    logf("ikernel: probe %#llx (%#x): %s", (unsigned long long)p.addr, p.orig, p.armed ? "armed" : "cannot write");
  }
}

void install_signal_handlers() {
  isa_compat::init();
  struct sigaction sa{};
  sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for (int s : {SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE})
    if (sigaction(s, &sa, nullptr) != 0) fatal("sigaction %d", s);
  sa.sa_flags |= SA_RESTART;
  if (sigaction(kDumpSignal, &sa, nullptr) != 0) fatal("sigaction %d", kDumpSignal);
  if (sigaction(kSuspendSignal, &sa, nullptr) != 0) fatal("sigaction %d", kSuspendSignal);
  if (sigaction(kDrillSignal, &sa, nullptr) != 0) fatal("sigaction %d", kDrillSignal);
  if (sigaction(kSwapOutSignal, &sa, nullptr) != 0) fatal("sigaction %d", kSwapOutSignal);
  {
    struct sigaction ra{};  // not through idroid_signal_entry: see resume_entry
    ra.sa_sigaction = resume_entry;
    ra.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&ra.sa_mask);
    if (sigaction(kResumeSignal, &ra, nullptr) != 0) fatal("sigaction %d", kResumeSignal);
  }
  sa.sa_flags &= ~SA_RESTART;  // the point of it: the wait it lands in returns EINTR
  if (sigaction(kSwapSignal, &sa, nullptr) != 0) fatal("sigaction %d", kSwapSignal);
  dump_signal_mask(SIG_BLOCK);
}

// The host side of a guest disposition: the Linux handler (or SIG_DFL / SIG_IGN) its signal
// gets. Also what a restored process (swap_in.cpp) puts back for each of its dispositions.
void install_host_disposition(int dsig, const GuestSigAction& new_act) {
  if (is_deliverable_darwin_sig(dsig)) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) {
      struct sigaction sa{};
      sigemptyset(&sa.sa_mask);
      if (dsig == 20 /*SIGCHLD*/) {
        bool autoreap = (new_act.handler == 1) || ((new_act.flags & kDarwinSaNocldwait) != 0);
        bool caught = (new_act.handler > 1 && new_act.tramp && vm::in_guest(new_act.tramp));
        g_sigchld_autoreap.store(autoreap, std::memory_order_release);
        g_sigchld_caught.store(caught, std::memory_order_release);
        if (autoreap) __atomic_store_n(&g_need_reap_children, 1, __ATOMIC_RELEASE);
        // Never forward SIG_IGN or SA_NOCLDWAIT on SIGCHLD to Linux: kernel auto-reaping
        // would bypass ikernel's waitpid cleanup and leak shared Proc table slots.
        // When SIGCHLD is not caught by the guest (SIG_DFL, SIG_IGN, or SIG_DFL|SA_NOCLDWAIT),
        // keep Linux SIG_DFL so exiting children never interrupt blocking syscalls (read,
        // poll, select, pselect, nanosleep, ...) with EINTR; ikernel reaps zombies internally.
        if (!caught) {
          sa.sa_handler = SIG_DFL;
          if (new_act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
          sigaction(lsig, &sa, nullptr);
        } else {
          sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
          sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
          if (new_act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
          if (new_act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
          apply_darwin_mask_to_sigset(new_act.mask, &sa.sa_mask);
          sigaction(lsig, &sa, nullptr);
        }
      } else if (new_act.handler == 0 || new_act.handler == 1) {
        sa.sa_handler = (new_act.handler == 1) ? SIG_IGN : SIG_DFL;
        sigaction(lsig, &sa, nullptr);
      } else if (new_act.tramp && vm::in_guest(new_act.tramp)) {
        // Do not set Linux SA_RESTART: caught signals must interrupt blocking host
        // syscalls so call_leave delivers the guest handler immediately; eligible
        // syscalls with guest SA_RESTART are rewound in deliver_pending_guest_signal.
        sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        if (new_act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
        apply_darwin_mask_to_sigset(new_act.mask, &sa.sa_mask);
        sigaction(lsig, &sa, nullptr);
      }
    }
  }
}

int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr) {
  if (dsig < 1 || dsig > 31) return d::EINVAL_;
  if (nsa_addr && (dsig == 9 || dsig == 17)) return d::EINVAL_;
  if (osa_addr && !vm::range_in_guest(osa_addr, 16)) return d::EFAULT_;
  if (nsa_addr && !vm::range_in_guest(nsa_addr, 24)) return d::EFAULT_;

  GuestSigAction old_act{};
  GuestSigAction new_act{};
  if (nsa_addr) {
    const auto* src = reinterpret_cast<const uint8_t*>(nsa_addr);
    memcpy(&new_act.handler, src + 0, 8);
    memcpy(&new_act.tramp, src + 8, 8);
    memcpy(&new_act.mask, src + 16, 4);
    memcpy(&new_act.flags, src + 20, 4);
    new_act.mask &= ~kUncatchableDarwinMask;
  }

  {
    SigActHold h;
    old_act = g_guest_actions[dsig];
    if (old_act.handler == 0 && is_deliverable_darwin_sig(dsig)) {
      int lsig = proc::darwin_signal_to_linux(dsig);
      struct sigaction cur{};
      if (lsig > 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN)
        old_act.handler = 1;
    }
    if (nsa_addr) {
      g_guest_actions[dsig] = new_act;
      install_host_disposition(dsig, new_act);
    }
  }

  if (osa_addr) {
    auto* dst = reinterpret_cast<uint8_t*>(osa_addr);
    memset(dst, 0, 16);
    memcpy(dst + 0, &old_act.handler, 8);
    memcpy(dst + 8, &old_act.mask, 4);
    memcpy(dst + 12, &old_act.flags, 4);
  }
  return 0;
}

int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr) {
  if (oset_addr && !vm::range_in_guest(oset_addr, 4)) return d::EFAULT_;
  if (set_addr && !vm::range_in_guest(set_addr, 4)) return d::EFAULT_;
  if (set_addr && how != 1 && how != 2 && how != 3) return d::EINVAL_;
  uint32_t old = th ? th->guest_sigmask : read_host_sigmask_darwin();
  if (oset_addr) memcpy(reinterpret_cast<void*>(oset_addr), &old, 4);
  if (set_addr) {
    uint32_t dmask = 0;
    memcpy(&dmask, reinterpret_cast<const void*>(set_addr), 4);
    dmask &= ~kUncatchableDarwinMask;
    uint32_t next = old;
    if (how == 1 /*SIG_BLOCK*/) next = old | dmask;
    else if (how == 2 /*SIG_UNBLOCK*/) next = old & ~dmask;
    else next = dmask;
    if (th) th->guest_sigmask = next;
    sync_host_sigmask(next);
  }
  return 0;
}

int guest_sigsuspend(ThreadHost* th, uint32_t dmask) {
  dmask &= ~kUncatchableDarwinMask;
  const uint32_t old_dmask = th ? th->guest_sigmask : read_host_sigmask_darwin();
  // Block all deliverable host signals before checking pending bits so a signal arriving
  // right before ::sigsuspend cannot be queued without waking the wait (lost wakeup).
  sigset_t all_deliv{}, saved_lmask{}, lmask{};
  sigemptyset(&all_deliv);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&all_deliv, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &all_deliv, &saved_lmask);
  lmask = saved_lmask;
  apply_darwin_mask_to_sigset(dmask, &lmask);

  for (;;) {
    if (__atomic_exchange_n(&g_need_reap_children, 0, __ATOMIC_ACQ_REL) ||
        (g_sigchld_autoreap.load(std::memory_order_acquire) &&
         !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
      proc::reap_auto_reaped_children();
    }
    uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
    uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
    if (((th_pend | gl_pend) & ~dmask) != 0) {
      if (th) {
        th->sigsuspend_restore_mask = old_dmask;
        th->sigsuspend_temp_mask = dmask;
        th->has_sigsuspend_restore = 1;
      }
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      return d::EINTR_;
    }
    ::sigsuspend(&lmask);
    if (swap_abort_requested()) {  // a freeze: trap.cpp rewinds the call, the mask never changed
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      return d::EINTR_;
    }
  }
}

int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr) {
  if (oss_addr && !vm::range_in_guest(oss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (nss_addr && !vm::range_in_guest(nss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (oss_addr) {
    DarwinSigAltStack oss{};
    if (th) {
      oss.ss_sp = th->altstack_sp;
      oss.ss_size = th->altstack_size;
      oss.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
    } else {
      oss.ss_flags = kDarwinSsDisable;
    }
    memcpy(reinterpret_cast<void*>(oss_addr), &oss, sizeof oss);
  }
  if (nss_addr && th) {
    if (th->on_altstack) return d::EPERM_;
    DarwinSigAltStack nss{};
    memcpy(&nss, reinterpret_cast<const void*>(nss_addr), sizeof nss);
    if (nss.ss_flags & ~kDarwinSsDisable) return d::EINVAL_;
    if (nss.ss_flags & kDarwinSsDisable) {
      th->altstack_sp = 0;
      th->altstack_size = 0;
      th->altstack_flags = kDarwinSsDisable;
    } else {
      if (nss.ss_size < 32768) return d::ENOMEM_;
      th->altstack_sp = nss.ss_sp;
      th->altstack_size = nss.ss_size;
      th->altstack_flags = 0;
    }
  }
  return 0;
}

bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle, int* err_out) {
  *err_out = 0;
  if (uctx_addr == 0) {
    uint32_t style = static_cast<uint32_t>(infostyle);
    if (th) {
      if (style == kUcSetAltStack) th->on_altstack = 1;
      else if (style == kUcResetAltStack) th->on_altstack = 0;
    }
    return false;
  }
  if (!vm::range_in_guest(uctx_addr, sizeof(DarwinUContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinUContext64 duc{};
  memcpy(&duc, reinterpret_cast<const void*>(uctx_addr), sizeof duc);
  if (!vm::range_in_guest(duc.uc_mcontext, sizeof(DarwinMContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinMContext64 dmc{};
  memcpy(&dmc, reinterpret_cast<const void*>(duc.uc_mcontext), sizeof dmc);
  if (!vm::in_guest(dmc.ss.pc)) {
    *err_out = d::EINVAL_;
    return false;
  }

  auto& m = uc->uc_mcontext;
  for (int i = 0; i < 29; ++i) m.regs[i] = dmc.ss.x[i];
  m.regs[29] = dmc.ss.fp;
  m.regs[30] = dmc.ss.lr;
  m.sp = dmc.ss.sp;
  m.pc = dmc.ss.pc;
  m.pstate = (m.pstate & ~0xf0000000ull) | (static_cast<uint64_t>(dmc.ss.cpsr) & 0xf0000000ull);

  if (th && uc == &th->fast_uc) {
    memcpy(th->fast_q, dmc.ns.v, sizeof dmc.ns.v);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(fp->vregs, dmc.ns.v, sizeof dmc.ns.v);
    fp->fpsr = dmc.ns.fpsr;
    fp->fpcr = dmc.ns.fpcr;
  }

  uint32_t restored_mask = duc.uc_sigmask & ~kUncatchableDarwinMask;
  if (th) {
    th->on_altstack = (duc.uc_onstack != 0) ? 1 : 0;
    th->guest_sigmask = restored_mask;
  }
  sync_host_sigmask(restored_mask);
  return true;
}

bool guest_signal_is_caught(int dsig) {
  if (dsig < 1 || dsig > 31 || !is_deliverable_darwin_sig(dsig)) return false;
  SigActHold h;
  return g_guest_actions[dsig].handler > 1 && g_guest_actions[dsig].tramp != 0;
}

bool guest_signal_has_pending(ThreadHost* th) {
  uint32_t mask = th ? th->guest_sigmask : 0;
  uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
  uint32_t gl_pend = __atomic_load_n(&g_pending_guest_sigs, __ATOMIC_ACQUIRE);
  return ((th_pend | gl_pend) & ~mask) != 0;
}

bool guest_sigchld_autoreap() {
  return g_sigchld_autoreap.load(std::memory_order_acquire);
}

void guest_signals_set_mask(ThreadHost* th, uint32_t dmask) {
  dmask &= ~kUncatchableDarwinMask;
  if (th) th->guest_sigmask = dmask;
  sync_host_sigmask(dmask);
}

void guest_signals_reset_default(uint32_t dmask) {
  SigActHold h;
  for (int dsig : kDeliverableDarwinSigs) {
    if (!(dmask & (1u << (dsig - 1)))) continue;
    g_guest_actions[dsig] = {};
    if (dsig == 20) {
      g_sigchld_autoreap.store(false, std::memory_order_release);
      g_sigchld_caught.store(false, std::memory_order_release);
    }
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) signal(lsig, SIG_DFL);
  }
}

void guest_signals_on_fork(ThreadHost* th) {
  g_sigact_lock.store(0, std::memory_order_relaxed);
  __atomic_store_n(&g_pending_guest_sigs, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_need_reap_children, 0, __ATOMIC_RELAXED);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    th->pending_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->thread_port_key = 0;
  }
}

void guest_signals_on_exec(ThreadHost* th) {
  {
    SigActHold h;
    for (int dsig = 1; dsig <= 31; ++dsig) {
      if (g_guest_actions[dsig].handler > 1) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        if (is_deliverable_darwin_sig(dsig)) {
          int lsig = proc::darwin_signal_to_linux(dsig);
          if (lsig > 0) signal(lsig, SIG_DFL);
        }
      }
    }
  }
  __atomic_store_n(&g_pending_guest_sigs, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_need_reap_children, 0, __ATOMIC_RELAXED);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    th->pending_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->on_altstack = 0;
    th->altstack_sp = 0;
    th->altstack_size = 0;
    th->altstack_flags = kDarwinSsDisable;
    th->thread_port_key = 0;
  }
}

void install_seccomp() {
  if (!compat::caps().has_seccomp_trap) {
    logf("ikernel: host seccomp trap unavailable; using userspace fast-svc + UDF trap mode");
    return;
  }
  // Trap every syscall whose pc is in [kGuestLo, kGuestHi): the guest's code.
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestLo >> 32), 0, 2),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::guest_hi() >> 32), 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fatal("no_new_privs");
  // TSYNC: every thread of the process gets the filter.
  if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0)
    fatal("seccomp: %s", strerror(errno));
}

// ---- the guest-signal sections of a swap record, for a real swap (phase 3) ------------------

void signals_swap_save(swaprec::Writer& w) {
  {
    SigActHold hold;
    sig_save(w);
  }
  contexts_save(w, nullptr);
  tls_save(w);
}

bool signals_swap_load(const uint8_t* rec, size_t n, char* why, size_t len, SwapThreads* threads) {
  swaprec::Reader r(rec, n);
  {
    SigActHold hold;
    uint32_t pending;
    uint8_t reap;
    bool autoreap, caught;
    if (!r.open(swaprec::tag("SIGS")) || !r.get(g_guest_actions) || !r.get(g_pending_siginfo) ||
        !r.get(g_pending_sender_pid) || !r.get(pending) || !r.get(reap) || !r.get(autoreap) || !r.get(caught)) {
      snprintf(why, len, "SIGS unreadable");
      return false;
    }
    __atomic_store_n(&g_pending_guest_sigs, pending, __ATOMIC_RELEASE);
    __atomic_store_n(&g_need_reap_children, reap, __ATOMIC_RELEASE);
    g_sigchld_autoreap.store(autoreap);
    g_sigchld_caught.store(caught);
  }
  // The threads: read here and kept for the restore, which recreates them.
  int32_t nthreads, dormant_n;
  if (!r.open(swaprec::tag("THRD")) || !r.get(nthreads) || !r.get(dormant_n) || nthreads < 0 ||
      nthreads > static_cast<int32_t>(std::size(g_live))) {
    snprintf(why, len, "THRD unreadable");
    return false;
  }
  if (threads) {
    threads->standing = nthreads;
    threads->dormant = dormant_n;
  }
  for (int32_t k = 0; k < nthreads; ++k) {
    ThreadRec t;
    if (!r.get(t)) {
      snprintf(why, len, "THRD thread %d unreadable", k);
      return false;
    }
    if (threads && !t.has_fp) ++threads->without_fp;
  }
  uint32_t plen;
  int32_t ntls;
  char cwd[path::kMax];
  if (!r.open(swaprec::tag("TTLS")) || !r.get(plen) || plen >= sizeof cwd || !r.get(cwd, plen) || !r.get(ntls) ||
      ntls != nthreads) {
    snprintf(why, len, "TTLS unreadable");
    return false;
  }
  for (int32_t k = 0; k < ntls; ++k) {
    TlsRec t;
    std::string c;
    if (!r.get(t) || t.cwd_len >= path::kMax) {
      snprintf(why, len, "TTLS thread %d unreadable", k);
      return false;
    }
    c.resize(t.cwd_len);
    if (!r.get(c.data(), t.cwd_len)) {
      snprintf(why, len, "TTLS thread %d unreadable", k);
      return false;
    }
  }
  return true;
}

// ---- a restored process's threads (swap_in.cpp) -------------------------------------------
//
// Each standing thread of the record comes back as a new host thread: thread_prepare, the
// ThreadHost state and thread-local state as recorded, then a signal to itself whose handler
// writes the recorded context into the signal frame, every register, FP/SIMD included, so that
// the kernel's rt_sigreturn puts the thread back where it stood. (entry.S's way in loads only
// a call's registers, and its fast-svc return half leaves x17 for the branch.)

namespace {

struct Resume {
  ThreadRec t;
  TlsRec l;
  std::string cwd;
};
thread_local const Resume* t_resume = nullptr;

void* resume_main(void* arg) {
  const auto* r = static_cast<const Resume*>(arg);  // the thread's for good: it never returns here
  ThreadHost* th = thread_prepare();
  guest_signals_set_mask(th, r->t.guest_sigmask);
  th->thread_port_key = r->t.thread_port_key;
  th->reply_port = r->t.reply_port;
  th->tsd = r->t.tsd;
  th->pending_sigs = r->t.pending_sigs;
  th->sigsuspend_restore_mask = r->t.sigsuspend_restore_mask;
  th->sigsuspend_temp_mask = r->t.sigsuspend_temp_mask;
  th->has_sigsuspend_restore = r->t.has_sigsuspend_restore;
  th->on_altstack = r->t.on_altstack;
  th->can_restart = r->t.can_restart;
  th->swap_keep_changes = r->t.swap_keep_changes;
  th->altstack_flags = r->t.altstack_flags;
  th->swap_wl_knote = r->t.swap_wl_knote;
  th->swap_wl_token = r->t.swap_wl_token;
  th->altstack_sp = r->t.altstack_sp;
  th->altstack_size = r->t.altstack_size;
  th->restart_pc = r->t.restart_pc;
  th->restart_x0 = r->t.restart_x0;
  th->restart_x16 = r->t.restart_x16;
  th->restart_pstate = r->t.restart_pstate;
  *static_cast<std::string*>(th->tl_cwd) = r->cwd;
  *th->tl_assumed_by = r->l.assumed_by;
  *static_cast<proc::Cred*>(th->tl_cred) = r->l.cred;
  memcpy(th->tl_iopol, r->l.iopol, sizeof r->l.iopol);
  if (r->l.worker) *th->tl_worker = threads::worker_adopt(r->l.w);
  __atomic_store_n(&th->thread_port, r->t.thread_port, __ATOMIC_RELEASE);
  logf("ikernel: restore: thread %d (was %d, port %#x%s) resumes at pc %#llx sp %#llx lr %#llx x16 %lld x0 %#llx%s",
       th->host_tid, r->t.host_tid, r->t.thread_port, r->l.worker ? ", a workqueue thread" : "",
       (unsigned long long)r->t.pc, (unsigned long long)r->t.sp, (unsigned long long)r->t.regs[30],
       (long long)r->t.regs[16], (unsigned long long)r->t.regs[0], r->t.fast ? " (fast call)" : "");
  t_resume = r;
  syscall(SYS_tgkill, getpid(), static_cast<pid_t>(syscall(SYS_gettid)), kResumeSignal);
  logf("ikernel: restore: thread %d did not resume", th->host_tid);  // (not reached)
  for (;;) pause();
}

}  // namespace

// Not through idroid_signal_entry, which puts back the TPIDR_EL0 it found: this handler runs on
// a host thread in host code and ends by making TPIDR_EL0 the thread's ThreadHost, as guest
// code has it, for rt_sigreturn (which does not touch it) to return into the guest.
void resume_entry(int, siginfo_t*, void* ctx) {
  const Resume* r = t_resume;
  ThreadHost* th = g_tls_th;
  if (!r || !th) return;
  auto* uc = static_cast<ucontext_t*>(ctx);
  auto& m = uc->uc_mcontext;
  memcpy(m.regs, r->t.regs, sizeof r->t.regs);
  m.sp = r->t.sp;
  m.pc = r->t.pc;
  m.pstate = (m.pstate & ~0xf0000000ull) | (r->t.pstate & 0xf0000000ull);  // the flags; EL0 as it is
  if (fpsimd_context* fp = find_fpsimd(m); fp && r->t.has_fp) {
    memcpy(fp->vregs, r->t.q, sizeof r->t.q);
    fp->fpsr = r->t.fpsr;
    fp->fpcr = r->t.fpcr;
  }
  t_resume = nullptr;
  asm volatile("msr tpidr_el0, %0" ::"r"(th) : "memory");
}

int swap_recreate_threads(const uint8_t* rec, size_t n, int32_t leader_tid, void** here, char* why, size_t len) {
  *here = nullptr;
  swaprec::Reader r(rec, n);
  int32_t nthreads, dormant_n;
  if (!r.open(swaprec::tag("THRD")) || !r.get(nthreads) || !r.get(dormant_n) || nthreads < 0 ||
      nthreads > static_cast<int32_t>(std::size(g_live))) {
    snprintf(why, len, "THRD unreadable");
    return -1;
  }
  std::vector<Resume*> rs;
  for (int32_t k = 0; k < nthreads; ++k) {
    auto* x = new Resume;
    if (!r.get(x->t)) {
      snprintf(why, len, "THRD thread %d unreadable", k);
      return -1;
    }
    rs.push_back(x);
  }
  swaprec::Reader l(rec, n);
  uint32_t plen;
  int32_t ntls;
  char pcwd[path::kMax];
  if (!l.open(swaprec::tag("TTLS")) || !l.get(plen) || plen >= sizeof pcwd || !l.get(pcwd, plen) || !l.get(ntls) ||
      ntls != nthreads) {
    snprintf(why, len, "TTLS unreadable");
    return -1;
  }
  for (int32_t k = 0; k < ntls; ++k) {
    TlsRec t;
    if (!l.get(t) || t.cwd_len >= path::kMax) {
      snprintf(why, len, "TTLS thread %d unreadable", k);
      return -1;
    }
    std::string c(t.cwd_len, '\0');
    if (!l.get(c.data(), t.cwd_len)) {
      snprintf(why, len, "TTLS thread %d unreadable", k);
      return -1;
    }
    for (Resume* x : rs)
      if (x->t.host_tid == t.host_tid) x->l = t, x->cwd = std::move(c);
  }
  // The thread that was the process's first (its main thread) resumes on the caller, which is
  // the restored process's first thread: a process whose first thread has exited reads empty
  // in /proc/<pid>/maps and smaps, and the caller has no signal stack of the kernel's.
  Resume* first = nullptr;
  for (Resume* x : rs)
    if (x->t.host_tid == leader_tid) first = x;
  if (!first && !rs.empty()) first = rs[0];
  *here = first;
  int made = first ? 1 : 0;
  for (Resume* x : rs) {
    if (x == first) continue;
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (create_host_thread(&t, &attr, resume_main, x) == 0) ++made;
    pthread_attr_destroy(&attr);
  }
  return made;
}

// A restore child, before any thread starts: the thread table is launchd's process's, whose
// threads are not here (cleared later, it lost a workqueue thread a resumed helper had started).
void swap_forget_threads() {
  for (auto& slot : g_live) slot.store(nullptr, std::memory_order_relaxed);
}

void swap_resume_here(void* first) {
  resume_main(first);
  __builtin_unreachable();
}

// The host side of every guest disposition, as a restored process's record has them.
void swap_reinstall_dispositions() {
  SigActHold hold;
  for (int dsig = 1; dsig <= 31; ++dsig) install_host_disposition(dsig, g_guest_actions[dsig]);
}

}  // namespace idroid

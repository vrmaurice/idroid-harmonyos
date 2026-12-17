// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>
#include <pthread.h>
#include <ucontext.h>

namespace idroid {

// At the base of every guest thread's 256 KiB-aligned alternate signal stack.
// [base, base + kAltStackOffset) sits below sigaltstack so signals can never overwrite
// the fast-svc scratch/context area even during the stack switch back to guest code.
struct ThreadHost {
  static constexpr uint64_t kMagic = 0x524f4944;  // "DIOR"
  static constexpr uint64_t kStackSize = 0x40000;
  static constexpr uint64_t kAltStackOffset = 0x2000;
  uint64_t magic;       // +0
  uint64_t host_x18;    // +8
  uint64_t tsd;         // +16: guest thread pointer (TPIDRRO_EL0 as the guest sees it)
  uint32_t thread_port; // +24
  uint32_t reply_port;  // +28
  uint64_t guest_tid;   // +32
  int32_t host_tid;     // +40
  int32_t in_handler;   // +44
  uint64_t host_tpidr;  // +48: bionic's TLS (entry.S)
  ucontext_t* in_call;  // +56: the guest's registers while the thread is in a system call, else null
  uint64_t tmp_x15;     // +64: fast-svc scratch for guest x15 (entry.S / trampoline)
  uint64_t tmp_x16;     // +72: fast-svc scratch for guest x16 (entry.S / trampoline)
  uint32_t pending_sigs;   // +80: per-thread pending Darwin signals (checked in entry.S)
  uint32_t guest_sigmask;  // +84: per-thread blocked Darwin signals (checked in entry.S)
  int32_t suspend_count;   // +88: Mach thread_suspend outstanding count (checked in entry.S)
  uint32_t traps;          // +92: how many it has made (trap.cpp: when to look at the quiescent counter)
  alignas(16) uint64_t fast_q[64];  // +96: saved guest q0..q31 (512 bytes)
  alignas(16) ucontext_t fast_uc;   // +608: guest register frame for userspace fast svc
  // Mach thread_suspend completion state from another thread of the process: whether the
  // thread stands still for suspends, with the guest registers it stands with. Futex words.
  int32_t stopped;
  ucontext_t* stopped_uc;
  int32_t call_state;  // 1 in a system call, 2 once a suspender took the call's registers
  // Per-thread guest POSIX signal state (Darwin 32-bit signal masks, bit dsig-1).
  uint32_t sigsuspend_restore_mask;
  uint32_t sigsuspend_temp_mask;
  uint8_t has_sigsuspend_restore;
  uint8_t on_altstack;
  uint8_t _sig_pad[2];
  uint64_t altstack_sp;
  uint64_t altstack_size;
  int32_t altstack_flags;
  uint8_t can_restart;
  uint8_t _altstack_pad[3];
  uint64_t restart_pc;
  uint64_t restart_x0;
  uint64_t restart_x16;
  uint64_t restart_pstate;
  // Stable IPC key of this thread's kThread port (restores send rights without leaking ports).
  uint64_t thread_port_key;
  // The FP/SIMD status and control registers at the last fast svc: entry.S saves them beside
  // fast_q, and thread_get_state reads both for flavor 17 (ARM_NEON_STATE64).
  uint32_t fast_fpsr;
  uint32_t fast_fpcr;
  // Process swapping (freeze_threads): a freeze asks this thread's blocking call to end
  // (swap_abort), and the call went back to its start to be made again (swap_rewound);
  // swap_frozen: the freeze holds one of suspend_count.
  uint8_t swap_abort;
  uint8_t swap_rewound;
  uint8_t swap_frozen;
  uint8_t swap_keep_changes;  // a kevent_id rewound with its change list (a sync wait ended)
  // A workloop sync wait (NOTE_WL_SYNC_WAIT) that a freeze ended: its knote + 1 and token,
  // so that the call made again goes on with the same wait (kevent.cpp).
  int32_t swap_wl_knote;
  uint32_t swap_wl_token;
  // This thread's thread_local state elsewhere in ikernel, for the swap record (another
  // thread writes and rebuilds it while this one is frozen): its own working directory
  // (path.cpp), the identity it assumed (proc.cpp), its I/O policies (bsd_misc.cpp) and its
  // workqueue worker (threads.cpp). Set by thread_prepare.
  void* tl_cwd;
  int32_t* tl_assumed_by;
  void* tl_cred;
  int32_t* tl_iopol;
  void** tl_worker;
};
static_assert(__builtin_offsetof(ThreadHost, host_x18) == 8);
static_assert(__builtin_offsetof(ThreadHost, host_tpidr) == 48);
static_assert(__builtin_offsetof(ThreadHost, tmp_x15) == 64);
static_assert(__builtin_offsetof(ThreadHost, tmp_x16) == 72);
static_assert(__builtin_offsetof(ThreadHost, pending_sigs) == 80);
static_assert(__builtin_offsetof(ThreadHost, guest_sigmask) == 84);
static_assert(__builtin_offsetof(ThreadHost, suspend_count) == 88);
static_assert(__builtin_offsetof(ThreadHost, fast_q) == 96);
static_assert(__builtin_offsetof(ThreadHost, fast_uc) == 608);
static_assert(__builtin_offsetof(ThreadHost, fast_fpsr) == 5264);
static_assert(__builtin_offsetof(ucontext_t, uc_mcontext) == 176);
static_assert(__builtin_offsetof(mcontext_t, regs) == 8);
static_assert(__builtin_offsetof(mcontext_t, sp) == 256);
static_assert(__builtin_offsetof(mcontext_t, pc) == 264);
static_assert(__builtin_offsetof(mcontext_t, pstate) == 272);
static_assert(sizeof(ThreadHost) <= ThreadHost::kAltStackOffset);

// Sets up the calling host thread to run guest code: alternate stack with its
// ThreadHost, pointer-authentication keys off. Returns the block.
ThreadHost* thread_prepare();
// The calling thread is about to end (pthread_exit follows): its block may be reused once
// it is gone.
void thread_retire();
void threads_retired_reset();  // in a forked child
ThreadHost* current_thread();  // valid inside the signal handler

// kill -PWR PID from outside: every thread of the process logs where its guest code is
// (the program counter and the frames' return addresses; in a system call, the call's).
// For a system that has stopped doing something: what each thread waits in.
inline constexpr int kDumpSignal = 30;  // SIGPWR, which no guest signal maps to

// Mach thread_suspend, thread_resume and thread_get_state on a thread of this process named
// by its thread port (in this process's space), as a garbage collector stops the world with
// them (Boehm GC's darwin_stop_world, in Unity's IL2CPP). KERN_* results. A thread suspended
// in guest code stands still in kSuspendSignal's handler; one in a system call stands with the
// call's guest registers and stops where the call returns to guest code, so it never stops
// inside the kernel holding a lock.
inline constexpr int kSuspendSignal = 63;  // a real-time signal no guest signal maps to

// Process swapping, phase 1 (docs/process-swapping-plan.md): stops every guest thread of
// this process where a swap could take it, as Mach thread_suspend does, except that a
// thread blocked in a call gets the call ended (kSwapSignal) and rewound to its start
// (trap.cpp), so that it stands with nothing but guest registers and makes the call again
// once thawed. A call that cannot be rewound keeps the thread from stopping: after
// `timeout_ns` the freeze fails and names it. thaw_threads lets every thread go.
inline constexpr int kSwapSignal = 61;   // ends a blocking call for a freeze (no SA_RESTART)
inline constexpr int kDrillSignal = 62;  // kill -62 PID from outside: freeze, wait, thaw
inline constexpr int kSwapOutSignal = 60;  // kill -60 PID from outside: swap the process out for real
inline constexpr int kResumeSignal = 59;   // a restored process's new thread enters its guest context
struct FreezeResult {
  bool ok;
  int threads;   // guest threads
  int rewound;   // stopped in a blocking call rewound to its start
  int dormant;   // idle workqueue threads and a parked main thread (no guest state to keep)
  int returned;  // stopped where a call returned (it finished on its own) or in guest code
  int blocker_tid;       // when not ok: a thread that did not stop
  long long blocker_call;  // and the call it was in (x16; 0 when in guest code)
  long long took_ns;
};
FreezeResult freeze_threads(long long timeout_ns);
void thaw_threads();
// In a blocking wait: whether a freeze wants the call ended (the wait then returns as
// interrupted: MACH_RCV_INTERRUPTED, KERN_ABORTED or EINTR).
bool swap_abort_requested();
// The calling thread's block when it is a guest thread (null for ikernel's own threads).
ThreadHost* guest_thread();
// The process's drill thread, which answers kDrillSignal (started once per process).
void start_swap_drill();
int thread_suspend_port(uint32_t port);
int thread_resume_port(uint32_t port);
// ARM_THREAD_STATE64 (flavor 6, 68 words) or ARM_THREAD_STATE (1, unified: 70 words) into
// `out` (room for `*count` words); `*count` becomes the words written.
int thread_get_state_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count);
// Mach thread_info on a thread of this process named by its thread port:
// THREAD_BASIC_INFO (3, 10 words), THREAD_IDENTIFIER_INFO (4, 6 words; leaves *count
// unchanged when >= 6, matching XNU), or THREAD_EXTENDED_INFO (5, 28 words). `*count` is
// in/out in 32-bit words.
// User/system CPU times, run_state, suspend_count, thread_id/handle, and pth_name are
// sampled from the host thread; cpu_usage and sleep_time are currently zero placeholders
// and THREAD_EXTENDED_INFO priorities are fixed timeshare defaults (31/31/63).
int thread_info_port(uint32_t port, int32_t flavor, uint32_t* out, uint32_t* count);
// Where a system call returns to guest code: stops there while the thread is suspended.
void stop_if_suspended(ThreadHost* th, ucontext_t* uc);

// Guest POSIX signal disposition, mask, sigsuspend, sigaltstack, and sigreturn.
int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr);
int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr);
int guest_sigsuspend(ThreadHost* th, uint32_t dmask);
int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr);
bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle, int* err_out);
bool guest_signal_is_caught(int dsig);
bool guest_signal_has_pending(ThreadHost* th);
bool guest_sigchld_autoreap();
void guest_signals_set_mask(ThreadHost* th, uint32_t dmask);
void guest_signals_reset_default(uint32_t dmask);
void guest_signals_on_fork(ThreadHost* th);
void guest_signals_on_exec(ThreadHost* th);

// pthread_create for every thread of the kernel's: it starts with kDumpSignal blocked (a
// thread that will run guest code takes it in thread_prepare).
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg);

// Installs the signal handlers (process-wide) and the seccomp filter that traps every
// `svc` issued from the guest range (inherited by new threads and forks).
void install_signal_handlers();
// --probe ADDR[:HITS[:REG:OFF[:OFF2]]] (hex address and offsets): log the registers when guest code reaches ADDR (in the programs
// --only names, or all). probes_arm() plants them once the image is mapped.
// Logs the return addresses of the guest frames from the frame record at fp outwards.
void log_guest_frames(uint64_t fp);
// Logs the reasons the process's libraries left for the crash reporter (their __crash_info).
void log_crash_messages();
void probe_add(uint64_t addr, int hits, int reg = -1, int64_t off = 0, int64_t off2 = INT64_MIN);
void probes_arm();
void poke_add(uint64_t addr, uint32_t insn);
void probes_enable(bool on);
bool probes_configured();
extern uint32_t g_probe_after;
void probe_tick();  // every trap: arms the probes at the program's 2000th
void install_seccomp();

// A new program: its counts of recovered calls start again (exec maps a written cache again).
void fpac_after_exec();

// The guest-signal sections of a swap record (SIGS, THRD, TTLS), for a real swap. The load
// puts back dispositions and pending signals and reads the threads (a restore recreates them).
namespace swaprec { class Writer; }
struct SwapThreads {
  int standing = 0, dormant = 0, without_fp = 0;
};
void signals_swap_save(swaprec::Writer& w);
bool signals_swap_load(const uint8_t* rec, size_t n, char* why, size_t len, SwapThreads* threads);
// A restored process: its standing threads come back where they stood (how many started, or -1
// with `why`), and the host side of its guest signal dispositions.
// `here`: the thread the caller resumes itself (swap_resume_here), the one whose host tid was
// leader_tid if there is one; the count includes it.
int swap_recreate_threads(const uint8_t* rec, size_t n, int32_t leader_tid, void** here, char* why, size_t len);
[[noreturn]] void swap_resume_here(void* first);
void swap_forget_threads();
void swap_reinstall_dispositions();

}  // namespace idroid

// regs: x0..x7, sp, pc, x18
extern "C" void idroid_enter_guest_regs(const uint64_t* regs) __attribute__((noreturn));
// Userspace fast-svc entry jumped to from rewritten svc #0x80 trampolines (entry.S).
extern "C" void idroid_fast_svc_entry();
// Store one word at a checked guest address, returning -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_store32(void* addr, uint32_t value);
// Fault-contained 32-bit atomic compare-exchange on aligned guest memory (entry.S).
// Returns 1 on swap, 0 on mismatch (*expected updated), -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t desired);
extern "C" char idroid_guest_word_fault_lo[];
extern "C" char idroid_guest_word_fault_hi[];
extern "C" char idroid_guest_word_recover[];

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace idroid::compat {

// Synthetic ARM64 permanently-undefined instruction (UDF #0x7F80) used to trap
// guest `svc #0x80` instructions via SIGILL on hosts where SECCOMP_RET_TRAP is
// unavailable or a no-op (e.g., HarmonyOS NEXT / DroiTong). Bit 15 is 0 so it
// never collides with isa_compat's SoftPacga UDF encoding (0x8000..0xFFFF).
inline constexpr uint32_t kSvcTrapUdf = 0x00007F80u;

struct HostCaps {
  bool initialized = false;
  // Live hardware probe of Address PAuth (`pacia`).
  bool has_hw_address_pauth = false;
  // Whether PR_PAC_SET_ENABLED_KEYS(0) succeeds (Linux 5.13+ / Android 5.10 GKI).
  bool has_pac_key_ctl = false;
  // True on ARMv8.6+ FEAT_FPAC CPUs (e.g., Kirin 9020) when hardware Address PAuth
  // keys are active and cannot be disabled via prctl(60), AND `autia` on an unsigned
  // pointer traps deterministically with SIGILL (ILL_ILLOPN) instead of silently
  // corrupting pointers. Enables proactive PAC + HINT-PAC stripping with FPAC
  // emulation fallback for unmodified code (such as libcorecrypto).
  bool has_fpac_trap = false;
  // Whether SECCOMP_SET_MODE_FILTER + SECCOMP_RET_TRAP actually delivers SIGSYS
  // on guest `svc #0x80`. When false, ikernel uses userspace fast-svc trampolines
  // plus kSvcTrapUdf (SIGILL) rewriting for all remaining `svc #0x80` sites.
  bool has_seccomp_trap = true;
  // Whether repeated recvmsg(..., MSG_PEEK) on AF_UNIX SOCK_SEQPACKET keeps
  // delivering SCM_RIGHTS. When false, fileport falls back to atomic dequeue + requeue.
  bool has_scm_rights_peek = true;

  // True when guest code must have non-HINT Address PAuth instructions rewritten
  // to plain forms (either CPU lacks PAuth, or kernel lacks PR_PAC_SET_ENABLED_KEYS).
  bool need_strip_pauth() const { return !has_hw_address_pauth || !has_pac_key_ctl; }
  // True when hardware Address PAuth keys remain active (so HINT-space PACIASP/PACIBSP/
  // AUTIASP/AUTIBSP would sign/authenticate LR if not rewritten to NOP).
  bool need_strip_hint_pauth() const { return has_hw_address_pauth && !has_pac_key_ctl; }
};

// Probes runtime kernel/ISA capabilities once before any guest forks.
// Safe to call multiple times (no-op after first call).
void init_caps();

// Returns the cached host capability table (auto-initializes if needed).
const HostCaps& caps();

// Fast CLI check (`ikernel --check-caps`) used by SetupActivity / HostCapabilities
// to verify real kernel/ISA/VM/IPC/fork capabilities rather than relying solely on
// uname strings, /proc/cpuinfo text, or Android-only Settings flags.
int run_check_caps();

}  // namespace idroid::compat

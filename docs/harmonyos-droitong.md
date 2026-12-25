<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# HarmonyOS NEXT / DroiTong Compatibility Port — Technical Architecture & Modifications

## 1. Objective & Design Constraints

Enable unmodified iOS (tested on **iOS 27.2.1 / 24B156**) to prepare, boot, and run inside **HarmonyOS NEXT's DroiTong** Android compatibility container (`anco_hmos`) without requiring a conventional Android installation.

Strict engineering rules followed throughout:
1. **Verify empirically before assuming:** Every kernel/container behavior was probed directly on hardware before writing workarounds.
2. **Never silently bypass kernel checks:** Distinguish genuinely missing functionality from incorrectly detected functionality, and report degraded/constrained modes honestly in Setup UI and logs.
3. **Zero regressions on standard Android:** Every HarmonyOS/DroiTong fallback is gated behind runtime capability flags detected at startup (`compat::caps()` / `HostCapabilities`), leaving standard Android devices on the exact unmodified fast path.
4. **Minimal architectural footprint:** Reuse upstream `ikernel`, `fwprep`, and Android panel primitives wherever possible.

---

## 2. Target Device & Empirical Host Profile

Empirically measured on **Huawei Pura X (`VDE-AL10` / `HWVDE`)** across 5 host-probe runs:

| Property | Measured Value |
| --- | --- |
| OS / Container | HarmonyOS 7.0.0.111 SP12 + DroiTong (`anco_hmos`, exposing Android 16 / API 36) |
| SoC / CPU | HiSilicon Kirin 9020 (`aarch64`, 12 logical cores / `ncpu_conf=8`), LSE atomics present |
| GPU | Maleoon 920 (Vulkan 1.3) |
| RAM / Free Storage | 16.4 GB RAM / ~212–222 GB free storage |
| Kernel | Linux 6.6.98 `aarch64` (39-bit user VA: `[0, 512 GiB)`) |

### Empirical Compatibility Matrix (Missing vs. Misdetected Features)

| Subsystem | Standard Android | Huawei Pura X (HarmonyOS NEXT + DroiTong) | Classification & Resolution |
| --- | --- | --- | --- |
| **Virtual Address Layout (39-bit VA)** | PIE loads low or above guest range; `MAP_FIXED_NOREPLACE` returns `EEXIST` on collision | Default PIE/Scudo maps inside guest VA `[0x100000000, 0x4000000000)`. HarmonyOS maps `[vdso]`/`brk` in `[256 GiB, 320 GiB)` and returns **`EFAULT` (14)** instead of `EEXIST` (17) when `MAP_FIXED_NOREPLACE` collides with `[vdso]`. | **Different host behavior:** Link `ikernel` at `0x4000000000` (256 GiB), wrap `mmap`/`mmap64` to place >=64 MiB Scudo arenas in `[0x5400000000, 0x7000000000)` (`[336 GiB, 448 GiB)`) with `EEXIST`/`EFAULT`/`EINVAL` retry, and carve host holes in `vm::reserve_all()`. |
| **Syscall Interception (`SECCOMP_RET_TRAP`)** | `prctl(PR_SET_SECCOMP)` + `SECCOMP_RET_TRAP` catches guest `svc #0x80` | Container seccomp policy prevents `SECCOMP_RET_TRAP` installation (`seccomp_trap=0`). | **Missing host feature:** Rewrite guest `svc #0x80` via `fast-svc` + `UDF #0x7F80` (`SIGILL` -> `trap::dispatch`) when `!has_seccomp_trap`. |
| **Pointer Authentication (`paca` / `FEAT_FPAC`)** | `PR_PAC_SET_ENABLED_KEYS` (Linux 5.13+) disables hardware PAC keys | `HWCAP_PACA=1`, `PR_PAC_SET_ENABLED_KEYS` fails (`pac_ctl=0`), and Kirin 9020 has **ARMv8.6 `FEAT_FPAC` without `FEAT_FPACCOMBINE`**: `AUT*` traps `SIGILL/ILL_ILLOPN`, while `BLRAA`/`BRAA`/`RETAA`/`RETAB` on unsigned pointers poison bits 54:53 and fault `SIGSEGV` on instruction fetch! | **Missing prctl + active hardware PAC:** Proactively strip all 13 ARMv8.3 HINT-space PAC instructions in `fwprep` (post-`codePatches`!) and `loader.cpp`; strip PAC tag bits on `ILL_ILLOPN` traps in `isa_compat.cpp`; recover PAC-poisoned non-canonical instruction-fetch `SIGSEGV`s (e.g., unmodified `libcorecrypto.dylib` for `FIPS_POST`) in `signals.cpp`. |
| **Mach Fileport Passing (`SCM_RIGHTS` + `MSG_PEEK`)** | `recvmsg(..., MSG_PEEK)` peeks shared fd without consuming it | HarmonyOS/DroiTong `recvmsg(MSG_PEEK)` drops/breaks `SCM_RIGHTS` ancillary fds (`scm_peek=0`). | **Broken host syscall flag:** When `!has_scm_rights_peek`, `fileport.cpp` atomically dequeues and re-enqueues the fd under `table->lock`. |
| **Vulkan GPU (`Maleoon 920`)** | Vulkan 1.3 with `shaderInt64` required by `metal2vulkan` | Passes almost all Vulkan 1.3 features, lacks `shaderOutputLayer`, `maxComputeWorkGroupInvocations=512` (vs 1024), and **`VkPhysicalDeviceFeatures.shaderInt64 = false`** (hard requirement for `PhysicalStorageBuffer64` / `OpTypeInt 64` / `OpConvertUToPtr`). No Mesa driver exists for Maleoon 920. | Since 2026-12-25 `gpu-host --adapt` rewrites 64-bit integers as 32-bit pairs (`gpu/host/spirv_int64.h`), and iOS's whole screen draws on the GPU. Without the GPU parts in the package, or after two GPU boots in a row that never reach the Home Screen, CPU rendering (`idroid-cpu` overlay + `CA_DISABLE_ASYNCHRONOUS=1`). |
| **Android 16 Phantom Process Limit (`MAX_PHANTOM_PROCESSES = 32`)** | User disables via Developer Options or `adb shell device_config` | `SDK_INT = 36`, `settings_phantom_global = <null>`, `DEVELOPMENT_SETTINGS_ENABLED = -1` (sealed container — no Developer Options or ADB). System-wide 32-process `PhantomProcessList` sweeps every ~20–30 s and `SIGKILL`s `launchd` (status 137) whenever live processes cross ~30–32. | **Active container limit:** Modular `CONSTRAINED` process-budget mode (`fwprep job -constrained-procs` + `ikernel --max-procs 27` with serialized `SpawnGateGuard` hard cap `29`). |
| **Bionic Static `fork()` Concurrency Deadlocks** | Rare on fast standard Android | Under slower CPU-emulated PAC boot in DroiTong, multithreaded `launchd` frequently overlapped `csops()` (`codesign.cpp:g_sig_mu`) and `fopen()` (`shed_under_pressure` / `sysconf(_SC_NPROCESSORS_CONF)` -> Bionic `sglue_mutex`) with `fork_guest()`, causing forked `xpcproxy` children to deadlock permanently in `exec_image()`. | **Upstream concurrency bugs fixed cleanly:** Added `codesign_before_fork()`/`after_fork()`, cached `commpage::ncpu()` single-threaded before first fork, and replaced `fopen("/proc/meminfo")` in `proc.cpp` with raw POSIX `open`/`read`/`close`. |
| **DroiTong Surface / `BLASTBufferQueue` Throttling** | Standard Android tolerates 90 Hz boot redraws | 90 Hz background-thread boot canvas updates flooded HarmonyOS's `SurfaceDelegator` / `BLASTBufferQueue`, freezing the UI after ~40 s; bottom-24dp buttons overlapped HarmonyOS's gesture zone. | **Container UI behavior:** Throttled boot status overlay to 1 Hz on UI thread and moved **Share logs** to top-right (`48dp` top margin). |

---

## 3. Modular Compatibility Layer — File-by-File Documentation

### A. Native Host Probing & Runtime Capability Detection

- **`kernel/compat/host_probe.h` & `kernel/compat/host_probe.cpp`** *(new)*
  - Standalone `ikernel --probe-host` diagnostic suite empirically testing VA layout, `/proc/self/maps`, LSE atomics, hardware PAuth / `FEAT_FPAC`, `PR_PAC_SET_ENABLED_KEYS`, `SECCOMP_RET_TRAP`, `UDF` `SIGILL`, `memfd_create`, cross-fork futex, `SCM_RIGHTS` + `MSG_PEEK`, and process creation.
- **`kernel/compat/host_caps.h` & `kernel/compat/host_caps.cpp`** *(new)*
  - Fast startup runtime detector (`compat::init_caps()`, `compat::caps()`, and `ikernel --check-caps`).
  - Exposes exact boolean capabilities: `has_lse`, `has_hw_address_pauth`, `has_pac_key_ctl`, `has_fpac_trap`, `has_seccomp_trap`, `has_udf_svc_trap`, `has_scm_rights_peek`, `va_ok`, `shm_ok`, `fork_48_ok`, plus helpers `need_strip_hint_pauth()`.
  - Standard Android hosts detect `seccomp_trap=1`, `pac_key_ctl=1`, `scm_peek=1` and bypass every fallback.
- **`app/src/dev/idroid/panel/compat/HostProbe.java` & `HostCapabilities.java`** *(new)*
  - Java wrappers running `libikernel.so --probe-host` (with shareable report dialog) and caching `libikernel.so --check-caps`.
  - `HostCapabilities.usesConstrainedProcessBudget(Context)` returns `true` **only** when `SDK_INT >= 31`, `DEVELOPMENT_SETTINGS_ENABLED < 0` (sealed container without standard Android Developer Options), and `caps.valid`. Standard Android devices always define `DEVELOPMENT_SETTINGS_ENABLED` as `0` or `1`, so they never enter constrained mode.

### B. High-VA Link Base & Scudo `mmap` Wrapping

- **`CMakeLists.txt`**
  - Added `kernel/compat/{host_probe,host_caps,scudo_mmap_wrap}.cpp` to `ikernel`.
  - Set `-Wl,--image-base=0x4000000000` (256 GiB) and `-Wl,--wrap=mmap -Wl,--wrap=mmap64`.
- **`kernel/compat/scudo_mmap_wrap.cpp`** *(new)*
  - Redirects unhinted `>= 64 MiB` anonymous `mmap`/`mmap64` allocations (Scudo primary/secondary regions) into `[0x5400000000, 0x7000000000)` (`[336 GiB, 448 GiB)`), safely above HarmonyOS's `[256 GiB, 320 GiB)` `[vdso]`/`brk` window and below the 39-bit stack ceiling (`512 GiB`).
  - Retries up to 16 random high slots on `EEXIST`, **`EFAULT`** (HarmonyOS `[vdso]` collision error), and `EINVAL`.
- **`kernel/vm.h` & `kernel/vm.cpp`**
  - Added `vm::try_reserve_all()` (non-fatal probe helper) and `g_host_holes[]` hole carving so any residual host mapping inside the guest reservation window is cleanly skipped rather than aborting boot.

### C. Seccomp-Free Syscall Interception (`fast-svc` + `UDF #0x7F80`)

- **`kernel/signals.cpp`**, **`kernel/loader.cpp`**, **`kernel/vm.cpp`**, **`kernel/bsd.cpp`**
  - When `!compat::caps().has_seccomp_trap`:
    - `install_seccomp()` skips installing the seccomp BPF filter and logs userspace `fast-svc + UDF trap mode`.
    - Executable/shared-cache loading rewrites remaining guest `svc #0x80` instructions to `kSvcTrapUdf = 0x00007F80u`.
    - The `SIGILL` handler intercepts `kSvcTrapUdf` and dispatches directly into `trap::dispatch()`.

### D. Active Hardware PAC + ARMv8.6 `FEAT_FPAC` Handling

- **`kernel/plain_forms.h`**
  - Added `Lacks::hint_pac` rewriting all 13 ARMv8.3 HINT-space PAC instructions (`PACIAZ`, `PACIASP`, `PACIBZ`, `PACIBSP`, `AUTIAZ`, `AUTIASP`, `AUTIBZ`, `AUTIBSP`, `XPACLRI`, `PACIA1716`, `PACIB1716`, `AUTIA1716`, `AUTIB1716`) to `NOP`.
- **`kernel/isa_compat.cpp`**
  - On `SIGILL` (`ILL_ILLOPN`) caused by `FEAT_FPAC`, strips PAC tag bits (`& 0x0000007FFFFFFFFFull`) from `Xd` on `AUT*` instructions, emulates HINT-space PAC, `BRAA`/`BLRAA`/`RETAA`/`RETAB`, and `LDRAA`/`LDRAB`.
- **`kernel/signals.cpp`**
  - Recovers PAC-poisoned non-canonical instruction-fetch `SIGSEGV`s from unmodified binaries such as `libcorecrypto.dylib` (which must remain byte-for-byte untouched so `FIPS_POST` passes): when `has_hw_address_pauth && !has_pac_key_ctl`, `!vm::in_guest(pc)` with `vm::in_guest(sp)`, fault address matches PC (ignoring TBI byte), and the stripped canonical PC (`pc & 0x0000007FFFFFFFFFull`) is valid readable guest memory (`process_vm_readv`), resumes execution at `stripped_pc`.
  - Also fixed `log_guest_frames()` to read guest frame pointers via `read_guest()` (`process_vm_readv`) instead of raw dereferencing, and added safe 12-frame `log_host_frames()` on `SIGPWR` for root-cause deadlock diagnostics.
- **`kernel/loader.h`**, **`kernel/loader.cpp`**, **`kernel/commpage.cpp`**, **`kernel/bsd_sysctl.cpp`**
  - Advertises PAuth/commpage capabilities consistent with software PAC handling and applies `rewrite_pauth_image()` when `compat::caps().need_strip_hint_pauth()`.
- **`tools/fwprep/pauth_linux_arm64.go`**, **`tools/fwprep/pauth_other.go`**, **`tools/fwprep/cache.go`**, **`tools/fwprep/data.go`**, **`tools/fwprep/install.go`**
  - Separated `Options.NoHintPac` (active only when `HWCAP_PACA=1` and `PR_PAC_SET_ENABLED_KEYS` fails).
  - Runs `stripHintPacCache(dir)` **after** `patchCache` and `saveRestoreFiles` so upstream `codePatches` (which match `PACIBSP` `0xD503237F` and verify SHA-256 sums) pass unmodified on all platforms.

### E. Fileport `MSG_PEEK` Fallback

- **`kernel/fileport.cpp`**
  - When `!compat::caps().has_scm_rights_peek`, `peek_shared_file()` atomically receives the `SCM_RIGHTS` fd without `MSG_PEEK` and immediately re-enqueues it onto the Unix socket under `table->lock`, preserving exact peek semantics.

### F. Upstream Fork-Concurrency Deadlock Fixes

- **`kernel/codesign.cpp`**, **`kernel/trap.h`**, **`kernel/proc.cpp`**
  - Added `trap::codesign_before_fork()` / `trap::codesign_after_fork()` locking `g_sig_mu` across `::fork()` inside `fork_guest()`.
- **`kernel/commpage.h`**, **`kernel/commpage.cpp`**, **`kernel/main.cpp`**, **`kernel/bsd_sysctl.cpp`**, **`kernel/mig.cpp`**, **`kernel/proc.cpp`**
  - Cached host CPU count once single-threaded at startup (`commpage::ncpu()`) before any threads/forks exist, and replaced `fopen("/proc/meminfo")` in `proc.cpp` (`host_mem_available_bytes` and `shed_under_pressure`) with raw POSIX `open`/`read`/`close`.
  - Eliminated a Bionic static-`libc.a` deadlock where `fork()` did not synchronize `stdio`'s `sglue_mutex`, causing `commpage::install() -> sysconf(_SC_NPROCESSORS_CONF) -> fopen64() -> __sfp()` to deadlock ~10% of forked `xpcproxy` children permanently.

### G. Constrained 32-Process-Budget Mode (DroiTong Container)

- **`tools/fwprep/launchd.go` & `tools/fwprep/launchd_test.go`**
  - Added `fwprep job -constrained-procs` (stamp `constrained-v4`, auto-re-pruning cleanly from `launchd.plist.orig` on existing roots; zero change when flag is omitted).
  - Demotes 18 non-essential eager daemons from `launchdCoreKeepLabels` (keeping `MachServices` intact for on-demand launch), omits eager `dev.idroid.location` (saving `idroid-location` + `locationd`), drops `KeepAlive` on `dev.idroid.installd`, and disables 15 pure background/hardware-absent daemons (`nanoregistryd`, `nanoregistrylaunchd`, `dasd`, `BookDataStore`, `geod`, `locationd`, `timed`, `logd_helper`, `fseventsd`, `appprotectiond`, `cameracaptured`, `donotdisturbd`, `liveactivitiesd`, `mediaremoted`, `symptomsd-diag`) while keeping retry-looping daemons (`bluetoothd`, `wifid`, `PerfPowerServices`, `biometrickitd`, `audiomxd`) enabled on-demand.
  - Covered by Go unit test `TestConstrainedProcsPrune`.
- **`kernel/proc.h`**, **`kernel/proc.cpp`**, **`kernel/main.cpp`**
  - Added `--max-procs N` (default `0` = disabled on standard Android).
  - Added serialized `SpawnGateGuard` + `ensure_proc_budget_before_spawn()` enforcing a hard live-process ceiling of `max_procs + 2` (`29` when `max_procs = 27`, strictly below Android's 32-process `PhantomProcessList` limit) across concurrent `launchd` worker threads.
  - Added tiered process shedding (`shed_for_proc_budget`) with protected minimal core set, Tier 0 (`.appex/`), Tier 1 (deferrable background daemons), Tier 2 (restartable secondary daemons), and Tier 3 (first-boot migration chain with 45–90 s protection).
  - Added `check_stalled_xpcproxy()` diagnostic/watchdog for any `xpcproxy` stuck >12 s.

### H. Android Panel Setup, Boot Telemetry & Diagnostics

- **`app/src/dev/idroid/panel/Setup.java` & `SetupActivity.java`**
  - Uses `HostCapabilities` to validate native kernel readiness (reporting exact missing capabilities on failure), introduces `Setup.Phantom.CONSTRAINED` (shown honestly in AMBER on Step 3), and adds **Host compatibility probe** + **Share logs** buttons on Setup steps.
- **`app/src/dev/idroid/panel/GuestFiles.java` & `Kernel.java`**
  - Automatically passes `-constrained-procs` to `fwprep job` and `--max-procs 27` to `ikernel` when `Setup.phantom(c) == Setup.Phantom.CONSTRAINED`.
  - Rotates `ikernel.log` -> `ikernel.prev.log` before each boot and adds `Kernel.exitStatus()`.
- **`app/src/dev/idroid/panel/MainActivity.java` & `PanelView.java`**
  - Adds a 1 Hz UI-thread boot progress overlay (elapsed timer, live `libikernel.so` count, `ikernel.log` tail) and top-right **Share logs** button (auto-hides once iOS renders frames), eliminating the 90 Hz `BLASTBufferQueue` freeze.
- **`app/src/dev/idroid/panel/LogShare.java`**, **`ExitReport.java`**, **`SettingsActivity.java`**
  - Captures `ikernel.prev.log`, live `proc_dump.txt` (via `SIGPWR`), `Process budget` mode, `ExitReport.lastSummary()`, and `ActivityManager.getHistoricalProcessExitReasons()`.

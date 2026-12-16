<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# HarmonyOS NEXT / DroiTong Port — Chronological Progress & Debug Log

Target device: **Huawei Pura X (`VDE-AL10` / `HWVDE`)**, Kirin 9020, HarmonyOS 7.0.0.111 SP12, 16 GB RAM, DroiTong (`anco_hmos`, Android 16 / API 36, Linux 6.6.98 `aarch64`), running unmodified **iOS 27.2.1 (24B156)**.

---

## Milestones Achieved

1. **Empirical Host Probing (Probe Rounds 1–5):** Verified every kernel/container capability on real hardware instead of assuming behavior (`va_ok`, `seccomp_trap=0`, `pac_ctl=0`, `fpac=1`, `scm_peek=0`, Maleoon 920 Vulkan limits).
2. **Setup Step 1 ("This device") Green:** High-VA link base (`0x4000000000`) + Scudo `mmap`/`mmap64` redirection (`[336 GiB, 448 GiB)` with `EFAULT` retry) achieved `guest_overlaps=0` and `va_ok=1`.
3. **Full Offline Toolchain & Bootable APK Built:** Built `libikernel.so`, `libfwprep.so` (Go 1.26.0 cached in `build/gocache`), `libgpuhost.so` / `libreims_vgpu.so` (Rust `nightly-2026-11-03` + `RVG_COMMITTED_METALLIBS=1`), and all iOS guest daemons (`iDroidAudio.driver`, `idroid-dns`, `idroid-installd`, `idroid-location`).
4. **GPU Investigation Completed:** Confirmed Maleoon 920 Vulkan 1.3 lacks `VkPhysicalDeviceFeatures.shaderInt64` (hard requirement in `metal2vulkan`) and has no Mesa driver -> CPU rendering path (`idroid-cpu` + `CA_DISABLE_ASYNCHRONOUS=1`) cleanly selected.
5. **10.8 GB iOS 27.2.1 Firmware Prepared & APFS Data Volume Formatted:** Fixed Kirin 9020 `FEAT_FPAC` (without `FEAT_FPACCOMBINE`) PAC-poisoned instruction-fetch `SIGSEGV` in `libcorecrypto.dylib`; `/sbin/newfs_apfs` formatted `disk0s1` cleanly (`fwprep: data took 15.618s`).
6. **`/sbin/launchd` (PID 1) & Core iOS 27.2.1 Stack Booted:** `Obliterator`, `MSUEarlyBootTask`, `MobileAssetEarlyBootTask`, and **`FIPS_POST` in `libcorecrypto.dylib` all PASSED** with zero iOS crashes.
7. **DroiTong UI Freeze Fixed:** Eliminated 90 Hz `BLASTBufferQueue` flooding on boot screen; added live 1 Hz boot telemetry, top-right **Share logs** button, `ikernel.prev.log` rotation, and `SIGPWR` live process/stack dumps.
8. **Android 16 `PhantomProcessList` (`SIGKILL` / status 137) Defeated:** Diagnosed `launchd` getting `SIGKILL`ed at 26–75 s whenever concurrent `libikernel.so` processes hit `30+`; defeated permanently with `-constrained-procs` + serialized `SpawnGateGuard` (`hard_cap = 29`) -> `launchd` now survives 5–7+ minutes continuously with **zero `SIGKILL`s**.
9. **Bionic Static-`fork()` `xpcproxy` Deadlocks Eliminated (57 -> 0):** Captured the exact 11-frame host stack trace (`commpage::install() -> sysconf(_SC_NPROCESSORS_CONF) -> fopen64 -> __sfp -> sglue_mutex`) and `codesign.cpp:g_sig_mu`; fixed both -> **zero `stalled xpcproxy` deadlocks**.
10. **iOS 27.2.1 Display, Audio, Input & Late Boot Active:** `backboardd` brings up `panel link` and renders the **real iOS Apple boot logo** on the Pura X display; `audiomxd` connects `audio link` (`48000 Hz, 2ch, 16-bit`) + `volume link`; `installd`, `lsd`, `securityd`, `SpringBoard`, `PosterBoard`, `chronod`, and `InputUI` all start cleanly with **zero iOS crashes**.

---

## Detailed Test Log (`logs1` – `logs13`)

| Run | Date/Time | Result | Root Cause Found | Fix Applied |
| --- | --- | --- | --- | --- |
| **Probes 1–5** | Dec 14–15 | `va_ok=0` -> `va_ok=1` | HarmonyOS maps `[vdso]` in `[256G, 320G)` and returns `EFAULT` on `MAP_FIXED_NOREPLACE` collision. | Moved Scudo high-VA window to `[336G, 448G)` and added `EFAULT` retry (`scudo_mmap_wrap.cpp`). |
| **`logs1`** | Dec 15 10:32 | `newfs_apfs` `SIGSEGV` at `0x441f000187e7aad8`; Maleoon 920 GPU refused | Kirin 9020 has `FEAT_FPAC` without `FEAT_FPACCOMBINE` (poisons PC bits 54:53 in unmodified `libcorecrypto.dylib`); Maleoon 920 lacks `shaderInt64`. | Added PAC-poisoned instruction-fetch `SIGSEGV` recovery (`signals.cpp`) + `AUT*` tag stripping (`isa_compat.cpp`). |
| **`logs2`–`logs4`** | Dec 15 10:49–10:59 | `newfs_apfs` succeeded; boot UI froze after ~40 s; `launchd` died with `status 137` at 26 s | 90 Hz boot redraw flooded `BLASTBufferQueue`; `ikernel.log` overwritten on restart. | 1 Hz UI-thread boot overlay, top-right Share button, `ikernel.prev.log` rotation, `SIGPWR` + `proc_dump.txt`. |
| **`logs5`** | Dec 15 16:26 | `launchd`, `FIPS_POST`, `SpringBoard`, `backboardd`, + 27 daemons started cleanly; `launchd` `SIGKILL` (`status 137`) at 36 s | Android 16 `PhantomProcessList` (`MAX_PHANTOM_PROCESSES = 32`) killed `launchd` as live `libikernel.so` procs crossed 30; `log_guest_frames` faulted `xpcproxy` on `SIGPWR`. | Safe `read_guest` unwind in `signals.cpp`; introduced `Setup.Phantom.CONSTRAINED`, `fwprep job -constrained-procs` (`v1`), and `ikernel --max-procs 26`. |
| **`logs6`** | Dec 15 16:44 | Reached `panel link` (`backboardd` display up!), survived **75 s**; `launchd` `SIGKILL` at 75 s | 4 stuck `xpcproxy` procs + protected `coreauthd`/`cameracaptured` left 0 sheddable victims at 29–30 procs. | Added `codesign_before_fork()`/`after_fork()`; scoped macOS daemons to `identity::mac()`; lowered cap to 24; bumped `constrained-v2`. |
| **`logs7`** | Dec 15 16:56 | `panel link` + `audio link` + `speaker 48kHz` + `volume link` all up; `launchd` `SIGKILL` at 74 s | 7 `launchd` threads called `posix_spawn` simultaneously (`8` concurrent `xpcproxy`), bypassing unsynchronized shed check & jumping `live` from 22 -> 30+. | Added serialized `SpawnGateGuard` + hard spawn ceiling (`max_procs + 2`) counting in-flight slots (`proc.cpp`). |
| **`logs8`** | Dec 15 17:08 | **Apple logo rendered!** `launchd` survived **7 full minutes** with zero `SIGKILL`s; stayed on Apple logo | 23 protected daemons vs `max_procs=24` left only 1 free slot; `shed_for_proc_budget` repeatedly killed `profiled` (79×), `installd` (23×), `MobileInstallationHelperService` (12×), `datamigrator` (4×); 57 `xpcproxy` processes stalled >10 s. | Raised `max_procs` to `27` (`hard_cap = 29`); demoted `mDNSResponder`; disabled 5 background churn daemons (`constrained-v3`); added Tier 3 first-boot protection. |
| **`logs9`** | Dec 15 17:21 | Stalled on "Starting iOS" with only 16 procs | `pid 36` (`logd`'s `xpcproxy`) deadlocked at second 1 inside Bionic `__futex_wait_ex` (`0x4000120694`). | Added 12-frame `log_host_frames()` on `SIGPWR` (`signals.cpp`) + `check_stalled_xpcproxy()` watchdog (`proc.cpp`). |
| **`logs10`** | Dec 15 17:38 | Back to Apple logo; captured exact 11-frame host stack trace of every `xpcproxy` deadlock | **`commpage::install() -> sysconf(_SC_NPROCESSORS_CONF) -> fopen64 -> __sfp -> sglue_mutex` deadlock** across `fork()` (Bionic `fork()` does not lock `sglue_mutex`). | Cached `commpage::ncpu()` single-threaded in `main()`; replaced `fopen("/proc/meminfo")` in `proc.cpp` with raw `open`/`read`/`close`. |
| **`logs11`** | Dec 15 17:48 | **`stalled xpcproxy = 0`!** Zero crashes, zero `SIGKILL`s; still on Apple logo | `audiomxd` (58×), `cameracaptured` (40×), `systemstatusd` (29×), `donotdisturbd` (23×), `liveactivitiesd` (18×), `mediaremoted` (15×) churn-looped; `com.apple.datamigrator` killed 18× at second 15 before finishing. | Disabled `cameracaptured`/`donotdisturbd`/`liveactivitiesd`/`mediaremoted`/`symptomsd-diag` (`constrained-v4`); protected `datamigrator` + `audiomxd` + `systemstatusd`. |
| **`logs12`** | Dec 15 17:59 | Log churn cut 95% (38 KB), `stalled xpcproxy = 0`; hit `hard cap 29` 280× | 23 permanent core + 6 Tier 3 daemons locked for 180 s = all 29 slots un-sheddable, starving the next XPC helper with `EAGAIN`. | Trimmed permanently protected core set from 23 -> 16; moved 10 secondary daemons to Tier 2 (15 s grace); added live-process snapshot logging on `hard cap`. |
| **`logs13`** | Dec 15 18:09 | **Zero crashes, zero `stalled xpcproxy`, zero `SIGKILL`s over 5.5 min.** `installd` finished cleanly! `securityd` + `InputUI` started! Still on Apple logo. | See Current Investigation below. | Next fix planned below. |

---

## Current State & `logs13` Root-Cause Analysis

### What `logs13` Proved
1. **Stability is rock solid:** Zero `SIGKILL`s from DroiTong at `hard_cap = 29`, zero `xpcproxy` deadlocks (`0`), zero iOS crashes/aborts over a full 5.5-minute run (`18:04:04 -> 18:09:42`).
2. **First-boot progressed further than ever:**
   - `installd` completed its work and exited cleanly on its own.
   - `securityd` and **`InputUI`** (`/Applications/InputUI.app/InputUI`) launched and stayed alive.
3. **Exact remaining bottleneck holding `SpringBoard` on the Apple logo:**
   - Live process snapshot at minute 5 (`hard cap 29 reached`):
     ```
     launchd, runningboardd, SpringBoard, backboardd, configd, powerd, keybagd,
     amfid, securityd, containermanagerd, logd, distnoted, notifyd, usermanagerd,
     cfprefsd (×2), lsd, InputUI, PosterBoard, chronod, audiomxd, systemstatusd,
     tccd, UserEventAgent, MobileGestaltHelper, com.apple.datamigrator, profiled,
     containermanagerd_system, mobileassetd
     ```
   - Those **24 steady-state UI/system daemons** + **5 active first-boot daemons** = **29 slots**.
   - Every time any background daemon woke up (`accountsd` 55×, `AudioConverterService` 41×, `mobileassetd` 39×, `nehelper` 34×, `wifid` 33×, `mDNSResponder` 33×, `PerfPowerServices` 32×, `PerfPowerTelemetryClientRegistrationService` 32×, `bluetoothd` 31×, `nsurlsessiond` 25×, `localizationswitcherd` 25×, `usernotificationsd` 16×), `live` hit `27–28` and triggered `shed_for_proc_budget()`.
   - Because `chronod` (49×), `audiomxd` (45×), `UserEventAgent` (37×), `idroid-dns` (36×), `systemstatusd` (34×), `PosterBoard` (33×), and `tccd` (23×) were in Tier 2, our budget guard kept killing **`KeepAlive` / `SpringBoard`-watched daemons** (which `launchd` immediately respawned 10 ms later!) and killed `com.apple.datamigrator` 4× at the 45 s mark — burning 500+ respawns instead of letting `com.apple.datamigrator` + `SpringBoard` settle and write `IconState.plist`.

### Recommended Next Steps to Clear the Apple Logo
1. **Stop shedding `KeepAlive` / instant-respawn daemons** (`idroid-dns`, `UserEventAgent`, `chronod`, `audiomxd`, `systemstatusd`, `tccd`, `PosterBoard`) — killing a daemon that `launchd` or `SpringBoard` respawns 10 ms later never frees a slot; it only burns CPU and stalls `SpringBoard`.
2. **Disable pure non-boot background churn daemons in `launchd.go` (`constrained-v5`)** so they never wake up and push `live` over 27 during boot:
   - `com.apple.accountsd` (55× — iCloud/Mail/Contacts accounts)
   - `com.apple.PowerLog.PerfPowerTelemetryClientRegistrationService` (32× — telemetry)
   - `com.apple.localizationswitcherd` (25× — locale switcher)
   - `com.apple.nsurlsessiond` (25× — background URL transfers)
   - `com.apple.nehelper` (34× — VPN/NetworkExtension helper)
   - `com.apple.WiFiPolicy.WiFiCloudAssetsXPCService` (4× — Wi-Fi cloud assets)
   - `com.apple.CoreAccessories.ACCHWComponentAuthService` (accessory auth)
   - Also drop `KeepAlive: true` on `dev.idroid.dns` (keep `MachServices: com.apple.dnssd.service` on-demand!) and omit `RunAtLoad` on `UserEventAgent-System`? *(Check carefully whether `SpringBoard` needs `UserEventAgent-System` eagerly — better to keep `UserEventAgent` alive and just disable the 7 background churn daemons above first!)*
3. **Investigate what `com.apple.datamigrator` is waiting on** if it still runs >60 s: capture a live `SIGPWR` dump (via Settings / floating QuickButton or a one-shot 90 s diagnostic dump in `proc.cpp`) while `com.apple.datamigrator` and `SpringBoard` are running on the Apple logo (remember `logs13` was collected after a force-stop/restart, so `proc_dump.txt` only captured the freshly restarted boot, not the 5-minute run!).
   - **Pro tip for next diagnostic:** Logging a 1-time `SIGPWR` dump of `SpringBoard` + `com.apple.datamigrator` after 90 s (if `IconState.plist` does not yet exist) will show the exact XPC service `SpringBoard` or `datamigrator` is waiting on, even if the user has to restart the app to tap **Share logs**!

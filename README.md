<h1 align="center">iDroid for HarmonyOS NEXT</h1>

<p align="center">
  <b>English</b> · <a href="README.fr.md">Français</a> · <a href="README.zh-CN.md">简体中文</a>
</p>

<p align="center">
  An unofficial port of <a href="https://github.com/tiann/iDroid">iDroid</a> to HarmonyOS NEXT:<br>
  run unmodified iOS natively on a Huawei phone, inside an ordinary app.<br>
  No flashing. No root. No CPU emulation.
</p>

<p align="center">
  <a href="#status">Status</a> ·
  <a href="#what-has-been-done">What has been done</a> ·
  <a href="#roadmap">Roadmap</a> ·
  <a href="#building">Building</a> ·
  <a href="https://github.com/tiann/iDroid">Upstream iDroid</a> ·
  <a href="KNOWN-ISSUES.md">Known Issues</a>
</p>

---

This repository is a **fork of [tiann/iDroid](https://github.com/tiann/iDroid)**. iDroid runs
the user space of an unmodified iOS firmware (iOS 27.2.1 / 24B156, `iPhone14,7`) on arm64
Android, with no CPU emulation and no hypervisor: a small program, `ikernel`, stands in for
Apple's XNU kernel and answers the system calls, Mach IPC and IOKit requests of iOS processes,
which run as ordinary Linux processes. The ideas, `ikernel`, `fwprep` and the GPU stack are the
upstream authors' work; this fork adds what is needed to make them run on **HarmonyOS NEXT**.

> **Work in progress, research-grade.** On one test device iOS boots to the Home Screen, usually
> within a minute, draws on the phone's GPU, and Settings, Notes, Clock and Photos open. Other apps
> are untested or do not work yet. Do not expect a usable phone.
> This repository contains no Apple software: the app downloads the firmware directly from
> Apple's servers onto your device.

## Why HarmonyOS NEXT is a different target

HarmonyOS NEXT has no Android runtime of its own. Android apps run in a compatibility
container (DroiTong, also called AnCo, `anco_hmos`), which looks like Android 16 but is not
one. On the test device it differs from a phone running Android in ways that break upstream
iDroid's assumptions:

| Area | What the container does | What this fork does about it |
| --- | --- | --- |
| **Process cap** | Android's phantom-process limit (32) is enforced and cannot be lifted: there is no Developer options page and no ADB. `launchd` is SIGKILLed as soon as the app has about 31 live processes, and iOS wants 60 or more. | A process budget with demand admission and tiered shedding (29 host processes). On top of it, **process swapping**: idle iOS processes are frozen and saved, and their host process ends, so iOS sees all its processes while the host never sees more than the cap. |
| **Address space** | 39-bit user VA. The kernel maps `[vdso]` and `brk` inside the range upstream reserves for guests, and answers `EFAULT` rather than `EEXIST` when a fixed mapping collides with it. | `ikernel` is linked at 256 GiB, `mmap` of large anonymous regions is redirected to 336–448 GiB with retry, and host holes in the guest window are skipped. |
| **System call trapping** | The container's seccomp policy refuses `SECCOMP_RET_TRAP`. | Guest `svc #0x80` instructions are rewritten at load time to a `UDF` that traps through `SIGILL` into the same dispatcher. |
| **Pointer authentication** | Kirin 9020 has `FEAT_FPAC` without `FEAT_FPACCOMBINE`, and the PAC keys cannot be turned off. Failed `AUT*` instructions trap, and `BLRAA`/`RETAA` on unsigned pointers poison the PC. | `fwprep` turns the HINT-space PAC instructions into `NOP`s, `ikernel` emulates the rest on `SIGILL`, and poisoned instruction fetches from untouched binaries (`libcorecrypto`, so FIPS self-tests pass) are recovered. |
| **Mach fileports** | `recvmsg(MSG_PEEK)` drops `SCM_RIGHTS` file descriptors. | Receive and re-enqueue the descriptor atomically instead of peeking. |
| **GPU** | Maleoon 920 exposes Vulkan 1.3 but not `shaderInt64`, which `metal2vulkan` requires, and has no Mesa driver. | The Vulkan adapter rewrites every shader's 64-bit integers as pairs of 32-bit ones, and the app draws the GPU's pictures into its own view, as the container shows no `ASurfaceControl` layer. A package built without the GPU parts draws on the CPU. |
| **Surface throttling** | 90 Hz redraws of the boot screen flooded the container's compositor and froze the UI. | The boot overlay updates at 1 Hz, with live telemetry and a **Share logs** button. |

Every one of these fallbacks is switched on by a capability probe at startup
(`ikernel --check-caps`, `ikernel --probe-host`), so a phone running ordinary Android takes
the same fast path as upstream.

Details, file by file: [docs/harmonyos-droitong.md](docs/harmonyos-droitong.md).

## Status

Test device: **Huawei Pura X (`VDE-AL10`)**, Kirin 9020, 16 GB RAM, HarmonyOS 7.0.0.111,
DroiTong with Android 16 / API 36, Linux 6.6.98. State of 2026-12-25 (test build 671).

| | |
| --- | --- |
| Device check, firmware download and preparation | Works. 10.8 GB firmware prepared, Data volume formatted. |
| `launchd` and the core iOS 27.2.1 stack | Boots. FIPS self-tests, `SpringBoard`, `backboardd`, `installd`, `securityd` and the rest start with no iOS crash. |
| Display, touch, audio, volume | Up: real iOS boot logo and Home Screen on the phone's display. |
| Home Screen | **Works.** Its icons appear about 35 to 60 s after the start. It took 2 to 3½ minutes on 2026-12-22. |
| Opening apps | **Settings, Notes, Clock and Photos open**: 16 of 16 launches in 4 starts. Calendar, Safari, the other built-in apps and third-party apps have not been tested properly. |
| Clock | Timers and alarms show their alert and ring, usually 3 to 15 s late. |
| Search | Opens when pulled down, also after apps have been used (7 of 8 tries). |
| Keyboard | Works in Settings' search field, also after a timer has rung (7 of 7). Other apps are not tested. |
| Hardware graphics | Works on the Maleoon 920: iOS's whole screen, 51 to 56 frames a second when scrolling Settings, often under 20 while an app opens. |
| Bluetooth | Left out: the container gives iOS no Bluetooth chip. Its switch in Settings is greyed out. |
| Other HarmonyOS devices | Untested. |

Known problems on this phone:

- An app opened while a timer is ringing often gets no keyboard, or does not open.
- Notes can take over 12 s to appear right after typing in another app.
- Some starts are slower than others, as iOS waits for services that have no process slot yet.
- The Weather and Calendar widgets stay blank, and some buttons in Photos were drawn wrong when last looked at.

## What has been done

**1. Measuring the host instead of assuming it.** Five rounds of on-device probes
(`kernel/compat/host_probe.cpp`) established the virtual address layout, seccomp, PAC, fileport
and process-creation behaviour above. Every workaround is gated on the result.

**2. A bootable build for HarmonyOS.** `libikernel.so`, `libfwprep.so`, the GPU host and the
iOS-side daemons (audio, DNS bridge, installer, location) build into one signed APK, offline,
in about 10 seconds ([docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md)). The app
reports the container's limits honestly in its setup guide (an amber "constrained" mode) and
adds a host compatibility probe and **Share logs**.

**3. Getting iOS to start on this CPU.** PAC handling for `FEAT_FPAC` without
`FEAT_FPACCOMBINE`, seccomp-free system call trapping, a high-VA link base and fileport
fallback (see the table above). With those, `newfs_apfs` formats the Data volume and
`launchd`, `Obliterator`, `MSUEarlyBootTask` and `FIPS_POST` pass.

**4. Fixing upstream concurrency bugs that the slower boot exposed.** `fork()` in Bionic's
static libc did not lock `stdio`'s `sglue_mutex`, so about 10% of forked `xpcproxy` children
deadlocked inside `sysconf(_SC_NPROCESSORS_CONF)`. Reduced from 57 stalled processes to 0 by
caching the CPU count before the first fork and replacing `fopen("/proc/meminfo")`; a code
signing lock is now held across `fork()` as well.

**5. Living inside 29 processes.** A serialized spawn gate, demand admission from `launchd`'s
watched ports, XNU-style dirty tracking (clean idle-exit daemons go first), protected core
daemons, and a pruned `launchd` job list for constrained hosts (`fwprep job
-constrained-procs`). Together they took `launchd` from being killed within 75 seconds to
staying up, and the phone to the Home Screen. What does not fit is swapped out where possible
(next point) and ended otherwise.

**6. Process swapping** ([docs/process-swapping-plan.md](docs/process-swapping-plan.md)):

| Phase | What | State |
| --- | --- | --- |
| 0. Measure | A census of what a swap must keep and what rules a process out. | Done. Every thread of every process was parked in a restartable call, and no blockers among the non-core daemons: go. |
| 1. Freeze and thaw in place | Stop every thread at a safe point and rewind blocked calls to their trap instruction. | Done. 588 of 603 freezes on the phone succeeded in 2–4 ms with no crash; the 15 failures were workloop sync waits, fixed in phase 2. |
| 2. Serialize kernel state | A swap record (kqueues, workqueues, psynch, ulock, IOKit, memory entries, sockets, signals and more), torn down and rebuilt in place. | Done. 353 of 353 freezes rebuilt and verified. |
| 3. Real swap | Memory into memfds, descriptors handed to `launchd`'s process, silent exit, fork-from-`launchd` restore. | Done. Swap-in takes 85–210 ms; `distnoted`, `tccd`, `keybagd` and `notifyd` come back and keep answering. |
| 4. Triggers and budget | Wake on message, signal, timer or socket data; swapping as the budget's first choice, eviction as the fallback. | Done, and in use in every build since. Fixed on the way: a message lost while a process was being swapped out (a timer rang without sound), and a screen frozen by a swapped-out service. |
| 5. Hardening | Guest and ABI tests for restartable calls; soak runs. | Mostly to do. |

**7. Opening apps.** RunningBoard's watchdog terminations are not enforced (as under a
debugger), the app being opened and the services it waits on get slots first, and a service the
person is waiting for is swapped back in before others. In an early run of five apps only Clock
opened; now Settings, Notes, Clock and Photos do, one after another.

**8. A faster start.** Services keep their slot until they have answered SpringBoard, the shared
cache's code is scanned once per app update instead of at every start, and services that only cost
time on this phone, such as Bluetooth's, are left out.

**9. iOS on the Maleoon 920.** Shaders are rewritten to do without 64-bit integers, two of Core
Animation's compute kernels run as render passes, and full-screen passes are no longer restarted
in the middle. Settings scrolls at over 50 frames a second: the CPU gave about 25, and the first GPU
build 5. After two starts in a row that never reach the Home Screen, iOS falls back to the CPU (not
yet tried on a phone).

**10. Timers, Search and the keyboard.** A timer or alarm needs about 15 programs one after another
to show its alert and play its sound; slots are now freed for them shortly before it is due, and
given back once it has rung. Search and the keyboard get a slot when the person asks for them.

**11. A developer link** (`scripts/devlink.py`, `DevLink.java`): logs, live log, APK updates,
screenshots, swap drills and a Home-button command over Wi-Fi, for a phone where ADB is not
available.

## Roadmap

The working checklist is [docs/harmonyos-roadmap.md](docs/harmonyos-roadmap.md). It holds the goals that make the
port done (apps run reliably, better performance, faster boot) and a milestone for each with what is known and what
is left. Next come the problems listed above, then the rest of Apple's apps and the first third-party ones.

## Building

The HarmonyOS build is the Android build plus the constrained-host options; the guide has the
exact commands, the cached offline toolchains and the signing-key warning (a differently signed
APK forces an uninstall in the container, which deletes the 10.8 GB firmware):

- [docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md): `ikernel`, `libfwprep.so`
  and the signed APK in about 10 s, offline.
- [docs/building.md](docs/building.md) and [docs/development.md](docs/development.md):
  toolchains, tests and `ikernel` options (shared with upstream).

```sh
scripts/build.sh          # ikernel -> build/android/ikernel
scripts/build-apk.sh      # APK -> build/apk/idroid.apk
scripts/test-guest.sh     # self-checking guest and host tests
```

On this host the app starts `ikernel` with `--max-procs 27` and `fwprep job
-constrained-procs` automatically when the setup guide detects the sealed container.

## Documentation

| Document | Contents |
| --- | --- |
| [docs/harmonyos-droitong.md](docs/harmonyos-droitong.md) | The HarmonyOS port: probe results, compatibility matrix, every change by file |
| [docs/harmonyos-roadmap.md](docs/harmonyos-roadmap.md) | Goals, milestones and the working checklist |
| [docs/harmonyos-progress-log.md](docs/harmonyos-progress-log.md) | Chronological device test log, root causes and fixes |
| [docs/process-swapping-plan.md](docs/process-swapping-plan.md) | Process swapping: design, phases and results from the phone |
| [docs/harmonyos-build-guide.md](docs/harmonyos-build-guide.md) | Fast offline builds |
| [docs/architecture.md](docs/architecture.md) | `ikernel`, the app, host links and repository layout (upstream) |
| [gpu/README.md](gpu/README.md) | Hardware rendering, GPU build and tests (upstream) |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | Known issues, device requirements, GPU support (upstream, Android) |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Licensing rules, DCO sign-off, clean-room policy |

## Upstream

All credit for the project goes to the [iDroid authors](https://github.com/tiann/iDroid), whose
README, demo video, releases and issue tracker cover the Android version: requirements,
the in-app setup guide, running in Docker, installing `.ipa` files, and hardware-accelerated
Metal on supported GPUs. Metal on Vulkan comes from
[reims-vgpu](https://github.com/steelbrain/reims-vgpu) and `metal2vulkan`.

## Legal

This is an independent fork, not affiliated with or endorsed by the iDroid project, Apple,
Google or Huawei. iOS and iPhone are trademarks of Apple Inc.; Android is a trademark of
Google LLC; HarmonyOS and Huawei are trademarks of Huawei Technologies Co., Ltd.

This repository contains no firmware and no code of Apple's. `kernel/gen/` holds names of
system calls and MIG routines taken from the tables in Apple's open-source XNU;
`gpu/bundle/compat/` declares a few calls and records as those sources give them, and names
one class of the firmware's IOGPU framework, for the link. The firmware is Apple's software,
under Apple's license; complying with that license is up to you.

The name "iDroid" and the project's picture are reserved by the upstream project
([TRADEMARKS.md](TRADEMARKS.md)); a fork may say it is "a fork of iDroid" and must take a name
and an icon of its own before publishing a build.

## License

Copyright (C) 2026 the iDroid authors (each commit's author, in the git history).

iDroid is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3
of the License, or (at your option) any later version ([LICENSE](LICENSE)). It is
distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. Each source file
names its license on its first line (`SPDX-License-Identifier`).

Other people's work in the repository and in the app stays under its own license:

- `gpu/patches/` holds changes to `reims-vgpu` and `metal2vulkan`, which are their authors'
  under the GNU GPL (version 2 or later) or LGPL (version 3 or later); the patches, and
  `gpu/bundle/compat/` that the bundle's build uses, carry those licenses
  (`GPL-2.0-or-later OR LGPL-3.0-or-later`). The app carries the two built from their
  sources at the commits `gpu/sources.lock` pins, with these patches.
- `tools/fwprep/aea/` is blacktop's, under the MIT license
  ([its LICENSE](tools/fwprep/aea/LICENSE)).

Contributions are under the license of the files they change, signed off under the
Developer Certificate of Origin: [CONTRIBUTING.md](CONTRIBUTING.md).

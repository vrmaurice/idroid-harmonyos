# iOS on HarmonyOS (AnCo) — roadmap

Phone: Huawei VDE-AL10 (HongMeng kernel, Maleoon 920 GPU), iDroid running as an Android app in AnCo/DroiTong.
Branch: `harmonyos-port`. History and earlier findings: [harmonyos-progress-log.md](harmonyos-progress-log.md),
[process-swapping-plan.md](process-swapping-plan.md).

**The project is done when all three goals below are met.** Work through the milestones in order, one at a time.
A new finding goes into the milestone it belongs to as an unchecked item and does not change the current focus.
The only exception is a regression that stops iOS booting.

## Goals

1. **Apps run reliably.** Every app on the must-work list (Milestone 3) passes the open → use → Home → reopen loop
   10 times in a row. Going through the whole list twice works without restarting iOS.
2. **Better performance.** Apps open in about half of today's time. Switching back to an app that is already
   open takes ≤ 2 s. Scrolling and animation are visibly smoother.
3. **Faster boot.** Targets are set after profiling (Milestone 1), roughly: Apple logo ≤ 60 s, Home Screen ≤ 2½ min.
   Today the logo appears after about 2½ min and the Home Screen after about 4½ min.

## Fixed limits (not worked around)

- **29 live guest processes at most.** AnCo SIGKILLs past 32 host processes. Raising the cap and declaring extra app
  processes were both tried and failed.
- **HongMeng is not Linux.** `/proc/self/pagemap` gives EPERM, `pidfd_getfd` gives ENOSYS, and some socket
  behaviour differs.
- **Out of scope:**
  - a native HarmonyOS port: 50 child processes at most, and executable memory needs a permission Huawei grants
    case by case
  - our own Android layer
  - Apple services (iCloud sign-in, Apple push, Apple Pay, Face ID, NFC)
  - GPU-heavy games, if the GPU work in Milestone 2 doesn't pan out

---

## Milestone 0 — Stable base and measurements

- [ ] Review the uncommitted `kernel/proc.cpp` process-budget work (APKs 553–556) and commit it, with sign-off
      and only on the user's OK. Covers: helper yielding after the first app, the boot-starvation escape, and
      audiomxd added to the spare list.
- [ ] Timestamp ikernel log lines (seconds since app start) so every log can be measured.
- [ ] Measurement script over a log zip or the live log. It reports:
  - time to launchd, backboardd's first frame, Apple logo, SpringBoard, Home Screen
  - sheds per boot and per minute when idle
  - each app's time from tap to first frame
- [ ] Record a baseline of 3 boots on the current build in this file.
- [ ] Dev link: a command to open an app by bundle id and go Home, so the app loop can be scripted.
- [ ] Control run on the emulator (AVD `idroid`, no process cap), to tell cap problems from iDroid problems.

## Milestone 1 — Faster boot

What we know:
- The logo appears at about 2:30. Nothing yet says what fills that time.
- About 100 sheds per boot. Daemons are killed and respawned while SpringBoard waits on them.
- SpringBoard's main thread blocks in turn on audiomxd, bluetoothd and mobileactivationd. Build 556's escape
  (spare programs give way after 20 s) and the audiomxd spare entry fixed the stall, but each wait still costs up to 20 s.
- fwprep constrained mode already disables mobileassetd, nsurlsessiond, nehelper, localizationswitcherd and duetexpertd.

To do:
- [ ] Profile the time from app start to logo: app start → fwprep → ikernel → launchd → backboardd first frame.
- [ ] Profile logo → Home Screen: which daemons SpringBoard waits on, and for how long.
- [ ] Disable more daemons the Home Screen and must-work apps don't need (fwprep `launchdConstrainedDisabledLabels`).
      Start with the top churners in the shed counts.
- [ ] Cut boot churn: don't shed a daemon SpringBoard will ask for within seconds. Try a shorter starvation escape
      than 20 s.
- [ ] Look into skipping the boot entirely: keep iOS alive while the app is in the background, or resume quickly.
      Check whether HarmonyOS kills the app when it's backgrounded.
- [ ] Measure the first-boot data migration (49 system apps) on the phone, and shorten it.
- [ ] Set the boot targets from the profile, and write them under Goals.

Done when 3 boots in a row meet the targets.

## Milestone 2 — GPU rendering (gated on the first check)

What we know (attempt of 2026-12-20, APK 551, branch `scratch/upstream-gpu`):
- Maleoon 920, Vulkan 1.3. The driver has no `shaderInt64`, and its compiler rejects `OpCapability Int64`
  ("SPV01: Unsupported capability (11)").
- 6 pipelines were rejected (10 errors). The rest of the UI went through the GPU.
- Boot then sat on the logo for more than 7 min. chronod's GPU completions never came (aborted with 0xe00002eb), and
  SpringBoard was stuck in a CoreBrightness/backlight lookup.
- metal2vulkan already strips 64-bit integers that aren't used (`crates/metal2vulkan/src/spirv/dead.rs`).
- gpu-host is one more process, so it takes one of the 29 slots.

To do:
- [ ] **Gate:** dump the 6 rejected shaders and list what their 64-bit integer uses are for (addresses vs.
      sizes and indices). If they're addresses, check whether metal2vulkan can avoid
      `PhysicalStorageBuffer64` addressing on this driver. Then decide go or no-go.
- [ ] Add a metal2vulkan pass that rewrites live 64-bit integer operations as pairs of 32-bit ones, as a
      `gpu/patches/metal2vulkan` patch.
- [ ] Find why chronod's GPU completions never arrived.
- [ ] Fall back to CPU rendering automatically when the GPU path fails, so boot never gets stuck.
- [ ] Account for gpu-host's slot in the process budget.
- [ ] Test: GPU tests on the phone, 3 boots to the Home Screen on the GPU, must-work apps drawn correctly,
      frame-rate comparison with the CPU path.

Done when the phone boots and runs the must-work apps on the GPU, or when the gate says no-go (record why here).

## Milestone 3 — Apps run reliably

Must-work list (to be completed by the user):
- Built-in: Settings, Photos, Notes, Clock, Calendar, Safari, Messages, Music, Maps, Mail, App Store
- Third-party: _to be named_

What we know:
- **Settings opened after Photos is sent back to the Home Screen** (2026-12-21, APK 556).
  - Its launch waited on MobileGestaltHelper, which was swapped out, and on bluetoothd, which wasn't running.
  - All 29 slots were held by daemons with messages waiting, so the log says "nothing to shed", and the swapped
    helper couldn't come back.
  - After 10 s, RunningBoard's scene-create watchdog ended the launch. ikernel doesn't enforce the kill, but
    SpringBoard drops the scene anyway.
  - Build 556's starvation escape likely swapped MobileGestaltHelper out: spare programs gave way to siriactionsd.
- **Photos opens, but some buttons don't draw correctly** (2026-12-21). No screenshot yet.
- **Weather and Calendar widgets stay blank:** widget extensions get no slot.
- **A deferred app launch, or a deferred RunningBoard launch, is never retried.** Deferral must never hit what the
  person is waiting on.
- Calendar hasn't been tried yet.

To do:
- [ ] **App-open priority:** when the app being opened waits on a daemon (or a swapped-out daemon), make room
      within about 2 s by evicting a busy daemon that isn't serving SpringBoard or that app. Stay well under the 10 s
      watchdog.
- [ ] Don't let the boot-starvation escape take spare programs once the Home Screen is up.
- [ ] Photos: capture the misdrawn buttons and find the cause (CPU renderer gap, or a missing symbol or font asset).
- [ ] Widgets: get Weather and Calendar to draw, or leave them blank by choice, without stalling.
- [ ] Diagnose the Notes crash (guest `SIGSEGV`), and the one-off chronod host `SIGSEGV` in
      `kevent::workloop_collect` after a swap attempt.
- [ ] Find out why a tap on an icon sometimes starts no app process (the touch path, not swapping).
- [ ] Add the missing wake triggers: `task_for_pid`, and memory access to a swapped-out task.
- [ ] Soak and regression tests (swapping phase 5):
  - guest and ABI tests for restartable calls
  - swap-in-a-loop tests
  - emulator runs with a forced low cap (`--max-procs 20`)
  - a multi-hour soak on the phone
- [ ] Run each built-in app through the loop and log each failure here.
- [ ] Third-party apps: install each with the IPA installer and run the loop.

Done when Goal 1 holds.

## Milestone 4 — Performance

- [ ] Measure cold and warm open times for every must-work app (Milestone 0 script).
- [ ] Cut churn while in use: sheds per minute when idle and while switching apps.
- [ ] Keep the daemons that apps commonly need (cfprefsd, lsd, MobileGestaltHelper, tccd and so on) warm,
      or quick to swap back in.
- [ ] Swap out more kinds of process. Today anything holding a GPU context, a fileport, a POSIX lock, an armed
      interval timer or a host link stays resident.
- [ ] If the GPU is no-go: profile CPU rendering and find what takes time.
- [ ] Remeasure against the Goal 2 targets.

Done when Goal 2 holds.

---

## After the goals (optional, not needed for "done")

- [ ] Camera, location, clipboard and IPA-install bridges on HarmonyOS. Upstream's Android bridges haven't been
      tried here. The IPA installer moves into Milestone 3 once third-party apps are on the list.
- [ ] Check the **Share logs** and setup flows on a clean install, and write the HarmonyOS user guide.
- [ ] Other HarmonyOS devices and chips (probe results through `ikernel --probe-host`).
- [ ] Rebase on upstream `main`. This fork branched at `73f1507`, and upstream is several hundred commits ahead.
- [ ] Upstream what's generic: the `fork()` deadlock fixes, the capability probe, and seccomp-free trapping.
- [ ] Give the fork its own app name, package name and icon before publishing a build ([TRADEMARKS.md](../TRADEMARKS.md)).

---

## Log

- 2026-12-21: roadmap written. APK 556 boots to the Home Screen in about 4½ min. Photos opens. Settings after Photos
  fails (Milestone 3).

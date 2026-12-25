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
3. **Faster boot.** First target, Home Screen ≤ 2½ min, met: about 50 s (median; 28 to 85 s on 629, 31 to 56 s on 638).
   The next one is not set.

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

- [x] Review the uncommitted `kernel/proc.cpp` process-budget work (APKs 553–556) and commit it, with sign-off
      and only on the user's OK. Covers: helper yielding after the first app, the boot-starvation escape, and
      audiomxd added to the spare list.
- [x] Timestamp ikernel log lines: `--log-time`, passed by the app on a constrained host, gives seconds since the
      boot began. The app writes its stages (`app: ikernel started`, `first frame`, `home screen ready`, `tap`) on the
      same clock.
- [x] Measurement script over a log zip or the live log (`scripts/boot-times.py`). It reports:
  - time to launchd, backboardd's first frame, Apple logo, SpringBoard, Home Screen
  - sheds per boot and per minute when idle
  - each app's time from tap to first frame
- [x] Record a baseline of 3 boots on the current build in this file. APK 561, 2026-12-22, saved code-site list in use:

      | Stage | 558 (one boot) | 561, boot 1 | 561, boot 2 | 561, boot 3 |
      | --- | --- | --- | --- | --- |
      | launchd first runs | 23.1 s | 2.0 s | 2.0 s | 2.0 s |
      | SpringBoard first runs | 28.0 s | 5.5 s | 5.2 s | 4.9 s |
      | Apple logo drawn (under the boot animation) | not marked | 6.8 s | 6.6 s | 6.2 s |
      | first frame | 36.5 s | 7.0 s | 7.0 s | 7.0 s |
      | `home-ready` signal | 87.7 s | 71.0 s | 92.7 s | 76.8 s |
      | boot animation ends | not marked | 74.0 s | 95.7 s | 79.8 s |
      | **Home Screen drawn** | crashed at ~138 s | **123.9 s** | **208.6 s** | **170.6 s** |
      | sheds, whole log | 43 | 78 | 72 | 117 |

      561's first boot after the install, which reads the cache's code (21.8 s), drew the Home Screen at 118.2 s.
- [x] A reliable "Home Screen visible" stage. installd's `home-ready` fires 50 to 116 s before the Home Screen is up,
      so the app looks at each frame during the boot (`BootScreen.java`) and marks `logo drawn` and `home screen drawn`,
      the latter by the Dock's icons. It also marks `boot animation ends`, when its own animation stops covering iOS's
      screen. Screenshots on the phone agree with the marks (561).
- [x] iDroid closed by itself at about 140 s, on 558 and 560: iOS's first haptic went to Huawei's RichTap `HapticPlayer`,
      which throws on its own thread because the container's vibrator service cannot read its effects. 561 uses Android's
      public effects there (`RichTapHaptics.java`); four boots without a crash. The four Java crashes of 2026-12-21 are
      probably the same. Not checked: that the phone does vibrate.
- [x] iDroid's own guest daemons on the spare list (APK 558): idroid-installd was killed 2 s after its start on
      every boot, so `home-ready` never came and the boot-screen buttons stayed over the Home Screen. idroid-dns
      was killed up to 23 times a boot.
- [x] Dev link: `devlink.py tap X Y` and `devlink.py open NAME` (Home, then a tap on the icon), so the app loop can be
      scripted.
- [ ] Control run on the emulator (AVD `idroid`, no process cap), to tell cap problems from iDroid problems.

## Milestone 1 — Faster boot

What we know:
- About 100 sheds per boot. Daemons are killed and respawned while SpringBoard waits on them.
- SpringBoard's main thread blocks in turn on audiomxd, bluetoothd and mobileactivationd. Build 556's escape
  (spare programs give way after 20 s) and the audiomxd spare entry fixed the stall, but each wait still costs up to 20 s.
- fwprep constrained mode already disables mobileassetd, nsurlsessiond, nehelper, localizationswitcherd and duetexpertd.

To do:
- [x] Profile the time from app start to logo. 14 to 22 s of it was `patch_shared_cache_fast_svc` (`kernel/loader.cpp`):
      without seccomp traps it read the code of nearly every library in the shared cache, on every boot.
      **Fixed in APK 560:** the places are kept in `files/ikernel.code-sites` (`kernel/code_sites.h`) and used while the
      cache files and ikernel are the same; reading them back takes 1 to 2 ms. The first boot after each app update still
      reads the code, so measure from the second.
- [ ] The logo is drawn at about 7 s, but the app's boot animation covers it until 3 s after `home-ready` (74 to 96 s);
      then the logo stands until the Home Screen. (Before APK 558 `home-ready` never came and the animation stayed for its
      120 s limit, which explains the logo "at 2:30".) Decide what should end the animation: the logo's first frame, or
      the Home Screen's.
- [x] The wait for the Home Screen (APK 572, 2026-12-22). SpringBoard's main thread asks one service after another and
      draws nothing until each has answered. Each got a slot, was killed 2 to 20 s later for the next one, before it had
      answered, and started again for the same message. Now, until the first app is opened, the budget knows which
      messages hold the screen up (`ipc::blocking_at`, `serves_blocking`), and a service started for one keeps its slot
      until it has answered, 60 s at most. After the first app, the slot rules are as before.

      | Stage | 561 (3 boots) | 572 (3 boots) |
      | --- | --- | --- |
      | `home-ready` signal | 71.0, 92.7, 76.8 s | 49.6, 28.8, 52.5 s |
      | **Home Screen drawn** | **123.9, 208.6, 170.6 s** | **74.5, 59.8, 73.8 s** |
      | sheds before the Home Screen | 61, 65, 65 | 37, 35, 39 |

      The first boot after the install, with its scan: 73.1 s (561: 118.2 s). What it took, from the builds between:
  - The mark is set when the main thread goes to sleep on the reply, not by the send: XPC sends and waits in two calls,
    and the request may wait inside the unread message that opens the connection.
  - A service that has been started but has not checked in with launchd, or is swapped out, counts as well.
  - A spawn put off is tried again only after the job's own throttle (1, 3 or 10 s), so the services known to stop the
    boot are started at anyone's first message (`boot` in budget.conf).
  - SpringBoard also waits on a queue for answers that no thread of it sleeps for (installcoordinationd,
    manageddeviced): those are only known by the `boot` list.
  - Marking too much is as bad as too little: with every thread of a serving process counted (570), 177 s.
  - Kept after the boot too (571), the marks took the slots of the apps being opened: Notes did not start.
- [x] Whether that costs the apps opened afterwards (2026-12-22): 573 is the code before it, 574 is 572 again but tapped
      as late as 573 (Settings about 230 to 245 s into the boot, Notes 30 s later). Four boots each, the scan boot first.

      | | 573 (before) | 572 | 574 (tapped late) |
      | --- | --- | --- | --- |
      | Home Screen drawn | 177.8, 179.5, 177.4, 134.8 s | 73.1, 74.5, 59.8, 73.8 s | 56.5, 85.7, 44.3, 73.1 s |
      | Settings on screen 25 s after the tap | 4 of 4 | 4 of 4 | 4 of 4 |
      | Notes usable 25 s after the tap | 1 of 4 | 2 of 4 | 2 of 4 |
      | Notes a white page then | 1 | 0 | 2 |
      | Notes' process started after | 0.1, 2.7, 0.2, over 32 s | 27.3, 16.1, over 31, 0.2 s | 19.5, 12.0, 0.1, 1.2 s |

      So Notes was unreliable before, and is no worse on screen. Its process started more than 10 s after the tap in 5 of
      8 boots with the change and 1 of 4 without: too few to tell whether that is the change. Tapping later did not help.
- [x] Notes as the second app (APK 576, 2026-12-22). Thread dumps while it hung (574, two boots of two) showed two waits,
      both begun before the tap:
  - SpringBoard's main thread stood in AppRestrictions -> InstallCoordination -> manageddeviced, which had no slot: put
    off every 10 s (launchd's own retry), it took 30 s, and the tap was not seen until then. What holds the screen up
    now counts after the boot too (575); only the app being opened may still take such a service's slot.
  - runningboardd, which starts the apps, waited 29 and 36 s in PowerLog for PerfPowerServices. That daemon only gathers
    battery statistics: fwprep leaves it out on capped hosts (576, constrained-v7), and the request fails at once. No
    client spins without it (CPU per process as before).

      | | 574 | 575 (first fix) | 576 (both) |
      | --- | --- | --- | --- |
      | Boots | 6 | 4 | 7, and one that hung (below) |
      | Notes usable 25 s after the tap | 2 (two of the six with dumps) | 3 | **7** |
      | Notes' process started after | 0.1 s to never | 0.2, 0.2, 5.6, over 31 s | 0.1 to 0.5 s |
      | Home Screen drawn, scan boot left out | 44 to 86 s | 46 to 60 s | 16, 28, 29, 41, 64, 85 s |
- [x] Clock and Photos as the third and fourth app (APK 579, 2026-12-22). The cause was a regression of the wait fix
      (43ccb668, APK 572): PosterBoard, the wallpaper process, did not get a slot at boot. Its start waits 1 s at most since
      then, and the boot services keep their slots from it. RunningBoard asks about 5 times in 10 s, then never again.
      Before (573) it started at the first request in 4 boots of 4; on 576 it never did in 6 boots of 12. Without it
      the icon service waits for PosterBoard for good, and SpringBoard's main thread for the icon service (22 s in two dumps).
  - From its second request on, PosterBoard (InputUI too) may take the slot of a boot service that does not hold the
    screen up at that moment, and waits 3 s (577). It has started at the second request at the latest since, in 16 boots.
  - manageddeviced makes room as an app does once apps are opened (579). SpringBoard asks it at each launch; put off, it
    came 10 to 30 s after the tap, and Clock did not open in 3 boots of 9 (577, 578).
  - Tried and taken out again (578): the icon service never gives its slot up once apps are opened. In one boot of three
    Settings did not open all the same.

      | On screen 22 to 25 s after the tap | 576 | 577 | 579 |
      | --- | --- | --- | --- |
      | Settings | all | 5 of 6 | **7 of 7** |
      | Notes | 7 of 7 | 5 of 6 (scan boot missed) | **7 of 7** |
      | Clock | 5 of 9 | 5 of 6 | **6 of 7** |
      | Photos | 1 of 4 | 6 of 6 | **6 of 7** |
- [ ] **Next: the launches that still fail** (2 of 28 on 579). Photos: manageddeviced had been put off for 10 s when the tap
      came. It is shed as idle again and again (tier 0), and SpringBoard asks for it at once. Clock: its process was never
      started, with manageddeviced running since 5 s before the tap; cause unknown, take a dump of SpringBoard and runningboardd.
- [x] Clock's timers and alarms (APKs 583 to 620). nanoregistryd and liveactivitiesd were on fwprep's disabled list, and
      mobiletimerd never answered without them. With both on:
  - Alert: 6 of 6 on 609, 4 of 4 on 610 and 6 of 6 on 613, timers and alarms on the Home Screen, and its X closes it. ClockAngel draws
    one only when started afresh, so it is ended, never swapped out, and RunningBoard's watchdog is enforced for it alone. mobiletimerd
    gets its event 10 s before the time: ClockAngel left from before ends then, and 4 slots are made free (`make_alarm_room`).
  - **Sound: 11 of 11 on 620** (4 boots, 8 timers and 3 alarms, 2026-12-23), 1.4 to 12.6 s after the time, 7.9 s in the middle one. On 613
    6 of 6, but 12 to 30 s late. Before: none in 6 on 609, none in 4 on 610, 1 in 3 on 611, none in 8 on 612.
  - Why it was silent: ToneLibrary, in SpringBoard, asks AttentionAwareness before it has the player start whether someone looks at the
    phone; backboardd asks biometrickitd for it. That was not among the programs an alarm may start (`kAlarmAskedPrograms`), so the
    slots kept for the alarm were refused to it, and no log line said so (now: "waits until the alarm has rung"). The player was loaded
    7 s after the timer's end and was never told to play. Found with os_log of mediaplaybackd and audiomxd (`devlink.py args`) and
    SpringBoard's stacks 14 s into a ring.
  - Found on the way: containermanagerd_system's job label ends in `.system`, so its name in the list never matched a start; mediaparserd,
    swapped out, had no place for 32 s when a player just started asked for it; audiomxd waits for bluetoothd before it plays.
  - ikernel.log has the sound (`app: speaker plays`, `speaker stops`); logcat reaches back a few minutes only.
  - What the 12 to 30 s were (2026-12-23, APKs 614 to 620). launchd starts a job again only `ThrottleInterval` seconds after its last
    start, 10 by default, so each program of the chain that was put off, or ended a moment before it was asked for, cost 10 s:
    - fwprep gives the alarm's daemons 2 s (`launchdConstrainedRetryLabels`). Not mobiletimerd: tried 14 to 32 times a boot with it. XPC
      services inside frameworks (PowerLog's, mediaaccessibilityd, AudioConverterService) are not in the job cache and keep their 10 s.
    - The keyboard and the wallpaper (InputUI, PosterBoard) refuse a swap-out for a moment's reason and were then not asked for 5 minutes:
      with both out the sound came at 4 to 9 s, with one in at 18 s or never. Asked again after 1.5 s while an alarm rings.
    - The slots kept for the alarm went to the Home Screen's widgets (started every 2 to 3 s), wifid and what was swapped in again.
    - biometrickitd and containermanagerd_system were ended or swapped out for room just before they were needed: they stay.
    - Waiting longer for a slot does not help (3 s, 615): launchd answers nobody meanwhile. Only the last program does.
  - Two more ways to stay silent, both found on the way: AudioConverterService put off for 10 s has audiomxd abort (`_ReportRPCTimeout`;
    1 ring in 2 on 615, 2 in 5 on 616), and containermanagerd_system, wanted by linkd alone, had no place all through a ring (1 in 11 on 619).
  - Left: about 14 slots besides the 16 programs always there, for some 15 the alert and its sound need one after another.
  - airplayd is off: mediaplaybackd asks it before it plays, and there is nothing for it to find.
  - iDroid's Settings and Share logs buttons no longer come back over iOS once the Home Screen was up and iOS was touched. They
    covered the Clock's + button.
- [x] The other apps on 606 and 607: what mobiletimerd is sent as it starts was taken for an alarm that rings, as the first app of every
      boot opened. usermanagerd was swapped out to make room, runningboardd asks it before it starts any app, and it had no place again
      for 108 s. Since 608 only an event 10 s or more after mobiletimerd's start counts, and usermanagerd and containermanagerd stay. (Not
      nanoregistryd, suspected first.)

      | On screen 22 s after the tap | 579 | 606 | 607 | 608 and 610 | 613 | 620 |
      | --- | --- | --- | --- | --- | --- | --- |
      | Settings | 7 of 7 | 3 of 3 | 2 of 3 | 5 of 6 | 3 of 3 | 3 of 3 |
      | Notes | 7 of 7 | 1 of 3 | 0 of 3 | 5 of 6 | 3 of 3 | 3 of 3 |
      | Clock | 6 of 7 | 3 of 3 | 1 of 3 | 6 of 6 | 3 of 3 | 3 of 3 |
      | Photos | 6 of 7 | 3 of 3 | 2 of 3 | 5 of 6 | 3 of 3 | 3 of 3 |
      | Home Screen (s) | 34 to 69 | 65 to 136 | 45 to 102 | 27 to 143 | 41 to 110 | 46 to 128 |

- [x] manageddeviced, which SpringBoard asks at each app launch, was ended 2 to 13 s after its start, then put off for 10 s (APK 621,
      2026-12-24). A program swapped in again counts its age from its return, and one younger than 15 s was not asked to swap out but
      killed: about 14 a boot, seconds after someone had wanted them back. Such a one is now swapped out again, and manageddeviced is
      never ended for room. What the swapper itself makes room with is still killed (3 to 6 a boot).

      | Mean of a boot, four apps opened | 617 and 620 (6 boots) | 621 (5 boots) |
      | --- | --- | --- |
      | manageddeviced ended | 4.5 | 0 |
      | manageddeviced put off | 2.8 | 0.2 |
      | Ended within 15 s of a swap-in, all programs | 14 | 4 |
      | Spawns put off, all programs | 918 | 713 |
      | Home Screen (s) | 60 to 187 | 47 to 111 |

      Settings, Notes and Clock opened in 5 boots of 5, Photos in 4. Timers sound as before (4 of 4, 4.8 to 9.0 s after the time).
- [x] The other services SpringBoard and backboardd wait for at a launch (APKs 622 to 629, 2026-12-24):
  - bluetoothd and wifid were ended 23 times a boot, mostly for each other, and asked for again within 9 s. No swap-out: a timer of
    theirs is always due. Once the first app has opened they are the last to go (`kResidentPrograms`). Alone that opened no more apps
    (622 to 625): what was swapped out waited longer for a place instead, manageddeviced 15 s in the mean after a tap.
  - So a swap-in SpringBoard, backboardd or the app waits for makes room as an app does, from its fourth try on, manageddeviced at once.
  - An app being opened asks for no more swap-outs after its second round. On 626 five in turn refused, and Photos was put off.
  - **A message lost in a swap-out.** The threads stand still for some 0.4 s before the process is marked as out, and only from the mark
    on does a message bring it back. One that came in between lay unread: mediaplaybackd's to PowerLog's service, for 60 s, and a timer
    rang without a sound (627). Now the process stays if one came. The bug was there in 621 as well. Seen 7 times on 628 (10 boots).
  - **A frozen screen.** backboardd reports to PowerLog as it draws and waits for the answer, not on its main thread, so nobody saw that it
    held the screen up. PowerLog's service, swapped out, had no place for 131 s in one boot of 628, and no app opened in it. backboardd was
    found waiting there for 10 to 62 s in 11 other boots of 620 to 628, and in none of 10 on 629 (`kScreenPrograms`).
  - fontservicesd and iconservicesagent are tried again after 2 s (fwprep).

      | | 621 | 624 | 627 | 628 | 629 |
      | --- | --- | --- | --- | --- | --- |
      | Apps on screen 22 s after the tap | 19 of 20 | 40 of 44 | 24 of 24 | 20 of 24 | 32 of 32 |
      | Timers with sound | 4 of 4 | 4 of 4 | 3 of 4 | 8 of 8 | 4 of 4 |
      | Sound after the time (s) | 4.8 to 9.0 | 2.7 to 15.4 | 5.3 to 7.0 | 3.0 to 15.2 | 3.1 to 13.2 |
      | Wait of swapped-out programs for a place, a boot (s) | 185 | 315 | 113 | 129 | 141 |
      | Home Screen (s) | 47 to 111 | 60 to 181 | 55 to 126 | 37 to 95 | 28 to 85 |

      622, 623 and 625: 15 of 16, 17 of 20 and 20 of 24. (629: two more boots are not counted, iDroid's update window covered the screen.)
- [ ] One boot of 622 stayed at the Apple logo (still there at 163 s), a SpringBoard thread waiting in KeyboardArbiter. And in one of 624 the
      Home gesture did nothing for about a minute. Neither explained; the second may have been the frozen screen above.
- [ ] Clock's list was still empty 22 s after the tap in one boot of 3 on 613 and on 620 (none of 5 on 621). And in one boot of the timer
      test (Home Screen at 48 s) Clock did not open in three taps: it waited for sleepd, which had no slot, with many of the boot's
      services still waiting. No alarm was near. Again on 617 (1 boot of 4): sleepd was ended 2 s after its start.
- [x] A boot could hang for good 2 s in, with launchd alone (576, one boot of about 180). Confirmed on the phone: a branch
      to a pointer whose signature has bits 48-54 clear (7 bits, 1 in 128) faults, and HongMeng looks the address up without
      its top byte, finds it mapped, counts a minor fault and retries it for good, with no SIGSEGV (`ikernel --probe-host`,
      `branch_tag_top_byte`: 37,259 faults in 300 ms; any bit of 48-54 set: SIGSEGV as usual). The emulator's CPU ignores the
      top byte, so the branch just runs there. Guest processes are forks with the same keys, so a pointer has one signature
      a boot (45 of 45 boots in the logs): in a bad boot every process that takes the branch would stop, not only launchd.
      Fix (`kernel/signed_pc.cpp`): a thread in launchd's process looks once a second at each guest process's CPU clock, counts
      the faults of a busy one, and signals its running threads if they fault without end. The handler resumes the thread
      and puts the branch's authenticated form back, in launchd's process for all it starts later.
      Forced with `--test-signed-pc 1d3899458` (keys picked for that signature): launchd is resumed within a second,
      1 rescue in the whole boot, Home Screen reached. Cost: 0.24 s of CPU in a boot of 113 s.
- [ ] launchd takes 512 to 8192 of the ordinary signed-pointer faults a boot (a signal each), as its branch sites are never
      rewritten. `vm::write_code(..., keep=true)` now lets it rewrite them without making every spawn map the cache again.
      Not tried for the healthy case.
- [x] A service whose message is marked only after launchd was put off waits for the next try: 6 to 18 times a boot, 10 s
      each (wifid, audiomxd, iconservicesagent, linkd, assistantd; logs of 572 to 575). Those few are tried again after 2 s
      (`launchdConstrainedRetryLabels`), since 638 audiomxd and MobileGestaltHelper too.
- [ ] The boot still needs more services than there are slots (about 14 for the 7 that are not taken for good). In 638's five
      starts SpringBoard's main thread stood still for 13 to 36 s before the Home Screen, most of it for chronod, audiomxd
      (itself waiting for MobileGestaltHelper) and mobileactivationd.
- [x] PerfPowerTelemetryClientRegistrationService and WiFiCloudAssetsXPCService ran although fwprep's constrained list
      disabled them: they are XPC services inside frameworks, which the job cache lists by their bundles. fwprep now takes
      those out (`launchdConstrainedDisabledServices`). Moving the bundle on disk instead makes requests wait for good (630).
- [x] Face ID's service (biometrickitd) can't be left out to save time. The Home Screen came about 18 s sooner (633 to 637,
      medians 31 to 35 s), but at the first app opened SpringBoard's main thread stood still for good in BiometricKit
      (636: 2 starts of 2). 638 has it back: 20 of 20 app launches in 5 starts, and the old boot time (median 49 s, 629: 50 s).
- [x] Profile logo → Home Screen: which daemons SpringBoard waits on, and for how long (`kDefaultBoot` in `kernel/proc.cpp`).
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

Since 2026-12-25 (APKs 639 to 650, with upstream's Vulkan adapter #1550, #2049, #2676,
#3440 and #3666) iOS's whole screen draws on the Maleoon 920. What it took:
- **64-bit integers.** The driver (0xb910b669, Vulkan 1.3.309) has none and refuses shaders that declare them. Nearly all of
  theirs are buffer addresses. `gpu/host/spirv_int64.h`, called by the adapter, rewrites each as two 32-bit ones (SPIR-V 1.5
  makes such a pair a pointer by a bitcast). 112 of 112 of the Mac's system shaders are valid afterwards, 32 operations give
  the same results on 2,576 pairs of numbers, and the phone refuses no pipeline (2026-12-20: 6).
- **The screen.** AnCo shows nothing of an app's `ASurfaceControl` layer, though it takes its transactions and gives its
  buffers back: the pictures were right and the screen black. The panel's view draws the buffers itself there
  (`DisplayLink.canvas`).
- **Speed.** Scrolling Settings ran at 5 pictures a second: one Core Animation kernel, `variable_blur_copy_base_mip_compute`,
  took 155 of a frame's 195 ms. With `CA_DISABLE_COMPUTE_COPY_BASE_MIP` and `CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR` a frame takes
  about 15 ms and scrolling reaches 45 a second. The CPU gives about 25, without the glass effects.
- **Smoother (655).** metal2vulkan ended and began a full-screen pass again before each draw that reads the picture under it,
  storing and loading the whole screen (for an Adreno 750, which shows black edges without). The Maleoon draws the same
  corners and glass without the restart: 0 interrupted full-screen passes instead of 1357 of the traced ones. That alone gave about 1.6 ms
  a picture, and no clear gain in rate. With it the 60 Hz limit of weak GPUs could go: at 120 Hz Settings scrolls at 51 to 56
  pictures a second (medians of 4 starts), at 60 Hz 43 and 47, before both changes 40 to 44. Home Screen swipes reach 77. App
  openings are still often under 20. The phone's screen was seen at 90 Hz in a scroll. Battery use not measured.
- 655, 4 starts: 15 of 16 apps opened. In the 16th iOS had not drawn the Home Screen yet when it was tapped (80 s; SpringBoard waited 22 s
  for mobileactivationd and 11 s for bluetoothd). 648 and 650 have such starts too (122 and 93 s).
- **Search** (657). It stayed a blurred Home Screen: Spotlight gives its slot up once an app has opened, may then only take a free one,
  and was refused 278 times in 24 s (650 too). SpringBoard asks for it about twice a second in the background and 8 to 12 times
  while Search is pulled down, so 4 requests in 0.4 s now count as the person's (`note_search_asked`): it opens as an app does and
  keeps its slot until an app is opened, 2 minutes at most. Hidden apps (`…Service`) no longer count as opened: StickerPickerService
  ended Search. Of 8 pulls 7 opened, the field mostly after 1 to 4 s; in the 8th Spotlight ran but the Home Screen stayed. Another, on 656,
  was not seen by SpringBoard, busy with wifid.
- 657, 4 starts: 14 of 16 apps opened. The 2 were tapped before the Home Screen was drawn (95 s; SpringBoard's main thread waited 33 s
  for bluetoothd). Such a start came about once in 4 or 5 on 648 to 657.
- **Keyboard** (666). A tap on Settings' search field froze Settings in every start: the app waits for InputUI, InputUI for kbd, and kbd was
  refused a slot each time. kbd now gets one as manageddeviced does (`kLaunchPrograms`), and both keep what they ask while a keyboard is up.
  3 of 3 starts: the keyboard after 4 to 8 s. Older than these APKs, and not seen before because no test typed.
- **Slow starts** (668). bluetoothd is left out on phones with a process cap: there is no Bluetooth chip, it only says so, and
  SpringBoard's main thread waited up to 47 s for that. The Home Screen's icons came after 41, 42 and 47 s without it, 50, 58 and 65 s with it (same
  code, 3 starts each); 668: 34 to 42 s in 4 starts, 16 of 16 apps opened. Settings shows the Bluetooth switch greyed out. audiomxd's
  Bluetooth plug-in goes with it (`setBluetoothAudioPlugin`): it asked for the missing service without a pause, launchd at 79% of a core.
- **Keyboard after a timer** (669 to 671). InputUI and the wallpaper are swapped out as a timer is due, and stayed out until the next app opened, 50 to
  58 s in 4 starts of 4 on 666 and 668. RunningBoard gave InputUI up in 3 of them, and in one again every 20 to 30 s to the end of the log. Now the speaker's
  link tells when the alarm sounds (`note_speaker_sound`): both may come back once it has for 2 s, the alarm is over 4 s after its sound ends rather
  than after a minute, and InputUI given up a second time is ended, to start afresh. 5 timers on 669 and 670: all rang, no watchdog, the
  keyboard 3 to 4 s after a tap. InputUI came back while the timer rang in 1 of 3 on 670, otherwise 5 to 8 s after its sound ended.
  2 timers left to ring for over 70 s on 671: the same, though InputUI was out for 96 s in one. No start needed its second watchdog, so
  that part is untested.
- Seen, not looked into: an app opened while a timer rings (669: no keyboard within 40 s in 2 of 3, Settings waited 30 s for wifid in one), and
  Notes opened right after typing (1 of 3 not there after 12 s, RunningBoard's watchdog in 2 of 3).
- `CA_DISABLE_COMPUTE_CLASSIC_VAR_BLUR` and `CA_DISABLE_LUMA_COMPUTE` together make backboardd fault as an app opens
  (4 runs of 5). Neither is set.
- **Starts.** 5 starts with Settings, Notes, Clock and Photos: Home in 26 to 59 s. 648 opened 15 of 20 apps, 650 19 of 20 (638, on
  the CPU: 20 of 20). In 648's worst start SpringBoard's main thread waited 47 s for bluetoothd, which waited for liveactivitiesd,
  swapped out: 30 s after SpringBoard's last message the budget no longer asked for it. 650 asks until it is back, and after 8 tries
  lets it take the place of a program that answers nobody (`take_restore_place`). The CPU build has the same waits (up to 93 s).
  Timers on 650: 3 of 3 rang, 3, 4 and 16 s late.
- 0xe00002eb, taken for lost completions in 2026-12-20's boot, is the wait of a process that is being ended (chronod, by the
  process budget). It is no GPU failure, so what held that boot on the logo is not known.

To do:
- [x] **Gate:** what the rejected shaders' 64-bit integers are for: addresses. Go.
- [x] Rewrite live 64-bit integer operations as pairs of 32-bit ones (in the adapter, not metal2vulkan).
- [x] Find why chronod's GPU completions never arrived.
- [x] Fall back to CPU rendering automatically: after 2 boots in a row that never reached the Home Screen (`gpu-unfinished`).
      Not yet tried on the phone.
- [x] Bring the work from the scratch worktree to this branch (upstream's five commits, then ours).
- [ ] Account for gpu-host's slot in the process budget.
- [x] Give Spotlight a slot when Search is pulled down.
- [ ] Stop SpringBoard's endless retries of WidgetRenderer (over 400 in a 4-minute start).
- [x] Slow starts: SpringBoard's main thread waited up to 47 s for bluetoothd before the Home Screen is drawn. Left out (668).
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
- [ ] Don't let the boot-starvation escape take spare programs once the Home Screen is up. (Partly, 2026-12-24: for what holds nothing
      up it now comes after 60 s, not 20.)
      Confirmed in APK 557's log: it fired 98 times in 9 minutes, about 11 a minute to the end, mostly for siriactionsd
      (37) and mobiletimerd (26). The code has no check that the boot is over.
- [ ] Photos: capture the misdrawn buttons and find the cause (CPU renderer gap, or a missing symbol or font asset).
- [ ] Widgets: get Weather and Calendar to draw, or leave them blank by choice, without stalling.
- [ ] Diagnose the Notes crash (guest `SIGSEGV`), and the one-off chronod host `SIGSEGV` in
      `kevent::workloop_collect` after a swap attempt.
- [ ] Find out why a tap on an icon sometimes starts no app process (the touch path, not swapping).
- [ ] Add the missing wake triggers: `task_for_pid`, and memory access to a swapped-out task.
- [ ] Later: let several idle daemons take turns in one host process (one slot), only one mapped in at a time. It stays
      within the 29-process cap.
  - Why: a swapped-out daemon needs a free slot to come back (85–210 ms swap-in), and may get none, as in the Settings
    failure above. A daemon sharing a process already has its slot.
  - The swapping plan's "Not in scope" rules out more than one guest in a host process, because each needs the shared
    cache's writable data at the same addresses. Taking turns avoids that.
  - First, time one switch on the phone: freeze, remap about 250 regions, reload ikernel's state. Under 10 ms is a
    guess, not measured. Check whether HongMeng's `mremap` can move regions aside instead of mapping them again.
  - To change: ikernel assumes one guest per host process (host pid records, fds, exit tracking, process-local tables).
  - Limits: only for daemons rarely busy at the same moment; a crash takes down every daemon sharing the process.
- [ ] Soak and regression tests (swapping phase 5):
  - host tests: 11 of the 24 that `scripts/test-host.sh` builds do not link on this branch, because the files they
    take from `kernel/` now need others (`swap_record.cpp`, `vm.cpp`, `host_caps.cpp`). The script stops at the first.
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

- 2026-12-25: APKs 669 to 671 on the phone: the keyboard works after a timer has rung, 7 of 7 (Milestone 2).
- 2026-12-25: APKs 658 to 668 on the phone: the keyboard comes up in Settings (3 of 3 starts on 666), and the Home Screen's icons after 34 to 42 s
  (668, 4 starts) with bluetoothd left out (Milestone 2).
- 2026-12-25: APKs 656 and 657 on the phone: Search opens after apps have been used, 7 of 8 pulls (Milestone 2).
- 2026-12-25: APKs 651 to 655 on the phone: Settings scrolls at 51 to 56 pictures a second instead of 40 to 44 (Milestone 2).
- 2026-12-25: APKs 639 to 650 on the phone: iOS draws on the GPU (Milestone 2). Settings scrolls at up to 45 pictures a second,
  25 on the CPU. A swapped-out program that is waited for is no longer forgotten: 19 of 20 app launches on 650.
- 2026-12-25: APKs 630 to 638 on the phone: the boot is not shorter (638: median 49 s of 5 starts, 629: 50 s of 12). What
  saved time was leaving out Face ID's service, which freezes the first app opened. 638: 20 of 20 app launches.
- 2026-12-24: APKs 622 to 629 on the phone: 32 of 32 app launches and 4 of 4 timers on 629. Two causes found: a message lost while a
  program is swapped out (a silent timer), and backboardd waiting for PowerLog's swapped-out service (a frozen screen).
- 2026-12-24: APK 621 on the phone: what was swapped in again is no longer killed for room, manageddeviced never; 19 of 20 app
  launches, Home Screen at 47 to 111 s.
- 2026-12-23: APKs 614 to 620 on the phone: the Clock's sound comes 1.4 to 12.6 s after the time (613: 12 to 30 s), 11 of 11 on 620.
- 2026-12-23: APKs 610 to 613 on the phone: Clock's timers and alarms sound (613: 6 of 6, 610: none in 4). The alarm waited for
  Face ID's daemon, which was refused a slot.
- 2026-12-22: APKs 583 to 610 on the phone: Clock's timers and alarms show their alert (609: 6 of 6); the sound is late or missing.
  Settings, Notes, Clock and Photos open in 21 of 24 launches on 608 and 610 (607: 5 of 12, 579: 26 of 28).
- 2026-12-22: APK 561 on the phone: the scan fix confirmed (launchd at 2.0 s, was 23.1 s), the haptics crash found and
  fixed, the 3-boot baseline recorded (Home Screen at 124, 209 and 171 s).
- 2026-12-22: APK 572 on the phone: services keep their slot until they have answered SpringBoard; Home Screen at 74, 60
  and 74 s.
- 2026-12-22: APKs 573 (the code before 572) and 574 (572 again) compared: Notes was as unreliable before. 574 is on the
  phone.
- 2026-12-22: APK 582 on the phone: the rare hang at launchd explained and recovered from (Milestone 1). Forced boots of
  580 and 581 recover (Home Screen at 20 to 66 s); normal boots of 580, 581 and 582 reach it at 34, 58 and 64 s, and open
  Notes (Settings seen in two of the three). 582 has the change of 579 too. The full scripts/test-host.sh was not run.
- 2026-12-22: APKs 577 to 579 on the phone: PosterBoard gets its slot again (a regression of 572); Settings, Notes, Clock and
  Photos opened in 26 of 28 launches.
- 2026-12-22: APK 576 on the phone: Notes opens as the second app in 7 of 7 boots; PerfPowerServices left out.
- 2026-12-22: APK 560 built: the shared cache's code is read through once per app update, not at every boot. Includes
  559.
- 2026-12-22: APK 559 built: startup stage timing in ikernel, and the logo and Home Screen told from iOS's frames. Not
  installed yet (the phone was not reachable). The 3-boot baseline is to be taken with it.
- 2026-12-21: Milestone 0 tooling landed (`--log-time`, app stage marks, `boot-times.py`, `devlink.py tap/open`).
  APK 558 adds idroid-installd and idroid-dns to the spare list.
- 2026-12-21: roadmap written. APK 556 boots to the Home Screen in about 4½ min. Photos opens. Settings after Photos
  fails (Milestone 3).

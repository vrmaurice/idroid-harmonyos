# Process swapping: a plan

*Draft, 2026-12-16. Phases 0–2 are done (results below); phases 3–5 are not started.*

## Why

On hosts that cap the processes an app may start, iOS gets 29 host processes. A HarmonyOS
VDE-AL10 enforces this: launchd was SIGKILLed at 31 live processes. Declared app processes
don't escape the cap either; one was SIGKILLed within 10–20 s, whether or not it exec'd. iOS
wants 60 or more.

Today the process budget (`kernel/proc.cpp`) decides who waits. Demand admission and XNU-style
dirty tracking got that phone to the Home Screen. It still evicts about 200 times in 5
minutes, and launchd spends about 70 s of CPU retrying spawns.

**Swapping** decouples iOS processes from host processes. An idle daemon is frozen and its
state saved, then its host process ends. Its guest pid, Mach task, ports and queued messages
stay in the arena. When something needs it again (a message, a timer, a signal, data on one
of its fds), ikernel recreates it in a new host process. iOS sees all its processes; the host
never sees more than the cap.

## What the code allows

Four facts from reading ikernel decide the design.

1. **Mach state already survives.** Ports, names, messages and tasks live in the arena
   (`ipc.cpp:159-201`), keyed by task slot. A new host process can adopt an existing slot
   with `become_task`, as a spawned child does today (`proc.cpp:1798-1815`).
2. **A new host process must be a fork-child of the same parent.** The arena's memfd is
   closed after mapping (`shm.cpp:164-174`), so only forks reach it. Exit tracking also uses
   `waitpid`/`waitid` on the child's host pid from its host parent (`proc.cpp:1256-1294`,
   `2335-2379`). Almost every daemon is a host child of launchd's process: launchd spawns
   xpcproxy, which execs in place. So **launchd's host process restores**, from a swapper
   thread.
3. **A lot of kernel state is process-local**, not in the arena:
   - kqueues and knotes, workloops (`kevent.cpp:119-135`);
   - workqueue state (`threads.cpp:89-117`);
   - psynch and ulock tables (`bsd.cpp:809, 886, 1108`);
   - mk_timers (`ipc.cpp:904-907`);
   - guest sigactions and pending signals (`signals.cpp:294-298`);
   - IOKit connections (`iokit.cpp:1202-1215`);
   - socket metadata (`bsd_net.cpp`);
   - memory-entry mappings (`memobj.cpp:86-106`);
   - the thread table `g_live` (`signals.cpp:148-173`).

   A process must serialize this itself before it ends, and its replacement must rebuild it.
4. **Threads of an idle daemon are parked in a few calls.** The dumps from the phone show
   almost only these:
   - `mach_msg` receive (x16 -31/-47, options 0x507000806);
   - `workq_kernreturn` park (368);
   - `ulock_wait` (515);
   - occasionally `kevent_id` (375).

   A receive-only `mach_msg` and a plain `ulock_wait` can be re-issued with the same
   registers. A parked workqueue thread can simply be recreated idle, since
   `workq_kernreturn` never returns to its caller's registers (`threads.cpp:489-499`).
   kevent waits loop internally and can be re-issued with their change list emptied, because
   the changes were already applied.

   Today `mach_msg` receive ignores EINTR and loops (`ipc.cpp:1459`), so stopping a thread in
   it needs a new exit path. There is no `thread_abort` (`mig.cpp`).

## Design

### Which processes can swap

A process may swap only when all of these hold:
- every thread is parked in a supported call (above), or a guest thread is stopped in a known
  state;
- it holds no IOKit connection, GPU context, HID service or host link (backboardd, audiomxd
  and the first process never swap);
- it owns no fileport, holds no POSIX lock, and has no `setitimer` armed;
- it is not core (launchd, logd, SpringBoard, backboardd…) and not stopped in a debugger.

Anything else is evicted as today (SIGKILL, then launchd restarts it), so the current
behaviour is the fallback for everything swapping doesn't cover. Phase 0 measures how many
daemons qualify.

### Swap-out (done by the process itself, like an exec)

1. **Stop.** The budget sets `Proc.swap_requested` and signals the process.
   - Every thread reaches a safe point. Parked waits get a new "swap" exit path that records
     a restart: pc back at the trap, the registers as they were on entry, and any send part
     or change list stripped.
   - Threads in guest code stop as `thread_suspend` already does (`signals.cpp:538-560`).
   - A thread that can't reach a safe point within about 200 ms aborts the swap. The process
     resumes and the budget falls back to eviction.
2. **Save memory.** The process walks `/proc/self/maps`; ikernel keeps no complete region
   table (`memobj.cpp:1026-1096`). For each region:
   - **Read-only shared cache** (patched pages included): skipped. The restored process
     inherits it from launchd's process through fork, as posix_spawn does (`loader.cpp:720`).
   - **Private memory** (heaps, stacks, dirty executable/dylib pages, the cache's writable
     segments, `ikernel-twice` memfds): copied into one new memfd per region. Memory isn't
     the constraint here; process slots are.
   - **Shared files** (`mem-<id>`, `ios-<id>`, POSIX shm): only path, offset and protection
     are recorded.
   - **Commpage and ThreadHost blocks**: recreated, not saved.
3. **Save kernel state.** The process-local tables listed above go into a *swap record*:
   - each thread's restart context: GPRs, FP state from the sigframe or `fast_q`, `tsd`,
     thread port name, signal mask;
   - workqueue registration and counts;
   - knotes and kqueues with their fds;
   - psynch, ulock and mk_timer state;
   - sigactions and pending signals;
   - cwd and memory-entry mappings.

   The record itself is a memfd.
4. **Hand over fds.** The process sends every fd it holds, plus the memory and record memfds,
   to launchd's process over SCM_RIGHTS on a socketpair (the fileport code already does
   this, `fileport.cpp:101-147`). Each fd keeps its number in the record.
5. **End.** The process marks `Proc.swapped` and `_exit`s **without** `on_exit` or
   `task_destroy`: no dead names, no `NOTE_EXIT`, receive rights stay. In launchd's process,
   `poll_children_status`/`wait4` reap a swapped child's host process silently and set
   `host_pid = 0`.

### Swap-in (done by launchd's process)

1. **Triggers:**
   - `enqueue` to a port whose `recv_task` is swapped sets a flag and wakes the swapper futex
     (`ipc.cpp:730`);
   - a signal sent to its pid;
   - the earliest saved timer deadline;
   - readiness on one of its held fds (launchd's process epolls them);
   - `task_for_pid` or memory access on its task.
2. **Fork.** The swapper thread forks, like posix_spawn. The child:
   - closes launchd's fds and `dup2`s the held fds back to their numbers (it inherits them
     all through the fork);
   - adopts the task slot, `g_self` and `host_pid`;
   - runs the `reset_after_fork` hooks, then resets the address space as exec does
     (`reset_keeping`);
   - maps each saved region `MAP_PRIVATE` from its memfd at its address (copy-on-write, no
     copy) and remaps the shared files.
3. **Rebuild.** It refills the process-local tables from the record, re-arms port hooks and
   timers, and recreates the watcher, epoll, timer and proc threads. It updates the
   host-pid-keyed arena records:
   - `Proc.host_pid`
   - `ExecImage` (`proc.cpp:182-201`)
   - `memobj Entry.owner`
   - fileports (none, by the eligibility rule)
4. **Resume.** It recreates each thread with its saved context. Restartable calls are re-issued
   from pc; parked workqueue threads go back to idle. Thread port names stay the same; host
   thread ids change (`thread_selfid` returns `gettid`, `bsd.cpp:1869`).
5. **Failure.** If anything fails, the child ends as a crash and `task_destroy` runs. That is
   exactly today's eviction, and launchd restarts the daemon.

### The budget with swapping

`shed_for_proc_budget` gains a cheapest tier: swap out a swappable, clean, idle process
instead of killing it. Demand admission stays as it is; a waited-for spawn or swap-in makes
room by swapping others out first. Swap-ins count against the same cap.

## Phases

Each phase ends in something testable on the emulator, with a low cap forced
(`--max-procs 20`) to reproduce the phone's pressure off-device, before testing on the phone
through the dev link.

| Phase | What | Done when | Estimate |
| --- | --- | --- | --- |
| 0. Measure | Add private-dirty memory (smaps_rollup), per-thread call kinds and a census of process-local objects (kqueues, IOKit connections, sockets, fileports, locks) to the stack dump. | We know which daemons qualify, and their memory cost. Go/no-go. | 1–2 days |
| 1. Freeze/thaw in place | Safe-point stop of every thread with restart records, then resume in the same process. New "swap" exit paths in `mach_msg` receive, ulock, kevent, workq park. | Every idle daemon survives repeated freeze/thaw; guest tests pass. | 3–5 days |
| 2. Serialize kernel state | Write the swap record, tear the process-local tables down, rebuild from the record, still in place. | Same as 1, through the record. | 1 week |
| 3. Real swap | Memory into memfds, fd handover, silent end, fork-from-launchd restore, arena host-pid updates. | A daemon swapped out and in on demand keeps answering its clients. | 1–2 weeks |
| 4. Triggers and budget | All wake triggers; swap-out as the budget's first choice; eviction as fallback. | Phone boots with far fewer evictions; apps open. | 3–5 days |
| 5. Hardening | ABI and guest tests for restartable calls; soak on emulator and phone; docs. | Stable over hours. | 1 week |

**Total: about 4–6 weeks.** Phase 0 can stop the project early and cheaply.

## Phase 0 results (2026-12-16, VDE-AL10, Home Screen up, 26 live processes)

ikernel now logs a `swap census` line per process in the stack dump (`kernel/swap_census.cpp`
plus a `census()` in ipc, kevent, iokit, gpu, memobj, fileport and signals).
`scripts/swap-census.py` joins it with each thread's wait and gives a verdict.

- **Threads:** every thread of all 26 processes was parked in a call that can be restarted or
  recreated. The only exception was one `kevent_id` in audiomxd, which serves a host link and
  never swaps anyway. Nothing was running guest code.
- **Memory to keep:** 0.2–3.7 MB of private dirty memory per daemon, and 9.9 MB for
  bluetoothd. That is about 20 MB for all 11 non-core daemons. RAM is not a concern.
- **Blockers:** none among the 11 non-core daemons.
  - No GPU contexts, HID connections, fileports, POSIX locks or interval timers.
  - IOKit connections were all plain user clients with no state beyond node and type:
    AppleKeyStore, IOPMrootDomain, IONetworkStack, AppleSMCKeysEndpoint,
    AppleMobileFileIntegrity. They can be saved.
- **Core processes:** the same checks pass for 14 of them (launchd being the swapper).
- **What the swap record must carry**, per daemon:
  - 30–55 kqueues (almost all workloops) and 10–35 knotes, of which up to 19 are Mach-port
    hooks;
  - 4–8 fds, typically 1 socket, 1 epoll and 3 `/dev` nodes;
  - 2–8 memory-entry mappings;
  - 1–2 armed mk_timers.

  The kevent/workloop state is the bulk of phase 2.
- **Demand:** 233 evictions in the first ~6 minutes, and 34 distinct daemons started through
  xpcproxy. The cap holds 26 at a time.

**Verdict: go.** Coverage was the main risk, and it is not a problem. Still unmeasured: how
often a swapped daemon would be woken (swap-in rate), which decides whether swapping
thrashes. Phase 1 should log message arrivals per idle daemon to estimate it.

## Phase 1 results (2026-12-16, VDE-AL10)

Freeze and thaw in place work. `freeze_threads` and `thaw_threads` are in `kernel/signals.cpp`,
and the rewinds are in `kernel/trap.cpp`.
- **How it stops threads.** A freeze holds a `thread_suspend` count on every guest thread.
  Threads in guest code stop at `kSuspendSignal`. Threads blocked in a call get `kSwapSignal`
  (61, no `SA_RESTART`); their wait returns interrupted and the call is rewound to its trap
  instruction:
  - a `mach_msg` loses its send part;
  - a `semaphore_wait_signal` becomes a `semaphore_wait`;
  - a `kevent*` loses its change list;
  - receives, `ulock_wait`, `sigsuspend` (`dispatch_main`'s main thread), reads, polls and
    `wait4` are re-issued as they were.

  Idle workqueue threads and a parked main thread count as dormant.
- **Drills.** Each process has a drill thread. `kill -62` freezes all its threads, holds them
  2 s and thaws them: `scripts/devlink.py drill --count N`.
- **Result: 603 freezes across ~30 processes and 16 drills, with 588 succeeding.**
  - Freezing took 2–4 ms, including SpringBoard (88 threads, 20 calls rewound), backboardd and
    launchd. Thawing took 11–1780 µs.
  - There were no crashes. SpringBoard kept animating and took a tap afterwards. Its launch of
    Settings was then deferred by the 29-process cap, which is the problem this work is meant
    to solve.
- **The 15 failures** were all a thread in a workloop's synchronous wait (`kevent_id`
  `NOTE_WL_SYNC_WAIT`): chronod 9, bluetoothd 2, profiled 2, audiomxd 1, wifid 1. That wait
  applies its changes and waits inside one step. Rewinding it needs the knote state handled,
  so it moves to phase 2. Until then such a freeze fails after 500 ms and thaws cleanly.
- **Swap-in rate.** `Task` now counts arrivals and quiet spells (≥2/10/30 s), and the census
  reports them. Over ~11 minutes from boot:
  - busy daemons (launchd, logd, notifyd, SpringBoard, backboardd, runningboardd) never went
    10 s without a message, so they would never swap;
  - idle daemons went quiet for ≥30 s about 0–50 times an hour each.

  Swapping after 30 s idle would mean a swap-in every few seconds system-wide. Today it is ~40
  full daemon restarts a minute.

## Phase 2 progress (2026-12-16, VDE-AL10)

The swap record (`kernel/swap_record.h`) is a list of tagged sections, one per module. Each
module has a round trip, run by every drill while the process is frozen: under the module's
own lock it writes its section, tears down what the section covers, rebuilds it from the
section and writes it again, and the two must match.

| Section | Covers | In place |
| --- | --- | --- |
| `THRD` | each frozen thread: GPRs, sp, pc, pstate, q0–q31, fpsr, fpcr, tsd, ports, signal mask, altstack, restart and sync-wait state | registers scrambled, then restored from the record |
| `SIGS` | guest dispositions, pending signals, reaping flags | dispositions torn down and rebuilt |
| `WORK` | bsdthread_register's registration, waiting requests, counts | rebuilt |
| `KEVT` | every kqueue and knote at its slot (the slots are the epoll and port-hook cookies), socket tables; the workloop hash and timer list are rebuilt | torn down and rebuilt |
| `IPCT` | task slot and armed mk_timer list | rebuilt |
| `BSDS` | psynch mutex grants, ulock waiter counts, rwlock sequence state | torn down and rebuilt |
| `TTLS` | each frozen thread's thread_locals (own cwd, assumed identity, I/O policies, workqueue worker) and the process's cwd | torn down and rebuilt |
| `IOKT` | IOKit connections and iterators at their numbers | rebuilt into new lists and compared |
| `MOBJ` | memory-entry mappings, CoW guards, out-of-line region notes | torn down and rebuilt |
| `IOSF` | IOSurface mappings | torn down and rebuilt |
| `VMAP` | guest page bitmap (set words only), cursors, read-only cache ranges, host holes | torn down and rebuilt |
| `NETS` | loopback datagram peers, inert control sockets, network-statistics sockets with their watches, NECP descriptors with their clients and flows (rebuilt into new mappings), the route watch | torn down and rebuilt |
| `BATT` | the battery's interest-notification clients (notifier, generation, references) | torn down and rebuilt |
| `WIFI` | kernel-event sockets and how far their watcher has delivered | torn down and rebuilt |
| `STAT` | registered statics (`swaprec::Static`): the guest's RLIMIT_NOFILE, I/O policies, wait-token and ID counters, dynamic sysctls, rewritten-code ranges, the image fd, files the kernel opened | zeroed and put back |
| `ELIG` | what only this host process can hold: a GPU context, fileports, POSIX locks, an armed itimer, asynchronous I/O, the torch, the audio link | checked: any of them refuses the swap |
| `LOAD` | shared cache layout and writable segments (a new process forked from launchd must have the same) | compared only |

Also in this step:
- **Workloop sync waits** (`kevent_id` `NOTE_WL_SYNC_WAIT`) now freeze. The thread keeps its
  knote and token, and the call is rewound with its change list (libdispatch re-issues it the
  same way after EINTR). The same wait resumes, unless the knote was woken and dropped while
  the thread was frozen.
- **`psynch_mutexwait`** is rewound.

**Result: 353 of 353 freezes across 10 drills succeeded, all 353 records rebuilt, with no
crash.** That includes chronod (a sync wait) and SpringBoard: a 180 KB record covering 47
threads with registers and a 130 KB kevent section. Records run from 6 KB to 180 KB, with a
median of 13 KB.

### Audit of process state (2026-12-16)

Every `thread_local` (29) and file-scope or function `static` (about 310) in `kernel/` was
checked against the record. A restored process is a fork of launchd's process, so it starts
with launchd's values: anything this process changed since its own exec must be recorded or
rebuilt. The rest fall into these groups:
- arena pointers and boot configuration, the same in every process;
- caches and log suppression, which can start empty;
- per-call scratch buffers and diagnostics;
- state only HID, GPU or host-link processes have, which never swap.

What was missing is now recorded:
- each thread's own cwd, assumed identity, I/O policies and workqueue worker (`TTLS`, found
  through `ThreadHost::tl_*`);
- about a dozen process statics (`STAT`), moved out of functions to namespace scope so that
  launchd's process registers the same list;
- battery clients and Wi-Fi event sockets (`BATT`, `WIFI`), first refused, then recorded;
- NECP descriptors and network-statistics sockets (`NETS`), which made configd, securityd,
  Spotlight, launchd and SpringBoard recordable.

The VM bitmap is written as runs of equal words, which took it from 282 KB to 3.5 KB.

**Result (10 drills): 358 of 358 freezes, 341 records rebuilt, no crash.** The other 17 were
refused on purpose:
- backboardd holds HID connections and services;
- audiomxd holds the audio link.

Neither ever swaps. Records run from 27 KB to 190 KB (SpringBoard), median 36 KB.

One earlier boot showed 14 securityd threads spinning in `mach_msg` receive (minutes of
system time, already before the first drill). It did not happen again, and it is a separate
bug from swapping.

Still to do in phase 3: start the battery and Wi-Fi watcher threads again, make every epoll
registration again from the knotes' `edge_*` fields, and reinstall the host sigactions from
the `SIGS` table.

## Phase 3 design (2026-12-17)

What the code map settled:
- **Who swaps.** Only processes whose guest parent is launchd. Their host process is a child of
  launchd's process (launchd spawns them, and xpcproxy execs into the same host process), so a
  restored process forked by launchd's process keeps the same host parent and `waitid` keeps
  working. Processes the record refuses (`ELIG`, HID, GPU, audio) never swap.
- **Identity.** Only `Proc.host_pid` changes (set by the restored process, as a spawned child
  sets its own). `ExecImage.fd` keeps its number, since fds are handed over by number. memobj's
  collector scans only live host pids, so for now a process with `mem-<id>` mappings is refused.
- **Transport.** launchd's process makes a `SOCK_SEQPACKET` pair at start-up, at a private
  number (2000 and up, kept across exec). Every process inherits it. A swapping process sends
  its fds (up to 253 a message, each tagged with its number), its memory memfds and the record
  memfd. The swapper thread in launchd's process keeps them per guest pid.
- **Fds.** All of them are handed over and restored to the same numbers, the epoll fd
  included. Epoll keys a registration by file and fd number, and launchd's process holding the
  files keeps them alive, so no registration has to be made again. Its number goes into `STAT`.
- **Memory**, per region of `/proc/self/maps` in the guest range:
  - read-only cache: inherited from launchd's process, except pages this process changed
    (pagemap shows them as private): those are saved and written back;
  - private file mappings (writable cache segments, images): the file is mapped again and the
    changed pages are written back;
  - private anonymous (heaps, stacks): only present or swapped pages, copied into a sparse
    memfd mapped back `MAP_PRIVATE`;
  - "mapped twice" memfds: grouped by inode, one new memfd mapped at every address;
  - commpage: installed again.
- **Threads.** Standing threads come back from `THRD`. Each new host thread runs
  `thread_prepare`, sets `TPIDR_EL0`, signals itself, and in the handler replaces the frame with
  the saved context (GPRs, sp, pc, pstate, q0–q31, fpsr, fpcr). `rt_sigreturn` then restores
  all of it, including the FP state. A rewound call is made again from its pc. Dormant threads
  (idle workqueue threads) are not recreated, and the workqueue counts drop by them.
- **Nothing taken after the snapshot.** A frozen thread counted as idle can still take a
  message or a work item and write it into guest memory before it parks (seen once in launchd
  during a snapshot). A swapping process first stops taking messages and work, and the
  snapshot is checked again (page hashes) just before the exit.
- **Pages without pagemap.** HarmonyOS refuses reads of `/proc/self/pagemap`. Anonymous memory
  keeps its pages that are not all zero (where smaps shows nothing swapped out, only among the
  resident ones, from mincore). A private file mapping with private pages keeps the pages that
  differ from the file. The read-only cache keeps the pages vm noted as written (as ranges).
  Shared file mappings (shm_open's and memobj's files) are mapped again by path; memobj's
  collector must count a swapped process's files as mapped.
- **Silent exit.** After launchd's process confirms it holds everything, the process marks
  `Proc.swapped`, holds no arena lock, and calls `exit_group` without `on_exit` or
  `task_destroy`. launchd's process reaps it quietly: `host_pid = 0`, the Proc stays used and
  not exited, and its ports keep queueing messages.
- **Restore.** launchd's swapper thread forks, as `posix_spawn` does. The child runs the same
  reset hooks, closes launchd's fds, `dup2`s the handed-over fds into place, takes the Proc and
  task slot, maps the memory, applies the record, starts the helper threads (epoll, timer,
  port watcher, battery and Wi-Fi watchers, drill), and recreates the threads.

Steps, each tested on the phone (or emulator) before the next:
1. **Swap-out snapshot:** a frozen process writes its memory and record into memfds and logs
   their sizes, then thaws. *Done (kernel/swap_out.cpp, run by every drill).* Result on the
   phone (8 drills): 274 snapshots, 17 refused (IOSurface files in SpringBoard and chronod,
   anonymous shared memory in Spotlight). No region changed between snapshot and check, and
   nothing faulted. Daemons save 0.5–6 MB (median about 1.5 MB) in 20–35 memfds, in 70–180 ms.
   launchd: 13 MB.
2. **Dry-run restore:** the memfds and fds go to launchd's process, which forks a child that
   rebuilds everything and checks it (record bytes, page hashes), then exits silently. The
   original keeps running throughout. *Written (kernel/swap_in.cpp):*
   - every module's round trip is split into `swap_save` and `swap_load` (swap_record.h);
     `build_record` writes them all, the guest-signal sections and MEMR;
   - the swapping process listens on an abstract SOCK_SEQPACKET socket under a name of its
     own and leaves a request in the arena; the swapper connects, reads the hello and answers
     "go" (a process that hears nothing in 3 s gives up and thaws). Then come its descriptors
     (number, file identity, close-on-exec), its memfds and a record memfd. Not inherited
     sockets: on the phone (HongMeng kernel, Linux interface) a socketpair every process holds
     stopped delivering once children closed their copies, and `pidfd_getfd` answers ENOSYS in
     launchd's process although the app's probe reports it working;
   - the swapper thread in launchd's process forks a restore child (`fork_for_restore`, as a
     spawn forks), which parks what it received above the process's highest descriptor, closes
     launchd's own, puts the process's back at their numbers, unmaps launchd's guest memory
     but for the cache ranges the process keeps, maps the process's regions, installs the
     commpage, loads every section, then checks memory hashes, file identities and every
     section written again, and answers over the session socket;
   - the restore child answers instead of exiting with a status, since launchd's process may
     reap it with `waitpid(-1)`; the swapper ends a child that hangs for 8 s;
   - the restore child runs the resets a spawn's child runs (workqueue, kevent, IOSurface,
     IOKit, sync locks, vm's lock) before the descriptors come back: one hung on the
     workqueue lock another thread of launchd's process held at the fork;
   - a restore child is a host process the host's cap counts: it claims a place in the
     budget (`restoring`, counted by `count_live_procs`) before it is forked and, with none
     free, makes room as a spawn at the cap does, never shedding the process being swapped
     (`swap_keep`). A real swap needs no extra place: the swapped process frees its own.
   *Result on the phone (targeted drills, `devlink.py drill --only NAME`):* powerd,
   containermanagerd and tccd (and xpcproxy) rebuilt and checked in full: 239–260 regions,
   27–35 descriptors, 13 sections, about 150 ms each. Most other tries found no place the
   budget would shed at that moment.
3. **Real swap:** the original exits silently and the restored process resumes. Test: swap a
   quiet daemon out and back in on request, then check that it keeps answering.
   *Written (`devlink.py swap --only NAME`, signal 60):* the same handover; launchd's process
   answers "held", the process checks its memory once more (a change since the snapshot keeps
   it running), marks its `Proc` swapped (`host_pid` 0, not exited, task and ports kept) and
   exits silently. The swapper reaps the old host process and holds everything; after 10 s
   (until there are wake triggers) it claims a place and forks a restore child, which loads as
   in a dry run, then takes the `Proc` slot (`swap_become`), sets the host side of the guest
   dispositions again, starts the helper threads the record names (`swap_resume` in kevent,
   ipc, battery, wifi and the workqueue, and the drill thread), and recreates each standing
   thread: `thread_prepare`, its state, and a signal to itself whose handler writes the saved
   registers into the frame for `rt_sigreturn`. The main thread resumes on the restore child's
   own thread. A failed restore ends the process as killed (`swap_lost`).
   What a swapped process changes elsewhere: the budget and `wait4` skip it, `kill` to it is
   dropped (until wake triggers), memobj's collector frees nothing while one is out, and a
   swapped-in process gets a new process's grace from the budget.
   Found on the phone:
   - smaps showed no private pages for file mappings with changed ones (distnoted: 69 pages
     in 9 mappings, among them libpthread's workloop-function pointer): every page of a
     private file mapping is compared with the file;
   - an epoll descriptor passed to another process is no epoll there (`epoll_wait`: EINVAL):
     a restored process makes it again at the same number and registers every armed knote;
   - with its first thread gone a process's `/proc/<pid>/maps` reads empty (Linux), hence the
     main thread on the restore child's thread;
   - idle workqueue threads are not recreated but kept as orphans that the next request starts
     with REUSE (libpthread knows them; new workers left one more stack behind each swap);
   - a snapshot's own memfds are not the process's descriptors.
   *Result:* distnoted swapped out and back four times in a row; after each it answered a
   drill (its threads froze), and a dry run of a restored copy passed every check. tccd (3
   threads), keybagd and notifyd (336 regions) came back the same way. Swap-in takes 85–210
   ms. Not done: wake triggers (phase 4) and signals to a swapped process.

## Phase 4 (2026-12-17)

*Written:*
- **Triggers.** A message to a port whose receiving task is swapped out sets the task's
  `wanted` flag (in the arena) and wakes the swapper futex. A signal sent to a swapped process
  is kept in its `Proc` (`swap_sigs`), sets `wanted`, and is raised again once it is back;
  SIGKILL ends it where it is (`swap_lost`). The swapping process sends its next EVFILT_TIMER
  in the hello and the swapper reads its next armed mk_timer from the port table: the earlier
  is when it comes back at the latest. The swapper epolls the held sockets and pipes: data on
  one wants it back. `task_for_pid` and memory access to a swapped task are not triggers yet.
- **Refusals.** A process whose next timer is within 10 s stays (it would be back at once), so
  does one mapping more than 32 memobj entries, and one that got a message while its threads
  stood still (`wanted` is set only from the mark on, so it would lie there unread; looked at
  before the mark, and once more right after it). A process that stays is killed by the budget
  for the next 5 minutes instead of being asked again.
- **The budget.** `shed_for_proc_budget` first asks a victim to swap out (a child of launchd,
  at least 15 s old: younger ones are still starting up) and waits up to 1.5 s; one that stays
  is killed as before. The swapper's own room-making kills only, since a swap-out needs that
  very thread. The budget no longer counts swapped processes as live.
- **memobj.** A swapped process's `Proc` names the memobj entries it maps; the collector counts
  them as mapped.

*Result on the phone (VDE-AL10, 7 minutes from a fresh start):* Home Screen up as before; 33
budget swap-outs, 29 swapped back in on demand (a message), none failed; 222 kills, 197 of
them processes younger than 15 s (boot churn the budget kills during their grace, which a swap
would not help). Of processes older than 15 s, 33 were swapped and 25 killed. No host faults,
no guest crashes. A tap on the Settings icon did not open the app (no app process started),
not looked into: the touch path, not swapping.

## Risks

- **Coverage.** If many idle daemons sit in calls that can't restart (`kevent_id`
  `NOTE_WL_SYNC_WAIT`, psynch condition waits, send-then-receive) or hold IOKit or socket
  state, few will qualify. Phase 0 answers this before anything is built.
- **Hidden process-local state.** A table missed in the record shows up as a daemon that
  misbehaves after swap-in. Mitigation: a census of every `thread_local` and static in
  `kernel/` during phase 2, plus guest tests that swap in a loop.
- **Guest-visible changes.** Host thread ids change across a swap. Anything caching
  `thread_selfid` or `/proc` details could notice.
- **Timing.** Swap-in costs a fork, mapping and thread creation, probably tens of milliseconds.
  It needs measuring, and it may need prefetching for hot daemons.
- **RAM.** Saved memory stays in memfds held by launchd's process, so swapping frees slots,
  not memory. Writing cold records to disk is a later option.
- **launchd's process grows in role.** It becomes the swapper and fd holder. A bug there takes
  down the system. The fallback (a failed restore becomes an ordinary crash) limits the
  damage.

## Not in scope

GPU-host hosts (no swapping of GPU clients), macOS guests, and running more than one guest in
a host process. The last is ruled out because every iOS process needs its own copy of the
shared cache's writable data at the same addresses.

## Opening apps (2026-12-18)

Apps opened from the Home Screen were killed by RunningBoard about 20 s later (0x8badf00d,
"scene-create watchdog transgression ... exhausted real (wall clock) time allowance of 19.55
seconds"): with the host's 29 processes all taken, the services an app needs at launch
(fontservicesd, mobilegestalt, ...) waited for a slot, and a daemon started for the app was
killed again 2 s later. Changes:
- RunningBoard's watchdog terminations (namespace 10, code 0x8badf00d) are not enforced, as
  under a debugger; other terminations are. Every guest-to-guest SIGKILL is logged with its
  sender.
- An app being opened (and for 2 minutes after) counts with SpringBoard and backboardd as a
  process the person waits on: services it waits for start first, daemons answering it are kept.
- An app spawn makes room at once and keeps trying for 10 s instead of being deferred.
- When the person waits, idle core daemons and background apps (all but launchd, runningboardd,
  logd, SpringBoard, backboardd and the app) may be swapped out (tier 4), never killed; a daemon
  in its cooldown may be swapped out; a daemon SpringBoard, backboardd or the app messaged in the
  last 20 s (ipc: Task::vip_in_ns) may be swapped out but not killed.

Result on the phone: Settings opens and stays open (main list drawn, still up 90 s later). The
run had 102 swap-outs (distnoted, usermanagerd, containermanagerd, cfprefsd, notifyd, PosterBoard,
securityd, lsd, keybagd, InputUI among them), 97 back in, no failed restore, no fault, no crash.
Only Settings was tried.

### Five apps in a row (2026-12-18, later)

With a dev-link `home` command (DevLink "home" presses the Home button through the panel link),
Settings, Notes, Clock, Calendar and Photos were opened one after another, 50 s each. Only Clock
opened (twice, two builds); the others hit RunningBoard's scene-create watchdog at 20 s, and
skipping the kill does not save them: SpringBoard gives the launch up and shows the Home Screen
again (Notes then crashed, SIGSEGV in the guest). The first Settings success was at the edge.

What the apps wait on (logged at the watchdog: messages they sent that nobody has received):
services launchd holds unstarted for want of a slot (profiled, accountsd, mobileactivationd,
AppSSODaemon, FileProvider, systemstatusd, ... queued 17-66 s), daemons swapped out and waiting
for a slot to come back, and their own main-thread ports (blocked on those). The host's 29
processes are taken by ~22 that stay plus a churn of ~20 services that each want one (333 kills,
154 swaps in 15 minutes). Budget priorities alone cannot fit an app's launch set into that.

Tried, kept: a swapped process wanted by SpringBoard/backboardd/the app gets room as they do;
spawns they wait for retry for 3 s; a daemon they messaged in the last 20 s is neither killed nor
swapped out.

Seen once each, not looked into: chronod host SIGSEGV in kevent::workloop_collect (memcpy to a
bogus event list, 0x86b80) right after a swap attempt thawed it with 4 rewound threads.

### Fewer launchd jobs (2026-12-18, morning)

The constrained prune list (tools/fwprep/launchd.go, stamp constrained-v6) now also leaves out
findmybeaconingd, captiveagent and AppSSODaemon (gone from the boot log) and names
WiFiCloudAssetsXPCService, which still starts: it is an XPC service inside WiFiPolicy.framework,
not a launchd job, so the prune does not reach it. Most other churners were disabled before and
re-enabled for cause (launchdReenabledLabels). The five-app run afterwards was no better: only
Clock opened, 8 watchdogs (7 before), 333 kills, 151 swaps, 919 deferred spawns (867 before).
Removing services one by one is too small a lever; each app's launch set still does not fit.

### What the apps' main threads wait on (2026-12-18, afternoon)

At the watchdog, ikernel now sends the app kDumpSignal, and the thread dump names each frame
from the shared cache's symbol tables (image`symbol+offset; local symbols read <redacted>).
In the run (Settings, Notes, Calendar did not open; 704 deferred spawns, 803 "making room"):

- Settings: main thread in SiriSetup -> AssistantServices -> xpc_connection_resume, a
  synchronous message to launchd (pid 1), which had 7 messages queued and had not answered.
- Notes: main thread in container_create_or_lookup_app_group_path_by_app_group_identifier,
  a synchronous XPC call to containermanagerd that nobody had received for 23 s.
- Calendar: main thread in EventKit, a synchronous XPC reply wait on a service still in
  xpcproxy (pid 38), i.e. one launchd was still starting.

Common cause: launchd makes room in its own spawn call. ensure_proc_budget_before_spawn
runs shed_for_proc_budget, whose swap-out waits up to 1.5 s for the victim, up to 15
rounds for a spawn SpringBoard waits on (50 for an app). While launchd sits in that call it
neither answers lookups nor starts the services the app's synchronous calls wait on, so one
slow slot holds up every launch behind it. Freeing more slots will not fix this; launchd has
to stop waiting in posix_spawn (make room asynchronously, or let a spawn start as a process
that waits for its slot outside launchd, like a swapped-out one being restored).

### launchd stops waiting for slots (2026-12-18, afternoon)

- try_swap_out no longer waits (it was up to 1.5 s a round): the process is asked and counts
  as being shed (budget_shed_ns, swap_asked_ns) until it is out (swap_mark_out), stays
  (swap_note_refused) or has not answered in swap_answer_ms.
- ensure_proc_budget_before_spawn waits for a slot only while something is on its way out,
  and only so long: an app 3 s, a spawn SpringBoard/backboardd/the app waits on 0.6 s, one
  with messages waiting 0.3 s, others not at all; then the spawn is deferred and launchd tries
  it again. Spawns that waited 200 ms or more are logged ("waited N ms for a slot").
  Measured: launchd's time in those waits fell from 301 s to 75 s in a 15-minute run.
- The programs every app calls while it opens (notifyd, configd, cfprefsd, distnoted, lsd,
  containermanagerd, usermanagerd, securityd, trustd, iconservicesagent, tccd, profiled,
  fontservicesd, pasteboardd, MobileGestaltHelper) are not swapped out for an app: each was
  wanted back by that app seconds later.

After this the apps' main threads no longer wait on launchd but on services that have no slot
(IconServices, containermanagerd, notifyd swapped out, the pasteboard): the 29 slots are still
too few for an app's launch set.

### Tuning the budget live

The budget's knobs live in the arena (BudgetTune) and can change while iOS runs: launchd's
process reads budget.conf beside ikernel.log once a second and logs "proc-budget: tuning now
(gen N): ..." with every value in effect; every process reads them. From the Mac:

    python3 -I scripts/devlink.py budget wait_app_ms=5000 keep=notifyd,cfprefsd,lsd
    python3 -I scripts/devlink.py budget swap_core=0
    python3 -I scripts/devlink.py budget reset          # the defaults
    python3 -I scripts/devlink.py restart iconservicesagent   # SIGKILL: launchd starts it again

Knobs: wait_app_ms, wait_vip_ms, wait_demand_ms, swap_answer_ms, swap_after_s, app_vip_s,
served_vip_s, cooldown_base_ms, swap_core (0/1), left_apps (apps not in front for app_vip_s
when another opens: 0 kept, 1 ended as jetsam would, 2 swapped out), app_first (1: for an
app's own spawn, SpringBoard's messages do not keep a daemon), keep, spare and boot (comma lists, "-" for
none; spare: never shed, and their spawns make room as the app's do; boot: until the first app opens, started
at the first message from anyone, and left alone for 20 s). budget.conf
stays across boots until `budget reset`. Code changes still need a rebuild and a boot: every
iOS process is a fork of launchd's process and runs the ikernel it booted with.

### Results with the spare list (2026-12-18, evening)

Same five apps, one boot (version 533, tuning at its defaults):

| run | opened | kills | swaps | watchdogs on apps |
|---|---|---|---|---|
| before launchd stopped waiting | Clock | 333 | 151 | Settings, Notes, Calendar, Photos |
| launchd waits only while something ends, keep list | Photos | 236 | 133 | Settings, Notes, Calendar |
| + spare (pkd, iconservicesagent, containermanagerd) | Settings, Notes, Clock | 186 | 106 | Notes (once), Photos |

Calendar's own spawn then found no slot in its 3 s: every candidate had messages waiting, among
them Spotlight and Settings, apps no longer in front. Next: an app the person has left is
swapped out for the one being opened even with messages waiting (they wait for it, not it for
them); Photos' main thread waits on a lock in PhotoLibraryServicesCore (assetsd).

### Apps left behind, app_first, and what each app waits on (2026-12-18, later)

- `left_apps` (default 1): when an app opens, an app not in front for `app_vip_s` gives its slot
  up, ended as jetsam would end it (swapped out, it came back at SpringBoard's next message).
  SpringBoard messages every app it knows all the time, which had kept them all.
- `app_first` (default 1): for an app's own spawn, and for a spare service's, a daemon is not
  kept just because SpringBoard messaged it (chronod's widget timelines, audiomxd, wifid): those
  had left Calendar's spawn and calaccessd's with nothing to shed.
- The processes the person waits on are SpringBoard, backboardd and the apps opened most
  recently, up to 12. Taken in slot order (8), iOS's own helper apps (InputUI, PosterBoard,
  WidgetRenderer, Spotlight, started again and again) filled the list and left the app just opened
  out of it: Calendar was ended as a left app two seconds after it started.
- At RunningBoard's watchdog ikernel also dumps the threads of up to three processes that hold
  the app's unread messages, and for a receive right in transit names the message that carries
  it (for a MACH_NOTIFY_PORT_DESTROYED, the process that held the right). That message's sender
  stays the kernel: made the old holder (its pid is the audit token's), SpringBoard crashed at
  boot.

What each app's main thread waited on, and the daemon that let it open once it was `spare`:

| app | waited on | spare |
|---|---|---|
| Settings | MobileGestaltHelper | yes, opens |
| Notes | accountsd | yes, opens |
| Photos | tccd | yes, opens |
| Calendar | calaccessd, tccd, then a message to launchd (XPC pipe, msgh_id 0x77303074) unread 20 s | not enough |

The spare list has a cost: each member is a slot no app can have. With linkd and calaccessd too,
22 of the 29 slots were never shed (14 core processes and 8 spares) and nothing opened after
Settings. The defaults are now pkd, iconservicesagent, containermanagerd(_system),
MobileGestaltHelper, accountsd and tccd. Next: spares that give their slot up when no app has
used them for a while, and why launchd leaves Calendar's message unread (launchd's own spawn
waits were under 200 ms then).

### The app in front, SpringBoard's helpers, and the frozen screen (2026-12-18, night)

- At RunningBoard's watchdog the log now names the job behind a service port launchd still holds
  (launchd's watch ports, recorded at each spawn), and dumps launchd too when it holds the app's
  messages. Calendar's stuck XPC call was to calaccessd, whose spawn was deferred.
- `app_first` also covers a service an app being opened has sent its first message to.
- `app_vip_s` is 40 s (at 120 s the two apps opened before still counted as opening, and nothing
  was left to shed). Only an app opened before the newest one has been left (at 40 s the app on
  screen was ended), and for the app's own spawn every running app has. The app in front is never
  shed or swapped out but for the next app the person opens: swapped out as it was left,
  SpringBoard froze switching apps.
- SpringBoard's helper apps (InputUI, WidgetRenderer, PosterBoard, Spotlight, SystemVoiceAssistant,
  InCallService) are never left apps and leave no app behind (ended, they were started again at
  once, ten times a round). PosterBoard and InputUI are in `keep`: swapped out, the launch animation
  froze and apps waited on the keyboard as they started.
- The screen froze on an app's tap three runs in four. `devlink.py dump SpringBoard` (any process:
  every thread's frames to ikernel.log) showed SpringBoard's main thread in its launch path, in
  AppRestrictions, waiting on a synchronous call to installcoordinationd, deferred 47 times and shed
  twice within seconds of starting. Made `spare` live, the frozen phone came back within 20 s, and
  Settings, Notes, Clock and Photos then opened on that boot. It is a default spare now.

Calendar, opened fifth, still finds every slot held by something protected (14 core processes,
9 spares, PosterBoard and InputUI, the app in front, daemons SpringBoard keeps busy), so
calaccessd never starts. Next: spares that give their slot up when no app has used them for a
while, or a slot kept free for the service an opening app waits on.

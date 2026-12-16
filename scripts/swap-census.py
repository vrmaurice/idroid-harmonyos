#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reads the swap census out of an ikernel log (docs/process-swapping-plan.md, phase 0).

ikernel logs one "swap census" line per process when it gets the dump signal (the app's log
sharing sends it to every process), right after each thread's "where it waits" line. This
puts the two together and says, for each live iOS process, whether process swapping could
take it out of its host process today, what it would cost to keep, and what stands in the way.

  python3 -I scripts/swap-census.py build/devlink/logs/idroid-logs-....zip
  python3 -I scripts/swap-census.py ikernel.log
"""

import re
import sys
import zipfile

# What a thread waits in, by its call number (x16): whether a swap could stop it there and
# re-issue or recreate the call later. Darwin BSD numbers are positive, Mach traps negative.
OK = {
    -31: "mach_msg", -47: "mach_msg2", 368: "workq park", 515: "ulock_wait", 544: "ulock_wait2",
    363: "kevent", 369: "kevent64", 374: "kevent_qos", -36: "semaphore_wait", -38: "semaphore_timedwait",
    -90: "mach_wait_until", 361: "parked main thread", 301: "psynch_mutexwait", 305: "psynch_cvwait",
    3: "read", 396: "read", 27: "recvmsg", 401: "recvmsg", 29: "recvfrom", 403: "recvfrom", 30: "accept",
    404: "accept", 93: "select", 407: "select", 230: "poll", 417: "poll", 7: "wait4", 400: "wait4",
    111: "sigsuspend", 410: "sigsuspend", -59: "swtch_pri", -60: "swtch", -61: "thread_switch",
}
MAYBE = {
    375: "kevent_id", 334: "__semwait_signal", 423: "__semwait_signal", -37: "semaphore_wait_signal",
    -39: "semaphore_timedwait_signal",
}
# From kCore in kernel/proc.cpp (the constrained list): never shed, so never swapped either.
CORE = {
    "launchd", "SpringBoard", "backboardd", "runningboardd", "configd", "logd", "securityd", "notifyd",
    "distnoted", "containermanagerd", "cfprefsd", "lsd", "powerd", "keybagd", "usermanagerd", "PosterBoard",
}
# What rules a process out (census key: reason).
# A plain IOKit connection is a registry node and a type (kernel/iokit.cpp, Connection): saved
# with the rest. One with a HID report queue, a FastPath mapping or the home button is not.
BLOCKERS = {
    "gpu_context": "GPU context", "io_conns_hid": "HID connection", "hid_services": "HID service",
    "fileports_held": "holds fileports", "posix_locks": "POSIX locks", "itimer": "interval timer",
}

# Processes that serve a host link from a thread of their own (kernel/hostlink.cpp).
HOST_LINKS = {"audiomxd", "backboardd"}

CENSUS = re.compile(r"ikernel: swap census pid (\d+) \((.*?)\) host (\d+):(.*)$")
THREAD = re.compile(r"ikernel: thread (\d+) \((.*?) pid (\d+)\): (.*)$")
CALL = re.compile(r"(running|in a call) pc \S+ lr \S+ x16 (-?\d+) x0 (\S+) x1 (\S+)")


def lines(path):
    if path.endswith(".zip"):
        with zipfile.ZipFile(path) as z:
            name = next(n for n in z.namelist() if n.endswith("ikernel.log"))
            yield from z.read(name).decode("utf-8", "replace").splitlines()
    else:
        with open(path, encoding="utf-8", errors="replace") as f:
            yield from (l.rstrip("\n") for l in f)


def classify(rest):
    if rest.startswith("not in guest code"):
        return "helper", "ikernel thread"
    m = CALL.search(rest)
    if not m:
        return "unknown", rest[:40]
    if m.group(1) == "running":
        return "busy", "running guest code"
    x16, x1 = int(m.group(2)), int(m.group(4), 16)
    if x16 in (-31, -47):
        # Receiving (options bit 0x2): re-issued as a receive. Sending only: it is not idle.
        if x1 & 0x2:
            return "ok", "mach_msg receive" + (" (after a send)" if x1 & 0x1 else "")
        return "busy", "mach_msg send"
    if x16 in OK:
        return "ok", OK[x16]
    if x16 in MAYBE:
        return "maybe", MAYBE[x16]
    return "unknown", f"call {x16}"


def read(path):
    census, threads, pending, own = {}, {}, {}, set()
    for line in lines(path):
        m = CENSUS.search(line)
        if m:
            pid = int(m.group(1))
            fields = dict(kv.split("=", 1) for kv in m.group(4).split())
            census[pid] = (m.group(2).rsplit("/", 1)[-1],
                           {k: int(v) if v.lstrip("-").isdigit() else v for k, v in fields.items()})
            threads[pid] = pending.pop(pid, [])
            own.add(pid)  # the thread that took the census reports itself next
            continue
        m = THREAD.search(line)
        if m:
            pid = int(m.group(3))
            if pid in own:
                threads[pid].append(classify(m.group(4)))
                own.discard(pid)
            else:
                pending.setdefault(pid, []).append(classify(m.group(4)))
    return census, threads


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    census, threads = read(sys.argv[1])
    if not census:
        sys.exit("no swap census in this log (an ikernel without it, or no dump was taken)")
    rows, eligible, total_copy, why_not = [], 0, 0, {}
    for pid, (name, c) in sorted(census.items()):
        ts = threads.get(pid, [])
        kinds = {k: sum(1 for t in ts if t[0] == k) for k in ("ok", "maybe", "busy", "unknown", "helper")}
        reasons = []
        if name in CORE:
            reasons.append("core")
        if name in HOST_LINKS:
            reasons.append("host link")
        reasons += [r for k, r in BLOCKERS.items() if c.get(k, 0) > 0]
        if kinds["busy"]:
            reasons.append("busy")
        if kinds["unknown"]:
            reasons.append("waits in " + ", ".join(sorted({t[1] for t in ts if t[0] == "unknown"})))
        if kinds["maybe"]:
            reasons.append("maybe: " + ", ".join(sorted({t[1] for t in ts if t[0] == "maybe"})))
        if not ts:
            reasons.append("no thread report")
        hard = [r for r in reasons if not r.startswith("maybe") and r != "core"]
        # Core processes are never shed today; swapping keeps their state, so they count, but
        # apart: a busy one (cfprefsd, notifyd) would swap in again at once.
        verdict = "no" if hard else "core" if "core" in reasons else "maybe" if reasons else "yes"
        if verdict in ("yes", "maybe"):
            eligible += 1
            total_copy += c.get("copy_kb", 0)
        for r in reasons:
            why_not[r.split(":")[0] if r.startswith(("maybe", "waits")) else r] = why_not.get(
                r.split(":")[0] if r.startswith(("maybe", "waits")) else r, 0) + 1
        rows.append((verdict, name, pid, c, kinds, reasons))

    print(f"{'swap?':6} {'process':28} {'pid':>5} {'keep MB':>8} {'thr ok/?/busy':>13} {'fds':>4} {'knotes':>6} "
          f"{'in/h@30s':>8}  why not")
    order = {"yes": 0, "maybe": 1, "core": 2, "no": 3}
    for verdict, name, pid, c, k, reasons in sorted(rows, key=lambda r: (order[r[0]], -r[3].get("copy_kb", 0))):
        fds = sum(v for key, v in c.items() if key.startswith("fd_"))
        # Swap-ins an hour were it swapped out after 30 s without a message: its quiet spells
        # of 30 s or more (kernel/ipc.cpp, Task::gaps_30s) over the time it has had messages.
        window = c.get("msg_window_s", 0)
        rate = f"{c.get('quiet_30s', 0) * 3600 / window:8.0f}" if window >= 60 else f"{'-':>8}"
        print(f"{verdict:6} {name[:28]:28} {pid:5} {c.get('copy_kb', 0) / 1024:8.1f} "
              f"{k['ok']:>5}/{k['maybe']}/{k['busy'] + k['unknown']:<5} {fds:4} {c.get('knotes', 0):6} {rate}  {'; '.join(reasons)}"
              + (f"  [IOKit: {c['io_classes']}]" if "io_classes" in c else ""))
    print()
    noncore = sum(1 for r in rows if r[1] not in CORE)
    core_ok = sum(1 for r in rows if r[0] == "core")
    print(f"{eligible} of {noncore} live non-core processes could swap (yes or maybe), keeping {total_copy / 1024:.1f} MB in all;"
          f" {core_ok} of {len(rows) - noncore} core ones could too.")
    print("Why not, by count: " + ", ".join(f"{r} {n}" for r, n in sorted(why_not.items(), key=lambda x: -x[1])))


if __name__ == "__main__":
    main()

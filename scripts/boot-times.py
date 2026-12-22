#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Boot and app-open measurements from an ikernel.log (docs/harmonyos-roadmap.md, Milestone 0).

  scripts/boot-times.py LOG            an ikernel.log, or a Share logs / devlink.py logs zip
  scripts/boot-times.py --prev ZIP     the zip's ikernel.prev.log (the boot before)

With --log-time (which the app passes on a constrained host), each line starts "[seconds]",
counted from the boot's start, and the app writes its own stages ("app: first frame",
"app: home screen drawn") on the same clock. Without it, only counts are reported.
"home screen drawn" is the Home Screen on iOS's screen, told from the frame itself; "home screen
ready" is idroid-installd's word, which can come while the Apple logo still stands. Until "boot
animation ends" the app's own animation covers iOS's screen, whatever is drawn there.

Landmarks: a guest process's first run is its first "fpac: pid N (path)" line. Every process
takes that recovery early, on this phone's CPU.
"""

import argparse
import collections
import re
import sys
import zipfile

STAMP = re.compile(r"^\[(\d+\.\d+)\] ")
FIRST_RUN = re.compile(r"fpac: pid (\d+) \(([^)]+)\): 1 branches")
APP_STAGE = re.compile(r"^app: (.*)$")
KERNEL_STAGE = re.compile(r"^ikernel: boot stage: (.*) \(\+(\d+) ms, cpu (\d+) ms\)$")
SHED = re.compile(r"proc-budget: shed pid \d+ \(([^,]+),")
HOST_KILL = re.compile(r"ended without notice: host signal 9")
DEFERRED = re.compile(r"proc-budget: deferred spawn of (\S+)")
OPENING = re.compile(r"proc-budget: opening (\S+): making room")
WATCHDOG = re.compile(r"explanation:([a-z-]+) watchdog transgression: app<([^(>]+)")
STARVED = re.compile(r"on the boot path: spare programs give way")
NOTHING = re.compile(r"proc-budget: nothing to shed")

HELPERS = {"InputUI", "WidgetRenderer_Default", "PosterBoard", "Spotlight", "SystemVoiceAssistant", "InCallService"}
NOT_RUN = object()

LANDMARKS = [
    ("launchd", "/sbin/launchd"),
    ("backboardd", "/usr/libexec/backboardd"),
    ("SpringBoard", "/System/Library/CoreServices/SpringBoard.app/SpringBoard"),
    ("PosterBoard", "/Applications/PosterBoard.app/PosterBoard"),
]


def read_lines(path, prev):
    if zipfile.is_zipfile(path):
        name = "ikernel.prev.log" if prev else "ikernel.log"
        with zipfile.ZipFile(path) as z:
            data = z.read(name)
    else:
        with open(path, "rb") as f:
            data = f.read()
    return data.decode("utf-8", "replace").splitlines()


def fmt(t):
    if t is None:
        return "—"
    m, s = divmod(t, 60)
    return "%5.1f s  (%d:%04.1f)" % (t, int(m), s)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--prev", action="store_true", help="a zip's ikernel.prev.log")
    args = ap.parse_args()
    lines = read_lines(args.log, args.prev)

    timed = False
    stages = []          # (t, what) from the app
    before = []          # (t, what, ms, cpu ms): ikernel up to its first program
    first_run = {}       # path -> t (or line number)
    sheds = collections.Counter()
    deferred = collections.Counter()
    host_kills = 0
    starved = 0
    nothing = 0
    opens = []           # [path, t_open, t_started, watchdog]
    watchdogs = []       # (t, kind, bundle)
    last_t = None

    for n, raw in enumerate(lines, 1):
        m = STAMP.match(raw)
        if m:
            timed = True
            t = float(m.group(1))
            line = raw[m.end():]
        else:
            t = None
            line = raw
        when = t if t is not None else None
        if t is not None:
            last_t = t
        a = APP_STAGE.match(line)
        if a:
            stages.append((when, a.group(1)))
            continue
        k = KERNEL_STAGE.match(line)
        if k:
            before.append((when, k.group(1), int(k.group(2)), int(k.group(3))))
            continue
        f = FIRST_RUN.search(line)
        if f:
            path = f.group(2)
            if path not in first_run:
                first_run[path] = when
            for o in opens:
                if o[0] == path and o[2] is NOT_RUN:
                    o[2] = when
            continue
        s = SHED.search(line)
        if s:
            sheds[s.group(1).rsplit("/", 1)[-1]] += 1
            continue
        if HOST_KILL.search(line):
            host_kills += 1
            continue
        d = DEFERRED.search(line)
        if d:
            deferred[d.group(1).rsplit("/", 1)[-1]] += 1
            continue
        o = OPENING.search(line)
        if o:
            opens.append([o.group(1), when, NOT_RUN, None])
            continue
        w = WATCHDOG.search(line)
        if w:
            watchdogs.append((when, w.group(1), w.group(2)))
            for op in reversed(opens):
                if op[3] is None and w.group(2).rsplit(".", 1)[-1].lower() in op[0].lower():
                    op[3] = w.group(1)
                    break
            continue
        if STARVED.search(line):
            starved += 1
        elif NOTHING.search(line):
            nothing += 1

    print("log: %s%s, %d lines, %s" % (args.log, " (prev)" if args.prev else "", len(lines),
                                         "timed" if timed else "no timestamps (an ikernel without --log-time)"))
    print("\n== boot")
    rows = [(t, "app: " + what) for t, what in stages]
    rows += [(first_run[path], name + " first runs") for name, path in LANDMARKS if path in first_run]
    rows.sort(key=lambda r: -1 if r[0] is None else r[0])
    for t, what in rows:
        print("  %-22s %s" % (fmt(t), what))
    if timed and last_t is not None:
        print("  %-22s last line" % fmt(last_t))

    if before:
        print("\n== ikernel, before its first program")
        for t, what, ms, cpu in before:
            print("  %-22s %6d ms  (cpu %6d ms)  %s" % (fmt(t), ms, cpu, what))

    print("\n== process budget")
    print("  sheds %d, host SIGKILLs %d%s" % (sum(sheds.values()), host_kills,
          " (more kills than sheds: something else kills)" if host_kills > sum(sheds.values()) else ""))
    print("  starvation escapes %d, 'nothing to shed' %d" % (starved, nothing))
    print("  shed most: " + ", ".join("%s %d" % kv for kv in sheds.most_common(10)))
    print("  deferred most: " + ", ".join("%s %d" % kv for kv in deferred.most_common(8)))

    print("\n== apps opened")
    if not opens:
        print("  none")
    for path, t_open, t_run, wd in opens:
        name = path.rsplit("/", 1)[-1]
        if t_run is NOT_RUN:
            took = "never ran"
        elif t_open is not None and t_run is not None:
            took = "%.1f s to first run" % (t_run - t_open)
        else:
            took = "ran"
        print("  %-22s %s%s: %s%s" % (fmt(t_open), name, " (SpringBoard helper)" if name in HELPERS else "", took,
                                       ", watchdog: " + wd if wd else ""))
    if watchdogs:
        print("\n== watchdogs")
        for t, kind, bundle in watchdogs:
            print("  %-22s %s %s" % (fmt(t), kind, bundle))
    return 0


if __name__ == "__main__":
    sys.exit(main())

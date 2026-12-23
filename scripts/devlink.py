#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The Mac's end of the app's developer link, for phones where adb cannot reach the app.

On HarmonyOS the Android app runs in a container (AnCo) that USB debugging (hdc) cannot
see into, and that cannot run anything hdc pushes. The app can reach this computer over the
local network, though: given this computer's address (Settings > Developer diagnostics >
Mac dev link), it asks here for a newer APK, sends its log archives here, and does what
this end asks of it.

  scripts/devlink.py serve [--port 8765] [--apk build/apk/idroid.apk]
      Serves the link (leave it running). Received files go under build/devlink/.
  scripts/devlink.py logs [--timeout 120]
      Asks the app for its logs (with every guest thread's stack) and waits for them.
  scripts/devlink.py update
      Asks the app to install the APK this end serves (the phone asks to confirm).
  scripts/devlink.py probe
      Asks the app to run its declared-process probe (Probe.java); the report arrives in
      build/devlink/logs as probe-*.txt after about three minutes.
  scripts/devlink.py drill [--count 1] [--every 15] [--only NAME]
  scripts/devlink.py swap --only NAME
      Swaps those processes out for real (process swapping, phase 3); they come back 10 s later.
      Asks the app for swap drills: every iOS process freezes all its threads, holds them
      2 s and thaws them (docs/process-swapping-plan.md, phase 1); ikernel.log says how.
  scripts/devlink.py budget KEY=VALUE ... | reset
      Sets the process budget's knobs while iOS runs (budget.conf, read once a second; see
      docs/process-swapping-plan.md "Tuning the budget live"), then prints the values in
      effect from the live log. "reset": the defaults.
  scripts/devlink.py args -- ARG ... | reset
      Options for ikernel from the next boot on (files/ikernel.args), no spaces within one.
      What programs log with os_log: --only NAME,NAME --log trap --guest-env OS_ACTIVITY_DT_MODE=1
  scripts/devlink.py restart NAME
      SIGKILLs the processes whose name contains NAME; launchd starts them again as needed.
  scripts/devlink.py dump NAME
      The processes whose name contains NAME log every thread's frames to ikernel.log.
  scripts/devlink.py tap X Y
      One tap on iOS's screen at X, Y (each 0..1, without the black sides `shot` shows); the app notes it in ikernel.log ("app: tap").
  scripts/devlink.py open NAME [--shot-after S]
      Home, then a tap on NAME's Home Screen icon (ICONS: the stock first page). With
      --shot-after, a screenshot S seconds later. scripts/boot-times.py times the opening.
  scripts/devlink.py shot
      The phone's screen, by hdc, to build/devlink/shot.jpeg.
  scripts/devlink.py push [--apk build/apk/idroid.apk]
      Copies the APK by hdc into HarmonyOS's Download folder (as idroid-devlink.apk), for a
      phone whose app has no link yet: open it from Files there to install it.

Endpoints (plain HTTP/1.0, one request a connection):
  GET  /apk/sha256   the served APK's SHA-256 (hex), or 404
  GET  /apk          the served APK
  GET  /cmd          the command waiting for the app ("logs", "update"), or empty
  POST /logs?name=N  a log archive from the app
  POST /live         the tail of the running boot's ikernel.log
"""

import argparse
import hashlib
import http.server
import os
import re
import socket
import subprocess
import sys
import time
import urllib.parse

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "devlink")
CMD = os.path.join(OUT, "cmd")
LOGS = os.path.join(OUT, "logs")
LIVE = os.path.join(OUT, "live-ikernel.log")
HDC = os.path.join(ROOT, "work", "ohos-toolchains", "toolchains", "hdc")
MAX_UPLOAD = 256 << 20


def lan_addresses():
    """This computer's IPv4 addresses that a phone on the same network could reach."""
    out = []
    for iface in ("en0", "en1", "en2"):
        try:
            a = subprocess.run(["ipconfig", "getifaddr", iface], capture_output=True, text=True).stdout.strip()
        except OSError:
            a = ""
        if a:
            out.append(a)
    if not out:
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect(("192.0.2.1", 9))  # no packet is sent: only picks the route
                out.append(s.getsockname()[0])
        except OSError:
            pass
    return out


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "idroid-devlink/1"
    apk = None  # set by serve()

    def log_message(self, fmt, *args):
        sys.stderr.write("%s %s - %s\n" % (time.strftime("%H:%M:%S"), self.client_address[0], fmt % args))

    def reply(self, code, body=b"", ctype="text/plain"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/apk/sha256":
            if not os.path.isfile(self.apk):
                return self.reply(404, b"no apk\n")
            h = hashlib.sha256()
            with open(self.apk, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            return self.reply(200, h.hexdigest().encode())
        if path == "/apk":
            if not os.path.isfile(self.apk):
                return self.reply(404, b"no apk\n")
            with open(self.apk, "rb") as f:
                data = f.read()
            return self.reply(200, data, "application/vnd.android.package-archive")
        if path == "/cmd":
            cmd = ""
            try:
                with open(CMD) as f:
                    cmd = f.read().strip()
                os.remove(CMD)
            except FileNotFoundError:
                pass
            if cmd:
                print("%s asked the app to: %s" % (time.strftime("%H:%M:%S"), cmd), flush=True)
            return self.reply(200, cmd.encode())
        return self.reply(404, b"unknown\n")

    def do_POST(self):
        url = urllib.parse.urlparse(self.path)
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > MAX_UPLOAD:
            return self.reply(400, b"bad length\n")
        data = b""
        while len(data) < length:
            chunk = self.rfile.read(min(1 << 20, length - len(data)))
            if not chunk:
                break
            data += chunk
        if len(data) != length:
            return self.reply(400, b"short body\n")
        if url.path == "/logs":
            name = urllib.parse.parse_qs(url.query).get("name", [""])[0]
            if not re.fullmatch(r"[A-Za-z0-9._-]{1,128}", name) or name.startswith("."):
                name = time.strftime("idroid-logs-%Y%m%d-%H%M%S.zip")
            os.makedirs(LOGS, exist_ok=True)
            dest = os.path.join(LOGS, name)
            with open(dest, "wb") as f:
                f.write(data)
            print("%s logs received: %s (%d bytes)" % (time.strftime("%H:%M:%S"), dest, len(data)), flush=True)
            return self.reply(200, b"ok\n")
        if url.path == "/live":
            tmp = LIVE + ".tmp"
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, LIVE)
            return self.reply(200, b"ok\n")
        return self.reply(404, b"unknown\n")


def serve(args):
    os.makedirs(OUT, exist_ok=True)
    Handler.apk = os.path.abspath(args.apk)
    httpd = http.server.ThreadingHTTPServer(("0.0.0.0", args.port), Handler)
    addrs = lan_addresses()
    print("devlink: serving %s on port %d" % (Handler.apk, args.port))
    print("devlink: in iDroid, Settings > Developer diagnostics > Mac dev link: %s" %
          (" or ".join("%s:%d" % (a, args.port) for a in addrs) or "(this Mac's Wi-Fi address):%d" % args.port))
    print("devlink: files go to %s" % OUT, flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


def ask(cmd):
    os.makedirs(OUT, exist_ok=True)
    with open(CMD, "w") as f:
        f.write(cmd + "\n")


def logs(args):
    before = set(os.listdir(LOGS)) if os.path.isdir(LOGS) else set()
    ask("logs")
    print("devlink: asked the app for its logs; waiting (the app looks every 5 s)...", flush=True)
    end = time.time() + args.timeout
    while time.time() < end:
        time.sleep(1)
        now = set(os.listdir(LOGS)) if os.path.isdir(LOGS) else set()
        new = sorted(now - before)
        if new:
            path = os.path.join(LOGS, new[-1])
            size = -1
            while size != os.path.getsize(path):  # the server may still be writing it
                size = os.path.getsize(path)
                time.sleep(0.5)
            print(path)
            return 0
    print("devlink: no logs within %d s (is the app open, and its Mac dev link set?)" % args.timeout,
          file=sys.stderr)
    return 1


def update(args):
    ask("update")
    print("devlink: asked the app to install the served APK; confirm on the phone")
    return 0


def drill(args):
    for i in range(args.count):
        if i:
            time.sleep(args.every)
        ask("drill " + args.only if args.only else "drill")
        end = time.time() + 30
        while os.path.exists(CMD) and time.time() < end:
            time.sleep(0.5)
        print("devlink: drill %d of %d %s" % (i + 1, args.count,
              "taken" if not os.path.exists(CMD) else "not taken (is the app open?)"), flush=True)


def swap(args):
    ask("swap " + args.only)
    end = time.time() + 30
    while os.path.exists(CMD) and time.time() < end:
        time.sleep(0.5)
    print("devlink: swap of *%s* %s" % (args.only, "taken" if not os.path.exists(CMD) else "not taken (is the app open?)"),
          flush=True)


def taken(timeout=30):
    end = time.time() + timeout
    while os.path.exists(CMD) and time.time() < end:
        time.sleep(0.5)
    return not os.path.exists(CMD)


def budget(args):
    def tunings():
        try:
            with open(LIVE, errors="replace") as f:
                return [l.strip() for l in f if "proc-budget: tuning" in l]
        except OSError:
            return []
    before = len(tunings())
    ask("budget " + " ".join(args.settings))
    if not taken():
        print("devlink: budget not taken (is the app open?)")
        return 1
    print("devlink: budget sent; waiting for ikernel to take it (the live log comes every 20 s)...", flush=True)
    end = time.time() + 60
    while time.time() < end:
        time.sleep(2)
        now = tunings()
        if len(now) > before:
            print(now[-1])
            return 0
    print("devlink: no new tuning line in the live log yet (an unchanged file is not reloaded)")
    return 1


def kernel_args(args):
    ask("args " + " ".join(args.words))
    print("devlink: ikernel.args %s (from the next boot on)" % ("taken" if taken() else "not taken (is the app open?)"))


def restart(args):
    ask("restart " + args.name)
    print("devlink: restart of *%s* %s" % (args.name, "taken" if taken() else "not taken (is the app open?)"))


def dump(args):
    ask("dump " + args.name)
    print("devlink: thread dump of *%s* %s (in the next live log)" % (args.name, "taken" if taken() else "not taken (is the app open?)"))


# The stock first Home Screen page (APK 556 on the VDE-AL10): icon centres, 0..1 of the screen,
# from a 1320x2120 screenshot. Rows at y 740, 987, 1233, 1480 and the dock at 1967; columns at
# x 320, 546, 772, 998, of which iOS's screen is 170 to 1150 (a tap's X is measured on it).
_COLS = [(x - 170) / 980 for x in (320, 546, 772, 998)]
_ROWS = [740 / 2120, 987 / 2120, 1233 / 2120, 1480 / 2120, 1967 / 2120]
_GRID = [["FaceTime", "Calendar", "Photos", "Camera"],
         ["Mail", "Notes", "Clock", "Maps"],
         ["TV", "App Store", "Games", "Health"],
         ["Wallet", "Settings", None, None],
         ["Phone", "Safari", "Messages", "Music"]]
ICONS = {name.lower(): (_COLS[c], _ROWS[r]) for r, row in enumerate(_GRID) for c, name in enumerate(row) if name}


def tap(args):
    ask("tap %.4f %.4f" % (args.x, args.y))
    print("devlink: tap at %.3f,%.3f %s" % (args.x, args.y, "taken" if taken() else "not taken (is the app open?)"), flush=True)


def open_app(args):
    where = ICONS.get(args.name.lower())
    if not where:
        print("devlink: no icon for %s; known: %s" % (args.name, ", ".join(sorted(ICONS))), file=sys.stderr)
        return 1
    ask("home")
    if not taken():
        print("devlink: Home not taken (is the app open?)", file=sys.stderr)
        return 1
    time.sleep(2)  # the Home Screen's animation
    ask("tap %.4f %.4f" % where)
    if not taken():
        print("devlink: tap not taken", file=sys.stderr)
        return 1
    print("devlink: tapped %s" % args.name, flush=True)
    if args.shot_after:
        time.sleep(args.shot_after)
        return shot(args)
    return 0


def home(args):
    ask("home")
    end = time.time() + 30
    while os.path.exists(CMD) and time.time() < end:
        time.sleep(0.5)
    print("devlink: Home %s" % ("pressed" if not os.path.exists(CMD) else "not taken (is the app open?)"), flush=True)


def probe(args):
    ask("probe")
    print("devlink: asked the app to run its probe; the report comes in about three minutes")
    return 0


def shot(args):
    if not os.path.isfile(HDC):
        print("devlink: no hdc at %s" % HDC, file=sys.stderr)
        return 1
    os.makedirs(OUT, exist_ok=True)
    remote = "/data/local/tmp/idroid-shot.jpeg"
    dest = os.path.join(OUT, "shot.jpeg")
    subprocess.run([HDC, "shell", "snapshot_display -f " + remote], check=True, capture_output=True)
    subprocess.run([HDC, "file", "recv", remote, dest], check=True, capture_output=True)
    subprocess.run([HDC, "shell", "rm -f " + remote], capture_output=True)
    print(dest)
    return 0


def push(args):
    if not os.path.isfile(HDC):
        print("devlink: no hdc at %s" % HDC, file=sys.stderr)
        return 1
    # The shell may write files into Download, but not make folders there.
    remote = "/storage/media/100/local/files/Docs/Download/idroid-devlink.apk"
    subprocess.run([HDC, "file", "send", os.path.abspath(args.apk), remote], check=True)
    print("devlink: on the phone, Files > Download > idroid-devlink.apk")
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="what", required=True)
    s = sub.add_parser("serve")
    s.add_argument("--port", type=int, default=8765)
    s.add_argument("--apk", default=os.path.join(ROOT, "build", "apk", "idroid.apk"))
    l = sub.add_parser("logs")
    l.add_argument("--timeout", type=int, default=120)
    sub.add_parser("update")
    sub.add_parser("shot")
    sub.add_parser("probe")
    d = sub.add_parser("drill")
    d.add_argument("--count", type=int, default=1)
    d.add_argument("--every", type=int, default=15)
    d.add_argument("--only", default="", help="drill only the processes whose name contains this")
    sw = sub.add_parser("swap")
    sw.add_argument("--only", required=True, help="swap out the processes whose name contains this")
    sub.add_parser("home")
    b = sub.add_parser("budget")
    b.add_argument("settings", nargs="+", help="KEY=VALUE ... or reset")
    ka = sub.add_parser("args")
    ka.add_argument("words", nargs="+", help="ikernel's options (after --), or reset")
    r = sub.add_parser("restart")
    r.add_argument("name", help="SIGKILL the processes whose name contains this")
    tp = sub.add_parser("tap")
    tp.add_argument("x", type=float)
    tp.add_argument("y", type=float)
    op = sub.add_parser("open")
    op.add_argument("name", help="a Home Screen icon's name (ICONS)")
    op.add_argument("--shot-after", type=float, default=0, help="seconds, then a screenshot")
    dp = sub.add_parser("dump")
    dp.add_argument("name", help="log every thread of the processes whose name contains this")
    u = sub.add_parser("push")
    u.add_argument("--apk", default=os.path.join(ROOT, "build", "apk", "idroid.apk"))
    args = p.parse_args()
    return {"serve": serve, "logs": logs, "update": update, "shot": shot, "push": push, "probe": probe, "drill": drill, "swap": swap, "home": home, "budget": budget, "args": kernel_args, "restart": restart, "dump": dump, "tap": tap, "open": open_app}[args.what](args) or 0


if __name__ == "__main__":
    sys.exit(main())

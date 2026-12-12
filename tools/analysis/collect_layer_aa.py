#!/usr/bin/env python3
"""Collect P7/P8 evidence for the 3D-layer AA from a connected device.

The normative runbook is docs/research/LAYER_AA_IDENTIFIERS_2026-12-12.md §11;
this tool performs the same steps so the three things that are easy to get
wrong are encoded instead of remembered:

  * `adb logcat -d` returns the whole buffer, so the `wc3aa` lines of the
    previous run would be mixed into this one.  Every collection clears the
    buffer first (`adb logcat -c`).
  * the AA mode is not an environment variable that adb can set: the host
    shell takes it from the launch intent, which the launcher builds from the
    saved settings.  A mode change therefore needs a new process; `collect`
    force-stops the package before launching, and prints the reminder that the
    mode itself must be chosen in the settings screen.
  * `aa_halo_check.py --expect-size` must be the back buffer size of *this*
    run, not the 1600x720 of the measured frame.  `halo` reads it from the
    `prepare mode=… WxH fmt=… ready` line of the collected log.

Exit codes: 0 ok, 1 the P7 gate ran but its goal was not met (safe, `--check`
said so), 2 unavailable or usage error (no adb, no device, no prepare line).

Usage:
    python3 tools/analysis/collect_layer_aa.py collect --launch
    python3 tools/analysis/collect_layer_aa.py collect --no-launch --wait 40
    python3 tools/analysis/collect_layer_aa.py shot build/aa_layer.png
    python3 tools/analysis/collect_layer_aa.py halo build/aa_off.png \
        build/aa_layer.png --layer 0,23,1600,541 --layer 414,580,181,103

`collect --launch` starts the game, so it is only run on an explicit request;
without `--launch` the tool collects from the process that is already running.
Top-level options (`--adb`, `--serial`) go before the subcommand.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_PKG = "wc3.recomp.debug"
# The activity keeps its namespace component under the debug applicationId.
DEFAULT_ACTIVITY = "wc3.recomp.Wc3GameActivity"
DEFAULT_LOG = ROOT / "build" / "aa.log"
ANALYZER = ROOT / "tools" / "analysis" / "analyze_gfx_layers.py"
HALO = ROOT / "tools" / "analysis" / "aa_halo_check.py"

PREPARE_RE = re.compile(r"prepare mode=\d+ (\d+)x(\d+) fmt=\d+")


def fail(msg: str) -> int:
    print("collect_layer_aa: " + msg, file=sys.stderr)
    return 2


def find_adb(explicit: str | None) -> str | None:
    if explicit:
        return explicit if Path(explicit).exists() else shutil.which(explicit)
    for env in ("ADB", "ANDROID_ADB"):
        value = os.environ.get(env)
        if value and Path(value).exists():
            return value
    found = shutil.which("adb")
    if found:
        return found
    for env in ("ANDROID_HOME", "ANDROID_SDK_ROOT", "ANDROID_SDK"):
        root = os.environ.get(env)
        if not root:
            continue
        for name in ("adb.exe", "adb"):
            candidate = Path(root) / "platform-tools" / name
            if candidate.exists():
                return str(candidate)
    return None


def adb_cmd(adb: str, serial: str | None, *args: str) -> list[str]:
    return [adb, *(("-s", serial) if serial else ()), *args]


def run(cmd: list[str], binary: bool = False,
        timeout: int = 180) -> subprocess.CompletedProcess:
    print("+ " + " ".join(cmd))
    return subprocess.run(cmd, capture_output=True,
                          text=not binary, timeout=timeout)


def require_device(adb: str, serial: str | None) -> str | None:
    p = run(adb_cmd(adb, None, "devices"))
    lines = [ln.split() for ln in (p.stdout or "").splitlines()[1:]
             if ln.strip()]
    ready = [ln[0] for ln in lines if len(ln) > 1 and ln[1] == "device"]
    if serial:
        return None if serial in ready else "device %s is not connected" % serial
    if not ready:
        return ("no device: connect one first "
                "(adb connect <ipv4-of-the-active-network>:5555)")
    if len(ready) > 1:
        return ("several devices connected (%s): pass --serial"
                % ", ".join(ready))
    return None


def collect(args: argparse.Namespace, adb: str) -> int:
    pkg = args.package
    state = "files/roc" if args.roc else "files"
    bridge = "/data/user/0/%s/%s/wc3_log_%s.txt" % (pkg, state, args.variant)
    out = Path(args.log)

    print("The AA mode is latched per process and comes from the saved launch "
          "settings (Video -> AA mode).")
    if args.launch:
        print("Starting the app: the mode saved right now is the one measured.")
    else:
        print("Collecting from the running process; pass --launch to start it.")

    p = run(adb_cmd(adb, args.serial, "logcat", "-c"))
    if p.returncode != 0:
        print("collect_layer_aa: warning: `logcat -c` failed; the buffer may "
              "still contain an earlier run", file=sys.stderr)
    run(adb_cmd(adb, args.serial, "shell", "am", "force-stop", pkg))
    if args.launch:
        p = run(adb_cmd(adb, args.serial, "shell", "am", "start", "-n",
                        "%s/%s" % (pkg, args.activity)))
        if p.returncode != 0 or "Error" in (p.stdout or ""):
            return fail("could not start %s/%s: %s"
                        % (pkg, args.activity,
                           (p.stderr or p.stdout or "").strip()))

    print("waiting %d s: enter a map now (menu alone exercises the menu layer)"
          % args.wait)
    for left in range(args.wait, 0, -10):
        print("  %d s" % left)
        time.sleep(min(10, left))

    p = run(adb_cmd(adb, args.serial, "shell", "run-as", pkg, "cat", bridge))
    if p.returncode != 0:
        return fail("cannot read %s (rc=%d): %s\n"
                    "  the package must be a debug build; RoC writes under "
                    "files/roc (pass --roc)"
                    % (bridge, p.returncode, (p.stderr or "").strip()))
    bridge_text = p.stdout or ""
    print("bridge log: %d line(s), %d `AA layer:` line(s)"
          % (len(bridge_text.splitlines()),
             bridge_text.count("AA layer:")))

    p = run(adb_cmd(adb, args.serial, "logcat", "-d", "-s", "wc3aa"))
    logcat_text = p.stdout or ""
    print("logcat: %d line(s)" % len(logcat_text.splitlines()))
    if not logcat_text.strip() and "wc3aa" in bridge_text:
        # Measured on device: the present lines are in the boot log (the
        # --wrap tee copies them) while the logcat ring has already rotated.
        print("  note: the buffer had no wc3aa line, but the bridge log has "
              "them; the tee'd copies are used")

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(bridge_text + logcat_text, encoding="utf-8")
    print("wrote %s" % out)

    p = subprocess.run([sys.executable, str(ANALYZER), str(out), "--check"])
    return p.returncode


def png_size(path: Path) -> tuple[int, int] | None:
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"\x89PNG\r\n\x1a\n" or \
            data[12:16] != b"IHDR":
        return None
    w, h = struct.unpack(">II", data[16:24])
    return int(w), int(h)


def shot(args: argparse.Namespace, adb: str) -> int:
    p = run(adb_cmd(adb, args.serial, "exec-out", "screencap", "-p"),
            binary=True)
    if p.returncode != 0 or not p.stdout:
        return fail("screencap failed: %s" % (p.stderr or b"").decode(
            "utf-8", "replace").strip())
    out = Path(args.path)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(p.stdout)
    size = png_size(out)
    if not size:
        return fail("%s is not a PNG (adb may have translated the stream)"
                    % out)
    print("wrote %s (%dx%d)" % (out, size[0], size[1]))
    return 0


def halo(args: argparse.Namespace) -> int:
    log = Path(args.log)
    if not log.exists():
        return fail("%s does not exist: run the collect step first" % log)
    sizes = PREPARE_RE.findall(log.read_text(encoding="utf-8",
                                             errors="replace"))
    if not sizes:
        return fail("no `prepare mode=… WxH fmt=… ready` line in %s: the "
                    "present filter never ran in this capture" % log)
    w, h = sizes[-1]
    expect = "%sx%s" % (w, h)
    print("back buffer from the prepare line: %s" % expect)

    cmd = [sys.executable, str(HALO), str(args.off), str(args.aa),
           "--expect-size", expect]
    for rect in args.layer:
        cmd += ["--layer", rect]
    for rect in args.same:
        cmd += ["--same", rect]
    p = subprocess.run(cmd)
    return p.returncode


def main(argv: list[str]) -> int:
    # Our own lines and the analyzer's share a pipe when the output is
    # redirected; without this the "back buffer ..." line can appear after the
    # verdict it explains.
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except AttributeError:      # pragma: no cover - Python < 3.7
        pass

    ap = argparse.ArgumentParser(
        description="Collect P7/P8 evidence for the 3D-layer AA.")
    ap.add_argument("--adb", help="explicit adb path (default: $ADB, PATH, "
                                  "$ANDROID_HOME)")
    ap.add_argument("--serial", help="device serial when several are connected")
    sub = ap.add_subparsers(dest="cmd")

    c = sub.add_parser("collect", help="pull the logs and run the P7 gate")
    c.add_argument("--package", default=DEFAULT_PKG)
    c.add_argument("--activity", default=DEFAULT_ACTIVITY)
    c.add_argument("--variant", default="debug",
                   help="build variant that named the log file (default: debug)")
    c.add_argument("--roc", action="store_true",
                   help="the RoC host keeps its log in files/roc")
    c.add_argument("--wait", type=int, default=25,
                   help="seconds to wait for the map (default: 25)")
    # Launching the game is the one step that must never happen by accident,
    # so it is off unless asked for.
    c.add_argument("--launch", dest="launch", action="store_true",
                   help="start the app; without it the running process is "
                        "collected")
    c.add_argument("--log", default=str(DEFAULT_LOG))

    s = sub.add_parser("shot", help="take one screenshot")
    s.add_argument("path", help="destination PNG path")

    h = sub.add_parser("halo", help="compare two screenshots (P8)")
    h.add_argument("off", help="screenshot with AA off")
    h.add_argument("aa", help="screenshot with the layer filter")
    h.add_argument("--layer", action="append", default=[], metavar="X,Y,W,H")
    h.add_argument("--same", action="append", default=[], metavar="X,Y,W,H")
    h.add_argument("--log", default=str(DEFAULT_LOG),
                   help="log the back buffer size is read from")

    args = ap.parse_args(argv)
    if not args.cmd:
        ap.print_help(sys.stderr)
        return 2
    adb = find_adb(args.adb)
    if not adb:
        return fail("adb not found (pass --adb or set $ADB)")

    if args.cmd == "collect":
        err = require_device(adb, args.serial)
        if err:
            return fail(err)
        return collect(args, adb)
    if args.cmd == "shot":
        err = require_device(adb, args.serial)
        if err:
            return fail(err)
        return shot(args, adb)
    return halo(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

#!/usr/bin/env python3
"""Summarise the W0 counter lines of a WC3 debug run (CP-0 §11.4 W0).

A build with `-DWC3_DEBUG_TAGS=PERF;GRAPHICS;AUDIO` prints, to logcat and
stderr, three families that the CP-0 sampler cannot give:

  [perf] periodic                                   <- dump trigger
  [perf] disp hle=.. lifted=.. dyn=.. pending=.. chain=../../../../..
  [perf] guest_ok calls=.. static=.. scan=.. range=.. miss=.. fast=../..
  [perf] qsort calls=.. elems=.. cmps=.. merge=.. merge_elems=..
  [perf] frames=512 fps=.. p50=.. p95=.. p99=.. max=..   <- per 512 presents
  <prefix>setstream rs=../.. ss=../.. tex=../.. stream=../.. idx=../.. vs=../.. ps=../..
  [wc3audio] mix xruns=.. buffer=.. burst=.. active=.. peak=.. clipped=.. callbackPeak=..

The counters are cumulative and one dump trigger prints the whole `[perf]`
group, so the **last complete group** is the window summary.  This tool finds
it, checks the invariant the counters do imply, and prints the derived numbers
each W-item needs:

  * disp: dispatch entries, target-resolved bodies per entry (a lower bound:
    a pending FN tail runs a body with no resolution bump) and the tail-chain
    histogram, which is what W3 (entry/exit cost) and the closed W4
    (one-pending drain) depend on.  A body count *above* the only possible
    iteration count (no `3+` bucket) is flagged as two mixed windows, never
    explained away by the bucket;
  * guest_ok: which rule answered the validator, how many scan entries came
    from the W2 inline path rather than from the wrapper, and a cross-check
    that must hold by construction: `answered - calls == fast_misses`, because
    only `wc3_guest_ok()` and the inline `wc3_guest_ok_fast()` reach the rule
    counters (only the tests call `wc3_guest_ok_scan()` directly).  A mismatch
    therefore means the instrumentation drifted, not that a hot path exists;
  * qsort: elements per call and comparisons per element, plus the split by
    path (W1b input).  The split is what makes an A/B readable: the gated merge
    runs only for one comparator and width, so `merge=0` means the A/B measured
    the insertion path twice, while `merge>0` with the same p50 means the merge
    is genuinely not faster.  A build without the two fields reports the split
    as absent, never as zero;
  * frames: the P0.1 frame-time probe — 512 presents per line, so p50/p95 are
    the pair PM-19 asks for and the period W8 tunes; it is a per-window time
    series, not a cumulative counter, and is read as such;
  * setstream: per-kind redundant share, the number W6 needs;
  * wc3audio: buffer/burst/xruns of the last mix report.

It never declares a gain: the numbers feed PM-19, they are not a result.  A
missing or inconsistent group is reported as such, never filled in.  The dump
runs from the bump path of any guest thread, so two dumps can interleave; a
group that received two lines of the same family is a mix of two windows and
is skipped, with the count printed.

Usage:
  adb logcat -d > run.log
  python tools/analysis/summarize_perf_log.py run.log [more.log ...] [--json]
  python tools/analysis/summarize_perf_log.py --self-test
"""
from __future__ import annotations

import argparse
import contextlib
import io
import json
import re
import sys
import tempfile
from pathlib import Path

DISP = re.compile(
    r"\[perf\] disp hle=(\d+) lifted=(\d+) dyn=(\d+) pending=(\d+) "
    r"chain=(\d+)/(\d+)/(\d+)/(\d+)\s*$")
GUEST = re.compile(
    r"\[perf\] guest_ok calls=(\d+) static=(\d+) scan=(\d+) range=(\d+) "
    r"miss=(\d+) fast=(\d+)/(\d+)\s*$")
QSORT = re.compile(
    r"\[perf\] qsort calls=(\d+) elems=(\d+) cmps=(\d+)"
    r"(?: merge=(\d+) merge_elems=(\d+))?\s*$")
FRAMES = re.compile(
    r"\[perf\] frames=(\d+) fps=([0-9.]+) p50=([0-9.]+) p95=([0-9.]+) "
    r"p99=([0-9.]+) max=([0-9.]+)\s*$")
GROUP = re.compile(r"\[perf\] (\S+)\s*$")
SETSTREAM = re.compile(
    r"setstream rs=(\d+)/(\d+) ss=(\d+)/(\d+) tex=(\d+)/(\d+) "
    r"stream=(\d+)/(\d+) idx=(\d+)/(\d+) vs=(\d+)/(\d+) ps=(\d+)/(\d+)")
AUDIO = re.compile(
    r"\[wc3audio\] mix xruns=(-?\d+) buffer=(-?\d+) burst=(-?\d+) "
    r"active=(\d+) peak=([0-9.eE+-]+) clipped=(\d+) callbackPeak=(\d+) us")

SET_KINDS = ("rs", "ss", "tex", "stream", "idx", "vs", "ps")


def new_group(why: str, where: str) -> dict:
    return {"why": why, "where": where, "disp": None, "guest": None,
            "qsort": None, "interleaved": False}


def attach(group: dict, key: str, value: tuple) -> None:
    """Store one family line; a second one in the same group is interleaving.

    `wc3_pc_dump()` prints the trigger marker and then the three family lines,
    and it runs from the bump path of any guest thread (GUEST_THREAD_MAX), so
    two dumps can interleave: A.disp, B.marker, B.disp, B.guest, B.qsort,
    A.guest, A.qsort.  The second dump's group then holds A's leftovers and its
    numbers are a mix of two windows, so it must not be summarised.
    """
    if group[key] is not None:
        group["interleaved"] = True
        return
    group[key] = value


def parse_text(text: str, source: str, groups: list, setstreams: list,
               audios: list, frames: list, unknown: list) -> None:
    cur = None
    for lineno, line in enumerate(text.splitlines(), 1):
        where = f"{source}:{lineno}"
        m = DISP.search(line)
        if m:
            if cur is None:
                cur = new_group("(no marker)", where)
                groups.append(cur)
            attach(cur, "disp", tuple(int(v) for v in m.groups()))
            continue
        m = GUEST.search(line)
        if m:
            if cur is None:
                cur = new_group("(no marker)", where)
                groups.append(cur)
            attach(cur, "guest", tuple(int(v) for v in m.groups()))
            continue
        m = QSORT.search(line)
        if m:
            if cur is None:
                cur = new_group("(no marker)", where)
                groups.append(cur)
            # The last two groups are None on a build that predates the W1b
            # merge split; 0 would claim "the merge ran zero times".
            attach(cur, "qsort",
                   tuple(None if v is None else int(v) for v in m.groups()))
            continue
        # A frame window is a time series of its own: it is printed per 512
        # presents, not by wc3_pc_dump(), so it must not join a counter group.
        m = FRAMES.search(line)
        if m:
            frames.append(({"frames": int(m.group(1)),
                            "fps": float(m.group(2)),
                            "p50": float(m.group(3)),
                            "p95": float(m.group(4)),
                            "p99": float(m.group(5)),
                            "max": float(m.group(6))}, where))
            continue
        m = GROUP.search(line)
        if m:
            cur = new_group(m.group(1), where)
            groups.append(cur)
            continue
        m = SETSTREAM.search(line)
        if m:
            vals = [int(v) for v in m.groups()]
            setstreams.append((dict(zip(SET_KINDS,
                                        zip(vals[0::2], vals[1::2]))), where))
            continue
        m = AUDIO.search(line)
        if m:
            audios.append(({"xruns": int(m.group(1)),
                            "buffer": int(m.group(2)),
                            "burst": int(m.group(3)),
                            "active": int(m.group(4)),
                            "peak": float(m.group(5)),
                            "clipped": int(m.group(6)),
                            "callback_peak": int(m.group(7))}, where))
            continue
        if "[perf]" in line:
            unknown.append(where + ": " + line.strip()[:120])


def complete(groups: list) -> list:
    return [g for g in groups
            if g["disp"] and g["guest"] and g["qsort"] and not g["interleaved"]]


def resets(done: list) -> list:
    """Groups where a cumulative counter went backwards (process restart)."""
    out = []
    for prev, cur in zip(done, done[1:]):
        names = ("disp", "guest", "qsort")
        if any(b is not None and a is not None and b < a
               for k in names for a, b in zip(prev[k], cur[k])):
            out.append(cur["where"])
    return out


def derive(group: dict) -> dict:
    hle, lifted, dyn, pending, c0, c1, c2, c3 = group["disp"]
    calls, static, scan, rng, miss, fast, fast_hit = group["guest"]
    qcalls, qelems, qcmps, qmerge, qmerge_elems = group["qsort"]

    # Only the `else` branch of dispatch_common() resolves a target and bumps
    # one of HLE/LIFTED/DYN; a pending FN tail runs a body with no bump, so
    # this sum is a lower bound of the bodies executed, never the total.
    resolved = hle + lifted + dyn
    entries = c0 + c1 + c2 + c3
    # chainN counts dispatch* entries by body count; 3P folds four or more.
    lower_bound = c0 + 2 * c1 + 3 * c2 + 4 * c3

    answered = static + scan + rng + miss
    # W1b: merge calls are a subset of the calls and of the elements, so a
    # split that violates that is two instrumentations mixed, not a hot path.
    split_known = qmerge is not None and qmerge_elems is not None
    return {
        "resolved_bodies": resolved,
        "entries": entries,
        "iterations_lower_bound": lower_bound,
        "resolved_minus_bound": resolved - lower_bound,
        "resolved_bodies_per_entry": (resolved / entries) if entries else None,
        "single_body_share": (c0 / entries) if entries else None,
        "pending_share": (pending / resolved) if resolved else None,
        "answered_minus_calls": answered - calls,
        "fast_misses": fast - fast_hit,
        "fast_hit_share": (fast_hit / fast) if fast else None,
        "qsort_elems_per_call": (qelems / qcalls) if qcalls else None,
        "qsort_cmps_per_elem": (qcmps / qelems) if qelems else None,
        "qsort_merge_calls": qmerge,
        "qsort_merge_elems": qmerge_elems,
        "qsort_merge_call_share":
            (qmerge / qcalls) if split_known and qcalls else None,
        "qsort_merge_elems_share":
            (qmerge_elems / qelems) if split_known and qelems else None,
        "qsort_merge_elems_per_call":
            (qmerge_elems / qmerge) if split_known and qmerge else None,
        "qsort_insertion_calls": (qcalls - qmerge) if split_known else None,
        "qsort_insertion_elems": (qelems - qmerge_elems) if split_known else None,
        "qsort_split_impossible":
            split_known and (qmerge > qcalls or qmerge_elems > qelems),
    }


def pct(part: float | None, whole: float | None) -> str:
    if not whole or part is None:
        return "n/a"
    return f"{100.0 * part / whole:.1f}%"


def fmt(x: float | None, digits: int = 2) -> str:
    return "n/a" if x is None else f"{x:.{digits}f}"


def summarize(paths: list[Path]) -> tuple[dict, list[str]]:
    groups: list = []
    setstreams: list = []
    audios: list = []
    frames: list = []
    unknown: list = []
    notes: list[str] = []
    for path in paths:
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            raise SystemExit(f"summarize_perf_log: {path}: {exc}")
        parse_text(text, str(path), groups, setstreams, audios, frames, unknown)

    done = complete(groups)
    restart = resets(done)
    mixed = [g for g in groups if g["interleaved"]]
    if mixed:
        notes.append(f"{len(mixed)} group(s) held two lines of the same "
                     "family (concurrent dump interleaving, e.g. "
                     + mixed[0]["where"] + "): they mix two windows and are "
                     "not summarised")
    if not done:
        notes.append(f"no complete [perf] group in {len(groups)} group(s) "
                     f"and {sum(1 for p in paths)} file(s): a group needs "
                     f"{1 << 26:,} bumps (WC3_PC_DUMP_EVERY), so a short or "
                     "idle run can stay below it — capture a match for longer "
                     "instead of reading a zero window")
    if len(done) > 1:
        notes.append(f"{len(done)} complete groups; the last one is the "
                     "window summary (counters are cumulative)")
    if restart:
        notes.append("counters went backwards at "
                     + ", ".join(restart[:5])
                     + " (process restart): a single-process run is needed "
                       "for one continuous window")
    if unknown:
        notes.append(f"{len(unknown)} unrecognised [perf] line(s), first: "
                     + unknown[0])

    data = {
        "files": [str(p) for p in paths],
        "groups": len(groups),
        "complete_groups": len(done),
        "restarts": restart,
        "interleaved_groups": [g["where"] for g in mixed],
        "unknown_perf_lines": unknown,
        "window": None,
        "setstream": None,
        "audio": None,
        "frames": None,
    }
    if done:
        last = done[-1]
        data["window"] = {
            "where": last["where"],
            "why": last["why"],
            "disp": dict(zip(("hle", "lifted", "dyn", "pending",
                              "chain0", "chain1", "chain2", "chain3p"),
                             last["disp"])),
            "guest_ok": dict(zip(("calls", "static", "scan", "range", "miss",
                                  "fast_calls", "fast_hit"), last["guest"])),
            "qsort": dict(zip(("calls", "elems", "cmps", "merge",
                               "merge_elems"), last["qsort"])),
            "derived": derive(last),
        }
    if setstreams:
        vals, where = setstreams[-1]
        data["setstream"] = {
            "where": where,
            "occurrences": len(setstreams),
            "kinds": {k: {"same": s, "total": t,
                          "redundant_share": (s / t) if t else None}
                      for k, (s, t) in vals.items()},
        }
    if audios:
        vals, where = audios[-1]
        data["audio"] = {"where": where, "occurrences": len(audios), **vals}
    if frames:
        fps_values = [f["fps"] for f, _ in frames]
        data["frames"] = {
            "windows": [{"where": w, **f} for f, w in frames],
            "count": len(frames),
            "fps_min": min(fps_values),
            "fps_max": max(fps_values),
            "fps_spread": max(fps_values) - min(fps_values),
        }
    return data, notes


def print_summary(data: dict, notes: list[str]) -> None:
    print(f"sources: {len(data['files'])} file(s), {data['groups']} [perf] "
          f"group(s), {data['complete_groups']} complete")
    for note in notes:
        print(f"  [warn] {note}")

    win = data["window"]
    if not win:
        return
    d = win["derived"]
    disp = win["disp"]
    guest = win["guest_ok"]
    qsort = win["qsort"]
    print(f"\nwindow: last complete group at {win['where']} "
          f"(trigger {win['why']!r})")

    print("\ndisp (cumulative over the window)")
    print(f"  entries={d['entries']:,}"
          f"  resolved bodies={d['resolved_bodies']:,}"
          f"  resolved/entry={fmt(d['resolved_bodies_per_entry'])} (lower bound)")
    print(f"  resolution: hle={disp['hle']:,}"
          f" ({pct(disp['hle'], d['resolved_bodies'])})"
          f" lifted={disp['lifted']:,}"
          f" ({pct(disp['lifted'], d['resolved_bodies'])})"
          f" dyn={disp['dyn']:,}"
          f" ({pct(disp['dyn'], d['resolved_bodies'])})")
    print(f"  dispatch_jmp VA deferrals={disp['pending']:,}"
          f" ({pct(disp['pending'], d['resolved_bodies'])})")
    print(f"  chain: exactly one body={disp['chain0']:,}"
          f" ({pct(disp['chain0'], d['entries'])}) one tail={disp['chain1']:,}"
          f" ({pct(disp['chain1'], d['entries'])}) two={disp['chain2']:,}"
          f" ({pct(disp['chain2'], d['entries'])}) 3+={disp['chain3p']:,}"
          f" ({pct(disp['chain3p'], d['entries'])})")
    print(f"  iterations lower bound={d['iterations_lower_bound']:,} "
          "(3+ folds four)")
    diff = d["resolved_minus_bound"]
    if diff >= 0 and disp["chain3p"] > 0:
        print(f"  resolved - lower bound = +{diff:,}: the 3+ bucket carries at "
              "least that many target-resolved bodies")
    elif diff >= 0:
        # Without a 3+ bucket every iteration resolves a target, so the body
        # count cannot exceed the histogram: the numbers are not one window.
        print(f"  [warn] resolved bodies exceed the only possible iteration "
              f"count by {diff:,} while 3+ is empty: the dump mixes two "
              "windows or a resolution bump moved out of the loop")
    else:
        print(f"  resolved - lower bound = {diff:,}: at least {-diff:,} body(ies)"
              " ran as a pending FN tail, whose bump path does not exist, so"
              " resolved/entry understates the mean")
    print("  use: W3 (dispatch entry/exit) reads entries and resolved/entry; "
          "the closed W4 needed exactly this histogram")

    print("\nguest_ok")
    answered = guest["static"] + guest["scan"] + guest["range"] + guest["miss"]
    print(f"  wrapper calls={guest['calls']:,}  static={guest['static']:,}"
          f" ({pct(guest['static'], guest['calls'])})"
          f" scan={guest['scan']:,} range={guest['range']:,}"
          f" miss={guest['miss']:,}")
    print(f"  answered rules={answered:,}  scan entries from the W2 fast path="
          f"{d['answered_minus_calls']:,}")
    print(f"  fast path: {guest['fast_calls']:,} entries, "
          f"{pct(guest['fast_hit'], guest['fast_calls'])} answered inline, "
          f"{d['fast_misses']:,} miss(es)")
    if d["answered_minus_calls"] != d["fast_misses"]:
        if d["answered_minus_calls"] < d["fast_misses"]:
            print(f"  [warn] fast-path misses ({d['fast_misses']:,}) exceed "
                  f"the rule hits that did not come through the wrapper "
                  f"({d['answered_minus_calls']:,}): the two numbers cannot "
                  "come from one instrumentation set (a fast hit must not "
                  "bump a rule counter)")
        else:
            print(f"  [warn] {d['answered_minus_calls'] - d['fast_misses']:,} "
                  "rule hit(s) came through neither the wrapper nor the fast "
                  "path: a direct wc3_guest_ok_scan() call site exists")
    else:
        print("  check: fast-path misses == rule hits outside the wrapper "
              "(only wc3_guest_ok() and wc3_guest_ok_fast() reach the rules)")
    print("  use: static+range is what the O(1) rule serves; scan+miss is the "
          "residue W2 part 2 would address")

    print("\nqsort")
    print(f"  calls={qsort['calls']:,} elems={qsort['elems']:,}"
          f" cmps={qsort['cmps']:,}"
          f"  elems/call={fmt(d['qsort_elems_per_call'])}"
          f"  cmps/elem={fmt(d['qsort_cmps_per_elem'])}")
    if d["qsort_split_impossible"]:
        print(f"  [warn] impossible path split: merge={d['qsort_merge_calls']:,}"
              f" of {qsort['calls']:,} call(s), {d['qsort_merge_elems']:,} of"
              f" {qsort['elems']:,} element(s).  The merge is a subset of both,"
              " so the two bumps do not come from one instrumentation set")
    elif d["qsort_merge_calls"] is None:
        print("  path split: absent (this build predates the W1b merge"
              " counters); W1b cannot be judged from it")
    else:
        print(f"  path split: merge={d['qsort_merge_calls']:,} call(s)"
              f" ({pct(d['qsort_merge_calls'], qsort['calls'])})"
              f" {d['qsort_merge_elems']:,} element(s)"
              f" ({pct(d['qsort_merge_elems'], qsort['elems'])})"
              f"  elems/merge-call={fmt(d['qsort_merge_elems_per_call'])}")
        print(f"              insertion={d['qsort_insertion_calls']:,}"
              f" call(s) {d['qsort_insertion_elems']:,} element(s)")
        if d["qsort_merge_calls"] == 0:
            print("  [warn] the W1b merge never ran: the gated comparator never"
                  " arrived, every accepted call had count <= 16, or the width"
                  " was not 4.  An A/B under this window compares the"
                  " insertion path with itself")
    print("  use: W1b's ceiling needs elems/call and cmps/elem on the merge"
          " path; the split tells whether the run exercised it at all.  The"
          " MSVCR80 ordering oracle is tools/msvcr80_qsort_oracle.py")

    fr = data["frames"]
    if fr:
        last = fr["windows"][-1]
        print(f"\nframe windows (P0.1 probe, one line per 512 presents; "
              f"last of {fr['count']} at {last['where']})")
        print(f"  frames={last['frames']} fps={last['fps']:.2f}"
              f"  p50={last['p50']:.1f}ms p95={last['p95']:.1f}ms"
              f"  p99={last['p99']:.1f}ms max={last['max']:.1f}ms")
        print(f"  fps across windows: {fr['fps_min']:.2f}..{fr['fps_max']:.2f}"
              f" (spread {fr['fps_spread']:.2f})")
        print("  use: the p50/p95 pair PM-19 asks for, and the period W8 "
              "tunes.  A window is dropped on a >1 s pause and the partial "
              "tail is never dumped, so the window count is a lower bound of "
              "presented frames; the numbers are per window, not cumulative, "
              "so the last line is the freshest and not the largest")
    else:
        print("\nframe windows: no [perf] frames= line (needs WC3_DEBUG_PERF "
              "and 512 presents in one window)")

    ss = data["setstream"]
    if ss:
        print(f"\nsetstream (last of {ss['occurrences']} report(s) at "
              f"{ss['where']})")
        kinds = sorted((k for k, v in ss["kinds"].items() if v["total"]),
                       key=lambda k: -(ss["kinds"][k]["same"] /
                                       ss["kinds"][k]["total"]))
        for kind in kinds:
            v = ss["kinds"][kind]
            print(f"  {kind:<7} same={v['same']:,}/{v['total']:,}  "
                  f"redundant={pct(v['same'], v['total'])}")
        if kinds:
            top = kinds[0]
            print(f"  highest: {top} at {pct(ss['kinds'][top]['same'], ss['kinds'][top]['total'])}"
                  " -> the W6 candidate")
        print("  use: W6 can only skip a Set* that re-sends the same value; "
              "a high share here is necessary, not sufficient (the call may "
              "still be needed for ordering)")
    else:
        print("\nsetstream: no line found (needs WC3_DEBUG_GRAPHICS and a "
              "thin_dump_stats trigger)")

    au = data["audio"]
    if au:
        period = (au["buffer"] / au["burst"]) if au["burst"] else None
        print(f"\nwc3audio (last of {au['occurrences']} report(s) at "
              f"{au['where']})")
        print(f"  xruns={au['xruns']} buffer={au['buffer']} "
              f"burst={au['burst']} active={au['active']} "
              f"peak={au['peak']:.4f} clipped={au['clipped']} "
              f"callback_peak={au['callback_peak']}us")
        print(f"  buffer/burst={fmt(period)}; xruns>0 means the period is too "
              "short for the device")
    else:
        print("\nwc3audio: no line found (needs WC3_DEBUG_AUDIO)")


def self_test() -> int:
    failures = 0

    def check(name: str, ok: bool, detail: str = "") -> None:
        nonlocal failures
        if ok:
            print(f"  ok   {name}")
        else:
            failures += 1
            print(f"  FAIL {name} {detail}")

    log = "\n".join([
        "I/wc3game( 123): [perf] periodic",
        "I/wc3game( 123): [perf] disp hle=10 lifted=80 dyn=5 pending=7 "
        "chain=6/4/2/1",
        "I/wc3game( 123): [perf] guest_ok calls=90 static=60 scan=25 range=10 "
        "miss=5 fast=50/40",
        "I/wc3game( 123): [perf] qsort calls=4 elems=400 cmps=1600",
        "I/wc3game( 123): [perf] frames=512 fps=59.93 p50=16.6 p95=16.8 "
        "p99=17.0 max=18.4",
        "I/wc3game( 123): [thin-d3d9] setstream rs=9/10 ss=3/10 tex=0/0 "
        "stream=7/10 idx=1/2 vs=4/4 ps=0/1",
        "I/wc3audio: [wc3audio] mix xruns=0 buffer=480 burst=96 active=3 "
        "peak=0.7000 clipped=1 callbackPeak=812 us",
        # Second, later group: must win over the first.
        "I/wc3game( 123): [perf] dump",
        "I/wc3game( 123): [perf] disp hle=20 lifted=100 dyn=0 pending=12 "
        "chain=10/10/10/10",
        "I/wc3game( 123): [perf] guest_ok calls=180 static=120 scan=30 "
        "range=20 miss=20 fast=70/60",
        "I/wc3game( 123): [perf] qsort calls=8 elems=800 cmps=4800 merge=3 "
        "merge_elems=600",
        # The P0.1 frame probe prints on its own schedule (per 512 presents),
        # so its lines sit between counter groups and must not join one.
        "I/wc3game( 123): [perf] frames=512 fps=59.68 p50=16.7 p95=16.9 "
        "p99=17.2 max=21.0",
        # An incomplete group after it must not replace it.
        "I/wc3game( 123): [perf] periodic",
        "I/wc3game( 123): [perf] disp hle=999 lifted=999 dyn=999 pending=999 "
        "chain=1/1/1/1",
        "I/wc3game( 123): [perf] something new",
    ])

    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "run.log"
        path.write_text(log, encoding="utf-8")
        data, notes = summarize([path])

    check("two complete groups", data["complete_groups"] == 2,
          str(data["complete_groups"]))
    win = data["window"]
    check("last complete group wins", win is not None and
          win["disp"]["hle"] == 20, str(win and win["disp"]))
    derived = win["derived"] if win else {}
    check("chain partition", win["disp"]["chain0"] == 10 and
          win["disp"]["chain3p"] == 10, str(win["disp"]))
    check("bodies", derived.get("resolved_bodies") == 120, str(derived))
    check("entries", derived.get("entries") == 40, str(derived))
    check("resolved per entry",
          abs(derived.get("resolved_bodies_per_entry", 0) - 3.0) < 1e-9,
          str(derived))
    # chain=10/10/10/10 bounds the iterations at 100 for 120 resolved bodies:
    # the 3+ bucket must carry at least 20 of them.
    check("resolved minus lower bound",
          derived.get("resolved_minus_bound") == 20, str(derived))
    check("single-body share",
          abs(derived.get("single_body_share", 0) - 0.25) < 1e-9, str(derived))
    check("fast misses", derived.get("fast_misses") == 10, str(derived))
    check("answered minus calls", derived.get("answered_minus_calls") == 10,
          str(derived))
    check("fast/scan cross-check quiet",
          not any("fast-path misses" in n for n in notes), str(notes))
    check("qsort ratios",
          abs(derived.get("qsort_elems_per_call", 0) - 100.0) < 1e-9 and
          abs(derived.get("qsort_cmps_per_elem", 0) - 6.0) < 1e-9,
          str(derived))
    check("qsort path split",
          derived.get("qsort_merge_calls") == 3 and
          derived.get("qsort_insertion_calls") == 5 and
          derived.get("qsort_insertion_elems") == 200 and
          abs(derived.get("qsort_merge_elems_per_call", 0) - 200.0) < 1e-9,
          str(derived))
    check("qsort split not flagged",
          derived.get("qsort_split_impossible") is False, str(derived))
    ss = data["setstream"]
    check("setstream parsed", ss is not None and
          ss["kinds"]["rs"]["same"] == 9 and ss["kinds"]["rs"]["total"] == 10,
          str(ss))
    check("setstream zero total kept", ss is not None and
          ss["kinds"]["tex"]["total"] == 0, str(ss))
    check("audio parsed", data["audio"] is not None and
          data["audio"]["buffer"] == 480 and
          data["audio"]["callback_peak"] == 812, str(data["audio"]))
    check("unknown perf line noted",
          any("unrecognised" in n for n in notes), str(notes))
    fr = data["frames"]
    check("frame windows parsed", fr is not None and fr["count"] == 2,
          str(fr))
    check("frame window is not an unknown line",
          not any("frames=" in u for u in data["unknown_perf_lines"]),
          str(data["unknown_perf_lines"]))
    check("frame fps range",
          fr is not None and abs(fr["fps_min"] - 59.68) < 1e-9 and
          abs(fr["fps_max"] - 59.93) < 1e-9 and
          abs(fr["fps_spread"] - 0.25) < 1e-9, str(fr))
    check("last frame window is the freshest",
          fr is not None and fr["windows"][-1]["p99"] == 17.2, str(fr))
    check("latest complete counter group survives frame lines",
          data["complete_groups"] == 2 and win is not None and
          win["disp"]["hle"] == 20, str(win and win["disp"]))
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        print_summary(data, notes)
    check("frame summary printed",
          "p50=16.7ms p95=16.9ms" in buf.getvalue() and
          "59.68..59.93" in buf.getvalue(), buf.getvalue()[-300:])

    # A counter going backwards is a process restart, not a bigger window.
    text = "\n".join([
        "[perf] periodic",
        "[perf] disp hle=100 lifted=100 dyn=0 pending=0 chain=10/10/10/10",
        "[perf] guest_ok calls=10 static=10 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=1 elems=10 cmps=20",
        "[perf] periodic",
        "[perf] disp hle=5 lifted=5 dyn=0 pending=0 chain=1/1/1/1",
        "[perf] guest_ok calls=1 static=1 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=1 elems=10 cmps=20",
    ])
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "restart.log"
        path.write_text(text, encoding="utf-8")
        data2, notes2 = summarize([path])
    check("restart detected", len(data2["restarts"]) == 1, str(data2["restarts"]))
    check("restart warned", any("went backwards" in n for n in notes2),
          str(notes2))
    check("restart keeps last window", data2["window"]["disp"]["hle"] == 5,
          str(data2["window"]))

    # bodies < the chain lower bound is not an error: it is the pending FN tail
    # path, which runs a body without a resolution bump.
    text = "\n".join([
        "[perf] periodic",
        "[perf] disp hle=1 lifted=1 dyn=0 pending=0 chain=10/10/10/10",
        "[perf] guest_ok calls=1 static=1 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=1 elems=1 cmps=0",
    ])
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "bad.log"
        path.write_text(text, encoding="utf-8")
        data3, _ = summarize([path])
    check("FN tail gap stays negative, not an error",
          data3["window"]["derived"]["resolved_minus_bound"] == -98,
          str(data3["window"]["derived"]))
    # A line without the two W1b fields is an older build, not a zero split.
    check("legacy qsort line reports the split as absent",
          data3["window"]["derived"]["qsort_merge_calls"] is None and
          data3["window"]["derived"]["qsort_insertion_calls"] is None,
          str(data3["window"]["derived"]))

    # The merge is a subset of the calls and the elements; a split that says
    # otherwise is two instrumentations mixed and must be named, not averaged.
    split_log = "\n".join([
        "[perf] periodic",
        "[perf] disp hle=0 lifted=10 dyn=0 pending=0 chain=1/0/0/0",
        "[perf] guest_ok calls=1 static=1 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=1 elems=10 cmps=20 merge=9 merge_elems=4",
    ])
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "split.log"
        path.write_text(split_log, encoding="utf-8")
        data3b, notes3b = summarize([path])
        buf3b = io.StringIO()
        with contextlib.redirect_stdout(buf3b):
            print_summary(data3b, notes3b)
    check("impossible qsort split named",
          "impossible path split" in buf3b.getvalue(), buf3b.getvalue())
    check("impossible split flagged in data",
          data3b["window"]["derived"]["qsort_split_impossible"] is True,
          str(data3b["window"]["derived"]))

    # A rule hit that came through neither the wrapper nor the fast path is a
    # direct wc3_guest_ok_scan() call site; the summary must name it.
    msg_log = "\n".join([
        "[perf] periodic",
        "[perf] disp hle=0 lifted=10 dyn=0 pending=0 chain=1/0/0/0",
        "[perf] guest_ok calls=6 static=5 scan=3 range=1 miss=1 fast=5/3",
        "[perf] qsort calls=1 elems=1 cmps=0",
    ])
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "direct.log"
        path.write_text(msg_log, encoding="utf-8")
        data4, notes4 = summarize([path])
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            print_summary(data4, notes4)
    text4 = buf.getvalue()
    check("direct scan call site named",
          "came through neither" in text4, text4)
    check("single-body share printed", "exactly one body=1" in text4, text4)

    # A dump interleaved with another dump is a mix of two windows: the
    # affected group must be skipped, and the clean one after it must win.
    mixed_log = "\n".join([
        "[perf] periodic",
        "[perf] disp hle=1 lifted=2 dyn=0 pending=0 chain=1/0/0/0",
        "[perf] periodic",
        "[perf] disp hle=3 lifted=4 dyn=0 pending=0 chain=1/0/0/0",
        "[perf] guest_ok calls=1 static=1 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=1 elems=1 cmps=0",
        # leftovers of the first dump land here
        "[perf] guest_ok calls=2 static=2 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=2 elems=2 cmps=0",
        # and a clean third dump after it
        "[perf] dump",
        "[perf] disp hle=9 lifted=9 dyn=0 pending=0 chain=2/0/0/0",
        "[perf] guest_ok calls=5 static=5 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=3 elems=3 cmps=0",
    ])
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "mixed.log"
        path.write_text(mixed_log, encoding="utf-8")
        data5, notes5 = summarize([path])
    check("interleaved group skipped", data5["complete_groups"] == 1,
          str(data5["complete_groups"]))
    check("interleaved group named",
          len(data5["interleaved_groups"]) == 1 and
          any("interleaving" in n for n in notes5),
          str(data5["interleaved_groups"]) + str(notes5))
    check("clean group after interleaving wins",
          data5["window"] is not None and data5["window"]["disp"]["hle"] == 9,
          str(data5["window"] and data5["window"]["disp"]))

    # A body count larger than the only possible iteration count (no 3+
    # bucket) cannot come from one window; the summary must say so instead of
    # blaming the 3+ bucket.
    over_log = "\n".join([
        "[perf] periodic",
        "[perf] disp hle=100 lifted=100 dyn=0 pending=0 chain=10/0/0/0",
        "[perf] guest_ok calls=1 static=1 scan=0 range=0 miss=0 fast=0/0",
        "[perf] qsort calls=1 elems=1 cmps=0",
    ])
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "over.log"
        path.write_text(over_log, encoding="utf-8")
        data6, notes6 = summarize([path])
        buf6 = io.StringIO()
        with contextlib.redirect_stdout(buf6):
            print_summary(data6, notes6)
    check("impossible body count warned",
          "exceed the only possible iteration count" in buf6.getvalue(),
          buf6.getvalue())

    # No group at all: main must fail rather than print a zero window.
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "empty.log"
        path.write_text("nothing here\n", encoding="utf-8")
        buf8 = io.StringIO()
        with contextlib.redirect_stdout(buf8):
            code = main([str(path)])
    check("empty log rejected", code == 1, str(code))
    check("empty log names the dump threshold",
          "67,108,864 bumps" in buf8.getvalue(), buf8.getvalue()[-300:])

    print("summarize_perf_log self-test: "
          + ("OK" if failures == 0 else f"{failures} failure(s)"))
    return 0 if failures == 0 else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="*", type=Path)
    parser.add_argument("--json", action="store_true",
                        help="machine-readable summary instead of text")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()
    if not args.logs:
        parser.error("give at least one log file")

    data, notes = summarize(args.logs)
    if args.json:
        print(json.dumps(data, indent=2, sort_keys=True))
    else:
        print_summary(data, notes)
    return 0 if data["window"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

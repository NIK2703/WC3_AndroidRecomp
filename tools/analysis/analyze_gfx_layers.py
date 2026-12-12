#!/usr/bin/env python3
"""Decode the layer-probe log written by the debug D3D9 thin bridge.

The probe (runtime/hle/d3d9/d3d9_thin.cpp, `#if WC3_DEBUG && WC3_DEBUG_GRAPHICS`)
prints, once per frame:

  GFXPROJ f=<frame> i=<idx> d=<draw> persp=<0|1> m32=<float> m00=<float> m11=<float>
  GFXCLS  f=<frame> d=<draws> ... runs=<n> <SIG>:<len> ...
  GFXRECT f=<frame> vp=<x>,<y>,<w>,<h> ... [sc=...]
  GFXFVF  f=<frame> n=<n> <code> ...
  GFXUI   f=<frame> ui=<ptr> world=<ptr> portrait=<ptr> ...

`SIG` is a 16-bit run key: low byte = raster state, bits 8..9 = viewport index,
bits 12..14 = projection index (index into this frame's GFXPROJ table).

Usage:
    python3 tools/analysis/analyze_gfx_layers.py <log> [--frame N] [--summary]
                                                 [--aa] [--check] [--self-test]

--summary prints the per-scene projection census (the layer discriminator).
--frame N prints one frame's runs decoded to layer names.
--aa prints the layer-mask protocol evidence (carrier, per-frame counters,
  surface descriptions) and the present-side AA mode lines.
--check runs the P7 gate over the same evidence and exits 0 (ok), 1 (safe but
  the goal was not met) or 2 (an invariant was violated).  --self-test checks
  the gate itself against synthetic logs; it is in T0 as `--test aa_p7`.
"""

import argparse
import collections
import re
import sys


STATE_BITS = ((1, "vdecl"), (2, "xyzrhw"), (4, "L"), (8, "Z"),
              (16, "W"), (32, "P"), (64, "A"))

AA_LINE = re.compile(r"(?:AA layer|layer AA): (.*)")
AA_COUNTERS = re.compile(r"AA layer: f=(\d+) 3d=(\d+) ui=(\d+) markers=(\d+) "
                         r"untrusted=(\d+) unknown=(\d+)(?: surfw=(\d+))?")
GFXDESC = re.compile(r"GFXDESC f=(\d+) fmt=(\d+) usage=([0-9A-Fa-f]+) (\d+)x(\d+)")
LOGCAT_AA = re.compile(r"\[logcat I/wc3aa\] ?(.*)")
# The same lines straight out of `adb logcat`: threadtime and brief.
RAW_LOGCAT = re.compile(r"^(?:\d{2}-\d{2}|[A-Z][a-z]{2}\s+\d+)\s+"
                        r"\d\d:\d\d:\d\d\.\d+\s+\d+\s+\d+\s+"
                        r"[VDIWEF]\s+wc3aa\s*:\s?(.*)$")
BRIEF_LOGCAT = re.compile(r"^[VDIWEF]/wc3aa\s*(?:\(\s*\d+\))?\s*:\s?(.*)$")

# D3D9 formats the layer-mask protocol cares about (d3d9types.h).
FMT_NAMES = {
    21: "A8R8G8B8", 22: "X8R8G8B8", 23: "R5G6B5", 24: "X1R5G5B5",
    25: "A1R5G5B5", 26: "A4R4G4B4", 32: "A8B8G8R8", 33: "X8B8G8R8",
    50: "D32", 75: "D24S8", 80: "D16",
}


def fmt_name(fmt):
    return FMT_NAMES.get(fmt, "fmt%d" % fmt)


def state_names(sig):
    return "".join(name for bit, name in STATE_BITS if sig & bit) or "-"


def layer_name(m32):
    """The measured rule: UI projections carry m32 = +0.5, every camera is
    negative, the frame-reset ortho is 0 and never draws."""
    if m32 is None:
        return "?"
    return "ui" if m32 > 0.0 else "3d"


def parse(path):
    proj = collections.defaultdict(dict)   # frame -> idx -> (m32, persp, draw)
    rects = collections.defaultdict(list)
    frames = collections.defaultdict(list)  # frame -> [(sig, len)]
    aa = []                                # protocol lines, in log order
    counters = []                          # cumulative per-frame snapshots
    descs = []                             # surface GetDesc: (f, fmt, usage, w, h)
    for ln in open(path, errors="ignore"):
        m = AA_COUNTERS.search(ln)
        if m:
            counters.append(tuple(int(v) if v is not None else 0
                                  for v in m.groups()))
            continue
        m = AA_LINE.search(ln)
        if m:
            aa.append(m.group(1).strip())
            continue
        m = LOGCAT_AA.search(ln) or RAW_LOGCAT.match(ln) or BRIEF_LOGCAT.match(ln)
        if m:
            aa.append("wc3aa: " + m.group(1).strip())
            continue
        m = GFXDESC.search(ln)
        if m:
            descs.append((int(m.group(1)), int(m.group(2)),
                          int(m.group(3), 16), int(m.group(4)),
                          int(m.group(5))))
            continue
        m = re.search(r"GFXPROJ f=(\d+) i=(\d+) d=(\d+) persp=(\d) m32=([-\d.]+)"
                      r" m00=([-\d.]+) m11=([-\d.]+)", ln)
        if m:
            proj[int(m.group(1))][int(m.group(2))] = (
                float(m.group(5)), int(m.group(4)), int(m.group(3)),
                float(m.group(6)), float(m.group(7)))
            continue
        m = re.search(r"GFXRECT f=(\d+)(.*)", ln)
        if m:
            rects[int(m.group(1))].append(m.group(2).strip())
            continue
        m = re.search(r"GFXCLS f=(\d+) d=(\d+) .* runs=\d+(.*)", ln)
        if m:
            frames[int(m.group(1))] = [
                (int(h, 16), int(n))
                for h, n in re.findall(r"([0-9A-F]{4}):(\d+)", m.group(3))]
    return proj, rects, frames, aa, counters, descs


def summary(proj, frames):
    census = collections.Counter()
    for f, table in proj.items():
        census[tuple((i, round(v[0], 4), round(v[3], 4))
                     for i, v in sorted(table.items()))] += 1
    print("frames with a projection table: %d" % len(proj))
    for sig, n in census.most_common(8):
        print("%5d frames: %s" % (n, sig))

    print("\nframes with a decoded run list: %d" % len(frames))
    bad = 0
    for f, runs in frames.items():
        table = proj.get(f, {})
        seen_ui = False
        for h, _ in runs:
            pi = (h >> 12) & 7
            v = table.get(pi)
            is_ui = v is not None and v[0] > 0.0
            if is_ui:
                seen_ui = True
            elif seen_ui:
                bad += 1
                print("f=%d: 3D draw after the UI phase (proj %d)" % (f, pi))
                break
    print("frames with a 3D draw after the first UI draw: %d" % bad)


def detail(proj, rects, frames, want):
    table = proj.get(want, {})
    print("f=%d projections:" % want)
    for i, (m32, persp, draw, m00, m11) in sorted(table.items()):
        print("  i=%d first_draw=%d m32=%+.4f persp=%d m00=%.4f m11=%.4f  %s"
              % (i, draw, m32, persp, m00, m11, layer_name(m32)))
    for r in rects.get(want, []):
        print("  rect %s" % r)
    print("f=%d runs:" % want)
    for h, n in frames.get(want, []):
        pi = (h >> 12) & 7
        vp = (h >> 8) & 3
        v = table.get(pi)
        print("  vp%d proj%d %-9s %-4s x%d"
              % (vp, pi, state_names(h & 0xFF),
                 layer_name(v[0] if v else None), n))


def aa_report(aa, counters, descs):
    print("layer-mask log lines: %d" % len(aa))
    for line, n in collections.Counter(aa).items():
        print("  x%-4d %s" % (n, line))

    carriers = [l for l in aa if l.startswith("mask carrier")]
    if not aa and not counters:
        print("  no layer-AA lines: WC3_AA_MODE did not select a layer mode "
              "in this run")
    elif carriers and not any(l.endswith(" on") for l in carriers):
        print("  !! mask carrier off: the back buffer cannot carry the mask, "
              "so AA is bit-identical to off")
    elif not carriers:
        print("  carrier line is not in this log (truncated?); the counters "
              "below show whether the protocol ran")

    if counters:
        first, last = counters[0], counters[-1]
        df = last[0] - first[0]
        print("\nper-frame counters: %d snapshots, f=%d..%d (%d frames)"
              % (len(counters), first[0], last[0], df))
        if df > 0:
            print("  3d/frame=%.1f ui/frame=%.1f markers/frame=%.2f"
                  % ((last[1] - first[1]) / df,
                     (last[2] - first[2]) / df,
                     (last[3] - first[3]) / float(df)))
            print("  untrusted frames=%d unknown-projection draws=%d"
                  % (last[4] - first[4], last[5] - first[5]))
            print("  back-buffer surface writes that cancelled a frame=%d"
                  % (last[6] - first[6]))
        else:
            print("  no frame delta yet: log too short for a rate")

    print("\nsurface GetDesc calls logged: %d" % len(descs))
    for (fmt, usage), n in collections.Counter(
            (d[1], d[2]) for d in descs).most_common():
        print("  x%-4d %-9s usage=%08X" % (n, fmt_name(fmt), usage))
    hits = [d for d in descs if d[1] == 21]
    if hits:
        f, _fmt, usage, w, h = hits[0]
        print("  !! A8R8G8B8 surface desc at f=%d %ux%u usage=%08X: the mask "
              "carrier is observable by the guest (R-2)" % (f, w, h, usage))


# ---------------------------------------------------------------------
# P7 gate: the mask protocol invariants, machine-checked
#
# Same shape as tools/analysis/aa_halo_check.py: every criterion prints ok /
# note / unmet / FAIL, and the exit code says what the run proved.
#   0  the protocol ran and every invariant held
#   1  safe but the goal was not met (AA is bit-identical to off, or the
#      filter never prepared): nothing is broken, the run does not answer P7
#   2  an invariant was violated: this is the layer-halo case
# ---------------------------------------------------------------------

LAYER_MODES = ("layer-fxaa", "layer-smaa")


def _has(lines, needle):
    return any(needle in l for l in lines)


def _count(lines, needle):
    return sum(1 for l in lines if needle in l)


def aa_check(aa, counters, descs, out=print):
    fail = []
    unmet = []

    def ok(t):
        out("  ok    %s" % t)

    notes = []

    def note(t):
        notes.append(t)
        out("  note  %s" % t)

    def goal(t):
        unmet.append(t)
        out("  unmet %s" % t)

    def bad(t):
        fail.append(t)
        out("  FAIL  %s" % t)

    out("P7 layer-mask gate: %d protocol lines, %d counter snapshots, "
        "%d surface descriptions" % (len(aa), len(counters), len(descs)))

    if not aa and not counters:
        goal("no layer-mask lines at all: WC3_AA_MODE did not select a layer "
             "mode in this run, so the log proves nothing about P7")
        out("P7: UNMET (%d)" % len(unmet))
        return 1

    mode_lines = [l for l in aa if "mode env=" in l]
    layer_mode = any(("env=" + m) in l for l in mode_lines for m in LAYER_MODES)
    if layer_mode:
        ok("present pass selected a layer mode: %s" % mode_lines[-1].strip())
    elif mode_lines:
        goal("present pass is not in a layer mode (%s): run with "
             "WC3_AA_MODE=layer-fxaa or layer-smaa" % mode_lines[-1].strip())
    else:
        note("no present-pass mode line (WC3_AA_MODE read elsewhere / log "
             "truncated at the top)")

    # --- carrier: the alpha channel the mask travels in -------------------
    carrier_on = _has(aa, "mask carrier on")
    carrier_off = _has(aa, "mask carrier off")
    disarmed = _has(aa, "the present filter is switched off")
    if carrier_on:
        ok("back buffer carries the mask (mask carrier on)")
    elif carrier_off:
        if disarmed:
            goal("carrier off and the present filter switched off on purpose: "
                 "safe, but AA is bit-identical to off on this device")
        elif layer_mode:
            bad("carrier off and the present filter not switched off, while a "
                "layer mode is selected: the filter would read a constant "
                "alpha and smooth the whole screen including the UI")
        else:
            goal("carrier off with no layer mode selected: nothing was armed")
    else:
        note("no mask-carrier line in this log: the carrier decision happens "
             "at CreateDevice/Reset and may be above the captured range")

    if _has(aa, "has no alpha channel"):
        goal("swap-chain format has no alpha channel, so the present pass kept "
             "AA off: safe, but there is no mask to measure")

    # --- the bridge and the present pass agree on the mask ----------------
    # The filter tests the alpha mask only while the bridge says it is writing
    # one (wc3_aa_note_mask_armed).  That makes "filter on, mask not written"
    # - which would read the guest's Clear alpha as "every pixel is a 3D
    # layer" and smooth the whole screen, UI included - impossible by
    # construction, not merely unlikely.  What is left to observe is whether
    # the handshake reached the present module at all: an unresolved weak
    # symbol or a missed call site leaves the filter inert.
    arm = [l for l in aa
           if l.rstrip().endswith("layer mask armed")
           or l.rstrip().endswith("layer mask disarmed")]
    if not arm:
        if layer_mode and carrier_on:
            goal("layer mode and carrier are on, but the bridge never reported "
                 "the mask as armed: either the handshake did not reach the "
                 "present pass (AA inert) or the log starts after it")
        else:
            note("no mask-arming line in this log: the bridge never had a "
                 "device to write a mask on")
    elif arm[-1].rstrip().endswith("layer mask armed"):
        ok("bridge armed the mask; the present filter is testing it")
    else:
        goal("bridge disarmed the mask last (%s): the filter is off and the "
             "image is bit-identical to AA=off" % arm[-1].strip())

    # --- present pass actually prepared -----------------------------------
    if _has(aa, "ready"):
        ready = [l for l in aa if "ready" in l and "prepare" in l]
        ok("present filter prepared: %s" % ready[-1].strip())
    elif layer_mode and carrier_on:
        goal("the mask is being written but the present filter never logged "
             "'prepare ... ready': AA never ran")
    if _has(aa, "prepare failed at"):
        goal("present filter prepare failed at least once: %d attempt(s)"
             % _count(aa, "prepare failed at"))

    # --- counters ---------------------------------------------------------
    if not counters:
        note("no per-frame counter snapshot: the bridge ran fewer than 512 "
             "frames, so rates cannot be checked")
    else:
        first, last = counters[0], counters[-1]
        df = last[0] - first[0]
        if df <= 0:
            note("counter delta is zero: log too short for a rate")
        else:
            d3 = last[1] - first[1]
            dmark = last[3] - first[3]
            duntrusted = last[4] - first[4]
            if dmark < df:
                bad("seeds per frame < 1 (%.2f): a frame opened the takeover "
                    "without drawing the alpha seed, so those frames carry a "
                    "mask nobody wrote" % (dmark / float(df)))
            else:
                ok("seed quads per frame %.2f (>= 1: every opened frame was "
                   "seeded)" % (dmark / float(df)))
            if d3 <= 0:
                goal("no 3D-layer draw was classified in %d frames: the mask "
                     "marks nothing, AA has nothing to do" % df)
            else:
                rate = d3 / float(df)
                ok("3D-layer draws per frame %s"
                   % ("<0.01" if rate < 0.01 else "%.2f" % rate))
            if duntrusted >= df:
                goal("every one of %d frames cancelled the mask: AA never ran "
                     "(look at rtTexture / surfw / the Clear precondition)"
                     % df)
            elif duntrusted * 2 > df:
                note("%d of %d frames cancelled the mask (%.0f%%)"
                     % (duntrusted, df, 100.0 * duntrusted / df))
            else:
                ok("%d of %d frames cancelled the mask" % (duntrusted, df))
            dsurf = last[6] - first[6]
            if dsurf:
                note("%d back-buffer surface writes cancelled a frame"
                     % dsurf)
            dunknown = last[5] - first[5]
            if dunknown:
                note("%d draws ran with no readable projection and were treated "
                     "as non-layer (safe, no AA on them)" % dunknown)

    # --- guards that change the interpretation of the run -----------------
    if _has(aa, "state block applied"):
        note("AA-7 fired: the guest applied a state block, so the protocol and "
             "the filter are off for the rest of the session (counters after "
             "that point describe a disabled protocol)")
    if _has(aa, "the mask cannot be zeroed"):
        goal("a surface copy wrote the presented back buffer's alpha while "
             "render target 0 was a texture, so the mask could not be zeroed "
             "before the swap and the filter was switched off for the session: "
             "safe, but AA is bit-identical to off from that point on")
    if _has(aa, "a copy took the back buffer"):
        goal("a copy took the frame out of the back buffer while render "
             "target 0 was a texture, so its alpha could not be made to match "
             "the X8 device and the mode switched itself off for the session: "
             "safe, but AA is off from that point on")
    if _has(aa, "the guest read the front buffer"):
        goal("the guest read the front buffer, whose alpha carries the mask, "
             "so the mode switched itself off for the session: safe, but AA is "
             "off from that point on")
    if _has(aa, "the guest created an additional swap chain"):
        goal("the guest created an additional swap chain, whose back buffers "
             "and images do not carry the mask, so the mode switched itself "
             "off for the session: safe, but AA is off from that point on")
    if _has(aa, "reads back render state"):
        note("the guest read back a shadowed render state; it got its own "
             "value from the shadow, not the substituted one")
    if _has(aa, "SRCALPHASAT"):
        note("the guest uses D3DBLEND_SRCALPHASAT: source-alpha only, passed "
             "through unchanged (R-6 answered)")
    # R-2 is a property of the GFXDESC probe lines, not of a log sentence:
    # the guest asked for the back buffer's description and got the carrier
    # format back.  Grepping for a sentence here used to mean this note could
    # never fire.
    hits = [d for d in descs if d[1] == 21]
    if hits:
        note("the guest observed an A8R8G8B8 surface description (%d call(s), "
             "first at frame %d): the carrier is visible (R-2)"
             % (len(hits), hits[0][0]))
    elif not descs:
        note("the guest never called GetDesc on a logged surface: R-2 "
             "(A8R8G8B8 visible) is untested in this run, not disproved")
    nscratch = _count(aa, "slots live")
    if nscratch:
        note("%d frame(s) skipped AA because every scratch slot was live "
             "(the grid-flicker guard)" % nscratch)
    if _has(aa, "copy-back stays") or _has(aa, "scale blit stays"):
        note("the present pass is on the copy-back/scale path rather than the "
             "fused one (performance, not correctness)")

    code = 2 if fail else (1 if unmet else 0)
    out("P7: %s (%d FAIL, %d unmet, %d notes)" % (
        "FAIL" if fail else ("UNMET" if unmet else "PASS"),
        len(fail), len(unmet), len(notes)))
    return code


def selftest():
    import os
    import tempfile

    cases = []

    def log(carrier="on", mode="layer-fxaa", ready=True, counters=None,
            extra=(), raw=False, armed="armed"):
        # Present-side lines arrive either through the "[logcat I/wc3aa]"
        # marker or straight from `adb logcat`; both must parse.
        def aa_line(text):
            if raw:
                return ("12-12 10:00:00.123  1234  1250 I wc3aa   : " + text)
            return "[logcat I/wc3aa] " + text

        lines = []
        if mode is not None:
            lines.append(aa_line("mode env=%s requested=5 layerMask=1" % mode))
        lines.append("I/wc3thin: AA layer: mask carrier %s" % carrier)
        if armed:
            lines.append(aa_line("layer mask %s" % armed))
        if ready:
            lines.append(aa_line("prepare mode=5 1600x720 fmt=64 ready"))
        lines.extend(extra)
        for c in counters or []:
            lines.append("I/wc3thin: AA layer: f=%d 3d=%d ui=%d markers=%d "
                         "untrusted=%d unknown=%d surfw=%d" % c)
        return "\n".join(lines) + "\n"

    good = log(counters=[(512, 900, 400, 512, 3, 0, 0),
                         (1024, 1800, 800, 1026, 5, 0, 0)])
    cases.append(("good run", good, 0))

    off = log(carrier="off", ready=False, armed="disarmed",
              extra=["I/wc3thin: AA layer: back buffer format cannot carry "
                     "the mask; the present filter is switched off"],
              counters=[(512, 900, 400, 512, 512, 0, 0),
                        (1024, 1800, 800, 1024, 1024, 0, 0)])
    cases.append(("carrier off, filter disarmed", off, 1))

    unsafe = log(carrier="off", ready=False, armed="disarmed",
                 counters=[(512, 900, 400, 0, 0, 0, 0),
                           (1024, 1800, 800, 0, 0, 0, 0)])
    cases.append(("carrier off, filter not disarmed", unsafe, 2))

    nos = log(counters=[(512, 900, 400, 400, 0, 0, 0),
                        (1024, 1800, 800, 800, 0, 0, 0)])
    cases.append(("seed missing in some frames", nos, 2))

    allbad = log(counters=[(512, 900, 400, 512, 512, 0, 0),
                           (1024, 1800, 800, 1024, 1024, 0, 0)])
    cases.append(("every frame cancelled", allbad, 1))

    # A layer mode with a mask carrier but no arming line: the handshake never
    # reached the present pass, so the filter is inert.  Safe, but the goal is
    # not met and the log has to say so.
    noarm = log(armed=None, counters=[(512, 900, 400, 512, 0, 0, 0),
                                      (1024, 1800, 800, 1024, 0, 0, 0)])
    cases.append(("armed handshake missing", noarm, 1))

    nothing = "I/wc3thin: something else\n"
    cases.append(("no layer mode", nothing, 1))

    nonready = log(ready=False, counters=[(512, 900, 400, 512, 0, 0, 0),
                                          (1024, 1800, 800, 1024, 0, 0, 0)])
    cases.append(("filter never prepared", nonready, 1))

    nosb = log(extra=["I/wc3thin: AA layer: state block applied, the mask "
                      "protocol cannot follow it; AA off for this session"],
               counters=[(512, 900, 400, 512, 0, 0, 0),
                         (1024, 1800, 800, 1024, 0, 0, 0)])
    cases.append(("state block guard fired", nosb, 0))

    # A copy into the back buffer while render target 0 is a texture leaves an
    # alpha this module cannot zero before the swap.  The run stays safe (the
    # filter switches itself off) but it no longer proves the goal, even with
    # the arming line still saying "armed".
    stolen = log(extra=["I/wc3thin: AA layer: a surface copy wrote the "
                        "presented back buffer while render target 0 was a "
                        "texture; the mask cannot be zeroed, AA off for this "
                        "session"],
                 counters=[(512, 900, 400, 512, 0, 0, 1),
                           (1024, 1800, 800, 1024, 0, 0, 1)])
    cases.append(("surface copy stole the mask", stolen, 1))

    # AA-12: the guest reads the alpha back.  A copy out of the back buffer is
    # corrected in place (alpha 1, the X8 value) and leaves no trace in the log;
    # the two cases that cannot be corrected switch the mode off and must be
    # reported as unmet rather than silently passing.
    copyout = log(extra=["I/wc3thin: AA layer: a copy took the back buffer "
                         "and the X8 alpha cannot be painted; AA off for "
                         "this session"],
                  counters=[(512, 900, 400, 512, 0, 0, 1),
                            (1024, 1800, 800, 1024, 0, 0, 1)])
    cases.append(("copy out of the back buffer", copyout, 1))

    front = log(extra=["I/wc3thin: AA layer: the guest read the front buffer, "
                       "which carries the mask in its alpha; AA off for this "
                       "session"],
                counters=[(512, 900, 400, 512, 0, 0, 0),
                          (1024, 1800, 800, 1024, 0, 0, 0)])
    cases.append(("front buffer read", front, 1))

    chain = log(extra=["I/wc3thin: AA layer: the guest created an additional "
                       "swap chain; the mask lives in the implicit one, AA "
                       "off for this session"],
                counters=[(512, 900, 400, 512, 0, 0, 0),
                          (1024, 1800, 800, 1024, 0, 0, 0)])
    cases.append(("additional swap chain", chain, 1))

    raw = log(counters=[(512, 900, 400, 512, 3, 0, 0),
                        (1024, 1800, 800, 1026, 5, 0, 0)], raw=True)
    cases.append(("good run, raw adb logcat lines", raw, 0))

    # The present-side line formats a capture can contain.  This is a parser
    # test, not a verdict test: a line that does not parse still leaves the
    # gate green (it just cannot see the present pass), so a fixture whose
    # lines are silently dropped would pass for the wrong reason.  One did.
    samples = [
        ("marker", "[logcat I/wc3aa] prepare mode=5 1600x720 fmt=64 ready"),
        ("threadtime", "12-12 10:00:01.500  1234  1250 I wc3aa   : "
                       "prepare mode=5 1600x720 fmt=64 ready"),
        ("time", "Dec 12 10:00:01.500  1234  1250 I wc3aa   : "
                 "prepare mode=5 1600x720 fmt=64 ready"),
        ("brief", "I/wc3aa  ( 1234): prepare mode=5 1600x720 fmt=64 ready"),
    ]

    bad = 0
    with tempfile.TemporaryDirectory() as td:
        for name, line in samples:
            path = os.path.join(td, "fmt.log")
            with open(path, "w") as f:
                f.write(line + "\n")
            got = parse(path)[3]
            good = len(got) == 1 and "prepare mode=5" in got[0]
            if not good:
                bad += 1
            print("  %s %-32s parsed=%s"
                  % ("ok  " if good else "FAIL", name + " logcat line", got))
        for name, text, want in cases:
            path = os.path.join(td, "case.log")
            with open(path, "w") as f:
                f.write(text)
            got = aa_check(*parse(path)[3:6], out=lambda _line: None)
            mark = "ok  " if got == want else "FAIL"
            if got != want:
                bad += 1
            print("  %s %-32s exit=%d want=%d" % (mark, name, got, want))
    # R-2 is a property of the GFXDESC probe lines, so it is tested against
    # the lines rather than against the verdict: the note text has to appear
    # when the guest saw fmt=21 and must not appear otherwise.
    with tempfile.TemporaryDirectory() as td:
        r2 = [("guest saw the carrier format", 21, True),
              ("no GetDesc at all", None, False),
              ("guest saw the original format", 22, False)]
        for name, fmt, want in r2:
            path = os.path.join(td, "r2.log")
            with open(path, "w") as f:
                f.write(log(counters=[(512, 900, 400, 512, 3, 0, 0)]))
                if fmt is not None:
                    f.write("I/wc3thin: GFXDESC f=7 fmt=%d usage=00000000 "
                            "1600x720\n" % fmt)
            printed = []
            aa_check(*parse(path)[3:6], out=printed.append)
            got = any("A8R8G8B8 surface description" in l for l in printed)
            good = got == want
            if not good:
                bad += 1
            print("  %s %-34s note=%s want=%s"
                  % ("ok  " if good else "FAIL", name, got, want))
            samples.append(name)

    total = len(cases) + len(samples)
    print("self-test: %s (%d/%d)" % ("FAILED" if bad else "passed",
                                     total - bad, total))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log", nargs="?",
                    help="captured log (not needed with --self-test)")
    ap.add_argument("--frame", type=int)
    ap.add_argument("--summary", action="store_true")
    ap.add_argument("--aa", action="store_true",
                    help="layer-mask protocol evidence: carrier, counters, "
                         "surface descriptions, present-side AA lines")
    ap.add_argument("--check", action="store_true",
                    help="P7 gate: check the layer-mask invariants and exit "
                         "0 ok / 1 goal unmet but safe / 2 invariant violated")
    ap.add_argument("--self-test", action="store_true",
                    help="check --check itself against synthetic logs")
    a = ap.parse_args()
    if a.self_test:
        sys.exit(selftest())
    if not a.log:
        ap.error("the log file is required")
    proj, rects, frames, aa, counters, descs = parse(a.log)
    if a.frame is not None:
        detail(proj, rects, frames, a.frame)
        return
    if a.check:
        sys.exit(aa_check(aa, counters, descs))
    if a.aa:
        aa_report(aa, counters, descs)
        return
    summary(proj, frames)


if __name__ == "__main__":
    main()

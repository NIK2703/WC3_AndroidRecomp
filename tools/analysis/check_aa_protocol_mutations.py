#!/usr/bin/env python3
"""Mutation check for the layer-AA mask protocol (docs/research/LAYER_AA_*).

`--test aa_protocol` proves that `layer_aa.cpp` behaves as specified for the
scenarios it scripts.  It cannot prove that the scenarios would notice a change
in the protocol: a scenario can keep passing while the branch it was written
for is gone.  This tool answers that question for one mutation at a time.

For every mutation it:

  1. copies `runtime/hle/d3d9/layer_aa.cpp` and applies one textual edit,
  2. builds the mutated source against `tests/layer_aa_protocol_test.cpp`,
  3. runs every scenario and reports which one caught the mutation.

A mutation that no scenario catches is a hole in the gate, not a pass.  The
unmutated baseline is built and run first: a suite whose baseline is red would
report every mutation as "caught" and prove nothing.

The mutations below cover the three seed sources (a whole-target Clear's own
alpha, the explicit quad, the copy repair), the two suspension paths (render
target 0 becomes a texture, render target 1..3 appears), the viewport/scissor
coverage test, and the single place that latches the session off.

This is deliberately not part of `tools/run_tests.py`: one compile per mutation
would slow every full run.  Run it after any change to `layer_aa.cpp` or to the
protocol test.

Exit codes: 0 every mutation was caught, 1 at least one mutation survived the
whole suite (a real hole in the gate), 2 the tool itself is stale - an anchor
no longer matches `layer_aa.cpp` or the mutated file does not compile - which
is not a verdict on the protocol.

Usage:
    python3 tools/analysis/check_aa_protocol_mutations.py
    python3 tools/analysis/check_aa_protocol_mutations.py --list
    python3 tools/analysis/check_aa_protocol_mutations.py --only 3d-as-ui
"""

from __future__ import annotations

import argparse
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "runtime" / "hle" / "d3d9" / "layer_aa.cpp"
TEST = ROOT / "tests" / "layer_aa_protocol_test.cpp"
WORK = ROOT / "build" / "host" / "aa_mutations"

INCLUDES = [
    "-I", str(ROOT / "runtime" / "hle" / "d3d9"),
    "-I", str(ROOT / "runtime" / "hle" / "android"),
    "-I", str(ROOT / "runtime" / "diag"),
    "-I", str(ROOT / "runtime" / "cpu"),
    "-I", str(ROOT / "runtime" / "guest"),
    "-I", str(ROOT / "runtime" / "platform"),
    "-I", str(ROOT / "third_party" / "dxvk" / "shim"),
    "-I", str(ROOT / "third_party" / "dxvk" / "3.1.1" / "include" / "native" / "directx"),
]

SCENARIOS = (
    "layer", "reseed", "seed", "afterui", "mrt", "rt-resume", "carrier",
    "drop", "surface", "surface-first", "nosize", "phase", "off", "apply",
    "swapchain", "front", "unfixable", "masklost",
)

# name -> [(exact source text, replacement)]; each edit must apply exactly once.
MUTATIONS: dict[str, list[tuple[str, str]]] = {
    "phase-always-layer": [
        ("g.phase = (m32 < -1e-6f) ? PH_LAYER : PH_UI;",
         "g.phase = PH_LAYER; (void)m32;")],
    # --- the explicit seed ----------------------------------------------
    "no-rt-guard": [
        ("    if (!g.dev || g.rtTexture) return;",
         "    if (!g.dev) return;")],
    "no-cleared-guard": [
        ("    if (!g.cleared) return;\n", "\n")],
    "seed-alpha-255": [
        ("alpha >= 0.5f ? 0xFF000000u : 0x00000000u",
         "alpha >= 0.5f ? 0xFFFFFFFFu : 0x00000000u")],
    "no-x8-paint": [
        ("    marker_quad(1.0f);\n    g.cancelled = 1;\n    g.maskDirty = 0;\n"
         "    g.trusted = 0;",
         "    g.cancelled = 1;\n    g.maskDirty = 0;\n    g.trusted = 0;")],
    # Only `surface-first` reads the back buffer before the seed; the others
    # always seed first, so they cannot see this edit.
    "paint-only-when-open": [
        ("    marker_quad(1.0f);\n    g.cancelled = 1;\n    g.maskDirty = 0;\n",
         "    if (g.cleared) marker_quad(1.0f);\n    g.cancelled = 1;\n"
         "    g.maskDirty = 0;\n")],
    # --- the Clear seed --------------------------------------------------
    "clear-ignores-flags": [
        ("        if (!(thin_arg(c, 3) & D3DCLEAR_TARGET)) break;",
         "        if (0) break;")],
    "clear-seeds-texture": [
        ("        if (g.rtTexture) break;\n", "        if (0) break;\n")],
    "rects-trusted": [
        ("        if (thin_arg(c, 1) && thin_arg(c, 2)) {",
         "        if (0) {")],
    "clear-ignores-coverage": [
        ("        if (!clear_covers_target()) {", "        if (0) {")],
    "clear-wrong-slot": [
        ("c->esp + 4u + 4u * 4u", "c->esp + 4u + 3u * 4u")],
    "clear-loses-rgb": [
        ("(rd32g(slot) & 0x00FFFFFFu) | 0xFF000000u", "0xFF000000u")],
    "clear-keeps-guest-alpha": [
        ("(rd32g(slot) & 0x00FFFFFFu) | 0xFF000000u",
         "(rd32g(slot) & 0x00FFFFFFu)")],
    # Two edits have no test and cannot have one, because they are equivalent
    # mutants rather than holes:
    #
    #   * dropping `g.trusted = 1` in the Clear branch: `Present` reads `trusted`
    #     only under `frame_open`, and `frame_begin()` - the only writer of
    #     `frame_open` - sets `trusted = 1` again, so the Clear's value is always
    #     overwritten before it is read;
    #   * dropping `g.marker_ok = 0` in Present: `marker_ok` is read only under
    #     `g.cleared`, and the only writer of `cleared = 1` (the Clear branch)
    #     also writes `marker_ok` in all three of its exits.
    #
    # Both stay in the code as the named AA-11 flags, and neither is listed
    # below rather than being reported as "not caught" forever.
    # --- the layer re-seed (a layer drawn after a non-layer draw) --------
    "layer-reseed-ignores-ui": [
        ("        if (g.uiDrawn) {", "        if (1) {")],
    "layer-reseed-every-draw": [
        ("            marker_quad(1.0f);\n            g.uiDrawn = 0;\n",
         "            marker_quad(1.0f);\n")],
    "layer-never-reseeds": [
        ("        if (g.uiDrawn) {", "        if (0) {")],
    "ui-not-recorded": [
        ("        g.uiDrawn = 1;\n", "")],
    "fallback-seed-keeps-ui-record": [
        ("        g.maskDirty = 1;\n        g.uiDrawn = 0;      /* the quad "
         "repainted every pixel as layer */\n", "        g.maskDirty = 1;\n")],
    "clear-keeps-ui-record": [
        ("        g.uiDrawn = 0;\n        break;\n", "        break;\n")],
    "no-reseed": [
        ("            g.marker_ok = 0;\n            break;",
         "            break;")],
    "partial-clear-trusted": [
        ("            g.cancelled = 1;\n            g.cleared = 0;",
         "            g.cleared = 0;")],
    # --- the coverage test -----------------------------------------------
    "scissor-ignored": [
        ("    if (!g.scEnabled) return 1;", "    if (1) return 1;")],
    "viewport-origin-ignored": [
        ("    if (g.vp.X != 0 || g.vp.Y != 0) return 0;", "    (void)0;")],
    "viewport-wrong-slot": [
        ("void viewport_call(CPU *c)\n{\n    uint32_t p = thin_arg(c, 1);",
         "void viewport_call(CPU *c)\n{\n    uint32_t p = thin_arg(c, 2);")],
    "scissor-wrong-slot": [
        ("void scissor_call(CPU *c)\n{\n    uint32_t p = thin_arg(c, 1);",
         "void scissor_call(CPU *c)\n{\n    uint32_t p = thin_arg(c, 2);")],
    # --- render target 0 becomes a texture -------------------------------
    "null-rt-is-switch": [
        ("        if (!surf) break;\n",
         "        if (!surf) { g.rtTexture = 0; break; }\n")],
    "no-restore-on-switch": [
        ("        if (g.frame_open) {\n            restore_guest();\n"
         "            g.frame_open = 0;\n        }\n        g.rtTexture = 1;",
         "        if (g.frame_open) {\n"
         "            g.frame_open = 0;\n        }\n        g.rtTexture = 1;")],
    "quad-into-texture": [
        ("        g.rtTexture = 1;\n        break;\n    }\n    case 0x011e:",
         "        g.rtTexture = 1;\n        marker_quad(0.0f);\n"
         "        break;\n    }\n    case 0x011e:")],
    "no-repair-on-return": [
        ("            if (g.maskLost) {\n                marker_quad(0.0f);\n",
         "            if (g.maskLost) {\n")],
    "return-not-recorded": [
        ("            g.rtTexture = 0;\n", "\n")],
    # --- render target 1..3 ---------------------------------------------
    "mrt-ignored": [
        ("        if (thin_arg(c, 1) != 0) {\n"
         "            if (thin_unwrap(thin_arg(c, 2))) disarm_session(1);\n"
         "            break;\n        }",
         "        if (0) {\n"
         "            if (thin_unwrap(thin_arg(c, 2))) disarm_session(1);\n"
         "            break;\n        }")],
    # --- Present ---------------------------------------------------------
    "trust-cancelled": [
        ("!(g.frame_open && g.maskDirty && g.trusted && !g.cancelled)",
         "!(g.frame_open && g.maskDirty)")],
    "present-reads-stolen-mask": [
        ("        } else if (g.rtTexture && g.maskLost) {",
         "        } else if (0) {")],
    # --- the single latch ------------------------------------------------
    "disarm-keeps-armed": [
        ("    g.lost = 1;\n    note_armed(0);", "    g.lost = 1;")],
    "disarm-always-restores": [
        ("    if (restore) restore_guest();", "    restore_guest();")],
    "swapchain-alive": [
        ("        disarm_session(1);\n        break;\n    case 0x0111:",
         "        reset_frame();\n        break;\n    case 0x0111:")],
    "front-keeps-alive": [
        ("        disarm_session(1);\n        break;\n    case 0x0123:",
         "        reset_frame();\n        break;\n    case 0x0123:")],
    "grtd-cannot-paint-but-lives": [
        ("    if (g.rtTexture || g.w <= 0 || g.h <= 0) {\n"
         "        disarm_session(1);",
         "    if (g.rtTexture || g.w <= 0 || g.h <= 0) {")],
    # --- the state takeover ----------------------------------------------
    "no-destalpha-remap": [
        ("    if (f == D3DBLEND_DESTALPHA)   return D3DBLEND_ONE;\n"
         "    if (f == D3DBLEND_INVDESTALPHA) return D3DBLEND_ZERO;",
         "    return f;")],
    "no-blendop-pin": [
        ("        if (g.frame_open && !g.guest.blend)\n"
         "            wr32g(slot, (uint32_t)D3DBLENDOP_ADD);",
         "        if (g.frame_open && !g.guest.blend)\n"
         "            wr32g(slot, (uint32_t)v);")],
    "no-alpha-restore": [
        ("    g.dev->SetRenderState(D3DRS_SRCBLENDALPHA, g.guest.src_a);",
         "    /* mutation: no alpha factor restore */")],
    "carrier-keeps-filter": [
        ("        note_armed(0);\n        if (wc3_aa_disable_idle) "
         "wc3_aa_disable_idle();\n    } else if (wanted && g.lost) {",
         "    } else if (wanted && g.lost) {")],
    "drop-no-restore": [
        ("    restore_guest();\n    g.dev = NULL;", "    g.dev = NULL;")],
    "off-mode-runs": [
        ("    if (!layer_aa_enabled() || !g.dev) return 0;",
         "    if (!g.dev) return 0;")],
    # --- routing ----------------------------------------------------------
    "colorfill-dst-arg": [
        ("    case 0x0123: /* ColorFill(surface, pRect, color) */\n"
         "        surface_write(c, 1);",
         "    case 0x0123: /* ColorFill(surface, pRect, color) */\n"
         "        surface_write(c, 3);")],
    "grtd-writes-instead": [
        ("        surface_read(c, 1);\n        break;\n    case 0x0121:",
         "        surface_write(c, 2);\n        break;\n    case 0x0121:")],
    "arm-without-size": [
        ("note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0 && "
         "g.rt0);",
         "note_armed(g.dev && layer_aa_enabled() && g.rt0);")],
    "arm-without-rt0": [
        ("note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0 && "
         "g.rt0);",
         "note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0);")],
    # --- the projection phase ---------------------------------------------
    "any-transform": [
        ("    if (thin_arg(c, 1) != (unsigned)D3DTS_PROJECTION) return;\n", "")],
    "unreadable-is-layer": [
        ("        g.phase = PH_UNKNOWN;\n        return;",
         "        g.phase = PH_LAYER;\n        return;")],
    "shadow-answers-any": [
        ("    default:\n        return 0;                            "
         "/* not ours: the device answers */",
         "    default:\n        v = 0;\n        break;")],
}


def compiler() -> list[str] | None:
    cxx = shutil.which("clang++") or shutil.which("g++")
    if not cxx:
        return None
    ccache = shutil.which("ccache")
    return [ccache, cxx] if ccache else [cxx]


def parse_args(argv: list[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Mutation check for the layer-AA mask protocol.")
    p.add_argument("--list", action="store_true",
                   help="print the mutation names and exit")
    p.add_argument("--only", action="append", metavar="NAME", default=[],
                   help="run only this mutation (repeatable); the baseline is "
                        "still built, and an unknown name is an error")
    return p.parse_args(argv)


def build(cc: list[str], src: pathlib.Path,
          exe: pathlib.Path) -> subprocess.CompletedProcess:
    flags = ["-std=c++17", "-O2", "-DNDEBUG", "-D_WIN32_WINNT=0xa00",
             "-Wno-unused-parameter", "-DWC3_DEBUG=0", *INCLUDES]
    return subprocess.run([*cc, *flags, str(src), str(TEST), "-o", str(exe)],
                          capture_output=True, text=True)


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    if args.list:
        for name in MUTATIONS:
            print(name)
        return 0
    unknown = [n for n in args.only if n not in MUTATIONS]
    if unknown:
        print("AA protocol mutations: unknown mutation(s): " + ", ".join(unknown),
              file=sys.stderr)
        return 2
    cc = compiler()
    if not cc:
        print("AA protocol mutations: unavailable (no host C++ compiler)",
              file=sys.stderr)
        return 2
    WORK.mkdir(parents=True, exist_ok=True)
    original = SOURCE.read_text(encoding="utf-8")

    # The baseline must be green, or every mutation below would look caught.
    base = WORK / "baseline"
    r = build(cc, SOURCE, base)
    if r.returncode != 0:
        print("AA protocol mutations: baseline does not compile", file=sys.stderr)
        print(r.stderr[:2000], file=sys.stderr)
        return 2
    for scenario in SCENARIOS:
        p = subprocess.run([str(base), scenario], capture_output=True, text=True)
        if p.returncode != 0:
            print(f"AA protocol mutations: baseline fails '{scenario}'",
                  file=sys.stderr)
            print(p.stderr[:2000], file=sys.stderr)
            return 2

    misses: list[str] = []
    broken: list[str] = []
    selected = args.only or list(MUTATIONS)
    for name in selected:
        edits = MUTATIONS[name]
        text = original
        applied = True
        for old, new in edits:
            if text.count(old) != 1:
                print(f"{name:<24} MUTATION DID NOT APPLY (anchor count "
                      f"{text.count(old)})", file=sys.stderr)
                applied = False
                break
            text = text.replace(old, new, 1)
        if not applied:
            broken.append(name)
            continue

        src = WORK / f"{name}.cpp"
        src.write_text(text, encoding="utf-8")
        exe = WORK / name
        r = build(cc, src, exe)
        if r.returncode != 0:
            print(f"{name:<24} COMPILE FAIL", file=sys.stderr)
            print(r.stderr[:400], file=sys.stderr)
            broken.append(name)
            continue

        caught = [s for s in SCENARIOS
                  if subprocess.run([str(exe), s], capture_output=True,
                                    text=True).returncode != 0]
        if caught:
            print(f"{name:<24} caught by {','.join(caught)}")
        else:
            print(f"{name:<24} NOT CAUGHT", file=sys.stderr)
            misses.append(name)

    total = len(selected)
    label = ("AA protocol mutations" if not args.only
             else "AA protocol mutations [subset]")
    if broken:
        # A mutation that no longer applies or compiles says nothing about the
        # gate: the anchor went stale against layer_aa.cpp, or the edit itself
        # is malformed.  Reporting it as "not caught" would blame the protocol
        # test for the tool's drift.
        print(f"{label}: {len(broken)} of {total} mutations are "
              "stale (anchor mismatch or compile failure); the tool needs "
              "updating against layer_aa.cpp", file=sys.stderr)
        return 2
    caught_total = total - len(misses)
    if misses:
        print(f"{label}: {caught_total}/{total} caught; missed: "
              + ", ".join(misses), file=sys.stderr)
        return 1
    print(f"{label}: {caught_total}/{total} caught")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

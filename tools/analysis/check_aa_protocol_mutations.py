#!/usr/bin/env python3
"""Mutation check for the layer-AA mask protocol (docs/research/LAYER_AA_*).

`--test aa_protocol` proves that `layer_aa.cpp` behaves as specified for the
scenarios it scripts.  It cannot prove that the scenarios would notice a change
in the protocol: a scenario can keep passing while the branch it was written
for is gone.  This tool answers that question for one mutation at a time.

For every mutation it:

  1. copies `runtime/hle/d3d9/layer_aa.cpp` and applies one textual edit,
  2. builds the mutated source against `tests/layer_aa_protocol_test.cpp`,
  3. runs every scenario, release first and the debug `stats` scenario for the
     mutations that only change counters,
  4. reports which scenario caught the mutation.

A mutation that no scenario catches is a hole in the gate, not a pass.  The
unmutated baseline is built and run first: a suite whose baseline is red would
report every mutation as "caught" and prove nothing.

This is deliberately not part of `tools/run_tests.py`: 34 extra compiles would
slow every full run.  It is the evidence behind the "34/34" claim in the plan;
run it after any change to `layer_aa.cpp` or to the protocol test.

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
    "layer", "reseed", "carrier", "drop", "surface", "surface-first",
    "nosize", "phase", "off", "apply", "swapchain", "front", "unfixable",
    "masklost",
)

# Mutations that only move a debug counter are invisible in the release
# scenarios; the `stats` scenario exists to pin their exact values.
DEBUG_ONLY = {
    "no-marker-count", "marker-count-twice", "3d-as-ui",
    "unknown-never", "surfw-never", "no-frame-count",
}

# name -> [(exact source text, replacement)]; each edit must apply exactly once.
MUTATIONS: dict[str, list[tuple[str, str]]] = {
    "phase-always-layer": [
        ("g.phase = (m32 < -1e-6f) ? PH_LAYER : PH_UI;",
         "g.phase = PH_LAYER; (void)m32;")],
    "null-rt-is-switch": [
        ("        if (!surf) break;\n",
         "        if (!surf) { g.rtTexture = 0; break; }\n")],
    "no-zero-quad": [
        ("        if (!g.rtTexture) {\n            marker_quad(0.0f);\n",
         "        if (!g.rtTexture) {\n")],
    "no-restore-on-switch": [
        ("        if (g.frame_open) {\n            restore_guest();\n"
         "            g.frame_open = 0;\n            g.marker_ok = 0;\n"
         "        }\n        break;\n    }\n    case 0x011e:",
         "        if (g.frame_open) {\n"
         "            g.frame_open = 0;\n            g.marker_ok = 0;\n"
         "        }\n        break;\n    }\n    case 0x011e:")],
    "front-keeps-alive": [
        ("        if (wc3_aa_disable) wc3_aa_disable();\n        g.lost = 1;\n"
         "        reset_frame();\n        break;\n    case 0x0123:",
         "        if (wc3_aa_disable) wc3_aa_disable();\n"
         "        reset_frame();\n        break;\n    case 0x0123:")],
    "seed-alpha-255": [
        ("alpha >= 0.5f ? 0xFF000000u : 0x00000000u",
         "alpha >= 0.5f ? 0xFFFFFFFFu : 0x00000000u")],
    "off-mode-runs": [
        ("    if (!layer_aa_enabled() || !g.dev) return 0;",
         "    if (!g.dev) return 0;")],
    "no-x8-paint": [
        ("    marker_quad(1.0f);\n    g.cancelled = 1;\n    g.maskDirty = 0;\n"
         "    g.trusted = 0;",
         "    g.cancelled = 1;\n    g.maskDirty = 0;\n    g.trusted = 0;")],
    # Only the `surface-first` scenario reads the back buffer before the seed;
    # the others always seed first, so they cannot see this edit.
    "paint-only-when-open": [
        ("    marker_quad(1.0f);\n    g.cancelled = 1;\n    g.maskDirty = 0;\n",
         "    if (g.cleared) marker_quad(1.0f);\n    g.cancelled = 1;\n"
         "    g.maskDirty = 0;\n")],
    "no-rt-guard": [
        ("    if (!g.dev || g.rtSeen || g.rtTexture) return;",
         "    if (!g.dev) return;")],
    "no-destalpha-remap": [
        ("    if (f == D3DBLEND_DESTALPHA)   return D3DBLEND_ONE;\n"
         "    if (f == D3DBLEND_INVDESTALPHA) return D3DBLEND_ZERO;",
         "    return f;")],
    "no-blendop-pin": [
        ("        if (g.frame_open && !g.guest.blend)\n"
         "            wr32g(slot, (uint32_t)D3DBLENDOP_ADD);",
         "        if (g.frame_open && !g.guest.blend)\n"
         "            wr32g(slot, (uint32_t)v);")],
    "trust-cancelled": [
        ("!(g.frame_open && g.maskDirty && g.trusted && !g.cancelled)",
         "!(g.frame_open && g.maskDirty)")],
    "swapchain-alive": [
        ("        g.lost = 1;\n        reset_frame();\n        break;\n"
         "    case 0x0111:",
         "        reset_frame();\n        break;\n    case 0x0111:")],
    "no-alpha-restore": [
        ("    g.dev->SetRenderState(D3DRS_SRCBLENDALPHA, g.guest.src_a);",
         "    /* mutation: no alpha factor restore */")],
    "depth-clear-reseeds": [
        ("        if (thin_arg(c, 3) & D3DCLEAR_TARGET) {", "        if (1) {")],
    "partial-clear-trusted": [
        ("                g.cancelled = 1;\n                g.cleared = 0;",
         "                g.cleared = 0;")],
    "carrier-keeps-filter": [
        ("        note_armed(0);\n        if (wc3_aa_disable_idle) "
         "wc3_aa_disable_idle();\n    } else if (wanted && g.lost) {",
         "    } else if (wanted && g.lost) {")],
    "drop-no-restore": [
        ("    restore_guest();\n    g.dev = NULL;", "    g.dev = NULL;")],
    "colorfill-dst-arg": [
        ("    case 0x0123: /* ColorFill(surface, pRect, color) */\n"
         "        surface_write(c, 1);",
         "    case 0x0123: /* ColorFill(surface, pRect, color) */\n"
         "        surface_write(c, 3);")],
    "no-reseed": [
        ("                g.marker_ok = 0;\n                g.cleared = 1;",
         "                g.cleared = 1;")],
    "grtd-writes-instead": [
        ("        surface_read(c, 1);\n        break;\n    case 0x0121:",
         "        surface_write(c, 2);\n        break;\n    case 0x0121:")],
    "rt-index-ignored": [
        ("        if (thin_arg(c, 1) != 0) break;\n", "")],
    "arm-without-size": [
        ("note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0 && "
         "g.rt0);",
         "note_armed(g.dev && layer_aa_enabled() && g.rt0);")],
    "any-transform": [
        ("    if (thin_arg(c, 1) != (unsigned)D3DTS_PROJECTION) return;\n", "")],
    "unreadable-is-layer": [
        ("        g.phase = PH_UNKNOWN;\n        return;",
         "        g.phase = PH_LAYER;\n        return;")],
    "shadow-answers-any": [
        ("    default:\n        return 0;                            "
         "/* not ours: the device answers */",
         "    default:\n        v = 0;\n        break;")],
    "no-marker-count": [
        ("    g.markers++;\n", "")],
    "marker-count-twice": [
        ("    g.markers++;\n", "    g.markers++; g.markers++;\n")],
    "3d-as-ui": [
        ("    if (ph == PH_LAYER) g.draws3d++; else g.draws2d++;",
         "    g.draws2d++;")],
    "unknown-never": [
        ("    if (ph == PH_UI && g.phase == PH_UNKNOWN) g.unknown++;\n", "")],
    "surfw-never": [
        ("    g.surfw++;\n", "")],
    "no-frame-count": [
        ("            g.frames++;\n", "")],
    "arm-without-rt0": [
        ("note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0 && "
         "g.rt0);",
         "note_armed(g.dev && layer_aa_enabled() && g.w > 0 && g.h > 0);")],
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


def build(cc: list[str], src: pathlib.Path, exe: pathlib.Path,
          debug: bool) -> subprocess.CompletedProcess:
    flags = ["-std=c++17", "-O2", "-DNDEBUG", "-D_WIN32_WINNT=0xa00",
             "-Wno-unused-parameter", *INCLUDES,
             f"-DWC3_DEBUG={1 if debug else 0}"]
    if debug:
        flags.append("-DWC3_DEBUG_GRAPHICS=1")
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
    r = build(cc, SOURCE, base, debug=False)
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
        r = build(cc, src, exe, debug=False)
        if r.returncode != 0:
            print(f"{name:<24} COMPILE FAIL", file=sys.stderr)
            print(r.stderr[:400], file=sys.stderr)
            broken.append(name)
            continue

        caught = [s for s in SCENARIOS
                  if subprocess.run([str(exe), s], capture_output=True,
                                    text=True).returncode != 0]
        if name in DEBUG_ONLY:
            dbg = WORK / f"{name}_debug"
            r = build(cc, src, dbg, debug=True)
            if r.returncode != 0:
                print(f"{name:<24} COMPILE FAIL (debug)", file=sys.stderr)
                print(r.stderr[:400], file=sys.stderr)
                broken.append(name)
                continue
            p = subprocess.run([str(dbg), "stats"], capture_output=True,
                               text=True)
            if p.returncode != 0:
                caught.append("stats")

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

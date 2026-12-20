#!/usr/bin/env python3
"""T0: the AA shader data must match the shaders and textures it came from.

The SPIR-V modules live in one generated header per shader, included by the
``aa_shaders.h`` aggregator.  The canonical SMAA AreaTex/SearchTex stay in
``shaders/smaa_*.bin`` and are compiled into the build by
``gen_aa_shaders --luts-c``.  Two silent failure modes live here:

  * a stale blob - the .frag was edited (or a header regenerated in a
    half-finished tree) and the bytes no longer belong to the shader whose
    .spv sits next to it;
  * a size macro that disagrees with the array - Vulkan then reads past the
    array, or truncates the module.

Neither needs a device to catch.  The .spv files next to the shaders are the
generator's own output, so comparing header <-> .spv is a pure byte check;
when glslangValidator is on PATH the check also recompiles each shader with
the generator's exact command line and compares that, which proves the .spv is
current with respect to the GLSL as well.  The LUT bytes are pinned by size
and SHA-256 because the build consumes the .bin files directly.

Usage:
    python3 tools/analysis/check_aa_blobs.py [--self-test]
"""

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
HEADER = ROOT / "runtime/gfx/android/aa_shaders.h"
GEN = pathlib.Path(os.environ.get("WC3_LIFT_TOOLS",
                                  ROOT / "build" / "lift-tools")) / (
    "gen_aa_shaders.exe" if os.name == "nt" else "gen_aa_shaders")
SHADER_DIR = ROOT / "runtime/gfx/android/shaders"
HAVE_GLSLANG = shutil.which("glslangValidator") is not None

# (array name, size macro, source shader) - mirrors gen_aa_shaders.c.
SPIRV = [
    ("aa_fullscreen_vert_spv", "AA_FULLSCREEN_VERT_SPV_SIZE", "aa_fullscreen.vert"),
    ("aa_fxaa_depth_frag_spv", "AA_FXAA_DEPTH_FRAG_SPV_SIZE", "aa_fxaa_depth.frag"),
    ("aa_smaa_edges_frag_spv", "AA_SMAA_EDGES_FRAG_SPV_SIZE", "aa_smaa_edges.frag"),
    ("aa_smaa_weights_frag_spv", "AA_SMAA_WEIGHTS_FRAG_SPV_SIZE",
     "aa_smaa_weights.frag"),
    ("aa_smaa_blend_frag_spv", "AA_SMAA_BLEND_FRAG_SPV_SIZE", "aa_smaa_blend.frag"),
    ("present_grid_frag_spv", "PRESENT_GRID_FRAG_SPV_SIZE", "present_grid.frag"),
]

# (array name, size macro, raw file, exact expected size, SHA-256)
LUT = [
    ("aa_smaa_area_rgba", "AA_SMAA_AREA_RGBA_SIZE", "smaa_area_rgba.bin",
     160 * 560 * 4,
     "d78a4be90c5e4b75fc2e6fe03c3f29d352bea3060363849c32db13282c44cde8"),
    ("aa_smaa_search_rgba", "AA_SMAA_SEARCH_RGBA_SIZE", "smaa_search_rgba.bin",
     64 * 16 * 4,
     "b1f8d3135f10e4ac3fc215a92a6f07b2a32891535061aedf485c645ddac11b4f"),
]


def array_u32(text, name):
    m = re.search(r"static const uint32_t %s\[\] = \{(.*?)\};" % re.escape(name),
                  text, re.S)
    if not m:
        return None
    return b"".join(struct.pack("<I", int(w, 16))
                    for w in re.findall(r"0x([0-9a-fA-F]+)u", m.group(1)))


def size_macros(text):
    return {name: int(val) for name, val in
            re.findall(r"#define\s+(\w+_SIZE)\s+(\d+)", text)}


def check(header_text, spv_of, bin_of, compile_of=None, spirv=SPIRV, lut=LUT,
          out=print):
    """Return 0 when the header, the .spv files and the macros agree.

    spv_of(src) -> bytes or None, bin_of(name) -> bytes or None, and
    compile_of(src) -> bytes (None disables the recompile comparison).
    """
    macros = size_macros(header_text)
    bad = 0

    def fail(msg):
        nonlocal bad
        bad += 1
        out("FAIL  " + msg)

    for name, macro, src in spirv:
        blob = array_u32(header_text, name)
        if blob is None:
            fail("%s: array missing from the header" % name)
            continue
        on_disk = spv_of(src)
        if on_disk is None:
            fail("%s: %s.spv is missing next to the shader" % (name, src))
        elif on_disk != blob:
            fail("%s: header does not match %s.spv (%d vs %d bytes)"
                 % (name, src, len(blob), len(on_disk)))
        if macros.get(macro) != len(blob):
            fail("%s: %s is %r, the array is %d bytes"
                 % (name, macro, macros.get(macro), len(blob)))
        if compile_of is not None:
            fresh = compile_of(src)
            if fresh != on_disk:
                fail("%s: %s.spv is stale, recompiling the .frag changes it"
                     % (name, src))
        if not bad:
            out("ok    %-26s %6d bytes  %s" % (name, len(blob), src))

    for name, macro, rel, want, digest in lut:
        raw = bin_of(rel)
        if raw is None:
            fail("%s: %s is missing" % (name, rel))
            continue
        if len(raw) != want:
            fail("%s: %s is %d bytes, expected %d"
                 % (name, rel, len(raw), want))
            continue
        got_digest = hashlib.sha256(raw).hexdigest()
        if got_digest != digest:
            fail("%s: %s has changed (sha256 %s)"
                 % (name, rel, got_digest))
        if macros.get(macro) != want:
            fail("%s: %s is %r, expected %d"
                 % (name, macro, macros.get(macro), want))
        if not bad:
            out("ok    %-26s %6d bytes  %s" % (name, want, rel))

    return 1 if bad else 0


def check_lut_source(out=print):
    """Compile the build-time LUT source in a temp dir and compare its bytes."""
    if not GEN.is_file():
        out("FAIL  gen_aa_shaders tool missing (%s)" % GEN)
        return 1
    with tempfile.TemporaryDirectory(prefix="aa_luts_") as tmp:
        path = pathlib.Path(tmp) / "aa_shaders_luts.c"
        proc = subprocess.run(
            [str(GEN), "--root", str(ROOT), "--luts-c", str(path)],
            capture_output=True, text=True)
        if proc.returncode != 0:
            out("FAIL  gen_aa_shaders --luts-c failed")
            if proc.stderr:
                out(proc.stderr.rstrip())
            return 1
        text = path.read_text()

    bad = 0
    for name, _macro, rel, _want, _digest in LUT:
        m = re.search(r"const uint8_t %s\[\] = \{(.*?)\};" % re.escape(name),
                      text, re.S)
        if not m:
            out("FAIL  %s: missing from generated LUT source" % name)
            bad += 1
            continue
        data = bytes(int(b, 16) for b in
                     re.findall(r"0x([0-9a-fA-F]+)u", m.group(1)))
        raw = (SHADER_DIR / rel).read_bytes()
        if data != raw:
            out("FAIL  %s: generated LUT source does not match %s"
                % (name, rel))
            bad += 1
        elif not bad:
            out("ok    %-26s %6d bytes  generated source"
                % (name, len(data)))
    return 1 if bad else 0


DEMO_HEADER = """static const uint32_t demo_spv[] = {
    0x07230203u, 0x00010000u, 0x00000000u, 0x00080001u,
};
#define DEMO_SPV_SIZE 16
#define DEMO_U8_SIZE 4
"""
DEMO_SPV = struct.pack("<4I", 0x07230203, 0x00010000, 0x00000000, 0x00080001)
DEMO_BIN = bytes([1, 2, 3, 4])
DEMO_SPIRV = [("demo_spv", "DEMO_SPV_SIZE", "demo.frag")]
DEMO_LUT = [("demo_u8", "DEMO_U8_SIZE", "demo.bin", 4,
             hashlib.sha256(DEMO_BIN).hexdigest())]


def selftest():
    cases = []

    def add(name, header, spv, binary, want):
        cases.append((name, header, spv, binary, want))

    def run_case(name, header, spv, binary, want):
        got = check(header,
                    lambda src: spv.get(src),
                    lambda rel: binary.get(rel),
                    compile_of=None, spirv=DEMO_SPIRV, lut=DEMO_LUT,
                    out=lambda s: None)
        good = got == want
        print("  %s %-40s exit=%d want=%d" % ("ok  " if good else "FAIL",
                                              name, got, want))
        return 0 if good else 1

    cases.append(("header matches the blobs", DEMO_HEADER,
                  {"demo.frag": DEMO_SPV}, {"demo.bin": DEMO_BIN}, 0))
    cases.append(("stale blob in the header",
                  DEMO_HEADER, {"demo.frag": DEMO_SPV[:-1] + b"\x09"},
                  {"demo.bin": DEMO_BIN}, 1))
    cases.append(("size macro disagrees",
                  DEMO_HEADER.replace("DEMO_SPV_SIZE 16", "DEMO_SPV_SIZE 12"),
                  {"demo.frag": DEMO_SPV}, {"demo.bin": DEMO_BIN}, 1))
    cases.append(("lut size macro disagrees",
                  DEMO_HEADER.replace("DEMO_U8_SIZE 4", "DEMO_U8_SIZE 5"),
                  {"demo.frag": DEMO_SPV}, {"demo.bin": DEMO_BIN}, 1))
    cases.append(("raw file disagrees",
                  DEMO_HEADER, {"demo.frag": DEMO_SPV},
                  {"demo.bin": DEMO_BIN[::-1]}, 1))
    cases.append(("raw file missing",
                  DEMO_HEADER, {"demo.frag": DEMO_SPV}, {}, 1))
    cases.append(("spirv file missing",
                  DEMO_HEADER, {}, {"demo.bin": DEMO_BIN}, 1))
    cases.append(("array missing from the header",
                  DEMO_HEADER.replace("static const uint32_t demo_spv[] = {",
                                      "static const uint32_t demo_gone[] = {"),
                  {"demo.frag": DEMO_SPV}, {"demo.bin": DEMO_BIN}, 1))

    bad = 0
    for name, header, spv, binary, want in cases:
        bad += run_case(name, header, spv, binary, want)

    # The recompile branch: a compile result that differs from the .spv is a
    # stale blob, and it has to be reported.
    got = check(DEMO_HEADER, lambda s: DEMO_SPV, lambda r: DEMO_BIN,
                compile_of=lambda s: DEMO_SPV + b"\x00",
                spirv=DEMO_SPIRV, lut=DEMO_LUT, out=lambda s: None)
    good = got == 1
    print("  %s %-40s exit=%d want=1"
          % ("ok  " if good else "FAIL", "recompile differs from the .spv", got))
    if not good:
        bad += 1
    total = len(cases) + 1
    print("self-test: %s (%d/%d)" % ("FAILED" if bad else "passed",
                                     total - bad, total))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return selftest()

    if not HEADER.exists():
        print("missing %s" % HEADER)
        return 2
    aggregate = HEADER.read_text()
    pieces = [aggregate]
    for rel in re.findall(r'#include\s+"([^"]+)"', aggregate):
        part = HEADER.parent / rel
        if not part.exists():
            print("missing %s (included by %s)" % (part, HEADER))
            return 2
        pieces.append(part.read_text())
    header = "\n".join(pieces)

    def spv_of(src):
        p = SHADER_DIR / (src + ".spv")
        return p.read_bytes() if p.exists() else None

    def bin_of(rel):
        p = SHADER_DIR / rel
        return p.read_bytes() if p.exists() else None

    compile_of = None
    if HAVE_GLSLANG:
        tmp = tempfile.mkdtemp(prefix="aa_blobs_")

        def compile_of(src):
            out = os.path.join(tmp, src + ".spv")
            cmd = ["glslangValidator", "-V", "--target-env", "vulkan1.0",
                   "-o", out, str(SHADER_DIR / src)]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                raise SystemExit("glslangValidator failed for %s\n%s%s"
                                 % (src, r.stdout, r.stderr))
            with open(out, "rb") as f:
                return f.read()
    else:
        print("note  glslangValidator not on PATH: only the header <-> .spv "
              "bytes are checked, the .frag files are not recompiled")

    bad = check(header, spv_of, bin_of, compile_of)
    bad |= check_lut_source()
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())

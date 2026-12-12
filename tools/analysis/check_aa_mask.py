#!/usr/bin/env python3
"""T0: the shader-side layer-mask invariant.

The halo guarantee of WC3_AA_MODE=layer-fxaa / layer-smaa rests on three
statements that live in the GLSL, not in C++:

  * FXAA decides on the minimum alpha of its own 3x3 kernel and returns the
    centre texel untouched unless every one of those nine taps is a layer
    pixel, so no non-layer colour can enter the neighbourhood and no non-layer
    pixel is written.  The kernel is the tap set: widening it to 5x5 without
    widening the mask would let UI colour in; dropping a tap would let a pixel
    next to UI be filtered.
  * SMAA's edges pass suppresses the edge it would export when any pixel of
    its own 3x3 kernel is not a layer pixel, so a weight can only describe
    layer colours.
  * SMAA's blend pass reads exactly three weights - the pixel itself, its
    right neighbour and its top neighbour - so a pixel can only be blended
    *towards* a neighbour whose kernel was clean.  A fourth fetch (left or
    bottom) would pull colour across a layer boundary and would need the mask
    in the edges pass widened to match.

None of that is type-checked, compiled, or reachable from the C++ gates
(`aa_ubo` reads the uniform layout, `aa_blobs` reads the compiled bytes).  A
shader edit that widens a kernel or lowers the threshold is a silent halo, and
the only other detector is P8 on a device, which needs a build and a person at
the controls.  The checks below are the cheap substitute: they assert the shape
of each kernel, the exact taps, the threshold and the early-out, on comment-
stripped source so that prose describing a kernel cannot satisfy a check and a
commented-out tap cannot satisfy it either.

Usage:
    python3 tools/analysis/check_aa_mask.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SHADER_DIR = ROOT / "runtime/gfx/android/shaders"

FXAA = "aa_fxaa_depth.frag"
EDGES = "aa_smaa_edges.frag"
BLEND = "aa_smaa_blend.frag"

# 0.75, not 0.5: the mask travels in the presented image's alpha channel, which
# can be 2 bits wide (A2B10G10R10), so a partly covered pixel has to count as
# non-layer.  Exact 0/1 behave the same at either threshold.
MASK_THRESHOLD = "0.75"

# The nine taps FXAA takes for luminance, and therefore the nine alpha taps its
# mask covers.
FXAA_TAPS = {(-1.0, -1.0), (-1.0, 0.0), (-1.0, 1.0),
             (0.0, -1.0), (0.0, 0.0), (0.0, 1.0),
             (1.0, -1.0), (1.0, 0.0), (1.0, 1.0)}


def strip_comments(text):
    """Drop // and /* */ comments: only code may satisfy a check."""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def func_body(text, name):
    """Body of the first `name(...)` function, by brace matching."""
    match = re.search(r"\b%s\s*\(" % re.escape(name), text)
    if not match:
        return None
    start = text.find("{", match.end())
    if start < 0:
        return None
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
    return None


def brace_block(text, start):
    """The {...} block that opens at or after `start`, by brace matching."""
    begin = text.find("{", start)
    if begin < 0:
        return None
    depth = 0
    for i in range(begin, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[begin + 1:i]
    return None


def num(tok):
    try:
        return float(tok)
    except ValueError:
        return None


def check_fxaa(text):
    fails = []
    body = func_body(text, "SampleLuminanceNeighborhood")
    if body is None:
        return ["fxaa: SampleLuminanceNeighborhood not found"]

    centre = len(re.findall(r"l\.mask\s*=\s*c\.a\s*;", body))
    mins = len(re.findall(r"l\.mask\s*=\s*min\(\s*l\.mask\s*,\s*c\.a\s*\)\s*;",
                          body))
    if centre != 1 or mins != 8:
        fails.append("fxaa: mask must be the centre tap plus eight min() taps, "
                     "got %d + %d" % (centre, mins))

    taps = set()
    for m in re.finditer(r"Sample\(\s*tex2D\s*,\s*uv\s*\+\s*texSize\s*\*\s*"
                         r"vec2\(\s*(-?[\d.]+)\s*,\s*(-?[\d.]+)\s*\)\s*\)", body):
        x, y = num(m.group(1)), num(m.group(2))
        if x is None or y is None:
            fails.append("fxaa: unparsable tap %s" % m.group(0))
            continue
        taps.add((x, y))
    if taps != FXAA_TAPS:
        extra = sorted(taps - FXAA_TAPS)
        missing = sorted(FXAA_TAPS - taps)
        fails.append("fxaa: kernel is not the 3x3 neighbourhood (extra %s, "
                     "missing %s)" % (extra, missing))

    test = re.search(r"u\.layerMask\s*>\s*0\.5\s*&&\s*luminance\.mask\s*<\s*"
                     r"([\d.]+)", text)
    if not test:
        fails.append("fxaa: the luminance mask test is gone (a filtered pixel "
                     "would no longer require a clean kernel)")
    elif num(test.group(1)) != float(MASK_THRESHOLD):
        fails.append("fxaa: mask threshold %s, expected %s" %
                     (test.group(1), MASK_THRESHOLD))
    else:
        # The condition can be `( mask test ) || ShouldSkipPixel( ... )`, so
        # take the block's first `{` and match braces rather than trying to
        # parse the condition.
        block = brace_block(text, test.end())
        if block is None:
            fails.append("fxaa: cannot read the body of the mask test")
        elif not re.search(r"return\s+Sample\(\s*tex2D\s*,\s*uv\s*\)\s*;",
                           block):
            fails.append("fxaa: the mask test no longer returns the centre "
                         "texel untouched")
    return fails


def check_edges(text):
    fails = []
    if not re.search(r"float\s+mask\s*=\s*1\.0\s*;", text):
        fails.append("edges: the kernel mask is not initialised to 1")
    for axis in ("i", "j"):
        if not re.search(r"for\s*\(\s*int\s+%s\s*=\s*-1\s*;\s*%s\s*<=\s*1\s*;"
                         r"\s*%s\+\+\s*\)" % (axis, axis, axis), text):
            fails.append("edges: the %s loop is not -1..1 (the mask no longer "
                         "covers the exported edge's 3x3 kernel)" % axis)
    if not re.search(r"mask\s*=\s*min\(\s*mask\s*,\s*texture\(\s*uColorTexture\s*,"
                     r"\s*vTexCoord0\s*\+\s*u\.invRes\s*\*\s*vec2\(\s*i\s*,\s*j"
                     r"\s*\)\s*\)\.a\s*\)", text):
        fails.append("edges: the min() over the kernel's alpha is gone")
    guard = re.search(r"u\.layerMask\s*>\s*0\.5", text)
    if not guard:
        fails.append("edges: the whole mask block lost its layerMask guard")
    thresh = re.search(r"mask\s*<\s*([\d.]+)\s*\)?\s*\{?\s*color\.xy\s*=\s*"
                       r"vec2\(\s*0\.0\s*\)", text)
    if not thresh:
        fails.append("edges: the suppressed-edge assignment "
                     "(mask < threshold -> color.xy = 0) is gone")
    elif num(thresh.group(1)) != float(MASK_THRESHOLD):
        fails.append("edges: mask threshold %s, expected %s" %
                     (thresh.group(1), MASK_THRESHOLD))
    return fails


def check_blend(text):
    fails = []
    body = func_body(text, "main")
    if body is None:
        return ["blend: main not found"]

    fetches = re.findall(r"texture\(\s*uBlendTexture\s*,\s*([^)]+?)\)", body)
    if len(fetches) != 3:
        fails.append("blend: %d weight fetches, expected exactly 3 (self, "
                     "right, top); every extra one can pull colour across a "
                     "layer boundary" % len(fetches))
    else:
        coords = [f.strip() for f in fetches]
        if coords != ["vOffset.xy", "vOffset.zw", "vTexCoord0"]:
            fails.append("blend: weights are read at %s, expected "
                         "[vOffset.xy, vOffset.zw, vTexCoord0]" % coords)

    off = re.search(r"vOffset\s*=\s*vTexCoord0\.xyxy\s*\+\s*u\.invRes\.xyxy\s*\*\s*"
                    r"vec4\(\s*(-?[\d.]+)\s*,\s*(-?[\d.]+)\s*,\s*(-?[\d.]+)\s*,"
                    r"\s*(-?[\d.]+)\s*\)", body)
    if not off:
        fails.append("blend: the vOffset definition (self, +1 right, +1 top) "
                     "is gone")
    else:
        got = tuple(num(off.group(i)) for i in range(1, 5))
        if got != (1.0, 0.0, 0.0, 1.0):
            fails.append("blend: vOffset offsets %s, expected (1, 0, 0, 1) - "
                         "the weight must come from the immediate neighbour "
                         "the edges pass covered" % (got,))

    quiet = re.search(r"dot\(\s*a\s*,\s*vec4\([^)]*\)\s*\)\s*<\s*1e-5", body)
    if not quiet:
        fails.append("blend: the 'no blending weight' test is gone")
    else:
        after = body[quiet.end():]
        if not re.search(r"color\s*=\s*texture\(\s*uColorTexture\s*,\s*"
                         r"vTexCoord0\s*\)", after):
            fails.append("blend: a pixel without weights no longer copies its "
                         "own texel (a suppressed pixel could be rewritten)")
    return fails


CHECKS = (
    (FXAA, check_fxaa),
    (EDGES, check_edges),
    (BLEND, check_blend),
)


def analyse(read):
    """Run every check over `read(name)` -> (text or None, error or None)."""
    fails = []
    for name, check in CHECKS:
        text, err = read(name)
        if text is None:
            fails.append("%s: %s" % (name, err))
            continue
        fails.extend(check(strip_comments(text)))
    return fails


def self_test():
    sources = {}
    for name, _check in CHECKS:
        sources[name] = (SHADER_DIR / name).read_text(encoding="utf-8",
                                                      errors="replace")

    def read(name):
        return sources[name], None

    bad = 0

    def case(label, want_ok, mutate=None):
        nonlocal bad
        saved = dict(sources)
        if mutate:
            mutate()
        fails = analyse(read)
        good = (not fails) == want_ok
        if not good:
            bad += 1
        print("  %s %-46s %s" % ("ok  " if good else "FAIL", label,
                                 "clean" if not fails else fails[0][:60]))
        sources.clear()
        sources.update(saved)

    case("unchanged shaders pass", True)

    def drop_tap():
        sources[FXAA] = sources[FXAA].replace(
            "l.mask = min( l.mask, c.a );", "", 1)

    case("fxaa: one kernel tap dropped", False, drop_tap)

    def widen_tap():
        sources[FXAA] = sources[FXAA].replace("vec2( 0.0, 1.0 )",
                                              "vec2( 0.0, 2.0 )", 1)

    case("fxaa: kernel widened to a 5x5 tap", False, widen_tap)

    def lower_threshold():
        sources[FXAA] = sources[FXAA].replace("luminance.mask < 0.75",
                                              "luminance.mask < 0.5")

    case("fxaa: threshold lowered to 0.5", False, lower_threshold)

    def drop_early_out():
        sources[FXAA] = sources[FXAA].replace("return Sample( tex2D, uv );",
                                              "", 1)

    case("fxaa: early-out no longer returns centre", False, drop_early_out)

    def comment_only_tap():
        sources[FXAA] = sources[FXAA].replace(
            "float LuminanceOf( vec4 c ) {",
            "// l.mask = min( l.mask, c.a );\n\t\tfloat LuminanceOf( vec4 c ) {",
            1)

    case("fxaa: a commented-out tap does not count", True, comment_only_tap)

    def widen_loop():
        sources[EDGES] = sources[EDGES].replace("for (int j = -1; j <= 1; j++)",
                                                "for (int j = -2; j <= 1; j++)")

    case("edges: kernel no longer symmetric", False, widen_loop)

    def edges_threshold():
        sources[EDGES] = sources[EDGES].replace("if (mask < 0.75)",
                                                "if (mask < 0.5)")

    case("edges: threshold lowered to 0.5", False, edges_threshold)

    def edges_no_guard():
        sources[EDGES] = sources[EDGES].replace("if (u.layerMask > 0.5) {",
                                                "if (true) {")

    case("edges: mask no longer gated on the mode", False, edges_no_guard)

    def fourth_weight():
        sources[BLEND] = sources[BLEND].replace(
            "  vec4 a;",
            "  vec4 a;\n  float extra = texture(uBlendTexture, vOffset.zw).r;",
            1)

    case("blend: a fourth weight fetch", False, fourth_weight)

    def far_offset():
        sources[BLEND] = sources[BLEND].replace(
            "vec4(1.0, 0.0, 0.0, 1.0)", "vec4(2.0, 0.0, 0.0, 1.0)")

    case("blend: weights from two texels away", False, far_offset)

    print("self-test: %s (%d case(s))" % ("FAILED" if bad else "passed",
                                          len(CHECKS) + 11))
    return 1 if bad else 0


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)

    if a.self_test:
        return self_test()

    def read(name):
        path = SHADER_DIR / name
        if not path.is_file():
            return None, "missing"
        return path.read_text(encoding="utf-8", errors="replace"), None

    fails = analyse(read)
    for name, check in CHECKS:
        text, err = read(name)
        if text is None:
            continue
        mine = check(strip_comments(text))
        print("  %s %-22s %s" % ("ok  " if not mine else "FAIL", name,
                                 "; ".join(mine) if mine else "mask invariant"))
    if fails:
        print("shader layer mask: FAILED (%d)" % len(fails))
        return 1
    print("shader layer mask: ok (3 shaders: kernel, threshold, taps)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

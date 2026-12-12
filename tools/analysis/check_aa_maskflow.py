#!/usr/bin/env python3
"""T0: the alpha mask never outlives the image it was written into.

The mask is a property of one image: the back buffer, at the moment it is
presented.  Three places can take that image away from the protocol without
anything in C++ noticing, and each one is a silent layer halo:

  * a seed drawn while render target 0 is a guest texture.  The quad lands in
    the guest's texture (corrupting it) and the back buffer keeps the previous
    frame's alpha over new pixels.  `before_draw` has to refuse to seed on
    `rtSeen` *and* on `rtTexture`: the first is a texture bound earlier in this
    frame, the second one still bound from the previous frame.
  * a texture bound as render target 0 while the back buffer still holds a
    mask.  Present() skips its cancel quad in that case because the quad must
    not be drawn into the guest's texture, so the mask has to be zeroed at the
    switch instead - while the back buffer is still bound, before
    `g.rtTexture = 1`.
  * a copy straight into the back buffer after that switch.  The copy writes
    an alpha this module cannot reach before the swap, so `surface_write` has
    to record it and Present() has to switch the filter off rather than read
    it.  On a blitted, opaque image the unprovable alpha is "every pixel is a
    layer", i.e. the whole screen including UI gets smoothed.

The mirror image is the guest reading the alpha back, which is the assumption
the whole design rests on ("dead state"): under its own X8R8G8B8 format every
pixel of the back buffer reads alpha 1, so a copy out has to see 1 as well, and
the swap-chain image a front-buffer read returns cannot be repainted at all.

None of this compiles into a type error and no render-state gate can see it:
`aa_keys` checks which keys reach the protocol, `aa_state` checks the state
shadow, `aa_mask` the shaders.  The detector is P8 on a device, which needs a
build and a person entering a map.  These checks are the cheap substitute, on
comment-stripped source so prose about the rule cannot satisfy it.

Usage:
    python3 tools/analysis/check_aa_maskflow.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "runtime/hle/d3d9/layer_aa.cpp"


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def func_body(text, name):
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


def case_body(text, key):
    """The `case <key>:` body of layer_aa_call, up to the next case label."""
    marks = list(re.finditer(r"\n    case (0x[0-9a-f]{4}):", text))
    idx = next((i for i, m in enumerate(marks) if m.group(1) == key), None)
    if idx is None:
        return None
    end = marks[idx + 1].start() if idx + 1 < len(marks) else len(text)
    default = text.find("\n    default:", marks[idx].end(), end)
    if default >= 0:
        end = default
    return text[marks[idx].start():end]


def label_group(text, keys):
    """The fall-through group of consecutive `case` labels in `keys`."""
    marks = list(re.finditer(r"\n    case (0x[0-9a-f]{4}):", text))
    start = None
    for m in marks:
        if m.group(1) in keys:
            if start is None:
                start = m.start()
        elif start is not None:
            return text[start:m.start()]
    return None if start is None else text[start:]


def present_chunk(text):
    """The Present case body (0x0111, falling through to 0x0303)."""
    marks = list(re.finditer(r"\n    case (0x[0-9a-f]{4}):", text))
    idx = next((i for i, m in enumerate(marks)
                if m.group(1) == "0x0111"), None)
    if idx is None:
        return None
    end_idx = idx + 1
    while (end_idx < len(marks)
           and marks[end_idx].start() - marks[end_idx - 1].end() < 40):
        end_idx += 1
    end = marks[end_idx].start() if end_idx < len(marks) else len(text)
    return text[marks[idx].start():end]


def branch(chunk, condition):
    """The `if (<condition>) { ... }` body `chunk` first contains."""
    index = chunk.find(condition)
    if index < 0:
        return None
    start = chunk.find("{", index)
    if start < 0:
        return None
    depth = 0
    for i in range(start, len(chunk)):
        if chunk[i] == "{":
            depth += 1
        elif chunk[i] == "}":
            depth -= 1
            if depth == 0:
                return chunk[start + 1:i]
    return None


SEED_GUARD = re.compile(r"if\s*\(\s*!g\.dev\s*\|\|[^)]*\)\s*return\s*;")


def analyse(text):
    fails = []
    text = strip_comments(text)

    # --- 1. no seed into a guest texture ---------------------------------
    before = func_body(text, "before_draw")
    if before is None:
        fails.append("before_draw not found")
    else:
        guard = SEED_GUARD.search(before)
        if not guard:
            fails.append("before_draw has no `if (!g.dev || ...) return;` "
                         "guard to skip seeding")
        else:
            for needle in ("!g.dev", "g.rtSeen", "g.rtTexture"):
                if needle not in guard.group(0):
                    fails.append("before_draw seeds with %s not guarding the "
                                 "quad: a marker drawn then lands in a guest "
                                 "texture and the back buffer keeps an old "
                                 "mask over new pixels" % needle)

    # --- 2. the mask is zeroed before a texture takes over RT0 -----------
    target = case_body(text, "0x0125")
    if target is None:
        fails.append("SetRenderTarget (0x0125) not found")
    else:
        quad_at = target.find("marker_quad(0.0f)")
        tex_at = target.find("g.rtTexture = 1")
        if quad_at < 0:
            fails.append("SetRenderTarget does not draw the cancel quad when a "
                         "texture takes render target 0 while the back buffer "
                         "still holds a mask")
        elif tex_at < 0:
            fails.append("SetRenderTarget never records that render target 0 "
                         "became a texture")
        elif tex_at < quad_at:
            fails.append("SetRenderTarget records rtTexture before it zeroes "
                         "the mask, so the cancel quad is skipped")
        if "if (!surf) break;" not in target:
            fails.append("SetRenderTarget treats a NULL render target as the "
                         "back buffer: DXVK rejects SetRenderTarget(0, NULL) "
                         "and keeps the old target, so the next seed would be "
                         "drawn into the guest's texture")
        guard_at = target.find("if (!g.rtTexture)")
        if quad_at >= 0 and (guard_at < 0 or guard_at > quad_at):
            fails.append("the cancel quad in SetRenderTarget is not guarded by "
                         "`!g.rtTexture`: it would be drawn into the texture "
                         "that is taking over")
        if quad_at >= 0:
            after = target[quad_at:]
            if "g.maskLost = 0" not in after:
                fails.append("the SetRenderTarget cancel quad does not clear "
                             "maskLost: a copy recorded earlier would keep the "
                             "filter off for a mask that is gone")
    if "g.maskDirty = 0" not in (target or ""):
        fails.append("SetRenderTarget does not clear maskDirty after the "
                     "cancel quad")
    if target is not None and "restore_guest()" not in target:
        fails.append("SetRenderTarget does not restore the guest's blend state "
                     "when a texture takes render target 0: the guest keeps "
                     "DESTBLENDALPHA=D3DBLEND_ONE and renders differently for "
                     "the rest of the frame")

    # --- 3. a copy that beats the quad is recorded -----------------------
    write = func_body(text, "surface_write")
    if write is None:
        fails.append("surface_write not found")
    else:
        recorded = re.search(r"if\s*\(\s*g\.rtTexture\s*\)\s*g\.maskLost\s*=\s*1\s*;",
                             write)
        if not recorded:
            fails.append("surface_write does not set maskLost when the back "
                         "buffer is copied while render target 0 is a texture: "
                         "Present skips its quad then and an alpha nobody wrote "
                         "would reach the filter")

    # --- 4. the recorded copy disarms both sides -------------------------
    present = present_chunk(text)
    if present is None:
        fails.append("the Present case (0x0111) is not in layer_aa_call")
    else:
        lost = branch(present, "g.rtTexture && g.maskLost")
        if lost is None:
            fails.append("Present has no `g.rtTexture && g.maskLost` branch: "
                         "the filter reads an alpha a guest copy wrote")
        else:
            for needle in ("note_armed(0)", "wc3_aa_disable("):
                if needle not in lost:
                    fails.append("the maskLost branch in Present does not call "
                                 "%s: the filter stays armed on an unprovable "
                                 "mask" % needle)
        cancel = branch(present, "!(g.frame_open")
        if cancel is None:
            fails.append("Present lost its cancel-quad condition")
        elif "g.maskLost = 0" not in cancel:
            fails.append("Present's cancel quad does not clear maskLost, so a "
                         "copy recorded before it switches the filter off on a "
                         "later frame with no reason")

    # --- 5. the flag does not outlive the image --------------------------
    reset = func_body(text, "reset_frame")
    if reset is None:
        fails.append("reset_frame not found")
    elif "g.maskLost" not in reset:
        fails.append("reset_frame does not clear maskLost: a new device or a "
                     "new frame inherits the previous frame's verdict")

    # --- 6. the guest can read the mask out of the frame -----------------
    # Everything above writes the mask; these two paths hand it back.  Under
    # the X8R8G8B8 format the guest asked for, the alpha of a copy out of the
    # back buffer is 1 in every pixel, so the seed has to put 1 there first.
    read = func_body(text, "surface_read")
    if read is None:
        fails.append("surface_read not found: the alpha channel is dead state "
                     "only until the guest copies the frame out")
    else:
        if "thin_unwrap" not in read or not re.search(
                r"thin_arg\s*\(\s*c\s*,\s*argn\s*\)", read):
            fails.append("surface_read does not compare the unwrapped guest "
                         "surface named by the caller against the back buffer")
        tex = branch(read, "g.rtTexture")
        tex_at = read.find("g.rtTexture")
        quad_at = read.find("marker_quad(1.0f)")
        if tex is None:
            fails.append("surface_read has no `if (g.rtTexture ...)` branch: the "
                         "seed would be drawn into the guest's texture")
        else:
            for needle in ("note_armed(0)", "wc3_aa_disable(", "g.lost = 1"):
                if needle not in tex:
                    fails.append("surface_read does not call %s when it cannot "
                                 "paint the X8 alpha: the copy carries a mask "
                                 "value the X8 device would never produce"
                                 % needle)
        if quad_at < 0:
            fails.append("surface_read never paints alpha 1 before the copy: "
                         "the guest receives the mask instead of the X8 alpha")
        elif tex_at > quad_at:
            fails.append("surface_read paints the seed before it checks for a "
                         "bound texture")
        if quad_at >= 0 and not re.search(
                r"marker_quad\(1\.0f\)\s*;\s*g\.cancelled\s*=\s*1\s*;", read):
            fails.append("surface_read does not cancel the frame after the "
                         "seed: the seed marks drawn UI pixels as layer and "
                         "the filter would smooth them")

    # --- 7. every path that hands the alpha back is routed ---------------
    call = func_body(text, "layer_aa_call")
    if call is None:
        fails.append("layer_aa_call not found")
    else:
        copy = label_group(call, {"0x011e", "0x0122"})
        if copy is None:
            fails.append("the copy cases (0x011e/0x0122) are not in "
                         "layer_aa_call")
        else:
            for needle in ("surface_write(c, 3)", "surface_read(c, 1)"):
                if needle not in copy:
                    fails.append("the back-buffer copy cases do not call %s: "
                                 "one direction of the copy is untracked"
                                 % needle)
        rt_data = case_body(text, "0x0120")
        if rt_data is None or "surface_read(c, 1)" not in rt_data:
            fails.append("GetRenderTargetData (0x0120) does not run "
                         "surface_read: the guest gets the mask as the alpha "
                         "of the surface it asked for")
        front = case_body(text, "0x0121")
        if front is None:
            fails.append("GetFrontBufferData (0x0121) is not handled: the "
                         "guest reads the mask straight out of the presented "
                         "image")
        else:
            for needle in ("note_armed(0)", "wc3_aa_disable(", "g.lost = 1"):
                if needle not in front:
                    fails.append("the front-buffer read does not call %s: AA "
                                 "keeps running over a frame whose alpha the "
                                 "guest now reads" % needle)

    # --- 8. a second swap chain is not ours ------------------------------
    chain = case_body(text, "0x010d")
    if chain is None:
        fails.append("CreateAdditionalSwapChain (0x010d) is not handled: a "
                     "second chain has back buffers and images without a "
                     "mask, and the filter would read whatever alpha the "
                     "guest's Clear left there")
    else:
        for needle in ("note_armed(0)", "wc3_aa_disable(", "g.lost = 1"):
            if needle not in chain:
                fails.append("CreateAdditionalSwapChain does not call %s: AA "
                             "keeps running without a mask in the presented "
                             "image" % needle)

    return fails


def self_test():
    original = SOURCE.read_text(encoding="utf-8")
    bad = 0
    total = 0

    def cut(text, needle, after=None):
        base = text.find(after) if after else 0
        index = text.find(needle, base if base >= 0 else 0)
        if index < 0:
            return text
        return text[:index] + text[index + len(needle):]

    def case(label, mutate):
        nonlocal bad, total
        total += 1
        text = mutate(original)
        if text == original:
            bad += 1
            print("  %s %-52s mutation did not apply" % ("FAIL", label))
            return
        fails = analyse(text)
        good = bool(fails)
        if not good:
            bad += 1
        print("  %s %-52s %s" % ("ok  " if good else "FAIL", label,
                                 fails[0] if fails else "not detected"))

    good = analyse(strip_comments(original))
    total += 1
    if good:
        bad += 1
        print("  FAIL %-52s %s" % ("unmodified source", good[0]))
    else:
        print("  ok   %-52s no findings" % "unmodified source")

    case("seed guard drops rtTexture",
         lambda t: t.replace("|| g.rtSeen || g.rtTexture", "|| g.rtSeen", 1))
    case("seed guard drops rtSeen",
         lambda t: t.replace("|| g.rtSeen || g.rtTexture", "|| g.rtTexture", 1))
    case("no cancel quad at the RT switch",
         lambda t: cut(t, "marker_quad(0.0f);", "if (!g.rtTexture) {"))
    case("quad guarded by the wrong condition",
         lambda t: t.replace("if (!g.rtTexture) {", "if (g.rtTexture) {", 1))
    case("maskLost cleared before the quad",
         lambda t: t.replace("if (!g.rtTexture) {\n"
                             "            marker_quad(0.0f);\n"
                             "            g.maskDirty = 0;\n"
                             "            g.maskLost = 0;",
                             "if (!g.rtTexture) {\n"
                             "            g.maskDirty = 0;\n"
                             "            g.maskLost = 0;\n"
                             "            marker_quad(0.0f);", 1))
    case("surface_write forgets the copy",
         lambda t: t.replace("if (g.rtTexture) g.maskLost = 1;", "", 1))
    case("Present reads a stolen mask",
         lambda t: t.replace("} else if (g.rtTexture && g.maskLost) {",
                             "} else if (0) {", 1))
    case("Present keeps the filter armed",
         lambda t: cut(t, "note_armed(0);", "g.rtTexture && g.maskLost"))
    case("Present never disables the filter",
         lambda t: cut(t, "if (wc3_aa_disable) wc3_aa_disable();",
                       "the mask cannot be zeroed"))
    case("cancel quad keeps maskLost",
         lambda t: t.replace("            marker_quad(0.0f);\n"
                             "            g.maskDirty = 0;\n"
                             "            g.maskLost = 0;\n",
                             "            marker_quad(0.0f);\n"
                             "            g.maskDirty = 0;\n", 1))
    case("reset_frame forgets maskLost",
         lambda t: t.replace("g.maskLost   = 0;", "", 1))
    case("takeover not restored at the RT switch",
         lambda t: cut(t, "restore_guest();", "if (!g.rtTexture) {"))
    case("NULL render target taken for the back buffer",
         lambda t: cut(t, "if (!surf) break;", "void *surf = thin_unwrap"))

    # --- AA-12: the guest reads the alpha back ------------------------
    case("copy out keeps the mask as alpha",
         lambda t: cut(t, "marker_quad(1.0f);", "void surface_read("))
    case("copy out seeds into a bound texture",
         lambda t: t.replace("if (g.rtTexture || g.w <= 0 || g.h <= 0) {",
                             "if (0) {", 1))
    case("copy out keeps the frame trusted",
         lambda t: cut(t, "g.cancelled = 1;", "marker_quad(1.0f);"))
    case("copy out cannot paint but keeps AA on",
         lambda t: cut(t, "if (wc3_aa_disable) wc3_aa_disable();",
                       "the alpha cannot be made exact"))
    case("StretchRect stops watching the source",
         lambda t: t.replace("        surface_write(c, 3);\n"
                             "        surface_read(c, 1);", 
                             "        surface_write(c, 3);", 1))
    case("GetRenderTargetData is not routed",
         lambda t: t.replace("    case 0x0120: /* GetRenderTargetData(rt, dst) */\n"
                             "        surface_read(c, 1);\n"
                             "        break;\n", "", 1))
    case("front buffer read keeps AA on",
         lambda t: cut(t, "note_armed(0);", "case 0x0121:"))
    case("front buffer read does not latch off",
         lambda t: cut(t, "g.lost = 1;", "case 0x0121:"))

    # --- a second swap chain is not ours ------------------------------
    case("additional swap chain keeps AA on",
         lambda t: cut(t, "note_armed(0);", "case 0x010d:"))
    case("additional swap chain does not latch off",
         lambda t: cut(t, "g.lost = 1;", "case 0x010d:"))

    print("self-test: %s (%d/%d)" %
          ("FAILED" if bad else "passed", total - bad, total))
    return 1 if bad else 0


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)

    if a.self_test:
        return self_test()

    if not SOURCE.is_file():
        print("layer_aa.cpp: missing")
        return 1
    fails = analyse(strip_comments(SOURCE.read_text(encoding="utf-8")))
    for f in fails:
        print("  FAIL %s" % f)
    if fails:
        print("layer mask lifetime: FAILED (%d)" % len(fails))
        return 1
    print("layer mask lifetime: ok (seed, RT switch, copy, Present, reset)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

#!/usr/bin/env python3
"""T0: the alpha mask never outlives the image it was written into.

The mask is a property of one image: the back buffer, at the moment it is
presented.  Four places can take that image away from the protocol without
anything in C++ noticing, and each one is a silent layer halo:

  * a seed drawn while render target 0 is a guest texture.  The quad lands in
    the guest's texture (corrupting it) and the back buffer keeps the previous
    frame's alpha over new pixels.  `before_draw` has to refuse to seed on
    `rtTexture`, so the interval a texture owns render target 0 writes no mask
    at all.
  * a clear that only covers part of the target.  DXVK clips `Clear` to the
    current viewport intersected with the scissor, so a Clear is only a seed
    when that region covers the back buffer; a rect list always cancels the
    frame.  The alpha byte of the guest's own clear colour is the seed - RGB
    stays the guest's and no device call is issued - which is why the argument
    slot and the RGB mask are checked here.
  * a copy straight into the back buffer.  The copy writes an alpha this
    module cannot reach, so `surface_write` has to record it; the switch back
    to the back buffer repairs it, and Present switches the filter off when the
    repair has nowhere to land because render target 0 is still a texture.  On
    a blitted, opaque image the unprovable alpha is "every pixel is a layer",
    i.e. the whole screen including UI gets smoothed.
  * render target 1..3 (MRT).  A D3D9 blend equation is per device and the
    clear colour goes to every bound target, so the takeover and the seed would
    reach the guest's own textures: the session stops instead.

The mirror image is the guest reading the alpha back, which is the assumption
the whole design rests on ("dead state"): under its own X8R8G8B8 format every
pixel of the back buffer reads alpha 1, so a copy out has to see 1 as well, and
the swap-chain image a front-buffer read returns cannot be repainted at all.

None of this compiles into a type error and no render-state gate can see it:
`aa_keys` checks that the handler is called, `aa_state` checks the state
shadow, the shaders check nothing outside themselves.  Every latching path is
checked here, plus the one place that latches them (`disarm_session`), so a
path cannot stop the filter without also stopping the mask.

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
# The guest-stack slot of Clear's 4th argument.  thin_arg(c, n) reads
# esp + 4 + n*4, so the colour of the seed lives one slot past the flags: a
# rewrite of the wrong slot corrupts the clear flags or the depth value instead
# of seeding the alpha, and every scenario would still pass.
CLEAR_COLOR_SLOT = re.compile(r"c->esp\s*\+\s*4u\s*\+\s*4u\s*\*\s*4u")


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
            if "!g.dev" not in guard.group(0):
                fails.append("before_draw does not refuse without a device")
            if "g.rtTexture" not in guard.group(0):
                fails.append("before_draw seeds without `g.rtTexture` in the "
                             "guard: the marker lands in a guest texture and "
                             "the back buffer keeps an old mask over new pixels")
            if "rtSeen" in guard.group(0):
                fails.append("before_draw still refuses on the removed "
                             "`rtSeen`: a frame that rendered into a texture "
                             "and came back would never seed again")
        if "if (!g.cleared) return;" not in before:
            fails.append("before_draw does not refuse a frame with no "
                         "whole-target colour Clear: painting alpha 1 over "
                         "unknown content marks drawn UI as layer")
        if "if (!g.marker_ok) {" not in before:
            fails.append("before_draw has no seed gated by `!g.marker_ok`: a "
                         "clear that could not seed would leave the channel "
                         "as the guest's clear wrote it")
        if before.count("marker_quad(") != 2:
            fails.append("before_draw must draw exactly two quads: the "
                         "whole-target seed and one per run of layer draws")
        if "g.maskDirty = 1;\n        g.uiDrawn = 0;" not in before:
            fails.append("the whole-target seed does not consume the record of "
                         "the non-layer draws it repainted: the layer after it "
                         "would spend a second quad on the same pixels")
        # A layer phase that starts after a non-layer draw owns its pixels
        # (the cinematic portrait is composited into the letterbox panel), so
        # its seed is restored once, before the phase's first draw.  Both the
        # condition and the phase record are load-bearing: without the first a
        # layer that opens the frame draws a needless quad, without the second
        # every draw of the phase re-seeds.
        i_layer = before.find("if (ph == PH_LAYER) {")
        i_else = before.find("} else {", i_layer) if i_layer >= 0 else -1
        if i_layer < 0 or i_else < 0:
            fails.append("before_draw does not branch on the projection phase "
                         "around the layer re-seed")
        else:
            layer = before[i_layer:i_else]
            rest = before[i_else:i_else + 400]
            if "if (g.uiDrawn) {" not in layer:
                fails.append("the layer re-seed is not gated by a non-layer "
                             "draw: a layer that opens the frame would draw a "
                             "needless quad")
            if layer.count("marker_quad(") != 1:
                fails.append("a layer phase does not restore exactly one seed "
                             "quad before its first draw")
            if "g.uiDrawn = 0;" not in layer:
                fails.append("the layer re-seed does not consume the record: "
                             "every draw of the run would re-seed")
            if "g.uiDrawn = 1;" not in rest:
                fails.append("the non-layer phase does not record uiDrawn: a "
                             "layer drawn after it would never re-seed and "
                             "the cinematic portrait stays unfiltered")

    # --- 2. a whole-target Clear seeds without a draw ---------------------
    clear = case_body(text, "0x012b")
    if clear is None:
        fails.append("Clear (0x012b) not found")
    else:
        i_flags = clear.find("if (!(thin_arg(c, 3) & D3DCLEAR_TARGET)) break;")
        i_tex = clear.find("if (g.rtTexture) break;")
        i_rects = clear.find("if (thin_arg(c, 1) && thin_arg(c, 2)) {")
        i_cover = clear.find("if (!clear_covers_target()) {")
        i_slot = CLEAR_COLOR_SLOT.search(clear)
        i_rgb = clear.find("& 0x00FFFFFFu")
        i_alpha = clear.find("| 0xFF000000u")
        i_seed = clear.find("g.trusted = 1;")
        if i_flags < 0:
            fails.append("Clear does not test D3DCLEAR_TARGET first: a "
                         "depth/stencil-only clear would re-seed over drawn UI")
        if i_tex < 0:
            fails.append("Clear does not skip a clear that targets a guest "
                         "texture: the rewrite would seed an alpha nobody reads")
        if i_rects < 0:
            fails.append("Clear does not cancel a rect-list clear: the region "
                         "it covered is unknown, so part of the mask stays the "
                         "previous frame's")
        if i_cover < 0:
            fails.append("Clear seeds without proving that the region it "
                         "paints covers the back buffer (DXVK clips Clear to "
                         "viewport ∩ scissor)")
        if i_slot is None:
            fails.append("Clear does not parse its alpha on the real argument "
                         "slot (esp + 4 + 4*4): the seed would rewrite the "
                         "flags or the depth value")
        if i_rgb < 0 or i_alpha < 0:
            fails.append("Clear does not keep the guest's RGB while forcing an "
                         "opaque alpha: the frame's colour would change")
        if i_seed < 0 or "g.marker_ok = 1;" not in clear or \
                "g.maskDirty = 1;" not in clear:
            fails.append("the seeded Clear does not record marker_ok/maskDirty: "
                         "the next draw would re-seed and the mask would look "
                         "unwritten")
        if "g.uiDrawn = 0;" not in clear:
            fails.append("the seeded Clear does not clear the per-frame record "
                         "of non-layer draws: a layer after it would spend a "
                         "seed quad on pixels the clear just repainted")
        cancel = clear.find("g.cancelled = 1;")
        if cancel < 0 or cancel > i_cover:
            fails.append("a rect-list clear does not cancel the frame: "
                         "Present would filter a mask with an unprovable border")
        order = (("the D3DCLEAR_TARGET test", i_flags),
                 ("the guest-texture test", i_tex),
                 ("the rect-list test", i_rects),
                 ("the coverage test", i_cover),
                 ("the colour rewrite", i_rgb))
        if all(idx >= 0 for _, idx in order):
            if [idx for _, idx in order] != sorted(idx for _, idx in order):
                fails.append("the Clear branch order is not flags -> texture "
                             "-> rect list -> coverage -> rewrite: a clear "
                             "that cannot seed would be rewritten or a "
                             "partially covering one seeded")

    # --- 3. the coverage test is viewport ∩ scissor -----------------------
    cov = func_body(text, "clear_covers_target")
    if cov is None:
        fails.append("clear_covers_target not found: nothing bounds the seed "
                     "to the region DXVK's Clear really paints")
    else:
        for needle, why in (
                ("g.vp.X", "the viewport origin"),
                ("g.vp.Width", "the viewport extent"),
                ("g.scEnabled", "the scissor test"),
                ("g.sc.left", "the scissor rect")):
            if needle not in cov:
                fails.append("clear_covers_target ignores %s: a clear that "
                             "does not cover the target would seed the whole "
                             "back buffer" % why)
        if "g.w" not in cov or "g.h" not in cov:
            fails.append("clear_covers_target does not compare against the "
                         "back buffer extent")

    # --- 4. render target 0: suspend, and repair on the way back ---------
    target = case_body(text, "0x0125")
    if target is None:
        fails.append("SetRenderTarget (0x0125) not found")
    else:
        if "if (!surf) break;" not in target:
            fails.append("SetRenderTarget treats a NULL render target as the "
                         "back buffer: DXVK rejects SetRenderTarget(0, NULL) "
                         "and keeps the old target, so the next seed would be "
                         "drawn into the guest's texture")
        if "if (thin_arg(c, 1) != 0) {" not in target or \
                "disarm_session(" not in target:
            fails.append("SetRenderTarget ignores render target 1..3: with "
                         "MRT the per-device blend equation and the clear "
                         "colour reach the guest's own textures")
        i_back = target.find("g.rtTexture = 0;")
        i_repair = target.find("if (g.maskLost) {")
        i_quad = target.find("marker_quad(0.0f);")
        i_switch = target.find("g.rtTexture = 1;")
        i_rest = target.find("restore_guest();")
        if i_back < 0:
            fails.append("SetRenderTarget never records that the back buffer "
                         "took render target 0 back")
        if i_switch < 0:
            fails.append("SetRenderTarget never records that render target 0 "
                         "became a texture")
        if i_switch >= 0 and 0 <= i_back < i_switch and i_repair < 0:
            fails.append("SetRenderTarget does not repair a mask a copy "
                         "overwrote while the texture was bound: the alpha "
                         "stays wrong and Present cannot fix it")
        if i_repair >= 0 and i_quad < 0:
            fails.append("the SetRenderTarget repair draws no quad: the alpha "
                         "the copy left in the back buffer is not zeroed")
        if i_switch >= 0 and target.find("marker_quad", i_switch) >= 0:
            fails.append("SetRenderTarget draws a quad after `rtTexture = 1`: "
                         "it lands in the guest's texture")
        if i_rest < 0:
            fails.append("SetRenderTarget does not restore the guest's blend "
                         "state when a texture takes render target 0: the "
                         "guest keeps DESTBLENDALPHA=D3DBLEND_ONE and renders "
                         "differently for the rest of the frame")
        elif i_switch >= 0 and i_rest > i_switch:
            fails.append("SetRenderTarget restores the guest's state after "
                         "the switch: the takeover values are still live when "
                         "the guest starts drawing into the texture")

    # --- 5. a copy that beats the quad is recorded -----------------------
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

    # --- 6. Present: filter only a mask it can prove ---------------------
    present = present_chunk(text)
    if present is None:
        fails.append("the Present case (0x0111) is not in layer_aa_call")
    else:
        lost = branch(present, "g.rtTexture && g.maskLost")
        if lost is None:
            fails.append("Present has no `g.rtTexture && g.maskLost` branch: "
                         "the filter reads an alpha a guest copy wrote")
        elif "disarm_session(" not in lost:
            fails.append("the maskLost branch in Present does not stop the "
                         "session: the filter stays armed on an unprovable mask")
        cancel = branch(present, "!(g.frame_open")
        if cancel is None:
            fails.append("Present lost its cancel-quad condition")
        elif "g.maskLost = 0" not in cancel:
            fails.append("Present's cancel quad does not clear maskLost, so a "
                         "copy recorded before it switches the filter off on a "
                         "later frame with no reason")
        if "g.marker_ok = 0;" not in present:
            fails.append("Present does not clear marker_ok: the next frame "
                         "would trust a seed it never drew")

    # --- 7. one place stops the session ----------------------------------
    dis = func_body(text, "disarm_session")
    if dis is None:
        fails.append("disarm_session not found: every path that cannot prove "
                     "the mask has to stop the protocol and the filter "
                     "together")
    else:
        for needle, why in (
                ("if (restore) restore_guest();",
                 "it would restore state the guest just applied"),
                ("note_armed(0)", "the present filter stays armed"),
                ("wc3_aa_disable(", "the filter stays switched on"),
                ("g.lost = 1", "the protocol keeps running over an image it "
                               "cannot describe"),
                ("reset_frame()", "the frame bookkeeping outlives the device")):
            if needle not in dis:
                fails.append("disarm_session lost `%s`: %s" % (needle, why))

    # --- 8. the flag does not outlive the image --------------------------
    reset = func_body(text, "reset_frame")
    if reset is None:
        fails.append("reset_frame not found")
    elif "g.maskLost" not in reset:
        fails.append("reset_frame does not clear maskLost: a new device or a "
                     "new frame inherits the previous frame's verdict")

    # --- 9. the guest can read the mask out of the frame -----------------
    read = func_body(text, "surface_read")
    if read is None:
        fails.append("surface_read not found: the alpha channel is dead state "
                     "only until the guest copies the frame out")
    else:
        if "thin_unwrap" not in read or not re.search(
                r"thin_arg\s*\(\s*c\s*,\s*argn\s*\)", read):
            fails.append("surface_read does not compare the unwrapped guest "
                         "surface named by the caller against the back buffer")
        quad_at = read.find("marker_quad(1.0f)")
        tex_at = read.find("g.rtTexture")
        tex = branch(read, "g.rtTexture")
        if tex is None:
            fails.append("surface_read has no `if (g.rtTexture ...)` branch: "
                         "the seed would be drawn into the guest's texture")
        elif "disarm_session(" not in tex:
            fails.append("surface_read does not stop the session when it "
                         "cannot paint the X8 alpha: the copy carries a mask "
                         "value the X8 device would never produce")
        if quad_at < 0:
            fails.append("surface_read never paints alpha 1 before the copy: "
                         "the guest receives the mask instead of the X8 alpha")
        elif 0 <= quad_at < tex_at:
            fails.append("surface_read paints the seed before it checks for a "
                         "bound texture")
        if quad_at >= 0 and not re.search(
                r"marker_quad\(1\.0f\)\s*;\s*g\.cancelled\s*=\s*1\s*;", read):
            fails.append("surface_read does not cancel the frame after the "
                         "seed: the seed marks drawn UI pixels as layer and "
                         "the filter would smooth them")

    # --- 10. every path that hands the alpha back is routed --------------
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
        if front is None or "disarm_session(" not in front:
            fails.append("GetFrontBufferData (0x0121) does not stop the "
                         "session: the guest reads the mask straight out of "
                         "the presented image")
        chain = case_body(text, "0x010d")
        if chain is None or "disarm_session(" not in chain:
            fails.append("CreateAdditionalSwapChain (0x010d) does not stop the "
                         "session: a second chain has back buffers and images "
                         "without a mask, and the filter would read whatever "
                         "alpha the guest's Clear left there")
        # The two region hooks have one argument each; reading the second
        # would parse whatever follows on the guest stack as a rectangle.
        for name, key in (("viewport_call", "0x012f"),
                          ("scissor_call", "0x014b")):
            body = func_body(text, name)
            if body is None:
                fails.append("%s not found: Clear coverage cannot be bounded"
                             % name)
            elif "thin_arg(c, 1)" not in body or "thin_arg(c, 2)" in body:
                fails.append("%s does not read its single guest argument: the "
                             "region is parsed from the wrong stack slot and "
                             "every clear falls back to the seed quad" % name)
            if case_body(text, key) is None:
                fails.append("layer_aa_call has no %s case: the region is "
                             "never updated" % name)
        state = func_body(text, "state_call")
        if state is None or "g.scEnabled = v ? 1 : 0;" not in state:
            fails.append("state_call does not shadow D3DRS_SCISSORTESTENABLE: "
                         "clear_covers_target cannot tell whether the scissor "
                         "clips the clear")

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

    def cut_in(text, func, needle):
        start = text.find(func)
        if start < 0:
            return text
        return cut(text, needle, func)

    def replace_in(text, func, old, new):
        start = text.find(func)
        if start < 0:
            return text
        index = text.find(old, start)
        if index < 0:
            return text
        return text[:index] + new + text[index + len(old):]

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

    # --- the seed -------------------------------------------------------
    case("seed guard drops rtTexture",
         lambda t: t.replace("!g.dev || g.rtTexture", "!g.dev", 1))
    case("seed guard refuses on the removed rtSeen",
         lambda t: t.replace("!g.dev || g.rtTexture", "!g.dev || g.rtSeen", 1))
    case("seed without a colour clear",
         lambda t: cut(t, "if (!g.cleared) return;", "void before_draw("))
    case("seed quad not gated by marker_ok",
         lambda t: t.replace("if (!g.marker_ok) {", "if (1) {", 1))

    # --- the layer re-seed ----------------------------------------------
    case("layer re-seed ignores the non-layer draw",
         lambda t: t.replace("if (g.uiDrawn) {", "if (1) {", 1))
    case("layer re-seed repeats within the run",
         lambda t: t.replace("            marker_quad(1.0f);\n"
                             "            g.uiDrawn = 0;\n",
                             "            marker_quad(1.0f);\n", 1))
    case("a layer never re-seeds",
         lambda t: t.replace("if (g.uiDrawn) {", "if (0) {", 1))
    case("a non-layer draw is not recorded",
         lambda t: t.replace("        g.uiDrawn = 1;\n", "", 1))
    case("the whole-target seed keeps the record",
         lambda t: t.replace("        g.uiDrawn = 0;      /* the quad repainted"
                             " every pixel as layer */\n", "", 1))
    case("the seeded Clear keeps the uiDrawn record",
         lambda t: t.replace("        g.uiDrawn = 0;\n        break;\n",
                             "        break;\n", 1))
    case("Clear ignores the flags",
         lambda t: cut(t, "if (!(thin_arg(c, 3) & D3DCLEAR_TARGET)) break;",
                       "case 0x012b:"))
    case("Clear seeds a guest texture",
         lambda t: cut(t, "if (g.rtTexture) break;", "case 0x012b:"))
    case("rect-list clear is trusted",
         lambda t: t.replace("if (thin_arg(c, 1) && thin_arg(c, 2)) {",
                             "if (0) {", 1))
    case("Clear seeds without coverage",
         lambda t: t.replace("if (!clear_covers_target()) {", "if (0) {", 1))
    case("Clear rewrites the wrong argument slot",
         lambda t: t.replace("c->esp + 4u + 4u * 4u",
                             "c->esp + 4u + 3u * 4u", 1))
    case("Clear drops the RGB-preserving mask",
         lambda t: t.replace(" & 0x00FFFFFFu", "", 1))
    case("Clear does not force an opaque alpha",
         lambda t: t.replace(" | 0xFF000000u", "", 1))
    case("Clear does not record the seed",
         lambda t: t.replace("        g.trusted = 1;\n", "", 1))

    # --- the coverage test ---------------------------------------------
    case("coverage ignores the scissor",
         lambda t: t.replace("if (!g.scEnabled) return 1;",
                             "if (1) return 1;", 1))
    case("coverage ignores the scissor rect",
         lambda t: t.replace("return g.sc.left <= 0 && g.sc.top <= 0 &&",
                             "return 1; (void)(", 1))
    case("coverage ignores the viewport origin",
         lambda t: t.replace("if (g.vp.X != 0 || g.vp.Y != 0) return 0;",
                             "", 1))
    case("coverage ignores the viewport extent",
         lambda t: t.replace("if ((int)g.vp.Width < g.w || "
                             "(int)g.vp.Height < g.h) return 0;", "", 1))

    # --- render target 0 ------------------------------------------------
    case("NULL render target taken for the back buffer",
         lambda t: cut(t, "if (!surf) break;", "void *surf = thin_unwrap"))
    case("MRT is ignored",
         lambda t: t.replace("if (thin_arg(c, 1) != 0) {", "if (0) {", 1))
    case("the switch back is not recorded",
         lambda t: cut(t, "g.rtTexture = 0;", "case 0x0125:"))
    case("the switch to a texture is not recorded",
         lambda t: cut(t, "g.rtTexture = 1;", "case 0x0125:"))
    case("a copy is not repaired on the way back",
         lambda t: cut(t, "if (g.maskLost) {", "case 0x0125:"))
    case("the repair draws no quad",
         lambda t: cut(t, "marker_quad(0.0f);", "case 0x0125:"))
    case("a quad is drawn into the guest texture",
         lambda t: t.replace("        g.rtTexture = 1;\n",
                             "        g.rtTexture = 1;\n"
                             "        marker_quad(0.0f);\n", 1))
    case("takeover not restored at the RT switch",
         lambda t: cut(t, "restore_guest();", "case 0x0125:"))
    case("state restored after the switch",
         lambda t: t.replace(
             "        if (g.frame_open) {\n"
             "            restore_guest();\n"
             "            g.frame_open = 0;\n"
             "        }\n"
             "        g.rtTexture = 1;",
             "        g.rtTexture = 1;\n"
             "        if (g.frame_open) {\n"
             "            restore_guest();\n"
             "            g.frame_open = 0;\n"
             "        }", 1))

    # --- surface_write / Present ---------------------------------------
    case("surface_write forgets the copy",
         lambda t: t.replace("if (g.rtTexture) g.maskLost = 1;", "", 1))
    case("Present reads a stolen mask",
         lambda t: t.replace("} else if (g.rtTexture && g.maskLost) {",
                             "} else if (0) {", 1))
    case("Present keeps the filter on a stolen mask",
         lambda t: cut(t, "disarm_session(1);", "g.rtTexture && g.maskLost"))
    case("cancel quad keeps maskLost",
         lambda t: t.replace("            marker_quad(0.0f);\n"
                             "            g.maskDirty = 0;\n"
                             "            g.maskLost = 0;\n",
                             "            marker_quad(0.0f);\n"
                             "            g.maskDirty = 0;\n", 1))
    case("Present keeps marker_ok",
         lambda t: cut(t, "g.marker_ok = 0;", "case 0x0111:"))

    # --- disarm_session -------------------------------------------------
    case("disarm keeps AA on",
         lambda t: cut_in(t, "disarm_session", "note_armed(0);"))
    case("disarm does not latch off",
         lambda t: cut_in(t, "disarm_session", "g.lost = 1;"))
    case("disarm does not switch the filter off",
         lambda t: cut_in(t, "disarm_session", "if (wc3_aa_disable) "
                                               "wc3_aa_disable();"))
    case("disarm always restores the state",
         lambda t: t.replace("if (restore) restore_guest();",
                             "restore_guest();", 1))
    case("reset_frame forgets maskLost",
         lambda t: t.replace("g.maskLost   = 0;", "", 1))

    # --- AA-12: the guest reads the alpha back -------------------------
    case("copy out keeps the mask as alpha",
         lambda t: cut(t, "marker_quad(1.0f);", "void surface_read("))
    case("copy out seeds into a bound texture",
         lambda t: t.replace("if (g.rtTexture || g.w <= 0 || g.h <= 0) {",
                             "if (0) {", 1))
    case("copy out keeps the frame trusted",
         lambda t: cut(t, "g.cancelled = 1;", "marker_quad(1.0f);"))
    case("copy out cannot paint but keeps AA on",
         lambda t: cut_in(t, "surface_read", "disarm_session(1);"))
    case("StretchRect stops watching the source",
         lambda t: t.replace("        surface_write(c, 3);\n"
                             "        surface_read(c, 1);",
                             "        surface_write(c, 3);", 1))
    case("GetRenderTargetData is not routed",
         lambda t: cut(t, "surface_read(c, 1);", "case 0x0120:"))
    case("front buffer read keeps AA on",
         lambda t: cut(t, "disarm_session(1);", "case 0x0121:"))
    case("additional swap chain keeps AA on",
         lambda t: cut(t, "disarm_session(1);", "case 0x010d:"))

    # --- the region hooks ----------------------------------------------
    case("viewport read from the wrong slot",
         lambda t: replace_in(t, "void viewport_call", "thin_arg(c, 1)",
                              "thin_arg(c, 2)"))
    case("scissor read from the wrong slot",
         lambda t: replace_in(t, "void scissor_call", "thin_arg(c, 1)",
                              "thin_arg(c, 2)"))
    case("scissor test not shadowed",
         lambda t: cut_in(t, "void state_call", "g.scEnabled = v ? 1 : 0;"))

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
    print("layer mask lifetime: ok (clear seed, RT switch, copy, Present, "
          "disarm)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

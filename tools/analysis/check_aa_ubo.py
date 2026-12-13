#!/usr/bin/env python3
"""T0: the present pass's uniform buffers must match the shaders' Params blocks.

present_aa.cpp fills one flat float array per frame and hands each shader a
64-byte window of it; nothing on either side is compiled against the other.

    data[UBO_FXAA * kFloatsPerSlot + 2] = g_layerMask ? 1.0f : 0.0f;

against

    layout(set = 0, binding = 1) uniform Params {   // aa_fxaa_depth.frag
        vec2 invRes;
        float layerMask;
    } u;

A field reordered in the GLSL, a slot bound to the wrong descriptor binding or
a write that lands in the padding is invisible to the compiler and to every
other test: `layerMask` would then read a size, a zero or another frame's data.
The filter either runs on the whole screen - the halo the layer modes exist to
prevent - or stops filtering at all, silently.

This check computes the std140 offsets from the shader sources, matches them
against the indices the C++ writes, and matches each UboSlot against the
descriptor binding the C++ passes to write_ubo() and the shader declares.

Usage:
    python3 tools/analysis/check_aa_ubo.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
CPP = ROOT / "runtime/gfx/android/present_aa.cpp"
SHADER_DIR = ROOT / "runtime/gfx/android/shaders"

# UboSlot -> the shader whose Params block that slot feeds.  This mapping is
# the contract: the slot is pushed on the descriptor set of one pass.
SLOTS = {
    "UBO_FXAA": "aa_fxaa_depth.frag",
    "UBO_EDGES": "aa_smaa_edges.frag",
    "UBO_WEIGHTS": "aa_smaa_weights.frag",
    "UBO_BLEND": "aa_smaa_blend.frag",
}

FLOATS = {"float": 1, "vec2": 2, "vec3": 3, "vec4": 4}
ALIGN = {"float": 4, "vec2": 8, "vec3": 16, "vec4": 16}


def shader_block(text):
    """Return (binding, [(field, start_float, floats)]) for `uniform Params`."""
    m = re.search(r"layout\(set\s*=\s*0,\s*binding\s*=\s*(\d+)\)\s*"
                  r"uniform\s+Params\s*\{(.*?)\}\s*\w+\s*;", text, re.S)
    if not m:
        return None, []
    binding, body = int(m.group(1)), m.group(2)
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    out = []
    offset = 0          # in bytes, like std140
    for typ, name in re.findall(r"\b(float|vec2|vec3|vec4)\s+(\w+)", body):
        if typ not in FLOATS:
            return binding, None
        a = ALIGN[typ]
        offset = (offset + a - 1) // a * a
        out.append((name, offset // 4, FLOATS[typ]))
        offset += FLOATS[typ] * 4
    return binding, out


def cpp_layout(text):
    """Return (stride, {slot: [float indices written]}, {slot: binding})."""
    m = re.search(r"constexpr\s+uint32_t\s+kUboStride\s*=\s*(\d+)", text)
    stride = int(m.group(1)) if m else None
    writes = {}
    for slot, idx in re.findall(
            r"data\[\s*(UBO_\w+)\s*\*\s*kFloatsPerSlot\s*\+\s*(\d+)\s*\]", text):
        writes.setdefault(slot, []).append(int(idx))
    bindings = {}
    for binding, slot in re.findall(
            r"write_ubo\(\s*[^,]+,\s*(\d+)\s*,\s*(UBO_\w+)\s*\)", text):
        bindings[slot] = int(binding)
    return stride, writes, bindings


def push_block_size(text):
    """std140 size, in bytes, of the shader's push_constant block (0 = none)."""
    m = re.search(r"layout\(push_constant\)\s*uniform\s+\w+\s*\{(.*?)\}\s*\w+\s*;",
                  text, re.S)
    if not m:
        return 0
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    offset = 0
    for typ, _name in re.findall(r"\b(float|vec2|vec3|vec4|int|uint)\s+(\w+)", body):
        if typ in ("int", "uint"):
            a, n = 4, 1
        elif typ in FLOATS:
            a, n = ALIGN[typ], FLOATS[typ]
        else:
            return -1
        offset = (offset + a - 1) // a * a
        offset += n * 4
    return (offset + 3) // 4 * 4


def check_push(cpp_text, shaders, out=print):
    """The shaders may not read more push constants than the C++ pushes."""
    bad = 0
    m = re.search(r"const float pc\[(\d+)\]\s*=", cpp_text)
    if not m:
        out("FAIL  cannot find the push-constant array in present_aa.cpp")
        return 1
    pushed = int(m.group(1)) * 4
    if "sizeof pc" not in cpp_text:
        out("FAIL  the push size is not sizeof pc, it can drift from the array")
        bad += 1
    for shader in sorted(shaders):
        size = push_block_size(shaders[shader])
        if size < 0:
            out("FAIL  %s: push_constant block has a type this check does not "
                "know" % shader)
            bad += 1
        elif size > pushed:
            out("FAIL  %s declares a %d-byte push block, present_aa.cpp pushes "
                "%d" % (shader, size, pushed))
            bad += 1
    if not bad:
        out("ok    push constants: %d bytes pushed, every shader fits"
            % pushed)
    return 1 if bad else 0


def check(cpp_text, shaders, slots=SLOTS, out=print):
    """Return 0 when every slot's writes cover exactly its shader's fields."""
    stride, writes, bindings = cpp_layout(cpp_text)
    bad = 0

    def fail(msg):
        nonlocal bad
        bad += 1
        out("FAIL  " + msg)

    # write_ubo() hands Vulkan a fixed 64-byte range from the slot's offset.
    if stride is None:
        fail("cannot find kUboStride in present_aa.cpp")
    elif stride < 64:
        fail("kUboStride is %d, write_ubo() describes 64 bytes per slot"
             % stride)

    for slot, shader in slots.items():
        text = shaders.get(shader)
        if text is None:
            fail("%s: %s is missing" % (slot, shader))
            continue
        binding, fields = shader_block(text)
        if binding is None:
            fail("%s: %s has no `uniform Params` block" % (slot, shader))
            continue
        if fields is None:
            fail("%s: %s declares a field type this check does not know"
                 % (slot, shader))
            continue

        want = {name: (start, n) for name, start, n in fields}
        got_binding = bindings.get(slot)
        if got_binding is None:
            fail("%s: no write_ubo() call binds it" % slot)
        elif got_binding != binding:
            fail("%s: write_ubo() binds %d, %s declares %d"
                 % (slot, got_binding, shader, binding))

        written = sorted(writes.get(slot, []))
        if not written:
            fail("%s: present_aa.cpp never writes it" % slot)
            continue
        span = max(start + n for _, start, n in fields)
        for idx in written:
            owner = [name for name, start, n in fields if start <= idx < start + n]
            if not owner:
                fail("%s: index %d lands in the padding before field %r"
                     % (slot, idx, [f[0] for f in fields if f[1] > idx][:1]))
            if idx >= span:
                fail("%s: index %d is past the block (%d floats)"
                     % (slot, idx, span))
        for name, start, n in fields:
            missing = [i for i in range(start, start + n) if i not in written]
            if missing:
                fail("%s: %s is only partly written (index %s unused)"
                     % (slot, name, missing))
        if not bad:
            out("ok    %-11s %-22s binding %d  %s"
                % (slot, shader, binding,
                   ", ".join("%s@%d" % (name, start) for name, start, _ in fields)))

    return 1 if bad else 0


SYN_CPP = """
constexpr uint32_t kUboStride = 256;
enum UboSlot { UBO_FXAA = 0 };
void fill() {
    constexpr uint32_t kFloatsPerSlot = kUboStride / sizeof(float);
    float data[kFloatsPerSlot] = {};
    data[UBO_FXAA * kFloatsPerSlot + 0] = a;
    data[UBO_FXAA * kFloatsPerSlot + 1] = b;
    data[UBO_FXAA * kFloatsPerSlot + 2] = c;
}
void bind() { write_ubo(set, 1, UBO_FXAA); }
"""

SYN_SHADER = """
layout(set = 0, binding = 1) uniform Params {
    vec2 invRes;
    float layerMask;   /* the flag */
} u;
"""

SYN_SLOTS = {"UBO_FXAA": "aa_fxaa_depth.frag"}


def selftest():
    cases = []

    def add(name, cpp, shader, slots, want):
        cases.append((name, cpp, shader, slots, want))

    good = {"aa_fxaa_depth.frag": SYN_SHADER}
    add("offsets and binding agree", SYN_CPP, good, SYN_SLOTS, 0)

    add("field order swapped in the shader",
        SYN_CPP,
        {"aa_fxaa_depth.frag": SYN_SHADER.replace(
            "    vec2 invRes;\n    float layerMask;",
            "    float layerMask;\n    vec2 invRes;")},
        SYN_SLOTS, 1)

    add("write_ubo binds the wrong descriptor",
        SYN_CPP.replace("write_ubo(set, 1, UBO_FXAA)",
                        "write_ubo(set, 2, UBO_FXAA)"),
        good, SYN_SLOTS, 1)

    add("a write lands past the block",
        SYN_CPP.replace("kFloatsPerSlot + 2] = c",
                        "kFloatsPerSlot + 7] = c"),
        good, SYN_SLOTS, 1)

    add("a field is only partly written",
        SYN_CPP.replace("    data[UBO_FXAA * kFloatsPerSlot + 1] = b;\n", ""),
        good, SYN_SLOTS, 1)

    add("stride smaller than the descriptor range",
        SYN_CPP.replace("kUboStride = 256", "kUboStride = 32"),
        good, SYN_SLOTS, 1)

    add("the shader has no Params block",
        SYN_CPP, {"aa_fxaa_depth.frag": "void main() {}"}, SYN_SLOTS, 1)

    push_ok = SYN_CPP + "\nstatic const float pc[2] = { a, b }; cmdPush(0, sizeof pc, pc);\n"
    push_big = ("layout(push_constant) uniform Scale {\n"
                "    vec2 dstScale;\n    vec4 more;\n} p;\n")
    push_cases = [
        ("push block fits", push_ok, good, 0),
        ("shader reads more push constants than are pushed", push_ok,
         {"aa_fxaa_depth.frag": SYN_SHADER + push_big}, 1),
        ("push size is not sizeof pc",
         push_ok.replace("sizeof pc", "8u"), good, 1),
    ]

    bad = 0
    total = 0
    for name, cpp, shaders, slots, want in cases:
        got = check(cpp, shaders, slots, out=lambda s: None)
        good_case = got == want
        if not good_case:
            bad += 1
        total += 1
        print("  %s %-42s exit=%d want=%d" % ("ok  " if good_case else "FAIL",
                                              name, got, want))
    for name, cpp, shaders, want in push_cases:
        got = check_push(cpp, shaders, out=lambda s: None)
        good_case = got == want
        if not good_case:
            bad += 1
        total += 1
        print("  %s %-42s exit=%d want=%d" % ("ok  " if good_case else "FAIL",
                                              name, got, want))
    print("self-test: %s (%d/%d)" % ("FAILED" if bad else "passed",
                                     total - bad, total))
    return 1 if bad else 0


def unit_files(path, depth=0, seen=None):
    """`path` plus every same-directory header it includes, in include order.

    The pass code is allowed to move into a header (present_aa_passes.h) without
    changing the contract this gate checks, so the scan has to follow the
    includes the compiler follows instead of hard-coding one file.
    """
    seen = seen if seen is not None else set()
    key = path.resolve()
    if key in seen or depth > 4:
        return []
    seen.add(key)
    try:
        text = path.read_text()
    except OSError:
        return []
    files = [path]
    for name in re.findall(r'^\s*#\s*include\s+"([^"]+)"', text, re.M):
        inc = path.parent / name
        if inc.is_file():
            files.extend(unit_files(inc, depth + 1, seen))
    return files


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return selftest()

    if not CPP.exists():
        print("missing %s" % CPP)
        return 2
    shaders = {}
    for shader in SLOTS.values():
        p = SHADER_DIR / shader
        if not p.exists():
            print("missing %s" % p)
            return 2
        shaders[shader] = p.read_text()
    files = unit_files(CPP)
    text = "\n".join(f.read_text() for f in files)
    print("aa_ubo: %d translation-unit file(s) scanned" % len(files))
    return 1 if check(text, shaders) | check_push(text, shaders) else 0


if __name__ == "__main__":
    sys.exit(main())

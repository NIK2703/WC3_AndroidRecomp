#!/usr/bin/env python3
"""Regenerate runtime/gfx/android/aa_shaders.h.

The header embeds five SPIR-V modules and the two SMAA reference lookup
tables.  The LUTs are the canonical 160x560 RGBA area texture and the 64x16
R search texture; they live next to the shaders as raw bytes so this script
is self-contained.  The first run extracts them from the existing header (the
tables were already verified against the upstream textures).

Run from the repository root:

    python3 tools/gen_aa_shaders.py

Requires glslangValidator on PATH.
"""

import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHADER_DIR = os.path.join(ROOT, "runtime", "gfx", "android", "shaders")
HEADER = os.path.join(ROOT, "runtime", "gfx", "android", "aa_shaders.h")
AREA_BIN = os.path.join(SHADER_DIR, "smaa_area_rgba.bin")
SEARCH_BIN = os.path.join(SHADER_DIR, "smaa_search_rgba.bin")

SHADERS = [
    ("aa_fullscreen_vert_spv", "aa_fullscreen.vert"),
    ("aa_fxaa_depth_frag_spv", "aa_fxaa_depth.frag"),
    ("aa_smaa_edges_frag_spv", "aa_smaa_edges.frag"),
    ("aa_smaa_weights_frag_spv", "aa_smaa_weights.frag"),
    ("aa_smaa_blend_frag_spv", "aa_smaa_blend.frag"),
    # The half-grid present pass (K-7) shares the full-screen vertex above.
    ("present_grid_frag_spv", "present_grid.frag"),
]

MACRO = {
    "aa_fullscreen_vert_spv": "AA_FULLSCREEN_VERT_SPV_SIZE",
    "aa_fxaa_depth_frag_spv": "AA_FXAA_DEPTH_FRAG_SPV_SIZE",
    "aa_smaa_edges_frag_spv": "AA_SMAA_EDGES_FRAG_SPV_SIZE",
    "aa_smaa_weights_frag_spv": "AA_SMAA_WEIGHTS_FRAG_SPV_SIZE",
    "aa_smaa_blend_frag_spv": "AA_SMAA_BLEND_FRAG_SPV_SIZE",
    "present_grid_frag_spv": "PRESENT_GRID_FRAG_SPV_SIZE",
}


def compile_shader(src, out):
    cmd = [
        "glslangValidator", "-V", "--target-env", "vulkan1.0",
        "-o", out, os.path.join(SHADER_DIR, src),
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise SystemExit("glslangValidator failed for %s" % src)
    with open(out, "rb") as f:
        return f.read()


def extract_array(header, name, typ):
    pattern = r"static const %s %s\[\] = \{(.*?)\};" % (typ, name)
    match = re.search(pattern, header, re.S)
    if not match:
        raise SystemExit("cannot find %s in existing header" % name)
    body = match.group(1)
    if typ == "uint32_t":
        return [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)u", body)]
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)u", body))


def words_to_bytes(words):
    return b"".join(struct.pack("<I", w) for w in words)


def emit_u32(name, data):
    words = list(struct.unpack("<%dI" % (len(data) // 4), data))
    lines = ["static const uint32_t %s[] = {" % name]
    for i in range(0, len(words), 8):
        chunk = words[i:i + 8]
        lines.append("    " + ", ".join("0x%08xu" % w for w in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def emit_u8(name, data):
    lines = ["static const uint8_t %s[] = {" % name]
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append("    " + ", ".join("0x%02xu" % b for b in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def main():
    if os.path.exists(HEADER):
        with open(HEADER, "r") as f:
            old = f.read()
    else:
        old = ""

    if not os.path.exists(AREA_BIN):
        area = extract_array(old, "aa_smaa_area_rgba", "uint8_t")
        with open(AREA_BIN, "wb") as f:
            f.write(area)
    if not os.path.exists(SEARCH_BIN):
        search = extract_array(old, "aa_smaa_search_rgba", "uint8_t")
        with open(SEARCH_BIN, "wb") as f:
            f.write(search)

    with open(AREA_BIN, "rb") as f:
        area = f.read()
    with open(SEARCH_BIN, "rb") as f:
        search = f.read()
    if len(area) != 160 * 560 * 4:
        raise SystemExit("area texture must be 160x560 RGBA")
    if len(search) != 64 * 16 * 4:
        raise SystemExit("search texture must be 64x16 RGBA")

    spv = {}
    for name, src in SHADERS:
        out = os.path.join(SHADER_DIR, src + ".spv")
        spv[name] = compile_shader(src, out)

    parts = [
        "/* AUTO-GENERATED from the SPIR-V files in runtime/gfx/android/shaders"
        " and the",
        " * reference SMAA AreaTex/SearchTex (see shaders/upstream). Do not edit. */",
        "#ifndef WC3_GFX_ANDROID_AA_SHADERS_H",
        "#define WC3_GFX_ANDROID_AA_SHADERS_H",
        "#include <stdint.h>",
        "",
    ]
    for name, _ in SHADERS:
        parts.append(emit_u32(name, spv[name]))
        parts.append("#define %s %d" % (MACRO[name], len(spv[name])))
        parts.append("")
    parts.append(emit_u8("aa_smaa_area_rgba", area))
    parts.append("#define AA_SMAA_AREA_RGBA_SIZE %d" % len(area))
    parts.append("")
    parts.append(emit_u8("aa_smaa_search_rgba", search))
    parts.append("#define AA_SMAA_SEARCH_RGBA_SIZE %d" % len(search))
    parts.append("")
    parts.append("#endif /* WC3_GFX_ANDROID_AA_SHADERS_H */")
    parts.append("")

    text = "\n".join(parts)
    with open(HEADER, "w") as f:
        f.write(text)

    for name, _ in SHADERS:
        print("%-28s %6d bytes" % (name, len(spv[name])))
    print("aa_smaa_area_rgba             %6d bytes" % len(area))
    print("aa_smaa_search_rgba           %6d bytes" % len(search))


if __name__ == "__main__":
    main()

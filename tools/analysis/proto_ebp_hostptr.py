#!/usr/bin/env python3
"""Prototype: host-pointer shadow for the guest ebp register.

Measures the A64 saving of replacing

    rd32((ebp + 0xFFFFFFF8u))          ->  rd32_h(h_ebp, -8)
    wr32((ebp + 0x00000008u), v)       ->  wr32_h(h_ebp, 8, v)

with one host pointer per function, refreshed after every assignment to ebp:

    uint8_t *h_ebp = (uint8_t *)guest_host_ptr(ebp);

This is a measurement prototype, not a product pass: it rewrites one hot
translation unit and reports the static A64 delta.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

HELPERS = r"""
/* ---- prototype host-pointer access helpers (measurement only) ---- */
static inline uint32_t rd8_h (const uint8_t *p, long off) { return *(const uint8_t  *)(p + off); }
static inline uint32_t rd16_h(const uint8_t *p, long off) { return *(const uint16_t *)(p + off); }
static inline uint32_t rd32_h(const uint8_t *p, long off) { return *(const uint32_t *)(p + off); }
static inline uint64_t rd64_h(const uint8_t *p, long off) { uint64_t v; __builtin_memcpy(&v, p + off, 8); return v; }
static inline float    rdss_h(const uint8_t *p, long off) { float v; __builtin_memcpy(&v, p + off, 4); return v; }
static inline double   rdsd_h(const uint8_t *p, long off) { double v; __builtin_memcpy(&v, p + off, 8); return v; }
static inline XMM      rdxm_h(const uint8_t *p, long off) { XMM v; __builtin_memcpy(&v, p + off, 16); return v; }
static inline void wr8_h (uint8_t *p, long off, uint32_t v) { *(uint8_t  *)(p + off) = (uint8_t)v; }
static inline void wr16_h(uint8_t *p, long off, uint32_t v) { *(uint16_t *)(p + off) = (uint16_t)v; }
static inline void wr32_h(uint8_t *p, long off, uint32_t v) { *(uint32_t *)(p + off) = v; }
static inline void wr64_h(uint8_t *p, long off, uint64_t v) { __builtin_memcpy(p + off, &v, 8); }
static inline void wrss_h(uint8_t *p, long off, float v) { __builtin_memcpy(p + off, &v, 4); }
static inline void wrsd_h(uint8_t *p, long off, double v) { __builtin_memcpy(p + off, &v, 8); }
static inline void wrxm_h(uint8_t *p, long off, XMM v) { __builtin_memcpy(p + off, &v, 16); }
"""

READS = {"rd8", "rd16", "rd32", "rd64", "rdss", "rdsd", "rdxm"}
WRITES = {"wr8", "wr16", "wr32", "wr64", "wrss", "wrsd", "wrxm"}

# (op)()((ebp)) or (op)()((ebp + 0x...u)) as the first argument
BASE = r"\(ebp(?:\s*\+\s*0x([0-9A-Fa-f]+)u?)?\)"


def signed32(v: int) -> int:
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v & 0x80000000 else v


def rewrite_function(body: str, bias: int = 0) -> tuple[str, int]:
    """Rewrite ebp-based accesses inside one function body.

    ``bias`` shifts the anchor so out-of-range negative offsets land inside
    the unsigned LDR immediate range: anchor = h_ebp - bias.
    """
    changed = 0

    # reads: op((ebp...))
    def read_sub(m: re.Match) -> str:
        nonlocal changed
        op = m.group(1)
        off = signed32(int(m.group(2), 16)) if m.group(2) else 0
        changed += 1
        return f"{op}_h(h_ebp, {off + bias})"

    body = re.sub(rf"\b({'|'.join(READS)})\s*\({BASE}\)", read_sub, body)

    # writes: op((ebp...), <rest>
    def write_sub(m: re.Match) -> str:
        nonlocal changed
        op = m.group(1)
        off = signed32(int(m.group(2), 16)) if m.group(2) else 0
        changed += 1
        return f"{op}_h(h_ebp, {off + bias}, "

    body = re.sub(rf"\b({'|'.join(WRITES)})\s*\({BASE}\s*,", write_sub, body)
    return body, changed


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--bias", type=int, default=4096)
    args = ap.parse_args(argv)

    text = args.src.read_text(encoding="utf-8")
    head, sep, rest = text.partition("#include \"guest_base_local.h\"")
    if not sep:
        raise SystemExit("no guest_base_local.h include; wrong input")
    text = head + sep + rest

    # Find top-level function definitions and process each body.
    out: list[str] = []
    pos = 0
    total = 0
    func_re = re.compile(r"^void (L_[0-9A-F]{8})\(CPU \*restrict c\)\s*$", re.M)
    for m in func_re.finditer(text):
        start = m.end()
        # skip to opening brace
        brace = text.find("{", start)
        if brace < 0:
            continue
        depth = 0
        i = brace
        while i < len(text):
            ch = text[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        body = text[brace + 1:i]
        new_body, n = rewrite_function(body, args.bias)
        if n == 0:
            continue
        total += n
        # h_ebp declaration after the local declarations (first line that
        # declares the guest registers), and refresh after ebp assignments.
        decl = re.search(r"^[ \t]*uint32_t [^\n]*=[^\n]*;\s*$", new_body, re.M)
        insert_at = decl.end() if decl else 0
        new_body = (new_body[:insert_at] +
                    f"\n    uint8_t *h_ebp = (uint8_t *)guest_host_ptr(ebp) - {args.bias};" +
                    new_body[insert_at:])
        # refresh after local ebp assignments (not c->ebp, not the declaration)
        lines = new_body.split("\n")
        out_lines = []
        for line in lines:
            out_lines.append(line)
            stripped = line.lstrip()
            if stripped.startswith("uint32_t "):
                continue
            if re.search(r"(?<!->)\bebp\s*=\s*[^=]", line) and "h_ebp" not in line:
                out_lines.append(
                    f"    h_ebp = (uint8_t *)guest_host_ptr(ebp) - {args.bias};")
        new_body = "\n".join(out_lines)
        out.append(text[pos:brace + 1])
        out.append(new_body)
        pos = i  # keep the closing brace in the remainder
    out.append(text[pos:])
    result = "".join(out)

    # helpers once, after the includes
    marker = "#include \"guest_base_local.h\""
    result = result.replace(marker, marker + "\n" + HELPERS, 1)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(result, encoding="utf-8")
    print(f"rewritten sites={total} -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

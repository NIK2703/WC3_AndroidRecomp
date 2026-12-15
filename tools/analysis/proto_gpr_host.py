#!/usr/bin/env python3
"""Measurement prototype: host-pointer shadow for non-ebp guest GPRs.

Rewrites direct constant-displacement accesses through eax/ebx/ecx/edx/esi/edi
to a host pointer, the same transform `ebp_host` already applies to ebp:

    x87_ld_f32((esi + 0x8b8))   -> g_x87_ld_f32(c, h_esi, 0x8b8)
    rd32((edx + 0x1c))          -> g_rd32(h_edx, 0x1c)

A register is transformed only when it has at least three direct accesses and
more accesses than assignments in that function.  The output is a measurement
TU for `measure_a64.py`, not a product pass; it does not change the runtime.
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

REGS = ("eax", "ebx", "ecx", "edx", "esi", "edi")
READS = ("rd8", "rd16", "rd32", "rd64", "rdss", "rdsd", "rdxm")
WRITES = ("wr8", "wr16", "wr32", "wr64", "wrss", "wrsd", "wrxm")
X87_READS = ("x87_ld_f32", "x87_ld_f64")
X87_WRITES = ("x87_st_f32", "x87_st_f64")
FUNC_RE = re.compile(
    r"^(?:static )?void (L_[0-9A-F]{8})\(CPU \*(?:restrict )?c\)[ \t]*\r?\n\{", re.M)

HELPERS = r"""
/* ---- proto_gpr_host measurement helpers ---- */
static inline uint32_t g_rd8 (const uint8_t *p, long o) { return *(const uint8_t  *)(p + o); }
static inline uint32_t g_rd16(const uint8_t *p, long o) { return *(const uint16_t *)(p + o); }
static inline uint32_t g_rd32(const uint8_t *p, long o) { return *(const uint32_t *)(p + o); }
static inline uint64_t g_rd64(const uint8_t *p, long o) { uint64_t v; __builtin_memcpy(&v, p + o, 8); return v; }
static inline float    g_rdss(const uint8_t *p, long o) { float v; __builtin_memcpy(&v, p + o, 4); return v; }
static inline double   g_rdsd(const uint8_t *p, long o) { double v; __builtin_memcpy(&v, p + o, 8); return v; }
static inline XMM      g_rdxm(const uint8_t *p, long o) { XMM v; __builtin_memcpy(&v, p + o, 16); return v; }
static inline void g_wr8 (uint8_t *p, long o, uint32_t v) { *(uint8_t  *)(p + o) = (uint8_t)v; }
static inline void g_wr16(uint8_t *p, long o, uint32_t v) { *(uint16_t *)(p + o) = (uint16_t)v; }
static inline void g_wr32(uint8_t *p, long o, uint32_t v) { *(uint32_t *)(p + o) = v; }
static inline void g_wr64(uint8_t *p, long o, uint64_t v) { __builtin_memcpy(p + o, &v, 8); }
static inline void g_wrss(uint8_t *p, long o, float v) { __builtin_memcpy(p + o, &v, 4); }
static inline void g_wrsd(uint8_t *p, long o, double v) { __builtin_memcpy(p + o, &v, 8); }
static inline void g_wrxm(uint8_t *p, long o, XMM v) { __builtin_memcpy(p + o, &v, 16); }
static inline x87_ext g_x87_ld_f32(CPU *c, const uint8_t *p, long o) {
    wc3_f32 f; __builtin_memcpy(&f.v, p + o, 4);
    x87_ext v = X87_F32_TO_EXTF80(c, f); x87_end(c); return v;
}
static inline x87_ext g_x87_ld_f64(CPU *c, const uint8_t *p, long o) {
    wc3_f64 f; __builtin_memcpy(&f.v, p + o, 8);
    x87_ext v = X87_F64_TO_EXTF80(c, f); x87_end(c); return v;
}
static inline void g_x87_st_f32(CPU *c, uint8_t *p, long o, x87_ext v) {
    wc3_f32 f = X87_EXTF80_TO_F32(c, v); __builtin_memcpy(p + o, &f.v, 4);
}
static inline void g_x87_st_f64(CPU *c, uint8_t *p, long o, x87_ext v) {
    wc3_f64 f = X87_EXTF80_TO_F64(c, v); __builtin_memcpy(p + o, &f.v, 8);
}
"""


def signed32(v: int) -> int:
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v & 0x80000000 else v


def base_re(reg: str) -> str:
    return rf"\({reg}(?:\s*\+\s*0x([0-9A-Fa-f]+)u?)?\)"


def count_sites(body: str) -> dict[str, int]:
    return {r: len(re.findall(base_re(r), body)) for r in REGS}


def count_assigns(body: str) -> dict[str, int]:
    return {r: len(re.findall(rf"(?<![-.>])\b{r}\s*=(?!=)", body)) for r in REGS}


def rewrite(body: str, regs: list[str]) -> tuple[str, int]:
    changed = 0
    for reg in regs:
        pat = base_re(reg)
        def read_sub(m: re.Match, op: str) -> str:
            nonlocal changed
            off = signed32(int(m.group(1), 16)) if m.group(1) else 0
            changed += 1
            return f"g_{op}(h_{reg}, {off})"
        for op in READS:
            body = re.sub(rf"\b{op}\s*\({pat}\)",
                          lambda m, op=op: read_sub(m, op), body)
        def x87_read_sub(m: re.Match, op: str) -> str:
            nonlocal changed
            off = signed32(int(m.group(1), 16)) if m.group(1) else 0
            changed += 1
            return f"g_{op}(c, h_{reg}, {off})"
        for op in X87_READS:
            body = re.sub(rf"\b{op}\s*\({pat}\)",
                          lambda m, op=op: x87_read_sub(m, op), body)
        def write_sub(m: re.Match, op: str) -> str:
            nonlocal changed
            off = signed32(int(m.group(1), 16)) if m.group(1) else 0
            changed += 1
            return f"g_{op}(h_{reg}, {off}, "
        for op in WRITES:
            body = re.sub(rf"\b{op}\s*\({pat}\s*,",
                          lambda m, op=op: write_sub(m, op), body)
        def x87_write_sub(m: re.Match, op: str) -> str:
            nonlocal changed
            off = signed32(int(m.group(1), 16)) if m.group(1) else 0
            changed += 1
            return f"g_{op}(c, h_{reg}, {off}, "
        for op in X87_WRITES:
            body = re.sub(rf"\b{op}\s*\(c\s*,\s*{pat}\s*,",
                          lambda m, op=op: x87_write_sub(m, op), body)
    return body, changed


def add_shadow(body: str, regs: list[str]) -> str:
    decl = re.search(r"^[ \t]*uint32_t [^\n]*;[ \t]*$", body, re.M)
    at = decl.end() if decl else 0
    decls = "".join(
        f"\n    uint8_t *h_{r} = (uint8_t *)guest_host_ptr({r});" for r in regs)
    body = body[:at] + decls + body[at:]
    out = []
    for line in body.split("\n"):
        out.append(line)
        if line.lstrip().startswith("uint32_t "):
            continue
        for r in regs:
            if re.search(rf"(?<![-.>])\b{r}\s*=(?!=)", line) and not re.search(
                    rf"\bh_{r}\b", line):
                out.append(f"    h_{r} = (uint8_t *)guest_host_ptr({r});")
    return "\n".join(out)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)

    text = args.src.read_text(encoding="utf-8")
    pieces = []
    pos = 0
    total_sites = 0
    funcs = 0
    log = []
    for m in FUNC_RE.finditer(text):
        brace = m.end() - 1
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
        sites = count_sites(body)
        assigns = count_assigns(body)
        regs = [r for r in REGS
                if sites[r] >= 3 and sites[r] > assigns[r]]
        if not regs:
            continue
        new_body, changed = rewrite(body, regs)
        new_body = add_shadow(new_body, regs)
        total_sites += changed
        funcs += 1
        log.append({"function": m.group(1), "regs": regs,
                    "sites": {r: sites[r] for r in regs},
                    "assigns": {r: assigns[r] for r in regs},
                    "changed": changed})
        pieces.append(text[pos:brace + 1])
        pieces.append(new_body)
        pos = i
    pieces.append(text[pos:])
    result = "".join(pieces)
    marker = '#include "guest_base_local.h"'
    if marker not in result:
        raise SystemExit("no guest_base_local.h include; wrong input")
    result = result.replace(marker, marker + "\n" + HELPERS, 1)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(result, encoding="utf-8")
    print(f"functions={funcs} sites={total_sites} -> {args.out}")
    if args.json:
        import json
        args.json.write_text(json.dumps(
            {"functions": funcs, "sites": total_sites, "log": log},
            indent=2), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

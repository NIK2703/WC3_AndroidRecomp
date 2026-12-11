#!/usr/bin/env python3
"""Prototype: page-anchored absolute guest memory accesses.

The lifted C spells a fixed guest address as ``rd32((GVA(0x6FD53938)))``.
The compiler materializes the 32-bit VA and indexes the guest base with it,
so nearby absolute accesses each pay an index computation.  Anchoring one
host pointer per 4 KiB page turns every in-page access into a single load or
store with an immediate offset:

    rd32((GVA(0x6FD53938)))  ->  rd32_h(_pg_6FD53000, 0x938)

Measurement prototype only.
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

READS = {"rd8", "rd16", "rd32", "rd64", "rdss", "rdsd", "rdxm"}
WRITES = {"wr8", "wr16", "wr32", "wr64", "wrss", "wrsd", "wrxm"}

HELPERS = r"""
/* ---- prototype page-anchored access helpers (measurement only) ---- */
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

ABS = r"\(GVA\(0x([0-9A-Fa-f]+)\)\)"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args(argv)

    text = args.src.read_text(encoding="utf-8")
    out: list[str] = []
    pos = 0
    total = 0
    func_re = re.compile(r"^void (L_[0-9A-F]{8})\(CPU \*restrict c\)\s*$", re.M)
    for m in func_re.finditer(text):
        brace = text.find("{", m.end())
        depth = 0
        i = brace
        while i < len(text):
            if text[i] == "{":
                depth += 1
            elif text[i] == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        body = text[brace + 1:i]
        pages: dict[int, str] = {}

        def read_sub(mm: re.Match) -> str:
            nonlocal total
            op, addr = mm.group(1), int(mm.group(2), 16)
            page, off = addr & ~0xFFF, addr & 0xFFF
            pages[page] = f"_pg_{page:08X}"
            total += 1
            return f"{op}_h({pages[page]}, {off})"

        body = re.sub(rf"\b({'|'.join(READS)})\({ABS}\)", read_sub, body)

        def write_sub(mm: re.Match) -> str:
            nonlocal total
            op, addr = mm.group(1), int(mm.group(2), 16)
            page, off = addr & ~0xFFF, addr & 0xFFF
            pages[page] = f"_pg_{page:08X}"
            total += 1
            return f"{op}_h({pages[page]}, {off}, "

        body = re.sub(rf"\b({'|'.join(WRITES)})\({ABS}\s*,", write_sub, body)
        if not pages:
            continue
        decl = re.search(r"^[ \t]*uint32_t [^\n]*=[^\n]*;\s*$", body, re.M)
        insert_at = decl.end() if decl else 0
        decls = "".join(
            f"\n    const uint8_t *{name} = (const uint8_t *)guest_host_ptr(0x{page:08X}u);"
            for page, name in pages.items())
        body = body[:insert_at] + decls + body[insert_at:]
        out.append(text[pos:brace + 1])
        out.append(body)
        pos = i
    out.append(text[pos:])
    result = "".join(out)
    marker = '#include "guest_base_local.h"'
    result = result.replace(marker, marker + "\n" + HELPERS, 1)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(result, encoding="utf-8")
    print(f"anchored sites={total} pages={len(set(re.findall(r'_pg_[0-9A-F]{8}', result)))}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

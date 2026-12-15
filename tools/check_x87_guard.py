#!/usr/bin/env python3
"""Static T0 guard for the exact SoftFloat x87 product path.

This is intentionally a source-shape check, not a proof of arithmetic.  It
catches the regressions that would silently reintroduce the native-double
shortcut: a removed SoftFloat include, a CPU.st field that is no longer an
80-bit value, a generated-C stack declared as double[8], or a lifter that stops
using the extF80/BCD helpers.
"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CPU = ROOT / "runtime" / "cpu"
X87 = CPU / "x87.h"
CPU_H = CPU / "cpu.h"
LIFTER_C = ROOT / "tools" / "lift" / "csrc" / "liftemit.c"
LIFTER_CORE = ROOT / "tools" / "lift" / "csrc" / "liftcore_part03.h"
LEGACY_BOOT = ROOT / "cmake" / "Wc3LegacyBoot.cmake"

FORBIDDEN = (
    "double   d;",
    "c->st[i].v.d",
    "c->st[i & 7].v.mm",
    "x87_reserved",
    "x87_from_bits",
    "x87_bits(",
)

REQUIRED_CPU = (
    "typedef extFloat80_t x87_ext;",
    "softfloat_state sf_state;",
    "_Static_assert(sizeof(x87_ext) == 16",
    "cpu_x87_init_thread",
    "&c->st[i & 7].signif",
    "static inline void mmx_touch(CPU *c)",
    "c->st[i & 7].signExp = 0xFFFFu;",
    "c->fpu_tag = 0x0000u;",
    "c->fpu_tag = 0xFFFFu;",
)

REQUIRED_X87 = (
    "x87_begin",
    "x87_end",
    "x87_ld_f32_ctx",
    "x87_ld_f64_ctx",
    "x87_ld_bcd",
    "x87_st_bcd",
    "x87_fprem1",
    "x87_fldcw",
    "x87_fnsave",
    "x87_frstor",
    "x87_fst_reg",
    "X87_EXTF80_ADD",
)

REQUIRED_LIFTER_C = (
    "x87_fldcw(c,",
    "x87_ld_bcd(c,",
    "x87_st_bcd(c,",
    "x87_fprem1",
    "VS_FST_REG(st,",
    "mmx_touch(c);",
)

REQUIRED_LIFTER_CORE = (
    "x87_ext st[8]",
)


def fail(message: str) -> int:
    print(f"x87_guard: {message}", file=sys.stderr)
    return 1


def scan_sources() -> list[str]:
    problems: list[str] = []
    for path in sorted((ROOT / "runtime").rglob("*")):
        if path.suffix not in (".c", ".h", ".cpp"):
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for token in FORBIDDEN:
            if token in text:
                problems.append(f"{path.relative_to(ROOT)} contains {token}")
    return problems


def require(path: Path, needles: tuple[str, ...]) -> list[str]:
    if not path.is_file():
        return [f"missing {path.relative_to(ROOT)}"]
    text = path.read_text(encoding="utf-8", errors="replace")
    return [f"{path.relative_to(ROOT)} missing {needle}"
            for needle in needles if needle not in text]


def main() -> int:
    problems = scan_sources()
    problems += require(CPU_H, REQUIRED_CPU)
    problems += require(X87, REQUIRED_X87)
    problems += require(LIFTER_C, REQUIRED_LIFTER_C)
    problems += require(LIFTER_CORE, REQUIRED_LIFTER_CORE)
    problems += require(LEGACY_BOOT, ("add_library(wc3_softfloat STATIC",
                                      "target_compile_definitions(wc3_softfloat"))

    if X87.is_file():
        text = X87.read_text(encoding="utf-8", errors="replace")
        if "softfloat_state.h" not in text:
            problems.append("x87.h does not include softfloat_state.h")

    if (ROOT / "cmake" / "CheckNoSoftFloat.cmake").exists():
        problems.append("the no-SoftFloat post-link gate still exists")

    if problems:
        for problem in problems:
            print(f"x87_guard: {problem}", file=sys.stderr)
        return 1
    print("x87_guard: exact SoftFloat extF80 x87 path")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

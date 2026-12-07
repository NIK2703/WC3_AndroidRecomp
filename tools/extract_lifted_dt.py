#!/usr/bin/env python3
"""Extract the lifted direct-touch decision corpus into one test fixture.

The full transitive closure of the native direct-touch path reaches most of
the game image.  That is not a useful test boundary: it would execute code
unrelated to the decision and make a new corpus function look like a failure.
This extractor therefore uses an explicit, curated set of functions.  Every
literal ``dispatch``/``dispatch_jmp`` target in those bodies must be either in
the curated set or in the stub table below.  A new target fails extraction
instead of silently returning zero at run time.

Generated files:

    build/host/dt_lifted_fixture.c
    build/host/dt_lifted_fixture.h

Run with ``--check`` to verify that the checked-in sources still produce the
same fixture; the normal mode writes the fixture when it differs.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CORPUS = ROOT / "build" / "corpus-full" / "game"
SOURCES = (CORPUS / "closed.c", CORPUS / "seed.c")
OUT_DIR = ROOT / "build" / "host"
OUT_C = OUT_DIR / "dt_lifted_fixture.c"
OUT_H = OUT_DIR / "dt_lifted_fixture.h"

# Curated lifted bodies.  Grouping is documentation, not control flow.
GROUPS = {
    "target oracle": (
        0x6F69DF70, 0x6F69DFA4, 0x6F69DFB9, 0x6F69DFED, 0x6F69DFFA,
        0x6F69E00B, 0x6F69E02C, 0x6F69E035,
    ),
    "old descriptor oracle": (
        0x6F69E040, 0x6F69E074, 0x6F69E089, 0x6F69E0BD, 0x6F69E0CA,
        0x6F69E0DB, 0x6F69E0FC, 0x6F69E105,
    ),
    "selection query": (
        0x6F293F10, 0x6F293F7E, 0x6F293F80,
        0x6F293FB0, 0x6F29401E, 0x6F294020,
    ),
    "cargo hold entry": (
        0x6F49EF50, 0x6F49EF83, 0x6F49EFBA, 0x6F49EFF3, 0x6F49F02A,
        0x6F43B760,
    ),
    "cargo hold validator": (
        0x6F4965D0, 0x6F496674, 0x6F49667A, 0x6F4966A9, 0x6F4966BD,
        0x6F4966E1, 0x6F49670C, 0x6F49679C, 0x6F4968E0,
        0x6F4968D5, 0x6F4968D7, 0x6F4969BF, 0x6F4969EB, 0x6F496A15,
        0x6F496A3E, 0x6F496A4C, 0x6F496AAB, 0x6F496AAE, 0x6F496AB0,
        0x6F496ADC, 0x6F496B00, 0x6F496B4B, 0x6F496B4F,
    ),
    "cargo slot helper": (
        0x6F496B80, 0x6F496BA7, 0x6F496BAF, 0x6F496C12, 0x6F496C51,
        0x6F496C57, 0x6F496C59, 0x6F496C95, 0x6F496C98, 0x6F496CCB,
        0x6F496CF0,
        0x6F496D0E, 0x6F496D1E, 0x6F496D36, 0x6F496D38, 0x6F496D50,
        0x6F496D77, 0x6F496D7F, 0x6F496DA0, 0x6F496DDE, 0x6F496DE3,
        0x6F496DE5, 0x6F496E1E, 0x6F496E4B, 0x6F496E5B, 0x6F496E73,
    ),
    # Real CAbilityReplenish target-side validator.  Ability metadata slots
    # are supplied by recording stubs; the branch that accepts or refuses the
    # unit-target smart order is native lifted code.
    "replenish validator": (
        0x6F6261F0,
        0x6F3FE3F0, 0x6F3FE570, 0x6F3FE58D,
        0x6F3FE597, 0x6F3FE5C8, 0x6F3FE620, 0x6F3FE62C, 0x6F3FE66D,
        0x6F3FE69C, 0x6F3FE6A0, 0x6F3FE6B5, 0x6F3FE6B7,
        0x6F41DBD0, 0x6F41DBFB,
        0x6F3FCDA0, 0x6F3FCDD6, 0x6F3FCDEE, 0x6F3FCE0A,
    ),
    # Native ability +0x308 getters.  These are leaf functions that return
    # the order id the ability uses; the inventory test pins the exact ids.
    "target order getters": (
        0x6F5A69C0, 0x6F5A69A0, 0x6F5A69B0,
        0x6F6435A0, 0x6F4C3100, 0x6F4C3110,
        0x6F51DF60, 0x6F51DF70, 0x6F51DF80,
        0x6F6435F0, 0x6F4E4070, 0x6F4E40D0,
        0x6F4E4150, 0x6F5A6B80, 0x6F643610,
    ),
    # Cargo +0x308 kind probes: 0 is unit cargo, 1 is corpse/enemy cargo.
    "cargo kind getters": (
        0x6F4DC1C0, 0x6F63E3A0, 0x6F5EA010,
    ),
}
LIFTED = tuple(sorted({addr for addrs in GROUPS.values() for addr in addrs}))

# Literal call targets that are intentionally replaced by recording stubs.
# The stub implementation and arities live in tests/dt_lifted_stubs.c.
STUBS = {
    0x6F061320: "ability-list iterator",
    0x6F3760D0: "selection unlock",
    0x6F3774E0: "selection lock",
    0x6F055CC0: "owner resolver",
    0x6F05B580: "result predicate",
    0x6F1D73B0: "source prep",
    0x6F1F1040: "source holder",
    0x6F1EA970: "owner/result helper",
    0x6F05B440: "capacity owner gate",
    0x6F498460: "target helper",
    0x6F498520: "target helper",
    0x6F498570: "capacity source helper",
    0x6F498790: "flags helper",
    0x6F66F030: "loadable check",
    0x6F68BFA0: "unit-target owner check",
    # Tail-call epilogue shared by the Replenish wrapper's accept path.  The
    # wrapper jumps here with its own frame still on the guest stack; the stub
    # must pop that frame and return, not consume a return address as a call.
    0x6F62622F: "replenish wrapper accept epilogue",
}

CALL_RE = re.compile(
    r"\bdispatch(?:_jmp)?\(c,\s*(0x[0-9A-Fa-f]+)u?\)")
JMP_RE = re.compile(r"\bdispatch_jmp\(c,\s*(0x[0-9A-Fa-f]+)u?\)")
INDIRECT_RE = re.compile(r"\bdispatch\(c,\s*_ct\)")
# The lifted emitter wraps a simple equality in an extra pair of parentheses.
# Clang diagnoses that as -Wparentheses-equality; strip it in the fixture only.
_EQUALITY_PARENS_RE = re.compile(
    r"if \(\((_fr_[0-9A-Fa-f]+ == 0u)\)\)")


class ExtractError(RuntimeError):
    pass


def _skip_literal(text: str, i: int) -> int:
    """Return the index after a C string/char literal starting at i."""
    quote = text[i]
    i += 1
    while i < len(text):
        if text[i] == "\\":
            i += 2
        elif text[i] == quote:
            return i + 1
        else:
            i += 1
    raise ExtractError("unterminated literal")


def _skip_comment(text: str, i: int) -> int | None:
    if text.startswith("//", i):
        end = text.find("\n", i)
        return len(text) if end < 0 else end
    if text.startswith("/*", i):
        end = text.find("*/", i + 2)
        if end < 0:
            raise ExtractError("unterminated block comment")
        return end + 2
    return None


def _function_body(text: str, start: int) -> str:
    """Extract one function from its signature through its closing brace."""
    i = text.find("{", start)
    if i < 0:
        raise ExtractError("function has no opening brace")
    depth = 0
    while i < len(text):
        skipped = _skip_comment(text, i)
        if skipped is not None:
            i = skipped
            continue
        ch = text[i]
        if ch in ("'", '"'):
            i = _skip_literal(text, i)
            continue
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    raise ExtractError("function has no closing brace")


def _load_corpus() -> dict[int, tuple[str, str]]:
    found: dict[int, tuple[str, str]] = {}
    for path in SOURCES:
        if not path.is_file():
            raise ExtractError(f"missing corpus source: {path}")
        text = path.read_text(encoding="utf-8", errors="replace")
        for match in re.finditer(
                r"^void (L_([0-9A-Fa-f]{8}))\(CPU \*restrict c\)\n",
                text, re.MULTILINE):
            addr = int(match.group(2), 16)
            if addr in found:
                raise ExtractError(
                    f"duplicate definition L_{addr:08X} in "
                    f"{found[addr][0]} and {path.name}")
            found[addr] = (path.name, _function_body(text, match.start()))
    return found


def _render(functions: dict[int, tuple[str, str]]) -> tuple[str, str]:
    header = """\
/* AUTO-GENERATED by tools/extract_lifted_dt.py; do not edit. */
#ifndef WC3_DT_LIFTED_FIXTURE_H
#define WC3_DT_LIFTED_FIXTURE_H

#include "cpu.h"

typedef void (*DtLiftedFn)(CPU *);

/* Resolve one curated lifted guest VA, or NULL when it is not in the set. */
DtLiftedFn dt_lifted_find(uint32_t va);

#endif
"""
    parts = [
        "/* AUTO-GENERATED by tools/extract_lifted_dt.py; do not edit. */\n",
        '#include "dt_lifted_fixture.h"\n\n',
    ]
    for addr in LIFTED:
        source, body = functions[addr]
        body = _EQUALITY_PARENS_RE.sub(r"if (\1)", body)
        parts.append(f"/* {source} */\n{body}\n\n")
    parts.append("typedef struct {\n"
                 "    uint32_t va;\n"
                 "    DtLiftedFn fn;\n"
                 "} DtLiftedEntry;\n\n"
                 "static const DtLiftedEntry kDtLiftedEntries[] = {\n")
    for addr in LIFTED:
        parts.append(f"    {{ 0x{addr:08X}u, L_{addr:08X} }},\n")
    parts.append("};\n\n"
                 "DtLiftedFn dt_lifted_find(uint32_t va)\n"
                 "{\n"
                 "    for (size_t i = 0; i < sizeof(kDtLiftedEntries) /\n"
                 "                            sizeof(kDtLiftedEntries[0]); i++) {\n"
                 "        if (kDtLiftedEntries[i].va == va)\n"
                 "            return kDtLiftedEntries[i].fn;\n"
                 "    }\n"
                 "    return NULL;\n"
                 "}\n")
    return header, "".join(parts)


def build_fixture() -> tuple[str, str]:
    functions = _load_corpus()
    missing = [addr for addr in LIFTED if addr not in functions]
    if missing:
        raise ExtractError("missing lifted functions: " +
                           ", ".join(f"0x{a:08X}" for a in missing))

    unknown: list[str] = []
    unknown_jmp: list[str] = []
    for addr in LIFTED:
        source, body = functions[addr]
        for match in JMP_RE.finditer(body):
            target = int(match.group(1), 16)
            if target not in functions:
                unknown_jmp.append(
                    f"L_{addr:08X} ({source}) -> 0x{target:08X}")
        for match in CALL_RE.finditer(body):
            target = int(match.group(1), 16)
            if target not in functions and target not in STUBS:
                unknown.append(
                    f"L_{addr:08X} ({source}) -> 0x{target:08X}")
    if unknown_jmp:
        raise ExtractError(
            "dispatch_jmp target is not a lifted body:\n  " +
            "\n  ".join(unknown_jmp))
    if unknown:
        raise ExtractError(
            "literal dispatch target is neither lifted nor stubbed:\n  " +
            "\n  ".join(unknown))

    indirect = [f"L_{addr:08X}" for addr in LIFTED
                if INDIRECT_RE.search(functions[addr][1])]
    if indirect:
        print("indirect vtable dispatch in: " + ", ".join(indirect),
              file=sys.stderr)

    return _render(functions)


def _write_if_changed(path: Path, text: str) -> bool:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return False
    path.write_text(text, encoding="utf-8")
    return True


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true",
                        help="fail if the generated fixture is stale")
    args = parser.parse_args(argv)

    try:
        header, source = build_fixture()
    except ExtractError as exc:
        print(f"extract_lifted_dt: {exc}", file=sys.stderr)
        return 1

    if args.check:
        stale = []
        for path, text in ((OUT_C, source), (OUT_H, header)):
            if not path.is_file() or path.read_text(encoding="utf-8") != text:
                stale.append(str(path.relative_to(ROOT)))
        if stale:
            print("extract_lifted_dt: stale fixture: " + ", ".join(stale),
                  file=sys.stderr)
            return 1
        print(f"extract_lifted_dt: {len(LIFTED)} functions, fixture current")
        return 0

    changed = []
    if _write_if_changed(OUT_C, source):
        changed.append(str(OUT_C.relative_to(ROOT)))
    if _write_if_changed(OUT_H, header):
        changed.append(str(OUT_H.relative_to(ROOT)))
    print(f"extract_lifted_dt: {len(LIFTED)} functions, "
          f"{'wrote ' + ', '.join(changed) if changed else 'up to date'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

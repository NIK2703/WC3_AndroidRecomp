#!/usr/bin/env python3
"""Measure the static A64 effect of function-scope GPR locals (prototype).

The product C-lift keeps every guest GPR in the `CPU` struct.  Each read is a
load from `c`, each write is a store to `c`, and clang must reload them after
every opaque guest call.  The pipeline already does this for `esp` and XMM
(`esp_local`, `xmm_local`); this script prototypes the same idea for the seven
general-purpose registers.

Transform (prototype, not a shipped pass):

  * every function body gets `uint32_t eax = c->eax, ...;` for the registers it
    touches, and every `c->eax` becomes `eax`;
  * at a guest-call boundary (`WC3_DIRECT_CALL*`, `WC3_DIRECT_TAIL*`,
    `dispatch`, `dispatch_jmp`) the dirty locals are stored back to `c` and the
    used locals are reloaded afterwards;
  * before every `return` and at the end of the function the dirty locals are
    stored back.

This is the conservative version of the idea: no liveness analysis, all dirty
registers are flushed and all used registers reloaded at every call.  The
measured delta is therefore a lower bound for a pass that keeps the same model
with real liveness, and an upper bound for nothing else.  It is report-only:
the transformed TU is compiled for instruction counts, not shipped or run.

Usage::

    python tools/analysis/gpr_local_prototype.py
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import line_attribution as la  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CORPUS = ROOT / "build/android_app/release/cmake/patch-overlay"
DEFAULT_FUNCTIONS = ROOT / "reports/generated/inflation_hot_2026-12-11.json"
OUT_JSON = ROOT / "reports/generated/gpr_local_prototype_2026-12-11.json"

REGS = ["eax", "ebx", "ecx", "edx", "esi", "edi", "ebp"]
BOUNDARY = re.compile(r"\b(?:WC3_DIRECT_(?:CALL|TAIL)[A-Z_]*|dispatch(?:_jmp)?)\s*\(")
USE = re.compile(r"\bc->(%s)\b" % "|".join(REGS))
RETURN = re.compile(r"\breturn\s*;")


def transform_tu(lines: list[str]) -> tuple[list[str], dict[str, dict]]:
    """Transform every function definition in place, preserving line order."""
    out: list[str] = []
    stats: dict[str, dict] = {}
    i = 0
    n = len(lines)
    while i < n:
        m = la.DEF_LINE.match(lines[i])
        # Definitions are the signature line alone, followed by '{'.  The
        # prologue also carries thousands of prototypes (`...;`), which are
        # left untouched.
        if not (m and i + 1 < n and lines[i + 1].strip() == "{"):
            out.append(lines[i])
            i += 1
            continue
        block = [lines[i], lines[i + 1]]
        i += 2
        while i < n and lines[i].rstrip() != "}":
            block.append(lines[i])
            i += 1
        if i < n:
            block.append(lines[i])
            i += 1
        new, st = transform_block(block)
        out.extend(new)
        stats[m.group(1)] = st
    return out, stats


def transform_block(block: list[str]) -> tuple[list[str], dict]:
    """Return the transformed block and a small stats dict."""
    code = "\n".join(re.sub(r"/\*.*?\*/", "", line) for line in block)
    used = [r for r in REGS if re.search(r"\bc->%s\b" % r, code)]
    assigned = [r for r in REGS
                if re.search(r"\bc->%s\s*(?:\+\+|--|(?:<<|>>|[-+*/%%&|^])?=(?!=))" % r, code)]
    stats = {"used": used, "assigned": assigned}
    if not used:
        return block, stats

    flush = " ".join(f"c->{r} = {r};" for r in assigned)
    reload = " ".join(f"{r} = c->{r};" for r in used)

    body = block[2:-1]  # without signature, '{' and final brace
    out_body: list[str] = []
    for line in body:
        # Replace every c->reg occurrence in this function.
        for r in used:
            line = re.sub(r"\bc->%s\b" % r, r, line)
        if BOUNDARY.search(line):
            # Insert flush before each boundary and reload after its
            # terminating semicolon.  Process right-to-left so indices stay
            # valid.
            matches = list(BOUNDARY.finditer(line))
            for m in reversed(matches):
                # find matching ')' of the call
                depth = 0
                end = None
                for j in range(m.end() - 1, len(line)):
                    ch = line[j]
                    if ch == "(":
                        depth += 1
                    elif ch == ")":
                        depth -= 1
                        if depth == 0:
                            end = j
                            break
                if end is None:
                    continue
                semi = line.find(";", end)
                if semi < 0:
                    continue
                # reload after the statement
                if reload:
                    line = line[:semi + 1] + " " + reload + line[semi + 1:]
                # flush before the call
                if flush:
                    line = line[:m.start()] + flush + " " + line[m.start():]
        elif flush:
            line = RETURN.sub(flush + " return;", line)
        out_body.append(line)

    decl = "    uint32_t " + ", ".join(f"{r} = c->{r}" for r in used) + ";"
    out = [block[0], block[1], decl, *out_body]
    if flush:
        out.append("    " + flush)
    out.append(block[-1])
    return out, stats


def count(so: Path) -> dict[str, int]:
    return {name: len(insns) for name, insns in la.disassemble(so).items()}


def x86_count(text: list[str]) -> int:
    """Unique guest instructions: split C statements repeat the same VA."""
    seen = set()
    for line in text:
        m = la.COMMENT.search(line)
        if m:
            seen.add(m.group(1))
    return len(seen)


def build(tmp: Path, lines: list[str]) -> Path:
    tmp.mkdir(parents=True, exist_ok=True)
    src = tmp / "hot.c"
    src.write_text("\n".join(lines) + "\n", encoding="utf-8")
    obj = la.compile_tu(tmp, src)
    return la.link_so(tmp, obj)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", type=Path, default=DEFAULT_CORPUS)
    ap.add_argument("--functions", type=Path, default=DEFAULT_FUNCTIONS)
    ap.add_argument("--work", type=Path, default=ROOT / "build/tmp_gpr_proto")
    ap.add_argument("--json", type=Path, default=OUT_JSON)
    ap.add_argument("--limit", type=int, default=0)
    args = ap.parse_args(argv)

    doc = json.loads(args.functions.read_text(encoding="utf-8"))
    requests = doc["hot"] if isinstance(doc, dict) and "hot" in doc else doc
    if args.limit:
        requests = requests[:args.limit]
    weights = {r["function"]: r.get("self", 0.0) for r in requests}

    lines, meta, missing = la.extract(args.corpus, [dict(r) for r in requests],
                                      args.limit or len(requests))
    gpr_lines, stats = transform_tu(lines)
    base_lines = list(lines)

    base_so = build(args.work / "base", base_lines)
    gpr_so = build(args.work / "gpr", gpr_lines)
    base = count(base_so)
    gpr = count(gpr_so)

    rows = []
    total_base = total_gpr = 0
    weighted_base = weighted_gpr = 0.0
    weight_sum = sum(weights.values())
    for name in base:
        if name not in gpr:
            continue
        b, g = base[name], gpr[name]
        total_base += b
        total_gpr += g
        w = weights.get(name, 0.0)
        weighted_base += w * b
        weighted_gpr += w * g
        rows.append({"function": name, "module": meta[name].get("module"),
                     "x86": x86_count(meta[name]["text"]),
                     "base_a64": b, "gpr_a64": g, "saved": b - g,
                     "saved_percent": 100.0 * (b - g) / max(b, 1),
                     "self": w})
    rows.sort(key=lambda r: -r["saved"])

    report = {
        "schema": 1,
        "tool": "gpr_local_prototype",
        "report_only": True,
        "transform": "function-scope GPR locals, flush/reload at guest-call "
                     "boundaries and returns; no liveness analysis",
        "corpus": str(args.corpus.relative_to(ROOT)),
        "functions": len(rows),
        "missing": missing,
        "total": {
            "base_a64": total_base,
            "gpr_a64": total_gpr,
            "saved": total_base - total_gpr,
            "saved_percent": 100.0 * (total_base - total_gpr) / max(total_base, 1),
            "weighted_saved_percent": 100.0 * (weighted_base - weighted_gpr)
                                      / max(weighted_base, 1e-9),
            "weight_sum_percent": weight_sum,
        },
        "per_function": rows,
    }
    args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    t = report["total"]
    print(f"functions: {len(rows)}  base A64: {t['base_a64']}  "
          f"gpr A64: {t['gpr_a64']}  saved: {t['saved']} "
          f"({t['saved_percent']:.2f}%)  weighted: {t['weighted_saved_percent']:.2f}%")
    print(f"{'function':12s} {'x86':>4s} {'base':>5s} {'gpr':>5s} {'saved':>6s} {'%':>6s} {'self':>5s}")
    for r in rows[:15]:
        print(f"{r['function']:12s} {r['x86']:4d} {r['base_a64']:5d} "
              f"{r['gpr_a64']:5d} {r['saved']:6d} {r['saved_percent']:5.1f}% "
              f"{r['self']:5.2f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Per-line A64 dump for selected hot lifted functions.

Reuses the line_attribution machinery (extract -> disassemble -> symbolize)
to answer "which generated C line of this hot function costs how many A64
instructions", with the original x86 text kept in the comment.

The TU metadata is recomputed from the same patched corpus the measured .so
was built from, so the symbolizer line numbers line up; no recompilation
happens here.

Usage::

    python tools/analysis/hot_lines.py \
        --so build/tmp_patched_hot/hot.so \
        --functions L_6F1417F0,L_6F1419D4,L_6F1BBEE0
"""
from __future__ import annotations

import argparse
import json
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import line_attribution as la  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]

# Line-text markers used to name the cause of the A64 cost.
CAUSES = [
    ("call/tail", ("WC3_DIRECT_CALL", "WC3_DIRECT_TAIL", "dispatch(")),
    ("clean/drain", ("WC3_CLEAN", "wc3_guest_drain", "wc3_clean_")),
    ("cpu-gpr", ("c->eax", "c->ebx", "c->ecx", "c->edx",
                 "c->esi", "c->edi", "c->ebp")),
    ("cpu-esp", ("c->esp",)),
    ("cpu-xmm", ("c->xmm[",)),
    ("guest-mem", ("rd32(", "wr32(", "rd8(", "wr8(", "rd16(", "wr16(",
                   "rd64(", "wr64(", "memcpy")),
    ("flags", ("flags_", "sse_compare", "do_sahf", "eflags_", "sbb32(",
               "adc32(")),
    ("x87", ("x87_", "VS_", "rdf32", "rdf64", "wr80", "fst", "fpop",
             "mm_get", "mmx_")),
    ("stack", ("push32", "pop32", "STACK_BASE", "WC3_POP_ESP")),
    ("locals", ("_wc3_xmm_local", "uint32_t esp = c->esp")),
]


def causes(text: str) -> list[str]:
    hit = [name for name, needles in CAUSES
           if any(n in text for n in needles)]
    return hit or ["plain"]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--so", type=Path, default=ROOT / "build/tmp_patched_hot/hot.so")
    ap.add_argument("--corpus", type=Path,
                    default=ROOT / "build/android_app/release/cmake/patch-overlay")
    ap.add_argument("--hot", type=Path,
                    default=ROOT / "reports/generated/inflation_hot_2026-12-11.json")
    ap.add_argument("--functions", default="")
    ap.add_argument("--top", type=int, default=12)
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)

    requests = json.loads(args.hot.read_text(encoding="utf-8"))["hot"]
    if args.functions:
        wanted = {f.strip() for f in args.functions.split(",") if f.strip()}
        requests = [r for r in requests if r["function"] in wanted]
    lines, meta, missing = la.extract(args.corpus, [dict(r) for r in requests],
                                      len(requests))
    if missing:
        print("missing:", missing)
    functions = la.disassemble(args.so)
    names = [n for n in functions if n in meta]
    addresses = [a for n in names for a, _m, _o in functions[n]]
    locations = la.symbolize(args.so, addresses)

    record: dict[str, dict] = {}
    for name in names:
        m = meta[name]
        per_line: Counter = Counter()
        for addr, _mn, _ops in functions[name]:
            off = la.guest_offset(m, locations.get(addr, []))
            per_line[-1 if off is None else off] += 1
        rows = []
        total = len(functions[name])
        for off, n in per_line.most_common():
            if off < 0:
                rows.append({"line": "(frame/entry)", "a64": n,
                             "causes": ["frame"], "x86": ""})
                continue
            text = m["text"][off].strip()
            rows.append({"line": text, "a64": n, "causes": causes(text),
                         "x86": ""})
        by_cause: Counter = Counter()
        for off, n in per_line.items():
            if off < 0:
                by_cause["frame"] += n
                continue
            for c in causes(m["text"][off]):
                by_cause[c] += n
        entry = {"a64": total, "lines": rows[:args.top],
                 "by_cause": dict(by_cause)}
        record[name] = entry
        print(f"\n=== {name}  A64 {total}")
        print(f"    x86 {sum(1 for t in m['text'] if la.COMMENT.search(t))}")
        for r in rows[:args.top]:
            print(f"  {r['a64']:4d}  [{'/'.join(r['causes'])}]  "
                  f"{r['line'][:110]}")
        top_causes = sorted(by_cause.items(), key=lambda kv: -kv[1])[:8]
        print("    causes:", ", ".join(f"{k}={v}" for k, v in top_causes))

    if args.json:
        args.json.write_text(json.dumps(record, indent=1) + "\n",
                             encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

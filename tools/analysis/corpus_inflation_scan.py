#!/usr/bin/env python3
"""Scan the product patch overlay for inflation patterns on the dynamic path.

The A64 census answers "what are the instructions"; this tool answers "where do
the expensive boundaries and state traffic sit in the C that produced them".
It walks every function in the generated overlay, counts the boundary and
state-movement templates the C lifter emits, joins the hot-set self-time
weights and the compiled function sizes, and writes a machine-readable report.

Usage:
    python tools/analysis/corpus_inflation_scan.py \
        --corpus build/android_app/debug/cmake/patch-overlay \
        --so build/android_app/debug/cmake/libwc3gameactivity.so \
        --hot reports/generated/inflation_hot_2026-12-11.json \
        --json reports/generated/corpus_inflation_scan_2026-12-11.json
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_NDK = Path(r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin")

# Match definitions only: the generated style puts the opening brace on the next
# line, while forward declarations end with `);`.  Matching declarations here
# would attribute the next definition's body to the declared name.
FUNC_RE = re.compile(
    r"^(?:static )?void (L_[0-9A-F]{8})\(CPU \*[^)]*\)[ \t]*\r?\n\{", re.M)
PATTERNS = {
    "tail": r"WC3_DIRECT_TAIL",
    "tail_bare": r"WC3_DIRECT_TAIL_BARE",
    "direct_call": r"WC3_DIRECT_CALL",
    "clean_call": r"WC3_CLEAN_CALL",
    "push_ret": r"push32\(c, 0x",
    "push_reg": r"\{ esp -= 4u;",
    "flags_sub_full": r"flags_sub\(c,",
    "flags_sub_mask": r"flags_sub_mask\(",
    "flags_add": r"flags_add\(",
    "flags_logic": r"flags_logicz\(",
    "xmm_flush": r"c->xmm\[",
    "gva": r"GVA\(0x",
    "ebp_h": r"_h\(h_ebp",
    "stack_base": r"STACK_BASE\(c\) \+ esp",
    "x87_fpsr": r"WC3_X87_FPSR_BEGIN",
    "x87_load": r"VS_LOAD\(",
    "x87_push": r"VS_PUSH\(",
    "x87_pop": r"VS_POP\(",
    "x87_fxch": r"VS_FXCH\(",
    "x87_st": r"x87_st_(?:f32|f64)\(",
    "x87_ld": r"x87_ld_(?:f32|f64)\(",
    "x87_arith": r"x87_(?:add|sub|mul|div)_fpsr\(",
    "x87_decl": r"x87_ext st\[8\]",
    "return": r"return;",
    "label": r"^L_[0-9A-F]{8}:",
}
COMPILED = {k: re.compile(v, re.M) for k, v in PATTERNS.items()}


def nm_sizes(so: Path, ndk: Path) -> dict[str, int]:
    nm = str(ndk / "llvm-nm.exe")
    out = subprocess.run([nm, "-S", "--defined-only", "--format=posix", str(so)],
                         capture_output=True, text=True, errors="replace")
    if out.returncode != 0:
        raise SystemExit(f"nm failed: {out.stderr}")
    sizes: dict[str, int] = {}
    for line in out.stdout.splitlines():
        parts = line.split()
        if len(parts) < 4 or parts[1] not in ("T", "t"):
            continue
        try:
            sizes[parts[0]] = int(parts[3], 16) // 4  # A64 instructions
        except ValueError:
            continue
    return sizes


def scan(corpus: Path, sizes: dict[str, int]) -> dict:
    funcs: dict[str, dict] = {}
    files = 0
    for path in sorted(corpus.glob("*/*.c")):
        files += 1
        text = path.read_text(encoding="utf-8", errors="replace")
        starts = list(FUNC_RE.finditer(text))
        for i, m in enumerate(starts):
            name = m.group(1)
            brace = m.end() - 1  # FUNC_RE ends at the opening brace
            if text[brace] != "{":
                continue
            # Generated functions close with a column-0 brace; nested braces are
            # indented.  This is much cheaper than a full brace walk over 600 MB.
            close = text.find("\n}\n", brace)
            if close < 0:
                close = text.find("\n}", brace)
            if close < 0:
                continue
            body = text[brace:close + 2]
            counts = {k: len(rx.findall(body)) for k, rx in COMPILED.items()}
            entry = funcs.setdefault(name, {
                "function": name,
                "module": path.parent.name,
                "file": path.name,
                "a64": sizes.get(name, 0),
            })
            for k, v in counts.items():
                entry[k] = entry.get(k, 0) + v
    return {"files": files, "functions": list(funcs.values())}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", type=Path, required=True)
    ap.add_argument("--so", type=Path, required=True)
    ap.add_argument("--hot", type=Path, required=True)
    ap.add_argument("--ndk", type=Path, default=DEFAULT_NDK)
    ap.add_argument("--json", type=Path)
    ap.add_argument("--csv", type=Path)
    ap.add_argument("--top", type=int, default=30)
    args = ap.parse_args(argv)

    sizes = nm_sizes(args.so, args.ndk)
    scan_doc = scan(args.corpus, sizes)
    funcs = scan_doc["functions"]
    hot_doc = json.loads(args.hot.read_text(encoding="utf-8"))
    hot = {f["function"]: f for f in hot_doc["hot"]}

    totals = {k: sum(f.get(k, 0) for f in funcs) for k in PATTERNS}
    totals["functions"] = len(funcs)
    totals["a64"] = sum(f["a64"] for f in funcs)
    totals["files"] = scan_doc["files"]

    tail_hist: dict[str, int] = {}
    a64_tail = 0
    a64_notail = 0
    for f in funcs:
        n = f.get("tail", 0)
        key = "0" if n == 0 else "1" if n == 1 else "2" if n == 2 else "3" if n == 3 else "4" if n == 4 else "5+"
        tail_hist[key] = tail_hist.get(key, 0) + 1
        if n:
            a64_tail += f["a64"]
        else:
            a64_notail += f["a64"]

    weight_sum = sum(h["self"] for h in hot.values())
    by_name = {f["function"]: f for f in funcs}
    hot_funcs = [by_name[n] for n in hot if n in by_name]
    hot_sites = {k: sum(f.get(k, 0) for f in hot_funcs) for k in PATTERNS}
    modules: dict[str, dict] = {}
    for f in funcs:
        m = modules.setdefault(f["module"], {"functions": 0, "a64": 0})
        m["functions"] += 1
        m["a64"] += f["a64"]
        for k in PATTERNS:
            m[k] = m.get(k, 0) + f.get(k, 0)

    weighted = {k: 0.0 for k in PATTERNS}
    weighted_a64 = 0.0
    weighted_a64_by_func: list[dict] = []
    for name, h in hot.items():
        f = by_name.get(name)
        if not f:
            continue
        w = h["self"]
        weighted_a64 += w * f["a64"]
        for k in PATTERNS:
            weighted[k] += w * f.get(k, 0)
        weighted_a64_by_func.append({
            "function": name,
            "self_percent": w,
            "a64": f["a64"],
            "x86": h["x86"],
            "ratio_percent": (f["a64"] / h["x86"] * 100) if h["x86"] else 0.0,
            "weighted_a64_share_percent": 0.0,
            "tail": f.get("tail", 0),
            "direct_call": f.get("direct_call", 0),
            "clean_call": f.get("clean_call", 0),
            "push_ret": f.get("push_ret", 0),
            "flags_full": f.get("flags_sub_full", 0),
            "flags_mask": f.get("flags_sub_mask", 0),
            "xmm_flush": f.get("xmm_flush", 0),
            "gva": f.get("gva", 0),
            "ebp_h": f.get("ebp_h", 0),
            "x87_push": f.get("x87_push", 0),
            "x87_pop": f.get("x87_pop", 0),
            "x87_st": f.get("x87_st", 0),
            "x87_ld": f.get("x87_ld", 0),
            "x87_arith": f.get("x87_arith", 0),
        })
    for row in weighted_a64_by_func:
        row["weighted_a64_share_percent"] = (
            row["self_percent"] * row["a64"] / weighted_a64 * 100 if weighted_a64 else 0.0)

    top_tail = sorted(funcs, key=lambda f: (f.get("tail", 0), f["a64"]), reverse=True)[:args.top]
    top_a64 = sorted(funcs, key=lambda f: f["a64"], reverse=True)[:args.top]
    top_calls = sorted(funcs, key=lambda f: (f.get("direct_call", 0) + f.get("clean_call", 0)), reverse=True)[:args.top]

    def row(f: dict) -> dict:
        h = hot.get(f["function"])
        return {
            "function": f["function"],
            "module": f["module"],
            "a64": f["a64"],
            "self_percent": h["self"] if h else 0.0,
            "x86": h["x86"] if h else 0,
            "tail": f.get("tail", 0),
            "direct_call": f.get("direct_call", 0),
            "clean_call": f.get("clean_call", 0),
            "push_ret": f.get("push_ret", 0),
            "flags_full": f.get("flags_sub_full", 0),
            "flags_mask": f.get("flags_sub_mask", 0),
            "xmm_flush": f.get("xmm_flush", 0),
            "gva": f.get("gva", 0),
            "ebp_h": f.get("ebp_h", 0),
            "x87_fpsr": f.get("x87_fpsr", 0),
            "x87_push": f.get("x87_push", 0),
            "x87_pop": f.get("x87_pop", 0),
            "x87_st": f.get("x87_st", 0),
            "x87_ld": f.get("x87_ld", 0),
            "x87_arith": f.get("x87_arith", 0),
        }

    hot_rows = sorted(weighted_a64_by_func, key=lambda r: r["weighted_a64_share_percent"], reverse=True)
    doc = {
        "schema": 1,
        "tool": "corpus_inflation_scan",
        "report_only": True,
        "inputs": {"corpus": str(args.corpus), "so": str(args.so), "hot": str(args.hot)},
        "corpus": totals,
        "tail_histogram_functions": tail_hist,
        "a64_in_functions_with_tail": a64_tail,
        "a64_in_functions_without_tail": a64_notail,
        "x87": {
            "functions": sum(1 for f in funcs if f.get("x87_decl")),
            "a64": sum(f["a64"] for f in funcs if f.get("x87_decl")),
        },
        "modules": modules,
        "hot": {
            "functions": len(hot),
            "weight_sum_percent": weight_sum,
            "weighted_a64": weighted_a64,
            "raw_pattern_sites": hot_sites,
            "weighted_pattern_sites": weighted,
            "weighted_pattern_sites_per_a64": {
                k: (v / weighted_a64) for k, v in weighted.items()},
            "x87_functions": sum(1 for f in hot_funcs if f.get("x87_decl")),
            "x87_a64": sum(f["a64"] for f in hot_funcs if f.get("x87_decl")),
        },
        "hot_functions": hot_rows,
        "top_by_tail": [row(f) for f in top_tail],
        "top_by_a64": [row(f) for f in top_a64],
        "top_by_calls": [row(f) for f in top_calls],
        "caveats": [
            "Pattern counts are C templates, not A64 instructions; one template can lower to several A64 instructions.",
            "A64 sizes come from the current product .so symbol table; the census uses the same source.",
            "Weights are the 2026-11-10 simpleperf self-time of an older C-lift build.",
            "No device run; this is a static/dynamic-weight estimate, not cycles.",
        ],
    }
    if args.json:
        args.json.write_text(json.dumps(doc, indent=2, ensure_ascii=False), encoding="utf-8")
    if args.csv:
        import csv
        with args.csv.open("w", encoding="utf-8", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=list(row(top_a64[0]).keys()))
            w.writeheader()
            for f in sorted(funcs, key=lambda x: x["a64"], reverse=True):
                w.writerow(row(f))

    print(f"files={totals['files']} functions={totals['functions']} a64={totals['a64']}")
    print("totals: " + " ".join(f"{k}={totals[k]}" for k in PATTERNS))
    print("tail histogram: " + " ".join(f"{k}:{v}" for k, v in sorted(tail_hist.items())))
    print(f"a64 in tail functions={a64_tail} ({a64_tail / totals['a64'] * 100:.1f}%) "
          f"without tail={a64_notail}")
    x87_funcs = sum(1 for f in funcs if f.get("x87_decl"))
    x87_a64 = sum(f["a64"] for f in funcs if f.get("x87_decl"))
    print(f"x87: functions={x87_funcs} a64={x87_a64} ({x87_a64 / totals['a64'] * 100:.1f}%)")
    for module, m in sorted(modules.items(), key=lambda kv: kv[1]["a64"], reverse=True)[:6]:
        print(f"  module {module:12s} functions={m['functions']:6d} "
              f"a64={m['a64']:7d} tail={m['tail']:6d} x87={m['x87_push']:6d}")
    print(f"hot: functions={len(hot)} weight={weight_sum:.2f}% weighted_a64={weighted_a64:.1f} "
          f"x87_functions={sum(1 for f in hot_funcs if f.get('x87_decl'))}")
    for k in ("tail", "direct_call", "clean_call", "push_ret", "flags_sub_full",
              "flags_sub_mask", "xmm_flush", "x87_push", "x87_st", "x87_arith"):
        print(f"  hot {k}: raw_sites={hot_sites[k]:5d} weighted_sites={weighted[k]:6.1f}")
    print("top weighted hot functions:")
    for r in hot_rows[:12]:
        print(f"  {r['function']:16s} self={r['self_percent']:4.2f}% a64={r['a64']:5d} "
              f"x86={r['x86']:4d} ratio={r['ratio_percent']:5.0f}% share={r['weighted_a64_share_percent']:5.2f}% "
              f"tail={r['tail']} call={r['direct_call'] + r['clean_call']} "
              f"flags={r['flags_full']} xmm={r['xmm_flush']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

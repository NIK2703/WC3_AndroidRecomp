#!/usr/bin/env python3
"""Join the C-lift A64 instruction ratio with a simpleperf self-time profile.

The C recompiler (`tools/lift`) emits one `L_<VA>` C function per guest
function; clang turns it into a `libwc3gameactivity.so` symbol.  The
`recomp_ratio` tool already measured, per symbol, how many x86 instructions
the guest function has and how many AArch64 instructions the compiled lift
emitted.  This tool adds the missing dynamic dimension: how much of the
sample budget each function actually consumes on the running game.

Inputs are both static files; nothing is executed, no device is used:

  * --ratio  reports/generated/recomp_ratio_full.csv
  * --profile reports/generated/tls-ab/off/simpleperf-flat.txt

Output is report-only: `self%` is a share of task-clock samples, not a frame
time, and `impact` is a prioritisation score (`self% x excess A64 insns`), not
a speedup.  Missing matches are reported, never silently dropped.

Usage:
    python tools/analysis/inflation_profile.py \
        --ratio reports/generated/recomp_ratio_full.csv \
        --profile reports/generated/tls-ab/off/simpleperf-flat.txt \
        --csv reports/generated/inflation_hot_2026-12-11.csv \
        --json reports/generated/inflation_hot_2026-12-11.json
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
L_SYM = re.compile(r"^(L_([0-9A-Fa-f]{8}))$")
PROFILE_LINE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)%\s+(.+?)\s{2,}(\S.*?)\s*$")


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for block in iter(lambda: fh.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def load_ratio(path: Path) -> dict[int, dict]:
    rows: dict[int, dict] = {}
    with path.open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            try:
                va = int(row["guest_address"], 16)
            except (KeyError, ValueError):
                continue
            rows[va] = {
                "function": row["function"],
                "module": row["module"],
                "x86": int(row["x86_instructions"]),
                "x86_bytes": int(row["x86_bytes"]),
                "a64": int(row["arm64_instructions"]),
                "a64_bytes": int(row["arm64_bytes"]),
            }
    return rows


def load_profile(path: Path) -> tuple[list[dict], dict[str, float], float]:
    entries: list[dict] = []
    by_symbol: dict[str, float] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = PROFILE_LINE.match(line)
        if not m:
            continue
        pct = float(m.group(1))
        symbol = m.group(3).strip()
        entries.append({"self": pct, "symbol": symbol})
        by_symbol[symbol] = by_symbol.get(symbol, 0.0) + pct
    total = sum(e["self"] for e in entries)
    return entries, by_symbol, total


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ratio", type=Path, default=ROOT / "reports/generated/recomp_ratio_full.csv")
    ap.add_argument("--profile", type=Path,
                    default=ROOT / "reports/generated/tls-ab/off/simpleperf-flat.txt")
    ap.add_argument("--hot-threshold", type=float, default=0.05,
                    help="self%% at or above which a function is called hot (default 0.05)")
    ap.add_argument("--csv", type=Path)
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)

    ratio = load_ratio(args.ratio)
    entries, by_symbol, total_self = load_profile(args.profile)

    matched: list[dict] = []
    guest_self = 0.0
    guest_self_matched = 0.0
    for line in entries:
        m = L_SYM.match(line["symbol"])
        if not m:
            continue
        guest_self += line["self"]
        va = int(m.group(2), 16)
        r = ratio.get(va)
        if r is None:
            continue
        guest_self_matched += line["self"]
        matched.append({
            "function": line["symbol"],
            "va": va,
            "module": r["module"],
            "self": line["self"],
            "x86": r["x86"],
            "a64": r["a64"],
            "excess": r["a64"] - r["x86"],
            "ratio_pct": 100.0 * r["a64"] / max(r["x86"], 1),
            "impact": line["self"] * (r["a64"] - r["x86"]),
        })

    dyn_x86 = sum(f["self"] * f["x86"] for f in matched)
    dyn_a64 = sum(f["self"] * f["a64"] for f in matched)
    stat_x86 = sum(r["x86"] for r in ratio.values())
    stat_a64 = sum(r["a64"] for r in ratio.values())

    hot = [f for f in matched if f["self"] >= args.hot_threshold]
    hot.sort(key=lambda f: f["impact"], reverse=True)

    modules: dict[str, dict] = {}
    for f in matched:
        mod = modules.setdefault(f["module"], {"self": 0.0, "x86": 0.0, "a64": 0.0, "functions": 0})
        mod["self"] += f["self"]
        mod["x86"] += f["self"] * f["x86"]
        mod["a64"] += f["self"] * f["a64"]
        mod["functions"] += 1

    print(f"ratio rows: {len(ratio)}  profile entries: {len(entries)}")
    print(f"profile self captured: {total_self:.2f}%  in L_ symbols: {guest_self:.2f}%  "
          f"matched to ratio: {guest_self_matched:.2f}%  ({len(matched)} functions)")
    print(f"static:   x86 {stat_x86}  a64 {stat_a64}  weighted {100.0 * stat_a64 / stat_x86:.2f}%")
    print(f"dynamic:  self-weighted {100.0 * dyn_a64 / dyn_x86:.2f}%  "
          f"(sum self {sum(f['self'] for f in matched):.2f}%)")
    print(f"hot set (self >= {args.hot_threshold:.2f}%): {len(hot)} functions")
    print("\nmodule (dynamic self-weighted):")
    for name, m in sorted(modules.items(), key=lambda kv: -kv[1]["self"]):
        print(f"  {name:16s} self {m['self']:6.2f}%  x86 {m['x86'] / m['self']:8.1f}  "
              f"a64 {m['a64'] / m['self']:8.1f}  ratio {100.0 * m['a64'] / m['x86']:6.2f}%")

    print(f"\ntop hot functions by impact (self% x excess A64):")
    print(f"  {'function':12s} {'self%':>6s} {'x86':>6s} {'a64':>7s} {'ratio':>7s} {'excess':>7s} {'impact':>8s}")
    for f in hot[:25]:
        print(f"  {f['function']:12s} {f['self']:6.2f} {f['x86']:6d} {f['a64']:7d} "
              f"{f['ratio_pct']:6.1f}% {f['excess']:7d} {f['impact']:8.1f}")

    report = {
        "schema": 1,
        "tool": "inflation_profile",
        "report_only": True,
        "inputs": {
            "ratio": {"path": str(args.ratio.relative_to(ROOT)), "sha256": sha256(args.ratio)},
            "profile": {"path": str(args.profile.relative_to(ROOT)), "sha256": sha256(args.profile)},
        },
        "ratio_rows": len(ratio),
        "profile_entries": len(entries),
        "profile_self_percent": total_self,
        "guest_self_percent": guest_self,
        "matched_self_percent": guest_self_matched,
        "matched_functions": len(matched),
        "static": {"x86": stat_x86, "a64": stat_a64, "weighted_ratio_percent": 100.0 * stat_a64 / stat_x86},
        "dynamic": {
            "self_weighted_ratio_percent": 100.0 * dyn_a64 / dyn_x86,
            "hot_threshold_percent": args.hot_threshold,
            "hot_functions": len(hot),
            "modules": {
                name: {
                    "self_percent": m["self"],
                    "x86": m["x86"] / m["self"],
                    "a64": m["a64"] / m["self"],
                    "weighted_ratio_percent": 100.0 * m["a64"] / m["x86"],
                }
                for name, m in modules.items()
            },
        },
        "hot": hot,
    }
    if args.csv:
        args.csv.parent.mkdir(parents=True, exist_ok=True)
        with args.csv.open("w", encoding="utf-8", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["function", "guest_address", "module", "self_percent",
                        "x86_instructions", "arm64_instructions", "excess", "ratio_percent", "impact"])
            for f in hot:
                w.writerow([f["function"], f"0x{f['va']:08X}", f["module"], f"{f['self']:.4f}",
                            f["x86"], f["a64"], f["excess"], f"{f['ratio_pct']:.4f}", f"{f['impact']:.2f}"])
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())

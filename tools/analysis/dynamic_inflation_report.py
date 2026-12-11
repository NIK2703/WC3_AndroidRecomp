#!/usr/bin/env python3
"""Join the product-form A64 attribution with the only available dynamic weights.

Inputs (all already produced by the analysis pipeline; this script does not
compile anything):

  * reports/generated/inflation_hot_2026-12-11.json
        hot set: function, module, simpleperf self-time percent (Nov-10 profile)
  * reports/generated/recomp_ratio_full.csv
        per-function x86/arm64 counts measured by the C-lift build artifact
        (Dec-1; product pipeline, but the symbol extents are trusted per
        function only after the standalone cross-check)
  * reports/generated/line_attribution_patched_hot_2026-12-11.json
        standalone compile of the same hot functions from the build-time
        patched corpus (guest-base snapshot, esp local, direct calls, x87
        FPSR/outline), with per-x86-class and per-line attribution
  * reports/generated/a64_census_patched_hot_2026-12-11.json
        shape census (cpu/guest/fp/flags/branch/...) of the same .so

The output is report-only: instruction counts, not time.  The dynamic weights
come from the 2026-11-10 simpleperf run of an older C-lift build (SoftFloat
x87, emulated TLS), so every dynamic number is an estimate for that build, not
for the current product.

Usage:
    python tools/analysis/dynamic_inflation_report.py
"""
from __future__ import annotations

import csv
import hashlib
import json
from collections import Counter, defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GEN = ROOT / "reports/generated"
HOT = GEN / "inflation_hot_2026-12-11.json"
RATIO = GEN / "recomp_ratio_full.csv"
ATTR = GEN / "line_attribution_patched_hot_2026-12-11.json"
CENSUS = GEN / "a64_census_patched_hot_2026-12-11.json"
OUT = GEN / "inflation_dynamic_2026-12-11.json"

CATS = ["cpu", "guest", "stack", "fp", "fp_stack", "simd", "flags", "branch",
        "call", "dispatch", "const", "alu", "addr", "other"]
ATTRS = ["flag_alu", "addr_alu", "flag_state", "cpu_gpr", "cpu_x87",
         "cpu_xmm", "cpu_other"]


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def main() -> int:
    hot = json.loads(HOT.read_text(encoding="utf-8"))["hot"]
    weights = {h["function"]: h["self"] for h in hot}
    modules = {h["function"]: h["module"] for h in hot}
    ratio = {r["function"]: r for r in csv.DictReader(RATIO.open(encoding="utf-8"))}
    attr = json.loads(ATTR.read_text(encoding="utf-8"))
    per_function = attr["per_function"]
    census = {f["function"]: f for f in
              json.loads(CENSUS.read_text(encoding="utf-8"))["per_function"]}

    weight_sum = sum(weights.values())
    x86_csv = sum(int(ratio[n]["x86_instructions"]) for n in weights if n in ratio)
    a64_csv = sum(int(ratio[n]["arm64_instructions"]) for n in weights if n in ratio)
    dyn_a64 = sum(weights[n] * int(ratio[n]["arm64_instructions"])
                  for n in weights if n in ratio)
    dyn_x86 = sum(weights[n] * int(ratio[n]["x86_instructions"])
                  for n in weights if n in ratio)
    measured = sum(f["instructions"] for f in per_function.values())

    # ---- per module -----------------------------------------------------
    mod = defaultdict(lambda: {"n": 0, "self": 0.0, "x86": 0, "a64": 0,
                               "a64_by_class": Counter(),
                               "x86_by_class": Counter()})
    for name, w in weights.items():
        d = mod[modules[name]]
        d["n"] += 1
        d["self"] += w
        r = ratio.get(name)
        if r:
            d["x86"] += int(r["x86_instructions"])
            d["a64"] += int(r["arm64_instructions"])
        f = per_function.get(name)
        if f:
            d["a64_by_class"].update(f["a64_by_class"])
            d["x86_by_class"].update(f["x86_by_class"])

    # ---- per x86 class --------------------------------------------------
    cls = defaultdict(lambda: {"x86": 0, "a64": 0, "dyn": 0.0, "dyn_game": 0.0})
    game_weight = sum(w for n, w in weights.items() if modules[n] == "game.dll")
    for name, w in weights.items():
        f = per_function.get(name)
        if not f or not f["instructions"]:
            continue
        for c, n in f["x86_by_class"].items():
            cls[c]["x86"] += n
        for c, n in f["a64_by_class"].items():
            cls[c]["a64"] += n
            cls[c]["dyn"] += w * n / f["instructions"]
            if modules[name] == "game.dll":
                cls[c]["dyn_game"] += w * n / f["instructions"]
    total_attr = sum(v["a64"] for v in cls.values())

    # ---- census ---------------------------------------------------------
    census_static = Counter()
    census_dyn = Counter()
    for name, w in weights.items():
        c = census.get(name)
        if not c or not c["instructions"]:
            continue
        for cat in CATS + ATTRS:
            census_static[cat] += c.get(cat, 0)
            census_dyn[cat] += w * c.get(cat, 0) / c["instructions"]

    # ---- top functions --------------------------------------------------
    top_self = sorted(weights.items(), key=lambda kv: -kv[1])[:20]
    top_functions = []
    for name, w in top_self:
        r = ratio.get(name, {})
        f = per_function.get(name, {})
        top_functions.append({
            "function": name,
            "module": modules[name],
            "self_percent": w,
            "x86": int(r.get("x86_instructions", 0)),
            "a64_csv": int(r.get("arm64_instructions", 0)),
            "ratio_percent": float(r.get("ratio_percent", 0.0)),
            "a64_measured": f.get("instructions", 0),
        })

    report = {
        "schema": 1,
        "tool": "dynamic_inflation_report",
        "report_only": True,
        "artifacts": {
            "hot": {"path": str(HOT.relative_to(ROOT)), "sha256": sha256(HOT)},
            "ratio": {"path": str(RATIO.relative_to(ROOT)), "sha256": sha256(RATIO)},
            "attribution": {"path": str(ATTR.relative_to(ROOT)), "sha256": sha256(ATTR)},
            "census": {"path": str(CENSUS.relative_to(ROOT)), "sha256": sha256(CENSUS)},
        },
        "hot_set": {
            "functions": len(weights),
            "x86_csv": x86_csv,
            "a64_csv": a64_csv,
            "ratio_csv_percent": 100.0 * a64_csv / max(x86_csv, 1),
            "a64_measured": measured,
            "ratio_measured_percent": 100.0 * measured / max(x86_csv, 1),
            "weight_sum_percent": weight_sum,
            "dynamic_ratio_csv_percent": 100.0 * dyn_a64 / max(dyn_x86, 1),
        },
        "per_module": {
            m: {
                "functions": d["n"],
                "self_percent": d["self"],
                "dynamic_weight_percent": 100.0 * d["self"] / weight_sum,
                "x86": d["x86"],
                "a64": d["a64"],
                "ratio_percent": 100.0 * d["a64"] / max(d["x86"], 1),
                "class_shares_percent": {
                    c: 100.0 * n / max(sum(d["a64_by_class"].values()), 1)
                    for c, n in d["a64_by_class"].most_common()
                },
            }
            for m, d in sorted(mod.items(), key=lambda kv: -kv[1]["self"])
        },
        "per_class": {
            c: {
                "x86": v["x86"],
                "a64": v["a64"],
                "a64_per_x86": v["a64"] / max(v["x86"], 1),
                "static_share_percent": 100.0 * v["a64"] / max(total_attr, 1),
                "dynamic_share_percent": 100.0 * v["dyn"] / max(weight_sum, 1e-9),
                "dynamic_share_game_percent": 100.0 * v["dyn_game"] / max(game_weight, 1e-9),
            }
            for c, v in sorted(cls.items(), key=lambda kv: -kv[1]["a64"])
        },
        "census_static": dict(census_static),
        "census_static_percent": {
            c: 100.0 * n / max(measured, 1) for c, n in census_static.items()
        },
        "census_dynamic_percent": {
            c: 100.0 * v / max(weight_sum, 1e-9) for c, v in census_dyn.items()
        },
        "line_kind": attr.get("line_kind", {}),
        "line_categories": attr.get("line_categories", {}),
        "top_weighted_lines": attr.get("top_weighted_lines", []),
        "top_functions_by_self": top_functions,
        "caveats": [
            "Dynamic weights are the 2026-11-10 simpleperf self-time of an older "
            "C-lift build (SoftFloat x87, emulated TLS). They are not a profile "
            "of the current product.",
            "Static A64 counts are the Dec-1 product-form C build (recomp_ratio_full.csv) "
            "cross-checked by a standalone compile of the same functions from the "
            "patched corpus: 19,610 vs 20,304 A64 (+3.5%) over the hot set.",
            "No device was used; cycles/frame time are not measured.",
            "The attribution covers 87.5% of A64 instructions; the rest is x87 "
            "stack load/flush, FPSR prologue, esp/xmm locals, and frame code.",
        ],
    }

    OUT.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    hs = report["hot_set"]
    print(f"hot set: {hs['functions']} functions, x86 {hs['x86_csv']}, "
          f"A64 {hs['a64_csv']} (ratio {hs['ratio_csv_percent']:.1f}%), "
          f"measured {hs['a64_measured']}")
    print(f"dynamic ratio (Nov-10 weights, {hs['weight_sum_percent']:.2f}% of "
          f"samples): {hs['dynamic_ratio_csv_percent']:.1f}%")
    print("\nper module")
    print(f"{'module':18s} {'dyn%':>6s} {'x86':>5s} {'a64':>6s} {'ratio':>6s}")
    for m, d in report["per_module"].items():
        print(f"{m:18s} {d['dynamic_weight_percent']:5.1f}% {d['x86']:5d} "
              f"{d['a64']:6d} {d['ratio_percent']:5.0f}%")
    print("\nper x86 class")
    print(f"{'class':10s} {'x86':>5s} {'a64':>6s} {'x':>5s} {'static':>7s} "
          f"{'dyn':>7s} {'dyn game':>8s}")
    for c, d in report["per_class"].items():
        print(f"{c:10s} {d['x86']:5d} {d['a64']:6d} {d['a64_per_x86']:5.2f} "
              f"{d['static_share_percent']:6.1f}% {d['dynamic_share_percent']:6.1f}% "
              f"{d['dynamic_share_game_percent']:7.1f}%")
    print("\ncensus (static / dynamic)")
    for c in CATS:
        print(f"{c:10s} {report['census_static_percent'].get(c, 0):6.1f}% "
              f"{report['census_dynamic_percent'].get(c, 0):6.1f}%")
    for c in ATTRS:
        print(f"  {c:8s} {report['census_static_percent'].get(c, 0):6.1f}% "
              f"{report['census_dynamic_percent'].get(c, 0):6.1f}%")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

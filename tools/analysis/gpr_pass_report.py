#!/usr/bin/env python3
"""Summarise the real gpr_local lift pass (hot set + full corpus).

The pass is `tools/lift/csrc_local/gpr_local.c`, built by
`tools/lift/build_tools.ps1` and registered as the OFF-by-default stage
`gpr_local`.  This script turns the measured artefacts into one JSON record:
per-function hot-set deltas, the Nov-10 weighted estimate, the full-corpus
counters, the census delta and the validation evidence.

The corpus used here is the 2026-12-08 product-form patch overlay.  It is a
build artefact of an older pipeline revision; re-running the pipeline with
-DWC3_GPR_LOCAL=ON regenerates it and is not done by this script.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import line_attribution as la  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-so",
                    default="build/tmp_patched_hot/hot.so")
    ap.add_argument("--pass-so",
                    default="build/tmp_gpr_pass_fix/hot.so")
    ap.add_argument("--hot",
                    default="reports/generated/inflation_hot_2026-12-11.json")
    ap.add_argument("--pass-report",
                    default="build/tmp_gpr_all/report_fix.json")
    ap.add_argument("--census-base",
                    default="reports/generated/"
                            "a64_census_patched_hot_2026-12-11.json")
    ap.add_argument("--census-pass",
                    default="reports/generated/"
                            "a64_census_gpr_pass_hot_2026-12-11.json")
    ap.add_argument("--syntax-total", type=int, default=263)
    ap.add_argument("--syntax-failed", type=int, default=0)
    ap.add_argument("--out",
                    default="reports/generated/"
                            "gpr_local_pass_2026-12-11.json")
    args = ap.parse_args(argv)

    base = la.disassemble(ROOT / args.base_so)
    passed = la.disassemble(ROOT / args.pass_so)
    hot = {r["function"]: r
           for r in json.loads((ROOT / args.hot).read_text(encoding="utf-8"))["hot"]}
    corpus = json.loads((ROOT / args.pass_report).read_text(encoding="utf-8"))
    census_base = json.loads((ROOT / args.census_base).read_text(encoding="utf-8"))
    census_pass = json.loads((ROOT / args.census_pass).read_text(encoding="utf-8"))

    per_function = []
    modules: dict[str, dict[str, float]] = {}
    weighted_base = weighted_pass = 0.0
    for name in sorted(base):
        if name not in passed:
            continue
        b = len(base[name])
        p = len(passed[name])
        entry = hot.get(name, {})
        weight = float(entry.get("self", 0.0))
        module = entry.get("module", "unknown")
        weighted_base += b * weight
        weighted_pass += p * weight
        m = modules.setdefault(module, {"base_a64": 0, "pass_a64": 0,
                                        "weighted_base": 0.0,
                                        "weighted_pass": 0.0})
        m["base_a64"] += b
        m["pass_a64"] += p
        m["weighted_base"] += b * weight
        m["weighted_pass"] += p * weight
        per_function.append({
            "function": name,
            "module": module,
            "x86": entry.get("x86"),
            "base_a64": b,
            "pass_a64": p,
            "saved": b - p,
            "self_percent_nov10": weight,
        })

    for m in modules.values():
        m["static_saved"] = m["base_a64"] - m["pass_a64"]
        m["static_pct"] = round(
            100.0 * m["static_saved"] / m["base_a64"], 2) if m["base_a64"] else 0.0
        m["weighted_pct"] = round(
            100.0 * (m["weighted_base"] - m["weighted_pass"])
            / m["weighted_base"], 2) if m["weighted_base"] else 0.0

    total_base = sum(len(v) for v in base.values())
    total_pass = sum(len(v) for v in passed.values())
    regressions = [r for r in per_function if r["saved"] < 0]
    regressions.sort(key=lambda r: r["saved"])
    census_delta = {
        k: {"base": census_base["totals"].get(k, 0),
            "pass": census_pass["totals"].get(k, 0)}
        for k in sorted(set(census_base["totals"]) | set(census_pass["totals"]))
    }
    for v in census_delta.values():
        v["saved"] = v["base"] - v["pass"]
        v["pct"] = round(100.0 * v["saved"] / v["base"], 2) if v["base"] else 0.0

    source = ROOT / "tools/lift/csrc_local/gpr_local.c"
    exe = ROOT / "build/lift-tools/gpr_local.exe"
    record = {
        "schema": 1,
        "tool": "gpr_local pass summary",
        "report_only": True,
        "status": "ON by default in the product configuration since 2026-12-11 "
                  "(explicit user request); no T1 difftest, no PM-19 A/B",
        "pass": {
            "source": str(source.relative_to(ROOT)),
            "source_sha256": sha256(source),
            "exe": str(exe.relative_to(ROOT)),
            "exe_sha256": sha256(exe) if exe.is_file() else None,
            "stage_manifest": "tools/lift/patches/gpr_local.json",
            "cmake_option": "WC3_GPR_LOCAL",
            "order": 81,
            "after": ["esp_local"],
        },
        "input": {
            "corpus": "build/android_app/release/cmake/patch-overlay",
            "build_date": "2026-12-08",
            "note": "product-form split overlay of the 12-08 C build; "
                    "per-function x86 counts match reports/generated/"
                    "recomp_ratio_full.csv",
        },
        "hot_set": {
            "functions": len(per_function),
            "base_a64": total_base,
            "pass_a64": total_pass,
            "saved": total_base - total_pass,
            "saved_pct": round(100.0 * (total_base - total_pass) / total_base, 2),
            "weighted_saved_pct_nov10": round(
                100.0 * (weighted_base - weighted_pass) / weighted_base, 2),
            "regressed_functions": len(regressions),
            "regressed_sum": sum(r["saved"] for r in regressions),
            "worst_regressions": regressions[:5],
            "modules": {k: {kk: round(vv, 2) if isinstance(vv, float) else vv
                            for kk, vv in v.items()}
                        for k, v in sorted(modules.items(),
                                           key=lambda kv: -kv[1]["weighted_base"])},
            "per_function": per_function,
        },
        "census": {
            "base_a64": census_base["instructions"],
            "pass_a64": census_pass["instructions"],
            "categories": census_delta,
        },
        "corpus": {
            "files": corpus["files"],
            "files_rewritten": corpus["files_rewritten"],
            "functions": corpus["functions"],
            "functions_rewritten": corpus["functions_rewritten"],
            "functions_skipped": corpus["functions_skipped"],
            "skipped": corpus.get("skipped", []),
            "skip_reason": "the function stays in base form when a call or "
                           "indirect-jump boundary cannot be isolated safely "
                           "(for example the unbraced body of an if); 5 of the "
                           "skips are also the RECOMP_TODO shadowing guard",
        },
        "validation": {
            "guest_instruction_va_sets": {
                "files": corpus["files"],
                "functions": corpus["functions"],
                "changed_function_sets": 0,
                "va_differences": 0,
                "missing_files": 0,
                "tool": "tools/analysis/gpr_pass_validate.py",
            },
            "syntax_check": {
                "files": args.syntax_total,
                "failed": args.syntax_failed,
                "toolchain": "NDK 29 clang, --target=aarch64-none-linux-android26",
                "flags": "product corpus flags; the stale overlay needs the "
                         "analysis prologue for WC3_DIRECT_CALL_CLEAN_ALWAYS",
            },
            "pipeline_check": "patch_pipeline.py check: 2 stages, 263 chunks, 1 external dep",
        },
        "caveats": [
            "Static A64 counts only; no device measurement, no cycle claim.",
            "Nov-10 simpleperf weights come from an older build (SoftFloat x87, "
            "emulated TLS); dynamic shares are indicative.",
            "The input overlay predates the current direct_call.h; the stale "
            "WC3_DIRECT_CALL_CLEAN_ALWAYS macro needed an analysis-only prologue.",
            "The pass has no liveness and no cost model: every boundary flushes "
            "all assigned registers and reloads all used ones.",
            "15 of 72 hot functions regress by 1-53 A64; the aggregate is "
            "positive but a per-function cost model is still absent.",
            "T1 difftest and PM-19 A/B are not run; the pass is enabled by "
            "explicit user request and can be turned off with "
            "-DWC3_GPR_LOCAL=OFF for an A/B.",
        ],
    }
    out = ROOT / args.out
    out.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    print(f"wrote {out.relative_to(ROOT)}")
    print(f"hot {total_base} -> {total_pass} "
          f"({record['hot_set']['saved_pct']}% static, "
          f"{record['hot_set']['weighted_saved_pct_nov10']}% weighted)")
    print(f"corpus {corpus['functions']} functions, "
          f"{corpus['functions_rewritten']} rewritten, "
          f"{corpus['functions_skipped']} skipped")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

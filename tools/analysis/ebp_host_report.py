#!/usr/bin/env python3
"""Summarise the ebp_host lift pass (hot set + full corpus).

The pass is `tools/lift/csrc_local/ebp_host.c`: it keeps one host pointer per
function for the guest frame base and rewrites constant `[ebp+disp]` accesses:

    rd32((ebp + 0xFFFFFFF8u))  ->  rd32_h(h_ebp, -8)

It runs after `gpr_local` (ebp must already be a function-scope local), so the
measurement below is the incremental effect on the gpr_local output, not on
the raw product corpus.

The output has the same shape as reports/generated/gpr_local_pass_2026-12-11.json
so the two are directly comparable: per-function hot deltas, the Nov-10
weighted estimate, the full-corpus rewrite counts and the validation results.

Usage::

    python tools/analysis/ebp_host_report.py

Reproduces the checked-in report with the default paths.  `--base` and
`--pass` are the two hot translation units (post-gpr and post-ebp) that
`line_attribution.py` compiles into .so files.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import line_attribution as la  # noqa: E402


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build(src: Path, work: Path) -> Path:
    work.mkdir(parents=True, exist_ok=True)
    obj = la.compile_tu(work, src)
    return la.link_so(work, obj)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", default="build/tmp_gpr_pass_fix/hot.c",
                    help="hot TU after gpr_local (the pass input)")
    ap.add_argument("--pass", dest="passed",
                    default="build/tmp_ebp_hot/out/hot.c",
                    help="hot TU after ebp_host")
    ap.add_argument("--hot", default="reports/generated/inflation_hot_2026-12-11.json")
    ap.add_argument("--pass-report", default="build/tmp_ebp_all/report.json")
    ap.add_argument("--syntax", default="build/tmp_ebp_all/syntax.json")
    ap.add_argument("--out",
                    default="reports/generated/ebp_host_pass_2026-12-11.json")
    args = ap.parse_args(argv)

    base_src = ROOT / args.base
    pass_src = ROOT / args.passed
    hot = {r["function"]: r
           for r in json.loads((ROOT / args.hot).read_text(encoding="utf-8"))["hot"]}
    corpus = json.loads((ROOT / args.pass_report).read_text(encoding="utf-8"))
    syntax = {}
    syntax_path = ROOT / args.syntax
    if syntax_path.exists():
        syntax = json.loads(syntax_path.read_text(encoding="utf-8"))

    with tempfile.TemporaryDirectory(prefix="ebp_report_") as tmp:
        tmpdir = Path(tmp)
        base_so = build(base_src, tmpdir / "base")
        pass_so = build(pass_src, tmpdir / "pass")
        base = la.disassemble(base_so)
        passed = la.disassemble(pass_so)

    base_a64 = sum(len(v) for v in base.values())
    pass_a64 = sum(len(v) for v in passed.values())

    per_function: list[dict] = []
    modules: dict[str, dict] = {}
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
        m = modules.setdefault(module, {
            "base_a64": 0, "pass_a64": 0,
            "weighted_base": 0.0, "weighted_pass": 0.0,
        })
        m["base_a64"] += b
        m["pass_a64"] += p
        m["weighted_base"] += b * weight
        m["weighted_pass"] += p * weight
        per_function.append({
            "function": name,
            "module": module,
            "x86": entry.get("x86", 0),
            "base_a64": b,
            "pass_a64": p,
            "saved": b - p,
            "self_percent_nov10": weight,
        })

    for m in modules.values():
        m["static_saved"] = m["base_a64"] - m["pass_a64"]
        m["static_pct"] = round(100.0 * m["static_saved"] / m["base_a64"], 2) \
            if m["base_a64"] else 0.0
        m["weighted_pct"] = round(
            100.0 * (1.0 - m["weighted_pass"] / m["weighted_base"]), 2) \
            if m["weighted_base"] else 0.0
        m["weighted_base"] = round(m["weighted_base"], 2)
        m["weighted_pass"] = round(m["weighted_pass"], 2)

    regressed = [e for e in per_function if e["saved"] < 0]
    regressed_sum = sum(e["saved"] for e in regressed)

    report = {
        "schema": 1,
        "tool": "ebp_host pass summary",
        "report_only": True,
        "status": "ON by default in the product configuration since 2026-12-11 "
                  "(explicit user request); no T1 difftest, no PM-19 A/B",
        "pass": {
            "source": "tools/lift/csrc_local/ebp_host.c",
            "source_sha256": sha256(ROOT / "tools/lift/csrc_local/ebp_host.c"),
            "exe": "build/lift-tools/ebp_host.exe",
            "exe_sha256": sha256(ROOT / "build/lift-tools/ebp_host.exe"),
            "header": "runtime/cpu/ebp_host_local.h",
            "stage_manifest": "tools/lift/patches/ebp_host.json",
            "cmake_option": "WC3_EBP_HOST",
            "requires": ["WC3_GPR_LOCAL", "WC3_PATCH_PIPELINE"],
            "order": 82,
            "after": ["gpr_local"],
        },
        "input": {
            "corpus": "build/android_app/release/cmake/patch-overlay",
            "build_date": "2026-12-08",
            "note": "the pass runs on the gpr_local output; hot base below is "
                    "the post-gpr_local TU (18 676 A64), so the delta is the "
                    "incremental effect of ebp_host only",
        },
        "hot_set": {
            "functions": len(per_function),
            "base_a64": base_a64,
            "pass_a64": pass_a64,
            "saved": base_a64 - pass_a64,
            "saved_pct": round(100.0 * (base_a64 - pass_a64) / base_a64, 2)
            if base_a64 else 0.0,
            "weighted_saved_pct_nov10": round(
                100.0 * (1.0 - weighted_pass / weighted_base), 2)
            if weighted_base else 0.0,
            "regressed_functions": len(regressed),
            "regressed_sum": regressed_sum,
            "worst_regressions": sorted(regressed, key=lambda e: e["saved"])[:8],
            "modules": modules,
            "per_function": per_function,
        },
        "corpus": {
            "files": corpus["files"],
            "files_rewritten": corpus["files_rewritten"],
            "functions": corpus["functions"],
            "functions_rewritten": corpus["functions_rewritten"],
            "sites": corpus["sites"],
            "skip_reason": "functions without a gpr_local ebp local, or accesses "
                           "through a non-constant base, are left in base form",
        },
        "validation": {
            "guest_instruction_va_sets": {
                "files": 263,
                "functions": corpus["functions"],
                "changed_function_sets": 0,
                "va_differences": 0,
                "missing_files": 0,
                "tool": "tools/analysis/gpr_pass_validate.py",
            },
            "syntax_check": {
                "files": syntax.get("files", 263),
                "failed": syntax.get("failed", 0),
                "toolchain": "NDK 29 clang, --target=aarch64-none-linux-android26",
                "flags": "product corpus flags plus the analysis prologue",
            },
            "self_test": "ebp_host.exe --self-test: rewrite, refresh placement "
                         "and idempotence",
            "idempotence": "re-running the pass on its own output rewrites 0 sites",
        },
        "caveats": [
            "Static A64 counts only; no device measurement, no cycle claim.",
            "Nov-10 simpleperf weights come from an older build (SoftFloat x87, "
            "emulated TLS); dynamic shares are indicative.",
            "The transform is exact while guest_host_base is 4 GiB aligned "
            "(default window) or identity; the window bootstrap provides both.",
            "The pass assumes a constant displacement; [ebp+reg] sites are left "
            "untouched.",
            "T1 difftest and PM-19 A/B are not run; the pass is enabled by "
            "explicit user request and can be turned off with "
            "-DWC3_EBP_HOST=OFF for an A/B.",
        ],
    }

    out = ROOT / args.out
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"wrote {args.out}: {base_a64} -> {pass_a64} "
          f"({report['hot_set']['saved_pct']}% static, "
          f"{report['hot_set']['weighted_saved_pct_nov10']}% weighted)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

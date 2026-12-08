#!/usr/bin/env python3
"""Rank call-boundary flag candidates by profile self share.

This is report-only.  It joins state_boundary_flags findings with a
simpleperf-flat profile so a static candidate count is not mistaken for a
runtime win.  Self share is a coarse upper-bound proxy: a function can be hot
without its flag helpers being hot, and the profile has no per-call-site
counts.  The output is therefore a priority list, not measured savings.

Usage:
  python tools/analysis/state_boundary_hot_rank.py
  python tools/analysis/state_boundary_hot_rank.py --file game_closed_0006.c --file game_closed_0008.c
  python tools/analysis/state_boundary_hot_rank.py --report JSON --top 40
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/analysis"))
import state_boundary_flags as sbf  # noqa: E402

GAME_DIR = ROOT / "build/android_app/debug/cmake/patch-overlay/game"
DEFAULT_PROFILE = ROOT / "build/profiles/20261114-110426/simpleperf-flat.txt"
PROFILE_RE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)%\s+(\S+)\s+(.+?)\s*$")


def load_profile(path: Path) -> dict[str, float]:
    """symbol -> self overhead percent, from simpleperf-flat.txt."""
    out: dict[str, float] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = PROFILE_RE.match(line)
        if not m:
            continue
        try:
            pct = float(m.group(1))
        except ValueError:
            continue
        symbol = m.group(3).strip()
        if symbol:
            out[symbol] = out.get(symbol, 0.0) + pct
    return out


def collect(paths: list[Path],
            exit_zero: set[str] | None = None,
            entry_reads: dict[str, int] | None = None,
            exit_needed: dict[str, int] | None = None,
            trust_exit_map: bool = False,
            ) -> tuple[Counter, Counter, Counter, Counter]:
    stack = Counter()
    helper = Counter()
    stack_skipped = Counter()
    helper_skipped = Counter()
    for path in paths:
        text = path.read_text(encoding="utf-8", errors="replace")
        rep, _ = sbf.analyze_text(
            text, str(path), scan_helpers=True,
            exit_zero=exit_zero, trust_exit_map=trust_exit_map,
            entry_reads=entry_reads, exit_needed=exit_needed,
        )
        for f in rep.findings:
            if f.status == "would-rewrite":
                stack[f.function] += 1
            elif f.status == "skip":
                stack_skipped[f.function] += 1
            elif f.status in {"helper-report-only", "helper-would-rewrite",
                              "helper-mask-would-shrink"}:
                helper[f.function] += 1
        for reason, count in rep.helper_skip_reasons.items():
            # Only aggregate; per-function skip attribution is not available
            # from helper_skip_reasons by design (kept report compact).
            helper_skipped[reason] += count
    return stack, helper, stack_skipped, helper_skipped


def rank(stack: Counter, helper: Counter, profile: dict[str, float]) -> list[dict]:
    rows = []
    for fn in sorted(set(stack) | set(helper)):
        self_pct = profile.get(fn, 0.0)
        candidates = stack.get(fn, 0) + helper.get(fn, 0)
        rows.append({
            "function": fn,
            "self_pct": round(self_pct, 4),
            "stack_rewrites": stack.get(fn, 0),
            "helper_candidates": helper.get(fn, 0),
            "candidates": candidates,
            "self_pct_x_candidates": round(self_pct * candidates, 4),
        })
    rows.sort(key=lambda r: (r["self_pct"], r["candidates"], r["function"]),
              reverse=True)
    return rows


def _self_test() -> int:
    sample = """\
Overhead  Shared Object  Symbol
1.55%     /x/lib.so      dispatch_common
0.10%     /x/lib.so      L_6F1422B0
1.52%     /x/lib.so      _mm_movemask_epi8(char vector[16])
"""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "flat.txt"
        p.write_text(sample, encoding="utf-8")
        got = load_profile(p)
    checks = [
        ("dispatch_common", abs(got.get("dispatch_common", -1) - 1.55) < 1e-9),
        ("L symbol", abs(got.get("L_6F1422B0", -1) - 0.10) < 1e-9),
        ("symbol with spaces", "_mm_movemask_epi8(char vector[16])" in got),
    ]
    failed = [name for name, ok in checks if not ok]
    if failed:
        print("state_boundary_hot_rank self-test: FAIL: " + ", ".join(failed),
              file=sys.stderr)
        return 1
    print("state_boundary_hot_rank self-test: OK")
    return 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--file", action="append", default=[],
                    help="generated C file; repeatable; default all closed chunks")
    ap.add_argument("--profile", default=str(DEFAULT_PROFILE))
    ap.add_argument("--call-effects",
                    help="call_exit_flags.py JSON; rank only entry/exit-proven stack rewrites")
    ap.add_argument("--trust-exit-map", action="store_true",
                    help="include epilogue rewrites from --call-effects; closure must be proven")
    ap.add_argument("--report", help="write JSON report")
    ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)

    if args.self_test:
        return _self_test()

    profile_path = Path(args.profile)
    if not profile_path.is_file():
        ap.error(f"profile not found: {profile_path}")
    profile = load_profile(profile_path)
    exit_zero = None
    entry_reads = None
    exit_needed = None
    if args.call_effects:
        ce_path = Path(args.call_effects)
        if not ce_path.is_file():
            ap.error(f"call-effects map not found: {ce_path}")
        exit_zero, exit_needed, entry_reads = sbf._load_call_effects(ce_path)

    if args.file:
        paths = [Path(p) for p in args.file]
        for p in paths:
            if not p.is_file():
                ap.error(f"not a file: {p}")
    else:
        paths = sorted(GAME_DIR.glob("game_closed_*.c"))
    if not paths:
        ap.error("no generated C files found")

    stack, helper, stack_skipped, helper_skipped = collect(
        paths, exit_zero=exit_zero, entry_reads=entry_reads,
        exit_needed=exit_needed, trust_exit_map=args.trust_exit_map,
    )
    rows = rank(stack, helper, profile)
    out = {
        "tool": "state_boundary_hot_rank",
        "mode": "report-only"
                + ("+entry-gate" if entry_reads is not None else "")
                + ("+trusted-exit" if args.trust_exit_map else ""),
        "call_effects": args.call_effects,
        "profile": str(profile_path),
        "files": [str(p) for p in paths],
        "summary": {
            "files": len(paths),
            "functions_with_candidates": len(rows),
            "stack_rewrites": sum(stack.values()),
            "helper_candidates": sum(helper.values()),
            "stack_skipped": sum(stack_skipped.values()),
            "helper_skipped": dict(helper_skipped),
        },
        "top": rows[:args.top],
    }
    if args.report:
        Path(args.report).parent.mkdir(parents=True, exist_ok=True)
        Path(args.report).write_text(
            json.dumps(out, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    print(json.dumps(out["summary"], ensure_ascii=False))
    for r in rows[:args.top]:
        print(
            f"{r['function']:<16} self={r['self_pct']:6.2f}% "
            f"stack={r['stack_rewrites']:3d} helper={r['helper_candidates']:3d} "
            f"score={r['self_pct_x_candidates']:7.2f}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

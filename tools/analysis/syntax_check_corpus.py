#!/usr/bin/env python3
"""Syntax-check a transformed corpus chunk directory with the NDK clang.

Used to prove that the `gpr_local` pass only emits well-formed C: every
output chunk of the full corpus is parsed with the same target and the same
headers the product build uses.  The 2026-12-08 overlay predates the current
`direct_call.h`, so an analysis-only prologue defines the one macro the old
overlay still references; that prologue is not used by any shipped build.

Exit code 0 when every chunk parses, 1 when at least one fails.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def check_one(clang: str, args: list[str], path: Path) -> tuple[str, int, str]:
    proc = subprocess.run([clang, *args, str(path)],
                          capture_output=True, text=True,
                          encoding="utf-8", errors="replace")
    err = proc.stderr
    # Keep only the actual error lines; warnings are suppressed with -w.
    lines = [ln for ln in err.splitlines() if ": error:" in ln]
    return path.name, proc.returncode, "\n".join(lines[:5])


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out-dir", default="build/tmp_gpr_all/out")
    ap.add_argument("--clang", required=True)
    ap.add_argument("--prologue", default="build/tmp_gpr_all/prologue.h")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--json", default="")
    args = ap.parse_args(argv)

    out_dir = ROOT / args.out_dir
    files = sorted(out_dir.glob("*.c"))
    if not files:
        print(f"no chunks under {out_dir}")
        return 1
    clang_args = [
        "--target=aarch64-none-linux-android26",
        "-fsyntax-only", "-x", "c", "-w",
        # The 2026-12-08 overlay predates the current helper headers: the
        # `wc3_clean_L_*` calls have no visible prototype and WC3_DIRECT_CALL_
        # CLEAN_ALWAYS is gone.  Both are warnings in the old product build, so
        # demote them here; the current overlay declares them normally.
        "-Wno-implicit-function-declaration",
        "-Wno-implicit-int",
        # game_seed_0034.c of the same stale overlay uses the W3L latency knob
        # that the current headers expect from CMake.  The failure reproduces
        # on the untouched input chunk, so it is an overlay-age artefact, not
        # a pass regression; pin the product default for the check.
        "-DWC3_W3L_LATENCY=100",
        "-include", str((ROOT / args.prologue).resolve()),
        "-I", str((ROOT / "runtime/cpu").resolve()),
        "-I", str((ROOT / "runtime/guest").resolve()),
    ]
    failed: list[dict] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(check_one, args.clang, clang_args, f)
                   for f in files]
        for i, fut in enumerate(concurrent.futures.as_completed(futures), 1):
            name, rc, err = fut.result()
            if rc != 0:
                failed.append({"file": name, "rc": rc, "errors": err})
                print(f"FAIL {name}\n  {err.splitlines()[0] if err else '(no error line)'}")
            if i % 25 == 0 or i == len(files):
                print(f".. {i}/{len(files)} checked, {len(failed)} failed", flush=True)

    record = {
        "schema": 1,
        "tool": "syntax_check_corpus",
        "out_dir": args.out_dir,
        "files": len(files),
        "failed": len(failed),
        "failures": failed,
    }
    if args.json:
        (ROOT / args.json).write_text(json.dumps(record, indent=2) + "\n",
                                      encoding="utf-8")
    print(f"DONE files={len(files)} failed={len(failed)}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Compile one lifted translation unit with variant flags and count A64.

Used for measured optimization upper bounds: the same hot TU is compiled with
the product flags and with one extra variant (for example identity guest-base
addressing), then the disassembled instruction counts are compared per symbol.

Usage::

    python tools/analysis/measure_a64.py --src build/tmp_gpr_pass_fix/hot.c
    python tools/analysis/measure_a64.py --src ... --include-first build/tmp_identity_inc
"""
from __future__ import annotations

import argparse
import json
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import line_attribution as la  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, required=True)
    ap.add_argument("--include-first", type=Path)
    ap.add_argument("--extra", action="append", default=[])
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)

    flags = list(la.CFLAGS)
    if args.include_first:
        flags = ["-I", str(args.include_first)] + flags
    flags += args.extra

    with tempfile.TemporaryDirectory(prefix="wc3_a64_") as tmp:
        tmp = Path(tmp)
        obj = tmp / "tu.o"
        out = la.run([str(la.CLANG), *flags, "-c", str(args.src), "-o", str(obj)])
        if out.returncode != 0:
            sys.stderr.write(out.stderr[-4000:])
            return 2
        so = tmp / "tu.so"
        out = la.run([str(la.CLANG), la.TARGET, "-fuse-ld=lld", "-shared",
                      "-o", str(so), str(obj)])
        if out.returncode != 0:
            sys.stderr.write(out.stderr[-4000:])
            return 2
        funcs = la.disassemble(so)
        per = {name: len(ins) for name, ins in funcs.items()
               if name.startswith("L_")}
    total = sum(per.values())
    print(f"functions={len(per)} a64={total}")
    if args.json:
        args.json.write_text(json.dumps({"total": total, "functions": per},
                                        indent=1) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

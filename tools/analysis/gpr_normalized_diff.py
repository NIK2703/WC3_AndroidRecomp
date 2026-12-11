#!/usr/bin/env python3
"""Normalised diff between two gpr_local outputs.

Removes every register write-back token (`c->X = X;`) and collapses the
`{ <empty after token removal> return; }` wrapper back to `return;`, then
compares the two trees.  The complete SET16 fix must differ from the
SET8L/SET8H-only output only by write-backs; anything else is a rewrite change
that needs review.

Usage:
  python tools/analysis/gpr_normalized_diff.py DIR_A DIR_B [--report FILE]
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

GPRS = "eax|ecx|edx|ebx|esi|edi|ebp"
TOKEN_RE = re.compile(r"c\s*->\s*(" + GPRS + r")\s*=\s*\1\s*;")
WRAP_RE = re.compile(r"\{\s*return;\s*\}")


def normalise(text: str) -> str:
    text = TOKEN_RE.sub("", text)
    text = WRAP_RE.sub("return;", text)
    # Token removal can leave doubled spaces / space before '}' on a line.
    text = re.sub(r"[ \t]+(?=\n)", "", text)
    text = re.sub(r"[ \t]{2,}", " ", text)
    # A removed token or a wrapped return can leave an empty line behind.
    # Blank lines carry no meaning in the generated C, so drop them.
    text = "\n".join(line for line in text.splitlines() if line.strip())
    return text


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("a", type=Path)
    parser.add_argument("b", type=Path)
    parser.add_argument("--report", type=Path, default=None)
    args = parser.parse_args(argv)

    files = sorted(p.name for p in args.a.glob("*.c"))
    missing = [name for name in files if not (args.b / name).exists()]
    changed: list[str] = []
    for name in files:
        left = normalise((args.a / name).read_text(encoding="utf-8",
                                                   errors="replace"))
        right = normalise((args.b / name).read_text(encoding="utf-8",
                                                    errors="replace"))
        if left != right:
            changed.append(name)

    report = {
        "a": str(args.a),
        "b": str(args.b),
        "files": len(files),
        "missing_in_b": missing,
        "changed_after_normalisation": len(changed),
        "changed_files": changed[:40],
    }
    text = json.dumps(report, indent=2)
    print(text)
    if args.report:
        args.report.write_text(text + "\n", encoding="utf-8")
    return 0 if not missing and not changed else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

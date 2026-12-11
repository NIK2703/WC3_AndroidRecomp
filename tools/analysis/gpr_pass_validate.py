#!/usr/bin/env python3
"""Validate the gpr_local pass output against its input corpus.

The pass rewrites generated C, so the one invariant that must hold is the
guest instruction stream: every function must keep exactly the same set of
`/* VA: insn */` comments, and no function may appear or disappear.  This is
a cheap, evidence-based checksum on top of the compiler smoke test.

Usage::

    python tools/analysis/gpr_pass_validate.py \
        --corpus build/android_app/release/cmake/patch-overlay \
        --out build/tmp_gpr_all/out
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import line_attribution as la  # noqa: E402


def functions(path: Path) -> dict[str, list[str]]:
    """Function name -> sorted guest instruction addresses (multiplicity kept)."""
    out: dict[str, list[str]] = {}
    current: str | None = None
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = la.DEF_LINE.match(line)
        if m:
            current = m.group(1)
            out[current] = []
            continue
        c = la.COMMENT.search(line)
        if c and current is not None:
            out[current].append(c.group(1))
    for name in out:
        out[name] = sorted(out[name])
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args(argv)

    files = sorted(args.corpus.glob("*/*.c"))
    bad = 0
    missing = 0
    changed = 0
    funcs = 0
    for src in files:
        dst = args.out / src.name
        if not dst.is_file():
            missing += 1
            print(f"MISSING {src.name}")
            continue
        a = functions(src)
        b = functions(dst)
        funcs += len(a)
        if set(a) != set(b):
            changed += 1
            only_a = sorted(set(a) - set(b))[:3]
            only_b = sorted(set(b) - set(a))[:3]
            print(f"FUNCSET {src.name} only-in={only_a} only-out={only_b}")
            continue
        diff = [name for name in a if a[name] != b[name]]
        if diff:
            bad += 1
            name = diff[0]
            print(f"VA {src.name} {name} in={len(a[name])} out={len(b[name])}")
    print(f"files={len(files)} functions={funcs} "
          f"changed_sets={changed} va_diffs={bad} missing={missing}")
    return 1 if (bad or changed or missing) else 0


if __name__ == "__main__":
    raise SystemExit(main())

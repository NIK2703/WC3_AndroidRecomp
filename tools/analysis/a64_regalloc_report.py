"""Aggregate the block-profile fallback census emitted by XRA_REGALLOC_REPORT.

The text emitter's linear allocator is all-or-nothing per block: one
instruction it cannot lower sends the whole block back to the stack profile,
where every IR value round-trips through an sp slot.  With the environment
variable set, the emitter writes one line per rejected block to stderr:

    RA <symbol> b<block> insts<IR insns> vals<values> <reason> <op id>

This tool groups those lines by reason and by op, weighted by the block's IR
instruction count (a 1,700-instruction straight-line block costs far more than
a rejected 3-instruction block), and lists the worst affected functions.

Usage:
    XRA_REGALLOC_REPORT=1 x86aot_s1emit ... 2> report.log
    python tools/analysis/a64_regalloc_report.py report.log \
        --ir-header "E:/projects/x86toARM64_static recompiler/src/ir/ir.h"

The op id is only meaningful when the header of the exact emitter build is
supplied; without it the tool still reports reasons and instructions.
"""

from __future__ import annotations

import argparse
import collections
import re
import sys
from pathlib import Path

LINE_RE = re.compile(
    r"^RA (\S+) b(\d+) insts(\d+) vals(\d+) (\S+) (-?\d+)")
ENUM_RE = re.compile(r"^\s*(k[A-Za-z0-9_]+)\s*(?:=\s*\d+)?,\s*$", re.M)


def op_names(header: Path) -> list[str]:
    text = header.read_text(encoding="utf-8", errors="replace")
    start = text.find("enum class Op :")
    if start < 0:
        return []
    end = text.find("};", start)
    names = [m.group(1) for m in ENUM_RE.finditer(text[start:end])]
    return names


def read_log(path: Path) -> str:
    raw = path.read_bytes()
    if raw[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return raw.decode("utf-16-le" if raw[:2] == b"\xff\xfe" else "utf-16-be",
                          errors="replace")
    return raw.decode("utf-8", errors="replace")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--ir-header", type=Path, default=None)
    parser.add_argument("--top", type=int, default=12)
    args = parser.parse_args(argv)

    names = op_names(args.ir_header) if args.ir_header else []

    rows = []
    for line in read_log(args.log).splitlines():
        m = LINE_RE.match(line)
        if m:
            rows.append((m.group(1), int(m.group(2)), int(m.group(3)),
                         int(m.group(4)), m.group(5), int(m.group(6))))
    if not rows:
        print("no RA lines found", file=sys.stderr)
        return 1

    blocks = collections.Counter()
    insts = collections.Counter()
    fns = collections.defaultdict(set)
    for fn, _, ni, _, why, _ in rows:
        blocks[why] += 1
        insts[why] += ni
        fns[why].add(fn)
    print(f"rejected blocks {len(rows)}")
    print(f"{'reason':<16}{'blocks':>8}{'insts':>10}{'fns':>8}")
    for why, count in insts.most_common():
        print(f"{why:<16}{blocks[why]:>8}{count:>10}{len(fns[why]):>8}")

    def label(op: int) -> str:
        return names[op] if 0 <= op < len(names) else str(op)

    ops = collections.Counter()
    for _, _, ni, _, why, op in rows:
        if why.startswith("op-"):
            ops[(why, op)] += ni
    print("\nop distribution (block IR insns):")
    for (why, op), count in ops.most_common(15):
        print(f"  {why:<16}{label(op):<24}{count:>9}")

    per_fn = collections.Counter()
    for fn, _, ni, _, _, _ in rows:
        per_fn[fn] += ni
    print(f"\nworst functions by rejected block IR insns:")
    for fn, count in per_fn.most_common(args.top):
        print(f"  {fn} {count}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

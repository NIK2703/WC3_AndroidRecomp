#!/usr/bin/env python3
"""fncmp_asm_check.py - run the stack-traffic passes over the emitted asm text.

The disassembly loses block labels, and the emitter's passes treat every label
as a region boundary, so a rules replay over the binary overstates what the
passes could still remove.  This probe reads the real emitted text
(`build/a64-full/asm/split/*.s`), keeps the labels, and replays the rules.

Reported per mode:
  old   `forward_stack_spill_reloads` as committed before the relaxation:
        one reader per slot, any mention of the source register stops it
  new   the region form: every in-region reader is forwarded, only a write to
        the source register makes it stale

Both keep the label/branch/frame region rule, the call rule, the escape rule
and the width rule.

Usage:
  python tools/analysis/fncmp_asm_check.py --top 200
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

FUNC_RE = re.compile(r"^L_([0-9A-Fa-f]{8}):\s*$")
STORE_RE = re.compile(r"^    (str) (w\d+), \[sp(?:, #(\d+))?\]\s*$")
LOAD_RE = re.compile(r"^    (ldr) (w\d+), \[sp(?:, #(\d+))?\]\s*$")
XSTORE_RE = re.compile(r"^    (str) (x\d+|lr), \[sp(?:, #(\d+))?\]\s*$")
XLOAD_RE = re.compile(r"^    (ldr) (x\d+|lr), \[sp(?:, #(\d+))?\]\s*$")
MOV_RE = re.compile(r"^    mov (w\d+), (w\d+)\s*$")
TOKEN_RE = re.compile(r"^\s+([a-z][a-z0-9._]*)")

NO_DST = {
    "cmp", "cmn", "tst", "prfm", "brk", "ret", "b", "br", "cbz", "cbnz",
    "tbz", "tbnz", "stp", "stxp", "stlxp", "nop", "dmb", "dsb", "isb", "sev",
    "yield", "wfi", "wfe",
}


def is_branch(tok: str) -> bool:
    if tok in ("bl", "blr"):
        return False
    return tok in ("b", "br", "ret", "cbz", "cbnz", "tbz", "tbnz") or \
        (len(tok) > 2 and tok[0] == "b" and tok[1] == ".")


def first_operand(line: str) -> str:
    body = line.strip()
    parts = body.split(None, 1)
    if len(parts) < 2:
        return ""
    return parts[1].split(",")[0].strip().split()[0]


def writes_gpr(line: str, number: str) -> bool:
    m = TOKEN_RE.match(line)
    if not m:
        return False
    tok = m.group(1)
    if tok in ("bl", "blr"):
        return True
    if tok in NO_DST or tok.startswith("str") or tok.startswith("stur") or \
            tok.startswith("stlr") or (len(tok) > 2 and tok[0] == "b" and
                                       tok[1] == "."):
        return False
    dst = first_operand(line)
    return dst == "w" + number or dst == "x" + number


def mentions_gpr(line: str, number: str) -> bool:
    return re.search(r"\b[wx]%s\b" % re.escape(number), line) is not None


class Access:
    __slots__ = ("line", "run", "is_store", "name", "number", "offset", "width")

    def __init__(self, line, run, is_store, name, number, offset, width):
        self.line, self.run, self.is_store = line, run, is_store
        self.name, self.number, self.offset = name, number, offset
        self.width = width


def parse(lines):
    acc = []
    run = 0
    for i, line in enumerate(lines):
        s = line.strip()
        if not s or s.startswith("//") or s.startswith("."):
            continue
        if s.endswith(":") and not s.startswith("    "):
            run += 1  # a block label is an entry point
            continue
        if "sp" in line:
            m = STORE_RE.match(line) or LOAD_RE.match(line) or \
                XSTORE_RE.match(line) or XLOAD_RE.match(line)
            if not m:
                if re.match(r"^    (sub|add) sp, sp, #\d+\s*$", line):
                    run += 1
                    continue
                return None  # the pass keeps the whole function
            is_store = m.group(1) == "str"
            name = m.group(2)
            offset = int(m.group(3) or 0)
            number = name[1:] if name[0] == "w" else None
            width = 4 if name[0] == "w" else 8
            acc.append(Access(i, run, is_store, name, number, offset, width))
        m = TOKEN_RE.match(line)
        if m and is_branch(m.group(1)):
            run += 1
    return acc


def forward(acc, lines, mode: str):
    fwd = [None] * len(acc)
    for li, load in enumerate(acc):
        if load.is_store or load.name[0] != "w" or load.number is None:
            continue
        owner = None
        for k in range(li - 1, -1, -1):
            e = acc[k]
            if e.run != load.run:
                break
            if e.offset == load.offset:
                owner = k
                break
        if owner is None:
            continue
        st = acc[owner]
        if not st.is_store or st.name[0] != "w" or st.number is None:
            continue
        stale = False
        for k in range(st.line + 1, load.line):
            if mode == "old":
                if lines[k].strip().startswith("bl") or \
                        mentions_gpr(lines[k], st.number):
                    stale = True
                    break
            elif writes_gpr(lines[k], st.number):
                stale = True
                break
        if not stale:
            fwd[li] = st.name
    drop = set()
    for si, st in enumerate(acc):
        if not st.is_store or st.name[0] != "w" or st.number is None:
            continue
        if mode == "old":
            reader = None
            for k in range(si + 1, len(acc)):
                if acc[k].offset == st.offset:
                    reader = k
                    break
            if reader is None or acc[reader].is_store or fwd[reader] is None:
                continue
            if any(not acc[k].is_store and acc[k].offset == st.offset
                   for k in range(reader + 1, len(acc))):
                continue
            drop.add(st.line)
            continue
        readers = forwarded = 0
        for k in range(si + 1, len(acc)):
            e = acc[k]
            if e.offset != st.offset:
                continue
            if e.is_store:
                break
            readers += 1
            if fwd[k] is not None:
                forwarded += 1
        if readers and readers == forwarded:
            drop.add(st.line)
    movs = {}
    for li, load in enumerate(acc):
        if fwd[li] is None:
            continue
        if fwd[li] == load.name:
            drop.add(load.line)
        else:
            movs[load.line] = (load.name, fwd[li])
    return drop, movs


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--top", type=int, default=200)
    ap.add_argument("--asm-dir", type=Path,
                    default=Path("build/a64-full/asm/split"))
    ap.add_argument("--indeg", type=Path,
                    default=Path(r"C:\Users\Nikita\AppData\Local\Temp\opencode\game_indeg.json"))
    args = ap.parse_args()

    ind = json.loads(args.indeg.read_text())["indegree"]
    want = {int(k, 16) for k, _ in
            sorted(ind.items(), key=lambda kv: -kv[1])[:args.top]}
    texts = {}
    for path in sorted(args.asm_dir.glob("*.s")):
        current = None
        keep = False
        with path.open("r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = FUNC_RE.match(line)
                if m:
                    current = int(m.group(1), 16)
                    keep = current in want and current not in texts
                    if keep:
                        texts[current] = []
                    continue
                if keep:
                    texts[current].append(line)
        print("scanned %s, have %d/%d functions" %
              (path.name, len(texts), len(want)), flush=True)
        if len(texts) == len(want):
            break

    tot = Counter()
    for va, lines in texts.items():
        tot["ins"] += sum(1 for l in lines
                          if l.startswith("    ") and not l.startswith("    ."))
        acc = parse(lines)
        if acc is None:
            tot["bail"] += 1
            continue
        for mode in ("old", "new"):
            drop, movs = forward(acc, lines, mode)
            tot[mode + "_drop"] += len(drop)
            tot[mode + "_mov"] += len(movs)
        tot["movalready"] += sum(1 for l in lines if MOV_RE.match(l))
    ins = max(tot["ins"], 1)
    print("\nfunctions=%d bailed=%d instructions=%d" %
          (len(texts), tot["bail"], tot["ins"]))
    print("existing `mov wD, wS` lines: %d (%.1f%%)" %
          (tot["movalready"], 100.0 * tot["movalready"] / ins))
    for mode in ("old", "new"):
        print("%s rules: drop=%d (%.2f%%)  rewrite-to-mov=%d (%.2f%%)" %
              (mode, tot[mode + "_drop"], 100.0 * tot[mode + "_drop"] / ins,
               tot[mode + "_mov"], 100.0 * tot[mode + "_mov"] / ins))

    # What is left for a register allocator: single-def/single-use slots, and
    # why the value cannot simply stay in the register that produced it.
    census = Counter()
    for va, lines in texts.items():
        acc = parse(lines)
        if acc is None:
            continue
        stores = Counter()
        loads = Counter()
        first_store = {}
        reader = {}
        for a in acc:
            if a.is_store:
                stores[a.offset] += 1
                first_store.setdefault(a.offset, a)
            else:
                loads[a.offset] += 1
                reader.setdefault(a.offset, a)
        for offset, n_store in stores.items():
            if n_store != 1 or loads.get(offset) != 1:
                continue
            st = first_store[offset]
            rd = reader[offset]
            census["single_use"] += 1
            census["ins"] += 2
            narrow = st.width == 4
            census["single_use_w" if narrow else "single_use_x"] += 1
            if st.run != rd.run:
                census["cross_block"] += 1
                continue
            census["same_block"] += 1
            census["same_block_ins"] += 2
            call = rewrite = False
            for k in range(st.line + 1, rd.line):
                line = lines[k]
                if line.strip().startswith("bl"):
                    call = True
                if st.number is not None and writes_gpr(line, st.number):
                    rewrite = True
            if call:
                census["blocked_call"] += 1
            elif rewrite:
                census["blocked_rewrite"] += 1
            elif narrow:
                census["free"] += 1
            else:
                census["free_x"] += 1
    print("\nsingle-def/single-use slots: %d values, %d instructions (%.1f%%)" %
          (census["single_use"], census["ins"], 100.0 * census["ins"] / ins))
    print("  word slots (w registers)             : %d" % census["single_use_w"])
    print("  wide slots (x registers / saved LR)  : %d" % census["single_use_x"])
    print("  store and load in the same block      : %d (%.1f%% of all)" %
          (census["same_block"], 100.0 * census["same_block_ins"] / ins))
    print("    a call sits between store and load  : %d" % census["blocked_call"])
    print("    the source register is rewritten    : %d" % census["blocked_rewrite"])
    print("    word value still in its register    : %d (forwarding took it)" %
          census["free"])
    print("    wide value still in its register    : %d (forwarding keeps x)" %
          census["free_x"])
    print("  store and load in different blocks    : %d" % census["cross_block"])
    return 0


if __name__ == "__main__":
    sys.exit(main())

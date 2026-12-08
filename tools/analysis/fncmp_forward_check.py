#!/usr/bin/env python3
"""fncmp_forward_check.py - replay the emitter's stack-spill forwarding rules.

Two rule sets are measured over the disassembly of the built binary:

  old   the single-observer form (`forward_stack_spill_reloads` before the
        relaxation): one reader per slot, any mention of the source register
        between the store and the reader stops the forward
  new   the region form now implemented in a64_text.cpp: every in-region
        reader is forwarded, only a *write* to the source register makes it
        stale, and the store goes once no reader is left

Both keep the same region, call, escape and width rules, so the difference is
exactly what the change buys on real code.
"""
from __future__ import annotations

import argparse
import json
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fncmp  # noqa: E402

ARM64_OP_MEM = 3

NO_DST = {
    "cmp", "cmn", "tst", "prfm", "brk", "ret", "b", "br", "cbz", "cbnz",
    "tbz", "tbnz", "stp", "stxp", "stlxp", "nop", "dmb", "dsb", "isb", "sev",
    "yield", "wfi", "wfe",
}


def writes_gpr(insn, number: int) -> bool:
    """Mirror text_writes_numbered_gpr on the disassembly."""
    tok = insn.mnemonic
    if tok in ("bl", "blr"):
        return True
    if tok in NO_DST or tok.startswith("str") or tok.startswith("stur") \
            or tok.startswith("stlr") or (len(tok) > 2 and tok[0] == "b"
                                          and tok[1] == "."):
        return False
    dst = insn.op_str.split(",", 1)[0].strip().split(" ")[0]
    if len(dst) < 2 or dst[0] not in "wx" or not dst[1:].isdigit():
        return False
    return int(dst[1:]) == number


def plain_access(insn):
    mn = insn.mnemonic
    if mn not in ("ldr", "str", "ldur", "stur"):
        return None
    if "!" in insn.op_str or "],#" in insn.op_str.replace(" ", ""):
        return "unknown"
    for op in insn.operands:
        if op.type == ARM64_OP_MEM:
            if insn.reg_name(op.mem.base) != "sp":
                return "unknown"
            reg = insn.op_str.split(",", 1)[0].strip()
            if reg in ("wzr", "xzr"):
                num = None
            elif reg[1:].isdigit() and int(reg[1:]) <= 30:
                num = int(reg[1:])
            else:
                return "unknown"
            width = 4 if reg[0] == "w" else 8
            return (mn.startswith("str"), reg, num, op.mem.disp, width)
    return None


class Access:
    __slots__ = ("line", "run", "is_store", "name", "number", "offset", "width")

    def __init__(self, line, run, is_store, name, number, offset, width):
        self.line, self.run, self.is_store = line, run, is_store
        self.name, self.number = name, number
        self.offset, self.width = offset, width


def parse(insns):
    targets = set()
    for insn in insns:
        tok = insn.mnemonic
        if tok in ("b", "br", "ret", "cbz", "cbnz", "tbz", "tbnz") or \
                (len(tok) > 2 and tok[0] == "b" and tok[1] == "."):
            for op in insn.operands:
                if op.type == 2:
                    targets.add(op.imm)
    acc = []
    run = 0
    for i, insn in enumerate(insns):
        if i and insn.address in targets:
            run += 1
        mn = insn.mnemonic
        if "sp" in insn.op_str:
            if mn in ("sub", "add") and insn.op_str.startswith("sp, sp, #"):
                run += 1
            else:
                a = plain_access(insn)
                if a is None or a == "unknown":
                    return None, None  # the pass bails on the whole function
        a = plain_access(insn)
        if a and a != "unknown":
            acc.append(Access(i, run, a[0], a[1], a[2], a[3], a[4]))
        tok = mn
        if (tok not in ("bl", "blr")) and (
                tok in ("b", "br", "ret", "cbz", "cbnz", "tbz", "tbnz", "brk")
                or (len(tok) > 2 and tok[0] == "b" and tok[1] == ".")):
            run += 1
    return acc, insns


def forward(acc, insns, mode: str):
    """Return (dropped lines, replaced lines, forward_from list)."""
    fwd = [None] * len(acc)
    for li, load in enumerate(acc):
        if load.is_store or load.name[:1] != "w" or load.number is None \
                or load.width != 4:
            continue
        owner = None
        for k in range(li - 1, -1, -1):
            e = acc[k]
            if e.run != load.run:
                break
            if e.offset < load.offset + load.width and \
                    load.offset < e.offset + e.width:
                owner = k
                break
        if owner is None:
            continue
        st = acc[owner]
        if not st.is_store or st.name[:1] != "w" or st.number is None \
                or st.offset != load.offset or st.width != load.width:
            continue
        stale = False
        for k in range(st.line + 1, load.line):
            if mode == "old":
                if insns[k].mnemonic in ("bl", "blr") or \
                        mentions_any(insns[k], st.number):
                    stale = True
                    break
            else:
                if writes_gpr(insns[k], st.number):
                    stale = True
                    break
        if stale:
            continue
        fwd[li] = st.name
    drop = set()
    for si, st in enumerate(acc):
        if not st.is_store or st.name[:1] != "w" or st.number is None:
            continue
        if mode == "old":
            reader = None
            for k in range(si + 1, len(acc)):
                e = acc[k]
                if e.offset < st.offset + st.width and \
                        st.offset < e.offset + e.width:
                    reader = k
                    break
            if reader is None or acc[reader].is_store or \
                    fwd[reader] is None:
                continue
            if any(not acc[k].is_store and acc[k].offset < st.offset + st.width
                   and st.offset < acc[k].offset + acc[k].width
                   for k in range(reader + 1, len(acc))):
                continue
            drop.add(st.line)
            continue
        begin, end = st.offset, st.offset + st.width
        readers = forwarded = 0
        reshaped = False
        for k in range(si + 1, len(acc)):
            e = acc[k]
            overlaps = e.offset < end and begin < e.offset + e.width
            if e.is_store:
                if not overlaps:
                    continue
                if e.offset == st.offset and e.width == st.width:
                    break
                reshaped = True
                break
            if not overlaps:
                continue
            readers += 1
            if fwd[k] is not None:
                forwarded += 1
        if not reshaped and readers and readers == forwarded:
            drop.add(st.line)
    replace = {}
    for li, load in enumerate(acc):
        if fwd[li] is None:
            continue
        if fwd[li] == load.name:
            drop.add(load.line)
        else:
            replace[load.line] = (load.name, fwd[li])
    return drop, replace


def mentions_any(insn, number: int) -> bool:
    import re
    return any(t in ("w%d" % number, "x%d" % number)
               for t in re.findall(r"\b[wx]\d+\b", insn.op_str))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--top", type=int, default=400)
    ap.add_argument("--indeg", type=Path,
                    default=Path(r"C:\Users\Nikita\AppData\Local\Temp\opencode\game_indeg.json"))
    ap.add_argument("--new-so", default=str(fncmp.DEFAULT_NEW))
    args = ap.parse_args()

    new = fncmp.Elf64(Path(args.new_so))
    syms = fncmp.load_symbols(Path(args.new_so))
    ind = json.loads(args.indeg.read_text())["indegree"]
    vas = [int(k, 16) for k, _ in
           sorted(ind.items(), key=lambda kv: -kv[1])[:args.top]]
    tot = Counter()
    for va in vas:
        if va not in syms:
            continue
        a, s = syms[va]
        ins = fncmp.decode_a64(new, a, s, 40000)
        if not ins:
            continue
        acc, _ = parse(ins)
        if acc is None:
            tot["bail"] += 1
            continue
        tot["ins"] += len(ins)
        tot["funcs"] += 1
        for mode in ("old", "new"):
            drop, replace = forward(acc, ins, mode)
            # what remains after the later copy-folding pass depends on
            # liveness, so count only what the pass itself guarantees
            tot[mode + "_lines"] += len(drop)
            tot[mode + "_movs"] += len(replace)
    ins_total = max(tot["ins"], 1)
    for mode in ("old", "new"):
        print("%s: dropped=%d rewritten_to_mov=%d  (%.1f%% of instructions "
              "already gone, %d more become folds)" %
              (mode, tot[mode + "_lines"], tot[mode + "_movs"],
               100.0 * tot[mode + "_lines"] / ins_total, tot[mode + "_movs"]))
    print("functions=%d bailed=%d instructions=%d" %
          (tot["funcs"], tot["bail"], tot["ins"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())

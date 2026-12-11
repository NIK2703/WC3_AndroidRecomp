#!/usr/bin/env python3
"""fncmp_bloat.py - attribute emitted AArch64 instructions to bloat sources.

Reads the two built .so files only (no emitter, no build).  For a sample of
guest functions it classifies every emitted instruction into a small set of
buckets and counts the local patterns that the emitter's own optimization
flags are meant to remove.

Buckets:
  guest      access through x27 (guest image), the work the guest asked for
  hoststack  [sp,#...] frame-slot traffic
  flags      w14 flag-image construction and NZCV helpers
  parity     adr x9 / parity-table byte loads
  branch     control flow
  mem-other  other memory traffic
  arith      the rest

Patterns (each maps to an emitter pass):
  redundant_load   str [sp,#k] then ldr of the same slot within 3 insns
                   -> redundant stack-load elision
  dead_store       str [sp,#k] overwritten before any load in the block
                   -> dead stack-store elision
  const_spill      mov wT,#imm then str wT,[sp,#k]
                   -> immediate folding / copy coalescing
  imm_via_reg      mov wT,#imm then add/sub wD,wS,wT
                   -> immediate folding
  movcopy          mov wD,wS
                   -> copy coalescing
  fallthrough_br   b <next instruction>
                   -> fall-through branch elision
  parity_adr       adr x9,<table> emitted more than once per function
                   -> inline parity / parity-adr elision
  guest_addr_pair  adrp+add or movz+movk building a guest address
                   -> address folding

Usage:
  python tools/analysis/fncmp_bloat.py --top 300
  python tools/analysis/fncmp_bloat.py --random 300 --seed 7
  python tools/analysis/fncmp_bloat.py --all --json build/tmp/bloat.json
"""
from __future__ import annotations

import argparse
import json
import random
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fncmp  # noqa: E402
from fncmp import Cs, CS_ARCH_ARM64, CS_MODE_ARM, ARM64_OP_IMM  # noqa: E402

ARM64_OP_MEM = 3  # capstone ARM64_MEM operand type

MAX_INS = 40000
MEM_MN = ("ldr", "str", "ldur", "stur", "ldp", "stp", "ldar", "stlr",
          "cas", "swp", "ldxr", "stxr")


def bucket(insn) -> str:
    mn = insn.mnemonic
    ops = insn.operands
    if mn.startswith(MEM_MN):
        for op in ops:
            if op.type == ARM64_OP_MEM:
                base = insn.reg_name(op.mem.base)
                if base == "sp":
                    return "hoststack"
                if base == "x27":
                    return "guest"
                return "mem-other"
        return "mem-other"
    if mn in ("adr", "ldrb") and "x9" in insn.op_str:
        return "parity"
    if "w14" in insn.op_str or mn in ("msr", "mrs"):
        return "flags"
    if mn.startswith("b") or mn in ("ret", "cbz", "cbnz", "tbz", "tbnz"):
        return "branch"
    return "arith"


def analyze(insns) -> dict:
    b = {"guest": 0, "hoststack": 0, "flags": 0, "parity": 0, "branch": 0,
         "mem-other": 0, "arith": 0}
    pat = {"redundant_load": 0, "dead_store": 0, "const_spill": 0,
           "imm_via_reg": 0, "movcopy": 0, "fallthrough_br": 0,
           "parity_adr": 0, "guest_addr_pair": 0}
    n = len(insns)
    stores = {}      # slot -> index of last store without a load since
    loaded_after = set()
    for i, insn in enumerate(insns):
        mn = insn.mnemonic
        b[bucket(insn)] += 1
        disp = None
        for op in insn.operands:
            if op.type == ARM64_OP_MEM and insn.reg_name(op.mem.base) == "sp":
                disp = op.mem.disp
                break
        if disp is not None:
            if mn.startswith("str") and disp not in loaded_after:
                if disp in stores:
                    pat["dead_store"] += 1
                stores[disp] = i
            elif mn.startswith("ldr"):
                if disp in stores and i - stores[disp] <= 3:
                    pat["redundant_load"] += 1
                loaded_after.add(disp)
                stores.pop(disp, None)
        # const spill / imm via reg
        if mn == "mov" and len(insn.operands) == 2 \
                and insn.operands[0].type == 1 and insn.operands[1].type == ARM64_OP_IMM:
            rd = insn.reg_name(insn.operands[0].reg)
            if i + 1 < n:
                nxt = insns[i + 1]
                nd = None
                for op in nxt.operands:
                    if op.type == ARM64_OP_MEM and nxt.reg_name(op.mem.base) == "sp":
                        nd = op.mem.disp
                        break
                if nd is not None and nxt.mnemonic.startswith("str"):
                    pat["const_spill"] += 1
                if nxt.mnemonic in ("add", "sub") and len(nxt.operands) == 3 \
                        and nxt.operands[2].type == 1 \
                        and nxt.reg_name(nxt.operands[2].reg) == rd:
                    pat["imm_via_reg"] += 1
            # movz+movk or mov+movk guest address
            if i + 1 < n:
                nxt = insns[i + 1]
                if nxt.mnemonic == "movk" and "lsl #16" in nxt.op_str \
                        and nxt.operands and nxt.operands[0].type == 1 \
                        and insn.reg_name(nxt.operands[0].reg) == rd:
                    pat["guest_addr_pair"] += 1
        # movcopy
        if mn == "mov" and len(insn.operands) == 2 \
                and insn.operands[0].type == 1 and insn.operands[1].type == 1:
            pat["movcopy"] += 1
        # fallthrough branch
        if mn == "b" and insn.operands and insn.operands[0].type == ARM64_OP_IMM \
                and i + 1 < n and insn.operands[0].imm == insns[i + 1].address:
            pat["fallthrough_br"] += 1
        if mn == "adr":
            pat["parity_adr"] += 1
    return {"buckets": b, "patterns": pat, "ins": n}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--top", type=int, default=300)
    ap.add_argument("--random", type=int, default=0)
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--indeg", type=Path,
                    default=Path(r"C:\Users\Nikita\AppData\Local\Temp\opencode\game_indeg.json"))
    ap.add_argument("--old-so", default=str(fncmp.DEFAULT_OLD))
    ap.add_argument("--new-so", default=str(fncmp.DEFAULT_NEW))
    ap.add_argument("--json", type=Path)
    ap.add_argument("--top-offenders", type=int, default=15)
    args = ap.parse_args()

    old = fncmp.Elf64(Path(args.old_so))
    new = fncmp.Elf64(Path(args.new_so))
    old_syms = fncmp.load_symbols(Path(args.old_so))
    new_syms = fncmp.load_symbols(Path(args.new_so))
    order = sorted(old_syms)
    pos = {v: i for i, v in enumerate(order)}

    if args.all:
        vas = order
    elif args.random:
        rnd = random.Random(args.seed)
        vas = rnd.sample(order, min(args.random, len(order)))
    else:
        ind = json.loads(args.indeg.read_text())["indegree"]
        vas = [int(k, 16) for k, _ in
               sorted(ind.items(), key=lambda kv: -kv[1])[:args.top]]

    tot = {"guest": 0, "hoststack": 0, "flags": 0, "parity": 0, "branch": 0,
           "mem-other": 0, "arith": 0}
    pat = {"redundant_load": 0, "dead_store": 0, "const_spill": 0,
           "imm_via_reg": 0, "movcopy": 0, "fallthrough_br": 0,
           "parity_adr": 0, "guest_addr_pair": 0}
    ins_total = 0
    rows = []
    for va in vas:
        if va not in new_syms:
            continue
        na, ns = new_syms[va]
        ins = fncmp.decode_a64(new, na, ns, MAX_INS)
        if not ins:
            continue
        a = analyze(ins)
        ins_total += a["ins"]
        for k in tot:
            tot[k] += a["buckets"][k]
        for k in pat:
            pat[k] += a["patterns"][k]
        rows.append((va, a["ins"], a["patterns"]["redundant_load"],
                     a["patterns"]["const_spill"], a["buckets"]["hoststack"]))

    print("functions=%d instructions=%d" % (len(rows), ins_total))
    print("\nbuckets (share of all emitted instructions):")
    for k, v in sorted(tot.items(), key=lambda kv: -kv[1]):
        print("  %-10s %10d  %5.1f%%" % (k, v, 100.0 * v / max(ins_total, 1)))
    print("\nremovable patterns (instruction count, pass that removes it):")
    flags = {
        "redundant_load": "redundant stack-load elision",
        "dead_store": "dead stack-store elision",
        "const_spill": "immediate folding / copy coalescing",
        "imm_via_reg": "immediate folding",
        "movcopy": "copy coalescing",
        "fallthrough_br": "fall-through branch elision",
        "parity_adr": "--inline-parity",
        "guest_addr_pair": "address folding",
    }
    for k, v in sorted(pat.items(), key=lambda kv: -kv[1]):
        print("  %-16s %8d  %5.1f%%  %s" % (k, v, 100.0 * v / max(ins_total, 1),
                                            flags[k]))
    rows.sort(key=lambda r: -(r[1]))
    print("\nbiggest functions (va, insns, redundant_load, const_spill, hoststack):")
    for r in rows[:args.top_offenders]:
        print("  %08X %6d %5d %5d %6d" % r)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(
            {"ins": ins_total, "buckets": tot, "patterns": pat}, indent=1))
        print("\nwrote " + str(args.json))
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""fncmp_scan.py - sweep guest functions and score old-vs-new AArch64 code.

For every function it decodes the old corpus build (release .so, clang -O3) and
the new emitter build (debug .so) over the same guest VA span and reports two
kinds of findings:

  divergence  something the old code does and the new code does not
              (guest global touched, 64-bit/32-bit memory width, guest call)
  cost        emitter inefficiency, i.e. instructions the old clang build does
              not need:
                spillconst  mov wN,#imm immediately stored to a stack slot
                roundtrip   str [sp,#k] and a load of the same slot right after
                immreg      mov wT,#imm then add/sub wD,wS,wT (missed immediate)
                movcopy     register-to-register mov
                frame       prologue frame size

Usage:
    python tools/analysis/fncmp_scan.py --top 200
    python tools/analysis/fncmp_scan.py --all --json build/tmp/fncmp_scan.json
    python tools/analysis/fncmp_scan.py --va-file build/tmp/vs.txt --show 80
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fncmp  # noqa: E402
from fncmp import (Cs, CS_ARCH_ARM64, CS_MODE_ARM, ARM64_OP_IMM,  # noqa: E402
                   classify, counts, guest_consts, guests)

MEM_MN = ("ldr", "str", "ldur", "stur", "ldp", "stp", "ldar", "stlr")
MAX_INS = 60000


def mem_width(insn) -> str | None:
    mn = insn.mnemonic
    if not mn.startswith(MEM_MN):
        return None
    if mn.endswith("b"):
        return "b"
    if mn.endswith("h"):
        return "h"
    ops = insn.operands
    if ops and ops[0].type == 1:
        rn = insn.reg_name(ops[0].reg)
        if rn.startswith("w"):
            return "w"
        if rn.startswith("x"):
            return "x"
        if rn[0] in "sdqv":
            return "fp"
    return "?"


def stack_disp(insn):
    for op in insn.operands:
        if op.type == 3:  # ARM64_OP_MEM
            if insn.reg_name(op.mem.base) == "sp":
                return op.mem.disp
    return None


def metrics(insns) -> dict:
    m = {"ins": len(insns), "mem": {"b": 0, "h": 0, "w": 0, "x": 0, "fp": 0, "?": 0},
         "fp": 0, "spillconst": 0, "roundtrip": 0, "immreg": 0, "movcopy": 0,
         "stackmem": 0, "frame": 0}
    pend_store = None
    for i, insn in enumerate(insns):
        mn = insn.mnemonic
        w = mem_width(insn)
        if w:
            m["mem"][w] += 1
        k = classify(mn)
        if k == "fp":
            m["fp"] += 1
        disp = stack_disp(insn)
        if disp is not None:
            m["stackmem"] += 1
        if i == 0 and mn == "sub" and insn.op_str.startswith("sp, sp, #"):
            try:
                m["frame"] = int(insn.op_str.rsplit("#", 1)[1].rstrip("]"), 0)
            except ValueError:
                pass
        # mov wD, wS
        if mn == "mov" and len(insn.operands) == 2 \
                and insn.operands[0].type == 1 and insn.operands[1].type == 1:
            m["movcopy"] += 1
        # constant spilled to a slot
        if mn == "mov" and len(insn.operands) == 2 \
                and insn.operands[0].type == 1 and insn.operands[1].type == ARM64_OP_IMM:
            rd = insn.reg_name(insn.operands[0].reg)
            if i + 1 < len(insns):
                nxt = insns[i + 1]
                if mem_width(nxt) == "w" and stack_disp(nxt) is not None:
                    ops = nxt.operands
                    if ops and ops[0].type == 1 and insn.reg_name(ops[0].reg) == rd:
                        m["spillconst"] += 1
            # mov wT,#imm ; add/sub wD,wS,wT
            if i + 1 < len(insns):
                nxt = insns[i + 1]
                if nxt.mnemonic in ("add", "sub") and len(nxt.operands) == 3 \
                        and nxt.operands[2].type == 1 \
                        and insn.reg_name(nxt.operands[2].reg) == rd:
                    m["immreg"] += 1
        if disp is not None and mn.startswith("str"):
            pend_store = (i, disp)
        if pend_store is not None and mn.startswith("ldr") and disp is not None \
                and disp == pend_store[1] and i - pend_store[0] <= 3:
            m["roundtrip"] += 1
            pend_store = None
    return m


def scan(vas, old, new, old_syms, new_syms, show):
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    md.detail = True
    old_rev = {a: g for g, (a, s) in old_syms.items()}
    new_rev = {a: g for g, (a, s) in new_syms.items()}
    order = sorted(old_syms)
    pos_of = {v: i for i, v in enumerate(order)}
    rows = []
    for va in vas:
        if va not in old_syms:
            continue
        a, s = old_syms[va]
        old_ins = fncmp.decode_a64(old, a, s, MAX_INS)
        i = pos_of[va]
        span = (order[i + 1] - va) if i + 1 < len(order) else 0x400
        new_ins = []
        if va in new_syms:
            na, ns = new_syms[va]
            new_ins = fncmp.decode_a64(new, na, ns, MAX_INS)
        for g in sorted(gg for gg in new_syms if va < gg < va + span):
            na, ns = new_syms[g]
            new_ins += fncmp.decode_a64(new, na, ns, MAX_INS)
        mo = metrics(old_ins)
        mnn = metrics(new_ins)
        co = sorted(guest_consts(old_ins))
        cn = sorted(guest_consts(new_ins))
        gc_o = sorted(guests(old_ins, old_rev))
        gc_n = sorted(guests(new_ins, new_rev))
        row = {
            "va": "%08X" % va,
            "old_ins": mo["ins"], "new_ins": mnn["ins"],
            "ratio": round(mnn["ins"] / mo["ins"], 2) if mo["ins"] else 0,
            "old": mo, "new": mnn,
            "lost_consts": ["%08X" % c for c in co if c not in cn],
            "lost_callees": ["%08X" % c for c in gc_o if c not in gc_n],
            "width_diff": {k: [mo["mem"][k], mnn["mem"][k]]
                           for k in mo["mem"] if mo["mem"][k] != mnn["mem"][k]},
        }
        rows.append(row)
    rows.sort(key=lambda r: -r["old_ins"])
    tot_o = sum(r["old_ins"] for r in rows) or 1
    tot_n = sum(r["new_ins"] for r in rows) or 1
    print("functions=%d  old_ins=%d  new_ins=%d  ratio=%.2f" %
          (len(rows), tot_o, tot_n, tot_n / tot_o))
    keys = ("spillconst", "roundtrip", "immreg", "movcopy", "stackmem")
    for k in keys:
        so = sum(r["old"][k] for r in rows)
        sn = sum(r["new"][k] for r in rows)
        print("  %-10s old=%8d new=%8d  delta=%+d" % (k, so, sn, sn - so))
    print("  %-10s old=%8d new=%8d" %
          ("frame", sum(r["old"]["frame"] for r in rows),
           sum(r["new"]["frame"] for r in rows)))
    div = [r for r in rows if r["lost_consts"]]
    print("\nlost-const functions: %d/%d" % (len(div), len(rows)))
    print("\n%-10s %6s %6s %5s %s" % ("va", "old", "new", "x", "notes"))
    for r in rows[:show]:
        notes = []
        if r["lost_consts"]:
            notes.append("no consts " + ",".join(r["lost_consts"][:4]))
        if r["new"]["spillconst"]:
            notes.append("spillconst=%d" % r["new"]["spillconst"])
        if r["new"]["roundtrip"]:
            notes.append("rt=%d" % r["new"]["roundtrip"])
        print("%-10s %6d %6d %5.2f %s" %
              (r["va"], r["old_ins"], r["new_ins"], r["ratio"], " ".join(notes)))
    return rows


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--top", type=int, default=200)
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--va-file", type=Path)
    ap.add_argument("--indeg", type=Path,
                    default=Path(r"C:\Users\Nikita\AppData\Local\Temp\opencode\game_indeg.json"))
    ap.add_argument("--old-so", default=str(fncmp.DEFAULT_OLD))
    ap.add_argument("--new-so", default=str(fncmp.DEFAULT_NEW))
    ap.add_argument("--json", type=Path)
    ap.add_argument("--show", type=int, default=40)
    args = ap.parse_args()

    old = fncmp.Elf64(Path(args.old_so))
    new = fncmp.Elf64(Path(args.new_so))
    old_syms = fncmp.load_symbols(Path(args.old_so))
    new_syms = fncmp.load_symbols(Path(args.new_so))

    if args.va_file:
        vas = [int(x.strip(), 16) for x in args.va_file.read_text().split() if x.strip()]
    elif args.all:
        vas = sorted(old_syms)
    else:
        ind = json.loads(args.indeg.read_text())["indegree"]
        vas = [int(k, 16) for k, _ in
               sorted(ind.items(), key=lambda kv: -kv[1])[:args.top]]
    rows = scan(vas, old, new, old_syms, new_syms, args.show)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(rows, indent=1))
        print("\nwrote " + str(args.json))
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""fncmp_elide.py - how much the stack-elision passes can remove, by variant.

The product corpus was emitted with `--elide-unused-frame` only, so the two
slot-elision passes (`--elide-redundant-stack-loads`,
`--elide-dead-stack-stores`) never ran.  This probe replays their exact rules
over the disassembly of the built binary and measures each variant, so a change
is justified by a number before the emitter is rebuilt.

Variants:
  A  current rule: `str wX,[sp,#k]` immediately followed by `ldr wX,[sp,#k]`
  A' widened rule: same register, same slot, same straight-line run, the
     register not rewritten in between, no branch target / label crossed
  A'' A' plus a register rename (`ldr wY,[sp,#k]` -> `mov wY, wX`); no
     instruction-count win, measured only to show it is not worth it
  B  dead stores: `str ..,[sp,#k]` where no load of slot k survives A/A'

Also counts why the dead-store pass bails: pre/post-index `sp` forms and
`sp`-address escapes (`add xD, sp, #n`, `mov xD, sp`).
"""
from __future__ import annotations

import argparse
import json
import random
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fncmp  # noqa: E402

ARM64_OP_MEM = 3
ARM64_OP_REG = 1
BRANCH = ("b", "bl", "br", "blr", "ret", "cbz", "cbnz", "tbz", "tbnz",
          "b.eq", "b.ne", "b.lt", "b.le", "b.gt", "b.ge", "b.hi", "b.ls",
          "b.mi", "b.pl", "b.vs", "b.vc", "b.al", "b.hs", "b.lo")
# First operand is not a destination for these.
NO_DST = BRANCH + ("cmp", "cmn", "tst", "prfm", "str", "stp", "strb", "strh",
                   "stur", "sturh", "sturb", "stlr")


def sp_access(insn):
    """(kind, reg, disp) for a plain [sp,#k] load/store, else None."""
    mn = insn.mnemonic
    if not (mn.startswith("ldr") or mn.startswith("str")):
        return None
    if "!" in insn.op_str or "],#" in insn.op_str.replace(" ", ""):
        return "indexed", None, None
    for op in insn.operands:
        if op.type == ARM64_OP_MEM:
            if insn.reg_name(op.mem.base) != "sp":
                return "escape" if "sp" in insn.op_str else None
            reg = None
            if insn.operands and insn.operands[0].type == ARM64_OP_REG:
                reg = insn.reg_name(insn.operands[0].reg)
            kind = "store" if mn.startswith("str") else "load"
            return kind, reg, op.mem.disp
    return None


def dst_reg(insn):
    if insn.mnemonic in NO_DST:
        return None
    if insn.operands and insn.operands[0].type == ARM64_OP_REG:
        return insn.reg_name(insn.operands[0].reg)
    return None


def run(insns) -> dict:
    targets = set()
    for insn in insns:
        if insn.mnemonic.startswith("b") or insn.mnemonic in ("cbz", "cbnz",
                                                              "tbz", "tbnz"):
            for op in insn.operands:
                if op.type == 2:  # IMM
                    targets.add(op.imm)

    drop = set()          # indices elided as redundant loads
    dead = set()          # indices elided as dead stores
    stats = Counter()
    # --- variant A: adjacent only
    for i in range(1, len(insns)):
        prev, cur = sp_access(insns[i - 1]), sp_access(insns[i])
        if (prev and cur and prev[0] == "store" and cur[0] == "load"
                and prev[1] is not None and prev[1] == cur[1]
                and prev[2] == cur[2]):
            drop.add(i)
            stats["A"] += 1
    # --- variant A' / A'': straight-line run with register validity
    valid = {}            # slot -> register holding the stored value
    for i, insn in enumerate(insns):
        acc = sp_access(insn)
        boundary = insn.address in targets or acc == ("indexed", None, None) \
            or acc == ("escape", None, None) \
            or insn.mnemonic in BRANCH or acc == ("escape", None, None)
        if boundary:
            valid.clear()
        if acc and acc[0] == "store" and acc[1] is not None:
            valid[acc[2]] = acc[1]
        elif acc and acc[0] == "load" and i not in drop:
            held = valid.get(acc[2])
            if held is not None:
                if held == acc[1]:
                    drop.add(i)
                    stats["A_wide"] += 1
                else:
                    stats["A_rename"] += 1
        w = dst_reg(insn)
        if w:
            for slot, reg in list(valid.items()):
                if reg == w:
                    del valid[slot]
    # --- variant B: dead stores after A/A'
    loaded = set()
    for i, insn in enumerate(insns):
        if i in drop:
            continue
        acc = sp_access(insn)
        if acc and acc[0] == "load":
            loaded.add(acc[2])
    for i, insn in enumerate(insns):
        acc = sp_access(insn)
        if acc and acc[0] == "store" and acc[2] not in loaded:
            dead.add(i)
            stats["B"] += 1
    # bail causes for the real pass
    for insn in insns:
        acc = sp_access(insn)
        if acc and acc[0] == "indexed":
            stats["bail_indexed"] += 1
        if acc and acc[0] == "escape":
            stats["bail_escape"] += 1
    # --- variant C: single-def/single-use slots whose store and use sit in the
    # same straight-line run, whatever register the emitter used.  These are the
    # values a "keep the value in a register" lowering could drop entirely.
    blocks = []
    start = 0
    for i, insn in enumerate(insns):
        if i and (insn.address in targets):
            blocks.append((start, i))
            start = i
    blocks.append((start, len(insns)))
    block_of = {}
    for bi, (lo, hi) in enumerate(blocks):
        for i in range(lo, hi):
            block_of[i] = bi
    stores = {}
    loads = {}
    for i, insn in enumerate(insns):
        acc = sp_access(insn)
        if not acc:
            continue
        if acc[0] == "store":
            stores.setdefault(acc[2], []).append(i)
        elif acc[0] == "load":
            loads.setdefault(acc[2], []).append(i)
    for slot, sl in stores.items():
        ll = loads.get(slot, [])
        if len(sl) == 1 and len(ll) == 1 and \
                block_of[sl[0]] == block_of[ll[0]]:
            stats["C_foldable"] += 1
            stats["C_ins"] += 2
    # --- variant D: full chain used by the new pass -
    #   1) forward the stored register into the load (delete when the register
    #      matches, otherwise `mov`), 2) fold that `mov` into its only reader,
    #   3) delete the store of a slot that lost its last reader.
    text = [{"mn": i.mnemonic, "ops": i.op_str, "addr": i.address} for i in insns]
    removed = [False] * len(text)
    valid = {}
    for i, insn in enumerate(text):
        acc = sp_access(insns[i])
        if insn["addr"] in targets or insn["mn"] in BRANCH or \
                (acc and acc[0] in ("indexed", "escape")):
            valid.clear()
        if acc and acc[0] == "store" and acc[1] is not None:
            valid[acc[2]] = (acc[1], i)
        elif acc and acc[0] == "load" and not removed[i]:
            held = valid.get(acc[2])
            if held is not None:
                reg, _ = held
                if reg == acc[1]:
                    removed[i] = True
                    stats["D_load_same"] += 1
                else:
                    text[i]["mn"] = "mov"
                    text[i]["ops"] = "%s, %s" % (acc[1], reg)
                    stats["D_load_rename"] += 1
        w = dst_reg(insns[i])
        if w:
            for slot, (reg, _) in list(valid.items()):
                if reg == w:
                    del valid[slot]
    # 2) fold `mov wY, wX` into the single later reader of wY
    import re
    for i, insn in enumerate(text):
        if removed[i] or insn["mn"] != "mov" or "," not in insn["ops"]:
            continue
        dst, src = [t.strip() for t in insn["ops"].split(",", 1)]
        if not (dst.startswith("w") and src.startswith("w")) or "," in src:
            continue
        reads = writes = 0
        fold = None
        for j in range(i + 1, len(text)):
            line = text[j]
            ops = line["ops"]
            toks = re.findall(r"\bw\d+\b", ops)
            writes_j = dst_reg(insns[j])
            if writes_j == dst:
                reads += 1
                break
            if dst in toks:
                if src in toks or writes_j == src:
                    break
                fold = j
                break
            if writes_j == src:
                break
        if fold is not None:
            text[fold]["ops"] = re.sub(r"\b%s\b" % re.escape(dst),
                                       src, text[fold]["ops"])
            removed[i] = True
            stats["D_mov_folded"] += 1
    # 3) stores whose slot lost its last reader
    loaded = set()
    for i, insn in enumerate(text):
        if removed[i]:
            continue
        acc = sp_access(insns[i])
        if acc and acc[0] == "load":
            loaded.add(acc[2])
    for i, insn in enumerate(text):
        if removed[i]:
            continue
        acc = sp_access(insns[i])
        if acc and acc[0] == "store" and acc[2] not in loaded:
            removed[i] = True
            stats["D_store_dead"] += 1
    stats["D_inst_removed"] = sum(1 for r in removed if r)
    return {"drop": len(drop), "dead": len(dead), "stats": stats,
            "ins": len(insns)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--top", type=int, default=400)
    ap.add_argument("--random", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--indeg", type=Path,
                    default=Path(r"C:\Users\Nikita\AppData\Local\Temp\opencode\game_indeg.json"))
    ap.add_argument("--new-so", default=str(fncmp.DEFAULT_NEW))
    ap.add_argument("--json", type=Path)
    args = ap.parse_args()

    new = fncmp.Elf64(Path(args.new_so))
    new_syms = fncmp.load_symbols(Path(args.new_so))
    if args.random:
        rnd = random.Random(args.seed)
        vas = rnd.sample(sorted(new_syms), min(args.random, len(new_syms)))
    else:
        ind = json.loads(args.indeg.read_text())["indegree"]
        vas = [int(k, 16) for k, _ in
               sorted(ind.items(), key=lambda kv: -kv[1])[:args.top]]

    agg = Counter()
    n = 0
    for va in vas:
        if va not in new_syms:
            continue
        na, ns = new_syms[va]
        ins = fncmp.decode_a64(new, na, ns, 40000)
        if not ins:
            continue
        r = run(ins)
        n += 1
        agg["ins"] += r["ins"]
        agg["drop"] += r["drop"]
        agg["dead"] += r["dead"]
        for k, v in r["stats"].items():
            agg[k] += v
    ins_total = max(agg["ins"], 1)
    print("functions=%d instructions=%d" % (n, ins_total))
    print("\n  A   adjacent store/load, same register : %7d  %5.1f%%" %
          (agg["A"], 100.0 * agg["A"] / ins_total))
    print("  A'  widened window, same register      : %7d  %5.1f%%" %
          (agg["A_wide"], 100.0 * agg["A_wide"] / ins_total))
    print("  A'' widened window, rename (no win)    : %7d  %5.1f%%" %
          (agg["A_rename"], 100.0 * agg["A_rename"] / ins_total))
    print("  B   dead stores left after A/A'        : %7d  %5.1f%%" %
          (agg["B"], 100.0 * agg["B"] / ins_total))
    tot = agg["A_wide"] + agg["B"]
    print("\n  total removable (A' + B)               : %7d  %5.1f%%" %
          (tot, 100.0 * tot / ins_total))
    print("\n  C   single-def/single-use value whose store and load sit in one")
    print("      straight-line run (needs IR-level 'value stays in register'):")
    print("      values=%d  instructions=%d  %5.1f%%" %
          (agg["C_foldable"], agg["C_ins"], 100.0 * agg["C_ins"] / ins_total))
    print("\n  D   full forwarding chain (loads)  same-reg deleted=%d rename=%d" %
          (agg["D_load_same"], agg["D_load_rename"]))
    print("      mov folded into single reader       : %7d" % agg["D_mov_folded"])
    print("      stores dead after forwarding        : %7d" % agg["D_store_dead"])
    print("      total instructions removed          : %7d  %5.1f%%" %
          (agg["D_inst_removed"], 100.0 * agg["D_inst_removed"] / ins_total))
    print("\n  dead-store pass bail causes: pre/post-index=%d  sp-address escape=%d" %
          (agg["bail_indexed"], agg["bail_escape"]))
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(dict(agg), indent=1))
        print("wrote " + str(args.json))
    return 0


if __name__ == "__main__":
    sys.exit(main())

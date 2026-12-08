#!/usr/bin/env python3
"""fncmp_slots.py - census of host-frame slot usage in the emitted corpus.

Every SSA value in the stack profile owns a fixed 8-byte frame slot
(`slot(id) = 16 + 8*id`), is stored once per definition and loaded once per
use.  That model decides both the frame size and the share of instructions
spent on `[sp,#...]` traffic, so this probe measures it directly on the built
binary:

  dead_slot     stored, never loaded            -> --elide-dead-stack-stores
  single_use    one store, one load             -> value could stay in the
                                                   register the whole time
  multi_use     one store, several loads        -> one load per use
  reassigned    several stores to one slot      -> needs slot reuse/liveness
  untouched     loaded but never stored         -> incoming ABI slot

Frame size comes from the prologue `sub sp, sp, #N`.

Caveat: measuring on the linked `.so` is only approximate per function.  The
emitted assembly carries no `.size` directive, so a symbol's reported extent
can cover more than its own body, and two bodies merged into one range make
their frame slots collide in the per-offset census (a single-use slot in each
body becomes a "reassigned" slot in the merge).  Instruction-share numbers stay
representative because every merged range still holds whole bodies; per-class
slot counts do not.  For class counts use the emitted text
(`fncmp_asm_check.py`), which keeps function and block boundaries.

Usage:
  python tools/analysis/fncmp_slots.py --top 400
  python tools/analysis/fncmp_slots.py --random 400 --seed 11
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

MAX_INS = 40000
ARM64_OP_MEM = 3


def slot_ops(insn):
    """Return (is_store, offset) for [sp,#k] accesses, else None."""
    for op in insn.operands:
        if op.type == ARM64_OP_MEM and insn.reg_name(op.mem.base) == "sp":
            mn = insn.mnemonic
            if mn.startswith("str"):
                return True, op.mem.disp
            if mn.startswith("ldr"):
                return False, op.mem.disp
            return None
    return None


def frame_of(insns) -> int:
    for insn in insns[:3]:
        if insn.mnemonic == "sub" and insn.op_str.startswith("sp, sp, #"):
            try:
                return int(insn.op_str.rsplit("#", 1)[1].rstrip("]"), 0)
            except ValueError:
                return 0
    return 0


def classify(insns) -> dict:
    stores = Counter()
    loads = Counter()
    for insn in insns:
        op = slot_ops(insn)
        if op is None:
            continue
        is_store, disp = op
        (stores if is_store else loads)[disp] += 1
    out = {"dead_slot": 0, "single_use": 0, "multi_use": 0, "reassigned": 0,
           "untouched": 0, "ins_dead": 0, "ins_single": 0, "ins_multi": 0}
    for slot, n_store in stores.items():
        n_load = loads.get(slot, 0)
        if n_load == 0:
            out["dead_slot"] += 1
            out["ins_dead"] += n_store
        elif n_store == 1 and n_load == 1:
            out["single_use"] += 1
            out["ins_single"] += 2
        elif n_store == 1:
            out["multi_use"] += 1
            out["ins_multi"] += 1 + n_load
        else:
            out["reassigned"] += 1
            out["ins_multi"] += n_store + n_load
    for slot, n_load in loads.items():
        if slot not in stores:
            out["untouched"] += 1
    out["frame"] = frame_of(insns)
    out["ins"] = len(insns)
    out["traffic"] = sum(stores.values()) + sum(loads.values())
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--top", type=int, default=400)
    ap.add_argument("--random", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--indeg", type=Path,
                    default=Path(r"C:\Users\Nikita\AppData\Local\Temp\opencode\game_indeg.json"))
    ap.add_argument("--old-so", default=str(fncmp.DEFAULT_OLD))
    ap.add_argument("--new-so", default=str(fncmp.DEFAULT_NEW))
    ap.add_argument("--json", type=Path)
    args = ap.parse_args()

    new = fncmp.Elf64(Path(args.new_so))
    old_syms = fncmp.load_symbols(Path(args.old_so))
    new_syms = fncmp.load_symbols(Path(args.new_so))

    if args.random:
        rnd = random.Random(args.seed)
        vas = rnd.sample(sorted(new_syms), min(args.random, len(new_syms)))
    else:
        ind = json.loads(args.indeg.read_text())["indegree"]
        vas = [int(k, 16) for k, _ in
               sorted(ind.items(), key=lambda kv: -kv[1])[:args.top]]

    agg = Counter()
    frames = []
    n = 0
    for va in vas:
        if va not in new_syms:
            continue
        na, ns = new_syms[va]
        ins = fncmp.decode_a64(new, na, ns, MAX_INS)
        if not ins:
            continue
        r = classify(ins)
        n += 1
        for k, v in r.items():
            agg[k] += v
        if r["frame"]:
            frames.append(r["frame"])

    ins_total = max(agg["ins"], 1)
    print("functions=%d instructions=%d  slot_traffic=%.1f%%" %
          (n, agg["ins"], 100.0 * agg["traffic"] / ins_total))
    print("\nslots by lifetime class:")
    for key, label in (("dead_slot", "stored, never loaded (dead store)"),
                       ("single_use", "one store + one load (could be a reg)"),
                       ("multi_use", "one store + several loads"),
                       ("reassigned", "several stores to one slot"),
                       ("untouched", "loaded, never stored (ABI slot)")):
        print("  %-38s %8d" % (label, agg[key]))
    print("\ninstruction cost of each class (share of all instructions):")
    for key, label in (("ins_dead", "dead stores"),
                       ("ins_single", "single-use slot traffic"),
                       ("ins_multi", "multi-use slot traffic")):
        print("  %-38s %8d  %5.1f%%" %
              (label, agg[key], 100.0 * agg[key] / ins_total))
    if frames:
        frames.sort()
        def q(p):
            return frames[min(len(frames) - 1, int(p * len(frames)))]
        print("\nframe bytes: p10=%d p50=%d p90=%d p99=%d max=%d mean=%.0f" %
              (q(0.10), q(0.50), q(0.90), q(0.99), frames[-1],
               sum(frames) / len(frames)))
        print("frames >= 4080 B: %d (%.2f%%)" %
              (sum(1 for f in frames if f >= 4080),
               100.0 * sum(1 for f in frames if f >= 4080) / len(frames)))
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(dict(agg), indent=1))
        print("wrote " + str(args.json))
    return 0


if __name__ == "__main__":
    sys.exit(main())

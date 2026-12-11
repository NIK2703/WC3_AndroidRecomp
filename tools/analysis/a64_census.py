#!/usr/bin/env python3
"""Classify the A64 instructions of selected lifted functions by shape.

The C recompiler keeps guest state in the `CPU` struct, so every guest
register write becomes a store and every read a load; x86 flags are computed
eagerly by helpers; x87/SSE state moves through memory; guest calls go through
`dispatch()`.  This tool turns those claims into per-function counts on a real
compiled `libwc3gameactivity.so`.

It answers "what are the A64 instructions for" for a chosen function set
(typically the dynamic hot set from `tools/analysis/inflation_profile.py`):

  cpu        memory operand based on the `CPU*` (or a pointer derived from it)
  guest      memory operand based on a guest address (identity-mapped)
  stack      memory operand based on sp/x29 (host frame / local spill slot)
  fp         scalar floating-point instruction
  fp_stack   ldr/str/stp/ldp of d/s registers (x87/SSE state movement)
  simd       vector instruction (SSE/MMX integer emulation)
  flags      cset/csinc/csel/...-style flag materialisation
  branch     b/b.cond/cbz/cbnz/ret
  call       bl/blr to a helper or another lifted function
  dispatch   bl to dispatch()/dispatch_common
  const      mov/movz/movk/movn immediate construction
  alu        plain integer arithmetic/logic/register move
  addr       adrp/adr address materialisation
  other      everything else

Base-register classes are tracked linearly: `x0` starts as the CPU pointer,
`mov`/`add` propagate a class, a load from CPU memory yields a guest value,
and a call clobbers x0..x18.  That is enough to separate CPU-state traffic from
guest-memory traffic without executing anything.  The tool is report-only.

Usage:
    python tools/analysis/a64_census.py \
        --so reports/generated/tls-ab/off/binary_cache/<id>/libwc3gameactivity.so \
        --functions reports/generated/inflation_hot_2026-12-11.json \
        --json reports/generated/a64_census_hot.json
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_NDK = Path(r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin")

CATEGORIES = ("cpu", "guest", "stack", "fp", "fp_stack", "simd", "flags",
              "branch", "call", "dispatch", "const", "alu", "addr", "other")
ATTR_CATEGORIES = ("flag_alu", "addr_alu", "flag_state", "cpu_gpr", "cpu_x87",
                   "cpu_xmm", "cpu_other")
FLAG_LO, FLAG_HI = 0x24, 0x3C  # CPU.cf .. CPU.af

FP_MNEMONICS = {
    "fabs", "fadd", "faddp", "fccmp", "fccmpe", "fcmp", "fcmpe", "fcsel",
    "fcvt", "fcvtas", "fcvtau", "fcvtms", "fcvtmu", "fcvtn", "fcvtnp",
    "fcvtns", "fcvtnu", "fcvtps", "fcvtpu", "fcvtxn", "fcvtxn2", "fcvtzs",
    "fcvtzu", "fdiv", "fmadd", "fmax", "fmaxnm", "fmin", "fminnm", "fmov",
    "fmsub", "fmul", "fneg", "fnmadd", "fnmsub", "fnmul", "frecpe", "frecps",
    "frinta", "frinti", "frintm", "frintn", "frintp", "frintx", "frintz",
    "frsqrte", "frsqrts", "fsqrt", "fsub",
}
FLAG_MNEMONICS = {"cset", "csinc", "csinv", "csneg", "csel", "ccmp", "ccmn"}
CONST_MNEMONICS = {"movz", "movk", "movn", "movi", "mvni"}
ADDR_MNEMONICS = {"adrp", "adr"}
ALU_MNEMONICS = {
    "add", "adds", "sub", "subs", "and", "ands", "orr", "eor", "bic", "bics",
    "orn", "eon", "lsl", "lsr", "asr", "ror", "mul", "madd", "msub", "smull",
    "umull", "smaddl", "umaddl", "sdiv", "udiv", "neg", "negs", "mvn", "cmp",
    "cmn", "tst", "ubfx", "sbfx", "bfi", "bfxil", "ubfiz", "sbfiz", "extr",
    "rev", "rev16", "rev32", "clz", "cls", "rbit", "sxtb", "sxth", "sxtw",
    "uxtb", "uxth", "ubfm", "sbfm", "crc32b", "crc32h", "crc32w", "crc32x",
}
DISPATCH_NAMES = {"dispatch", "dispatch_common", "dispatch_jmp", "a64_dispatch",
                  "a64_dispatch_jmp"}
CALL_CLOBBER = {f"x{i}" for i in range(19)} | {f"w{i}" for i in range(19)}


def run(cmd: list[str]) -> str:
    out = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if out.returncode != 0:
        raise SystemExit(f"command failed: {' '.join(cmd)}\n{out.stderr}")
    return out.stdout


def load_symbols(so: Path, nm: str) -> dict[int, tuple[str, int]]:
    text = run([nm, "-D", "--defined-only", "-S", "--format=posix", str(so)])
    symbols: dict[int, tuple[str, int]] = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) < 4 or parts[1] not in ("T", "t"):
            continue
        try:
            symbols[int(parts[2], 16)] = (parts[0], int(parts[3], 16))
        except ValueError:
            continue
    return symbols


def load_text_sections(so: Path, readelf: str) -> list[tuple[int, int, int]]:
    text = run([readelf, "-S", "-W", str(so)])
    sections: list[tuple[int, int, int]] = []
    for line in text.splitlines():
        m = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+\S+\s+(\S*)", line)
        if not m:
            continue
        name, addr, off, size, flags = m.group(1), int(m.group(2), 16), int(m.group(3), 16), int(m.group(4), 16), m.group(5)
        if "X" in flags and size:
            sections.append((addr, off, size))
    return sections


def read_func(data: bytes, sections: list[tuple[int, int, int]], addr: int, size: int) -> bytes | None:
    for saddr, soff, ssize in sections:
        if saddr <= addr and addr + size <= saddr + ssize:
            start = soff + (addr - saddr)
            return data[start:start + size]
    return None


def base_reg(insn) -> str:
    for op in insn.operands:
        if op.type == ARM64_OP_MEM:
            return insn.reg_name(op.mem.base) if op.mem.base else ""
    return ""


def dest_reg(insn) -> str:
    for op in insn.operands:
        if op.type == ARM64_OP_REG:
            return insn.reg_name(op.reg)
        return ""
    return ""


def src_reg(insn) -> str:
    regs = [insn.reg_name(op.reg) for op in insn.operands if op.type == ARM64_OP_REG]
    return regs[1] if len(regs) > 1 else ""


def classify(insn, classes: dict[str, str], symbol_names: dict[int, str]) -> str:
    mn = insn.mnemonic
    ops = insn.operands
    has_mem = any(op.type == ARM64_OP_MEM for op in ops)
    has_vector = any(op.type == ARM64_OP_REG and insn.reg_name(op.reg).startswith(("v", "q")) for op in ops)
    has_fp_reg = any(op.type == ARM64_OP_REG and insn.reg_name(op.reg).startswith(("s", "d", "h")) for op in ops)
    if mn in ("ldp", "stp", "ldr", "str") and has_fp_reg and has_mem:
        return "fp_stack"
    if mn == "bl":
        name = symbol_names.get(ops[0].imm if ops else 0, "")
        return "dispatch" if name in DISPATCH_NAMES else "call"
    if mn in ("blr", "br"):
        return "dispatch"
    if mn == "b" or mn.startswith("b.") or mn in ("cbz", "cbnz", "tbz", "tbnz", "ret"):
        return "branch"
    if mn in FLAG_MNEMONICS:
        return "flags"
    if has_mem:
        base = base_reg(insn)
        base_class = classes.get(base, "other")
        if base in ("sp", "x29", "w29"):
            return "stack"
        if base_class == "cpu":
            return "cpu"
        if base_class == "guest":
            return "guest"
        return "guest"
    if mn == "mov" and len(ops) == 2 and ops[1].type == ARM64_OP_IMM:
        return "const"
    if mn in CONST_MNEMONICS:
        return "const"
    if mn in ADDR_MNEMONICS:
        return "addr"
    if mn in FP_MNEMONICS or has_fp_reg:
        return "fp"
    if has_vector:
        return "simd"
    if mn in ALU_MNEMONICS or mn == "mov":
        return "alu"
    return "other"


def update_classes(insn, classes: dict[str, str]) -> None:
    mn = insn.mnemonic
    ops = insn.operands
    if mn in ("bl", "blr"):
        for r in CALL_CLOBBER:
            classes.pop(r, None)
        return
    if len(ops) >= 2 and mn == "mov":
        dst, src = ops[0], ops[1]
        if dst.type == ARM64_OP_REG:
            dname = insn.reg_name(dst.reg)
            if src.type == ARM64_OP_REG:
                sname = insn.reg_name(src.reg)
                if sname in classes:
                    classes[dname] = classes[sname]
                else:
                    classes.pop(dname, None)
            else:
                classes.pop(dname, None)
        return
    if mn in ("add", "sub") and len(ops) >= 2 and ops[0].type == ARM64_OP_REG and ops[1].type == ARM64_OP_REG:
        dname = insn.reg_name(ops[0].reg)
        sname = insn.reg_name(ops[1].reg)
        classes[dname] = classes.get(sname, "guest")
        return
    if mn in ("ldr", "ldur", "ldrb", "ldrh", "ldrsb", "ldrsh", "ldrsw") and ops:
        if ops[0].type == ARM64_OP_REG:
            dname = insn.reg_name(ops[0].reg)
            b = base_reg(insn)
            if classes.get(b) == "cpu":
                classes[dname] = "guest"
            else:
                classes.pop(dname, None)
        return
    if mn in ("ldp", "ldpsw") and ops and ops[0].type == ARM64_OP_REG:
        b = base_reg(insn)
        value_class = "guest" if classes.get(b) == "cpu" else None
        for op in ops[:2]:
            if op.type == ARM64_OP_REG:
                dname = insn.reg_name(op.reg)
                if value_class:
                    classes[dname] = value_class
                else:
                    classes.pop(dname, None)
        return
    if ops and ops[0].type == ARM64_OP_REG:
        dname = insn.reg_name(ops[0].reg)
        if mn not in ("cmp", "cmn", "tst", "str", "strb", "strh", "stp"):
            classes.pop(dname, None)


def mem_disp(insn) -> int | None:
    for op in insn.operands:
        if op.type == ARM64_OP_MEM:
            return op.mem.disp
    return None


def written_regs(insn) -> list[str]:
    mn = insn.mnemonic
    ops = insn.operands
    if mn in ("stp", "str", "strb", "strh"):
        return [insn.reg_name(op.reg) for op in ops
                if op.type == ARM64_OP_REG]
    if mn in ("cmp", "cmn", "tst"):
        return []
    return [insn.reg_name(ops[0].reg)] if ops and ops[0].type == ARM64_OP_REG else []


def source_regs(insn) -> list[str]:
    mn = insn.mnemonic
    if mn in ("stp", "str", "strb", "strh"):
        return [insn.reg_name(op.reg) for op in insn.operands
                if op.type == ARM64_OP_REG]
    regs = [insn.reg_name(op.reg) for op in insn.operands if op.type == ARM64_OP_REG]
    return regs[1:]


def slice_back(insns, cats, start: int, wanted: list[str], mark_as: str,
               limit: int = 40) -> int:
    """Mark instructions that define `wanted` before `start`; return count."""
    need = {r for r in wanted if r and not r.startswith(("sp", "x29"))}
    marked = 0
    i = start - 1
    steps = 0
    while i >= 0 and need and steps < limit:
        insn = insns[i]
        mn = insn.mnemonic
        if mn == "b" or mn == "ret" or mn.startswith("b.") or mn in (
                "cbz", "cbnz", "tbz", "tbnz", "br", "blr"):
            break
        written = [r for r in written_regs(insn) if r in need]
        if written:
            if cats[i] in ("alu", "const", "flags", "addr"):
                cats[i] = mark_as
                marked += 1
            need.difference_update(written)
            need.update(r for r in source_regs(insn) if r)
        i -= 1
        steps += 1
    return marked


def attribute(insns, cats, mem_classes) -> dict[str, int]:
    counts = {c: 0 for c in ATTR_CATEGORIES}
    for i, insn in enumerate(insns):
        if mem_classes[i] != "cpu":
            continue
        disp = mem_disp(insn)
        if disp is None:
            continue
        if insn.mnemonic in ("str", "strb", "strh", "stp") and FLAG_LO <= disp <= FLAG_HI:
            slice_back(insns, cats, i, source_regs(insns[i]), "flag_alu")
        if FLAG_LO <= disp <= FLAG_HI:
            counts["flag_state"] += 1
        elif 0 <= disp < 0x20:
            counts["cpu_gpr"] += 1
        elif 0x40 <= disp < 0xC0:
            counts["cpu_x87"] += 1
        elif 0xD8 <= disp < 0x1D8:
            counts["cpu_xmm"] += 1
        else:
            counts["cpu_other"] += 1
    for i, insn in enumerate(insns):
        if mem_classes[i] != "guest":
            continue
        base = base_reg(insn)
        if base:
            slice_back(insns, cats, i, [base], "addr_alu", limit=12)
    for cat in ("flag_alu", "addr_alu"):
        counts[cat] = sum(1 for c in cats if c == cat)
    return counts


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--so", type=Path, required=True)
    ap.add_argument("--functions", type=Path, required=True,
                    help="inflation_profile JSON (hot list) or CSV with function names")
    ap.add_argument("--ndk", type=Path, default=DEFAULT_NDK)
    ap.add_argument("--json", type=Path)
    ap.add_argument("--csv", type=Path)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--dump", default="", help="comma separated function names to dump")
    args = ap.parse_args(argv)

    nm = str(args.ndk / "llvm-nm.exe")
    readelf = str(args.ndk / "llvm-readelf.exe")
    sections = load_text_sections(args.so, readelf)
    symbols = load_symbols(args.so, nm)
    by_name = {name: (addr, size) for addr, (name, size) in symbols.items()}
    symbol_names = {addr: name for addr, (name, _size) in symbols.items()}

    names: list[str] = []
    if args.functions.suffix == ".json":
        doc = json.loads(args.functions.read_text(encoding="utf-8"))
        if isinstance(doc, dict) and "hot" in doc:
            names = [f["function"] for f in doc["hot"]]
        elif isinstance(doc, list):
            names = [f["function"] if isinstance(f, dict) else str(f) for f in doc]
    else:
        import csv
        with args.functions.open(encoding="utf-8", newline="") as fh:
            names = [row["function"] for row in csv.DictReader(fh)]
    if args.limit:
        names = names[:args.limit]

    dump = {n.strip() for n in args.dump.split(",") if n.strip()}
    data = args.so.read_bytes()
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    md.detail = True

    per_function: list[dict] = []
    totals = {c: 0 for c in CATEGORIES}
    attr_totals = {c: 0 for c in ATTR_CATEGORIES}
    missing: list[str] = []
    total_insns = 0
    for name in names:
        entry = by_name.get(name)
        if entry is None:
            missing.append(name)
            continue
        addr, size = entry
        code = read_func(data, sections, addr, size)
        if not code:
            missing.append(name)
            continue
        classes = {"x0": "cpu", "w0": "cpu"}
        counts = {c: 0 for c in CATEGORIES}
        insns = list(md.disasm(code, addr))
        cats: list[str] = []
        mem_classes: list[str | None] = []
        for insn in insns:
            cat = classify(insn, classes, symbol_names)
            cats.append(cat)
            if any(op.type == ARM64_OP_MEM for op in insn.operands):
                mem_classes.append(classes.get(base_reg(insn), "guest"))
            else:
                mem_classes.append(None)
            if name in dump:
                print(f"  {insn.address:x}: {insn.mnemonic:8s} {insn.op_str:40s} {cat}")
            update_classes(insn, classes)
        attr = attribute(insns, cats, mem_classes)
        for cat in cats:
            if cat in counts:
                counts[cat] += 1
        counts.update(attr)
        counts["instructions"] = len(insns)
        counts["function"] = name
        counts["address"] = f"0x{addr:x}"
        per_function.append(counts)
        total_insns += len(insns)
        for c in CATEGORIES:
            totals[c] += counts[c]
        for c in ATTR_CATEGORIES:
            attr_totals[c] += counts[c]

    print(f"functions: {len(per_function)}  missing: {len(missing)}  instructions: {total_insns}")
    if missing:
        print("  missing symbols:", ", ".join(missing[:10]))
    print(f"\n{'category':10s} {'insns':>9s} {'share':>7s}")
    for c in CATEGORIES:
        share = 100.0 * totals[c] / total_insns if total_insns else 0.0
        print(f"{c:10s} {totals[c]:9d} {share:6.2f}%")
    print("\nattribution of the 'alu' bucket (backward slices):")
    for c in ATTR_CATEGORIES:
        share = 100.0 * attr_totals[c] / total_insns if total_insns else 0.0
        print(f"{c:10s} {attr_totals[c]:9d} {share:6.2f}%")
    per_function.sort(key=lambda f: -f["instructions"])
    print(f"\ntop functions by A64 size (of the selected set):")
    for f in per_function[:15]:
        print(f"  {f['function']:12s} {f['instructions']:6d}")
    doc = {
        "schema": 1,
        "tool": "a64_census",
        "report_only": True,
        "so": str(args.so),
        "function_set": str(args.functions),
        "functions": len(per_function),
        "missing": missing,
        "instructions": total_insns,
        "totals": totals,
        "attr_totals": attr_totals,
        "per_function": per_function,
    }
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    if args.csv:
        args.csv.parent.mkdir(parents=True, exist_ok=True)
        import csv
        with args.csv.open("w", encoding="utf-8", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["function", "address", "instructions", *CATEGORIES, *ATTR_CATEGORIES])
            for f in per_function:
                w.writerow([f["function"], f["address"], f["instructions"],
                            *[f[c] for c in CATEGORIES], *[f[c] for c in ATTR_CATEGORIES]])
    return 0


if __name__ == "__main__":
    sys.exit(main())

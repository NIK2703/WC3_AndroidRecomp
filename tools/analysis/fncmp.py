#!/usr/bin/env python3
"""fncmp.py - look at one guest function in three views and compare them.

    x86   the original guest bytes (ground truth)
    old   AArch64 compiled from the old C corpus (clang -O3, release .so)
    new   AArch64 emitted by the x86aot emitter (debug .so)

Usage:
    python tools/analysis/fncmp.py 6F06A270
    python tools/analysis/fncmp.py 0x6F06A270 --limit 40
    python tools/analysis/fncmp.py 6F06A270 --stats
    python tools/analysis/fncmp.py 6F06A270 --no-x86

The old and new binaries must carry the L_<VA> symbols (they do: release and
debug builds are not stripped).  Symbol tables are cached under build/tmp so a
lookup is a binary search, not an ELF scan.

Nothing here is a build step: it only reads the two .so files and the PE
images under build/corpus-inputs.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NM = os.environ.get("WC3_LLVM_NM", "") or None
CACHE = ROOT / "build/tmp/fncmp_sym.json"
DEFAULT_OLD = ROOT / "build/android_app/release/cmake/libwc3gameactivity.so"
DEFAULT_NEW = ROOT / "build/android_app/debug/cmake/libwc3gameactivity.so"
CORPUS = ROOT / "build/corpus-inputs"

try:
    from capstone import Cs, CS_ARCH_ARM64, CS_ARCH_X86, CS_MODE_32, CS_MODE_ARM
    from capstone.arm64 import ARM64_OP_IMM
except ImportError:  # pragma: no cover
    sys.exit("fncmp: python -m pip install capstone")


def find_nm() -> str:
    if NM and Path(NM).exists():
        return str(NM)
    ndk = os.environ.get("ANDROID_NDK_HOME") or r"E:\Android\Sdk\ndk\29.0.14206865"
    cand = Path(ndk) / "toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-nm.exe"
    if cand.exists():
        return str(cand)
    raise SystemExit("fncmp: llvm-nm not found; set WC3_LLVM_NM")


class Elf64:
    """Minimal section view: virtual address -> file offset."""

    def __init__(self, path: Path):
        self.path = path
        with open(path, "rb") as fh:
            ident = fh.read(64)
            if ident[:4] != b"\x7fELF" or ident[4] != 2:
                raise SystemExit(f"{path}: not ELF64")
            shoff, = struct.unpack_from("<Q", ident, 0x28)
            shentsize, shnum, shstrndx = struct.unpack_from("<HHH", ident, 0x3A)
            fh.seek(shoff)
            raw = fh.read(shentsize * shnum)
        self.sections = []
        for i in range(shnum):
            base = i * shentsize
            name, typ, flags, addr, off, size = struct.unpack_from(
                "<IIQQQQ", raw, base)
            self.sections.append((name, typ, flags, addr, off, size))
        self._data = path.read_bytes() if False else None
        self.size = path.stat().st_size

    def offset_of(self, addr: int) -> int | None:
        for name, typ, flags, saddr, soff, ssize in self.sections:
            if flags & 0x4 and saddr <= addr < saddr + ssize:  # SHF_EXECINSTR
                return soff + (addr - saddr)
        return None


def load_symbols(path: Path) -> dict:
    """guest VA (int) -> (a64 address, size) for every L_XXXXXXXX symbol."""
    key = f"{path}|{path.stat().st_size}|{int(path.stat().st_mtime)}"
    cache = {}
    if CACHE.exists():
        try:
            cache = json.loads(CACHE.read_text())
        except ValueError:
            cache = {}
    if key in cache:
        return {int(k, 16): tuple(v) for k, v in cache[key].items()}
    out = subprocess.run([find_nm(), "-S", "--defined-only", str(path)],
                         capture_output=True, text=True, check=True).stdout
    syms = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        name = parts[-1]
        if not name.startswith("L_"):
            continue
        try:
            guest = int(name[2:10], 16)
            addr = int(parts[0], 16)
            size = int(parts[1], 16)
        except ValueError:
            continue
        if size:
            syms[guest] = (addr, size)
    cache[key] = {("%08X" % g): list(v) for g, v in syms.items()}
    CACHE.parent.mkdir(parents=True, exist_ok=True)
    CACHE.write_text(json.dumps(cache))
    return syms


def pe_images() -> list:
    """[(base, size, path, pefile.PE)] for the corpus inputs."""
    import pefile
    out = []
    if not CORPUS.is_dir():
        return out
    for p in sorted(CORPUS.iterdir()):
        if p.suffix.lower() not in (".dll", ".exe", ".asi", ".m3d"):
            continue
        try:
            pe = pefile.PE(str(p), fast_load=True)
        except Exception:
            continue
        base = pe.OPTIONAL_HEADER.ImageBase
        out.append((base, pe.OPTIONAL_HEADER.SizeOfImage, p, pe))
    return out


def x86_bytes(va: int):
    for base, size, path, pe in pe_images():
        if base <= va < base + size:
            for s in pe.sections:
                sbase = base + s.VirtualAddress
                if sbase <= va < sbase + max(s.SizeOfRawData, s.Misc_VirtualSize):
                    data = s.get_data()
                    return path.name, data[va - sbase:va - sbase + 512]
            return path.name, b""
    return None, b""


def decode_x86(va: int):
    name, data = x86_bytes(va)
    if not data:
        return name, []
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    out = []
    seen_ret = False
    for insn in md.disasm(data, va):
        if seen_ret and insn.mnemonic == "int3":
            break
        out.append(insn)
        if insn.mnemonic in ("ret", "retf"):
            seen_ret = True
        if len(out) >= 200:
            break
    return name, out


def decode_a64(elf: Elf64, addr: int, size: int, limit: int):
    off = elf.offset_of(addr)
    if off is None:
        return []
    with open(elf.path, "rb") as fh:
        fh.seek(off)
        data = fh.read(size)
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    md.detail = True
    out = []
    for insn in md.disasm(data, addr):
        out.append(insn)
        if len(out) >= limit:
            break
    return out


def classify(mn: str) -> str:
    if mn.startswith(("ldr", "str", "ldur", "stur", "ldp", "stp", "ldar",
                      "stlr", "cas", "swp", "ldxr", "stxr")):
        return "mem"
    if mn.startswith(("f", "fcvt", "scvtf", "ucvtf")):
        return "fp"
    if mn.startswith("b") or mn in ("ret", "cbz", "cbnz", "tbz", "tbnz",
                                    "blr", "br"):
        return "branch"
    return "int"


def counts(insns) -> dict:
    out = {}
    for insn in insns:
        k = classify(insn.mnemonic)
        out[k] = out.get(k, 0) + 1
    out["total"] = len(insns)
    return out


def guests(insns, sym_addrs) -> set:
    res = set()
    for insn in insns:
        if insn.mnemonic in ("bl", "b") and insn.operands \
                and insn.operands[0].type == ARM64_OP_IMM:
            g = sym_addrs.get(insn.operands[0].imm)
            if g is not None:
                res.add(g)
    return res


def guest_consts(insns) -> set:
    """Absolute guest addresses materialised with mov/movz/movk.

    A register is only trusted while no other instruction has written it, so a
    stale half of a movz/movk pair cannot fabricate an address.
    """
    regs = {}
    out = set()
    for insn in insns:
        ops = insn.operands
        mn = insn.mnemonic
        written_self = None
        if mn in ("mov", "movz", "movk") and len(ops) >= 2 \
                and ops[0].type == 1 and ops[1].type == ARM64_OP_IMM:
            rd = insn.reg_name(ops[0].reg)
            val = ops[1].imm
            m = re.search(r"lsl #(\d+)", insn.op_str)
            shift = int(m.group(1)) if m else 0
            if mn == "mov" and shift == 0:
                regs[rd] = val & 0xFFFFFFFF
            elif mn == "movk":
                regs[rd] = (regs.get(rd, 0) & ~((0xFFFF << shift) & 0xFFFFFFFFFFFFFFFF)) \
                           | ((val & 0xFFFF) << shift)
            else:
                regs[rd] = ((val & 0xFFFF) << shift) & 0xFFFFFFFFFFFFFFFF
            v32 = regs[rd] & 0xFFFFFFFF
            if 0x00400000 <= v32 < 0x80000000:
                out.add(v32)
            written_self = rd
        try:
            _, written = insn.regs_access()
        except Exception:
            written = ()
        for r in written:
            name = insn.reg_name(r)
            if name != written_self and name in regs:
                del regs[name]
    return out


def print_x86(va: int, limit: int) -> None:
    name, insns = decode_x86(va)
    if not insns:
        print("x86:   no image contains %08X" % va)
        return
    total = sum(i.size for i in insns)
    print("x86    %s  %d B, %d insns" % (name, total, len(insns)))
    for i in insns[:limit]:
        print("  %08X  %-24s %s" % (i.address, i.bytes.hex(),
                                    (i.mnemonic + " " + i.op_str).strip()))


def print_a64(tag: str, insns, limit: int) -> None:
    if not insns:
        print("%-6s (no code)" % tag)
        return
    print("%-6s 0x%x  %d B, %d insns" % (tag, insns[0].address,
                                         sum(i.size for i in insns), len(insns)))
    for i in insns[:limit]:
        print("  %x  %s" % (i.address, (i.mnemonic + " " + i.op_str).strip()))
    if len(insns) > limit:
        print("  ... %d more" % (len(insns) - limit))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("va", help="guest VA, e.g. 6F06A270 or 0x6F06A270")
    ap.add_argument("--old-so", default=str(DEFAULT_OLD))
    ap.add_argument("--new-so", default=str(DEFAULT_NEW))
    ap.add_argument("--limit", type=int, default=400)
    ap.add_argument("--stats", action="store_true", help="summary only")
    ap.add_argument("--no-x86", action="store_true")
    args = ap.parse_args()

    va = int(args.va, 16)
    old = Elf64(Path(args.old_so))
    new = Elf64(Path(args.new_so))
    old_syms = load_symbols(Path(args.old_so))
    new_syms = load_symbols(Path(args.new_so))

    if va not in old_syms:
        print("%08X: not in the old corpus" % va)
    if va not in new_syms:
        print("%08X: not in the new corpus" % va)
    if va not in old_syms and va not in new_syms:
        return 1

    old_span = old_syms.get(va, (0, 256))[1]
    order = sorted(old_syms)
    pos = order.index(va) if va in old_syms else -1
    if pos >= 0 and pos + 1 < len(order):
        old_span = order[pos + 1] - va
    elif pos < 0:
        old_span = 256
    pieces = sorted(g for g in new_syms if va <= g < va + old_span)
    print("=== %08X ===" % va)
    if pieces and pieces != [va]:
        print("new corpus splits this range into: " +
              " ".join("%08X" % p for p in pieces))
    print()

    if not args.no_x86:
        print_x86(va, args.limit if not args.stats else 0)
        print()

    old_insns = []
    if va in old_syms:
        addr, size = old_syms[va]
        old_insns = decode_a64(old, addr, size, 100000)
        if not args.stats:
            print_a64("old", old_insns, args.limit)
            print()

    new_insns = []
    if va in new_syms:
        addr, size = new_syms[va]
        new_insns = decode_a64(new, addr, size, 100000)
        if not args.stats:
            print_a64("new", new_insns, args.limit)
    for p in pieces:
        if p == va:
            continue
        addr, size = new_syms[p]
        part = decode_a64(new, addr, size, 100000)
        if not args.stats:
            print_a64("new+", part, args.limit)
        new_insns += part

    if not args.stats:
        print()

    old_rev = {a: g for g, (a, s) in old_syms.items()}
    new_rev = {a: g for g, (a, s) in new_syms.items()}
    for tag, insns, rev in (("old", old_insns, old_rev),
                            ("new", new_insns, new_rev)):
        print("%-6s %s" % (tag, " ".join("%s=%d" % (k, v)
                                         for k, v in sorted(counts(insns).items()))))
        callees = sorted(guests(insns, rev))
        print("       callees: " + (" ".join("%08X" % g for g in callees) or "-"))
        consts = sorted(guest_consts(insns))
        print("       consts : " + (" ".join("%08X" % c for c in consts[:24]) or "-")
              + (" ..." if len(consts) > 24 else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())

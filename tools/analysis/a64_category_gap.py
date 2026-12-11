"""Attribute the A64-vs-C gap to instruction categories on a shared function set.

`a64_vs_c_uniform.py` says *how much* larger the recompiled A64 corpus is than
the clang -O2 build of the old C corpus, and `196` decomposes that by guest
instruction population.  Neither says *which machine instructions* the excess is
made of.  This tool classifies every A64 instruction on both sides into one
category and reports the category budget, so the next optimisation is chosen by
mass instead of by guess:

    slot     memory operand based on sp (frame traffic, spill/reload)
    mem      other loads/stores
    fp       floating point and SIMD operations
    flags    condition materialisation and flag registers (cset/csel/mrs/msr)
    branch   control flow
    mov      register moves and immediate materialisation
    alu      integer arithmetic, logic, shifts, bitfields, compares
    other    anything not recognised (printed, so the classifier can grow)

Usage:
    python -X utf8 tools/analysis/a64_category_gap.py \
        --asm build/tmp/game-v6-both.s \
        --obj build/game-uniform-both/sample_closed.c.o \
        --obj build/game-uniform-both/sample_seed.c.o \
        --index build/game-uniform-both/compare.json
"""

from __future__ import annotations

import argparse
import collections
import json
import re
import subprocess
from pathlib import Path

DEFAULT_NDK = Path(
    r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin")

SECTION_RE = re.compile(r"^Disassembly of section \.text\.(L_[0-9A-F]{8}):")
INSN_RE = re.compile(r"^\s+[0-9a-f]+:\s+(\S+)\s*(.*)$")
LABEL_RE = re.compile(r"^(L_[0-9A-F]{8}):")
SIMD_RE = re.compile(r"\b[vqdshb]\d+\b")

BRANCH = {"b", "bl", "br", "blr", "ret", "cbz", "cbnz", "tbz", "tbnz"}
FLAGS = {"cset", "csetm", "csel", "csinc", "csinv", "csneg", "ccmp", "ccmn",
         "mrs", "msr", "csdb"}
MOVS = {"mov", "movz", "movn", "movk"}
LOADS = {"ldr", "str", "ldp", "stp", "ldur", "stur", "ldrb", "strb", "ldrh",
         "strh", "ldrsb", "ldrsh", "ldrsw", "prfm", "ldar", "stlr"}
ALU = {"add", "adds", "sub", "subs", "adc", "sbc", "and", "ands", "orr", "eor",
       "bic", "bics", "orn", "eon", "lsl", "lsr", "asr", "ror", "neg", "negs",
       "mvn", "mul", "madd", "msub", "smull", "umull", "smulh", "umulh",
       "sdiv", "udiv", "adr", "adrp", "ubfx", "sbfx", "bfi", "bfxil", "bfm",
       "sbfm", "ubfm", "uxtb", "uxth", "uxtw", "sxtb", "sxth", "sxtw", "rev",
       "rev16", "rev32", "rbit", "clz", "cls", "cmp", "cmn", "tst", "extr",
       "crc32b", "crc32h", "crc32w", "crc32x", "crc32cb", "crc32ch", "addv"}


def classify(mnemonic: str, operands: str) -> str:
    m = mnemonic.lower()
    if m.startswith("b.") or m.startswith("bc."):
        return "branch"
    if m in BRANCH:
        return "branch"
    if m in FLAGS:
        return "flags"
    if m.startswith("f") and m not in ("fence",):
        return "fp"
    if SIMD_RE.search(operands):
        return "fp"
    if "[sp" in operands:
        return "slot"
    if m in LOADS:
        return "mem"
    if m in MOVS:
        return "mov"
    if m in ALU:
        return "alu"
    return "other"


def read_text(path: Path, wanted: set[str]):
    counts: dict[str, collections.Counter] = {}
    unknown: collections.Counter = collections.Counter()
    cur = None
    with path.open(encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if not line[:1].isspace():
                # Only a function label changes the current function; local
                # labels such as `.L6F001000_b0:` sit in column 0 too and must
                # not end the function they belong to.
                m = LABEL_RE.match(line)
                if m:
                    cur = m.group(1) if m.group(1) in wanted else None
                    if cur is not None:
                        counts[cur] = collections.Counter()
                continue
            if cur is None:
                continue
            t = line.strip()
            if not t or t[0] in ".#/;" or t.endswith(":"):
                continue
            parts = t.split(None, 1)
            cat = classify(parts[0], parts[1] if len(parts) > 1 else "")
            counts[cur][cat] += 1
            if cat == "other":
                unknown[parts[0].lower()] += 1
    return counts, unknown


def read_obj(path: Path, wanted: set[str], objdump: Path):
    d = subprocess.run([str(objdump), "-d", "--no-show-raw-insn", str(path)],
                       capture_output=True, text=True, errors="replace")
    if d.returncode != 0:
        raise SystemExit("objdump failed: %s" % d.stderr[-2000:])
    counts: dict[str, collections.Counter] = {}
    cur = None
    for line in d.stdout.splitlines():
        m = SECTION_RE.match(line)
        if m:
            cur = m.group(1) if m.group(1) in wanted else None
            if cur is not None:
                counts[cur] = collections.Counter()
            continue
        if cur is None:
            continue
        m = INSN_RE.match(line)
        if m:
            counts[cur][classify(m.group(1), m.group(2))] += 1
    return counts


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--asm", type=Path, required=True)
    ap.add_argument("--obj", type=Path, action="append", required=True)
    ap.add_argument("--index", type=Path, required=True)
    ap.add_argument("--ndk", type=Path, default=DEFAULT_NDK)
    ap.add_argument("--top-other", type=int, default=12)
    args = ap.parse_args()

    wanted = {row["fn"] for row in json.loads(args.index.read_text("utf-8"))}
    a64, unknown = read_text(args.asm, wanted)
    c: dict[str, collections.Counter] = {}
    for obj in args.obj:
        c.update(read_obj(obj, wanted, args.ndk / "llvm-objdump.exe"))
    shared = sorted(set(a64) & set(c))
    print("functions: %d in asm, %d in C, %d shared" %
          (len(a64), len(c), len(shared)))

    tot_a = collections.Counter()
    tot_c = collections.Counter()
    for fn in shared:
        tot_a.update(a64[fn])
        tot_c.update(c[fn])
    sa, sc = sum(tot_a.values()), sum(tot_c.values())
    print("%-8s %10s %7s %10s %7s %9s" %
          ("category", "a64", "share", "c", "share", "delta"))
    for cat in sorted(set(tot_a) | set(tot_c),
                      key=lambda k: -(tot_a[k] - tot_c[k])):
        da, dc = tot_a[cat], tot_c[cat]
        print("%-8s %10d %6.1f%% %10d %6.1f%% %+9d" %
              (cat, da, 100.0 * da / sa, dc, 100.0 * dc / sc, da - dc))
    print("%-8s %10d %7s %10d %7s %+9d" %
          ("total", sa, "", sc, "", sa - sc))

    if unknown:
        print("unclassified a64 mnemonics:", unknown.most_common(args.top_other))


if __name__ == "__main__":
    main()

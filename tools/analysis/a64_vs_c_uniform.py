"""Uniform per-function A64-vs-clang ratio for a module whose C TU is too large.

`a64_vs_c_ratio.py` compiles the whole generated C translation unit, which is
practical for the small support DLLs but not for `game` (297 MB, 253k
functions in one TU).  This tool extracts a *uniform* pseudo-random slice of
the functions before compiling, so the aggregate ratio estimates the module
instead of the sample:

* every function whose A64 body has at least `--min-a64` instructions enters
  the population with probability `--rate`, independent of how large it is;
* the ratio of sums over that sample is an unbiased estimate of the module's
  ratio of sums, and `--bootstrap` reports a 95% interval for it.

Each sampled function also records its guest SSE/x87 instruction count, which
splits the result into the plain-integer population and the exactness
population that implements MXCSR/NaN/denormal/f80 work the old C path never
had.

Usage:
    python tools/analysis/a64_vs_c_uniform.py --module game --extract
    python tools/analysis/a64_vs_c_uniform.py --module game --compile
"""

from __future__ import annotations

import argparse
import json
import random
import re
import statistics
import subprocess
import sys
from pathlib import Path

DEFAULT_NDK = Path(
    r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin"
)
CFLAGS = (
    "--target=aarch64-none-linux-android26",
    "-O2",
    "-fPIC",
    "-ffunction-sections",
    "-fdata-sections",
    "-fno-omit-frame-pointer",
    "-DWC3_DEBUG=0",
    "-DNDEBUG",
)

SECTION_RE = re.compile(r"^Disassembly of section \.text\.(L_[0-9A-F]{8}):")
INSN_RE = re.compile(r"^\s+[0-9a-f]+:")
LABEL_RE = re.compile(r"^(L_[0-9A-F]{8}):")
FUNC_RE = re.compile(r"^void (L_[0-9A-F]{8})\(")
GUEST_RE = re.compile(r"/\*\s*[0-9A-Fa-f]{8}:\s*([a-z0-9]+)")

# Mnemonics whose lowering implements x86 FP semantics the C corpus lacks:
# MXCSR rounding, NaN/denormal fix-ups and exact 80-bit x87 arithmetic.
X87 = {
    "fadd", "faddp", "fsub", "fsubp", "fsubr", "fsubrp", "fmul", "fmulp",
    "fdiv", "fdivp", "fdivr", "fdivrp", "fsqrt", "fprem", "fprem1", "frndint",
    "fscale", "f2xm1", "fyl2x", "fyl2xp1", "fpatan", "fsin", "fcos", "fsincos",
    "fptan", "fxtract", "fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp",
    "fcomi", "fcomip", "fucomi", "fucomip", "fchs", "fabs", "ftst", "fxam",
    "fld", "fst", "fstp", "fild", "fist", "fistp", "fisttp", "fldz", "fld1",
    "fldpi", "fldl2t", "fldl2e", "fldln2", "fldlg2", "fldcw", "fnstcw",
    "fstcw", "fnstsw", "fstsw", "fstenv", "fnstenv", "fldenv", "fsave",
    "fnsave", "frstor", "fninit", "finit", "fnclex", "fclex", "fnop",
    "fbld", "fbstp",
}
SSE = {
    "movss", "movaps", "movups", "movdqa", "movdqu", "movq", "movd", "movlps",
    "movhps", "movlhps", "movhlps", "addss", "subss", "mulss", "divss",
    "minss", "maxss", "sqrtss", "rcpss", "rsqrtss", "addps", "subps", "mulps",
    "divps", "minps", "maxps", "sqrtps", "rcpps", "rsqrtps", "andps", "andnps",
    "orps", "xorps", "cmpps", "cmpss", "comiss", "ucomiss", "shufps", "shufpd",
    "unpcklps", "unpckhps", "cvtsi2ss", "cvtsi2sd", "cvtss2si", "cvttss2si",
    "cvtss2sd", "cvtsd2ss", "cvtdq2ps", "cvttps2dq", "cvtps2dq", "pxor",
    "pand", "pandn", "por", "paddb", "paddw", "paddd", "paddq", "psubb",
    "psubw", "psubd", "psubq", "pmullw", "pmulhw", "pmaddwd", "psllw",
    "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad", "pcmpeqb",
    "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd", "packsswb",
    "packssdw", "packuswb", "pextrw", "pinsrw", "pmovmskb", "psadbw",
    "pavgb", "pavgw", "pmaxub", "pminub", "pmaxsw", "pminsw", "pshufd",
    "pshuflw", "pshufhw", "movntps", "movntdq", "ldmxcsr", "stmxcsr",
}


def a64_counts(asm_dir: Path, module: str) -> dict[str, int]:
    paths = sorted((asm_dir / "split").glob(f"{module}.*.s"))
    if not paths:
        paths = [asm_dir / f"{module}.s"]
    counts: dict[str, int] = {}
    for path in paths:
        cur = None
        with path.open(encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = LABEL_RE.match(line)
                if m:
                    cur = m.group(1)
                    counts.setdefault(cur, 0)
                    continue
                if cur is None or not line.startswith(" "):
                    continue
                t = line.strip()
                if t and t[0] not in ".#/":
                    counts[cur] += 1
    return counts


def c_counts(obj: Path, objdump: Path) -> dict[str, int]:
    d = subprocess.run([str(objdump), "-d", "--no-show-raw-insn", str(obj)],
                       capture_output=True, text=True, errors="replace")
    if d.returncode != 0:
        sys.exit(f"objdump failed: {d.stderr[-2000:]}")
    counts: dict[str, int] = {}
    cur = None
    for line in d.stdout.splitlines():
        m = SECTION_RE.match(line)
        if m:
            cur = m.group(1)
            counts.setdefault(cur, 0)
            continue
        if cur is not None and INSN_RE.match(line):
            counts[cur] += 1
    return counts


def extract(args: argparse.Namespace) -> None:
    a64 = a64_counts(args.asm_dir, args.module)
    print(f"a64 functions: {len(a64)}", file=sys.stderr)
    rng = random.Random(args.seed)
    out = args.out_dir
    out.mkdir(parents=True, exist_ok=True)
    index: dict[str, dict] = {}
    for name in ("closed.c", "seed.c"):
        src = args.corpus / args.module / name
        if not src.exists():
            continue
        chosen: list[tuple[int, int]] = []
        cur = None
        start = 0
        total = 0
        x86 = 0
        special = 0
        first_fn_start = -1
        with src.open(encoding="utf-8", errors="replace") as fh:
            for line in fh:
                total += len(line)
                if cur is None:
                    m = FUNC_RE.match(line)
                    if m:
                        cur = m.group(1)
                        start = total - len(line)
                        if first_fn_start < 0:
                            first_fn_start = start
                        x86 = 0
                        special = 0
                    continue
                g = GUEST_RE.search(line)
                if g:
                    x86 += 1
                    if g.group(1) in X87 or g.group(1) in SSE:
                        special += 1
                    continue
                if line.startswith("}"):
                    av = a64.get(cur, 0)
                    if av >= args.min_a64 and rng.random() < args.rate:
                        chosen.append((start, total))
                        index.setdefault(cur, {"file": name, "a64": av,
                                               "x86": x86, "special": special})
                    cur = None
        with src.open(encoding="utf-8", errors="replace") as fh:
            head = fh.read(first_fn_start)
        pieces = [head]
        with src.open(encoding="utf-8", errors="replace") as fh:
            for begin, end in chosen:
                fh.seek(begin)
                pieces.append(fh.read(end - begin))
        dst = out / f"sample_{name}"
        dst.write_text("".join(pieces), encoding="utf-8")
        print(f"{dst}: {len(pieces) - 1} functions", file=sys.stderr)
    (out / "index.json").write_text(json.dumps(index, indent=1),
                                    encoding="utf-8")
    print(f"sampled {len(index)} functions", file=sys.stderr)


def compile_sample(args: argparse.Namespace) -> None:
    out = args.out_dir
    index = json.loads((out / "index.json").read_text(encoding="utf-8"))
    rows = []
    for name in ("closed.c", "seed.c"):
        src = out / f"sample_{name}"
        obj = out / f"sample_{name}.o"
        if not src.exists():
            continue
        r = subprocess.run(
            [str(args.ndk / "clang.exe"), *CFLAGS, "-I", "runtime/cpu",
             "-I", "runtime", "-I", ".", "-c", str(src), "-o", str(obj)],
            cwd=args.root, capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            sys.exit(f"clang failed: {r.stderr[-4000:]}")
        for fn, cv in c_counts(obj, args.ndk / "llvm-objdump.exe").items():
            if fn in index and cv > 0:
                rows.append({"fn": fn, "a64": index[fn]["a64"], "c": cv,
                             "x86": index[fn]["x86"],
                             "special": index[fn]["special"]})
    if not rows:
        sys.exit("no shared functions in the sample")

    def ratio(group: list[dict]) -> float:
        return sum(r["a64"] for r in group) / sum(r["c"] for r in group)

    plain = [r for r in rows if r["special"] == 0]
    exact = [r for r in rows if r["special"] > 0]
    for label, group in (("all", rows), ("plain", plain), ("sse/x87", exact)):
        print(f"{label:<9}{len(group):>6} fns  a64 {sum(r['a64'] for r in group):>9}"
              f"  c {sum(r['c'] for r in group):>9}  ratio {ratio(group):.3f}")
    print(f"median per-function ratio: "
          f"{statistics.median(r['a64'] / r['c'] for r in rows):.3f}")
    rng = random.Random(7)
    boot = sorted(ratio([rows[rng.randrange(len(rows))] for _ in range(len(rows))])
                  for _ in range(args.bootstrap))
    if boot:
        print(f"bootstrap 95% interval: {boot[int(0.025 * len(boot))]:.3f}"
              f" .. {boot[int(0.975 * len(boot)) - 1]:.3f}")
    rows.sort(key=lambda r: r["a64"], reverse=True)
    print(f"{'fn':<12}{'a64':>8}{'c':>8}{'ratio':>8}{'x86':>6}{'spc':>5}")
    for r in rows[:args.top]:
        print(f"{r['fn']:<12}{r['a64']:>8}{r['c']:>8}"
              f"{r['a64'] / r['c']:>8.2f}{r['x86']:>6}{r['special']:>5}")
    (out / "compare.json").write_text(json.dumps(rows, indent=1),
                                      encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", required=True)
    parser.add_argument("--root", type=Path, default=Path("."))
    parser.add_argument("--corpus", type=Path, default=Path("build/corpus-full"))
    parser.add_argument("--asm-dir", type=Path, default=Path("build/tmp/emit-full/asm"))
    parser.add_argument("--out-dir", type=Path, default=None)
    parser.add_argument("--ndk", type=Path, default=DEFAULT_NDK)
    parser.add_argument("--rate", type=float, default=0.012)
    parser.add_argument("--min-a64", type=int, default=50)
    parser.add_argument("--seed", type=int, default=424242)
    parser.add_argument("--bootstrap", type=int, default=2000)
    parser.add_argument("--top", type=int, default=25)
    parser.add_argument("--extract", action="store_true")
    parser.add_argument("--compile", action="store_true")
    args = parser.parse_args(argv)
    if args.out_dir is None:
        args.out_dir = Path("build") / f"{args.module}-uniform"
    if args.extract:
        extract(args)
    if args.compile:
        compile_sample(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

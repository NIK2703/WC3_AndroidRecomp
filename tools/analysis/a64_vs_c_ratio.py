"""Per-function instruction ratio: direct A64 emission vs the old C path.

The old recompiler lifted x86 to C and let clang compile it; the A64 emitter
writes the A64 text itself.  The two corpora do not cover the same function
set, so a total is not comparable: this tool counts instructions per lifted
function and reports both sides only on the intersection.

Counts come from the disassembler on both sides:

* A64  - ``.s`` text between ``L_<VA>:`` labels, directives excluded;
* C    - ``llvm-objdump -d`` on the object compiled from ``closed.c`` and
         ``seed.c`` with the product C-path flags, sections ``.text.L_<VA>``
         as emitted by ``-ffunction-sections``.

The C side is compiled here, not read from an old build, so the number is
reproducible: same NDK clang, same flags, generated C from the corpus.

Usage:
    python tools/analysis/a64_vs_c_ratio.py --modules Mssfast_a35 ijl15
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

DEFAULT_NDK = Path(
    r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin"
)
# The product C path compiled the corpus with the release flag set: -O2, frame
# pointer kept (WC3 frame_pointer), per-function sections for ICF.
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
GUEST_INSN_RE = re.compile(r"/\*\s*([0-9A-Fa-f]{8}):")
FUNC_RE = re.compile(r"^void (L_[0-9A-F]{8})\(")


def a64_counts(asm: Path) -> dict[str, int]:
    counts: dict[str, int] = {}
    current: str | None = None
    with asm.open(encoding="utf-8", errors="replace") as handle:
        for line in handle:
            label = LABEL_RE.match(line)
            if label:
                current = label.group(1)
                counts.setdefault(current, 0)
                continue
            if current is None:
                continue
            text = line.strip()
            if not text or text[0] in ".#/":
                continue
            counts[current] += 1
    return counts


def guest_counts(corpus: Path, module: str) -> dict[str, int]:
    """Unique guest instruction VAs per function, from the C comments."""
    counts: dict[str, set[str]] = {}
    current: str | None = None
    for name in ("closed.c", "seed.c"):
        path = corpus / module / name
        if not path.exists():
            continue
        with path.open(encoding="utf-8", errors="replace") as handle:
            for line in handle:
                fn = FUNC_RE.match(line)
                if fn:
                    current = fn.group(1)
                    counts.setdefault(current, set())
                    continue
                if current is None:
                    continue
                found = GUEST_INSN_RE.search(line)
                if found:
                    counts[current].add(found.group(1).upper())
    return {name: len(vas) for name, vas in counts.items()}


def c_counts(
    corpus: Path, module: str, out_dir: Path, clang: Path, objdump: Path
) -> dict[str, int]:
    counts: dict[str, int] = {}
    for name in ("closed.c", "seed.c"):
        source = corpus / module / name
        if not source.exists():
            continue
        obj = out_dir / f"{module}_{name}.o"
        cmd = [
            str(clang),
            *CFLAGS,
            "-I", "runtime/cpu",
            "-I", "runtime",
            "-I", ".",
            "-c", str(source),
            "-o", str(obj),
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
        if proc.returncode != 0:
            raise SystemExit(
                f"clang failed for {source} ({proc.returncode}):\n"
                f"{proc.stderr[-4000:]}"
            )
        dump = subprocess.run(
            [str(objdump), "-d", "--no-show-raw-insn", str(obj)],
            capture_output=True,
            text=True,
            errors="replace",
        )
        if dump.returncode != 0:
            raise SystemExit(f"objdump failed for {obj}: {dump.stderr[-2000:]}")
        current: str | None = None
        for line in dump.stdout.splitlines():
            section = SECTION_RE.match(line)
            if section:
                current = section.group(1)
                counts.setdefault(current, 0)
                continue
            if current is not None and INSN_RE.match(line):
                counts[current] += 1
    return counts


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--corpus", type=Path, default=Path("build/corpus-full"))
    parser.add_argument(
        "--asm-dir", type=Path, default=Path("build/a64-full/opt/asm")
    )
    parser.add_argument("--out-dir", type=Path, default=Path("build/c-measure"))
    parser.add_argument("--ndk", type=Path, default=DEFAULT_NDK)
    parser.add_argument("--modules", nargs="+", required=True)
    parser.add_argument("--json", type=Path, default=None)
    args = parser.parse_args(argv)

    clang = args.ndk / "clang.exe"
    objdump = args.ndk / "llvm-objdump.exe"
    args.out_dir.mkdir(parents=True, exist_ok=True)

    rows = []
    print(
        f"{'module':<14}{'funcs':>7}{'a64':>10}{'c-clang':>10}"
        f"{'a64/c':>8}{'better':>8}{'worse':>7}{'x86':>9}"
    )
    for module in args.modules:
        asm = args.asm_dir / f"{module}.s"
        if not asm.exists():
            print(f"{module}: no assembly at {asm}", file=sys.stderr)
            continue
        a64 = a64_counts(asm)
        c = c_counts(args.corpus, module, args.out_dir, clang, objdump)
        x86 = guest_counts(args.corpus, module)
        shared = sorted(set(a64) & set(c))
        if not shared:
            print(f"{module}: no shared functions", file=sys.stderr)
            continue
        a_sum = sum(a64[v] for v in shared)
        c_sum = sum(c[v] for v in shared)
        better = sum(1 for v in shared if a64[v] < c[v])
        worse = sum(1 for v in shared if a64[v] > c[v])
        x_sum = sum(x86.get(v, 0) for v in shared)
        rows.append(
            {
                "module": module,
                "functions": len(shared),
                "a64": a_sum,
                "c": c_sum,
                "a64_over_c": a_sum / c_sum,
                "better": better,
                "worse": worse,
                "same": len(shared) - better - worse,
                "x86": x_sum,
            }
        )
        print(
            f"{module:<14}{len(shared):>7}{a_sum:>10}{c_sum:>10}"
            f"{100.0 * a_sum / c_sum:>7.1f}%{better:>8}{worse:>7}{x_sum:>9}"
        )

    if rows:
        a = sum(r["a64"] for r in rows)
        c = sum(r["c"] for r in rows)
        x = sum(r["x86"] for r in rows)
        print(
            f"{'TOTAL':<14}{sum(r['functions'] for r in rows):>7}{a:>10}{c:>10}"
            f"{100.0 * a / c:>7.1f}%"
            f"{sum(r['better'] for r in rows):>8}"
            f"{sum(r['worse'] for r in rows):>7}{x:>9}"
        )
        print(
            f"ratio vs guest x86: A64 {100.0 * a / x:.1f}%   "
            f"C-clang {100.0 * c / x:.1f}%"
        )
    if args.json:
        import json

        args.json.write_text(json.dumps(rows, indent=2), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

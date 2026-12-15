#!/usr/bin/env python3
"""Attribute compiled A64 instructions to the guest x86 instructions they lift.

The generated C contains one commented line per guest instruction::

    c->eax = rd32((c->esi + 0x00000194u));   /* 6F1BB716: mov eax, dword ptr [esi + 0x194] */

Compiling that function with `-g` and then symbolizing every A64 address with
the full inline chain yields, for each A64 instruction, the outermost guest C
line: the call site inside the lifted function.  The comment on that line names
the guest x86 instruction, so the A64 budget can be aggregated by x86 shape.

This answers "which guest instruction shapes eat the A64 budget on the dynamic
path" with measured counts:

  * per x86 mnemonic (mov, fld, cmp, push, call, ...)
  * per x86 class
  * per function, together with the x86 instruction count from the comments
  * weighted by the simpleperf self-time of the function, so the result is a
    dynamic-path estimate rather than a whole-corpus average.

Only the selected functions are compiled, as a standalone translation unit,
with the product corpus flags (release defines).  The lifter never inlines one
`L_` function into another (guest calls go through `dispatch`), so per-function
codegen is representative.  Compiling selected functions is analysis, not a
product build.

Report-only: a static count is not a speedup claim and no device is used.

Usage::

    python tools/analysis/line_attribution.py \
        --functions reports/generated/inflation_hot_2026-12-11.json \
        --json reports/generated/line_attribution_hot.json
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
from collections import Counter, defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NDK = Path(r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin")
CLANG = NDK / "clang.exe"
OBJDUMP = NDK / "llvm-objdump.exe"
SYMBOLIZER = NDK / "llvm-symbolizer.exe"

TARGET = "--target=aarch64-none-linux-android26"
CFLAGS = [
    TARGET,
    "-std=c11", "-fPIC", "-fno-emulated-tls", "-ftls-model=global-dynamic",
    "-O2", "-g", "-fno-stack-protector", "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=0",
    "-fno-strict-aliasing", "-fwrapv", "-ffp-contract=off",
    "-Wno-macro-redefined",
    "-ffunction-sections", "-fdata-sections",
    "-DGVA_DELTA=0", "-DWC3_DEBUG=0", "-DNDEBUG",
    "-I", str(ROOT / "runtime/cpu"),
    "-I", str(ROOT / "runtime/guest"),
]

FUNC_START = re.compile(r"^void (L_[0-9A-F]{8})\(CPU \*(?:restrict )?c\)")
DEF_LINE = re.compile(r"^void (L_[0-9A-F]{8})\(CPU \*(?:restrict )?c\)\s*$")
DIRECT_REF = re.compile(r"WC3_DIRECT_[A-Z_]+\(\s*(L_[0-9A-F]{8})\s*,")
ALWAYS_REF = re.compile(r"WC3_DIRECT_CALL_CLEAN_ALWAYS\(\s*(L_[0-9A-F]{8})\s*,")
GHB_DEFINE = re.compile(r"^#define wc3_ghb \S+")
INSN_LINE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
SYM_HEADER = re.compile(r"^[0-9a-f]+ <(L_[0-9A-F]{8})>:$")
SYM_NAME = re.compile(r"L_[0-9A-F]{8}")
COMMENT = re.compile(r"/\*\s*([0-9A-Fa-f]{8}):\s*(.*?)\s*\*/")

X86_CLASSES = [
    ("x87", re.compile(r"^f[a-z]+")),
    ("sse", re.compile(r"^(addp|adds|subp|subs|mulp|muls|divp|divs|comis|ucomis|pxor|xorps|movss|movaps|movups|movdqa|movdqu|cvtsi2ss|cvtss2si|cvtss2sd|cvtsd2ss|shufps|unpck|padd|psub|pand|por|pcmpeq|pcmpgt|psll|psrl|psra|minps|maxps|sqrt|andps|orps|andnps)")),
    ("mov", re.compile(r"^mov(st|ss|sd|sx|zx|sxd|zxd|aps|ups|d|q)?\b|^movs[bdwq]\b|^movzx\b|^movsx\b")),
    ("push-pop", re.compile(r"^(push|pop)")),
    ("lea", re.compile(r"^lea\b")),
    ("arith", re.compile(r"^(add|sub|adc|sbb|inc|dec|neg|imul|mul|idiv|div|and|or|xor|not|shl|shr|sar|sal|rol|ror|rcl|rcr)\b")),
    ("cmp-test", re.compile(r"^(cmp|test)\b")),
    ("jcc", re.compile(r"^j[a-z]+\b|^loop\b")),
    ("call-ret", re.compile(r"^(call|ret|retn|leave)\b")),
    ("string", re.compile(r"^(rep|stos|lods|scas|cmps)")),
    ("other", re.compile(r"")),
]


def classify_x86(mnemonic: str) -> str:
    for name, rx in X86_CLASSES:
        if rx.match(mnemonic):
            return name
    return "other"


# Line-level mechanisms.  These are search patterns over the emitted C line;
# one line can belong to several categories, so they do not sum to the total.
LINE_PATTERNS = [
    ("call_clean", "WC3_DIRECT_CALL_CLEAN("),
    ("call_clean_always", "WC3_DIRECT_CALL_CLEAN_ALWAYS("),
    ("direct_tail", "WC3_DIRECT_TAIL"),
    ("flags_sub_full", "flags_sub("),
    ("flags_sub_mask", "flags_sub_mask("),
    ("flags_add_full", "flags_add("),
    ("push32", "push32("),
    ("stack_base", "STACK_BASE"),
]


def overhead_kind(text: str) -> str:
    """Classify an A64-attributed line that carries no guest comment."""
    if COMMENT.search(text):
        return "guest"
    s = text.strip()
    if "VS_LOAD" in s:
        return "x87_vs_load"
    if "VS_FLUSH" in s:
        return "x87_vs_flush"
    if "FPSR_BEGIN" in s or "FPSR_END" in s:
        return "x87_fpsr"
    if re.search(r"\bx87_ext st\[8\]", s):
        return "x87_stack_local"
    if re.search(r"uint32_t esp = c->esp", s) or re.match(r"c->esp = esp;", s):
        return "esp_local"
    if "xmm_local" in s:
        return "xmm_local"
    return "other"


def run(cmd: list[str], stdin: str | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, input=stdin, capture_output=True, text=True, errors="replace")


def _module_dir_map() -> dict[str, str]:
    return {
        "game.dll": "game", "war3.exe": "war3", "Storm_a35.dll": "Storm_a35",
        "Mss32_a35.dll": "Mss32_a35", "Mssfast_a35.m3d": "Mssfast_a35",
        "Mp3dec_a35.asi": "Mp3dec_a35", "ijl15.dll": "ijl15",
        "ver_IX86_3_a35.dll": "ver_IX86_3_a35",
    }


def extract_patched(root: Path, directory: str, names: list[str]) -> tuple[list[str], dict[str, dict], list[str]]:
    """Extract functions from the build-time patched corpus (split chunks).

    The patched chunks carry the pipeline output: a module prologue (includes,
    direct-call prototypes, guest-base/esp macros) followed by one definition
    per function.  The prologue is reused verbatim, and direct-call targets
    referenced by the selected bodies are declared explicitly.
    """
    mod_dir = root / directory
    files = sorted(p for p in mod_dir.glob("*.c"))
    wanted = set(names)
    index: dict[str, tuple[Path, int]] = {}
    includes: list[str] = []
    seen_includes: set[str] = set()
    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace").splitlines()
        for line in text:
            if line.startswith("#include"):
                if line not in seen_includes:
                    seen_includes.add(line)
                    includes.append(line)
        for i, line in enumerate(text):
            m = DEF_LINE.match(line)
            if m and m.group(1) in wanted and m.group(1) not in index:
                index[m.group(1)] = (path, i)
        if len(index) == len(wanted):
            break
    for required in ('#include "cpu.h"', '#include "direct_call.h"',
                     '#include "guest_base_local.h"'):
        if required not in seen_includes:
            seen_includes.add(required)
            includes.append(required)

    prologue: list[str] = []
    if files:
        first = files[0].read_text(encoding="utf-8", errors="replace").splitlines()
        for line in first:
            if DEF_LINE.match(line):
                break
            if line.startswith("#include"):
                continue
            prologue.append(line)

    lines: list[str] = list(includes)
    lines.extend(prologue)
    lines.append("#ifndef WC3_DIRECT_CALL_CLEAN_ALWAYS")
    lines.append("#define WC3_DIRECT_CALL_CLEAN_ALWAYS(fn, c) wc3_clean_##fn(c)")
    lines.append("#endif")
    lines.append("")
    meta: dict[str, dict] = {}
    missing: list[str] = []
    direct: set[str] = set()
    always: set[str] = set()
    bodies: list[tuple[str, str, int, list[str], str | None]] = []
    for name in names:
        entry = index.get(name)
        if entry is None:
            missing.append(name)
            continue
        path, start = entry
        text = path.read_text(encoding="utf-8", errors="replace").splitlines()
        end = len(text)
        for j in range(start + 1, len(text)):
            if text[j].startswith("void L_"):
                end = j
                break
        body = text[start:end]
        ghb: str | None = None
        for j in range(start - 1, -1, -1):
            if GHB_DEFINE.match(text[j]):
                ghb = text[j]
                break
        rel = f"{directory}/{path.name}"
        meta[name] = {"module": directory, "path": rel, "start": start + 1, "text": body}
        bodies.append((name, rel, start + 1, body, ghb))
        for line in body:
            for m in DIRECT_REF.finditer(line):
                direct.add(m.group(1))
            for m in ALWAYS_REF.finditer(line):
                always.add(m.group(1))
    for target in sorted(direct):
        lines.append(f"void {target}(CPU *c);")
    for target in sorted(always):
        lines.append(f"void wc3_clean_{target}(CPU *c);")
    lines.append("")
    for _name, rel, start, body, ghb in bodies:
        if ghb is not None:
            lines.append("#undef wc3_ghb")
            lines.append(ghb)
        lines.append(f'#line {start} "{rel}"')
        lines.extend(body)
        lines.append("")
    return lines, meta, missing


def extract(root: Path, requests: list[dict], max_funcs: int) -> tuple[list[str], dict[str, dict], list[str]]:
    """Return TU lines, per-function metadata keyed by symbol, and missing symbols."""
    module_dir = _module_dir_map()
    per_module: dict[str, list[str]] = defaultdict(list)
    for req in requests:
        per_module[req["module"]].append(req["function"])
    patched = any(
        (root / d).glob("*_closed_*.c") or (root / d).glob("*_seed_*.c")
        for d in module_dir.values() if (root / d).is_dir()
    )
    if patched:
        lines = ['#include "cpu.h"', ""]
        meta: dict[str, dict] = {}
        missing: list[str] = []
        for module, names in per_module.items():
            directory = module_dir.get(module)
            if directory is None or not (root / directory).is_dir():
                missing.extend(names)
                continue
            part, part_meta, part_missing = extract_patched(root, directory, names)
            lines.extend(part)
            meta.update(part_meta)
            missing.extend(part_missing)
        return lines, meta, missing

    lines = ['#include "cpu.h"', ""]
    meta: dict[str, dict] = {}
    missing: list[str] = []
    count = 0
    for module, names in per_module.items():
        directory = module_dir.get(module)
        if directory is None:
            missing.extend(names)
            continue
        for fname in ("closed.c", "seed.c"):
            path = root / directory / fname
            if not path.exists():
                continue
            text = path.read_text(encoding="utf-8", errors="replace").splitlines()
            starts: dict[str, int] = {}
            for i, line in enumerate(text):
                m = FUNC_START.match(line)
                if m and m.group(1) in names:
                    starts[m.group(1)] = i
            for name in list(names):
                if name not in starts:
                    continue
                start = starts[name]
                end = len(text)
                for j in range(start + 1, len(text)):
                    if text[j].startswith("void L_"):
                        end = j
                        break
                body = text[start:end]
                lines.append(f'#line {start + 1} "{directory}/{fname}"')
                lines.extend(body)
                lines.append("")
                meta[name] = {"module": module, "path": f"{directory}/{fname}",
                              "start": start + 1, "text": body}
                names.remove(name)
                count += 1
            # The other file is only searched for names still missing.
            if not names:
                break
        for name in names:
            missing.append(name)
        if count >= max_funcs:
            break
    return lines, meta, missing


def compile_tu(tmp: Path, src: Path) -> Path:
    obj = tmp / "hot.o"
    out = run([str(CLANG), *CFLAGS, "-c", str(src), "-o", str(obj)])
    if out.returncode != 0:
        raise SystemExit("compile failed:\n" + out.stderr[-4000:])
    return obj


def link_so(tmp: Path, obj: Path) -> Path:
    so = tmp / "hot.so"
    out = run([str(CLANG), TARGET, "-fuse-ld=lld", "-shared", "-o", str(so), str(obj)])
    if out.returncode != 0:
        raise SystemExit("link failed:\n" + out.stderr[-4000:])
    return so


def symbol_sizes(so: Path) -> dict[str, tuple[int, int]]:
    """symbol -> (value, size) for every defined L_<VA> symbol."""
    out = run([str(NDK / "llvm-nm.exe"), "-S", "--defined-only", str(so)])
    if out.returncode != 0:
        raise SystemExit("nm failed:\n" + out.stderr[-4000:])
    sizes: dict[str, tuple[int, int]] = {}
    for line in out.stdout.splitlines():
        parts = line.split()
        if len(parts) == 4 and SYM_NAME.fullmatch(parts[3]):
            sizes[parts[3]] = (int(parts[0], 16), int(parts[1], 16))
    return sizes


def disassemble(so: Path) -> dict[str, list[tuple[int, str, str]]]:
    """symbol -> [(address, mnemonic, operands)]."""
    out = run([str(OBJDUMP), "-d", "--no-show-raw-insn", str(so)])
    if out.returncode != 0:
        raise SystemExit("objdump failed:\n" + out.stderr[-4000:])
    sizes = symbol_sizes(so)
    functions: dict[str, list[tuple[int, str, str]]] = {}
    current = None
    for line in out.stdout.splitlines():
        m = SYM_HEADER.match(line.strip())
        if m:
            current = m.group(1)
            functions.setdefault(current, [])
            continue
        m = INSN_LINE.match(line)
        if m and current is not None:
            addr = int(m.group(1), 16)
            start, size = sizes.get(current, (0, 0))
            if size and not (start <= addr < start + size):
                continue
            functions[current].append((addr, m.group(2), m.group(3)))
    return functions


def symbolize(so: Path, addresses: list[int], chunk: int = 20000) -> dict[int, list[str]]:
    """address -> inline frame chain, innermost first.

    `llvm-symbolizer --inlines` prints one block per address; the frames run
    innermost to outermost.  The outermost frame is the lifted function's C
    line (the call site of an inlined helper).  Some helper bodies carry their
    own header location as the outermost frame, so the whole chain is kept and
    the caller picks the first frame that resolves to a lifted line.
    """
    result: dict[int, list[str]] = {}
    for start in range(0, len(addresses), chunk):
        part = addresses[start:start + chunk]
        stdin = "\n".join(f"0x{a:x}" for a in part) + "\n"
        out = run([str(SYMBOLIZER), f"--obj={so}", "--inlines", "--functions=none"], stdin=stdin)
        if out.returncode != 0:
            raise SystemExit("symbolizer failed:\n" + out.stderr[-4000:])
        groups: list[list[str]] = []
        current: list[str] = []
        for line in out.stdout.splitlines():
            if line.strip():
                current.append(line.strip())
            elif current:
                groups.append(current)
                current = []
        if current:
            groups.append(current)
        if len(groups) != len(part):
            raise SystemExit(f"symbolizer returned {len(groups)} blocks for {len(part)} addresses")
        for addr, frames in zip(part, groups):
            result[addr] = frames
    return result


def guest_offset(meta: dict, frames: list[str]) -> int | None:
    """Offset of the lifted C line inside `meta`, or None.

    Scan from the outermost frame inwards: the first frame that resolves to a
    line of this function is the call site that owns the instruction.
    """
    for loc in reversed(frames):
        try:
            path, lineno = loc.rsplit(":", 2)[0], loc.rsplit(":", 2)[1]
            line = int(lineno)
        except (ValueError, IndexError):
            continue
        if not path.replace("\\", "/").lower().endswith(meta["path"].lower()):
            continue
        offset = line - meta["start"]
        if 0 <= offset < len(meta["text"]):
            return offset
    return None


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", type=Path, default=ROOT / "build/corpus-full")
    ap.add_argument("--functions", type=Path,
                    default=ROOT / "reports/generated/inflation_hot_2026-12-11.json")
    ap.add_argument("--json", type=Path)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--keep", type=Path, help="keep the generated TU/object/library here")
    args = ap.parse_args(argv)

    doc = json.loads(args.functions.read_text(encoding="utf-8"))
    requests = doc["hot"] if isinstance(doc, dict) and "hot" in doc else doc
    if args.limit:
        requests = requests[:args.limit]
    weights = {r["function"]: r.get("self", 0.0) for r in requests}

    lines, meta, missing = extract(args.corpus, [dict(r) for r in requests],
                                   args.limit or len(requests))
    tmp_root = args.keep if args.keep else Path(tempfile.mkdtemp(prefix="wc3attr-"))
    tmp_root.mkdir(parents=True, exist_ok=True)
    src = tmp_root / "hot.c"
    src.write_text("\n".join(lines) + "\n", encoding="utf-8")
    obj = compile_tu(tmp_root, src)
    so = link_so(tmp_root, obj)
    functions = disassemble(so)

    wanted = [name for name in functions if name in meta]
    addresses = [addr for name in wanted for addr, _m, _o in functions[name]]
    print(f"functions compiled: {len(wanted)}  missing: {len(missing)}  "
          f"instructions: {len(addresses)}  symbolizing ...", flush=True)
    locations = symbolize(so, addresses)

    by_x86 = Counter()
    by_class = Counter()
    per_function: dict[str, dict] = {}
    line_kind: Counter = Counter()
    line_cat: Counter = Counter()
    top_lines: list[tuple[float, int, str, str]] = []
    weight_sum_line = sum(weights.get(n, 0.0) for n in wanted)
    unattributed = 0
    for name in wanted:
        insns = functions[name]
        m = meta[name]
        # x86 instructions of this function from the generated-C comments
        x86_by_class = Counter()
        x86_by_op = Counter()
        line_class: dict[int, tuple[str, str]] = {}
        seen_guest: set[str] = set()
        for off, text in enumerate(m["text"]):
            cm = COMMENT.search(text)
            if not cm:
                continue
            x86 = cm.group(2)
            op = x86.split()[0].lower() if x86.split() else "?"
            cls = classify_x86(op)
            line_class[off] = (cls, op)
            # One guest instruction can be split over several C statements
            # (e.g. a flags write plus the result write).  Count the guest
            # instruction once; every statement still attributes its A64 code
            # to it.
            va = cm.group(1)
            if va in seen_guest:
                continue
            seen_guest.add(va)
            x86_by_class[cls] += 1
            x86_by_op[op] += 1
        a64_by_class = Counter()
        a64_by_op = Counter()
        a64_by_line: Counter = Counter()
        for addr, _mnemonic, _ops in insns:
            off = guest_offset(m, locations.get(addr, []))
            a64_by_line[-1 if off is None else off] += 1
            if off is None or off not in line_class:
                unattributed += 1
                continue
            cls, op = line_class[off]
            a64_by_class[cls] += 1
            a64_by_op[op] += 1
        share = weights.get(name, 0.0) / weight_sum_line if weight_sum_line else 0.0
        for key, n in a64_by_line.items():
            if key < 0:
                line_kind["frame_or_line0"] += n
                if share:
                    top_lines.append((share * n / len(insns), n, name, "(frame/entry)"))
                continue
            text = m["text"][key]
            line_kind[overhead_kind(text)] += n
            if share:
                top_lines.append((share * n / len(insns), n, name, text.strip()[:120]))
            for catname, needle in LINE_PATTERNS:
                if needle in text:
                    line_cat[catname] += n
            if "c->xmm[" in text and "_wc3_xmm_local" in text:
                line_cat["xmm_flush"] += n
        per_function[name] = {
            "instructions": len(insns),
            "x86_instructions": sum(x86_by_class.values()),
            "self": weights.get(name, 0.0),
            "x86_by_class": dict(x86_by_class),
            "x86_by_op": dict(x86_by_op),
            "a64_by_class": dict(a64_by_class),
            "a64_by_op": dict(a64_by_op),
        }
        by_class.update(a64_by_class)
        by_x86.update(a64_by_op)

    total = sum(by_class.values())
    x86_total = sum(f["x86_instructions"] for f in per_function.values())
    print(f"attributed: {total} A64  ({unattributed} unattributed)  x86: {x86_total}  "
          f"ratio: {100.0 * total / max(x86_total, 1):.1f}%")
    print(f"\n{'x86 class':12s} {'x86':>7s} {'a64':>8s} {'a64/x86':>8s} {'share':>7s}")
    for cls in sorted(by_class, key=lambda c: -by_class[c]):
        x86n = sum(f["x86_by_class"].get(cls, 0) for f in per_function.values())
        print(f"{cls:12s} {x86n:7d} {by_class[cls]:8d} {by_class[cls] / max(x86n, 1):8.2f} "
              f"{100.0 * by_class[cls] / max(total, 1):6.2f}%")
    print(f"\n{'x86 mnemonic':12s} {'x86':>7s} {'a64':>8s} {'a64/x86':>8s} {'share':>7s}")
    for mn, n in by_x86.most_common(24):
        x86n = sum(f["x86_by_op"].get(mn, 0) for f in per_function.values())
        print(f"{mn:12s} {x86n:7d} {n:8d} {n / max(x86n, 1):8.2f} {100.0 * n / max(total, 1):6.2f}%")

    print(f"\n{'line kind':16s} {'a64':>7s} {'share':>7s}")
    for kind, n in line_kind.most_common():
        print(f"{kind:16s} {n:7d} {100.0 * n / max(total + unattributed, 1):6.2f}%")
    print(f"\n{'top dynamic lines':>0s} {'dyn%':>6s} {'a64':>4s}  line")
    for item in sorted(top_lines, reverse=True)[:10]:
        s, n, fn, txt = item
        print(f"{fn:12s} {100.0 * s:5.2f}% {n:4d}  {txt[:96]}")

    # Dynamic weighting: allocate a function's self-time over its A64
    # instructions uniformly, then aggregate the dynamic share per class.
    weight_sum = sum(f["self"] for f in per_function.values() if f["instructions"])
    dyn_class = Counter()
    dyn_x86 = 0.0
    dyn_a64 = 0.0
    for f in per_function.values():
        if not f["instructions"] or not f["self"]:
            continue
        share = f["self"] / weight_sum
        for cls, n in f["a64_by_class"].items():
            dyn_class[cls] += share * n / f["instructions"]
        dyn_a64 += f["self"] * f["instructions"]
        dyn_x86 += f["self"] * f["x86_instructions"]
    print(f"\ndynamic estimate (self-weighted, {weight_sum:.2f}% of samples): "
          f"ratio {100.0 * dyn_a64 / max(dyn_x86, 1):.1f}%")
    print(f"{'x86 class':12s} {'dyn share':>10s}")
    for cls, v in sorted(dyn_class.items(), key=lambda kv: -kv[1]):
        print(f"{cls:12s} {100.0 * v:9.2f}%")

    report = {
        "schema": 1,
        "tool": "line_attribution",
        "report_only": True,
        "source": str(args.functions),
        "flags": CFLAGS,
        "functions": len(per_function),
        "missing": missing,
        "attributed_instructions": total,
        "unattributed_instructions": unattributed,
        "x86_instructions": x86_total,
        "ratio_percent": 100.0 * total / max(x86_total, 1),
        "by_class": dict(by_class),
        "by_x86": dict(by_x86),
        "line_kind": dict(line_kind),
        "line_categories": dict(line_cat),
        "top_weighted_lines": [
            {"share_percent": 100.0 * s, "a64": n, "function": fn, "line": txt}
            for s, n, fn, txt in sorted(top_lines, reverse=True)[:30]
        ],
        "dynamic_share_percent": {k: 100.0 * v for k, v in dyn_class.items()},
        "dynamic_ratio_percent": 100.0 * dyn_a64 / max(dyn_x86, 1),
        "weight_sum_percent": weight_sum,
        "per_function": per_function,
    }
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())

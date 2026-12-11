#!/usr/bin/env python3
"""Independent write-back check for the gpr_local pass.

The pass promotes guest GPRs to C locals and must store them back into the
CPU struct at every guest-call and return boundary.  A register whose only
write is a byte/half setter (SET8L/SET8H/SET16) used to be invisible to the
pass's write scan, so a callee read a stale value (the 2026-12-11 Storm base
path failure).

This checker deliberately does not reuse the pass analysis.  It reads the
pre-pass input, records every GPR that a setter macro writes, and requires the
post-pass body to contain either

  * the direct CPU write still in place (through register or skipped function),
    `SET8L(c->R, ...)` / `SET8H(c->R, ...)` / `SET16(c->R, ...)`, or
  * a write-back `c->R = R;` somewhere in the function (the pass flushes the
    assigned set at every boundary, including the final return).

Usage:
  python tools/analysis/gpr_writeback_check.py \
      --inputs-list build/tmp_gpr_all/inputs.txt \
      --output-dir build/tmp_gpr_all/out_fix2 \
      --report build/tmp_gpr_all/writeback_fix2.json
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

GPRS = ("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp")
GPR_ALT = "|".join(GPRS)

FUNC_RE = re.compile(
    r"^(?:static\s+)?(?:void|int|uint32_t|uint64_t|int32_t|int64_t|"
    r"uint8_t|uint16_t)\s+([A-Za-z_]\w*)\s*\(")
# Setter macros whose first argument is the destination GPR.
WRITE_RE = re.compile(r"\b(?:SET8L|SET8H|SET16)\s*\(\s*c\s*->\s*(" + GPR_ALT + r")\b")
DIRECT_RE = re.compile(r"\b(?:SET8L|SET8H|SET16)\s*\(\s*c\s*->\s*(" + GPR_ALT + r")\b")
FLUSH_RE = re.compile(r"c\s*->\s*(" + GPR_ALT + r")\s*=\s*(" + GPR_ALT + r")\s*;")


def functions(lines: list[str]):
    """Yield (name, body_lines) for each top-level generated function."""
    i = 0
    n = len(lines)
    while i < n:
        match = FUNC_RE.match(lines[i])
        if not match or lines[i].rstrip().endswith(";"):
            i += 1
            continue
        name = match.group(1)
        body: list[str] = []
        depth = 0
        seen_open = False
        while i < n:
            line = lines[i]
            body.append(line)
            depth += line.count("{") - line.count("}")
            if "{" in line:
                seen_open = True
            i += 1
            if seen_open and depth == 0:
                break
        yield name, body


def written_gprs(body: list[str]) -> set[str]:
    regs: set[str] = set()
    for line in body:
        for match in WRITE_RE.finditer(line):
            regs.add(match.group(1))
    return regs


def has_writeback(body: list[str], reg: str) -> bool:
    for line in body:
        for match in DIRECT_RE.finditer(line):
            if match.group(1) == reg:
                return True
        for match in FLUSH_RE.finditer(line):
            if match.group(1) == reg and match.group(2) == reg:
                return True
    return False


def read_functions(path: Path) -> dict[str, list[str]]:
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    return {name: body for name, body in functions(lines)}


def resolve_inputs(list_path: Path, root: Path) -> list[Path]:
    paths: list[Path] = []
    for raw in list_path.read_text(encoding="utf-8").splitlines():
        raw = raw.strip()
        if not raw:
            continue
        candidate = Path(raw)
        if not candidate.is_absolute():
            candidate = root / candidate
        paths.append(candidate)
    return paths


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inputs-list", type=Path,
                        help="file with one pre-pass source path per line")
    parser.add_argument("--input-dir", type=Path,
                        help="flat directory of pre-pass sources")
    parser.add_argument("--output-dir", type=Path, required=True,
                        help="flat directory of post-pass sources")
    parser.add_argument("--root", type=Path, default=Path.cwd(),
                        help="base for relative paths in --inputs-list")
    parser.add_argument("--report", type=Path, default=None,
                        help="optional JSON report path")
    parser.add_argument("--max-examples", type=int, default=20)
    args = parser.parse_args(argv)

    if not args.inputs_list and not args.input_dir:
        parser.error("one of --inputs-list or --input-dir is required")

    inputs = (resolve_inputs(args.inputs_list, args.root)
              if args.inputs_list else sorted(args.input_dir.glob("*.c")))

    checked = 0
    written = 0
    missing_out = 0
    violations: list[dict[str, str]] = []
    per_file: dict[str, int] = {}

    for src in inputs:
        out = args.output_dir / src.name
        if not out.exists():
            missing_out += 1
            continue
        in_funcs = read_functions(src)
        out_funcs = read_functions(out)
        file_hits = 0
        for name, in_body in in_funcs.items():
            checked += 1
            regs = written_gprs(in_body)
            if not regs:
                continue
            written += len(regs)
            out_body = out_funcs.get(name)
            if out_body is None:
                continue
            for reg in sorted(regs):
                if not has_writeback(out_body, reg):
                    file_hits += 1
                    if len(violations) < args.max_examples:
                        violations.append(
                            {"file": src.name, "function": name, "register": reg})
        if file_hits:
            per_file[src.name] = file_hits

    report = {
        "inputs": len(inputs),
        "checked_functions": checked,
        "macro_written_registers": written,
        "missing_output_files": missing_out,
        "violations": sum(per_file.values()),
        "files_with_violations": len(per_file),
        "examples": violations,
    }
    text = json.dumps(report, indent=2)
    print(text)
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(text + "\n", encoding="utf-8")
    return 0 if report["violations"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Emit an A64 integer slice and its VA -> function dispatch table.

The product bridge (`runtime/guest/a64_bridge.c`) consumes an immutable
`Wc3A64Entry { va, fn }` table.  This tool is the development/build-time half:
it runs the x86aot text backend in --program mode over a closed, import-free
integer slice, validates the generated assembly, and writes:

  <name>.s             the emitted closure
  <name>_table.c       the strong `wc3_a64_slice_install()` table
  <name>_manifest.json schema-1 evidence (region, symbols, hashes)

The generated game code is not committed; the caller supplies the licensed
`war3.exe`.  The tool is development-side, like tools/x86aot_s1/README.md.

A slice entry is `VA:SIZE`, e.g. `--entry 0x4146B0:3`.  The emitter region is
the union of the entries (min VA, max end).  Import-free slices only: an
import needs an explicit slot map and the text `uxtw` fix, neither of which
this tool guesses.  x87/MMX/SSE slices belong to M2/ADR-042 and are rejected.

`--emit-arg` forwards one extra emitter flag (repeatable), for example
`--emit-arg=--elide-unused-frame`.  Structural flags (`--image`, `--va`,
`--size`, `--program`, `--entry`, `--out`, `--machine`) stay owned by this
tool, and the accepted list is written to the manifest as `emit_args` so an
A/B slice names the exact emitter inputs.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Sequence

SCHEMA = 1
KIND = "x86aot-slice-table"
INSTALL_FN = "wc3_a64_slice_install"
GLOBAL_RE = re.compile(r"^\s*\.global\s+(L_([0-9A-Fa-f]{8}))\s*$")
CALL_RE = re.compile(r"^\s*(bl|b|b\.[a-z]+|cbz|cbnz|tbz|tbnz)\s+(\S+)")
INDIRECT_RE = re.compile(r"^\s*(br|blr)\s+")
SLOT_LOAD_RE = re.compile(r"ldr\s+x11,\s*\[x27,\s*w12\]")
NAME_RE = re.compile(r"^[A-Za-z0-9_.-]+$")
IMPORT_ENTRY = "wc3_a64_host_entry"
STRUCTURAL_EMIT_ARGS = frozenset(
    {"--image", "--va", "--size", "--program", "--entry", "--out", "--machine"}
)


class SliceError(ValueError):
    """The slice input or the emitted assembly is not usable."""


def validate_emit_args(emit_args: Sequence[str]) -> None:
    """Reject emitter flags that would break this tool's output contract."""
    for arg in emit_args:
        if not arg.startswith("--"):
            raise SliceError(f"emit arg {arg!r} must start with --")
        name = arg.split("=", 1)[0]
        if name in STRUCTURAL_EMIT_ARGS:
            raise SliceError(f"emit arg {name} is owned by the generator")


@dataclass(frozen=True)
class Entry:
    va: int
    size: int

    @property
    def end(self) -> int:
        return self.va + self.size

    def as_json(self) -> dict[str, str]:
        return {"va": f"0x{self.va:08X}", "size": f"0x{self.size:X}"}


def parse_entry(text: str) -> Entry:
    if ":" not in text:
        raise SliceError(f"entry {text!r} is not VA:SIZE")
    va_text, size_text = text.split(":", 1)
    try:
        va = int(va_text, 0)
        size = int(size_text, 0)
    except ValueError as exc:
        raise SliceError(f"entry {text!r} is not hexadecimal") from exc
    if not (0 < va < 0x100000000):
        raise SliceError(f"entry {text!r}: VA must be a nonzero 32-bit address")
    if not (0 < size <= 0x10000000):
        raise SliceError(f"entry {text!r}: SIZE must be in 1..0x10000000")
    if va + size > 0x100000000:
        raise SliceError(f"entry {text!r}: range crosses 4 GiB")
    return Entry(va, size)


def region(entries: Sequence[Entry]) -> tuple[int, int]:
    if not entries:
        raise SliceError("at least one --entry is required")
    lo = min(e.va for e in entries)
    hi = max(e.end for e in entries)
    return lo, hi - lo


def collect_symbols(asm: str) -> list[tuple[int, str]]:
    found: dict[int, str] = {}
    for line in asm.splitlines():
        m = GLOBAL_RE.match(line)
        if m:
            name = m.group(1)
            found[int(m.group(2), 16)] = name
    return sorted(found.items())


def validate_asm(asm: str, symbols: Sequence[tuple[int, str]]) -> None:
    names = {name for _, name in symbols}
    if SLOT_LOAD_RE.search(asm):
        raise SliceError(
            "the text emitter printed `ldr x11, [x27, w12]`; an import slot "
            "needs the uxtw fix and an explicit slot map"
        )
    if IMPORT_ENTRY in asm:
        raise SliceError(
            "the slice reaches an import; import-free integer slices only"
        )
    if "x86aot_x87_enter" in asm:
        raise SliceError("the slice uses x87/SSE state (M2/ADR-042), not an integer slice")
    for line in asm.splitlines():
        if INDIRECT_RE.match(line):
            raise SliceError(
                "the slice contains an indirect branch/call; only statically "
                "closed direct calls are accepted"
            )
        m = CALL_RE.match(line)
        if not m:
            continue
        target = m.group(2)
        if target.startswith(".L"):
            continue
        if target in names:
            continue
        raise SliceError(
            f"call/branch target {target} is not one of the emitted "
            f"functions: {', '.join(sorted(names))}"
        )


def emit_table(symbols: Sequence[tuple[int, str]], name: str) -> str:
    if not symbols:
        raise SliceError("the emitter produced no L_<VA> functions")
    externs = "\n".join(f"extern void {sym}(void);" for _, sym in symbols)
    rows = "\n".join(
        f"    {{ 0x{va:08X}u, &{sym} }}," for va, sym in symbols
    )
    return f"""\
/* Generated by tools/x86aot_s1/slice_table.py; do not edit.
 * Slice: {name}.  Game code is generated from the licensed war3.exe. */
#if defined(__aarch64__)
#include "a64_bridge.h"

{externs}

static const Wc3A64Entry k_wc3_a64_slice[] = {{
{rows}
}};

int {INSTALL_FN}(void)
{{
    return wc3_a64_dispatch_set_entries(
        k_wc3_a64_slice,
        sizeof k_wc3_a64_slice / sizeof k_wc3_a64_slice[0]);
}}
#else
int {INSTALL_FN}(void) {{ return 0; }}
#endif
"""


def _find_emitter(explicit: str | None) -> str | None:
    candidate = explicit or os.environ.get("X86AOT_EMIT") or shutil.which("x86aot_s1emit")
    if candidate and Path(candidate).is_file():
        return str(Path(candidate))
    return None


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_slice(
    image: Path,
    entries: Sequence[Entry],
    emitter: str,
    out_dir: Path,
    name: str,
    emit_args: Sequence[str] = (),
) -> dict[str, object]:
    if not NAME_RE.fullmatch(name):
        raise SliceError(f"name {name!r} must match [A-Za-z0-9_.-]+")
    if not image.is_file():
        raise SliceError(f"image not found: {image}")
    if len({entry.va for entry in entries}) != len(entries):
        raise SliceError("duplicate --entry VA")
    validate_emit_args(emit_args)
    lo, size = region(entries)
    out_dir.mkdir(parents=True, exist_ok=True)
    asm_path = out_dir / f"{name}.s"
    cmd = [
        emitter,
        "--image", str(image),
        "--va", f"0x{lo:X}",
        "--size", str(size),
        "--program",
    ]
    cmd += list(emit_args)
    for entry in entries:
        cmd += ["--entry", f"0x{entry.va:X}"]
    cmd += ["--out", str(asm_path)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise SliceError(
            f"x86aot_s1emit failed ({proc.returncode}): "
            f"{proc.stderr.strip() or proc.stdout.strip()}"
        )
    asm = asm_path.read_text(encoding="utf-8")
    symbols = collect_symbols(asm)
    if not symbols:
        raise SliceError("the emitter wrote no .global L_<VA> symbols")
    outside = [va for va, _ in symbols if not (lo <= va < lo + size)]
    if outside:
        raise SliceError(
            "emitted function(s) outside the declared region: "
            + ", ".join(f"0x{va:08X}" for va in sorted(outside))
        )
    requested = {entry.va for entry in entries}
    missing = requested - {va for va, _ in symbols}
    if missing:
        raise SliceError(
            "entries missing from the emitted program: "
            + ", ".join(f"0x{va:08X}" for va in sorted(missing))
        )
    validate_asm(asm, symbols)
    table_path = out_dir / f"{name}_table.c"
    table_path.write_text(emit_table(symbols, name), encoding="utf-8")
    manifest = {
        "schema": SCHEMA,
        "kind": KIND,
        "image": image.name,
        "image_sha256": _sha256(image),
        "emitter": Path(emitter).name,
        "emitter_sha256": _sha256(Path(emitter)),
        "emit_args": list(emit_args),
        "region": {"va": f"0x{lo:08X}", "size": f"0x{size:X}"},
        "entries": [entry.as_json() for entry in entries],
        "symbols": [
            {"va": f"0x{va:08X}", "symbol": sym} for va, sym in symbols
        ],
        "asm": asm_path.name,
        "asm_sha256": _sha256(asm_path),
        "table": table_path.name,
        "table_sha256": _sha256(table_path),
    }
    manifest_path = out_dir / f"{name}_manifest.json"
    manifest_path.write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return manifest


def self_test() -> int:
    checks = 0

    def expect(ok: bool, message: str) -> None:
        nonlocal checks
        if not ok:
            raise AssertionError(message)
        checks += 1

    entry = parse_entry("0x4146D0:0x11")
    expect(entry.va == 0x4146D0 and entry.size == 0x11, "parse hex entry")
    expect(parse_entry("4194320:3").va == 0x400010, "parse decimal entry")
    for bad in ("0x4146D0", "0x4146D0:0", "0:4", "0x4146D0:nope"):
        try:
            parse_entry(bad)
        except SliceError:
            checks += 1
        else:
            raise AssertionError(f"{bad!r} should be rejected")

    asm = """\
    .global L_004146B0
    .global L_004146D0
L_004146B0:
    ret
L_004146D0:
    bl L_004146B0
    b .Ldone
.Ldone:
    ret
"""
    symbols = collect_symbols(asm)
    expect(len(symbols) == 2, "collect two symbols")
    validate_asm(asm, symbols)
    checks += 1

    try:
        validate_asm(asm + "    bl wc3_a64_host_entry\n", symbols)
    except SliceError:
        checks += 1
    else:
        raise AssertionError("import entry should be rejected")

    try:
        validate_asm(asm + "    ldr x11, [x27, w12]\n", symbols)
    except SliceError:
        checks += 1
    else:
        raise AssertionError("unfixed slot load should be rejected")

    try:
        validate_asm(asm + "    bl x86aot_x87_enter\n", symbols)
    except SliceError:
        checks += 1
    else:
        raise AssertionError("x87 entry should be rejected")

    for bad in ("    br x8\n", "    blr x8\n"):
        try:
            validate_asm(asm + bad, symbols)
        except SliceError:
            checks += 1
        else:
            raise AssertionError("indirect branch/call should be rejected")

    expect(NAME_RE.fullmatch("war3_pair") is not None, "name accepts a stem")
    expect(NAME_RE.fullmatch("../war3") is None, "name rejects a path")
    expect(NAME_RE.fullmatch("a b") is None, "name rejects a space")

    validate_emit_args(["--elide-unused-frame"])
    checks += 1
    for bad in (["--machine"], ["--out=x.s"], ["--entry=0x1:2"], ["nope"]):
        try:
            validate_emit_args(bad)
        except SliceError:
            checks += 1
        else:
            raise AssertionError(f"emit arg {bad!r} should be rejected")

    try:
        validate_asm(
            ".global L_004146B0\nL_004146B0:\n    bl L_004146D0\n", symbols[:1]
        )
    except SliceError:
        checks += 1
    else:
        raise AssertionError("call outside the emitted set should be rejected")

    table = emit_table(symbols, "self")
    expect(INSTALL_FN in table, "table defines the install function")
    expect("0x004146B0u, &L_004146B0" in table, "table row 0")
    expect("0x004146D0u, &L_004146D0" in table, "table row 1")
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "t.c"
        path.write_text(table, encoding="utf-8")
        expect(path.read_text(encoding="utf-8") == table, "table round trip")
    print(f"slice_table: self-test ok ({checks} checks)")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="licensed war3.exe")
    parser.add_argument("--entry", action="append", default=[], metavar="VA:SIZE")
    parser.add_argument("--emit", help="x86aot_s1emit binary (or $X86AOT_EMIT)")
    parser.add_argument("--out-dir", type=Path, default=Path("."))
    parser.add_argument("--name", default="slice")
    parser.add_argument(
        "--emit-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="extra emitter flag, for example --emit-arg=--elide-unused-frame",
    )
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    if args.self_test:
        try:
            return self_test()
        except AssertionError as exc:
            print(f"slice_table: self-test FAIL: {exc}", file=sys.stderr)
            return 1

    if not args.image or not args.entry:
        parser.error("--image and at least one --entry are required")
    emitter = _find_emitter(args.emit)
    if not emitter:
        print(
            "slice_table: unavailable (x86aot_s1emit not found; use --emit "
            "or $X86AOT_EMIT)",
            file=sys.stderr,
        )
        return 2
    try:
        entries = [parse_entry(text) for text in args.entry]
        manifest = run_slice(
            args.image, entries, emitter, args.out_dir, args.name, args.emit_arg
        )
    except SliceError as exc:
        print(f"slice_table: FAIL: {exc}", file=sys.stderr)
        return 1
    print(
        "slice_table: ok "
        f"({len(manifest['symbols'])} function(s), "
        f"{manifest['region']['size']} bytes, "
        f"{args.out_dir / (args.name + '_table.c')})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

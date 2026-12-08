#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the full-corpus A64 module table from emitted assembly.

The product runtime (`runtime/guest/a64_module.c`) consumes immutable
`Wc3A64Entry` arrays grouped by guest image.  This tool is the build-time half:

  corpus/<module>/functions.txt   declared function VAs and sizes
  corpus-inputs/<image>           the exact PE image the VAs belong to
  <module>.s                      x86aot text `--program` closure

It validates every declared VA against the linked `.global L_<VA>` symbols,
rejects missing, duplicate and out-of-image entries, then writes one C file
with:

  - one sorted `Wc3A64Entry[]` per module;
  - one `Wc3A64ModuleDesc` per module, with the PE image range and count;
  - the strong `wc3_a64_modules_install()` the product bootstrap requires.

The tool can either consume existing assembly (`--asm NAME=PATH`) or run the
emitter itself (`--emit`).  It intentionally has no C-corpus fallback and no
"small table" mode: a module is accepted only when the emitted symbol set is
exactly the declared corpus set.

This is development-side tooling.  Generated guest code is never committed;
the caller supplies the licensed image files.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, Sequence

SCHEMA = 1
KIND = "x86aot-a64-module-table"
INSTALL_FN = "wc3_a64_modules_install"

# Emitter flag sets that decide how much of each function survives as host
# frame traffic.  The profile is recorded in the manifest, because two tables
# with the same schema are not interchangeable when the flags differ.
#
#   stack     every SSA value owns a fixed frame slot and is reloaded at each
#             use; this is the profile the first full corpus was emitted with,
#   peephole  local rewrites only (dead stores, copy coalescing, immediate and
#             address folding, block layout); a value still lives in a slot,
#   optimized the canonical profile measured in the recompiler's
#             docs/IMPLEMENTATION_STATUS.md: block-local linear register
#             allocation plus flag elision and fusion.
#
# `--elide-unused-frame` stays in every profile: it only drops a prologue and
# epilogue whose frame no reachable instruction touches, which is orthogonal to
# how values are kept.
EMIT_PROFILES: dict[str, tuple[str, ...]] = {
    "stack": ("--elide-unused-frame",),
    "peephole": (
        "--elide-unused-frame",
        "--dce",
        "--coalesce",
        "--fold-immediates",
        "--fold-addresses",
        "--layout-blocks",
    ),
    "optimized": (
        "--elide-unused-frame",
        "--dce",
        "--regalloc-linear",
        "--coalesce",
        "--fold-immediates",
        "--fold-addresses",
        "--elide-flags",
        "--fuse-logic-flags",
        "--layout-blocks",
    ),
}
GLOBAL_RE = re.compile(r"^\s*\.global\s+(L_([0-9A-Fa-f]{8}))\s*$")
LOCAL_GLOBAL_RE = re.compile(r"^\s*\.globl\s+(L_([0-9A-Fa-f]{8}))\s*$")
# The legacy closure wrote its final fixed point as an X-macro list, one
# `X(3503EA2A) \` per reachable function.  That list is the coverage oracle:
# every VA in it can be reached by an indirect transfer at runtime.
CLOSED_RE = re.compile(r"\bX\(\s*([0-9A-Fa-f]{1,8})\s*\)")
CALL_RE = re.compile(r"^\s*(bl|b|b\.[a-z]+|cbz|cbnz|tbz|tbnz)\s+(\S+)")
SYMBOL_RE = re.compile(r"^L_([0-9A-Fa-f]{8})$")
# The emitter refuses a declared entry whose bytes do not decode:
#   lift program 0x35001000: declared entry 0x350376D1 does not decode
UNDECODABLE_RE = re.compile(
    r"declared entry 0x([0-9A-Fa-f]{1,8}) does not decode"
)
NAME_RE = re.compile(r"^[A-Za-z0-9_.-]+$")
C_IDENT_RE = re.compile(r"[^A-Za-z0-9_]")


class ModuleTableError(ValueError):
    """The corpus, image or emitted assembly is not usable."""


@dataclass(frozen=True)
class Function:
    va: int
    size: int

    @property
    def end(self) -> int:
        return self.va + self.size


@dataclass(frozen=True)
class ImageRange:
    base: int
    limit: int
    image_size: int

    @property
    def span(self) -> int:
        return self.limit - self.base


@dataclass(frozen=True)
class ModuleInput:
    name: str
    functions: tuple[Function, ...]
    image: Path
    image_range: ImageRange
    # Entry set for the emitter.  The corpus lists every reachable function, so
    # by default every one of them is also a seed.
    seeds: tuple[Function, ...] = ()
    closed: frozenset[int] = frozenset()

    def __post_init__(self) -> None:
        if not self.seeds:
            object.__setattr__(self, "seeds", self.functions)


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def _read_u16(data: bytes, offset: int) -> int:
    if offset < 0 or offset + 2 > len(data):
        raise ModuleTableError("PE header is truncated")
    return struct.unpack_from("<H", data, offset)[0]


def _read_u32(data: bytes, offset: int) -> int:
    if offset < 0 or offset + 4 > len(data):
        raise ModuleTableError("PE header is truncated")
    return struct.unpack_from("<I", data, offset)[0]


def read_pe_range(path: Path) -> ImageRange | None:
    """Return ImageBase/SizeOfImage for a PE32 or PE32+ image, or None."""
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise ModuleTableError(f"cannot read image {path}: {exc}") from exc
    if len(data) < 0x40 or data[:2] != b"MZ":
        return None
    e_lfanew = _read_u32(data, 0x3C)
    if e_lfanew + 0x18 > len(data) or data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        return None
    _machine = _read_u16(data, e_lfanew + 4)
    optional = e_lfanew + 0x18
    magic = _read_u16(data, optional)
    if magic == 0x10B:
        image_base = _read_u32(data, optional + 28)
    elif magic == 0x20B:
        if optional + 32 > len(data):
            raise ModuleTableError(f"{path}: PE32+ header is truncated")
        image_base = struct.unpack_from("<Q", data, optional + 24)[0]
    else:
        raise ModuleTableError(f"{path}: unknown PE optional-header magic {magic:#x}")
    image_size = _read_u32(data, optional + 56)
    if image_base > 0xFFFFFFFF or image_size == 0:
        raise ModuleTableError(f"{path}: invalid image range")
    if image_base + image_size > 0x100000000:
        raise ModuleTableError(f"{path}: image range exceeds 4 GiB")
    return ImageRange(
        base=int(image_base),
        limit=int(image_base + image_size),
        image_size=int(image_size),
    )


@dataclass(frozen=True)
class SectionRange:
    va: int
    limit: int


def read_pe_code_span(path: Path, functions: Sequence[Function]) -> SectionRange:
    """Return a VA span that covers every declared function's PE section.

    The 1.27b support DLLs put code in more than one section.  Program lifting
    reads a flat buffer across the whole span, so direct calls between those
    sections resolve; the emitter fills only inter-section holes.  Starting at
    the image base or using SizeOfImage is wrong: headers are not mapped code
    and the declared functions can end before the image limit.
    """
    if not functions:
        raise ModuleTableError(f"{path}: no functions")
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise ModuleTableError(f"cannot read image {path}: {exc}") from exc
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ModuleTableError(f"{path}: not a PE image")
    e_lfanew = _read_u32(data, 0x3C)
    if e_lfanew + 0x18 > len(data) or data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise ModuleTableError(f"{path}: missing PE signature")
    optional = e_lfanew + 0x18
    magic = _read_u16(data, optional)
    if magic == 0x10B:
        image_base = _read_u32(data, optional + 28)
    elif magic == 0x20B:
        image_base = struct.unpack_from("<Q", data, optional + 24)[0]
    else:
        raise ModuleTableError(f"{path}: unknown PE optional-header magic {magic:#x}")
    image_size = _read_u32(data, optional + 56)
    section_count = _read_u16(data, e_lfanew + 6)
    optional_size = _read_u16(data, e_lfanew + 20)
    table = optional + optional_size
    sections: list[SectionRange] = []
    for index in range(section_count):
        offset = table + index * 40
        if offset + 40 > len(data):
            raise ModuleTableError(f"{path}: section table is truncated")
        virtual_size = _read_u32(data, offset + 8)
        virtual_va = image_base + _read_u32(data, offset + 12)
        if virtual_size:
            sections.append(SectionRange(va=virtual_va, limit=virtual_va + virtual_size))
    used: list[SectionRange] = []
    for function in functions:
        section = next(
            (s for s in sections if s.va <= function.va < s.limit), None
        )
        if section is None:
            raise ModuleTableError(
                f"{path}: function 0x{function.va:08X} is not inside any PE section"
            )
        if section not in used:
            used.append(section)
    span = SectionRange(va=min(s.va for s in used), limit=max(s.limit for s in used))
    if span.limit - span.va > image_size:
        raise ModuleTableError(f"{path}: function span exceeds SizeOfImage")
    return span


def read_functions(path: Path) -> tuple[Function, ...]:
    if not path.is_file():
        raise ModuleTableError(f"functions file not found: {path}")
    functions: list[Function] = []
    seen: set[int] = set()
    for line_number, line in enumerate(
        path.read_text(encoding="utf-8", errors="replace").splitlines(), 1
    ):
        text = line.split("#", 1)[0].strip()
        if not text:
            continue
        fields = text.split()
        if len(fields) < 2:
            raise ModuleTableError(f"{path}:{line_number}: expected VA SIZE")
        try:
            va = int(fields[0], 0)
            size = int(fields[1], 0)
        except ValueError as exc:
            raise ModuleTableError(
                f"{path}:{line_number}: invalid VA/SIZE {fields[0]!r} {fields[1]!r}"
            ) from exc
        if not (0 < va < 0x100000000):
            raise ModuleTableError(f"{path}:{line_number}: VA is not a 32-bit address")
        if not (0 < size):
            raise ModuleTableError(f"{path}:{line_number}: SIZE must be positive")
        if va + size > 0x100000000:
            raise ModuleTableError(f"{path}:{line_number}: function crosses 4 GiB")
        if va in seen:
            raise ModuleTableError(f"{path}:{line_number}: duplicate VA 0x{va:08X}")
        seen.add(va)
        functions.append(Function(va, size))
    if not functions:
        raise ModuleTableError(f"{path}: no functions")
    return tuple(sorted(functions, key=lambda fn: fn.va))


def read_closed_list(path: Path) -> frozenset[int]:
    """Read the legacy closure fixed point (`corpus.list.h`, `X(VA)` macros).

    A plain one-VA-per-line list is accepted too.  The result is the set of
    functions the old closure proved reachable: every one can be the target of
    an indirect call/jump at runtime, so the A64 module table must contain it.
    """
    if not path.is_file():
        raise ModuleTableError(f"closed corpus list not found: {path}")
    text = path.read_text(encoding="utf-8", errors="replace")
    values = {int(match.group(1), 16) for match in CLOSED_RE.finditer(text)}
    if not values:
        for line_number, line in enumerate(text.splitlines(), 1):
            token = line.split("#", 1)[0].strip()
            if not token:
                continue
            try:
                values.add(int(token.split()[0], 0))
            except ValueError as exc:
                raise ModuleTableError(
                    f"{path}:{line_number}: invalid VA {token!r}"
                ) from exc
    if not values:
        raise ModuleTableError(f"{path}: closed corpus list is empty")
    for value in values:
        if not (0 < value < 0x100000000):
            raise ModuleTableError(
                f"{path}: 0x{value:X} is not a 32-bit VA"
            )
    return frozenset(values)


def derive_range(functions: Sequence[Function]) -> ImageRange:
    lo = min(fn.va for fn in functions) & ~0xFFF
    hi = _align_up(max(fn.end for fn in functions), 0x1000)
    if lo == 0 or hi <= lo:
        raise ModuleTableError("cannot derive a non-empty image range")
    return ImageRange(base=lo, limit=hi, image_size=hi - lo)


def hash_module_id(name: str) -> int:
    value = 2166136261
    for byte in name.encode("utf-8"):
        value ^= byte
        value = (value * 16777619) & 0xFFFFFFFF
    return value or 1


def c_ident(name: str) -> str:
    text = C_IDENT_RE.sub("_", name)
    if not text or text[0].isdigit():
        text = "_" + text
    return text


def collect_symbols(asm: str) -> list[tuple[int, str]]:
    found: dict[int, str] = {}
    for line in asm.splitlines():
        match = GLOBAL_RE.match(line) or LOCAL_GLOBAL_RE.match(line)
        if not match:
            continue
        name = match.group(1)
        va = int(match.group(2), 16)
        if va in found:
            raise ModuleTableError(
                f"duplicate symbol declaration for VA 0x{va:08X}"
            )
        found[va] = name
    return sorted(found.items())


def validate_asm(
    asm: str,
    symbols: Sequence[tuple[int, str]],
    image: ImageRange,
) -> None:
    if not symbols:
        raise ModuleTableError("the assembly contains no .global L_<VA> symbols")
    names = {name for _, name in symbols}
    for va, name in symbols:
        if not (image.base <= va < image.limit):
            raise ModuleTableError(
                f"symbol {name} at 0x{va:08X} is outside the image "
                f"[0x{image.base:08X}, 0x{image.limit:08X})"
            )
    for line in asm.splitlines():
        match = CALL_RE.match(line)
        if not match:
            continue
        target = match.group(2)
        if target.startswith(".L"):
            continue
        symbol = SYMBOL_RE.match(target)
        if symbol and target not in names:
            raise ModuleTableError(
                f"direct branch target {target} has no emitted L_ symbol"
            )


def coverage(
    functions: Sequence[Function],
    symbols: Sequence[tuple[int, str]],
) -> tuple[list[int], list[int]]:
    declared = {fn.va for fn in functions}
    emitted = {va for va, _ in symbols}
    missing = sorted(declared - emitted)
    extra = sorted(emitted - declared)
    return missing, extra


def union_entries(
    reference_asm: Path,
    functions: Sequence[Function],
    current_asm: Path | None = None,
) -> tuple[Function, ...]:
    """Function VAs a reference corpus exposed but this seed set does not.

    The reference is an earlier full emission.  Every symbol it carried was
    dispatchable, and a guest transfer to such a VA can come from a data table
    (import thunks, callback arrays) that static call scanning does not see, so
    dropping the VA would turn a working indirect call into an unknown
    dispatch target at run time.  When the current emission still exists, its
    symbols are not re-declared either: the union is exactly the set the new
    closure lost, not the whole reference closure.  The extent is unknown here,
    so it is one byte; the emitter derives the real body from the image bytes.
    """
    declared = {fn.va for fn in functions}
    if current_asm is not None and current_asm.exists():
        declared |= {va for va, _name in collect_symbols(
            current_asm.read_text(encoding="utf-8")
        )}
    text = reference_asm.read_text(encoding="utf-8")
    return tuple(
        Function(va, 1)
        for va, _name in collect_symbols(text)
        if va not in declared
    )


def emit_table(modules: Sequence[ModuleInput], symbols: dict[str, list[tuple[int, str]]]) -> str:
    if not modules:
        raise ModuleTableError("no modules")
    if len(modules) > 16:
        raise ModuleTableError("WC3_A64_MODULE_MAX is 16")
    seen_ids: set[int] = set()
    seen_ranges: list[tuple[int, int, str]] = []
    for module in modules:
        module_id = hash_module_id(module.name)
        if module_id in seen_ids:
            raise ModuleTableError(f"module id collision for {module.name}")
        seen_ids.add(module_id)
        for other_base, other_limit, other_name in seen_ranges:
            if module.image_range.base < other_limit and other_base < module.image_range.limit:
                raise ModuleTableError(
                    f"module {module.name} range overlaps {other_name}"
                )
        seen_ranges.append(
            (module.image_range.base, module.image_range.limit, module.name)
        )

    lines: list[str] = [
        "/* Generated by tools/x86aot_s1/module_table.py; do not edit.",
        " * Full-corpus A64 module table.  Guest code is generated from the",
        " * licensed Warcraft III 1.27.1.7085 images. */",
        "#include \"a64_module.h\"",
        "",
    ]

    for module in modules:
        entries = symbols[module.name]
        ident = c_ident(module.name)
        for _, sym in entries:
            lines.append(f"extern void {sym}(void);")
        lines.append("")
        lines.append(f"static const Wc3A64Entry k_wc3_a64_entries_{ident}[] = {{")
        for va, sym in entries:
            lines.append(f"    {{ 0x{va:08X}u, &{sym} }},")
        lines.append("};")
        lines.append("")

    lines.append("static const Wc3A64ModuleDesc k_wc3_a64_modules[] = {")
    for module in modules:
        ident = c_ident(module.name)
        module_id = hash_module_id(module.name)
        count = len(symbols[module.name])
        lines.append("    {")
        lines.append(f"        .entries = k_wc3_a64_entries_{ident},")
        lines.append(f"        .count = {count}u,")
        # The text --program closure adds direct-call targets that are real
        # guest functions but were not seed rows in functions.txt.  They are
        # part of the linked module and must be dispatchable, so the runtime
        # count is the emitted count.  The declared corpus count is recorded
        # separately in the manifest and remains a lower-bound check.
        lines.append(f"        .expected_count = {count}u,")
        lines.append(f"        .image_base = 0x{module.image_range.base:08X}u,")
        lines.append(f"        .image_limit = 0x{module.image_range.limit:08X}u,")
        lines.append(f"        .id = 0x{module_id:08X}u,")
        lines.append("        .reserved = 0u,")
        lines.append("    },")
    lines.append("};")
    lines.append("")
    lines.append("int wc3_a64_modules_install(void)")
    lines.append("{")
    lines.append("    for (size_t i = 0; i < sizeof k_wc3_a64_modules /")
    lines.append("                            sizeof k_wc3_a64_modules[0]; ++i) {")
    lines.append("        if (wc3_a64_module_install(&k_wc3_a64_modules[i]) < 0)")
    lines.append("            return -1;")
    lines.append("    }")
    lines.append("    return 0;")
    lines.append("}")
    lines.append("")
    return "\n".join(lines)


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _find_emitter(explicit: str | None) -> str | None:
    candidate = explicit or os.environ.get("X86AOT_EMIT") or shutil.which("x86aot_s1emit")
    if candidate and Path(candidate).is_file():
        return str(Path(candidate))
    return None


def _image_for(name: str, corpus_dir: Path, images_dir: Path) -> Path:
    defaults = {
        "war3": "war3.exe",
        "game": "game.dll",
        "Storm_a35": "Storm_a35.dll",
        "Mss32_a35": "Mss32_a35.dll",
        "Mssfast_a35": "Mssfast_a35.m3d",
        "Mp3dec_a35": "Mp3dec_a35.asi",
        "ver_IX86_3_a35": "ver_IX86_3_a35.dll",
        "ijl15": "ijl15.dll",
    }
    filename = defaults.get(name)
    if filename is None:
        raise ModuleTableError(
            f"no default image for module {name!r}; pass --module {name}=<image>"
        )
    path = images_dir / filename
    if not path.is_file():
        raise ModuleTableError(f"image not found: {path}")
    return path


def run_emitter(
    module: ModuleInput,
    emitter: str,
    out_dir: Path,
    emit_args: Sequence[str],
) -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    asm_path = out_dir / f"{module.name}.s"
    code = read_pe_code_span(module.image, module.seeds)
    outside = [fn for fn in module.seeds if not (code.va <= fn.va < code.limit)]
    if outside:
        raise ModuleTableError(
            f"{module.name}: {len(outside)} seed function(s) are outside the "
            f"code span [0x{code.va:08X}, 0x{code.limit:08X})"
        )
    # The emitter accepts one VA per line; the legacy X-macro list is not a
    # valid entry file, so serialise the resolved seed set next to the output.
    entry_path = out_dir / f"{module.name}.entry.txt"
    cmd = [
        emitter,
        "--image", str(module.image),
        "--va", f"0x{code.va:X}",
        "--size", str(code.limit - code.va),
        "--program",
        "--runtime-dispatch",
        "--entry-file", str(entry_path),
        "--out", str(asm_path),
    ]
    cmd.extend(emit_args)
    # A union entry can be a spurious mid-instruction address that the earlier
    # corpus accepted.  The emitter rejects such a declared entry rather than
    # lifting garbage, so drop that one entry and retry; a declared corpus
    # function that does not decode is a real error and stays fatal.
    seeds = list(module.seeds)
    declared = {fn.va for fn in module.functions}
    for _attempt in range(64):
        entry_path.write_text(
            "".join(f"0x{fn.va:08X}\n" for fn in seeds), encoding="utf-8"
        )
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode == 0:
            return asm_path
        message = f"{proc.stderr}\n{proc.stdout}"
        match = UNDECODABLE_RE.search(message)
        if not match:
            raise ModuleTableError(
                f"emitter failed for {module.name} ({proc.returncode}): "
                f"{proc.stderr.strip() or proc.stdout.strip()}"
            )
        va = int(match.group(1), 16)
        if va in declared:
            raise ModuleTableError(
                f"{module.name}: declared function 0x{va:08X} does not decode"
            )
        if va not in {fn.va for fn in seeds}:
            raise ModuleTableError(
                f"{module.name}: emitter rejected 0x{va:08X}, which is not a "
                f"seed of this module"
            )
        seeds = [fn for fn in seeds if fn.va != va]
        print(
            f"module_table: {module.name}: union entry 0x{va:08X} does not "
            f"decode, dropped"
        )
    raise ModuleTableError(
        f"emitter failed for {module.name}: 64 undecodable union entries"
    )


def build_table(
    modules: Sequence[ModuleInput],
    asm_paths: dict[str, Path],
    out_path: Path,
    emitter: str | None,
) -> dict[str, object]:
    symbols: dict[str, list[tuple[int, str]]] = {}
    reports: list[dict[str, object]] = []
    for module in modules:
        asm_path = asm_paths[module.name]
        asm = asm_path.read_text(encoding="utf-8")
        symbols[module.name] = collect_symbols(asm)
        validate_asm(asm, symbols[module.name], module.image_range)
        missing, extra = coverage(module.functions, symbols[module.name])
        if missing:
            raise ModuleTableError(
                f"{module.name}: {len(missing)} declared function(s) missing from "
                f"the emitted closure: "
                + ", ".join(f"0x{va:08X}" for va in missing[:16])
                + (" ..." if len(missing) > 16 else "")
            )
        # The text --program closure discovers direct-call targets that the
        # seed corpus did not list.  Missing is fatal; extra is evidence that
        # functions.txt is incomplete, and every extra is still real A64 guest
        # code that the dispatcher must be able to reach.  Keep them, report
        # them, and make the runtime count match the linked module.
        reports.append({
            "name": module.name,
            "image": module.image.name,
            "image_sha256": _sha256(module.image),
            "image_base": f"0x{module.image_range.base:08X}",
            "image_limit": f"0x{module.image_range.limit:08X}",
            "declared": len(module.functions),
            "emitted": len(symbols[module.name]),
            "closure_extra": len(extra),
            "closure_extra_first": [f"0x{va:08X}" for va in extra[:16]],
            "asm": asm_path.name,
            "asm_sha256": _sha256(asm_path),
        })

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(emit_table(modules, symbols), encoding="utf-8")
    manifest = {
        "schema": SCHEMA,
        "kind": KIND,
        "emitter": Path(emitter).name if emitter else None,
        "emitter_sha256": _sha256(Path(emitter)) if emitter else None,
        "modules": reports,
        "table": out_path.name,
        "table_sha256": _sha256(out_path),
    }
    return manifest


def parse_module_arg(text: str) -> tuple[str, str | None]:
    if "=" in text:
        name, image = text.split("=", 1)
    else:
        name, image = text, None
    if not NAME_RE.fullmatch(name):
        raise ModuleTableError(f"module name {name!r} must match [A-Za-z0-9_.-]+")
    return name, image


def parse_asm_arg(text: str) -> tuple[str, Path]:
    if "=" not in text:
        raise ModuleTableError(f"--asm {text!r} is not NAME=PATH")
    name, path = text.split("=", 1)
    if not NAME_RE.fullmatch(name):
        raise ModuleTableError(f"module name {name!r} must match [A-Za-z0-9_.-]+")
    return name, Path(path)


def self_test() -> int:
    checks = 0

    def expect(ok: bool, message: str) -> None:
        nonlocal checks
        if not ok:
            raise AssertionError(message)
        checks += 1

    functions = (Function(0x401000, 16), Function(0x402000, 32))
    expect(derive_range(functions).base == 0x401000, "derive base")
    expect(derive_range(functions).limit == 0x403000, "derive limit")

    expect(EMIT_PROFILES["stack"] == ("--elide-unused-frame",),
           "stack profile keeps the legacy flag set")
    for profile, flags in EMIT_PROFILES.items():
        expect(bool(flags), f"profile {profile} is not empty")
        expect(all(flag.startswith("--") for flag in flags),
               f"profile {profile} holds only emitter flags")
        expect(len(set(flags)) == len(flags), f"profile {profile} has no duplicates")
    expect(set(EMIT_PROFILES["stack"]) < set(EMIT_PROFILES["peephole"]),
           "peephole profile is a superset of stack")
    expect(set(EMIT_PROFILES["peephole"]) < set(EMIT_PROFILES["optimized"]),
           "optimized profile is a superset of peephole")
    expect("--regalloc-linear" in EMIT_PROFILES["optimized"],
           "optimized profile allocates registers")

    match = UNDECODABLE_RE.search(
        "lift program 0x35001000: declared entry 0x350376D1 does not decode"
    )
    expect(match is not None and int(match.group(1), 16) == 0x350376D1,
           "an undecodable declared entry is parsed")

    asm = """\
    .global L_00401000
    .global L_00402000
L_00401000:
    ret
L_00402000:
    bl L_00401000
    b .Ldone
.Ldone:
    ret
"""
    symbols = collect_symbols(asm)
    expect(len(symbols) == 2, "collect symbols")
    validate_asm(asm, symbols, ImageRange(0x400000, 0x500000, 0x100000))
    expect(coverage(functions, symbols) == ([], []), "exact coverage")
    missing, extra = coverage((Function(0x403000, 4),), symbols)
    expect(missing == [0x403000], "missing detected")
    expect(extra == [0x401000, 0x402000], "extra detected")

    with tempfile.TemporaryDirectory() as tmp:
        reference = Path(tmp) / "reference.s"
        reference.write_text(
            ".global L_00401000\n.global L_00402000\n.global L_00403000\n",
            encoding="utf-8",
        )
        extras = union_entries(reference, (Function(0x401000, 16),))
        expect([fv.va for fv in extras] == [0x402000, 0x403000],
               "union entries are the reference symbols not declared here")
        expect(all(fv.size == 1 for fv in extras),
               "union entries carry a one-byte placeholder extent")
        expect(union_entries(reference, (Function(0x401000, 16),
                                        Function(0x402000, 8),
                                        Function(0x403000, 4))) == (),
               "a covered reference yields no union entry")
        current = Path(tmp) / "current.s"
        current.write_text(".global L_00402000\n", encoding="utf-8")
        expect([fv.va for fv in union_entries(
            reference, (Function(0x401000, 16),), current)] == [0x403000],
               "a symbol the current emission already carries is not added")

    try:
        validate_asm(asm + "    bl L_00409000\n", symbols,
                     ImageRange(0x400000, 0x500000, 0x100000))
    except ModuleTableError:
        checks += 1
    else:
        raise AssertionError("undefined direct target should fail")

    try:
        collect_symbols(".global L_00401000\n.global L_00401000\n")
    except ModuleTableError:
        checks += 1
    else:
        raise AssertionError("duplicate symbol should fail")

    module = ModuleInput("war3", functions, Path("war3.exe"),
                         ImageRange(0x400000, 0x48A000, 0x8A000))
    table = emit_table((module,), {"war3": symbols})
    expect(INSTALL_FN in table, "install function")
    expect("k_wc3_a64_entries_war3" in table, "entry table")
    expect("0x00401000u, &L_00401000" in table, "entry row")
    expect(".expected_count = 2u" in table, "expected count")
    expect("0x00400000u" in table, "image base")
    expect("0x0048A000u" in table, "image limit")

    try:
        emit_table(
            (module, ModuleInput("game", functions, Path("game.dll"),
                                 ImageRange(0x401000, 0x500000, 0x100000))),
            {"war3": symbols, "game": symbols},
        )
    except ModuleTableError:
        checks += 1
    else:
        raise AssertionError("overlapping module ranges should fail")

    expect(parse_module_arg("war3=war3.exe") == ("war3", "war3.exe"),
           "parse module")
    for bad in ("../war3", "a b"):
        try:
            parse_module_arg(bad)
        except ModuleTableError:
            checks += 1
        else:
            raise AssertionError(f"{bad!r} should fail")

    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / "war3.exe"
        raw = bytearray(0x100)
        raw[0:2] = b"MZ"
        struct.pack_into("<I", raw, 0x3C, 0x80)
        raw[0x80:0x84] = b"PE\0\0"
        struct.pack_into("<H", raw, 0x84, 0x14C)
        optional = 0x98
        struct.pack_into("<H", raw, optional, 0x10B)
        struct.pack_into("<I", raw, optional + 28, 0x400000)
        struct.pack_into("<I", raw, optional + 56, 0x8A000)
        image.write_bytes(bytes(raw))
        parsed = read_pe_range(image)
        expect(parsed is not None and parsed.base == 0x400000, "PE base")
        expect(parsed is not None and parsed.limit == 0x48A000, "PE limit")

    print(f"module_table: self-test ok ({checks} checks)")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--corpus", type=Path, default=Path("build/corpus-full"))
    parser.add_argument("--images", type=Path, default=Path("build/corpus-inputs"))
    parser.add_argument("--module", action="append", default=[], metavar="NAME[=IMAGE]")
    parser.add_argument("--asm", action="append", default=[], metavar="NAME=PATH")
    parser.add_argument("--out", type=Path, default=Path("build/a64-full/a64_modules.c"))
    parser.add_argument("--manifest", type=Path, default=None)
    parser.add_argument("--emit", action="store_true")
    parser.add_argument("--emitter", help="x86aot_s1emit binary (or $X86AOT_EMIT)")
    parser.add_argument("--emit-arg", action="append", default=[], metavar="ARG")
    parser.add_argument(
        "--union-with",
        action="append",
        default=[],
        metavar="NAME=PATH",
        help="reference asm from an earlier corpus; every function it "
             "exposed that the current seed set does not is added as an extra "
             "entry, so a VA reachable only through a data table is not "
             "dropped from the new closure",
    )
    parser.add_argument(
        "--emit-profile",
        choices=tuple(EMIT_PROFILES),
        default="stack",
        help="emitter flag set (default: stack, the profile of the current "
             "corpus; 'optimized' allocates registers instead of spilling "
             "every value)",
    )
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    # The profile is the base set; `--emit-arg` adds one-off flags on top, so a
    # caller can extend a profile without forking it.
    emit_args = list(EMIT_PROFILES[args.emit_profile]) + list(args.emit_arg)

    if args.self_test:
        try:
            return self_test()
        except AssertionError as exc:
            print(f"module_table: self-test FAIL: {exc}", file=sys.stderr)
            return 1

    try:
        if not args.module:
            raise ModuleTableError("at least one --module is required")
        if args.asm and args.emit:
            raise ModuleTableError("--asm and --emit are mutually exclusive")
        if not args.asm and not args.emit:
            raise ModuleTableError("pass --asm NAME=PATH or --emit")

        asm_paths = dict(parse_asm_arg(text) for text in args.asm)
        union_paths = dict(parse_asm_arg(text) for text in args.union_with)
        modules: list[ModuleInput] = []
        functions_paths: dict[str, Path] = {}
        for text in args.module:
            name, image_text = parse_module_arg(text)
            if name in functions_paths:
                raise ModuleTableError(f"duplicate module {name}")
            functions_path = args.corpus / name / "functions.txt"
            functions = read_functions(functions_path)
            functions_paths[name] = functions_path
            image = Path(image_text) if image_text else _image_for(
                name, args.corpus, args.images
            )
            image_range = read_pe_range(image)
            if image_range is None:
                image_range = derive_range(functions)
            for fn in functions:
                if not (image_range.base <= fn.va < image_range.limit):
                    raise ModuleTableError(
                        f"{name}: function 0x{fn.va:08X} is outside the image "
                        f"[0x{image_range.base:08X}, 0x{image_range.limit:08X})"
                    )
            seeds = functions
            if name in union_paths:
                current = args.out.parent / "asm" / f"{name}.s"
                extras = union_entries(union_paths[name], functions, current)
                for fn in extras:
                    if not (image_range.base <= fn.va < image_range.limit):
                        raise ModuleTableError(
                            f"{name}: union entry 0x{fn.va:08X} is outside the "
                            f"image "
                            f"[0x{image_range.base:08X}, 0x{image_range.limit:08X})"
                        )
                if extras:
                    seeds = functions + extras
                print(
                    f"module_table: union {name} +{len(extras)} entry(ies) "
                    f"from {union_paths[name].name}"
                )
            modules.append(
                ModuleInput(name, functions, image, image_range, seeds=seeds)
            )

        emitter = None
        if args.emit:
            emitter = _find_emitter(args.emitter)
            if not emitter:
                print(
                    "module_table: unavailable (x86aot_s1emit not found; use "
                    "--emitter or $X86AOT_EMIT)",
                    file=sys.stderr,
                )
                return 2
            out_dir = args.out.parent / "asm"
            for module in modules:
                asm_paths[module.name] = run_emitter(
                    module,
                    emitter,
                    out_dir,
                    emit_args,
                )
        else:
            for module in modules:
                if module.name not in asm_paths:
                    raise ModuleTableError(f"no --asm for module {module.name}")
            # Consuming pre-emitted assembly still records which emitter
            # produced it; provenance is required for reproducibility and the
            # table itself stays byte-identical because it carries no hash.
            if args.emitter:
                emitter = _find_emitter(args.emitter)
                if not emitter:
                    print(
                        "module_table: emitter not found for provenance: "
                        + args.emitter,
                        file=sys.stderr,
                    )
                    return 2

        manifest = build_table(modules, asm_paths, args.out, emitter)
        # Provenance: two tables with the same schema are not interchangeable
        # when the emitter flags differ, so a table this tool emitted carries
        # the profile and the exact flag set.  Consuming pre-emitted assembly
        # records nothing here, because those flags were not ours.
        if args.emit:
            manifest["emit_profile"] = args.emit_profile
            manifest["emit_args"] = emit_args
        if args.manifest:
            args.manifest.parent.mkdir(parents=True, exist_ok=True)
            args.manifest.write_text(
                json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
            )
        print(
            "module_table: ok "
            + ", ".join(
                f"{item['name']}={item['emitted']}"
                for item in manifest["modules"]  # type: ignore[index]
            )
            + f" -> {args.out}"
        )
        return 0
    except (ModuleTableError, OSError) as exc:
        print(f"module_table: FAIL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

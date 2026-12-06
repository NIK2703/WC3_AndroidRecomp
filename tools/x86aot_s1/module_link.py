#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Assemble a development-side module manifest from linked units.

This is the development bridge between four artifacts:

- the ordered multi-unit link report written by `link_manifest.py`;
- schema-1 Unit objects written by `unit_object.py`;
- a linked `module.so` and a guest ELF hash input;
- a static debug-JSON manifest with empty units and zero derived hashes.

The assembler creates one module-relative `PcMapBlob`, renumbers each unit's
local `pc_index` into the module table, fills `units[].code_off/code_len` and
`pcmap_off/pcmap_len`, hashes `module.so`, `pcmap.bin` and the guest ELF, and
writes canonical `manifest.cbor`.  Gaps between unit code ranges and trailing
helper code are covered by `PC_NONE` entries, so the module map stays
contiguous over `[0, module_text_size)`.

The link report carries `linked_text_sha256`.  When `module.so` is a real
ELF, the assembler parses it as ELF64 AArch64 and checks its `.text` address,
4-byte alignment and u64 range, size and SHA-256 plus `e_entry` against the
report.  A non-ELF development module must be exactly the linked `.text`
bytes, so size and SHA-256 still agree with the report.

Development contract for `pcmap.bin`:

- one header, then all entries, then one shared `pc_table`;
- `host_start`/`host_end` are module-relative (`code_off + unit offset`);
- index 0 in `pc_table` is the shared `PC_NONE` sentinel;
- a unit's `pcmap_off` points at its first entry in the file and `pcmap_len`
  is the byte length of its entries (not the gap entries around it);
- unit entries are contiguous in link order; gap entries use `PC_NONE`.

This tool does not compute `module_key`: section 3.3 of
`docs/08-module-link-cache/02-aot-cache-and-packs.md` defines the formula, but
the `field()` encoding for lists is not implemented here.  The key is supplied
by the config and must be a non-zero 32-byte value.  That is an explicit
product-emitter gap.  When `guest_elf` starts with the ELF magic, the tool
parses the GNU build-id note and uses it for `guest.build_id`; a non-ELF
hash-only development input still requires a non-empty `guest.build_id` from
the config.  The product emitter must require a real guest ELF.

The tool is development-only.  It does not execute code, use Unicorn, or link
objects; it consumes the report and artifacts produced by the existing tools.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import os
import struct
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Sequence

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.dont_write_bytecode = True

import module_manifest as module_codec  # noqa: E402
import unit_object as unit_codec  # noqa: E402

SCHEMA = 1
KIND = "x86aot-module-build-dev"
REPORT_SCHEMA = 1
REPORT_KIND = "x86aot-multi-link-report"
ZERO32 = bytes(32)
MAX_U32 = 0xFFFFFFFF
PC_MAP_HEADER_SIZE = 16
PC_MAP_ENTRY_SIZE = 16

ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1
EV_CURRENT = 1
ET_EXEC = 2
ET_DYN = 3
EM_X86_64 = 62
PT_LOAD = 1
PT_NOTE = 4
NT_GNU_BUILD_ID = 3
ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
ELF_PHDR = struct.Struct("<IIQQQQQQ")
ELF_NHDR = struct.Struct("<III")
ELF64_SHDR = struct.Struct("<IIQQQQIIQQ")
EM_AARCH64 = 183
SHT_PROGBITS = 1
SHT_STRTAB = 3
SHF_EXECINSTR = 0x4


class ModuleLinkError(ValueError):
    """The module build config or its artifacts are inconsistent."""


@dataclass(frozen=True)
class BuildConfig:
    path: Path
    manifest: module_codec.ModuleManifest
    report: Path
    module: Path
    guest_elf: Path
    units: tuple[Path, ...]
    pcmap_out: Path
    manifest_out: Path


@dataclass(frozen=True)
class ReportUnit:
    module: str
    object: str
    manifest: str
    code_off: int
    code_len: int
    entry: int
    entry_off: int
    entry_va: int
    object_text_sha256: bytes


@dataclass(frozen=True)
class LinkReport:
    module: str
    text_base: int
    entry: int
    unit_text_size: int
    linked_text_size: int
    linked_text_sha256: bytes
    relocations: int
    units: tuple[ReportUnit, ...]
    objects: tuple[str, ...]
    symbols: dict[str, int]


@dataclass(frozen=True)
class ModuleText:
    text: bytes
    text_addr: int
    text_offset: int
    entry: int


@dataclass(frozen=True)
class LinkedUnit:
    unit: unit_codec.UnitObject
    report: ReportUnit
    pcmap_off: int
    pcmap_len: int


@dataclass(frozen=True)
class AssembledModule:
    config: BuildConfig
    manifest: module_codec.ModuleManifest
    manifest_bytes: bytes
    pcmap_bytes: bytes
    units: tuple[LinkedUnit, ...]

    @property
    def entry_unit(self) -> LinkedUnit:
        if not self.units:
            raise ModuleLinkError("assembled module has no units")
        return self.units[0]


def _unique_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ModuleLinkError(f"duplicate JSON key: {key!r}")
        result[key] = value
    return result


def _load_json(path: Path) -> Any:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ModuleLinkError(f"cannot read {path}: {exc}") from exc
    try:
        return json.loads(text, object_pairs_hook=_unique_object)
    except ModuleLinkError:
        raise
    except json.JSONDecodeError as exc:
        raise ModuleLinkError(f"{path}: invalid JSON: {exc}") from exc


def _exact_keys(value: Any, keys: set[str], name: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ModuleLinkError(f"{name} must be an object")
    actual = set(value)
    if actual != keys:
        missing = sorted(keys - actual)
        extra = sorted(actual - keys)
        detail = []
        if missing:
            detail.append(f"missing {missing}")
        if extra:
            detail.append(f"extra {extra}")
        raise ModuleLinkError(f"{name} has wrong keys: {', '.join(detail)}")
    return value


def _uint(value: Any, name: str, bits: int) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ModuleLinkError(f"{name} must be an integer")
    if value < 0 or value > (1 << bits) - 1:
        raise ModuleLinkError(f"{name} is out of range for u{bits}: {value}")
    return value


def _text(value: Any, name: str) -> str:
    if not isinstance(value, str) or not value:
        raise ModuleLinkError(f"{name} must be a non-empty string")
    return value


def _hex32(value: Any, name: str) -> bytes:
    if not isinstance(value, str):
        raise ModuleLinkError(f"{name} must be a 64-character hex string")
    try:
        raw = bytes.fromhex(value)
    except ValueError as exc:
        raise ModuleLinkError(f"{name} is not hex: {value!r}") from exc
    if len(raw) != 32:
        raise ModuleLinkError(f"{name} must be 32 bytes")
    return raw


def _resolve_path(base: Path, value: Any, name: str) -> Path:
    text = _text(value, name)
    path = Path(text)
    if not path.is_absolute():
        path = base / path
    return path.resolve()


def _same_path(left: Path, right: Path) -> bool:
    return left.resolve() == right.resolve()


def parse_elf_build_id(data: bytes) -> bytes:
    """Return the GNU build-id from a 64-bit little-endian x86-64 ELF."""
    if len(data) < ELF_HEADER.size:
        raise ModuleLinkError("guest ELF is truncated")
    (ident, e_type, e_machine, e_version, _entry, e_phoff, _shoff,
     _flags, e_ehsize, e_phentsize, e_phnum, _shentsize, _shnum,
     _shstrndx) = ELF_HEADER.unpack_from(data, 0)
    if ident[:4] != ELF_MAGIC:
        raise ModuleLinkError("guest ELF magic is invalid")
    if ident[4] != ELFCLASS64:
        raise ModuleLinkError("guest ELF is not ELFCLASS64")
    if ident[5] != ELFDATA2LSB:
        raise ModuleLinkError("guest ELF is not little-endian")
    if ident[6] != EV_CURRENT:
        raise ModuleLinkError("guest ELF version is unsupported")
    if e_type not in (ET_EXEC, ET_DYN):
        raise ModuleLinkError("guest ELF is not an executable or PIE")
    if e_machine != EM_X86_64:
        raise ModuleLinkError("guest ELF is not x86-64")
    if e_version != EV_CURRENT:
        raise ModuleLinkError("guest ELF e_version is unsupported")
    if e_ehsize < ELF_HEADER.size:
        raise ModuleLinkError("guest ELF header is too small")
    if e_phnum == 0:
        raise ModuleLinkError("guest ELF has no program headers")
    if e_phentsize < ELF_PHDR.size:
        raise ModuleLinkError("guest ELF program-header size is too small")
    table_end = e_phoff + e_phnum * e_phentsize
    if e_phoff > len(data) or table_end > len(data):
        raise ModuleLinkError("guest ELF program-header table is truncated")
    for index in range(e_phnum):
        offset = e_phoff + index * e_phentsize
        (p_type, _p_flags, p_offset, _p_vaddr, _p_paddr,
         p_filesz, _p_memsz, _p_align) = ELF_PHDR.unpack_from(data, offset)
        if p_type != PT_NOTE:
            continue
        if p_offset > len(data) or p_filesz > len(data) - p_offset:
            raise ModuleLinkError("guest ELF PT_NOTE is truncated")
        cursor = p_offset
        note_end = p_offset + p_filesz
        while cursor < note_end:
            if note_end - cursor < ELF_NHDR.size:
                raise ModuleLinkError("guest ELF note header is truncated")
            namesz, descsz, note_type = ELF_NHDR.unpack_from(data, cursor)
            cursor += ELF_NHDR.size
            name_end = cursor + namesz
            if name_end > note_end:
                raise ModuleLinkError("guest ELF note name is truncated")
            name = data[cursor:name_end]
            cursor = (name_end + 3) & ~3
            desc_end = cursor + descsz
            if desc_end > note_end:
                raise ModuleLinkError("guest ELF note descriptor is truncated")
            desc = data[cursor:desc_end]
            cursor = (desc_end + 3) & ~3
            if note_type == NT_GNU_BUILD_ID and name == b"GNU\x00":
                if not desc:
                    raise ModuleLinkError("guest ELF build-id note is empty")
                return bytes(desc)
    raise ModuleLinkError("guest ELF has no GNU build-id note")


def parse_module_elf(data: bytes) -> ModuleText:
    """Return the linked `.text` and entry of a 64-bit AArch64 module ELF."""
    if len(data) < ELF_HEADER.size:
        raise ModuleLinkError("module ELF is truncated")
    (ident, e_type, e_machine, e_version, e_entry, _e_phoff, e_shoff,
     _e_flags, e_ehsize, _e_phentsize, _e_phnum, e_shentsize, e_shnum,
     e_shstrndx) = ELF_HEADER.unpack_from(data, 0)
    if ident[:4] != ELF_MAGIC:
        raise ModuleLinkError("module ELF magic is invalid")
    if ident[4] != ELFCLASS64:
        raise ModuleLinkError("module ELF is not ELFCLASS64")
    if ident[5] != ELFDATA2LSB:
        raise ModuleLinkError("module ELF is not little-endian")
    if ident[6] != EV_CURRENT:
        raise ModuleLinkError("module ELF version is unsupported")
    if e_type not in (ET_EXEC, ET_DYN):
        raise ModuleLinkError("module ELF is not an executable or PIE")
    if e_machine != EM_AARCH64:
        raise ModuleLinkError("module ELF is not AArch64")
    if e_version != EV_CURRENT:
        raise ModuleLinkError("module ELF e_version is unsupported")
    if e_ehsize < ELF_HEADER.size:
        raise ModuleLinkError("module ELF header is too small")
    if e_shentsize < ELF64_SHDR.size:
        raise ModuleLinkError("module ELF section-header size is too small")
    if e_shnum == 0:
        raise ModuleLinkError("module ELF has no section headers")
    if e_shstrndx >= e_shnum:
        raise ModuleLinkError("module ELF section-name table is out of range")
    table_end = e_shoff + e_shnum * e_shentsize
    if e_shoff > len(data) or table_end > len(data):
        raise ModuleLinkError("module ELF section-header table is truncated")

    sections = [
        ELF64_SHDR.unpack_from(data, e_shoff + index * e_shentsize)
        for index in range(e_shnum)
    ]
    shstr = sections[e_shstrndx]
    shstr_type = shstr[1]
    shstr_offset = shstr[4]
    shstr_size = shstr[5]
    if shstr_type != SHT_STRTAB:
        raise ModuleLinkError("module ELF section-name table is not a string table")
    if (
        shstr_offset > len(data)
        or shstr_size > len(data) - shstr_offset
    ):
        raise ModuleLinkError("module ELF section-name table is truncated")
    names = data[shstr_offset:shstr_offset + shstr_size]

    found: list[tuple[int, tuple[int, ...]]] = []
    for index, section in enumerate(sections):
        sh_name = section[0]
        if sh_name >= len(names):
            raise ModuleLinkError(
                f"module ELF section {index} has an out-of-range name"
            )
        name_end = names.find(b"\x00", sh_name)
        if name_end < 0:
            raise ModuleLinkError(
                f"module ELF section {index} name is not terminated"
            )
        if names[sh_name:name_end] == b".text":
            found.append((index, section))
    if len(found) != 1:
        raise ModuleLinkError(
            f"module ELF must contain exactly one .text section, found {len(found)}"
        )

    index, section = found[0]
    (sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, _sh_link,
     _sh_info, _sh_addralign, _sh_entsize) = section
    if sh_type != SHT_PROGBITS:
        raise ModuleLinkError("module ELF .text is not PROGBITS")
    if not (sh_flags & SHF_EXECINSTR):
        raise ModuleLinkError("module ELF .text is not executable")
    if sh_size == 0 or sh_size % 4 != 0:
        raise ModuleLinkError(
            "module ELF .text size must be a positive multiple of 4"
        )
    if sh_addr % 4 != 0:
        raise ModuleLinkError(
            "module ELF .text address is not 4-byte aligned"
        )
    if sh_addr + sh_size > (1 << 64):
        raise ModuleLinkError("module ELF .text address range overflows u64")
    if sh_offset > len(data) or sh_size > len(data) - sh_offset:
        raise ModuleLinkError("module ELF .text is truncated")
    if e_entry < sh_addr or e_entry >= sh_addr + sh_size:
        raise ModuleLinkError("module ELF entry is outside .text")
    if (e_entry - sh_addr) % 4 != 0:
        raise ModuleLinkError("module ELF entry is not 4-byte aligned")
    return ModuleText(
        text=data[sh_offset:sh_offset + sh_size],
        text_addr=sh_addr,
        text_offset=sh_offset,
        entry=e_entry,
    )


def verify_module_text(
    data: bytes,
    report: LinkReport,
) -> ModuleText | None:
    """Verify the module file against the link report.

    A real AArch64 ELF is parsed strictly.  A non-ELF file is accepted only as
    the development synthetic case: it must be exactly the linked `.text`
    bytes, so the report and the module still agree.
    """
    if not data.startswith(ELF_MAGIC):
        if len(data) != report.linked_text_size:
            raise ModuleLinkError(
                f"synthetic module is {len(data)} bytes, report says "
                f"{report.linked_text_size}"
            )
        if hashlib.sha256(data).digest() != report.linked_text_sha256:
            raise ModuleLinkError(
                "synthetic module SHA-256 does not match the link report"
            )
        return None
    module = parse_module_elf(data)
    if module.entry != report.entry:
        raise ModuleLinkError(
            f"module ELF entry {module.entry:#x} does not match report "
            f"{report.entry:#x}"
        )
    if module.text_addr != report.text_base:
        raise ModuleLinkError(
            f"module ELF .text address {module.text_addr:#x} does not match "
            f"report {report.text_base:#x}"
        )
    if len(module.text) != report.linked_text_size:
        raise ModuleLinkError(
            f"module ELF .text is {len(module.text)} bytes, report says "
            f"{report.linked_text_size}"
        )
    if hashlib.sha256(module.text).digest() != report.linked_text_sha256:
        raise ModuleLinkError(
            "module ELF .text SHA-256 does not match the link report"
        )
    return module


def load_config(path: Path) -> BuildConfig:
    path = path.resolve()
    raw = _load_json(path)
    item = _exact_keys(
        raw,
        {
            "schema", "kind", "manifest", "link_report", "module",
            "guest_elf", "units", "pcmap_out", "manifest_out",
        },
        "config",
    )
    schema = _uint(item["schema"], "config.schema", 32)
    if schema != SCHEMA:
        raise ModuleLinkError(f"unsupported config schema: {schema}")
    if item["kind"] != KIND:
        raise ModuleLinkError(f"unsupported config kind: {item['kind']!r}")

    manifest_raw = item["manifest"]
    if not isinstance(manifest_raw, dict):
        raise ModuleLinkError("config.manifest must be an object")
    try:
        manifest = module_codec.manifest_from_json_dict(manifest_raw)
    except (module_codec.ManifestError, ValueError) as exc:
        raise ModuleLinkError(f"config.manifest: {exc}") from exc
    if manifest.units:
        raise ModuleLinkError("config.manifest.units must be empty")
    if manifest.module_sha256 != ZERO32:
        raise ModuleLinkError(
            "config.manifest.module_sha256 must be 32 zero bytes"
        )
    if manifest.pcmap_sha256 != ZERO32:
        raise ModuleLinkError(
            "config.manifest.pcmap_sha256 must be 32 zero bytes"
        )
    if manifest.guest.elf_sha256 != ZERO32:
        raise ModuleLinkError(
            "config.manifest.guest.elf_sha256 must be 32 zero bytes"
        )
    if manifest.module_key == ZERO32:
        raise ModuleLinkError("config.manifest.module_key must not be zero")

    base = path.parent
    report = _resolve_path(base, item["link_report"], "config.link_report")
    module = _resolve_path(base, item["module"], "config.module")
    guest_elf = _resolve_path(base, item["guest_elf"], "config.guest_elf")
    units_raw = item["units"]
    if not isinstance(units_raw, list) or not units_raw:
        raise ModuleLinkError("config.units must be a non-empty array")
    units = tuple(
        _resolve_path(base, value, f"config.units[{index}]")
        for index, value in enumerate(units_raw)
    )
    pcmap_out = _resolve_path(base, item["pcmap_out"], "config.pcmap_out")
    manifest_out = _resolve_path(
        base, item["manifest_out"], "config.manifest_out"
    )

    for label, artifact in (
        ("link_report", report),
        ("module", module),
        ("guest_elf", guest_elf),
    ):
        if not artifact.is_file():
            raise ModuleLinkError(f"{label} is not a file: {artifact}")
    for index, unit in enumerate(units):
        if not unit.is_file():
            raise ModuleLinkError(f"unit object is not a file: {unit}")
    if _same_path(pcmap_out, manifest_out):
        raise ModuleLinkError("pcmap_out and manifest_out must differ")
    inputs = [path, report, module, guest_elf, *units]
    for label, output in (
        ("pcmap_out", pcmap_out),
        ("manifest_out", manifest_out),
    ):
        for source in inputs:
            if _same_path(output, source):
                raise ModuleLinkError(
                    f"{label} collides with an input: {output}"
                )
    return BuildConfig(
        path=path,
        manifest=manifest,
        report=report,
        module=module,
        guest_elf=guest_elf,
        units=units,
        pcmap_out=pcmap_out,
        manifest_out=manifest_out,
    )


def load_report(path: Path) -> LinkReport:
    raw = _load_json(path)
    item = _exact_keys(
        raw,
        {
            "schema", "kind", "module", "text_base", "entry",
            "unit_text_size", "linked_text_size", "linked_text_sha256",
            "relocations", "units", "objects", "symbols",
        },
        "report",
    )
    schema = _uint(item["schema"], "report.schema", 32)
    if schema != REPORT_SCHEMA:
        raise ModuleLinkError(f"unsupported report schema: {schema}")
    if item["kind"] != REPORT_KIND:
        raise ModuleLinkError(f"unsupported report kind: {item['kind']!r}")
    module = _text(item["module"], "report.module")
    text_base = _uint(item["text_base"], "report.text_base", 64)
    if text_base % 4 != 0:
        raise ModuleLinkError("report.text_base is not 4-byte aligned")
    entry = _uint(item["entry"], "report.entry", 64)
    unit_text_size = _uint(
        item["unit_text_size"], "report.unit_text_size", 64
    )
    linked_text_size = _uint(
        item["linked_text_size"], "report.linked_text_size", 64
    )
    linked_text_sha256 = _hex32(
        item["linked_text_sha256"], "report.linked_text_sha256"
    )
    relocations = _uint(
        item["relocations"], "report.relocations", 64
    )
    if unit_text_size < 4 or unit_text_size % 4 != 0:
        raise ModuleLinkError("report.unit_text_size must be a positive "
                              "multiple of 4")
    if linked_text_size < 4 or linked_text_size % 4 != 0:
        raise ModuleLinkError("report.linked_text_size must be a positive "
                              "multiple of 4")
    if unit_text_size > linked_text_size:
        raise ModuleLinkError("report.unit_text_size exceeds linked_text_size")

    objects_raw = item["objects"]
    if not isinstance(objects_raw, list) or not all(
        isinstance(value, str) and value for value in objects_raw
    ):
        raise ModuleLinkError("report.objects must be an array of strings")
    symbols_raw = item["symbols"]
    if not isinstance(symbols_raw, dict):
        raise ModuleLinkError("report.symbols must be an object")
    symbols: dict[str, int] = {}
    for name, value in symbols_raw.items():
        symbols[_text(name, "report.symbols key")] = _uint(
            value, f"report.symbols[{name!r}]", 64
        )

    units_raw = item["units"]
    if not isinstance(units_raw, list) or not units_raw:
        raise ModuleLinkError("report.units must be a non-empty array")
    units: list[ReportUnit] = []
    previous_end = 0
    for index, raw_unit in enumerate(units_raw):
        name = f"report.units[{index}]"
        unit = _exact_keys(
            raw_unit,
            {
                "module", "object", "manifest", "code_off", "code_len",
                "entry", "entry_off", "entry_va", "object_text_sha256",
            },
            name,
        )
        unit_module = _text(unit["module"], f"{name}.module")
        unit_object = _text(unit["object"], f"{name}.object")
        unit_manifest = _text(unit["manifest"], f"{name}.manifest")
        code_off = _uint(unit["code_off"], f"{name}.code_off", 64)
        code_len = _uint(unit["code_len"], f"{name}.code_len", 32)
        unit_entry = _uint(unit["entry"], f"{name}.entry", 32)
        entry_off = _uint(unit["entry_off"], f"{name}.entry_off", 64)
        entry_va = _uint(unit["entry_va"], f"{name}.entry_va", 64)
        if code_off % 4 != 0:
            raise ModuleLinkError(f"{name}.code_off is not 4-byte aligned")
        if code_len < 4 or code_len % 4 != 0:
            raise ModuleLinkError(f"{name}.code_len must be a positive "
                                  "multiple of 4")
        if unit_entry % 4 != 0 or unit_entry >= code_len:
            raise ModuleLinkError(f"{name}.entry is outside .text")
        if entry_off != code_off + unit_entry:
            raise ModuleLinkError(f"{name}.entry_off does not match code_off")
        if entry_va != text_base + entry_off:
            raise ModuleLinkError(f"{name}.entry_va does not match text_base")
        if code_off < previous_end:
            raise ModuleLinkError(f"{name}.code_off overlaps the previous unit")
        if code_off + code_len > linked_text_size:
            raise ModuleLinkError(f"{name} ends outside linked .text")
        previous_end = code_off + code_len
        units.append(ReportUnit(
            module=unit_module,
            object=unit_object,
            manifest=unit_manifest,
            code_off=code_off,
            code_len=code_len,
            entry=unit_entry,
            entry_off=entry_off,
            entry_va=entry_va,
            object_text_sha256=_hex32(
                unit["object_text_sha256"],
                f"{name}.object_text_sha256",
            ),
        ))
    if previous_end != unit_text_size:
        raise ModuleLinkError(
            "report.unit_text_size does not match the last unit end"
        )
    if units[0].entry_va != entry:
        raise ModuleLinkError("report.entry does not match the first unit")
    return LinkReport(
        module=module,
        text_base=text_base,
        entry=entry,
        unit_text_size=unit_text_size,
        linked_text_size=linked_text_size,
        linked_text_sha256=linked_text_sha256,
        relocations=relocations,
        units=tuple(units),
        objects=tuple(objects_raw),
        symbols=symbols,
    )


def _load_units(
    config: BuildConfig,
    report: LinkReport,
) -> list[tuple[unit_codec.UnitObject, ReportUnit]]:
    if len(config.units) != len(report.units):
        raise ModuleLinkError(
            f"config has {len(config.units)} unit objects, report has "
            f"{len(report.units)}"
        )
    loaded: list[tuple[unit_codec.UnitObject, ReportUnit]] = []
    seen_keys: set[bytes] = set()
    for index, (path, report_unit) in enumerate(
        zip(config.units, report.units)
    ):
        try:
            data = path.read_bytes()
        except OSError as exc:
            raise ModuleLinkError(f"cannot read unit object {path}: {exc}") from exc
        try:
            unit = unit_codec.decode_unit_object(data, guest_bits=64)
        except unit_codec.UnitObjectError as exc:
            raise ModuleLinkError(f"{path}: {exc}") from exc
        if unit.object_text_size != report_unit.code_len:
            raise ModuleLinkError(
                f"{path}: object .text is {unit.object_text_size} bytes, "
                f"report says {report_unit.code_len}"
            )
        text = unit_codec.elf_text(unit.object_bytes)
        if hashlib.sha256(text).digest() != report_unit.object_text_sha256:
            raise ModuleLinkError(
                f"{path}: object .text SHA-256 does not match the report"
            )
        if unit.unit_key in seen_keys:
            raise ModuleLinkError(f"{path}: duplicate unit key")
        seen_keys.add(unit.unit_key)
        loaded.append((unit, report_unit))
    return loaded


def _word(data: bytes, offset: int) -> int:
    return int.from_bytes(data[offset:offset + 4], "little")


def _verify_linked_units(
    linked_text: bytes,
    linked: Sequence[tuple[unit_codec.UnitObject, ReportUnit]],
) -> None:
    """Re-check every linked unit slice against its Unit object.

    The link report is still the layout authority.  This second check catches
    a report/module pair that is internally consistent but no longer matches
    the Unit objects, which are the inputs the runtime will actually execute.
    """
    for unit, report_unit in linked:
        object_text = unit_codec.elf_text(unit.object_bytes)
        if len(object_text) != report_unit.code_len:
            raise ModuleLinkError(
                f"unit {report_unit.module}: object .text is "
                f"{len(object_text)} bytes, report says {report_unit.code_len}"
            )
        if report_unit.code_off + report_unit.code_len > len(linked_text):
            raise ModuleLinkError(
                f"unit {report_unit.module}: linked slice is outside .text"
            )
        relocations = set(unit_codec.elf_call_relocations(unit.object_bytes))
        for offset in range(0, report_unit.code_len, 4):
            object_word = _word(object_text, offset)
            linked_word = _word(
                linked_text, report_unit.code_off + offset
            )
            if offset in relocations:
                if (linked_word & 0xFC000000) != 0x94000000:
                    raise ModuleLinkError(
                        f"unit {report_unit.module}: relocation at "
                        f"{offset:#x} is not a linked bl: {linked_word:#010x}"
                    )
            elif linked_word != object_word:
                raise ModuleLinkError(
                    f"unit {report_unit.module}: linked word at "
                    f"{offset:#x} does not match the Unit object"
                )


def _append_gap(
    entries: list[unit_codec.PcMapEntry],
    start: int,
    end: int,
) -> None:
    if start == end:
        return
    if start > end:
        raise ModuleLinkError("pc-map gap is reversed")
    if start % 4 != 0 or end % 4 != 0:
        raise ModuleLinkError("pc-map gap is not 4-byte aligned")
    if end > MAX_U32:
        raise ModuleLinkError("pc-map gap exceeds the u32 host range")
    entries.append(unit_codec.PcMapEntry(
        host_start=start,
        host_end=end,
        pc_index=0,
        flags=unit_codec.PC_NONE,
    ))


def _assemble_pcmap(
    linked: Sequence[tuple[unit_codec.UnitObject, ReportUnit]],
    linked_text_size: int,
) -> tuple[bytes, unit_codec.PcMap, list[LinkedUnit]]:
    if linked_text_size > MAX_U32:
        raise ModuleLinkError(
            "linked .text exceeds the u32 pc-map host range"
        )
    entries: list[unit_codec.PcMapEntry] = []
    pc_table: list[int] = [0]
    result: list[LinkedUnit] = []
    previous_end = 0
    for unit, report_unit in linked:
        code_off = report_unit.code_off
        code_len = report_unit.code_len
        if code_off < previous_end:
            raise ModuleLinkError("unit code ranges overlap")
        if code_off > previous_end:
            _append_gap(entries, previous_end, code_off)
        entry_start = len(entries)
        mapping: dict[int, int] = {0: 0}
        for local_index in range(1, len(unit.meta.pc_map.pc_table)):
            mapping[local_index] = len(pc_table)
            pc_table.append(unit.meta.pc_map.pc_table[local_index])
        for entry in unit.meta.pc_map.entries:
            if entry.pc_index not in mapping:
                raise ModuleLinkError(
                    f"unit pc-map has unmapped pc_index {entry.pc_index}"
                )
            host_start = code_off + entry.host_start
            host_end = code_off + entry.host_end
            if host_end > MAX_U32:
                raise ModuleLinkError(
                    "unit pc-map range exceeds the u32 host range"
                )
            entries.append(unit_codec.PcMapEntry(
                host_start=host_start,
                host_end=host_end,
                pc_index=mapping[entry.pc_index],
                flags=entry.flags,
            ))
        pcmap_off = PC_MAP_HEADER_SIZE + PC_MAP_ENTRY_SIZE * entry_start
        pcmap_len = PC_MAP_ENTRY_SIZE * len(unit.meta.pc_map.entries)
        if pcmap_len > MAX_U32:
            raise ModuleLinkError("unit pc-map slice exceeds u32")
        result.append(LinkedUnit(
            unit=unit,
            report=report_unit,
            pcmap_off=pcmap_off,
            pcmap_len=pcmap_len,
        ))
        previous_end = code_off + code_len
    if previous_end < linked_text_size:
        _append_gap(entries, previous_end, linked_text_size)
    if previous_end > linked_text_size:
        raise ModuleLinkError("unit code ranges exceed linked .text")
    if not entries:
        raise ModuleLinkError("module pc-map has no entries")
    if len(entries) > MAX_U32:
        raise ModuleLinkError("module pc-map has too many entries")
    if len(pc_table) > MAX_U32:
        raise ModuleLinkError("module pc-map has too many pc-table values")
    pc_map = unit_codec.PcMap(
        flags=unit_codec.PC_MAP_UNIT_RELATIVE,
        entries=tuple(entries),
        pc_table=tuple(pc_table),
    )
    data = pc_map.encode()
    parsed = unit_codec.parse_pc_map_blob(data, linked_text_size)
    if parsed != pc_map:
        raise ModuleLinkError("module pc-map does not round-trip")
    ranges = [
        (unit.guest_off, unit.guest_off + unit.guest_size)
        for unit, _ in linked
    ]
    unit_codec.validate_pc_map_ranges(pc_map, ranges, guest_bits=64)
    return data, pc_map, result


def _write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    temporary.write_bytes(data)
    temporary.replace(path)


def assemble_module(config_path: Path) -> AssembledModule:
    config = load_config(config_path)
    report = load_report(config.report)
    linked = _load_units(config, report)
    pcmap_bytes, _pc_map, pcmap_units = _assemble_pcmap(
        linked, report.linked_text_size
    )
    manifest_units = [
        module_codec.Unit(
            key=item.unit.unit_key,
            guest_off=item.unit.guest_off,
            guest_size=item.unit.guest_size,
            code_off=item.report.code_off,
            code_len=item.report.code_len,
            pcmap_off=item.pcmap_off,
            pcmap_len=item.pcmap_len,
            flags=item.unit.meta.flags,
        )
        for item in pcmap_units
    ]
    manifest_units.sort(key=lambda unit: unit.key)
    for previous, current in zip(manifest_units, manifest_units[1:]):
        if previous.key >= current.key:
            raise ModuleLinkError("duplicate unit key in the manifest")
    try:
        module_bytes = config.module.read_bytes()
    except OSError as exc:
        raise ModuleLinkError(
            f"cannot read module {config.module}: {exc}"
        ) from exc
    module_text = verify_module_text(module_bytes, report)
    linked_text = module_text.text if module_text is not None else module_bytes
    _verify_linked_units(linked_text, linked)
    try:
        guest_bytes = config.guest_elf.read_bytes()
    except OSError as exc:
        raise ModuleLinkError(
            f"cannot read guest ELF {config.guest_elf}: {exc}"
        ) from exc
    if guest_bytes.startswith(ELF_MAGIC):
        parsed_build_id = parse_elf_build_id(guest_bytes)
        if (
            config.manifest.guest.build_id
            and config.manifest.guest.build_id != parsed_build_id
        ):
            raise ModuleLinkError(
                "config guest.build_id does not match the guest ELF"
            )
        guest_build_id = parsed_build_id
    else:
        if not config.manifest.guest.build_id:
            raise ModuleLinkError(
                "guest_elf is not an ELF; config guest.build_id is required"
            )
        guest_build_id = config.manifest.guest.build_id
    manifest = dataclasses.replace(
        config.manifest,
        module_sha256=hashlib.sha256(module_bytes).digest(),
        guest=dataclasses.replace(
            config.manifest.guest,
            build_id=guest_build_id,
            elf_sha256=hashlib.sha256(guest_bytes).digest(),
        ),
        units=tuple(manifest_units),
        pcmap_sha256=hashlib.sha256(pcmap_bytes).digest(),
    )
    manifest_bytes = module_codec.manifest_to_cbor(manifest)
    _write_atomic(config.pcmap_out, pcmap_bytes)
    _write_atomic(config.manifest_out, manifest_bytes)
    loaded = module_codec.manifest_from_cbor(manifest_bytes)
    if loaded != manifest:
        raise ModuleLinkError("manifest does not round-trip")
    module_codec.verify_artifact_hashes(
        loaded,
        module=config.module,
        pcmap=config.pcmap_out,
        guest_elf=config.guest_elf,
    )
    return AssembledModule(
        config=config,
        manifest=manifest,
        manifest_bytes=manifest_bytes,
        pcmap_bytes=pcmap_bytes,
        units=tuple(pcmap_units),
    )


def _sample_config(
    directory: Path,
    *,
    first_key: bytes = b"\x20" * 32,
    second_key: bytes = b"\x10" * 32,
) -> Path:
    first_object = unit_codec._minimal_aarch64_object()
    second_object = unit_codec._minimal_aarch64_object()
    first_text = unit_codec.elf_text(first_object)
    second_text = unit_codec.elf_text(second_object)
    if len(first_text) != 8 or len(second_text) != 8:
        raise ModuleLinkError("self-test object .text is not 8 bytes")

    def make_unit(
        object_bytes: bytes,
        text_size: int,
        key: bytes,
        guest_off: int,
        flags: int,
    ) -> unit_codec.UnitObject:
        guest_bytes = bytes([key[0]]) * 0x100
        pc_map = unit_codec.PcMap(
            flags=unit_codec.PC_MAP_UNIT_RELATIVE,
            entries=(
                unit_codec.PcMapEntry(
                    0,
                    text_size,
                    1,
                    unit_codec.PC_FAULTABLE,
                ),
            ),
            pc_table=(0, guest_off),
        )
        meta = unit_codec.UnitMeta(
            leaders=(guest_off,),
            pc_map=pc_map,
            flags=flags,
        )
        return unit_codec.UnitObject(
            unit_key=key,
            codegen_abi=unit_codec.CODEGEN_ABI,
            guest_off=guest_off,
            guest_size=0x100,
            guest_bytes_sha256=hashlib.sha256(guest_bytes).digest(),
            object_bytes=object_bytes,
            object_text_size=text_size,
            meta=meta,
        )

    first = make_unit(
        first_object, len(first_text), first_key, 0x401000, 1
    )
    second = make_unit(
        second_object, len(second_text), second_key, 0x402000, 2
    )
    (directory / "a.unit").write_bytes(
        unit_codec.encode_unit_object(first, guest_bits=64)
    )
    (directory / "b.unit").write_bytes(
        unit_codec.encode_unit_object(second, guest_bits=64)
    )
    development_text = first_text + second_text
    if len(development_text) != 16:
        raise ModuleLinkError("self-test linked text is not 16 bytes")
    (directory / "module.so").write_bytes(development_text)
    (directory / "guest.elf").write_bytes(b"development guest\n")

    report = {
        "schema": REPORT_SCHEMA,
        "kind": REPORT_KIND,
        "module": "sample",
        "text_base": 0x1000,
        "entry": 0x1000,
        "unit_text_size": 16,
        "linked_text_size": 16,
        "linked_text_sha256": hashlib.sha256(development_text).hexdigest(),
        "relocations": 0,
        "units": [
            {
                "module": "a",
                "object": "a.o",
                "manifest": "a.json",
                "code_off": 0,
                "code_len": 8,
                "entry": 0,
                "entry_off": 0,
                "entry_va": 0x1000,
                "object_text_sha256": hashlib.sha256(first_text).hexdigest(),
            },
            {
                "module": "b",
                "object": "b.o",
                "manifest": "b.json",
                "code_off": 8,
                "code_len": 8,
                "entry": 0,
                "entry_off": 8,
                "entry_va": 0x1008,
                "object_text_sha256": hashlib.sha256(second_text).hexdigest(),
            },
        ],
        "objects": ["a.o", "b.o"],
        "symbols": {},
    }
    (directory / "report.json").write_text(
        json.dumps(report, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )

    manifest = module_codec.manifest_to_json_dict(
        module_codec._sample_manifest()
    )
    manifest["module_key"] = {"$bytes": (b"\xAA" * 32).hex()}
    manifest["module_sha256"] = {"$bytes": ZERO32.hex()}
    manifest["guest"]["elf_sha256"] = {"$bytes": ZERO32.hex()}
    manifest["guest"]["entry_off"] = 0x401000
    manifest["units"] = []
    manifest["pcmap_sha256"] = {"$bytes": ZERO32.hex()}
    manifest["spill_sha256"] = {"$bytes": ZERO32.hex()}
    manifest["pack"] = None
    config = {
        "schema": SCHEMA,
        "kind": KIND,
        "manifest": manifest,
        "link_report": "report.json",
        "module": "module.so",
        "guest_elf": "guest.elf",
        "units": ["a.unit", "b.unit"],
        "pcmap_out": "pcmap.bin",
        "manifest_out": "manifest.cbor",
    }
    config_path = directory / "config.json"
    config_path.write_text(
        json.dumps(config, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    return config_path


def _check(condition: bool, message: str) -> None:
    if not condition:
        raise ModuleLinkError(f"self-test failed: {message}")


def _expect_raises(callable_: Callable[[], Any], label: str) -> None:
    try:
        callable_()
    except (ModuleLinkError, module_codec.ManifestError,
            unit_codec.UnitObjectError):
        return
    raise ModuleLinkError(f"self-test failed: {label} was accepted")


def _mutated_config(
    source: Path,
    target: Path,
    mutate: Callable[[dict[str, Any]], None],
) -> Path:
    raw = _load_json(source)
    if not isinstance(raw, dict):
        raise ModuleLinkError("self-test config is not an object")
    mutate(raw)
    target.write_text(
        json.dumps(raw, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    return target


def _minimal_guest_elf(build_id: bytes) -> bytes:
    note_name = b"GNU\x00"
    note = struct.pack(
        "<III", len(note_name), len(build_id), NT_GNU_BUILD_ID
    )
    note += note_name
    note += b"\x00" * (-len(note_name) % 4)
    note += build_id
    note += b"\x00" * (-len(build_id) % 4)
    phdr = struct.pack(
        "<IIQQQQQQ",
        PT_NOTE,
        4,
        ELF_HEADER.size + ELF_PHDR.size,
        0,
        0,
        len(note),
        len(note),
        4,
    )
    ident = (
        ELF_MAGIC
        + bytes([ELFCLASS64, ELFDATA2LSB, EV_CURRENT])
        + b"\x00" * 9
    )
    header = struct.pack(
        "<16sHHIQQQIHHHHHH",
        ident,
        ET_EXEC,
        EM_X86_64,
        EV_CURRENT,
        0x400000,
        ELF_HEADER.size,
        0,
        0,
        ELF_HEADER.size,
        ELF_PHDR.size,
        1,
        0,
        0,
        0,
    )
    return header + phdr + note


def _minimal_aarch64_module(
    text: bytes,
    *,
    text_addr: int = 0x1000,
    entry: int | None = None,
) -> bytes:
    """Build a minimal ET_DYN AArch64 ELF with one .text section."""
    if not text or len(text) % 4 != 0:
        raise ModuleLinkError(
            "self-test module text must be a positive multiple of 4"
        )
    if entry is None:
        entry = text_addr
    names = b"\x00.text\x00.shstrtab\x00"
    shoff = ELF_HEADER.size
    text_off = shoff + 3 * ELF64_SHDR.size
    shstr_off = text_off + len(text)
    ident = (
        ELF_MAGIC
        + bytes([ELFCLASS64, ELFDATA2LSB, EV_CURRENT])
        + b"\x00" * 9
    )
    header = ELF_HEADER.pack(
        ident,
        ET_DYN,
        EM_AARCH64,
        EV_CURRENT,
        entry,
        0,
        shoff,
        0,
        ELF_HEADER.size,
        0,
        0,
        ELF64_SHDR.size,
        3,
        2,
    )
    null = bytes(ELF64_SHDR.size)
    text_section = ELF64_SHDR.pack(
        1,
        SHT_PROGBITS,
        SHF_EXECINSTR | 0x2,
        text_addr,
        text_off,
        len(text),
        0,
        0,
        4,
        0,
    )
    shstr_section = ELF64_SHDR.pack(
        7,
        SHT_STRTAB,
        0,
        0,
        shstr_off,
        len(names),
        0,
        0,
        1,
        0,
    )
    return (
        header
        + null
        + text_section
        + shstr_section
        + text
        + names
    )


def run_self_test() -> None:
    build_dir = HERE.parents[2] / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(
        prefix="module_link_selftest_",
        dir=str(build_dir),
    ) as raw_directory:
        directory = Path(raw_directory)
        first_text = unit_codec.elf_text(unit_codec._minimal_aarch64_object())
        second_text = first_text
        config_path = _sample_config(directory)
        assembled = assemble_module(config_path)
        _check(
            assembled.entry_unit.unit.unit_key == b"\x20" * 32,
            "entry unit is the first link unit",
        )
        _check(
            assembled.entry_unit.report.code_off == 0,
            "entry unit starts at code offset zero",
        )
        _check(
            len(assembled.pcmap_bytes) == 72,
            "sample pcmap size",
        )
        parsed = unit_codec.parse_pc_map_blob(assembled.pcmap_bytes, 16)
        _check(len(parsed.entries) == 2, "sample pc-map entry count")
        _check(
            parsed.pc_table == (0, 0x401000, 0x402000),
            "sample pc-table",
        )
        _check(
            len(assembled.manifest.units) == 2,
            "sample manifest unit count",
        )
        _check(
            assembled.manifest.units[0].key == b"\x10" * 32,
            "manifest key order",
        )
        _check(
            assembled.manifest.units[0].code_off == 8,
            "second link unit code_off",
        )
        _check(
            assembled.manifest.units[0].pcmap_off == 32,
            "second link unit pcmap_off",
        )
        _check(
            assembled.manifest.units[1].key == b"\x20" * 32,
            "manifest key order",
        )
        _check(
            assembled.manifest.units[1].code_off == 0,
            "first link unit code_off",
        )
        _check(
            assembled.manifest.units[1].pcmap_off == 16,
            "first link unit pcmap_off",
        )
        _check(
            assembled.manifest.module_sha256
            == hashlib.sha256(
                (directory / "module.so").read_bytes()
            ).digest(),
            "module hash",
        )
        _check(
            assembled.manifest.guest.elf_sha256
            == hashlib.sha256(b"development guest\n").digest(),
            "guest hash",
        )
        _check(
            assembled.manifest.pcmap_sha256
            == hashlib.sha256(assembled.pcmap_bytes).digest(),
            "pcmap hash",
        )
        loaded = module_codec.load_manifest(
            directory / "manifest.cbor"
        )
        _check(loaded == assembled.manifest, "manifest reload")
        module_codec.verify_artifact_hashes(
            loaded,
            module=directory / "module.so",
            pcmap=directory / "pcmap.bin",
            guest_elf=directory / "guest.elf",
        )
        print(
            f"PASS: module assembler: 2 units, "
            f"{len(assembled.pcmap_bytes)} pcmap bytes, "
            f"{len(assembled.manifest_bytes)} manifest bytes"
        )

        gap_report = json.loads(
            (directory / "report.json").read_text(encoding="utf-8")
        )
        gap_report["units"][1].update({
            "code_off": 12,
            "entry_off": 12,
            "entry_va": 0x100C,
        })
        gap_report["unit_text_size"] = 20
        gap_report["linked_text_size"] = 20
        gap_module = first_text + b"\x00" * 4 + second_text
        if len(gap_module) != 20:
            raise ModuleLinkError("self-test gap module is not 20 bytes")
        gap_report["linked_text_sha256"] = hashlib.sha256(
            gap_module
        ).hexdigest()
        (directory / "module_gap.so").write_bytes(gap_module)
        (directory / "report_gap.json").write_text(
            json.dumps(gap_report, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        gap_config = _load_json(config_path)
        gap_config["link_report"] = "report_gap.json"
        gap_config["module"] = "module_gap.so"
        gap_config["pcmap_out"] = "pcmap_gap.bin"
        gap_config["manifest_out"] = "manifest_gap.cbor"
        gap_config_path = directory / "config_gap.json"
        gap_config_path.write_text(
            json.dumps(gap_config, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        gap = assemble_module(gap_config_path)
        gap_pc_map = unit_codec.parse_pc_map_blob(
            gap.pcmap_bytes, 20
        )
        _check(len(gap_pc_map.entries) == 3, "gap pc-map entry count")
        _check(
            gap.manifest.units[0].pcmap_off == 48,
            "gap second unit pcmap_off",
        )
        _check(
            gap.manifest.units[1].pcmap_off == 16,
            "gap first unit pcmap_off",
        )
        print("PASS: module assembler gap layout")

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_units.json",
                lambda raw: raw.__setitem__("units", ["a.unit"]),
            )),
            "unit count mismatch",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_manifest_units.json",
                lambda raw: raw["manifest"].__setitem__(
                    "units",
                    [{
                        "key": {"$bytes": (b"\x01" * 32).hex()},
                        "guest_off": 0,
                        "guest_size": 0x100,
                        "code_off": 0,
                        "code_len": 8,
                        "pcmap_off": 16,
                        "pcmap_len": 16,
                        "flags": 0,
                    }],
                ),
            )),
            "non-empty manifest units",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_module_key.json",
                lambda raw: raw["manifest"].__setitem__(
                    "module_key", {"$bytes": ZERO32.hex()}
                ),
            )),
            "zero module key",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_derived_hash.json",
                lambda raw: raw["manifest"].__setitem__(
                    "module_sha256", {"$bytes": (b"\x11" * 32).hex()}
                ),
            )),
            "non-zero derived hash",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_guest_path.json",
                lambda raw: raw.__setitem__("guest_elf", "missing.elf"),
            )),
            "missing guest ELF",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_report.json",
                lambda raw: raw.__setitem__(
                    "link_report", "missing-report.json"
                ),
            )),
            "missing link report",
        )
        overlap_report = json.loads(
            (directory / "report.json").read_text(encoding="utf-8")
        )
        overlap_report["units"][1].update({
            "code_off": 4,
            "entry_off": 4,
            "entry_va": 0x1004,
        })
        overlap_report["unit_text_size"] = 12
        (directory / "report_overlap.json").write_text(
            json.dumps(overlap_report, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_overlap.json",
                lambda raw: raw.__setitem__(
                    "link_report", "report_overlap.json"
                ),
            )),
            "overlapping report units",
        )
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_output_collision.json",
                lambda raw: raw.__setitem__("pcmap_out", "module.so"),
            )),
            "output collision",
        )
        elf_build_id = bytes(range(20))
        (directory / "guest_build_id.elf").write_bytes(
            _minimal_guest_elf(elf_build_id)
        )
        def elf_config(raw: dict[str, Any]) -> None:
            raw["guest_elf"] = "guest_build_id.elf"
            raw["manifest"]["guest"]["build_id"] = {"$bytes": ""}
        elf = assemble_module(_mutated_config(
            config_path,
            directory / "config_elf.json",
            elf_config,
        ))
        _check(
            elf.manifest.guest.build_id == elf_build_id,
            "guest ELF build-id",
        )
        _check(
            elf.manifest.guest.elf_sha256
            == hashlib.sha256(
                (directory / "guest_build_id.elf").read_bytes()
            ).digest(),
            "guest ELF hash",
        )
        print("PASS: guest ELF build-id parsed")

        module_text = first_text + second_text
        module_elf = _minimal_aarch64_module(module_text)
        (directory / "module_elf.so").write_bytes(module_elf)
        elf_module_report = json.loads(
            (directory / "report.json").read_text(encoding="utf-8")
        )
        elf_module_report["linked_text_sha256"] = hashlib.sha256(
            module_text
        ).hexdigest()
        (directory / "report_elf_module.json").write_text(
            json.dumps(elf_module_report, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

        def elf_module_config(raw: dict[str, Any]) -> None:
            raw["module"] = "module_elf.so"
            raw["link_report"] = "report_elf_module.json"
            raw["pcmap_out"] = "pcmap_elf.bin"
            raw["manifest_out"] = "manifest_elf.cbor"

        elf_module = assemble_module(_mutated_config(
            config_path,
            directory / "config_elf_module.json",
            elf_module_config,
        ))
        _check(
            elf_module.manifest.module_sha256
            == hashlib.sha256(module_elf).digest(),
            "module ELF hash",
        )
        print("PASS: module ELF .text, address and entry verified")

        base_report = json.loads(
            (directory / "report_elf_module.json").read_text(
                encoding="utf-8"
            )
        )
        base_report["text_base"] = 0x2000
        base_report["entry"] = 0x2000
        base_report["units"][0]["entry_va"] = 0x2000
        base_report["units"][1]["entry_va"] = 0x2008
        (directory / "report_elf_base.json").write_text(
            json.dumps(base_report, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        base_module = _minimal_aarch64_module(
            module_text, text_addr=0x2000, entry=0x2000
        )
        (directory / "module_elf_base.so").write_bytes(base_module)

        def base_module_config(raw: dict[str, Any]) -> None:
            elf_module_config(raw)
            raw["module"] = "module_elf_base.so"
            raw["link_report"] = "report_elf_base.json"
            raw["pcmap_out"] = "pcmap_elf_base.bin"
            raw["manifest_out"] = "manifest_elf_base.cbor"

        base = assemble_module(_mutated_config(
            config_path,
            directory / "config_elf_base.json",
            base_module_config,
        ))
        _check(
            base.manifest.module_sha256
            == hashlib.sha256(base_module).digest(),
            "module ELF nonzero base hash",
        )
        print("PASS: module ELF nonzero .text base and entry verified")

        unaligned_module = _minimal_aarch64_module(
            module_text, text_addr=0x2002, entry=0x2002
        )
        (directory / "module_elf_unaligned.so").write_bytes(
            unaligned_module
        )

        def unaligned_module_config(raw: dict[str, Any]) -> None:
            elf_module_config(raw)
            raw["module"] = "module_elf_unaligned.so"
            raw["pcmap_out"] = "pcmap_elf_unaligned.bin"
            raw["manifest_out"] = "manifest_elf_unaligned.cbor"

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "config_elf_unaligned.json",
                unaligned_module_config,
            )),
            "module ELF unaligned .text",
        )

        bad_units_text = bytearray(module_text)
        bad_units_text[0] ^= 0x01
        bad_units_text = bytes(bad_units_text)
        (directory / "module_bad_units.so").write_bytes(bad_units_text)
        bad_units_report = json.loads(
            (directory / "report.json").read_text(encoding="utf-8")
        )
        bad_units_report["linked_text_sha256"] = hashlib.sha256(
            bad_units_text
        ).hexdigest()
        (directory / "report_bad_units.json").write_text(
            json.dumps(bad_units_report, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

        def bad_units_config(raw: dict[str, Any]) -> None:
            raw["module"] = "module_bad_units.so"
            raw["link_report"] = "report_bad_units.json"
            raw["pcmap_out"] = "pcmap_bad_units.bin"
            raw["manifest_out"] = "manifest_bad_units.cbor"

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "config_bad_units_module.json",
                bad_units_config,
            )),
            "linked unit word mismatch",
        )
        print("PASS: linked unit words are re-verified")

        bad_entry_elf = _minimal_aarch64_module(module_text, entry=0x1004)
        (directory / "module_bad_entry.so").write_bytes(bad_entry_elf)

        def bad_entry_config(raw: dict[str, Any]) -> None:
            elf_module_config(raw)
            raw["module"] = "module_bad_entry.so"
            raw["pcmap_out"] = "pcmap_bad_entry.bin"
            raw["manifest_out"] = "manifest_bad_entry.cbor"

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "config_bad_module_entry.json",
                bad_entry_config,
            )),
            "module ELF entry mismatch",
        )

        bad_text_elf = _minimal_aarch64_module(b"\x00" * 20)
        (directory / "module_bad_text.so").write_bytes(bad_text_elf)

        def bad_text_config(raw: dict[str, Any]) -> None:
            elf_module_config(raw)
            raw["module"] = "module_bad_text.so"
            raw["pcmap_out"] = "pcmap_bad_text.bin"
            raw["manifest_out"] = "manifest_bad_text.cbor"

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "config_bad_module_text.json",
                bad_text_config,
            )),
            "module ELF .text size mismatch",
        )

        bad_hash_elf = _minimal_aarch64_module(b"\xAA" * 16)
        (directory / "module_bad_hash.so").write_bytes(bad_hash_elf)

        def bad_hash_config(raw: dict[str, Any]) -> None:
            elf_module_config(raw)
            raw["module"] = "module_bad_hash.so"
            raw["pcmap_out"] = "pcmap_bad_hash.bin"
            raw["manifest_out"] = "manifest_bad_hash.cbor"

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "config_bad_module_hash.json",
                bad_hash_config,
            )),
            "module ELF .text hash mismatch",
        )

        bad_synthetic = b"development txt?"
        if len(bad_synthetic) != 16:
            raise ModuleLinkError("self-test bad synthetic text is not 16 bytes")
        (directory / "module_bad_synthetic.so").write_bytes(bad_synthetic)

        def bad_synthetic_config(raw: dict[str, Any]) -> None:
            raw["module"] = "module_bad_synthetic.so"
            raw["pcmap_out"] = "pcmap_bad_synthetic.bin"
            raw["manifest_out"] = "manifest_bad_synthetic.cbor"

        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "config_bad_synthetic_module.json",
                bad_synthetic_config,
            )),
            "synthetic module hash mismatch",
        )
        print("PASS: module ELF/synthetic mismatches fail closed")

        def mismatched_build_id(raw: dict[str, Any]) -> None:
            raw["guest_elf"] = "guest_build_id.elf"
            raw["manifest"]["guest"]["build_id"] = {
                "$bytes": (b"\xAA" * 20).hex()
            }
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_elf_build_id.json",
                mismatched_build_id,
            )),
            "mismatched guest build-id",
        )
        no_note = bytearray(_minimal_guest_elf(b""))
        struct.pack_into("<I", no_note, ELF_HEADER.size, PT_LOAD)
        (directory / "guest_no_note.elf").write_bytes(bytes(no_note))
        def no_note(raw: dict[str, Any]) -> None:
            raw["guest_elf"] = "guest_no_note.elf"
            raw["manifest"]["guest"]["build_id"] = {"$bytes": ""}
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_elf_note.json",
                no_note,
            )),
            "guest ELF without build-id",
        )
        (directory / "guest_empty_note.elf").write_bytes(
            _minimal_guest_elf(b"")
        )
        def empty_note(raw: dict[str, Any]) -> None:
            raw["guest_elf"] = "guest_empty_note.elf"
            raw["manifest"]["guest"]["build_id"] = {"$bytes": ""}
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_elf_empty_note.json",
                empty_note,
            )),
            "empty guest build-id",
        )
        def non_elf_empty(raw: dict[str, Any]) -> None:
            raw["manifest"]["guest"]["build_id"] = {"$bytes": ""}
        _expect_raises(
            lambda: assemble_module(_mutated_config(
                config_path,
                directory / "bad_non_elf.json",
                non_elf_empty,
            )),
            "non-ELF guest without build-id",
        )
        print("PASS: module assembler negative cases fail closed")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--dump-json", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        try:
            run_self_test()
            return 0
        except (
            ModuleLinkError,
            module_codec.ManifestError,
            module_codec.CBORError,
            unit_codec.UnitObjectError,
            OSError,
        ) as exc:
            print(f"FAIL: {exc}")
            return 1
    if args.config is None:
        parser.error("--config or --self-test is required")
    try:
        assembled = assemble_module(args.config)
        if args.dump_json:
            print(json.dumps(
                module_codec.manifest_to_json_dict(assembled.manifest),
                indent=2,
                sort_keys=True,
            ))
        print(
            f"PASS: wrote {assembled.config.pcmap_out}: "
            f"{len(assembled.pcmap_bytes)} bytes"
        )
        print(
            f"PASS: wrote {assembled.config.manifest_out}: "
            f"{len(assembled.manifest_bytes)} bytes, "
            f"{len(assembled.manifest.units)} units"
        )
        return 0
    except (
        ModuleLinkError,
        module_codec.ManifestError,
        module_codec.CBORError,
        unit_codec.UnitObjectError,
        OSError,
    ) as exc:
        print(f"FAIL: {exc}")
        return 1


if __name__ == "__main__":
    sys.exit(main())

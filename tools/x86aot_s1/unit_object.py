#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Encode, decode and validate the schema-1 AOT Unit object.

The normative field list is in `docs/08-module-link-cache/02-aot-cache-and-packs.md`
section 4.3.  This tool is a development-side codec and fail-closed validator,
not the product Unit-object emitter.  It also validates the pc-map fragment
described in `docs/04-codegen-abi/05-pc-map-and-dwarf.md` and section 5.2 of
`docs/08-module-link-cache.md`.

Fixed header fields are little-endian, matching the AArch64 ELF object and the
pc-map blob.  The normative section does not spell out the header endianness;
if the product emitter chooses another encoding, it must bump `schema`.

The meta value is a deterministic CBOR map with exactly three keys:

  leaders  array of guest addresses, strictly increasing and inside the unit's
           guest range
  pc_map   byte string containing one PcMapBlob for this unit
  flags    unsigned 32-bit unit flags (semantics are owned by the emitter)

`leaders` and the pc-map `pc_table` use the same module-relative guest
coordinate space as `guest_off`/`guest_size`; the runtime adds `guest_base`
when it validates or enters the unit.  This follows section 4.2 of
`02-aot-cache-and-packs.md` and keeps the artifact independent of ASLR.

The codec accepts any definite-length CBOR map order on input, but requires the
canonical encoding produced by `module_manifest.encode_canonical`.  This keeps
the SHA-256 trailer reproducible.  The trailer is SHA-256(object bytes || meta
bytes), exactly as section 4.3 requires.

The object must be an AArch64 ELF64 relocatable with one non-empty `.text`
section.  The codec reads only the ELF section table; it does not link or
execute the object.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Sequence

from module_manifest import (
    CBORError,
    ManifestError,
    decode_cbor,
    encode_canonical,
)

MAGIC = b"X86AOTU1"
SCHEMA = 1
CODEGEN_ABI = 1
HEADER_SIZE = 108
TRAILER_SIZE = 32
MAX_FILE_SIZE = 1 << 34
PC_MAP_MAGIC = 0x43504158
PC_MAP_VERSION = 1
PC_MAP_UNIT_RELATIVE = 1 << 0
PC_MAP_PAGE_INDEX = 1 << 1
PC_NONE = 1 << 0
PC_FAULTABLE = 1 << 1
PC_SPILL_MAP = 1 << 2
PC_ENTRY = 1 << 3
PC_SITE = 1 << 4
PC_TRAMPOLINE = 1 << 5
PC_ENTRY_FLAGS = (
    PC_NONE
    | PC_FAULTABLE
    | PC_SPILL_MAP
    | PC_ENTRY
    | PC_SITE
    | PC_TRAMPOLINE
)
EM_AARCH64 = 183
ET_REL = 1
SHT_PROGBITS = 1
SHT_STRTAB = 3
SHT_REL = 9
SHT_RELA = 4
SHF_EXECINSTR = 1 << 2
R_AARCH64_CALL26 = 283


class UnitObjectError(ValueError):
    """A Unit object is malformed or inconsistent."""


@dataclass(frozen=True)
class PcMapEntry:
    host_start: int
    host_end: int
    pc_index: int
    flags: int


@dataclass(frozen=True)
class PcMap:
    flags: int
    entries: tuple[PcMapEntry, ...]
    pc_table: tuple[int, ...]

    def encode(self) -> bytes:
        if self.flags & ~PC_MAP_UNIT_RELATIVE:
            raise UnitObjectError("pc-map header has unknown flags")
        if self.flags & PC_MAP_PAGE_INDEX:
            raise UnitObjectError("pc-map page index is not supported")
        if not self.entries:
            raise UnitObjectError("pc-map must have at least one entry")
        if not self.pc_table:
            raise UnitObjectError("pc-map must have at least one pc")
        header = struct.pack(
            "<IHHII",
            PC_MAP_MAGIC,
            PC_MAP_VERSION,
            self.flags,
            len(self.entries),
            len(self.pc_table),
        )
        entries = b"".join(
            struct.pack(
                "<IIII",
                entry.host_start,
                entry.host_end,
                entry.pc_index,
                entry.flags,
            )
            for entry in self.entries
        )
        table = b"".join(
            struct.pack("<Q", value) for value in self.pc_table
        )
        return header + entries + table


@dataclass(frozen=True)
class UnitMeta:
    leaders: tuple[int, ...]
    pc_map: PcMap
    flags: int


@dataclass(frozen=True)
class UnitObject:
    unit_key: bytes
    codegen_abi: int
    guest_off: int
    guest_size: int
    guest_bytes_sha256: bytes
    object_bytes: bytes
    object_text_size: int
    meta: UnitMeta


def _uint(value: Any, name: str, bits: int) -> int:
    if not isinstance(value, int) or isinstance(value, bool):
        raise UnitObjectError(f"{name} must be an integer")
    if value < 0 or value > (1 << bits) - 1:
        raise UnitObjectError(f"{name} is out of range for u{bits}: {value}")
    return value


def _hash32(value: Any, name: str) -> bytes:
    if not isinstance(value, bytes) or len(value) != 32:
        raise UnitObjectError(f"{name} must be 32 bytes")
    return value


def _bytes(value: Any, name: str, length: int | None = None) -> bytes:
    if not isinstance(value, bytes):
        raise UnitObjectError(f"{name} must be a byte string")
    if length is not None and len(value) != length:
        raise UnitObjectError(
            f"{name} must be {length} bytes, got {len(value)}"
        )
    return value


def _guest_limit(guest_bits: int) -> int:
    if guest_bits not in (32, 64):
        raise UnitObjectError("guest_bits must be 32 or 64")
    return 1 << guest_bits


def _canonical_guest_pc(value: int, guest_bits: int) -> bool:
    if guest_bits == 32:
        return 0 <= value <= 0xFFFFFFFF
    if value <= 0x00007FFFFFFFFFFF:
        return True
    return 0xFFFF800000000000 <= value <= 0xFFFFFFFFFFFFFFFF


def elf_text(data: bytes) -> bytes:
    """Return the single `.text` section contents of an AArch64 ET_REL."""
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise UnitObjectError("object is not an ELF file")
    if data[4] != 2:
        raise UnitObjectError("object is not ELF64")
    if data[5] != 1:
        raise UnitObjectError("object is not little-endian")
    if data[6] != 1:
        raise UnitObjectError("object has an unsupported ELF version")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_type != ET_REL:
        raise UnitObjectError(f"object is not ET_REL: e_type={e_type}")
    if e_machine != EM_AARCH64:
        raise UnitObjectError(
            f"object is not AArch64: e_machine={e_machine}"
        )
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
        "<HHH", data, 58
    )
    if e_shentsize < 64:
        raise UnitObjectError("object has a short section header")
    if e_shnum == 0 or e_shstrndx >= e_shnum:
        raise UnitObjectError("object has an invalid section table")
    if e_shoff > len(data) or e_shnum * e_shentsize > len(data) - e_shoff:
        raise UnitObjectError("object section table is out of bounds")

    def section(index: int) -> tuple[int, int, int, int, int]:
        offset = e_shoff + index * e_shentsize
        if offset + 64 > len(data):
            raise UnitObjectError("object section header is out of bounds")
        name, sh_type, _, _, sh_offset, sh_size = struct.unpack_from(
            "<IIQQQQ", data, offset
        )
        return name, sh_type, sh_offset, sh_size, offset

    _, shstr_type, shstr_off, shstr_size, _ = section(e_shstrndx)
    if shstr_type != SHT_STRTAB:
        raise UnitObjectError("object section-name table is not a strtab")
    if shstr_off > len(data) or shstr_size > len(data) - shstr_off:
        raise UnitObjectError("object section-name table is out of bounds")
    strings = data[shstr_off:shstr_off + shstr_size]

    text: bytes | None = None
    for index in range(e_shnum):
        name_off, sh_type, sh_offset, sh_size, shdr_offset = section(index)
        if name_off >= len(strings):
            raise UnitObjectError("object section name is out of bounds")
        end = strings.find(b"\0", name_off)
        if end < 0:
            raise UnitObjectError("object section name is not terminated")
        name = strings[name_off:end]
        if name != b".text":
            continue
        if text is not None:
            raise UnitObjectError("object has more than one .text section")
        if sh_type != SHT_PROGBITS:
            raise UnitObjectError("object .text is not SHT_PROGBITS")
        sh_flags = struct.unpack_from("<Q", data, shdr_offset + 8)[0]
        sh_addralign = struct.unpack_from("<Q", data, shdr_offset + 48)[0]
        if not sh_flags & SHF_EXECINSTR:
            raise UnitObjectError("object .text is not executable")
        if sh_addralign < 4 or sh_addralign & (sh_addralign - 1):
            raise UnitObjectError(
                "object .text alignment is not a power of two >= 4"
            )
        if sh_offset > len(data) or sh_size > len(data) - sh_offset:
            raise UnitObjectError("object .text is out of bounds")
        if sh_size == 0:
            raise UnitObjectError("object .text is empty")
        if sh_size % 4 != 0:
            raise UnitObjectError("object .text size is not a multiple of 4")
        text = data[sh_offset:sh_offset + sh_size]
    if text is None:
        raise UnitObjectError("object has no .text section")
    return text


def elf_text_size(data: bytes) -> int:
    """Return the size of the single `.text` section in an AArch64 ET_REL."""
    return len(elf_text(data))


def elf_call_relocations(data: bytes) -> tuple[int, ...]:
    """Return sorted `R_AARCH64_CALL26` offsets in an ET_REL `.text`."""
    text = elf_text(data)
    text_size = len(text)
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    if e_shentsize < 64:
        raise UnitObjectError("object has a short section header")
    if e_shnum == 0 or e_shstrndx >= e_shnum:
        raise UnitObjectError("object has an invalid section table")
    if e_shoff > len(data) or e_shnum * e_shentsize > len(data) - e_shoff:
        raise UnitObjectError("object section table is out of bounds")

    sections: list[tuple[int, ...]] = []
    for index in range(e_shnum):
        offset = e_shoff + index * e_shentsize
        sections.append(struct.unpack_from("<IIQQQQIIQQ", data, offset))

    shstr = sections[e_shstrndx]
    shstr_type = shstr[1]
    shstr_offset = shstr[4]
    shstr_size = shstr[5]
    if shstr_type != SHT_STRTAB:
        raise UnitObjectError("object section-name table is not a strtab")
    if shstr_offset > len(data) or shstr_size > len(data) - shstr_offset:
        raise UnitObjectError("object section-name table is out of bounds")
    names = data[shstr_offset:shstr_offset + shstr_size]

    text_index: int | None = None
    for index, section in enumerate(sections):
        name_offset = section[0]
        if name_offset >= len(names):
            raise UnitObjectError("object section name is out of bounds")
        name_end = names.find(b"\0", name_offset)
        if name_end < 0:
            raise UnitObjectError("object section name is not terminated")
        if names[name_offset:name_end] == b".text":
            if text_index is not None:
                raise UnitObjectError("object has more than one .text section")
            text_index = index
    if text_index is None:
        raise UnitObjectError("object has no .text section")

    offsets: list[int] = []
    for section in sections:
        sh_type = section[1]
        sh_offset = section[4]
        sh_size = section[5]
        sh_info = section[7]
        sh_entsize = section[9]
        if sh_info != text_index:
            continue
        if sh_type == SHT_REL:
            raise UnitObjectError(
                "object uses unsupported REL relocations for .text"
            )
        if sh_type != SHT_RELA:
            continue
        if sh_entsize != 24:
            raise UnitObjectError(
                "object .text RELA entry size is not 24"
            )
        if sh_offset > len(data) or sh_size > len(data) - sh_offset:
            raise UnitObjectError("object .text RELA is out of bounds")
        if sh_size % 24 != 0:
            raise UnitObjectError("object .text RELA size is not a multiple of 24")
        for index in range(sh_size // 24):
            r_offset, r_info, _r_addend = struct.unpack_from(
                "<QQq", data, sh_offset + index * 24
            )
            r_type = r_info & 0xFFFFFFFF
            if r_type != R_AARCH64_CALL26:
                raise UnitObjectError(
                    f"object .text relocation type {r_type} is unsupported"
                )
            if r_offset % 4 != 0 or r_offset + 4 > text_size:
                raise UnitObjectError(
                    "object .text relocation offset is out of range"
                )
            offsets.append(r_offset)
    if len(set(offsets)) != len(offsets):
        raise UnitObjectError("object has duplicate .text relocation offsets")
    return tuple(sorted(offsets))


def parse_pc_map_blob(data: bytes, text_size: int) -> PcMap:
    """Parse and structurally validate one PcMapBlob.

    The guest address space is not known at this layer: the blob is checked for
    a contiguous host range covering `[0, text_size)`, valid flags and pc_index
    bounds, and `pc_table[0] == 0`.  Use `validate_pc_map_ranges()` or
    `parse_pc_map()` to check the guest PCs as well.
    """
    if len(data) < 16:
        raise UnitObjectError("pc-map is shorter than its header")
    magic, version, flags, count, pc_count = struct.unpack_from(
        "<IHHII", data, 0
    )
    if magic != PC_MAP_MAGIC:
        raise UnitObjectError(f"pc-map magic is {magic:#x}")
    if version != PC_MAP_VERSION:
        raise UnitObjectError(f"pc-map version is {version}")
    if flags & ~PC_MAP_UNIT_RELATIVE:
        raise UnitObjectError(f"pc-map header flags are {flags:#x}")
    if not flags & PC_MAP_UNIT_RELATIVE:
        raise UnitObjectError("pc-map is not unit-relative")
    if count == 0:
        raise UnitObjectError("pc-map has no entries")
    if pc_count == 0:
        raise UnitObjectError("pc-map has no pc table")
    expected = 16 + 16 * count + 8 * pc_count
    if len(data) != expected:
        raise UnitObjectError(
            f"pc-map size is {len(data)}, expected {expected}"
        )
    entries: list[PcMapEntry] = []
    cursor = 16
    previous_end = 0
    for index in range(count):
        host_start, host_end, pc_index, entry_flags = struct.unpack_from(
            "<IIII", data, cursor
        )
        cursor += 16
        if host_start >= host_end:
            raise UnitObjectError(
                f"pc-map entry {index} has an empty host range"
            )
        if host_start % 4 != 0 or host_end % 4 != 0:
            raise UnitObjectError(
                f"pc-map entry {index} is not 4-byte aligned"
            )
        if host_end > text_size:
            raise UnitObjectError(
                f"pc-map entry {index} ends outside .text"
            )
        if index == 0 and host_start != 0:
            raise UnitObjectError("pc-map does not start at host offset 0")
        if host_start != previous_end:
            raise UnitObjectError(
                f"pc-map entry {index} is not contiguous at {host_start:#x}"
            )
        previous_end = host_end
        if entry_flags & ~PC_ENTRY_FLAGS:
            raise UnitObjectError(
                f"pc-map entry {index} has unknown flags "
                f"{entry_flags:#x}"
            )
        if entry_flags & PC_SPILL_MAP:
            raise UnitObjectError("pc-map uses reserved PC_SPILL_MAP")
        if pc_index >= pc_count:
            raise UnitObjectError(
                f"pc-map entry {index} pc_index is out of range"
            )
        if entry_flags & PC_NONE:
            if pc_index != 0:
                raise UnitObjectError(
                    f"pc-map entry {index} PC_NONE has pc_index {pc_index}"
                )
            if entry_flags & (PC_FAULTABLE | PC_SITE | PC_TRAMPOLINE):
                raise UnitObjectError(
                    f"pc-map entry {index} PC_NONE has incompatible flags"
                )
        if entry_flags & PC_TRAMPOLINE and pc_index == 0:
            raise UnitObjectError(
                f"pc-map entry {index} trampoline has pc_index 0"
            )
        if not entry_flags & PC_NONE and pc_index == 0:
            raise UnitObjectError(
                f"pc-map entry {index} uses pc_index 0 without PC_NONE"
            )
        entries.append(PcMapEntry(
            host_start=host_start,
            host_end=host_end,
            pc_index=pc_index,
            flags=entry_flags,
        ))
    if previous_end != text_size:
        raise UnitObjectError(
            f"pc-map covers [0, {previous_end:#x}), .text ends at "
            f"{text_size:#x}"
        )
    pc_table = tuple(
        struct.unpack_from("<Q", data, cursor + 8 * index)[0]
        for index in range(pc_count)
    )
    if pc_table[0] != 0:
        raise UnitObjectError("pc-map pc_table[0] is not zero")
    return PcMap(flags=flags, entries=tuple(entries), pc_table=pc_table)


def validate_pc_map_ranges(
    pc_map: PcMap,
    guest_ranges: Sequence[tuple[int, int]],
    guest_bits: int = 32,
) -> None:
    """Check every non-sentinel guest PC against one of the unit ranges."""
    if not guest_ranges:
        raise UnitObjectError("pc-map has no guest ranges to validate")
    if not pc_map.pc_table:
        raise UnitObjectError("pc-map has no pc table")
    if pc_map.pc_table[0] != 0:
        raise UnitObjectError("pc-map pc_table[0] is not zero")
    limit = _guest_limit(guest_bits)
    normalized: list[tuple[int, int]] = []
    for index, (start, end) in enumerate(guest_ranges):
        _uint(start, f"guest_ranges[{index}].start", 64)
        if not isinstance(end, int) or isinstance(end, bool):
            raise UnitObjectError(
                f"guest_ranges[{index}].end must be an integer"
            )
        if start > limit or end < 0 or end > limit:
            raise UnitObjectError(
                f"guest_ranges[{index}] exceeds guest_bits"
            )
        if start >= end:
            raise UnitObjectError(
                f"guest_ranges[{index}] is empty or reversed"
            )
        normalized.append((start, end))
    for index, value in enumerate(pc_map.pc_table[1:], start=1):
        if not _canonical_guest_pc(value, guest_bits):
            raise UnitObjectError(
                f"pc-map pc_table[{index}] is not canonical"
            )
        if not any(start <= value < end for start, end in normalized):
            raise UnitObjectError(
                f"pc-map pc_table[{index}] is outside the unit guest ranges"
            )


def parse_pc_map(
    data: bytes,
    text_size: int,
    guest_off: int,
    guest_size: int,
    guest_bits: int = 32,
) -> PcMap:
    pc_map = parse_pc_map_blob(data, text_size)
    limit = _guest_limit(guest_bits)
    guest_end = guest_off + guest_size
    if guest_end > limit:
        raise UnitObjectError("unit guest range exceeds guest_bits")
    validate_pc_map_ranges(
        pc_map,
        ((guest_off, guest_end),),
        guest_bits,
    )
    return pc_map


def encode_meta(meta: UnitMeta) -> bytes:
    if not meta.leaders:
        raise UnitObjectError("meta leaders must not be empty")
    previous = -1
    for index, leader in enumerate(meta.leaders):
        _uint(leader, f"leaders[{index}]", 64)
        if leader <= previous:
            raise UnitObjectError("meta leaders must be strictly increasing")
        previous = leader
    _uint(meta.flags, "meta flags", 32)
    pc_map_bytes = meta.pc_map.encode()
    return encode_canonical({
        "flags": meta.flags,
        "leaders": list(meta.leaders),
        "pc_map": pc_map_bytes,
    })


def decode_meta(
    data: bytes,
    text_size: int,
    guest_off: int,
    guest_size: int,
    guest_bits: int = 32,
) -> UnitMeta:
    try:
        value = decode_cbor(data)
    except CBORError as exc:
        raise UnitObjectError(f"meta CBOR is invalid: {exc}") from exc
    if not isinstance(value, dict):
        raise UnitObjectError("meta must be a CBOR map")
    if set(value) != {"flags", "leaders", "pc_map"}:
        raise UnitObjectError(
            "meta must contain exactly flags, leaders and pc_map"
        )
    raw_leaders = value["leaders"]
    if not isinstance(raw_leaders, list) or not raw_leaders:
        raise UnitObjectError("meta leaders must be a non-empty array")
    leaders: list[int] = []
    previous = -1
    limit = _guest_limit(guest_bits)
    guest_end = guest_off + guest_size
    if guest_end > limit:
        raise UnitObjectError("unit guest range exceeds guest_bits")
    for index, raw in enumerate(raw_leaders):
        leader = _uint(raw, f"leaders[{index}]", 64)
        if leader <= previous:
            raise UnitObjectError("meta leaders must be strictly increasing")
        if not guest_off <= leader < guest_end:
            raise UnitObjectError(
                f"meta leader {index} is outside the unit guest range"
            )
        leaders.append(leader)
        previous = leader
    pc_map_bytes = _bytes(value["pc_map"], "meta pc_map")
    pc_map = parse_pc_map(
        pc_map_bytes,
        text_size,
        guest_off,
        guest_size,
        guest_bits,
    )
    flags = _uint(value["flags"], "meta flags", 32)
    meta = UnitMeta(
        leaders=tuple(leaders),
        pc_map=pc_map,
        flags=flags,
    )
    if data != encode_meta(meta):
        raise UnitObjectError("meta CBOR is not canonical")
    return meta


def _validate_unit(unit: UnitObject, guest_bits: int) -> None:
    _hash32(unit.unit_key, "unit_key")
    if unit.codegen_abi != CODEGEN_ABI:
        raise UnitObjectError(
            f"codegen_abi is {unit.codegen_abi}, expected {CODEGEN_ABI}"
        )
    _uint(unit.guest_off, "guest_off", 64)
    _uint(unit.guest_size, "guest_size", 32)
    if unit.guest_size == 0:
        raise UnitObjectError("guest_size must not be zero")
    limit = _guest_limit(guest_bits)
    if unit.guest_off + unit.guest_size > limit:
        raise UnitObjectError("unit guest range exceeds guest_bits")
    _hash32(unit.guest_bytes_sha256, "guest_bytes_sha256")
    _bytes(unit.object_bytes, "object_bytes")
    if not unit.object_bytes:
        raise UnitObjectError("object_bytes must not be empty")
    text_size = elf_text_size(unit.object_bytes)
    if text_size != unit.object_text_size:
        raise UnitObjectError(
            f"object_text_size is {unit.object_text_size}, expected {text_size}"
        )
    meta_bytes = encode_meta(unit.meta)
    parsed = decode_meta(
        meta_bytes,
        text_size,
        unit.guest_off,
        unit.guest_size,
        guest_bits,
    )
    if parsed != unit.meta:
        raise UnitObjectError("unit meta does not round-trip")


def encode_unit_object(unit: UnitObject, guest_bits: int = 32) -> bytes:
    _validate_unit(unit, guest_bits)
    meta_bytes = encode_meta(unit.meta)
    object_size = len(unit.object_bytes)
    meta_size = len(meta_bytes)
    if object_size > 0xFFFFFFFFFFFFFFFF or meta_size > 0xFFFFFFFFFFFFFFFF:
        raise UnitObjectError("object or meta size does not fit u64")
    header = b"".join([
        MAGIC,
        struct.pack("<I", SCHEMA),
        unit.unit_key,
        struct.pack("<I", unit.codegen_abi),
        struct.pack("<Q", unit.guest_off),
        struct.pack("<I", unit.guest_size),
        unit.guest_bytes_sha256,
        struct.pack("<Q", object_size),
        struct.pack("<Q", meta_size),
    ])
    if len(header) != HEADER_SIZE:
        raise UnitObjectError(f"internal header size is {len(header)}")
    trailer = hashlib.sha256(unit.object_bytes + meta_bytes).digest()
    return header + unit.object_bytes + meta_bytes + trailer


def decode_unit_object(
    data: bytes,
    guest_bits: int = 32,
    guest_bytes: bytes | None = None,
) -> UnitObject:
    if len(data) < HEADER_SIZE + TRAILER_SIZE:
        raise UnitObjectError("unit object is shorter than header and trailer")
    if len(data) > MAX_FILE_SIZE:
        raise UnitObjectError("unit object is larger than the limit")
    if data[:8] != MAGIC:
        raise UnitObjectError(f"unit object magic is {data[:8]!r}")
    schema = struct.unpack_from("<I", data, 8)[0]
    if schema != SCHEMA:
        raise UnitObjectError(f"unit object schema is {schema}")
    unit_key = data[12:44]
    codegen_abi = struct.unpack_from("<I", data, 44)[0]
    guest_off = struct.unpack_from("<Q", data, 48)[0]
    guest_size = struct.unpack_from("<I", data, 56)[0]
    guest_bytes_sha256 = data[60:92]
    object_size = struct.unpack_from("<Q", data, 92)[0]
    meta_size = struct.unpack_from("<Q", data, 100)[0]
    if codegen_abi != CODEGEN_ABI:
        raise UnitObjectError(
            f"codegen_abi is {codegen_abi}, expected {CODEGEN_ABI}"
        )
    if guest_size == 0:
        raise UnitObjectError("guest_size must not be zero")
    if guest_off + guest_size > _guest_limit(guest_bits):
        raise UnitObjectError("unit guest range exceeds guest_bits")
    if object_size == 0:
        raise UnitObjectError("object_size must not be zero")
    if meta_size == 0:
        raise UnitObjectError("meta_size must not be zero")
    expected = HEADER_SIZE + object_size + meta_size + TRAILER_SIZE
    if expected != len(data):
        raise UnitObjectError(
            f"unit object size is {len(data)}, expected {expected}"
        )
    object_start = HEADER_SIZE
    meta_start = object_start + object_size
    trailer_start = meta_start + meta_size
    object_bytes = data[object_start:meta_start]
    meta_bytes = data[meta_start:trailer_start]
    trailer = data[trailer_start:]
    actual = hashlib.sha256(object_bytes + meta_bytes).digest()
    if actual != trailer:
        raise UnitObjectError("unit object SHA-256 trailer does not match")
    text_size = elf_text_size(object_bytes)
    meta = decode_meta(
        meta_bytes,
        text_size,
        guest_off,
        guest_size,
        guest_bits,
    )
    if guest_bytes is not None:
        if len(guest_bytes) != guest_size:
            raise UnitObjectError(
                f"guest bytes are {len(guest_bytes)} bytes, "
                f"expected {guest_size}"
            )
        digest = hashlib.sha256(guest_bytes).digest()
        if digest != guest_bytes_sha256:
            raise UnitObjectError("guest bytes SHA-256 does not match")
    return UnitObject(
        unit_key=unit_key,
        codegen_abi=codegen_abi,
        guest_off=guest_off,
        guest_size=guest_size,
        guest_bytes_sha256=guest_bytes_sha256,
        object_bytes=object_bytes,
        object_text_size=text_size,
        meta=meta,
    )


def unit_object_to_dict(unit: UnitObject, guest_bits: int = 32) -> dict[str, Any]:
    meta_bytes = encode_meta(unit.meta)
    trailer = hashlib.sha256(unit.object_bytes + meta_bytes).digest()
    pc_map = unit.meta.pc_map
    return {
        "magic": MAGIC.decode("ascii"),
        "schema": SCHEMA,
        "unit_key": {"$bytes": unit.unit_key.hex()},
        "codegen_abi": unit.codegen_abi,
        "guest_off": unit.guest_off,
        "guest_size": unit.guest_size,
        "guest_bytes_sha256": {"$bytes": unit.guest_bytes_sha256.hex()},
        "object_size": len(unit.object_bytes),
        "object_text_size": unit.object_text_size,
        "object_sha256": {
            "$bytes": hashlib.sha256(unit.object_bytes).hexdigest()
        },
        "meta_size": len(meta_bytes),
        "meta": {
            "flags": unit.meta.flags,
            "leaders": list(unit.meta.leaders),
            "pc_map": {
                "magic": PC_MAP_MAGIC,
                "version": PC_MAP_VERSION,
                "flags": pc_map.flags,
                "count": len(pc_map.entries),
                "pc_count": len(pc_map.pc_table),
                "entries": [
                    {
                        "host_start": entry.host_start,
                        "host_end": entry.host_end,
                        "pc_index": entry.pc_index,
                        "flags": entry.flags,
                    }
                    for entry in pc_map.entries
                ],
                "pc_table": list(pc_map.pc_table),
                "size": len(pc_map.encode()),
            },
        },
        "trailer": {"$bytes": trailer.hex()},
        "guest_bits": guest_bits,
    }


def _minimal_aarch64_object() -> bytes:
    text = struct.pack("<II", 0xD65F03C0, 0xD503201F)  # ret; nop
    shstr = b"\0.text\0.shstrtab\0"
    shstr_off = 64 + 3 * 64
    text_off = (shstr_off + len(shstr) + 3) & ~3
    section_headers = [
        b"\0" * 64,
        struct.pack(
            "<IIQQQQIIQQ",
            1,
            SHT_PROGBITS,
            0x6,
            0,
            text_off,
            len(text),
            0,
            0,
            4,
            0,
        ),
        struct.pack(
            "<IIQQQQIIQQ",
            7,
            SHT_STRTAB,
            0,
            0,
            shstr_off,
            len(shstr),
            0,
            0,
            1,
            0,
        ),
    ]
    ident = b"\x7fELF" + bytes([2, 1, 1, 0, 0]) + b"\0" * 7
    header = ident + struct.pack(
        "<HHIQQQIHHHHHH",
        ET_REL,
        EM_AARCH64,
        1,
        0,
        0,
        64,
        0,
        64,
        0,
        0,
        64,
        3,
        2,
    )
    if len(header) != 64:
        raise UnitObjectError("internal minimal ELF header size")
    body = header + b"".join(section_headers) + shstr
    body += b"\0" * (text_off - len(body))
    return body + text


def _minimal_aarch64_object_with_rela(
    *, r_type: int = R_AARCH64_CALL26, r_offset: int = 0
) -> bytes:
    text = struct.pack("<II", 0xD65F03C0, 0xD503201F)  # ret; nop
    shstr = b"\0.text\0.rela.text\0.shstrtab\0"
    shstr_off = 64 + 4 * 64
    text_off = (shstr_off + len(shstr) + 3) & ~3
    rela_off = (text_off + len(text) + 7) & ~7
    rela = struct.pack("<QQq", r_offset, r_type, 0)
    section_headers = [
        b"\0" * 64,
        struct.pack(
            "<IIQQQQIIQQ",
            1,
            SHT_PROGBITS,
            0x6,
            0,
            text_off,
            len(text),
            0,
            0,
            4,
            0,
        ),
        struct.pack(
            "<IIQQQQIIQQ",
            7,
            SHT_RELA,
            0,
            0,
            rela_off,
            len(rela),
            0,
            1,
            8,
            24,
        ),
        struct.pack(
            "<IIQQQQIIQQ",
            18,
            SHT_STRTAB,
            0,
            0,
            shstr_off,
            len(shstr),
            0,
            0,
            1,
            0,
        ),
    ]
    ident = b"\x7fELF" + bytes([2, 1, 1, 0, 0]) + b"\0" * 7
    header = ident + struct.pack(
        "<HHIQQQIHHHHHH",
        ET_REL,
        EM_AARCH64,
        1,
        0,
        0,
        64,
        0,
        64,
        0,
        0,
        64,
        4,
        3,
    )
    if len(header) != 64:
        raise UnitObjectError("internal minimal ELF header size")
    body = header + b"".join(section_headers) + shstr
    body += b"\0" * (text_off - len(body))
    body += text
    body += b"\0" * (rela_off - len(body))
    return body + rela


def _wrap_unit(
    object_bytes: bytes,
    meta_bytes: bytes,
    *,
    unit_key: bytes | None = None,
    codegen_abi: int = CODEGEN_ABI,
    guest_off: int = 0x401000,
    guest_size: int = 0x100,
    guest_bytes_sha256: bytes | None = None,
    schema: int = SCHEMA,
    magic: bytes = MAGIC,
) -> bytes:
    if unit_key is None:
        unit_key = hashlib.sha256(b"unit-object-self-test").digest()
    if guest_bytes_sha256 is None:
        guest_bytes_sha256 = hashlib.sha256(b"\x90" * guest_size).digest()
    header = b"".join([
        magic,
        struct.pack("<I", schema),
        unit_key,
        struct.pack("<I", codegen_abi),
        struct.pack("<Q", guest_off),
        struct.pack("<I", guest_size),
        guest_bytes_sha256,
        struct.pack("<Q", len(object_bytes)),
        struct.pack("<Q", len(meta_bytes)),
    ])
    return header + object_bytes + meta_bytes + hashlib.sha256(
        object_bytes + meta_bytes
    ).digest()


def _check(condition: bool, message: str) -> None:
    if not condition:
        raise UnitObjectError(f"self-test failed: {message}")


def _expect_raises(callable_: Any, label: str) -> None:
    try:
        callable_()
    except (UnitObjectError, ManifestError, CBORError):
        return
    raise UnitObjectError(f"self-test failed: {label} was accepted")


def _sample_unit() -> tuple[UnitObject, bytes, bytes]:
    object_bytes = _minimal_aarch64_object()
    text_size = elf_text_size(object_bytes)
    guest_bytes = bytes(range(256))
    pc_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, text_size, 1, PC_FAULTABLE),),
        pc_table=(0, 0x401000),
    )
    meta = UnitMeta(
        leaders=(0x401000,),
        pc_map=pc_map,
        flags=0,
    )
    unit = UnitObject(
        unit_key=hashlib.sha256(b"unit-object-self-test").digest(),
        codegen_abi=CODEGEN_ABI,
        guest_off=0x401000,
        guest_size=0x100,
        guest_bytes_sha256=hashlib.sha256(guest_bytes).digest(),
        object_bytes=object_bytes,
        object_text_size=text_size,
        meta=meta,
    )
    return unit, guest_bytes, object_bytes


def run_self_test() -> None:
    unit, guest_bytes, object_bytes = _sample_unit()
    encoded = encode_unit_object(unit)
    decoded = decode_unit_object(encoded, guest_bytes=guest_bytes)
    _check(decoded.unit_key == unit.unit_key, "unit_key round-trip")
    _check(decoded.codegen_abi == CODEGEN_ABI, "codegen_abi round-trip")
    _check(decoded.guest_off == 0x401000, "guest_off round-trip")
    _check(decoded.guest_size == 0x100, "guest_size round-trip")
    _check(decoded.meta == unit.meta, "meta round-trip")
    _check(encode_unit_object(decoded) == encoded, "byte round-trip")
    _check(
        decoded.object_text_size == 8,
        "minimal object .text size",
    )
    relocation_object = _minimal_aarch64_object_with_rela()
    _check(
        elf_text_size(relocation_object) == 8,
        "relocatable object .text size",
    )
    _check(
        elf_call_relocations(relocation_object) == (0,),
        "CALL26 relocation offset",
    )
    _expect_raises(
        lambda: elf_call_relocations(
            _minimal_aarch64_object_with_rela(r_type=284)
        ),
        "unsupported relocation type",
    )
    _expect_raises(
        lambda: elf_call_relocations(
            _minimal_aarch64_object_with_rela(r_offset=8)
        ),
        "out-of-range relocation offset",
    )
    _expect_raises(
        lambda: elf_call_relocations(
            _minimal_aarch64_object_with_rela(r_offset=2)
        ),
        "unaligned relocation offset",
    )
    bad_text_flags = bytearray(_minimal_aarch64_object())
    struct.pack_into("<Q", bad_text_flags, 64 + 64 + 8, 0x2)
    _expect_raises(
        lambda: elf_text(bytes(bad_text_flags)),
        "non-executable .text",
    )
    bad_text_align = bytearray(_minimal_aarch64_object())
    struct.pack_into("<Q", bad_text_align, 64 + 64 + 48, 1)
    _expect_raises(
        lambda: elf_text(bytes(bad_text_align)),
        "unaligned .text section",
    )
    print("PASS: CALL26 relocation parser")
    print("PASS: unit object round-trip and canonical encoding")

    meta_bytes = encode_meta(unit.meta)
    _expect_raises(
        lambda: decode_unit_object(b"\0" + encoded[1:]),
        "bad magic",
    )
    _expect_raises(
        lambda: decode_unit_object(
            encoded[:8] + struct.pack("<I", 2) + encoded[12:]
        ),
        "bad schema",
    )
    _expect_raises(
        lambda: decode_unit_object(
            encoded[:44] + struct.pack("<I", 2) + encoded[48:]
        ),
        "bad codegen ABI",
    )
    _expect_raises(
        lambda: decode_unit_object(encoded[:-1] + bytes([encoded[-1] ^ 1])),
        "trailer mismatch",
    )
    _expect_raises(
        lambda: decode_unit_object(encoded + b"\0"),
        "trailing bytes",
    )
    _expect_raises(
        lambda: decode_unit_object(encoded[:100]),
        "truncated header",
    )
    _expect_raises(
        lambda: decode_unit_object(
            encoded,
            guest_bytes=b"\x90" * 0x100,
        ),
        "guest hash mismatch",
    )
    _expect_raises(
        lambda: decode_unit_object(
            encoded,
            guest_bytes=b"\x90" * 0xFF,
        ),
        "guest size mismatch",
    )
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(b"not an elf", meta_bytes)
        ),
        "non-ELF object",
    )
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(object_bytes, b"")
        ),
        "empty meta",
    )
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(b"", meta_bytes)
        ),
        "empty object",
    )
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(object_bytes, meta_bytes + b"\0")
        ),
        "meta trailing bytes",
    )
    extra_meta = encode_canonical({
        "flags": 0,
        "leaders": [0x401000],
        "pc_map": unit.meta.pc_map.encode(),
        "extra": 0,
    })
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(object_bytes, extra_meta)
        ),
        "extra meta key",
    )
    duplicate_meta = (
        b"\xa3"
        b"\x65flags\x00"
        b"\x65flags\x00"
        b"\x66pc_map\x00"
    )
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(object_bytes, duplicate_meta)
        ),
        "duplicate meta key",
    )
    unsorted_meta = encode_canonical({
        "flags": 0,
        "leaders": [0x401010, 0x401000],
        "pc_map": unit.meta.pc_map.encode(),
    })
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(object_bytes, unsorted_meta)
        ),
        "unsorted leaders",
    )
    out_of_range_meta = encode_canonical({
        "flags": 0,
        "leaders": [0x500000],
        "pc_map": unit.meta.pc_map.encode(),
    })
    _expect_raises(
        lambda: decode_unit_object(
            _wrap_unit(object_bytes, out_of_range_meta)
        ),
        "leader outside guest range",
    )

    bad_magic_map = bytearray(unit.meta.pc_map.encode())
    bad_magic_map[0] ^= 1
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": bytes(bad_magic_map),
            }),
        )),
        "pc-map bad magic",
    )
    bad_version_map = bytearray(unit.meta.pc_map.encode())
    struct.pack_into("<H", bad_version_map, 4, 2)
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": bytes(bad_version_map),
            }),
        )),
        "pc-map bad version",
    )
    bad_header_flags = bytearray(unit.meta.pc_map.encode())
    struct.pack_into("<H", bad_header_flags, 6, 2)
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": bytes(bad_header_flags),
            }),
        )),
        "pc-map bad header flags",
    )
    hole_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 4, 1, PC_FAULTABLE),),
        pc_table=(0, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": hole_map.encode(),
            }),
        )),
        "pc-map hole",
    )
    overlap_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(
            PcMapEntry(0, 8, 1, PC_FAULTABLE),
            PcMapEntry(4, 8, 1, PC_FAULTABLE),
        ),
        pc_table=(0, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": overlap_map.encode(),
            }),
        )),
        "pc-map overlap",
    )
    pc_none_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 8, 1, PC_NONE),),
        pc_table=(0, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": pc_none_map.encode(),
            }),
        )),
        "PC_NONE with nonzero pc_index",
    )
    no_pc_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 8, 0, PC_FAULTABLE),),
        pc_table=(0, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": no_pc_map.encode(),
            }),
        )),
        "non-PC_NONE with pc_index 0",
    )
    spill_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 8, 1, PC_SPILL_MAP),),
        pc_table=(0, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": spill_map.encode(),
            }),
        )),
        "PC_SPILL_MAP",
    )
    unknown_flag_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 8, 1, 1 << 10),),
        pc_table=(0, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": unknown_flag_map.encode(),
            }),
        )),
        "unknown pc-map entry flag",
    )
    zero_pc_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 8, 1, PC_FAULTABLE),),
        pc_table=(1, 0x401000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": zero_pc_map.encode(),
            }),
        )),
        "pc_table[0] is not zero",
    )
    outside_pc_map = PcMap(
        flags=PC_MAP_UNIT_RELATIVE,
        entries=(PcMapEntry(0, 8, 1, PC_FAULTABLE),),
        pc_table=(0, 0x500000),
    )
    _expect_raises(
        lambda: decode_unit_object(_wrap_unit(
            object_bytes,
            encode_canonical({
                "flags": 0,
                "leaders": [0x401000],
                "pc_map": outside_pc_map.encode(),
            }),
        )),
        "pc_table outside guest range",
    )
    print("PASS: unit object and pc-map negative cases fail closed")


def _parse_int(value: str, name: str) -> int:
    try:
        return int(value, 0)
    except ValueError as exc:
        raise UnitObjectError(f"{name} is not an integer: {value!r}") from exc


def _parse_hex32(value: str, name: str) -> bytes:
    if not re.fullmatch(r"[0-9a-fA-F]{64}", value):
        raise UnitObjectError(f"{name} must be 64 hex characters")
    return bytes.fromhex(value)


def _parse_leaders(value: str) -> tuple[int, ...]:
    if not value:
        raise UnitObjectError("--leaders must not be empty")
    leaders = tuple(_parse_int(part, "leader") for part in value.split(","))
    if not leaders:
        raise UnitObjectError("--leaders must not be empty")
    if any(a >= b for a, b in zip(leaders, leaders[1:])):
        raise UnitObjectError("--leaders must be strictly increasing")
    return leaders


def _build_from_files(args: argparse.Namespace) -> UnitObject:
    object_bytes = args.object.read_bytes()
    text_size = elf_text_size(object_bytes)
    guest_bytes = args.guest_bytes.read_bytes()
    if len(guest_bytes) != args.guest_size:
        raise UnitObjectError(
            f"guest bytes are {len(guest_bytes)} bytes, "
            f"expected {args.guest_size}"
        )
    pc_map_bytes = args.pc_map.read_bytes()
    pc_map = parse_pc_map(
        pc_map_bytes,
        text_size,
        args.guest_off,
        args.guest_size,
        args.guest_bits,
    )
    leaders = _parse_leaders(args.leaders)
    meta = UnitMeta(leaders=leaders, pc_map=pc_map, flags=args.flags)
    return UnitObject(
        unit_key=_parse_hex32(args.unit_key, "--unit-key"),
        codegen_abi=args.codegen_abi,
        guest_off=args.guest_off,
        guest_size=args.guest_size,
        guest_bytes_sha256=hashlib.sha256(guest_bytes).digest(),
        object_bytes=object_bytes,
        object_text_size=text_size,
        meta=meta,
    )


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--input", type=Path)
    parser.add_argument("--dump", action="store_true")
    parser.add_argument("--verify-guest", type=Path)
    parser.add_argument("--guest-bits", type=int, choices=(32, 64), default=32)
    parser.add_argument("--object", type=Path)
    parser.add_argument("--unit-key")
    parser.add_argument("--codegen-abi", type=int, default=CODEGEN_ABI)
    parser.add_argument("--guest-off", type=str, default="0x0")
    parser.add_argument("--guest-size", type=str, default="0x0")
    parser.add_argument("--guest-bytes", type=Path)
    parser.add_argument("--leaders", default="")
    parser.add_argument("--pc-map", type=Path)
    parser.add_argument("--flags", type=str, default="0")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args(argv)
    if args.verify_guest is not None and args.input is None:
        parser.error("--verify-guest requires --input")

    try:
        if args.self_test:
            run_self_test()
            return 0
        if args.input is not None:
            data = args.input.read_bytes()
            guest_bytes = (
                args.verify_guest.read_bytes()
                if args.verify_guest is not None
                else None
            )
            unit = decode_unit_object(
                data,
                guest_bits=args.guest_bits,
                guest_bytes=guest_bytes,
            )
            if args.dump:
                print(json.dumps(
                    unit_object_to_dict(unit, args.guest_bits),
                    indent=2,
                    sort_keys=True,
                ))
            print(
                f"PASS: {args.input}: {len(data)} bytes, "
                f"object .text {unit.object_text_size} bytes, "
                f"pc-map {len(unit.meta.pc_map.entries)} entries, "
                f"pc-table {len(unit.meta.pc_map.pc_table)}"
            )
            return 0

        if args.object is None:
            parser.error("build mode requires --object")
        if args.unit_key is None:
            parser.error("build mode requires --unit-key")
        if args.guest_bytes is None:
            parser.error("build mode requires --guest-bytes")
        if args.pc_map is None:
            parser.error("build mode requires --pc-map")
        if args.out is None:
            parser.error("build mode requires --out")
        args.guest_off = _parse_int(args.guest_off, "--guest-off")
        args.guest_size = _parse_int(args.guest_size, "--guest-size")
        args.flags = _parse_int(args.flags, "--flags")
        unit = _build_from_files(args)
        encoded = encode_unit_object(unit, args.guest_bits)
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(encoded)
        print(
            f"PASS: wrote {args.out}: {len(encoded)} bytes, "
            f"object .text {unit.object_text_size} bytes, "
            f"pc-map {len(unit.meta.pc_map.entries)} entries, "
            f"pc-table {len(unit.meta.pc_map.pc_table)}"
        )
        return 0
    except (UnitObjectError, ManifestError, CBORError, OSError) as exc:
        print(f"FAIL: {exc}")
        return 1


if __name__ == "__main__":
    sys.exit(main())

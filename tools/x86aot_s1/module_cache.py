#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Publish and validate a development-side AOT module cache directory.

This tool sits after `module_link.py`: it takes a module config, assembles the
manifest and pc-map, and writes the cache layout described in
`docs/x86aot_s1/08-module-link-cache.md` section 6.2:

  <cache>/<module-key>/
    module.so
    manifest.cbor
    pcmap.bin
    units.idx
    build.log
    COMPLETE

The module key is supplied by the config.  This tool does not compute it; the
section 3.3 `field()` list encoding is still a product-emitter gap.

`units.idx` and `COMPLETE` have no normative byte format yet.  This module
defines a deterministic development format for both and validates it on load.
They are development contracts, not the final product cache ABI.

The `entry` command reports host offsets whose pc-map entry names
`guest.entry_off`.  It also selects the development `COMPLETE.entry_unit_key`
when one is present; the product manifest still has no entry-unit key, so
`docs/x86aot_s1/09-entry-contract.md` keeps that product decision open.
The `units` command lists the units that cover a guest offset; unit guest
ranges are end-exclusive and may overlap.  The `pc` command maps a module
`.text`-relative host offset to the guest PC of its pc-map block and to the
unit whose linked code range contains it; unit code ranges must be disjoint
and each unit's non-sentinel pc-map guest PCs must stay in its guest range.
The `guest` command is the diagnostic reverse lookup for block starts.  The
`list` command validates every complete entry directly under a cache root.
`load_cache` keeps the module-relative `.text` bytes, slices one unit's linked
code with `unit_text`, exposes its pc-map entries with `unit_pc_entries`, and
requires `COMPLETE.entry_unit_key` to resolve `guest.entry_off` to exactly one
host offset.

Publication writes a complete temporary directory, fsyncs each file and the
temporary directory, validates it, and only then renames it to
`<cache>/<module-key>`.  On POSIX the cache root directory is fsynced after the
rename.  A reader never sees a directory without `COMPLETE`; a 64-character
entry name must be the manifest's hex module key.
"""

from __future__ import annotations

import argparse
import bisect
import hashlib
import json
import os
import shutil
import struct
import sys
import tempfile
import time
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any, Callable, Sequence

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import module_link
import module_manifest as module_codec
import unit_object as unit_codec

INDEX_MAGIC = b"X86AOTI1"
INDEX_SCHEMA = 1
INDEX_HEADER = struct.Struct("<8sII")
INDEX_ENTRY = struct.Struct("<32sQIQIQII")
COMPLETE_KIND = "x86aot-module-cache-complete"
COMPLETE_SCHEMA = 2
COMPLETE_KEYS = {
    "schema",
    "kind",
    "module_key",
    "entry_unit_key",
    "manifest_sha256",
    "module_sha256",
    "pcmap_sha256",
    "units_idx_sha256",
    "unit_count",
}
MAX_U32 = 0xFFFFFFFF


class ModuleCacheError(ValueError):
    """The cache entry is malformed or does not match its artifacts."""


@dataclass(frozen=True)
class IndexEntry:
    unit_key: bytes
    guest_off: int
    guest_size: int
    code_off: int
    code_len: int
    pcmap_off: int
    pcmap_len: int
    flags: int


@dataclass(frozen=True)
class Complete:
    module_key: bytes
    entry_unit_key: bytes
    manifest_sha256: bytes
    module_sha256: bytes
    pcmap_sha256: bytes
    units_idx_sha256: bytes
    unit_count: int


@dataclass(frozen=True)
class CachedModule:
    directory: Path
    manifest: module_codec.ModuleManifest
    module_bytes: bytes
    text_bytes: bytes
    pcmap_bytes: bytes
    pc_map: unit_codec.PcMap
    text_base: int
    text_size: int
    index: tuple[IndexEntry, ...]
    complete: Complete


@dataclass(frozen=True)
class HostPc:
    guest_pc: int
    host_start: int
    host_end: int
    flags: int
    unit_key: bytes


@dataclass(frozen=True)
class CacheScan:
    root: Path
    caches: tuple[CachedModule, ...]
    skipped: tuple[Path, ...]


def _uint(value: Any, name: str, bits: int = 64) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ModuleCacheError(f"{name} must be an integer")
    if value < 0 or value > (1 << bits) - 1:
        raise ModuleCacheError(f"{name} is out of range for u{bits}: {value}")
    return value


def _hex32(value: Any, name: str) -> bytes:
    if not isinstance(value, str) or len(value) != 64:
        raise ModuleCacheError(f"{name} must be a 64-character hex string")
    try:
        return bytes.fromhex(value)
    except ValueError as exc:
        raise ModuleCacheError(f"{name} is not valid hex") from exc


def _exact_keys(value: Any, keys: set[str], name: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ModuleCacheError(f"{name} must be an object")
    actual = set(value)
    if actual != keys:
        missing = sorted(keys - actual)
        extra = sorted(actual - keys)
        detail = []
        if missing:
            detail.append(f"missing {missing}")
        if extra:
            detail.append(f"extra {extra}")
        raise ModuleCacheError(f"{name} has wrong keys: {', '.join(detail)}")
    return value


def _unique_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ModuleCacheError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def encode_index(units: Sequence[module_codec.Unit]) -> bytes:
    """Encode a sorted unit index for `units.idx`."""
    entries = sorted(units, key=lambda unit: unit.key)
    if len(entries) > MAX_U32:
        raise ModuleCacheError("unit index has too many entries")
    for previous, current in zip(entries, entries[1:]):
        if previous.key >= current.key:
            raise ModuleCacheError("unit index keys are not strictly increasing")
    encoded = bytearray(INDEX_HEADER.pack(INDEX_MAGIC, INDEX_SCHEMA, len(entries)))
    for unit in entries:
        _uint(unit.guest_off, "unit.guest_off")
        _uint(unit.guest_size, "unit.guest_size", 32)
        _uint(unit.code_off, "unit.code_off")
        _uint(unit.code_len, "unit.code_len", 32)
        _uint(unit.pcmap_off, "unit.pcmap_off")
        _uint(unit.pcmap_len, "unit.pcmap_len", 32)
        _uint(unit.flags, "unit.flags", 32)
        if len(unit.key) != 32:
            raise ModuleCacheError("unit key must be 32 bytes")
        encoded += INDEX_ENTRY.pack(
            unit.key,
            unit.guest_off,
            unit.guest_size,
            unit.code_off,
            unit.code_len,
            unit.pcmap_off,
            unit.pcmap_len,
            unit.flags,
        )
    return bytes(encoded)


def decode_index(data: bytes) -> tuple[IndexEntry, ...]:
    """Decode and validate a `units.idx` byte string."""
    if len(data) < INDEX_HEADER.size:
        raise ModuleCacheError("units.idx is shorter than its header")
    magic, schema, count = INDEX_HEADER.unpack_from(data, 0)
    if magic != INDEX_MAGIC:
        raise ModuleCacheError("units.idx has a bad magic")
    if schema != INDEX_SCHEMA:
        raise ModuleCacheError(f"units.idx schema is {schema}, expected 1")
    expected = INDEX_HEADER.size + INDEX_ENTRY.size * count
    if len(data) != expected:
        raise ModuleCacheError(
            f"units.idx is {len(data)} bytes, expected {expected}"
        )
    entries: list[IndexEntry] = []
    previous_key: bytes | None = None
    for index in range(count):
        offset = INDEX_HEADER.size + index * INDEX_ENTRY.size
        fields = INDEX_ENTRY.unpack_from(data, offset)
        entry = IndexEntry(*fields)
        if len(entry.unit_key) != 32:
            raise ModuleCacheError(f"units.idx[{index}] key is not 32 bytes")
        if previous_key is not None and entry.unit_key <= previous_key:
            raise ModuleCacheError(
                "units.idx keys are not strictly increasing"
            )
        if entry.guest_size == 0:
            raise ModuleCacheError(f"units.idx[{index}] guest_size is zero")
        if entry.code_len == 0 or entry.code_len % 4 != 0:
            raise ModuleCacheError(
                f"units.idx[{index}] code_len is not a positive multiple of 4"
            )
        if entry.pcmap_len == 0 or entry.pcmap_len % 16 != 0:
            raise ModuleCacheError(
                f"units.idx[{index}] pcmap_len is not a positive multiple of 16"
            )
        if entry.guest_off + entry.guest_size >= (1 << 64):
            raise ModuleCacheError(f"units.idx[{index}] guest range overflows")
        if entry.code_off + entry.code_len >= (1 << 64):
            raise ModuleCacheError(f"units.idx[{index}] code range overflows")
        if entry.pcmap_off + entry.pcmap_len >= (1 << 64):
            raise ModuleCacheError(f"units.idx[{index}] pcmap range overflows")
        entries.append(entry)
        previous_key = entry.unit_key
    return tuple(entries)


def _index_from_manifest(
    units: Sequence[module_codec.Unit],
) -> tuple[IndexEntry, ...]:
    return tuple(
        IndexEntry(
            unit_key=unit.key,
            guest_off=unit.guest_off,
            guest_size=unit.guest_size,
            code_off=unit.code_off,
            code_len=unit.code_len,
            pcmap_off=unit.pcmap_off,
            pcmap_len=unit.pcmap_len,
            flags=unit.flags,
        )
        for unit in sorted(units, key=lambda unit: unit.key)
    )


def _complete_bytes(complete: Complete) -> bytes:
    value = {
        "schema": COMPLETE_SCHEMA,
        "kind": COMPLETE_KIND,
        "module_key": complete.module_key.hex(),
        "entry_unit_key": complete.entry_unit_key.hex(),
        "manifest_sha256": complete.manifest_sha256.hex(),
        "module_sha256": complete.module_sha256.hex(),
        "pcmap_sha256": complete.pcmap_sha256.hex(),
        "units_idx_sha256": complete.units_idx_sha256.hex(),
        "unit_count": complete.unit_count,
    }
    return (json.dumps(value, indent=2, sort_keys=True) + "\n").encode("utf-8")


def _complete_from_bytes(data: bytes) -> Complete:
    try:
        value = json.loads(
            data.decode("utf-8"), object_pairs_hook=_unique_object
        )
    except ModuleCacheError:
        raise
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ModuleCacheError(f"COMPLETE is not valid JSON: {exc}") from exc
    item = _exact_keys(value, COMPLETE_KEYS, "COMPLETE")
    if _uint(item["schema"], "COMPLETE.schema", 32) != COMPLETE_SCHEMA:
        raise ModuleCacheError("COMPLETE has an unsupported schema")
    if item["kind"] != COMPLETE_KIND:
        raise ModuleCacheError("COMPLETE has an unsupported kind")
    return Complete(
        module_key=_hex32(item["module_key"], "COMPLETE.module_key"),
        entry_unit_key=_hex32(
            item["entry_unit_key"], "COMPLETE.entry_unit_key"
        ),
        manifest_sha256=_hex32(
            item["manifest_sha256"], "COMPLETE.manifest_sha256"
        ),
        module_sha256=_hex32(
            item["module_sha256"], "COMPLETE.module_sha256"
        ),
        pcmap_sha256=_hex32(item["pcmap_sha256"], "COMPLETE.pcmap_sha256"),
        units_idx_sha256=_hex32(
            item["units_idx_sha256"], "COMPLETE.units_idx_sha256"
        ),
        unit_count=_uint(item["unit_count"], "COMPLETE.unit_count", 32),
    )


def _read_file(path: Path, label: str) -> bytes:
    try:
        return path.read_bytes()
    except OSError as exc:
        raise ModuleCacheError(f"cannot read {label} {path}: {exc}") from exc


def _write_file(path: Path, data: bytes) -> None:
    with path.open("wb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())


def _fsync_directory(path: Path) -> None:
    if os.name == "nt":
        return
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _build_log(manifest: module_codec.ModuleManifest,
               module_size: int, pcmap_size: int,
               manifest_size: int, index_size: int) -> bytes:
    lines = [
        f"module_key={manifest.module_key.hex()}",
        f"unit_count={len(manifest.units)}",
        f"module_bytes={module_size}",
        f"pcmap_bytes={pcmap_size}",
        f"manifest_bytes={manifest_size}",
        f"index_bytes={index_size}",
    ]
    return ("\n".join(lines) + "\n").encode("utf-8")


def _verify_unit_code_ranges(
    units: Sequence[module_codec.Unit],
    text_size: int,
) -> None:
    previous_end = 0
    for unit in sorted(units, key=lambda item: item.code_off):
        if unit.guest_size == 0:
            raise ModuleCacheError(
                f"unit {unit.key.hex()} has an empty guest range"
            )
        if unit.code_len == 0:
            raise ModuleCacheError(
                f"unit {unit.key.hex()} has an empty code range"
            )
        if unit.code_off % 4 != 0 or unit.code_len % 4 != 0:
            raise ModuleCacheError(
                f"unit {unit.key.hex()} code range is not 4-byte aligned"
            )
        if unit.code_off + unit.code_len >= (1 << 64):
            raise ModuleCacheError(
                f"unit {unit.key.hex()} code range overflows u64"
            )
        if unit.code_off + unit.code_len > text_size:
            raise ModuleCacheError(
                f"unit {unit.key.hex()} code range is outside module text"
            )
        if unit.code_off < previous_end:
            raise ModuleCacheError("unit code ranges overlap")
        previous_end = unit.code_off + unit.code_len


def _verify_pc_map_units(
    pc_map: unit_codec.PcMap,
    units: Sequence[module_codec.Unit],
) -> None:
    ranges = sorted(
        (unit.code_off, unit.code_off + unit.code_len)
        for unit in units
    )
    starts = [start for start, _ in ranges]
    for entry in pc_map.entries:
        if entry.flags & unit_codec.PC_NONE:
            continue
        index = bisect.bisect_right(starts, entry.host_start) - 1
        if index < 0 or entry.host_end > ranges[index][1]:
            raise ModuleCacheError(
                "pc-map block is outside every unit code range"
            )


def _unit_pc_slice(
    pc_map: unit_codec.PcMap,
    unit: module_codec.Unit,
) -> tuple[unit_codec.PcMapEntry, ...]:
    header = module_link.PC_MAP_HEADER_SIZE
    entry_size = module_link.PC_MAP_ENTRY_SIZE
    if unit.pcmap_off < header:
        raise ModuleCacheError(
            f"unit {unit.key.hex()} pcmap_off is inside the header"
        )
    if (unit.pcmap_off - header) % entry_size != 0:
        raise ModuleCacheError(
            f"unit {unit.key.hex()} pcmap_off is not entry-aligned"
        )
    if unit.pcmap_len % entry_size != 0:
        raise ModuleCacheError(
            f"unit {unit.key.hex()} pcmap_len is not entry-aligned"
        )
    start = (unit.pcmap_off - header) // entry_size
    count = unit.pcmap_len // entry_size
    if count == 0 or start + count > len(pc_map.entries):
        raise ModuleCacheError(
            f"unit {unit.key.hex()} pc-map slice is out of range"
        )
    return pc_map.entries[start:start + count]


def _verify_unit_pcmap_slices(
    pc_map: unit_codec.PcMap,
    units: Sequence[module_codec.Unit],
) -> None:
    for unit in units:
        entries = _unit_pc_slice(pc_map, unit)
        if entries[0].host_start != unit.code_off:
            raise ModuleCacheError(
                f"unit {unit.key.hex()} pc-map slice starts at the wrong host"
            )
        previous = unit.code_off
        for entry in entries:
            if entry.host_start != previous or entry.host_end <= entry.host_start:
                raise ModuleCacheError(
                    f"unit {unit.key.hex()} pc-map slice is not contiguous"
                )
            if not entry.flags & unit_codec.PC_NONE:
                if entry.pc_index >= len(pc_map.pc_table):
                    raise ModuleCacheError(
                        f"unit {unit.key.hex()} pc-map pc_index is out of range"
                    )
                guest_pc = pc_map.pc_table[entry.pc_index]
                if not (
                    unit.guest_off
                    <= guest_pc
                    < unit.guest_off + unit.guest_size
                ):
                    raise ModuleCacheError(
                        f"unit {unit.key.hex()} pc-map guest PC is outside "
                        "its guest range"
                    )
            previous = entry.host_end
        if previous != unit.code_off + unit.code_len:
            raise ModuleCacheError(
                f"unit {unit.key.hex()} pc-map slice has the wrong length"
            )


def load_cache(
    directory: Path,
    *,
    expected_key: bytes | None = None,
) -> CachedModule:
    """Load and fully validate one module cache directory."""
    directory = directory.resolve()
    if not directory.is_dir():
        raise ModuleCacheError(f"cache directory does not exist: {directory}")
    complete_path = directory / "COMPLETE"
    if not complete_path.is_file():
        raise ModuleCacheError(f"cache entry has no COMPLETE marker: {directory}")
    complete = _complete_from_bytes(
        _read_file(complete_path, "COMPLETE")
    )

    manifest_bytes = _read_file(directory / "manifest.cbor", "manifest")
    try:
        manifest = module_codec.manifest_from_cbor(manifest_bytes)
    except (module_codec.ManifestError, module_codec.CBORError) as exc:
        raise ModuleCacheError(f"manifest.cbor is invalid: {exc}") from exc
    if manifest.module_key != complete.module_key:
        raise ModuleCacheError("COMPLETE module_key does not match the manifest")
    if expected_key is not None and manifest.module_key != expected_key:
        raise ModuleCacheError("cache key does not match the requested key")
    name = directory.name
    if len(name) == 64:
        try:
            name_key = bytes.fromhex(name)
        except ValueError as exc:
            raise ModuleCacheError(
                "cache directory name is not a hex module key"
            ) from exc
        if name_key != manifest.module_key:
            raise ModuleCacheError(
                "cache directory name does not match the manifest key"
            )

    if len({unit.key for unit in manifest.units}) != len(manifest.units):
        raise ModuleCacheError("manifest has duplicate unit keys")
    units_by_key = {unit.key: unit for unit in manifest.units}
    entry_unit = units_by_key.get(complete.entry_unit_key)
    if entry_unit is None:
        raise ModuleCacheError("COMPLETE entry_unit_key is not in the manifest")
    if not (
        entry_unit.guest_off
        <= manifest.guest.entry_off
        < entry_unit.guest_off + entry_unit.guest_size
    ):
        raise ModuleCacheError(
            "guest.entry_off is outside the entry unit guest range"
        )

    module_bytes = _read_file(directory / "module.so", "module")
    pcmap_bytes = _read_file(directory / "pcmap.bin", "pc-map")
    index_bytes = _read_file(directory / "units.idx", "unit index")

    if hashlib.sha256(manifest_bytes).digest() != complete.manifest_sha256:
        raise ModuleCacheError("COMPLETE manifest_sha256 does not match")
    if hashlib.sha256(module_bytes).digest() != complete.module_sha256:
        raise ModuleCacheError("COMPLETE module_sha256 does not match")
    if hashlib.sha256(pcmap_bytes).digest() != complete.pcmap_sha256:
        raise ModuleCacheError("COMPLETE pcmap_sha256 does not match")
    if hashlib.sha256(index_bytes).digest() != complete.units_idx_sha256:
        raise ModuleCacheError("COMPLETE units_idx_sha256 does not match")
    try:
        module_codec.verify_artifact_hashes(
            manifest,
            module=directory / "module.so",
            pcmap=directory / "pcmap.bin",
        )
    except module_codec.ManifestError as exc:
        raise ModuleCacheError(f"artifact hash mismatch: {exc}") from exc

    index = decode_index(index_bytes)
    expected_index = _index_from_manifest(manifest.units)
    if index != expected_index:
        raise ModuleCacheError("units.idx does not match the manifest units")
    if len(index) != complete.unit_count:
        raise ModuleCacheError("COMPLETE unit_count does not match units.idx")

    if module_bytes.startswith(b"\x7fELF"):
        try:
            module_text = module_link.parse_module_elf(module_bytes)
        except module_link.ModuleLinkError as exc:
            raise ModuleCacheError(f"module.so is not a valid module ELF: {exc}") from exc
        text_bytes = module_text.text
        text_base = module_text.text_addr
        text_size = len(text_bytes)
    else:
        text_bytes = module_bytes
        text_base = 0
        text_size = len(text_bytes)
    if text_size == 0 or text_size % 4 != 0:
        raise ModuleCacheError(
            "linked module text is not a positive multiple of 4"
        )
    if text_base + text_size >= (1 << 64):
        raise ModuleCacheError("module text range overflows u64")

    try:
        pc_map = unit_codec.parse_pc_map_blob(pcmap_bytes, text_size)
        ranges = [
            (unit.guest_off, unit.guest_off + unit.guest_size)
            for unit in manifest.units
        ]
        unit_codec.validate_pc_map_ranges(pc_map, ranges, guest_bits=64)
    except unit_codec.UnitObjectError as exc:
        raise ModuleCacheError(f"pcmap.bin is invalid: {exc}") from exc
    _verify_unit_code_ranges(manifest.units, text_size)
    _verify_unit_pcmap_slices(pc_map, manifest.units)
    _verify_pc_map_units(pc_map, manifest.units)

    cached = CachedModule(
        directory=directory,
        manifest=manifest,
        module_bytes=module_bytes,
        text_bytes=text_bytes,
        pcmap_bytes=pcmap_bytes,
        pc_map=pc_map,
        text_base=text_base,
        text_size=text_size,
        index=index,
        complete=complete,
    )
    # Defined below; cache loading is never called during module import.
    _single_entry(cached)
    return cached


def scan_cache_root(cache_root: Path) -> CacheScan:
    """Validate every complete cache entry directly under a cache root.

    Directories without `COMPLETE` are reported as skipped, not loaded: they
    may be temporary publications or unrelated directories.  A directory with
    `COMPLETE` must load completely or the scan fails.  Two entries with the
    same module key are rejected.
    """
    root = cache_root.resolve()
    if not root.is_dir():
        raise ModuleCacheError(f"cache root does not exist: {root}")
    caches: list[CachedModule] = []
    skipped: list[Path] = []
    seen: dict[bytes, Path] = {}
    for child in sorted(root.iterdir(), key=lambda item: item.name):
        if not child.is_dir():
            continue
        if not (child / "COMPLETE").is_file():
            skipped.append(child)
            continue
        cached = load_cache(child)
        if cached.complete.module_key in seen:
            raise ModuleCacheError(
                "duplicate module key in cache root: "
                f"{seen[cached.complete.module_key]} and {child}"
            )
        seen[cached.complete.module_key] = child
        caches.append(cached)
    return CacheScan(
        root=root,
        caches=tuple(caches),
        skipped=tuple(skipped),
    )


def entry_candidates(
    cached: CachedModule,
    guest_entry_off: int | None = None,
    *,
    unit_key: bytes | None = None,
) -> tuple[int, ...]:
    """Return host `.text` offsets that map to the module-relative guest entry.

    This is a diagnostic, not the product entry contract.  The module manifest
    has no entry-unit key; `COMPLETE` carries a development-side
    `entry_unit_key` so the cache tool can select one unit when guest ranges
    overlap.  Passing `unit_key` restricts the candidates to that unit.
    """
    target = (
        cached.manifest.guest.entry_off
        if guest_entry_off is None
        else guest_entry_off
    )
    if target < 0 or target >= (1 << 64):
        raise ModuleCacheError("guest entry offset is out of range")
    code_start: int | None = None
    code_end: int | None = None
    if unit_key is not None:
        unit = next(
            (item for item in cached.manifest.units if item.key == unit_key),
            None,
        )
        if unit is None:
            raise ModuleCacheError("entry unit key is not in the manifest")
        code_start = unit.code_off
        code_end = unit.code_off + unit.code_len
    candidates: list[int] = []
    for entry in cached.pc_map.entries:
        if entry.flags & unit_codec.PC_NONE:
            continue
        if entry.pc_index >= len(cached.pc_map.pc_table):
            raise ModuleCacheError("pc-map pc_index is out of range")
        if cached.pc_map.pc_table[entry.pc_index] != target:
            continue
        if (
            code_start is not None
            and not (code_start <= entry.host_start < code_end)
        ):
            continue
        candidates.append(entry.host_start)
    return tuple(sorted(set(candidates)))


def unit_by_key(cached: CachedModule, unit_key: bytes) -> module_codec.Unit:
    """Return one manifest unit by key or fail closed."""
    for unit in cached.manifest.units:
        if unit.key == unit_key:
            return unit
    raise ModuleCacheError("unit key is not in the manifest")


def unit_text(cached: CachedModule, unit_key: bytes) -> bytes:
    """Return the module-relative `.text` slice for one unit."""
    unit = unit_by_key(cached, unit_key)
    if unit.code_off + unit.code_len > len(cached.text_bytes):
        raise ModuleCacheError("unit code range is outside module text")
    return cached.text_bytes[unit.code_off:unit.code_off + unit.code_len]


def unit_pc_entries(
    cached: CachedModule,
    unit_key: bytes,
) -> tuple[unit_codec.PcMapEntry, ...]:
    """Return the validated pc-map entries for one unit's code range."""
    unit = unit_by_key(cached, unit_key)
    entries = _unit_pc_slice(cached.pc_map, unit)
    if (
        entries[0].host_start != unit.code_off
        or entries[-1].host_end != unit.code_off + unit.code_len
    ):
        raise ModuleCacheError(
            "unit pc-map slice does not cover its code range"
        )
    return entries


def unit_for_host(
    cached: CachedModule,
    host_offset: int,
) -> IndexEntry | None:
    """Return the unit whose linked code range contains a host offset."""
    if not 0 <= host_offset < (1 << 64):
        raise ModuleCacheError("host offset is out of range")
    matches = [
        entry
        for entry in cached.index
        if entry.code_off
        <= host_offset
        < entry.code_off + entry.code_len
    ]
    if len(matches) > 1:
        raise ModuleCacheError("unit code ranges overlap")
    return matches[0] if matches else None


def lookup_host_pc(
    cached: CachedModule,
    host_offset: int,
) -> HostPc | None:
    """Map a module `.text`-relative host offset to its pc-map block.

    The pc-map is host-to-guest: the result is the guest PC of the containing
    block, not an offset inside a translated block.  A host offset in a gap or
    in a `PC_NONE` entry has no guest mapping.
    """
    if not 0 <= host_offset < (1 << 64):
        raise ModuleCacheError("host offset is out of range")
    entries = cached.pc_map.entries
    if not entries:
        return None
    starts = [entry.host_start for entry in entries]
    index = bisect.bisect_right(starts, host_offset) - 1
    if index < 0:
        return None
    entry = entries[index]
    if not (entry.host_start <= host_offset < entry.host_end):
        return None
    if entry.flags & unit_codec.PC_NONE:
        return None
    if entry.pc_index >= len(cached.pc_map.pc_table):
        raise ModuleCacheError("pc-map pc_index is out of range")
    unit = unit_for_host(cached, entry.host_start)
    if unit is None:
        raise ModuleCacheError(
            "pc-map block is outside every unit code range"
        )
    return HostPc(
        guest_pc=cached.pc_map.pc_table[entry.pc_index],
        host_start=entry.host_start,
        host_end=entry.host_end,
        flags=entry.flags,
        unit_key=unit.unit_key,
    )


def lookup_host_va(
    cached: CachedModule,
    host_va: int,
) -> HostPc | None:
    """Map a module `.text` virtual address to its pc-map block."""
    if not 0 <= host_va < (1 << 64):
        raise ModuleCacheError("host VA is out of range")
    if not (
        cached.text_base
        <= host_va
        < cached.text_base + cached.text_size
    ):
        return None
    return lookup_host_pc(cached, host_va - cached.text_base)


def lookup_guest_pc(
    cached: CachedModule,
    guest_pc: int,
    *,
    unit_key: bytes | None = None,
) -> tuple[HostPc, ...]:
    """Return host blocks whose pc-map guest PC equals `guest_pc`.

    This is a diagnostic reverse lookup of block starts, not a product
    dispatcher.  Overlapping guest ranges can return several blocks; the
    caller must choose a unit, for example with the entry unit key.
    """
    if not 0 <= guest_pc < (1 << 64):
        raise ModuleCacheError("guest PC is out of range")
    if unit_key is not None:
        unit_by_key(cached, unit_key)
    hits: list[HostPc] = []
    for entry in cached.pc_map.entries:
        if entry.flags & unit_codec.PC_NONE:
            continue
        if entry.pc_index >= len(cached.pc_map.pc_table):
            raise ModuleCacheError("pc-map pc_index is out of range")
        if cached.pc_map.pc_table[entry.pc_index] != guest_pc:
            continue
        unit = unit_for_host(cached, entry.host_start)
        if unit is None:
            raise ModuleCacheError(
                "pc-map block is outside every unit code range"
            )
        if unit_key is not None and unit.unit_key != unit_key:
            continue
        hits.append(
            HostPc(
                guest_pc=guest_pc,
                host_start=entry.host_start,
                host_end=entry.host_end,
                flags=entry.flags,
                unit_key=unit.unit_key,
            )
        )
    return tuple(sorted(hits, key=lambda hit: hit.host_start))


def _single_entry(cached: CachedModule) -> int:
    selected = entry_candidates(
        cached, unit_key=cached.complete.entry_unit_key
    )
    if len(selected) != 1:
        raise ModuleCacheError(
            f"entry unit resolves to {len(selected)} host offsets"
        )
    return selected[0]


def select_units(
    cached: CachedModule,
    guest_offset: int | None = None,
    *,
    unit_key: bytes | None = None,
) -> tuple[module_codec.Unit, ...]:
    """Select units by key and/or guest range.

    Guest ranges are end-exclusive.  Overlapping ranges return every matching
    unit; the caller chooses one, for example with the entry unit key.
    """
    if guest_offset is not None and not 0 <= guest_offset < (1 << 64):
        raise ModuleCacheError("guest offset is out of range")
    units: tuple[module_codec.Unit, ...] = cached.manifest.units
    if unit_key is not None:
        units = (unit_by_key(cached, unit_key),)
    if guest_offset is not None:
        units = tuple(
            unit
            for unit in units
            if unit.guest_size > 0
            and unit.guest_off
            <= guest_offset
            < unit.guest_off + unit.guest_size
        )
    return units


def publish(config_path: Path, cache_root: Path) -> CachedModule:
    """Assemble, validate and atomically publish one module cache entry."""
    assembled = module_link.assemble_module(config_path)
    manifest = assembled.manifest
    entry_unit = assembled.entry_unit
    key = manifest.module_key
    key_hex = key.hex()
    module_bytes = _read_file(assembled.config.module, "module")
    pcmap_bytes = assembled.pcmap_bytes
    manifest_bytes = assembled.manifest_bytes
    index_bytes = encode_index(manifest.units)
    complete = Complete(
        module_key=key,
        entry_unit_key=entry_unit.unit.unit_key,
        manifest_sha256=hashlib.sha256(manifest_bytes).digest(),
        module_sha256=hashlib.sha256(module_bytes).digest(),
        pcmap_sha256=hashlib.sha256(pcmap_bytes).digest(),
        units_idx_sha256=hashlib.sha256(index_bytes).digest(),
        unit_count=len(manifest.units),
    )

    cache_root.mkdir(parents=True, exist_ok=True)
    final = cache_root / key_hex
    if final.exists():
        raise ModuleCacheError(f"cache entry already exists: {final}")
    tmp_root = cache_root / "tmp"
    tmp_root.mkdir(exist_ok=True)
    temporary = tmp_root / f"{key_hex}.{os.getpid()}.{time.time_ns()}.tmp"
    temporary.mkdir()
    try:
        _write_file(temporary / "module.so", module_bytes)
        _write_file(temporary / "pcmap.bin", pcmap_bytes)
        _write_file(temporary / "manifest.cbor", manifest_bytes)
        _write_file(temporary / "units.idx", index_bytes)
        _write_file(
            temporary / "build.log",
            _build_log(
                manifest,
                len(module_bytes),
                len(pcmap_bytes),
                len(manifest_bytes),
                len(index_bytes),
            ),
        )
        _write_file(temporary / "COMPLETE", _complete_bytes(complete))
        _fsync_directory(temporary)
        loaded = load_cache(temporary, expected_key=key)
        temporary.replace(final)
        _fsync_directory(cache_root)
        try:
            tmp_root.rmdir()
        except OSError:
            pass
        return replace(loaded, directory=final)
    except Exception:
        shutil.rmtree(temporary, ignore_errors=True)
        try:
            tmp_root.rmdir()
        except OSError:
            pass
        raise


def _check(condition: bool, message: str) -> None:
    if not condition:
        raise ModuleCacheError(f"self-test failed: {message}")


def _expect_raises(callable_: Callable[[], Any], label: str) -> None:
    try:
        callable_()
    except (ModuleCacheError, module_link.ModuleLinkError,
            module_codec.ManifestError, unit_codec.UnitObjectError):
        return
    raise ModuleCacheError(f"self-test failed: {label} was accepted")


def run_self_test() -> None:
    with tempfile.TemporaryDirectory(prefix="x86aot-cache-") as raw:
        root = Path(raw)
        work = root / "work"
        work.mkdir()
        config_path = module_link._sample_config(work)
        cache_root = root / "cache"
        cached = publish(config_path, cache_root)
        _check(
            cached.directory.name == cached.manifest.module_key.hex(),
            "cache directory name",
        )
        _check(len(cached.index) == 2, "cache unit index count")
        _check(
            cached.complete.unit_count == len(cached.manifest.units),
            "cache COMPLETE unit count",
        )
        loaded = load_cache(cached.directory)
        _check(loaded.manifest == cached.manifest, "cache manifest round-trip")
        _check(loaded.index == cached.index, "cache index round-trip")
        _check(
            loaded.module_bytes == cached.module_bytes,
            "cache module round-trip",
        )
        _check(
            loaded.text_bytes == loaded.module_bytes,
            "cache synthetic text round-trip",
        )
        _check(
            loaded.pcmap_bytes == cached.pcmap_bytes,
            "cache pc-map round-trip",
        )
        _check(
            entry_candidates(cached) == (0,),
            "cache entry candidate",
        )
        _check(
            entry_candidates(
                cached, unit_key=cached.complete.entry_unit_key
            )
            == (0,),
            "cache entry unit candidate",
        )
        ambiguous = replace(
            cached,
            pc_map=unit_codec.PcMap(
                flags=unit_codec.PC_MAP_UNIT_RELATIVE,
                entries=(
                    unit_codec.PcMapEntry(
                        0, 8, 1, unit_codec.PC_FAULTABLE
                    ),
                    unit_codec.PcMapEntry(
                        8, 16, 2, unit_codec.PC_FAULTABLE
                    ),
                ),
                pc_table=(0, 0x401000, 0x401000),
            ),
        )
        _check(
            entry_candidates(ambiguous, 0x401000) == (0, 8),
            "ambiguous entry candidates",
        )
        _check(
            entry_candidates(
                ambiguous,
                0x401000,
                unit_key=cached.complete.entry_unit_key,
            )
            == (0,),
            "entry unit disambiguation",
        )
        first_ambiguous = lookup_host_pc(ambiguous, 0)
        second_ambiguous = lookup_host_pc(ambiguous, 8)
        _check(
            first_ambiguous is not None and second_ambiguous is not None,
            "ambiguous host blocks",
        )
        _check(
            lookup_guest_pc(ambiguous, 0x401000)
            == (first_ambiguous, second_ambiguous),
            "guest pc reverse lookup",
        )
        _check(
            lookup_guest_pc(
                ambiguous,
                0x401000,
                unit_key=cached.complete.entry_unit_key,
            )
            == (first_ambiguous,),
            "guest pc reverse unit filter",
        )
        _check(
            lookup_guest_pc(ambiguous, 0x401100) == (),
            "guest pc reverse miss",
        )
        _check(
            lookup_guest_pc(cached, 0x401000)
            == (lookup_host_pc(cached, 0),),
            "guest pc reverse single block",
        )
        _expect_raises(
            lambda: lookup_guest_pc(
                ambiguous, 0x401000, unit_key=b"\x00" * 32
            ),
            "unknown reverse unit key",
        )
        _check(_single_entry(cached) == 0, "cache single entry")
        first_unit = next(
            unit
            for unit in cached.manifest.units
            if unit.key == cached.complete.entry_unit_key
        )
        second_unit = next(
            unit
            for unit in cached.manifest.units
            if unit.key != cached.complete.entry_unit_key
        )
        overlap_second = replace(second_unit, guest_off=first_unit.guest_off)
        overlap = replace(
            ambiguous,
            manifest=replace(
                ambiguous.manifest,
                units=(first_unit, overlap_second),
            ),
        )
        _check(
            select_units(overlap, first_unit.guest_off)
            == (first_unit, overlap_second),
            "overlapping unit guest lookup",
        )
        _check(
            entry_candidates(overlap) == (0, 8),
            "overlapping entry candidates",
        )
        _check(
            entry_candidates(overlap, unit_key=overlap_second.key) == (8,),
            "overlapping entry unit selection",
        )
        _check(_single_entry(overlap) == 0, "overlapping single entry")
        _check(
            unit_by_key(cached, first_unit.key) == first_unit,
            "unit lookup by key",
        )
        entry_text = unit_text(cached, first_unit.key)
        _check(
            entry_text
            == cached.text_bytes[
                first_unit.code_off:first_unit.code_off + first_unit.code_len
            ]
            and len(entry_text) == first_unit.code_len,
            "unit text slice",
        )
        _expect_raises(
            lambda: unit_text(cached, b"\x00" * 32),
            "unknown unit text key",
        )
        _check(
            unit_pc_entries(cached, first_unit.key)
            == (cached.pc_map.entries[0],),
            "unit pc-map first slice",
        )
        _check(
            unit_pc_entries(cached, second_unit.key)
            == (cached.pc_map.entries[1],),
            "unit pc-map second slice",
        )
        _expect_raises(
            lambda: unit_pc_entries(cached, b"\x00" * 32),
            "unknown unit pc-map key",
        )
        _check(
            select_units(cached, 0x401000) == (first_unit,),
            "unit guest lookup",
        )
        _check(
            select_units(cached, 0x402000) == (second_unit,),
            "second unit guest lookup",
        )
        _check(
            select_units(cached, 0x401100) == (),
            "end-exclusive unit guest lookup",
        )
        _check(
            select_units(cached, unit_key=first_unit.key) == (first_unit,),
            "unit key lookup",
        )
        _check(
            select_units(
                cached, 0x401000, unit_key=second_unit.key
            )
            == (),
            "unit key and guest filter",
        )
        first_hit = lookup_host_pc(cached, first_unit.code_off)
        _check(
            first_hit is not None
            and first_hit.guest_pc == first_unit.guest_off
            and first_hit.host_start == first_unit.code_off
            and first_hit.host_end
            == first_unit.code_off + first_unit.code_len
            and first_hit.unit_key == first_unit.key,
            "host pc first unit",
        )
        _check(
            lookup_host_pc(cached, first_unit.code_off + 1)
            == first_hit,
            "host pc inside first unit",
        )
        _check(
            cached.text_base == 0 and cached.text_size == 16,
            "synthetic module text range",
        )
        _check(
            lookup_host_va(cached, first_unit.code_off) == first_hit,
            "host va at synthetic base",
        )
        base_cached = replace(cached, text_base=0x2000)
        _check(
            lookup_host_va(base_cached, 0x2000) == first_hit,
            "host va at nonzero base",
        )
        _check(
            lookup_host_va(base_cached, 0x2008)
            == lookup_host_pc(cached, 8),
            "host va inside nonzero base",
        )
        _check(
            lookup_host_va(base_cached, 0x2010) is None,
            "host va after nonzero base text",
        )
        _check(
            lookup_host_va(base_cached, 0x1000) is None,
            "host va before nonzero base text",
        )
        _expect_raises(
            lambda: lookup_host_va(cached, -1),
            "negative host va",
        )
        second_hit = lookup_host_pc(cached, second_unit.code_off)
        _check(
            second_hit is not None
            and second_hit.guest_pc == second_unit.guest_off
            and second_hit.unit_key == second_unit.key,
            "host pc second unit",
        )
        _check(
            unit_for_host(cached, first_unit.code_off)
            == next(
                entry
                for entry in cached.index
                if entry.unit_key == first_unit.key
            ),
            "unit lookup first host",
        )
        _check(
            unit_for_host(
                cached, second_unit.code_off + second_unit.code_len
            )
            is None,
            "unit lookup after linked text",
        )
        first_index = next(
            entry
            for entry in cached.index
            if entry.unit_key == first_unit.key
        )
        second_index = next(
            entry
            for entry in cached.index
            if entry.unit_key == second_unit.key
        )
        overlapping = replace(
            cached,
            index=(
                first_index,
                replace(second_index, code_off=first_index.code_off),
            ),
        )
        _expect_raises(
            lambda: unit_for_host(overlapping, first_index.code_off),
            "overlapping unit code ranges",
        )
        _check(
            lookup_host_pc(
                cached, second_unit.code_off + second_unit.code_len
            )
            is None,
            "host pc after linked text",
        )
        pc_none = replace(
            cached,
            pc_map=unit_codec.PcMap(
                flags=unit_codec.PC_MAP_UNIT_RELATIVE,
                entries=(
                    unit_codec.PcMapEntry(
                        0, 8, 0, unit_codec.PC_NONE
                    ),
                ),
                pc_table=(0,),
            ),
        )
        _check(
            lookup_host_pc(pc_none, 0) is None,
            "PC_NONE has no guest mapping",
        )
        wrong_guest = replace(
            cached.pc_map,
            entries=tuple(
                replace(entry, pc_index=2)
                if entry.pc_index == 1
                else entry
                for entry in cached.pc_map.entries
            ),
        )
        _expect_raises(
            lambda: _verify_unit_pcmap_slices(
                wrong_guest, cached.manifest.units
            ),
            "unit pc-map guest outside unit range",
        )
        outside_pc_map = unit_codec.PcMap(
            flags=unit_codec.PC_MAP_UNIT_RELATIVE,
            entries=(
                unit_codec.PcMapEntry(
                    16, 24, 1, unit_codec.PC_FAULTABLE
                ),
            ),
            pc_table=(0, 0x401000),
        )
        _expect_raises(
            lambda: _verify_pc_map_units(
                outside_pc_map, cached.manifest.units
            ),
            "pc-map block outside unit code ranges",
        )
        unaligned_unit = replace(first_unit, code_off=1)
        _expect_raises(
            lambda: _verify_unit_code_ranges((unaligned_unit,), 16),
            "unaligned unit code range",
        )
        outside_unit = replace(
            first_unit, code_off=16, code_len=4
        )
        _expect_raises(
            lambda: _verify_unit_code_ranges((outside_unit,), 16),
            "unit code range outside module text",
        )
        _expect_raises(
            lambda: lookup_host_pc(cached, -1),
            "negative host offset",
        )
        same_unit_ambiguous = replace(
            cached,
            pc_map=unit_codec.PcMap(
                flags=unit_codec.PC_MAP_UNIT_RELATIVE,
                entries=(
                    unit_codec.PcMapEntry(
                        0, 4, 1, unit_codec.PC_FAULTABLE
                    ),
                    unit_codec.PcMapEntry(
                        4, 8, 1, unit_codec.PC_FAULTABLE
                    ),
                ),
                pc_table=(0, 0x401000),
            ),
        )
        _expect_raises(
            lambda: _single_entry(same_unit_ambiguous),
            "ambiguous entry in one unit",
        )
        print("PASS: module cache publish and load")

        config_raw = json.loads(config_path.read_text(encoding="utf-8"))
        report_path = work / config_raw["link_report"]
        report_raw = json.loads(report_path.read_text(encoding="utf-8"))
        module_bytes = (work / config_raw["module"]).read_bytes()
        base_module = module_link._minimal_aarch64_module(
            module_bytes, text_addr=0x2000, entry=0x2000
        )
        (work / "module_base.so").write_bytes(base_module)
        report_raw["text_base"] = 0x2000
        report_raw["entry"] = 0x2000
        for unit in report_raw["units"]:
            unit["entry_va"] = 0x2000 + unit["entry_off"]
        (work / "report_base.json").write_text(
            json.dumps(report_raw, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        config_raw["module"] = "module_base.so"
        config_raw["link_report"] = "report_base.json"
        config_raw["pcmap_out"] = "pcmap_base.bin"
        config_raw["manifest_out"] = "manifest_base.cbor"
        base_config = work / "config_base.json"
        base_config.write_text(
            json.dumps(config_raw, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        base_cached = publish(base_config, cache_root / "base_cache")
        _check(
            base_cached.text_base == 0x2000
            and base_cached.text_size == 16,
            "cache module text base",
        )
        _check(
            base_cached.text_bytes
            == module_link.parse_module_elf(base_module).text,
            "cache module text bytes",
        )
        _check(
            lookup_host_va(base_cached, 0x2000)
            == lookup_host_pc(base_cached, 0),
            "host va first block at nonzero base",
        )
        _check(
            lookup_host_va(base_cached, 0x2008)
            == lookup_host_pc(base_cached, 8),
            "host va second block at nonzero base",
        )
        _check(
            lookup_host_va(base_cached, 0x1000) is None
            and lookup_host_va(base_cached, 0x2010) is None,
            "host va outside nonzero base text",
        )
        print("PASS: module cache nonzero text base")

        scan = scan_cache_root(cache_root)
        _check(scan.caches == (cached,), "cache root listing")
        _check(
            scan.skipped == ((cache_root / "base_cache").resolve(),),
            "cache root skips nested directory",
        )
        base_scan = scan_cache_root(cache_root / "base_cache")
        _check(
            base_scan.caches == (base_cached,),
            "base cache root listing",
        )
        duplicate = cache_root / "duplicate"
        shutil.copytree(cached.directory, duplicate)
        _expect_raises(
            lambda: scan_cache_root(cache_root),
            "duplicate cache key",
        )
        shutil.rmtree(duplicate)
        _expect_raises(
            lambda: scan_cache_root(root / "missing"),
            "missing cache root",
        )
        print("PASS: module cache root listing")

        def copy_cache(name: str) -> Path:
            target = root / name
            shutil.copytree(cached.directory, target)
            return target

        missing = copy_cache("missing_complete")
        (missing / "COMPLETE").unlink()
        _expect_raises(
            lambda: load_cache(missing),
            "missing COMPLETE",
        )

        bad_manifest = copy_cache("bad_manifest")
        complete_data = json.loads(
            (bad_manifest / "COMPLETE").read_text(encoding="utf-8")
        )
        complete_data["manifest_sha256"] = "00" * 32
        (bad_manifest / "COMPLETE").write_text(
            json.dumps(complete_data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: load_cache(bad_manifest),
            "manifest hash mismatch",
        )

        bad_module = copy_cache("bad_module")
        module_data = bytearray((bad_module / "module.so").read_bytes())
        module_data[0] ^= 0x01
        (bad_module / "module.so").write_bytes(bytes(module_data))
        _expect_raises(
            lambda: load_cache(bad_module),
            "module hash mismatch",
        )

        bad_pcmap = copy_cache("bad_pcmap")
        pcmap_data = bytearray((bad_pcmap / "pcmap.bin").read_bytes())
        pcmap_data[0] ^= 0x01
        (bad_pcmap / "pcmap.bin").write_bytes(bytes(pcmap_data))
        _expect_raises(
            lambda: load_cache(bad_pcmap),
            "pc-map hash mismatch",
        )

        bad_index = copy_cache("bad_index")
        index_data = bytearray((bad_index / "units.idx").read_bytes())
        index_data[-1] ^= 0x01
        (bad_index / "units.idx").write_bytes(bytes(index_data))
        complete_data = json.loads(
            (bad_index / "COMPLETE").read_text(encoding="utf-8")
        )
        complete_data["units_idx_sha256"] = hashlib.sha256(
            bytes(index_data)
        ).hexdigest()
        (bad_index / "COMPLETE").write_text(
            json.dumps(complete_data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: load_cache(bad_index),
            "units.idx mismatch",
        )

        _expect_raises(
            lambda: load_cache(cached.directory, expected_key=b"\x00" * 32),
            "wrong cache key",
        )

        bad_count = copy_cache("bad_count")
        complete_data = json.loads(
            (bad_count / "COMPLETE").read_text(encoding="utf-8")
        )
        complete_data["unit_count"] = 1
        (bad_count / "COMPLETE").write_text(
            json.dumps(complete_data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: load_cache(bad_count),
            "COMPLETE unit count mismatch",
        )

        bad_entry_unit = copy_cache("bad_entry_unit")
        complete_data = json.loads(
            (bad_entry_unit / "COMPLETE").read_text(encoding="utf-8")
        )
        complete_data["entry_unit_key"] = "00" * 32
        (bad_entry_unit / "COMPLETE").write_text(
            json.dumps(complete_data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: load_cache(bad_entry_unit),
            "entry unit key mismatch",
        )

        bad_entry_range = copy_cache("bad_entry_range")
        other_unit_key = next(
            unit.key
            for unit in cached.manifest.units
            if unit.key != cached.complete.entry_unit_key
        )
        complete_data = json.loads(
            (bad_entry_range / "COMPLETE").read_text(encoding="utf-8")
        )
        complete_data["entry_unit_key"] = other_unit_key.hex()
        (bad_entry_range / "COMPLETE").write_text(
            json.dumps(complete_data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: load_cache(bad_entry_range),
            "entry unit guest range mismatch",
        )

        no_entry = copy_cache("no_entry_mapping")
        no_entry_unit = next(
            unit
            for unit in cached.manifest.units
            if unit.key == cached.complete.entry_unit_key
        )
        unmapped_entry = no_entry_unit.guest_off + 1
        if unmapped_entry in cached.pc_map.pc_table:
            unmapped_entry = next(
                value
                for value in range(
                    no_entry_unit.guest_off,
                    no_entry_unit.guest_off + no_entry_unit.guest_size,
                )
                if value not in cached.pc_map.pc_table
            )
        changed_manifest = replace(
            cached.manifest,
            guest=replace(
                cached.manifest.guest, entry_off=unmapped_entry
            ),
        )
        changed_manifest_bytes = module_codec.manifest_to_cbor(
            changed_manifest
        )
        (no_entry / "manifest.cbor").write_bytes(changed_manifest_bytes)
        complete_data = json.loads(
            (no_entry / "COMPLETE").read_text(encoding="utf-8")
        )
        complete_data["manifest_sha256"] = hashlib.sha256(
            changed_manifest_bytes
        ).hexdigest()
        (no_entry / "COMPLETE").write_text(
            json.dumps(complete_data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        _expect_raises(
            lambda: load_cache(no_entry),
            "entry has no host mapping",
        )

        non_hex_name = copy_cache("z" * 64)
        _expect_raises(
            lambda: load_cache(non_hex_name),
            "non-hex cache directory name",
        )
        mismatched_name = copy_cache("0" * 64)
        _expect_raises(
            lambda: load_cache(mismatched_name),
            "mismatched cache directory name",
        )

        _expect_raises(
            lambda: publish(config_path, cache_root),
            "duplicate publish",
        )
        _expect_raises(
            lambda: decode_index(b"short"),
            "short units.idx",
        )
        _expect_raises(
            lambda: decode_index(
                encode_index(cached.manifest.units) + b"\x00"
            ),
            "trailing units.idx",
        )
        print("PASS: module cache negative cases fail closed")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Publish or validate a development AOT module cache entry"
    )
    sub = parser.add_subparsers(dest="command", required=True)
    publish_parser = sub.add_parser("publish")
    publish_parser.add_argument("--config", type=Path, required=True)
    publish_parser.add_argument("--cache", type=Path, required=True)
    check_parser = sub.add_parser("check")
    check_parser.add_argument("--cache", type=Path, required=True)
    check_parser.add_argument("--module-key")
    list_parser = sub.add_parser("list")
    list_parser.add_argument("--cache-root", type=Path, required=True)
    list_parser.add_argument("--module-key")
    list_parser.add_argument("--strict", action="store_true")
    units_parser = sub.add_parser("units")
    units_parser.add_argument("--cache", type=Path, required=True)
    units_parser.add_argument("--guest-offset")
    units_parser.add_argument("--unit-key")
    pc_parser = sub.add_parser("pc")
    pc_parser.add_argument("--cache", type=Path, required=True)
    pc_address = pc_parser.add_mutually_exclusive_group(required=True)
    pc_address.add_argument("--host-offset")
    pc_address.add_argument("--host-va")
    pc_parser.add_argument("--require-hit", action="store_true")
    guest_parser = sub.add_parser("guest")
    guest_parser.add_argument("--cache", type=Path, required=True)
    guest_parser.add_argument("--guest-offset", required=True)
    guest_parser.add_argument("--unit-key")
    guest_parser.add_argument("--require-single", action="store_true")
    entry_parser = sub.add_parser("entry")
    entry_parser.add_argument("--cache", type=Path, required=True)
    entry_parser.add_argument("--guest-entry-offset")
    entry_parser.add_argument("--unit-key")
    entry_parser.add_argument("--require-single", action="store_true")
    sub.add_parser("self-test")
    args = parser.parse_args(argv)

    try:
        if args.command == "self-test":
            run_self_test()
            return 0
        if args.command == "publish":
            cached = publish(args.config, args.cache)
            print(
                f"PASS: published {cached.directory} "
                f"({len(cached.manifest.units)} units, "
                f"{len(cached.module_bytes)} module bytes, "
                f"{len(cached.pcmap_bytes)} pc-map bytes)"
            )
            return 0
        if args.command == "units":
            cached = load_cache(args.cache)
            guest_offset = None
            if args.guest_offset is not None:
                try:
                    guest_offset = int(args.guest_offset, 0)
                except ValueError as exc:
                    raise ModuleCacheError(
                        "--guest-offset is not an integer"
                    ) from exc
            unit_key = (
                _hex32(args.unit_key, "--unit-key")
                if args.unit_key
                else None
            )
            selected = select_units(
                cached, guest_offset, unit_key=unit_key
            )
            entry_unit_key = cached.complete.entry_unit_key
            for unit in selected:
                marker = " entry" if unit.key == entry_unit_key else ""
                print(
                    f"unit {unit.key.hex()} "
                    f"guest={unit.guest_off:#x}.."
                    f"{unit.guest_off + unit.guest_size:#x} "
                    f"code={unit.code_off:#x}.."
                    f"{unit.code_off + unit.code_len:#x} "
                    f"pcmap={unit.pcmap_off:#x}.."
                    f"{unit.pcmap_off + unit.pcmap_len:#x} "
                    f"flags={unit.flags:#x}{marker}"
                )
            print(f"PASS: selected {len(selected)} unit(s)")
            return 0
        if args.command == "pc":
            cached = load_cache(args.cache)
            if args.host_va is not None:
                try:
                    host_va = int(args.host_va, 0)
                except ValueError as exc:
                    raise ModuleCacheError(
                        "--host-va is not an integer"
                    ) from exc
                label = f"host_va={host_va:#x}"
                hit = lookup_host_va(cached, host_va)
            else:
                try:
                    host_offset = int(args.host_offset, 0)
                except ValueError as exc:
                    raise ModuleCacheError(
                        "--host-offset is not an integer"
                    ) from exc
                label = f"host={host_offset:#x}"
                hit = lookup_host_pc(cached, host_offset)
            if hit is None:
                print(f"{label} none")
                if args.require_hit:
                    print(
                        "FAIL: host address has no guest mapping",
                        file=sys.stderr,
                    )
                    return 1
                print("PASS: host address has no guest mapping")
                return 0
            print(
                f"{label} guest={hit.guest_pc:#x} "
                f"range={hit.host_start:#x}..{hit.host_end:#x} "
                f"flags={hit.flags:#x} unit={hit.unit_key.hex()}"
            )
            print("PASS: host address maps to a guest block")
            return 0
        if args.command == "guest":
            cached = load_cache(args.cache)
            try:
                guest_offset = int(args.guest_offset, 0)
            except ValueError as exc:
                raise ModuleCacheError(
                    "--guest-offset is not an integer"
                ) from exc
            unit_key = (
                _hex32(args.unit_key, "--unit-key")
                if args.unit_key
                else None
            )
            hits = lookup_guest_pc(
                cached, guest_offset, unit_key=unit_key
            )
            for hit in hits:
                print(
                    f"guest={hit.guest_pc:#x} "
                    f"host={hit.host_start:#x}..{hit.host_end:#x} "
                    f"flags={hit.flags:#x} unit={hit.unit_key.hex()}"
                )
            print(f"PASS: {len(hits)} host block(s)")
            if args.require_single and len(hits) != 1:
                print(
                    f"FAIL: expected one host block, found {len(hits)}",
                    file=sys.stderr,
                )
                return 1
            return 0
        if args.command == "entry":
            cached = load_cache(args.cache)
            target = cached.manifest.guest.entry_off
            if args.guest_entry_offset is not None:
                try:
                    target = int(args.guest_entry_offset, 0)
                except ValueError as exc:
                    raise ModuleCacheError(
                        "--guest-entry-offset is not an integer"
                    ) from exc
            candidates = entry_candidates(cached, target)
            entry_unit_key = (
                _hex32(args.unit_key, "--unit-key")
                if args.unit_key
                else cached.complete.entry_unit_key
            )
            selected = entry_candidates(
                cached, target, unit_key=entry_unit_key
            )
            print(f"guest.entry_off={target:#x}")
            print(
                "candidates="
                + ",".join(f"{candidate:#x}" for candidate in candidates)
            )
            print(f"entry_unit_key={entry_unit_key.hex()}")
            print(
                "selected="
                + ",".join(f"{candidate:#x}" for candidate in selected)
            )
            if len(selected) == 1:
                print("PASS: entry maps to one host offset in the entry unit")
                return 0
            print(
                f"WARN: entry has {len(selected)} host candidates "
                "in the entry unit"
            )
            return 1 if args.require_single else 0
        if args.command == "list":
            scan = scan_cache_root(args.cache_root)
            expected_key = (
                _hex32(args.module_key, "--module-key")
                if args.module_key
                else None
            )
            selected = []
            for cached in scan.caches:
                if (
                    expected_key is not None
                    and cached.complete.module_key != expected_key
                ):
                    continue
                entry = _single_entry(cached)
                selected.append(cached)
                print(
                    f"cache {cached.complete.module_key.hex()} "
                    f"units={len(cached.manifest.units)} "
                    f"text={cached.text_base:#x}.."
                    f"{cached.text_base + cached.text_size:#x} "
                    f"entry={entry:#x}"
                )
            for path in scan.skipped:
                print(f"skip {path.name}: no COMPLETE")
            if expected_key is not None and not selected:
                raise ModuleCacheError(
                    "requested module key is not in the cache root"
                )
            print(f"PASS: listed {len(selected)} cache entries")
            if args.strict and scan.skipped:
                print(
                    f"FAIL: {len(scan.skipped)} directories have no COMPLETE",
                    file=sys.stderr,
                )
                return 1
            return 0
        expected_key = None
        if args.module_key:
            expected_key = _hex32(args.module_key, "--module-key")
        cached = load_cache(args.cache, expected_key=expected_key)
        entry = _single_entry(cached)
        print(
            f"PASS: cache {cached.directory} "
            f"({len(cached.manifest.units)} units, "
            f"{len(cached.module_bytes)} module bytes, "
            f"{len(cached.pcmap_bytes)} pc-map bytes, "
            f"text={cached.text_base:#x}.."
            f"{cached.text_base + cached.text_size:#x}, "
            f"entry={entry:#x})"
        )
        return 0
    except (ModuleCacheError, module_link.ModuleLinkError,
            module_codec.ManifestError, unit_codec.UnitObjectError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

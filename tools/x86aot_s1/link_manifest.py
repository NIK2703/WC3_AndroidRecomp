#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate x86aot link manifests and link ET_REL units with lld.

This is the development-side linker-driver slice.  It consumes a small
schema-1 JSON manifest for each emitted object, checks that the manifest matches
the object's `.text` size and `R_AARCH64_CALL26` records, links the objects with
the supplied helper objects, and fails closed on an unresolved relocation or a
missing required symbol.

Two modes are supported.  The single-unit mode links one program object.  The
multi-unit mode links an ordered list of program objects, computes each unit's
module-relative `code_off` from the cumulative object text sizes, and verifies
that every linked unit slice is byte-identical to its object `.text`.  The
ordered layout is a development contract, not the final product linker: the
product path must still emit Unit objects and a ModuleDesc/pc-map.

It is not the product runtime loader and it is not the final CBOR module
manifest.  The emitter source can write this sidecar with --manifest-out; the
object smoke builds it from the object by default and validates the emitter
sidecar with --emitter-manifest after the emitter binary is rebuilt.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Sequence

SCHEMA = 1
KIND = "x86aot-link-manifest"
REPORT_KIND = "x86aot-link-report"
MULTI_REPORT_KIND = "x86aot-multi-link-report"
RELOCATION_KIND = "R_AARCH64_CALL26"
MODULE_RE = re.compile(r"^[A-Za-z0-9_.-]{1,128}$")
SYMBOL_RE = re.compile(r"^[A-Za-z_.$][A-Za-z0-9_.$]*$")
RELOCATION_RE = re.compile(
    r"(0x[0-9A-Fa-f]+)\s+(R_AARCH64_\w+)\s+(\S+)"
)


class ManifestError(ValueError):
    """The manifest is malformed or does not match the object."""


class LinkError(RuntimeError):
    """The link step or a post-link check failed."""


@dataclass(frozen=True)
class Relocation:
    offset: int
    symbol: str
    kind: str = RELOCATION_KIND


@dataclass(frozen=True)
class Manifest:
    module: str
    text_size: int
    entry: int
    symbols: tuple[str, ...]
    relocations: tuple[Relocation, ...]


@dataclass(frozen=True)
class ObjectMetadata:
    text_size: int
    text: bytes
    relocations: tuple[Relocation, ...]


@dataclass(frozen=True)
class LinkResult:
    manifest: Manifest
    elf: Path
    binary: Path
    report: Path
    symbols: dict[str, int]


@dataclass(frozen=True)
class UnitSpec:
    manifest_path: Path
    object_path: Path
    manifest: Manifest
    code_off: int
    code_len: int
    object_text_sha256: bytes

    @property
    def entry_off(self) -> int:
        return self.code_off + self.manifest.entry


@dataclass(frozen=True)
class MultiLinkResult:
    module: str
    text_base: int
    entry_va: int
    elf: Path
    binary: Path
    report: Path
    units: tuple[UnitSpec, ...]
    symbols: dict[str, int]

    @property
    def unit_text_size(self) -> int:
        if not self.units:
            return 0
        last = self.units[-1]
        return last.code_off + last.code_len


def _unique_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ManifestError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def _require_int(value: Any, name: str, minimum: int = 0,
                 maximum: int | None = None) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ManifestError(f"{name} must be an integer")
    if value < minimum or (maximum is not None and value > maximum):
        raise ManifestError(f"{name} is out of range: {value}")
    return value


def _require_exact_keys(value: Any, keys: set[str], name: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ManifestError(f"{name} must be an object")
    actual = set(value)
    if actual != keys:
        missing = sorted(keys - actual)
        extra = sorted(actual - keys)
        detail = []
        if missing:
            detail.append(f"missing {missing}")
        if extra:
            detail.append(f"extra {extra}")
        raise ManifestError(f"{name} has wrong keys: {', '.join(detail)}")
    return value


def _require_string(value: Any, name: str, pattern: re.Pattern[str]) -> str:
    if not isinstance(value, str) or not pattern.fullmatch(value):
        raise ManifestError(f"{name} is not a valid identifier: {value!r}")
    return value


def _relocation_from_dict(value: Any, index: int, text_size: int,
                          symbols: set[str]) -> Relocation:
    name = f"relocations[{index}]"
    item = _require_exact_keys(value, {"offset", "symbol", "type"}, name)
    offset = _require_int(item["offset"], f"{name}.offset", 0, text_size - 4)
    if offset % 4 != 0:
        raise ManifestError(f"{name}.offset is not 4-byte aligned: {offset:#x}")
    symbol = _require_string(item["symbol"], f"{name}.symbol", SYMBOL_RE)
    if symbol not in symbols:
        raise ManifestError(f"{name}.symbol {symbol!r} is not in symbols")
    kind = item["type"]
    if kind != RELOCATION_KIND:
        raise ManifestError(
            f"{name}.type must be {RELOCATION_KIND}, got {kind!r}"
        )
    return Relocation(offset, symbol, kind)


def manifest_from_dict(value: Any) -> Manifest:
    item = _require_exact_keys(
        value,
        {"schema", "kind", "module", "text_size", "entry", "symbols",
         "relocations"},
        "manifest",
    )
    schema = _require_int(item["schema"], "schema")
    if schema != SCHEMA:
        raise ManifestError(f"unsupported manifest schema: {schema}")
    if item["kind"] != KIND:
        raise ManifestError(f"unsupported manifest kind: {item['kind']!r}")
    module = _require_string(item["module"], "module", MODULE_RE)
    text_size = _require_int(
        item["text_size"], "text_size", 4, 0xFFFFFFFF
    )
    if text_size % 4 != 0:
        raise ManifestError("text_size is not a multiple of 4")
    entry = _require_int(item["entry"], "entry", 0, text_size - 4)
    if entry % 4 != 0:
        raise ManifestError("entry is not 4-byte aligned")

    raw_symbols = item["symbols"]
    if not isinstance(raw_symbols, list):
        raise ManifestError("symbols must be an array")
    symbols: list[str] = []
    for index, symbol in enumerate(raw_symbols):
        symbols.append(_require_string(symbol, f"symbols[{index}]", SYMBOL_RE))
    if len(set(symbols)) != len(symbols):
        raise ManifestError("symbols contains duplicates")
    if symbols != sorted(symbols):
        raise ManifestError("symbols must be sorted")

    raw_relocations = item["relocations"]
    if not isinstance(raw_relocations, list):
        raise ManifestError("relocations must be an array")
    symbol_set = set(symbols)
    relocations: list[Relocation] = []
    previous = -4
    for index, raw in enumerate(raw_relocations):
        relocation = _relocation_from_dict(raw, index, text_size, symbol_set)
        if relocation.offset <= previous:
            raise ManifestError(
                "relocations must have strictly increasing offsets"
            )
        previous = relocation.offset
        relocations.append(relocation)

    expected_symbols = tuple(sorted({relocation.symbol
                                     for relocation in relocations}))
    if tuple(symbols) != expected_symbols:
        raise ManifestError(
            f"symbols {tuple(symbols)} do not match relocation symbols "
            f"{expected_symbols}"
        )
    return Manifest(
        module=module,
        text_size=text_size,
        entry=entry,
        symbols=tuple(symbols),
        relocations=tuple(relocations),
    )


def load_manifest(path: Path) -> Manifest:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ManifestError(f"cannot read manifest {path}: {exc}") from exc
    try:
        value = json.loads(text, object_pairs_hook=_unique_object)
    except ManifestError:
        raise
    except json.JSONDecodeError as exc:
        raise ManifestError(f"{path}: invalid JSON: {exc}") from exc
    return manifest_from_dict(value)


def manifest_to_dict(manifest: Manifest) -> dict[str, Any]:
    return {
        "schema": SCHEMA,
        "kind": KIND,
        "module": manifest.module,
        "text_size": manifest.text_size,
        "entry": manifest.entry,
        "symbols": list(manifest.symbols),
        "relocations": [
            {
                "offset": relocation.offset,
                "symbol": relocation.symbol,
                "type": relocation.kind,
            }
            for relocation in manifest.relocations
        ],
    }


def build_manifest(module: str, text_size: int, entry: int,
                   relocations: Sequence[Relocation]) -> Manifest:
    value = {
        "schema": SCHEMA,
        "kind": KIND,
        "module": module,
        "text_size": text_size,
        "entry": entry,
        "symbols": sorted({relocation.symbol for relocation in relocations}),
        "relocations": [
            {
                "offset": relocation.offset,
                "symbol": relocation.symbol,
                "type": relocation.kind,
            }
            for relocation in sorted(relocations, key=lambda item: item.offset)
        ],
    }
    return manifest_from_dict(value)


def write_manifest(path: Path, manifest: Manifest) -> None:
    path.write_text(
        json.dumps(manifest_to_dict(manifest), indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )


def _run(cmd: Sequence[str], what: str,
         error_type: type[Exception] = LinkError) -> subprocess.CompletedProcess[str]:
    completed = subprocess.run(
        list(cmd), capture_output=True, text=True, check=False
    )
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout).strip()
        message = f"{what} failed ({completed.returncode})"
        if detail:
            message += f": {detail}"
        raise error_type(message)
    return completed


def read_object_metadata(readobj: Path, objcopy: Path,
                         obj: Path) -> ObjectMetadata:
    if not obj.is_file():
        raise ManifestError(f"object not found: {obj}")
    completed = _run(
        [str(readobj), "-r", str(obj)],
        f"llvm-readobj -r {obj.name}",
        ManifestError,
    )
    relocations: list[Relocation] = []
    for line in completed.stdout.splitlines():
        match = RELOCATION_RE.search(line)
        if not match:
            continue
        offset = int(match.group(1), 16)
        kind = match.group(2)
        symbol = match.group(3)
        if kind != RELOCATION_KIND:
            raise ManifestError(
                f"{obj.name}: unsupported relocation type {kind}"
            )
        relocations.append(Relocation(offset, symbol, kind))
    relocations.sort(key=lambda item: item.offset)
    if len({item.offset for item in relocations}) != len(relocations):
        raise ManifestError(f"{obj.name}: duplicate relocation offsets")

    with tempfile.TemporaryDirectory(prefix="xra_link_meta_") as temporary:
        text_path = Path(temporary) / "text.bin"
        _run(
            [
                str(objcopy),
                "-O", "binary",
                "--only-section=.text",
                str(obj),
                str(text_path),
            ],
            f"llvm-objcopy .text {obj.name}",
            ManifestError,
        )
        text = text_path.read_bytes()
    text_size = len(text)
    if text_size == 0:
        raise ManifestError(f"{obj.name}: .text is empty")
    if text_size % 4 != 0:
        raise ManifestError(f"{obj.name}: .text size is not a multiple of 4")
    return ObjectMetadata(
        text_size=text_size,
        text=text,
        relocations=tuple(relocations),
    )


def validate_against_object(manifest: Manifest,
                            metadata: ObjectMetadata) -> None:
    if manifest.text_size != metadata.text_size:
        raise ManifestError(
            f"manifest text_size {manifest.text_size} does not match "
            f"object .text size {metadata.text_size}"
        )
    if manifest.relocations != metadata.relocations:
        raise ManifestError(
            "manifest relocations do not match the object relocation records"
        )


def elf_symbols(readobj: Path, elf: Path) -> dict[str, int]:
    completed = _run(
        [str(readobj), "-s", str(elf)],
        f"llvm-readobj -s {elf.name}",
    )
    symbols: dict[str, int] = {}
    pending: str | None = None
    for line in completed.stdout.splitlines():
        name_match = re.search(r"Name: (\S+)", line)
        if name_match:
            pending = name_match.group(1)
            continue
        value_match = re.search(r"Value: (0x[0-9A-Fa-f]+)", line)
        if value_match and pending is not None:
            symbols[pending] = int(value_match.group(1), 16)
            pending = None
    return symbols


def _binary_path(elf: Path) -> Path:
    return elf.with_suffix(".bin") if elf.suffix else elf.with_name(elf.name + ".bin")


def _report_path(elf: Path) -> Path:
    if elf.suffix:
        return elf.with_suffix(".link.json")
    return elf.with_name(elf.name + ".link.json")


def link(manifest_path: Path, program_object: Path,
         extra_objects: Sequence[Path] = (), *,
         text_base: int, output: Path, cc: Path,
         readobj: Path, objcopy: Path) -> LinkResult:
    if text_base < 0 or text_base > 0xFFFFFFFFFFFFFFFC:
        raise LinkError(f"text_base is out of range: {text_base:#x}")
    if text_base % 4 != 0:
        raise LinkError(f"text_base is not 4-byte aligned: {text_base:#x}")
    manifest = load_manifest(manifest_path)
    metadata = read_object_metadata(readobj, objcopy, program_object)
    validate_against_object(manifest, metadata)
    if not program_object.is_file():
        raise LinkError(f"program object not found: {program_object}")
    for extra in extra_objects:
        if not extra.is_file():
            raise LinkError(f"link input not found: {extra}")

    entry_va = text_base + manifest.entry
    if entry_va < text_base or entry_va > 0xFFFFFFFFFFFFFFFF:
        raise LinkError(f"entry address overflow: {entry_va:#x}")
    output.parent.mkdir(parents=True, exist_ok=True)
    binary = _binary_path(output)
    report = _report_path(output)
    inputs = {program_object.resolve()}
    inputs.update(extra.resolve() for extra in extra_objects)
    for target in (output, binary, report):
        if target.resolve() in inputs:
            raise LinkError(f"output path collides with a link input: {target}")
    for stale in (output, binary, report):
        if stale.exists():
            stale.unlink()

    completed = subprocess.run(
        [
            str(cc),
            "--target=aarch64-linux-gnu",
            "-nostdlib",
            "-fuse-ld=lld",
            f"-Wl,-Ttext={text_base:#x}",
            f"-Wl,--entry={entry_va:#x}",
            "-o", str(output),
            str(program_object),
            *[str(extra) for extra in extra_objects],
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout).strip()
        raise LinkError(
            f"link failed ({completed.returncode})"
            + (f": {detail}" if detail else "")
        )

    linked_relocs = _run(
        [str(readobj), "-r", str(output)],
        f"llvm-readobj -r {output.name}",
    )
    if "R_AARCH64_" in linked_relocs.stdout:
        raise LinkError("linked ELF still has AArch64 relocations")

    symbols = elf_symbols(readobj, output)
    missing = [symbol for symbol in manifest.symbols if symbol not in symbols]
    if missing:
        raise LinkError(f"linked ELF is missing required symbols: {missing}")

    _run(
        [
            str(objcopy),
            "-O", "binary",
            "--only-section=.text",
            str(output),
            str(binary),
        ],
        f"llvm-objcopy .text {output.name}",
    )
    linked_bytes = binary.read_bytes()
    linked_size = len(linked_bytes)
    if linked_size < manifest.text_size:
        raise LinkError(
            f"linked .text is {linked_size} bytes, shorter than the "
            f"{manifest.text_size}-byte program prefix"
        )

    report_data = {
        "schema": SCHEMA,
        "kind": REPORT_KIND,
        "module": manifest.module,
        "text_base": text_base,
        "entry": entry_va,
        "program_text_size": manifest.text_size,
        "linked_text_size": linked_size,
        "linked_text_sha256": hashlib.sha256(linked_bytes).hexdigest(),
        "relocations": len(manifest.relocations),
        "objects": [program_object.name]
        + [extra.name for extra in extra_objects],
        "symbols": {
            symbol: symbols[symbol] for symbol in manifest.symbols
        },
    }
    report.write_text(
        json.dumps(report_data, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    return LinkResult(
        manifest=manifest,
        elf=output,
        binary=binary,
        report=report,
        symbols=symbols,
    )


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def _decode_bl(word: int, site: int) -> int:
    immediate = word & 0x03FFFFFF
    if immediate & 0x02000000:
        immediate -= 0x04000000
    return site + (immediate << 2)


def _check_unit_text(index: int, unit: UnitSpec, metadata: ObjectMetadata,
                     actual: bytes, text_base: int,
                     symbols: dict[str, int]) -> None:
    if len(actual) != len(metadata.text):
        raise LinkError(
            f"unit {index} ({unit.object_path.name}) has a "
            f"{len(actual)}-byte linked slice, expected "
            f"{len(metadata.text)}"
        )
    reloc_by_offset = {
        relocation.offset: relocation.symbol
        for relocation in metadata.relocations
    }
    for offset in range(0, len(actual), 4):
        expected = metadata.text[offset:offset + 4]
        observed = actual[offset:offset + 4]
        symbol = reloc_by_offset.get(offset)
        if symbol is not None:
            word = int.from_bytes(observed, "little")
            if (word & 0xFC000000) != 0x94000000:
                raise LinkError(
                    f"unit {index} ({unit.object_path.name}) relocation at "
                    f"{offset:#x} is not a linked bl: {word:#010x}"
                )
            site = text_base + unit.code_off + offset
            target = _decode_bl(word, site)
            if target != symbols[symbol]:
                raise LinkError(
                    f"unit {index} ({unit.object_path.name}) bl at "
                    f"{offset:#x} targets {target:#x}, expected {symbol} at "
                    f"{symbols[symbol]:#x}"
                )
            continue
        if observed != expected:
            difference = offset + next(
                byte for byte in range(4) if observed[byte] != expected[byte]
            )
            raise LinkError(
                f"unit {index} ({unit.object_path.name}) does not start at "
                f"code_off {unit.code_off:#x}: byte {difference:#x} differs"
            )


def link_units(units: Sequence[tuple[Path, Path]],
               extra_objects: Sequence[Path] = (), *,
               module: str | None = None,
               text_base: int, output: Path, cc: Path,
               readobj: Path, objcopy: Path) -> MultiLinkResult:
    """Link ordered program objects and verify each module-relative slice.

    Each `units` entry is `(manifest_path, object_path)`.  The objects are
    passed to lld in the given order, after which every unit's `.text` must
    occupy `[code_off, code_off + code_len)` in the linked `.text`.  The
    offsets are cumulative and 4-byte aligned; a linker that inserts a prefix
    veneer or reorders the unit sections fails the byte check instead of
    silently producing a wrong manifest.
    """
    if not units:
        raise LinkError("at least one unit is required")
    if text_base < 0 or text_base > 0xFFFFFFFFFFFFFFFC:
        raise LinkError(f"text_base is out of range: {text_base:#x}")
    if text_base % 4 != 0:
        raise LinkError(f"text_base is not 4-byte aligned: {text_base:#x}")
    if module is not None:
        module = _require_string(module, "module", MODULE_RE)

    loaded: list[tuple[Path, Path, Manifest, ObjectMetadata]] = []
    seen_manifests: set[Path] = set()
    seen_objects: set[Path] = set()
    object_order: list[Path] = []
    for index, (manifest_path, object_path) in enumerate(units):
        manifest_key = manifest_path.resolve()
        object_key = object_path.resolve()
        if manifest_key in seen_manifests:
            raise LinkError(f"duplicate unit manifest: {manifest_path}")
        if object_key in seen_objects:
            raise LinkError(f"duplicate unit object: {object_path}")
        seen_manifests.add(manifest_key)
        seen_objects.add(object_key)
        object_order.append(object_path)
        manifest = load_manifest(manifest_path)
        metadata = read_object_metadata(readobj, objcopy, object_path)
        validate_against_object(manifest, metadata)
        loaded.append((manifest_path, object_path, manifest, metadata))

    if module is None:
        module = loaded[0][2].module

    cursor = 0
    specs: list[UnitSpec] = []
    for manifest_path, object_path, manifest, metadata in loaded:
        code_off = _align_up(cursor, 4)
        code_len = manifest.text_size
        specs.append(UnitSpec(
            manifest_path=manifest_path,
            object_path=object_path,
            manifest=manifest,
            code_off=code_off,
            code_len=code_len,
            object_text_sha256=hashlib.sha256(metadata.text).digest(),
        ))
        cursor = code_off + code_len

    first = specs[0]
    entry_va = text_base + first.entry_off
    if entry_va < text_base or entry_va > 0xFFFFFFFFFFFFFFFF:
        raise LinkError(f"entry address overflow: {entry_va:#x}")
    for unit in specs:
        address = text_base + unit.entry_off
        if address < text_base or address > 0xFFFFFFFFFFFFFFFF:
            raise LinkError(
                f"entry address overflow for {unit.manifest_path.name}: "
                f"{address:#x}"
            )

    for extra in extra_objects:
        if not extra.is_file():
            raise LinkError(f"link input not found: {extra}")
    output.parent.mkdir(parents=True, exist_ok=True)
    binary = _binary_path(output)
    report = _report_path(output)
    inputs = {path.resolve() for path in object_order}
    inputs.update(extra.resolve() for extra in extra_objects)
    inputs.update(seen_manifests)
    for target in (output, binary, report):
        if target.resolve() in inputs:
            raise LinkError(f"output path collides with a link input: {target}")
    for stale in (output, binary, report):
        if stale.exists():
            stale.unlink()

    completed = subprocess.run(
        [
            str(cc),
            "--target=aarch64-linux-gnu",
            "-nostdlib",
            "-fuse-ld=lld",
            f"-Wl,-Ttext={text_base:#x}",
            f"-Wl,--entry={entry_va:#x}",
            "-o", str(output),
            *[str(path) for path in object_order],
            *[str(extra) for extra in extra_objects],
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout).strip()
        raise LinkError(
            f"link failed ({completed.returncode})"
            + (f": {detail}" if detail else "")
        )

    linked_relocs = _run(
        [str(readobj), "-r", str(output)],
        f"llvm-readobj -r {output.name}",
    )
    if "R_AARCH64_" in linked_relocs.stdout:
        raise LinkError("linked ELF still has AArch64 relocations")

    symbols = elf_symbols(readobj, output)
    required_symbols = sorted({
        symbol
        for unit in specs
        for symbol in unit.manifest.symbols
    })
    missing = [symbol for symbol in required_symbols if symbol not in symbols]
    if missing:
        raise LinkError(f"linked ELF is missing required symbols: {missing}")

    _run(
        [
            str(objcopy),
            "-O", "binary",
            "--only-section=.text",
            str(output),
            str(binary),
        ],
        f"llvm-objcopy .text {output.name}",
    )
    linked_text = binary.read_bytes()
    if len(linked_text) < cursor:
        raise LinkError(
            f"linked .text is {len(linked_text)} bytes, shorter than the "
            f"{cursor}-byte ordered unit layout"
        )
    for index, (unit, (_, _, _, metadata)) in enumerate(zip(specs, loaded)):
        actual = linked_text[unit.code_off:unit.code_off + unit.code_len]
        _check_unit_text(index, unit, metadata, actual, text_base, symbols)

    report_data = {
        "schema": SCHEMA,
        "kind": MULTI_REPORT_KIND,
        "module": module,
        "text_base": text_base,
        "entry": entry_va,
        "unit_text_size": cursor,
        "linked_text_size": len(linked_text),
        "linked_text_sha256": hashlib.sha256(linked_text).hexdigest(),
        "relocations": sum(len(unit.manifest.relocations) for unit in specs),
        "units": [
            {
                "module": unit.manifest.module,
                "object": unit.object_path.name,
                "manifest": unit.manifest_path.name,
                "code_off": unit.code_off,
                "code_len": unit.code_len,
                "entry": unit.manifest.entry,
                "entry_off": unit.entry_off,
                "entry_va": text_base + unit.entry_off,
                "object_text_sha256": unit.object_text_sha256.hex(),
            }
            for unit in specs
        ],
        "objects": [path.name for path in object_order]
        + [extra.name for extra in extra_objects],
        "symbols": {
            symbol: symbols[symbol] for symbol in required_symbols
        },
    }
    report.write_text(
        json.dumps(report_data, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    return MultiLinkResult(
        module=module,
        text_base=text_base,
        entry_va=entry_va,
        elf=output,
        binary=binary,
        report=report,
        units=tuple(specs),
        symbols=symbols,
    )


def _tool(name: str) -> Path:
    found = shutil.which(name)
    if found is None:
        raise LinkError(f"tool not found on PATH: {name}")
    return Path(found)


def _parse_unit(value: str) -> tuple[Path, Path]:
    manifest, separator, program = value.partition("::")
    if not separator or not manifest or not program:
        raise LinkError(
            "--unit wants MANIFEST::OBJECT with both paths present"
        )
    return Path(manifest), Path(program)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--program", type=Path)
    parser.add_argument(
        "--unit",
        action="append",
        default=[],
        metavar="MANIFEST::OBJECT",
        help="ordered multi-unit input; repeat for each unit",
    )
    parser.add_argument("--module", help="linked module name for multi-unit mode")
    parser.add_argument("--object", action="append", default=[], type=Path)
    parser.add_argument("--text-base", default="0x0")
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--cc", type=Path)
    parser.add_argument("--readobj", type=Path)
    parser.add_argument("--objcopy", type=Path)
    args = parser.parse_args()

    if args.unit:
        if args.manifest is not None or args.program is not None:
            parser.error("--unit cannot be combined with --manifest/--program")
    else:
        if args.manifest is None or args.program is None:
            parser.error(
                "single-unit mode requires --manifest and --program, "
                "or use --unit for multi-unit mode"
            )
        if args.module is not None:
            parser.error("--module is only valid with --unit")

    try:
        text_base = int(args.text_base, 0)
        unit_specs = [_parse_unit(value) for value in args.unit]
        cc = args.cc or _tool("clang")
        readobj = args.readobj or _tool("llvm-readobj")
        objcopy = args.objcopy or _tool("llvm-objcopy")
        if args.unit:
            result = link_units(
                unit_specs,
                args.object,
                module=args.module,
                text_base=text_base,
                output=args.out,
                cc=cc,
                readobj=readobj,
                objcopy=objcopy,
            )
        else:
            result = link(
                args.manifest,
                args.program,
                args.object,
                text_base=text_base,
                output=args.out,
                cc=cc,
                readobj=readobj,
                objcopy=objcopy,
            )
    except (ManifestError, LinkError, ValueError) as exc:
        print(f"FAIL: {exc}")
        return 1

    if isinstance(result, MultiLinkResult):
        print(
            f"PASS: {result.module}: {len(result.units)} unit(s), "
            f"{result.unit_text_size} program bytes, "
            f"{sum(len(unit.manifest.relocations) for unit in result.units)} "
            f"relocation(s), linked text {result.binary.stat().st_size} bytes, "
            f"entry {result.entry_va:#x}"
        )
        for index, unit in enumerate(result.units):
            print(
                f"  unit {index}: {unit.object_path.name} "
                f"code_off {unit.code_off:#x}, code_len {unit.code_len:#x}, "
                f"entry_off {unit.entry_off:#x}"
            )
    else:
        print(
            f"PASS: {result.manifest.module}: {result.manifest.text_size} "
            f"program bytes, {len(result.manifest.relocations)} relocation(s), "
            f"linked text {result.binary.stat().st_size} bytes"
        )
    print(f"report: {result.report}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

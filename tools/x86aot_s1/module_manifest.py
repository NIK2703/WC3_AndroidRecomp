#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Encode, decode and validate the schema-1 AOT module manifest.

The normative field list is in `docs/08-module-link-cache/02-aot-cache-and-packs.md`
section 4.2.  This tool is a development-side codec and fail-closed validator,
not the product runtime loader.  It deliberately has no dependency on the
emitter or on lld, so the manifest contract can be tested before the product
linker exists.

CBOR output is deterministic: map keys are sorted by their encoded byte
strings, integers use the shortest form, and indefinite-length values are
rejected.  The decoder accepts any definite-length map order, as the document
requires, but rejects duplicate keys, tags, floats, indefinite lengths and
trailing bytes.

The debug JSON view represents every byte string as {"$bytes": "<hex>"}.  It
is an input/output format for this tool, not the production manifest format.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import re
import sys
import tempfile
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any, Callable, Sequence

sys.dont_write_bytecode = True

MAGIC = "X86AOTM1"
SCHEMA = 1
SPILL_SHA256_MVP = bytes(32)

GUEST_ABIS = frozenset({"bionic-x86_64", "glibc-x86_64", "musl-x86_64"})
GUEST_PROFILES = frozenset({"A", "B"})
TSO_MODES = frozenset({"fast", "tso", "strict"})
X87_MODES = frozenset({"f80", "f64"})
SMC_MODES = frozenset({"none", "full"})
PC_MAP_MODE = "dwarf+block"
GUEST_INLINE_MODES = frozenset({"auto", "never"})
HOST_ARCH = "aarch64"

MAX_DEPTH = 64
HEX_RE = re.compile(r"^[0-9A-Fa-f]*$")


class ManifestError(ValueError):
    """The manifest is structurally invalid or violates a schema invariant."""


class CBORError(ValueError):
    """The CBOR stream is malformed or uses an unsupported feature."""


# ---------------------------------------------------------------------------
# Deterministic CBOR subset


def _encode_head(major: int, value: int) -> bytes:
    if value < 0:
        raise CBORError("CBOR head value must be non-negative")
    if value < 24:
        return bytes([(major << 5) | value])
    if value <= 0xFF:
        return bytes([(major << 5) | 24, value])
    if value <= 0xFFFF:
        return bytes([(major << 5) | 25]) + value.to_bytes(2, "big")
    if value <= 0xFFFFFFFF:
        return bytes([(major << 5) | 26]) + value.to_bytes(4, "big")
    if value <= 0xFFFFFFFFFFFFFFFF:
        return bytes([(major << 5) | 27]) + value.to_bytes(8, "big")
    raise CBORError(f"integer is too large for CBOR: {value}")


def _encode_value(value: Any, depth: int = 0) -> bytes:
    if depth > MAX_DEPTH:
        raise CBORError("CBOR nesting is too deep")
    if value is None:
        return b"\xf6"
    if isinstance(value, bool):
        return b"\xf5" if value else b"\xf4"
    if isinstance(value, int):
        if value >= 0:
            return _encode_head(0, value)
        return _encode_head(1, -1 - value)
    if isinstance(value, (bytes, bytearray, memoryview)):
        raw = bytes(value)
        return _encode_head(2, len(raw)) + raw
    if isinstance(value, str):
        try:
            raw = value.encode("utf-8")
        except UnicodeEncodeError as exc:
            raise CBORError(f"invalid UTF-8 in CBOR text: {exc}") from exc
        return _encode_head(3, len(raw)) + raw
    if isinstance(value, (list, tuple)):
        return _encode_head(4, len(value)) + b"".join(
            _encode_value(item, depth + 1) for item in value
        )
    if isinstance(value, dict):
        pairs: list[tuple[bytes, bytes]] = []
        for key, item in value.items():
            if not isinstance(key, str):
                raise CBORError("manifest map keys must be text")
            pairs.append((
                _encode_value(key, depth + 1),
                _encode_value(item, depth + 1),
            ))
        pairs.sort(key=lambda pair: pair[0])
        return _encode_head(5, len(pairs)) + b"".join(
            key + item for key, item in pairs
        )
    raise CBORError(f"unsupported CBOR value type: {type(value).__name__}")


def encode_canonical(value: Any) -> bytes:
    """Encode a value with deterministic map ordering and shortest integers."""
    return _encode_value(value, 0)


class _Decoder:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.pos = 0

    def _read(self, count: int) -> bytes:
        end = self.pos + count
        if end > len(self.data):
            raise CBORError("truncated CBOR input")
        chunk = self.data[self.pos:end]
        self.pos = end
        return chunk

    def _read_uint(self, count: int) -> int:
        return int.from_bytes(self._read(count), "big")

    def _read_arg(self, additional: int) -> int:
        if additional < 24:
            return additional
        if additional == 24:
            return self._read_uint(1)
        if additional == 25:
            return self._read_uint(2)
        if additional == 26:
            return self._read_uint(4)
        if additional == 27:
            return self._read_uint(8)
        if additional == 31:
            raise CBORError("indefinite-length CBOR is not supported")
        raise CBORError(f"reserved CBOR additional information: {additional}")

    def decode(self, depth: int = 0) -> Any:
        if depth > MAX_DEPTH:
            raise CBORError("CBOR nesting is too deep")
        initial = self._read(1)[0]
        major = initial >> 5
        additional = initial & 0x1F
        argument = self._read_arg(additional)

        if major == 0:
            return argument
        if major == 1:
            return -1 - argument
        if major == 2:
            if argument > len(self.data) - self.pos:
                raise CBORError("truncated CBOR byte string")
            return self._read(argument)
        if major == 3:
            if argument > len(self.data) - self.pos:
                raise CBORError("truncated CBOR text string")
            raw = self._read(argument)
            try:
                return raw.decode("utf-8")
            except UnicodeDecodeError as exc:
                raise CBORError(f"invalid UTF-8 in CBOR text string: {exc}") from exc
        if major == 4:
            if argument > len(self.data) - self.pos:
                raise CBORError("truncated CBOR array")
            return [self.decode(depth + 1) for _ in range(argument)]
        if major == 5:
            if argument * 2 > len(self.data) - self.pos:
                raise CBORError("truncated CBOR map")
            result: dict[str, Any] = {}
            for _ in range(argument):
                key = self.decode(depth + 1)
                if not isinstance(key, str):
                    raise CBORError("manifest map keys must be text")
                if key in result:
                    raise CBORError(f"duplicate CBOR map key: {key!r}")
                result[key] = self.decode(depth + 1)
            return result
        if major == 6:
            raise CBORError("CBOR tags are not supported")
        if major == 7:
            if additional == 20:
                return False
            if additional == 21:
                return True
            if additional == 22:
                return None
            raise CBORError("CBOR floats and simple values are not supported")
        raise CBORError(f"unsupported CBOR major type: {major}")


def decode_cbor(data: bytes) -> Any:
    """Decode one definite-length CBOR value and reject trailing bytes."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise TypeError("CBOR input must be bytes-like")
    decoder = _Decoder(bytes(data))
    value = decoder.decode()
    if decoder.pos != len(decoder.data):
        raise CBORError(
            f"trailing bytes after CBOR value: {len(decoder.data) - decoder.pos}"
        )
    return value


# ---------------------------------------------------------------------------
# Schema model


@dataclass(frozen=True)
class Guest:
    abi: str
    profile: str
    elf_sha256: bytes
    build_id: bytes
    entry_off: int
    interp: str | None


@dataclass(frozen=True)
class Host:
    arch: str
    triple: str
    cpu: str
    page_size: int
    va_bits: int
    features: tuple[str, ...]


@dataclass(frozen=True)
class Toolchain:
    llvm: str
    xir: int
    linker: str


@dataclass(frozen=True)
class Codegen:
    tso: str
    x87: str
    smc: str
    pc_map: str
    opt: str
    lowering: int
    pipeline: str
    guest_inline: str
    lse: bool


@dataclass(frozen=True)
class Unit:
    key: bytes
    guest_off: int
    guest_size: int
    code_off: int
    code_len: int
    pcmap_off: int
    pcmap_len: int
    flags: int


@dataclass(frozen=True)
class RtApi:
    major: int
    minor: int


@dataclass(frozen=True)
class Pack:
    profile_key: bytes | None
    profile_sha256: bytes | None
    pack_seed_hash: bytes | None
    seed_count: int
    matched: int
    skipped: int


@dataclass(frozen=True)
class ModuleManifest:
    module_key: bytes
    module_sha256: bytes
    module_abi: int
    guest: Guest
    host: Host
    toolchain: Toolchain
    codegen: Codegen
    units: tuple[Unit, ...]
    pcmap_sha256: bytes
    spill_sha256: bytes
    hle_abi: int
    rtapi: RtApi
    imports: tuple[str, ...]
    pack: Pack | None


# ---------------------------------------------------------------------------
# Schema validation


def _exact_keys(value: Any, keys: set[str], name: str) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ManifestError(f"{name} must be a map")
    for key in value:
        if not isinstance(key, str):
            raise ManifestError(f"{name} keys must be text")
    actual = set(value)
    if actual != keys:
        missing = sorted(keys - actual)
        extra = sorted(actual - keys)
        detail: list[str] = []
        if missing:
            detail.append(f"missing {missing}")
        if extra:
            detail.append(f"extra {extra}")
        raise ManifestError(f"{name} has wrong keys: {', '.join(detail)}")
    return value


def _uint(value: Any, name: str, bits: int) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ManifestError(f"{name} must be an integer")
    maximum = (1 << bits) - 1
    if value < 0 or value > maximum:
        raise ManifestError(f"{name} is out of range for u{bits}: {value}")
    return value


def _bytes(value: Any, name: str, length: int | None = None) -> bytes:
    if not isinstance(value, bytes):
        raise ManifestError(f"{name} must be a byte string")
    if length is not None and len(value) != length:
        raise ManifestError(
            f"{name} must be {length} bytes, got {len(value)}"
        )
    return value


def _hash32(value: Any, name: str) -> bytes:
    return _bytes(value, name, 32)


def _optional_hash32(value: Any, name: str) -> bytes | None:
    if value is None:
        return None
    return _hash32(value, name)


def _text(value: Any, name: str, allow_empty: bool = False) -> str:
    if not isinstance(value, str):
        raise ManifestError(f"{name} must be text")
    if not allow_empty and not value:
        raise ManifestError(f"{name} must not be empty")
    if "\x00" in value:
        raise ManifestError(f"{name} must not contain NUL")
    try:
        value.encode("utf-8")
    except UnicodeEncodeError as exc:
        raise ManifestError(f"{name} is not valid UTF-8 text") from exc
    return value


def _bool(value: Any, name: str) -> bool:
    if not isinstance(value, bool):
        raise ManifestError(f"{name} must be a boolean")
    return value


def _enum(value: Any, name: str, allowed: frozenset[str]) -> str:
    text = _text(value, name)
    if text not in allowed:
        raise ManifestError(
            f"{name} must be one of {sorted(allowed)}, got {text!r}"
        )
    return text


def _array(value: Any, name: str) -> list[Any]:
    if not isinstance(value, list):
        raise ManifestError(f"{name} must be an array")
    return value


def _text_list(value: Any, name: str) -> tuple[str, ...]:
    items = _array(value, name)
    result: list[str] = []
    for index, item in enumerate(items):
        result.append(_text(item, f"{name}[{index}]"))
    if len(set(result)) != len(result):
        raise ManifestError(f"{name} contains duplicates")
    return tuple(result)


def _guest_from_dict(value: Any) -> Guest:
    item = _exact_keys(
        value,
        {"abi", "profile", "elf_sha256", "build_id", "entry_off", "interp"},
        "guest",
    )
    interp = item["interp"]
    if interp is not None:
        interp = _text(interp, "guest.interp")
    return Guest(
        abi=_enum(item["abi"], "guest.abi", GUEST_ABIS),
        profile=_enum(item["profile"], "guest.profile", GUEST_PROFILES),
        elf_sha256=_hash32(item["elf_sha256"], "guest.elf_sha256"),
        build_id=_bytes(item["build_id"], "guest.build_id"),
        entry_off=_uint(item["entry_off"], "guest.entry_off", 64),
        interp=interp,
    )


def _host_from_dict(value: Any) -> Host:
    item = _exact_keys(
        value,
        {"arch", "triple", "cpu", "page_size", "va_bits", "features"},
        "host",
    )
    arch = _text(item["arch"], "host.arch")
    if arch != HOST_ARCH:
        raise ManifestError(f"host.arch must be {HOST_ARCH}, got {arch!r}")
    page_size = _uint(item["page_size"], "host.page_size", 32)
    if page_size == 0 or page_size & (page_size - 1):
        raise ManifestError("host.page_size must be a non-zero power of two")
    va_bits = _uint(item["va_bits"], "host.va_bits", 32)
    if not 1 <= va_bits <= 64:
        raise ManifestError("host.va_bits must be between 1 and 64")
    return Host(
        arch=arch,
        triple=_text(item["triple"], "host.triple"),
        cpu=_text(item["cpu"], "host.cpu"),
        page_size=page_size,
        va_bits=va_bits,
        features=_text_list(item["features"], "host.features"),
    )


def _toolchain_from_dict(value: Any) -> Toolchain:
    item = _exact_keys(value, {"llvm", "xir", "linker"}, "toolchain")
    return Toolchain(
        llvm=_text(item["llvm"], "toolchain.llvm"),
        xir=_uint(item["xir"], "toolchain.xir", 32),
        linker=_text(item["linker"], "toolchain.linker"),
    )


def _codegen_from_dict(value: Any) -> Codegen:
    item = _exact_keys(
        value,
        {
            "tso", "x87", "smc", "pc_map", "opt", "lowering", "pipeline",
            "guest_inline", "lse",
        },
        "codegen",
    )
    pc_map = _text(item["pc_map"], "codegen.pc_map")
    if pc_map != PC_MAP_MODE:
        raise ManifestError(
            f"codegen.pc_map must be {PC_MAP_MODE}, got {pc_map!r}"
        )
    return Codegen(
        tso=_enum(item["tso"], "codegen.tso", TSO_MODES),
        x87=_enum(item["x87"], "codegen.x87", X87_MODES),
        smc=_enum(item["smc"], "codegen.smc", SMC_MODES),
        pc_map=pc_map,
        opt=_text(item["opt"], "codegen.opt"),
        lowering=_uint(item["lowering"], "codegen.lowering", 32),
        pipeline=_text(item["pipeline"], "codegen.pipeline"),
        guest_inline=_enum(
            item["guest_inline"], "codegen.guest_inline", GUEST_INLINE_MODES
        ),
        lse=_bool(item["lse"], "codegen.lse"),
    )


def _unit_from_dict(value: Any, name: str) -> Unit:
    item = _exact_keys(
        value,
        {
            "key", "guest_off", "guest_size", "code_off", "code_len",
            "pcmap_off", "pcmap_len", "flags",
        },
        name,
    )
    unit = Unit(
        key=_hash32(item["key"], f"{name}.key"),
        guest_off=_uint(item["guest_off"], f"{name}.guest_off", 64),
        guest_size=_uint(item["guest_size"], f"{name}.guest_size", 32),
        code_off=_uint(item["code_off"], f"{name}.code_off", 64),
        code_len=_uint(item["code_len"], f"{name}.code_len", 32),
        pcmap_off=_uint(item["pcmap_off"], f"{name}.pcmap_off", 64),
        pcmap_len=_uint(item["pcmap_len"], f"{name}.pcmap_len", 32),
        flags=_uint(item["flags"], f"{name}.flags", 32),
    )
    if unit.guest_off + unit.guest_size >= (1 << 64):
        raise ManifestError(f"{name}.guest_off + guest_size overflows u64")
    if unit.code_off + unit.code_len >= (1 << 64):
        raise ManifestError(f"{name}.code_off + code_len overflows u64")
    if unit.pcmap_off + unit.pcmap_len >= (1 << 64):
        raise ManifestError(f"{name}.pcmap_off + pcmap_len overflows u64")
    return unit


def _rtapi_from_dict(value: Any) -> RtApi:
    item = _exact_keys(value, {"major", "minor"}, "rtapi")
    return RtApi(
        major=_uint(item["major"], "rtapi.major", 32),
        minor=_uint(item["minor"], "rtapi.minor", 32),
    )


def _pack_from_dict(value: Any) -> Pack:
    item = _exact_keys(
        value,
        {
            "profile_key", "profile_sha256", "pack_seed_hash", "seed_count",
            "matched", "skipped",
        },
        "pack",
    )
    pack = Pack(
        profile_key=_optional_hash32(item["profile_key"], "pack.profile_key"),
        profile_sha256=_optional_hash32(
            item["profile_sha256"], "pack.profile_sha256"
        ),
        pack_seed_hash=_optional_hash32(
            item["pack_seed_hash"], "pack.pack_seed_hash"
        ),
        seed_count=_uint(item["seed_count"], "pack.seed_count", 32),
        matched=_uint(item["matched"], "pack.matched", 32),
        skipped=_uint(item["skipped"], "pack.skipped", 32),
    )
    if pack.matched + pack.skipped > pack.seed_count:
        raise ManifestError(
            "pack.matched + pack.skipped exceeds pack.seed_count"
        )
    return pack


def manifest_from_dict(value: Any) -> ModuleManifest:
    item = _exact_keys(
        value,
        {
            "magic", "schema", "module_key", "module_sha256", "module_abi",
            "guest", "host", "toolchain", "codegen", "units",
            "pcmap_sha256", "spill_sha256", "hle_abi", "rtapi", "imports",
            "pack",
        },
        "manifest",
    )
    magic = _text(item["magic"], "magic")
    if magic != MAGIC:
        raise ManifestError(f"magic must be {MAGIC!r}, got {magic!r}")
    schema = _uint(item["schema"], "schema", 32)
    if schema != SCHEMA:
        raise ManifestError(f"unsupported manifest schema: {schema}")

    guest = _guest_from_dict(item["guest"])
    if guest.profile == "B" and guest.abi != "bionic-x86_64":
        raise ManifestError("guest.profile B requires guest.abi bionic-x86_64")

    units_raw = _array(item["units"], "units")
    units: list[Unit] = []
    previous: bytes | None = None
    for index, raw in enumerate(units_raw):
        unit = _unit_from_dict(raw, f"units[{index}]")
        if previous is not None and unit.key <= previous:
            raise ManifestError(
                "units must be sorted by key and keys must be unique"
            )
        previous = unit.key
        units.append(unit)

    if units and not any(
        unit.guest_size > 0
        and unit.guest_off <= guest.entry_off
        < unit.guest_off + unit.guest_size
        for unit in units
    ):
        raise ManifestError(
            "guest.entry_off is outside all unit guest ranges"
        )

    spill_sha256 = _hash32(item["spill_sha256"], "spill_sha256")
    if spill_sha256 != SPILL_SHA256_MVP:
        raise ManifestError(
            "schema 1 MVP requires spill_sha256 to be 32 zero bytes"
        )

    pack_raw = item["pack"]
    pack = None if pack_raw is None else _pack_from_dict(pack_raw)

    return ModuleManifest(
        module_key=_hash32(item["module_key"], "module_key"),
        module_sha256=_hash32(item["module_sha256"], "module_sha256"),
        module_abi=_uint(item["module_abi"], "module_abi", 32),
        guest=guest,
        host=_host_from_dict(item["host"]),
        toolchain=_toolchain_from_dict(item["toolchain"]),
        codegen=_codegen_from_dict(item["codegen"]),
        units=tuple(units),
        pcmap_sha256=_hash32(item["pcmap_sha256"], "pcmap_sha256"),
        spill_sha256=spill_sha256,
        hle_abi=_uint(item["hle_abi"], "hle_abi", 32),
        rtapi=_rtapi_from_dict(item["rtapi"]),
        imports=_text_list(item["imports"], "imports"),
        pack=pack,
    )


# ---------------------------------------------------------------------------
# Conversion and file helpers


def manifest_to_dict(manifest: ModuleManifest) -> dict[str, Any]:
    pack: dict[str, Any] | None = None
    if manifest.pack is not None:
        pack = {
            "profile_key": manifest.pack.profile_key,
            "profile_sha256": manifest.pack.profile_sha256,
            "pack_seed_hash": manifest.pack.pack_seed_hash,
            "seed_count": manifest.pack.seed_count,
            "matched": manifest.pack.matched,
            "skipped": manifest.pack.skipped,
        }
    return {
        "magic": MAGIC,
        "schema": SCHEMA,
        "module_key": manifest.module_key,
        "module_sha256": manifest.module_sha256,
        "module_abi": manifest.module_abi,
        "guest": {
            "abi": manifest.guest.abi,
            "profile": manifest.guest.profile,
            "elf_sha256": manifest.guest.elf_sha256,
            "build_id": manifest.guest.build_id,
            "entry_off": manifest.guest.entry_off,
            "interp": manifest.guest.interp,
        },
        "host": {
            "arch": manifest.host.arch,
            "triple": manifest.host.triple,
            "cpu": manifest.host.cpu,
            "page_size": manifest.host.page_size,
            "va_bits": manifest.host.va_bits,
            "features": list(manifest.host.features),
        },
        "toolchain": {
            "llvm": manifest.toolchain.llvm,
            "xir": manifest.toolchain.xir,
            "linker": manifest.toolchain.linker,
        },
        "codegen": {
            "tso": manifest.codegen.tso,
            "x87": manifest.codegen.x87,
            "smc": manifest.codegen.smc,
            "pc_map": manifest.codegen.pc_map,
            "opt": manifest.codegen.opt,
            "lowering": manifest.codegen.lowering,
            "pipeline": manifest.codegen.pipeline,
            "guest_inline": manifest.codegen.guest_inline,
            "lse": manifest.codegen.lse,
        },
        "units": [
            {
                "key": unit.key,
                "guest_off": unit.guest_off,
                "guest_size": unit.guest_size,
                "code_off": unit.code_off,
                "code_len": unit.code_len,
                "pcmap_off": unit.pcmap_off,
                "pcmap_len": unit.pcmap_len,
                "flags": unit.flags,
            }
            for unit in manifest.units
        ],
        "pcmap_sha256": manifest.pcmap_sha256,
        "spill_sha256": manifest.spill_sha256,
        "hle_abi": manifest.hle_abi,
        "rtapi": {
            "major": manifest.rtapi.major,
            "minor": manifest.rtapi.minor,
        },
        "imports": list(manifest.imports),
        "pack": pack,
    }


def manifest_to_cbor(manifest: ModuleManifest) -> bytes:
    value = manifest_to_dict(manifest)
    manifest_from_dict(value)
    return encode_canonical(value)


def manifest_from_cbor(data: bytes) -> ModuleManifest:
    return manifest_from_dict(decode_cbor(data))


def write_manifest(path: Path, manifest: ModuleManifest) -> None:
    path.write_bytes(manifest_to_cbor(manifest))


def load_manifest(path: Path) -> ModuleManifest:
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise ManifestError(f"cannot read manifest {path}: {exc}") from exc
    return manifest_from_cbor(data)


def sha256_file(path: Path) -> bytes:
    digest = hashlib.sha256()
    try:
        with path.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1 << 20), b""):
                digest.update(chunk)
    except OSError as exc:
        raise ManifestError(f"cannot read {path}: {exc}") from exc
    return digest.digest()


def verify_artifact_hashes(
    manifest: ModuleManifest,
    *,
    module: Path | None = None,
    pcmap: Path | None = None,
    guest_elf: Path | None = None,
) -> None:
    """Check manifest hashes against the artifacts they describe."""
    checks: list[tuple[str, Path, bytes]] = []
    if module is not None:
        checks.append(("module_sha256", module, manifest.module_sha256))
    if pcmap is not None:
        checks.append(("pcmap_sha256", pcmap, manifest.pcmap_sha256))
    if guest_elf is not None:
        checks.append(("guest.elf_sha256", guest_elf, manifest.guest.elf_sha256))
    for label, path, expected in checks:
        actual = sha256_file(path)
        if actual != expected:
            raise ManifestError(
                f"{label} mismatch for {path}: manifest {expected.hex()}, "
                f"file {actual.hex()}"
            )


def _json_bytes(value: bytes) -> dict[str, str]:
    return {"$bytes": value.hex()}


def manifest_to_json_dict(manifest: ModuleManifest) -> dict[str, Any]:
    pack: dict[str, Any] | None = None
    if manifest.pack is not None:
        pack = {
            "profile_key": (
                None if manifest.pack.profile_key is None
                else _json_bytes(manifest.pack.profile_key)
            ),
            "profile_sha256": (
                None if manifest.pack.profile_sha256 is None
                else _json_bytes(manifest.pack.profile_sha256)
            ),
            "pack_seed_hash": (
                None if manifest.pack.pack_seed_hash is None
                else _json_bytes(manifest.pack.pack_seed_hash)
            ),
            "seed_count": manifest.pack.seed_count,
            "matched": manifest.pack.matched,
            "skipped": manifest.pack.skipped,
        }
    return {
        "magic": MAGIC,
        "schema": SCHEMA,
        "module_key": _json_bytes(manifest.module_key),
        "module_sha256": _json_bytes(manifest.module_sha256),
        "module_abi": manifest.module_abi,
        "guest": {
            "abi": manifest.guest.abi,
            "profile": manifest.guest.profile,
            "elf_sha256": _json_bytes(manifest.guest.elf_sha256),
            "build_id": _json_bytes(manifest.guest.build_id),
            "entry_off": manifest.guest.entry_off,
            "interp": manifest.guest.interp,
        },
        "host": {
            "arch": manifest.host.arch,
            "triple": manifest.host.triple,
            "cpu": manifest.host.cpu,
            "page_size": manifest.host.page_size,
            "va_bits": manifest.host.va_bits,
            "features": list(manifest.host.features),
        },
        "toolchain": {
            "llvm": manifest.toolchain.llvm,
            "xir": manifest.toolchain.xir,
            "linker": manifest.toolchain.linker,
        },
        "codegen": {
            "tso": manifest.codegen.tso,
            "x87": manifest.codegen.x87,
            "smc": manifest.codegen.smc,
            "pc_map": manifest.codegen.pc_map,
            "opt": manifest.codegen.opt,
            "lowering": manifest.codegen.lowering,
            "pipeline": manifest.codegen.pipeline,
            "guest_inline": manifest.codegen.guest_inline,
            "lse": manifest.codegen.lse,
        },
        "units": [
            {
                "key": _json_bytes(unit.key),
                "guest_off": unit.guest_off,
                "guest_size": unit.guest_size,
                "code_off": unit.code_off,
                "code_len": unit.code_len,
                "pcmap_off": unit.pcmap_off,
                "pcmap_len": unit.pcmap_len,
                "flags": unit.flags,
            }
            for unit in manifest.units
        ],
        "pcmap_sha256": _json_bytes(manifest.pcmap_sha256),
        "spill_sha256": _json_bytes(manifest.spill_sha256),
        "hle_abi": manifest.hle_abi,
        "rtapi": {
            "major": manifest.rtapi.major,
            "minor": manifest.rtapi.minor,
        },
        "imports": list(manifest.imports),
        "pack": pack,
    }


def _json_object_pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ManifestError(f"duplicate JSON key: {key!r}")
        result[key] = value
    return result


def _json_to_value(value: Any, name: str) -> Any:
    if isinstance(value, dict):
        if "$bytes" in value:
            if set(value) != {"$bytes"}:
                raise ManifestError(f"{name} has extra keys beside $bytes")
            raw = value["$bytes"]
            if not isinstance(raw, str) or not HEX_RE.fullmatch(raw):
                raise ManifestError(f"{name}.$bytes must be a hex string")
            if len(raw) % 2 != 0:
                raise ManifestError(f"{name}.$bytes has an odd hex length")
            return bytes.fromhex(raw)
        return {
            key: _json_to_value(item, f"{name}.{key}")
            for key, item in value.items()
        }
    if isinstance(value, list):
        return [
            _json_to_value(item, f"{name}[{index}]")
            for index, item in enumerate(value)
        ]
    return value


def manifest_from_json_dict(value: Any) -> ModuleManifest:
    return manifest_from_dict(_json_to_value(value, "manifest"))


# ---------------------------------------------------------------------------
# Self-test


def _sample_manifest() -> ModuleManifest:
    return ModuleManifest(
        module_key=b"\x01" * 32,
        module_sha256=b"\x02" * 32,
        module_abi=1,
        guest=Guest(
            abi="bionic-x86_64",
            profile="B",
            elf_sha256=b"\x03" * 32,
            build_id=b"\x04\x05\x06\x07",
            entry_off=0x1000,
            interp="/system/bin/linker64",
        ),
        host=Host(
            arch="aarch64",
            triple="aarch64-linux-android",
            cpu="generic",
            page_size=4096,
            va_bits=39,
            features=("neon", "crc"),
        ),
        toolchain=Toolchain(llvm="clang 19", xir=1, linker="lld 19"),
        codegen=Codegen(
            tso="tso",
            x87="f80",
            smc="full",
            pc_map="dwarf+block",
            opt="-O2",
            lowering=1,
            pipeline="default<O2>",
            guest_inline="never",
            lse=True,
        ),
        units=(
            Unit(
                key=b"\x10" * 32,
                guest_off=0,
                guest_size=0x1000,
                code_off=0x1000,
                code_len=0x200,
                pcmap_off=0x2000,
                pcmap_len=0x40,
                flags=0,
            ),
            Unit(
                key=b"\x20" * 32,
                guest_off=0x1000,
                guest_size=0x1000,
                code_off=0x1200,
                code_len=0x200,
                pcmap_off=0x2040,
                pcmap_len=0x40,
                flags=1,
            ),
        ),
        pcmap_sha256=b"\x06" * 32,
        spill_sha256=bytes(32),
        hle_abi=1,
        rtapi=RtApi(major=1, minor=0),
        imports=("libc.so", "libm.so"),
        pack=Pack(
            profile_key=b"\x07" * 32,
            profile_sha256=b"\x08" * 32,
            pack_seed_hash=b"\x09" * 32,
            seed_count=10,
            matched=8,
            skipped=2,
        ),
    )


def _check(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def _expect_raises(
    error_types: type[BaseException] | tuple[type[BaseException], ...],
    callback: Callable[[], Any],
    message: str,
) -> None:
    try:
        callback()
    except error_types:
        return
    except BaseException as exc:  # noqa: BLE001 - report the wrong failure
        raise AssertionError(
            f"{message}: wrong exception {type(exc).__name__}: {exc}"
        ) from exc
    raise AssertionError(f"{message}: no exception raised")


def _test_cbor_roundtrip() -> None:
    values = [
        0,
        23,
        24,
        255,
        256,
        65535,
        65536,
        0xFFFFFFFF,
        0x100000000,
        0xFFFFFFFFFFFFFFFF,
        -1,
        -24,
        -25,
        -(1 << 64),
        b"",
        b"\x00\xff",
        "",
        "hello",
        [],
        [1, 2, 3],
        {},
        {"a": 1},
        True,
        False,
        None,
        {"a": [1, {"b": b"x"}], "c": None},
    ]
    for value in values:
        encoded = encode_canonical(value)
        decoded = decode_cbor(encoded)
        _check(decoded == value, f"CBOR roundtrip failed for {value!r}")

    _check(
        encode_canonical({"b": 1, "a": 2})
        == encode_canonical({"a": 2, "b": 1}),
        "map insertion order changed deterministic CBOR",
    )
    _check(
        encode_canonical({"a": 1}) == b"\xa1\x61a\x01",
        "unexpected encoding for a one-key text map",
    )
    _check(
        decode_cbor(b"\x18\x17") == 23,
        "non-minimal integer encoding was not decoded",
    )

    _expect_raises(
        CBORError,
        lambda: encode_canonical({1: 2}),
        "non-text map key was accepted by the encoder",
    )
    _expect_raises(
        CBORError,
        lambda: encode_canonical(1.5),
        "float was accepted by the encoder",
    )
    _expect_raises(
        CBORError,
        lambda: encode_canonical({1, 2}),
        "set was accepted by the encoder",
    )
    _expect_raises(
        CBORError,
        lambda: encode_canonical(1 << 64),
        "oversized positive integer was accepted",
    )
    _expect_raises(
        CBORError,
        lambda: encode_canonical(-(1 << 64) - 1),
        "oversized negative integer was accepted",
    )


def _test_cbor_rejections() -> None:
    cases: list[tuple[bytes, str]] = [
        (b"", "empty CBOR input"),
        (b"\x18", "truncated integer"),
        (b"\x9f\xff", "indefinite array"),
        (b"\x5f\xff", "indefinite byte string"),
        (b"\x7f\xff", "indefinite text string"),
        (b"\xbf\xff", "indefinite map"),
        (b"\xc0\x00", "tag"),
        (b"\xf9\x3c\x00", "half float"),
        (b"\xfa\x3f\x80\x00\x00", "single float"),
        (b"\xfb\x3f\xf0\x00\x00\x00\x00\x00\x00", "double float"),
        (b"\xf7", "undefined simple value"),
        (b"\xff", "break outside indefinite value"),
        (b"\x00\x00", "trailing byte"),
        (b"\xa2\x61a\x01\x61a\x02", "duplicate map key"),
        (b"\xa1\x01\x02", "non-text map key"),
        (b"\x61\xff", "invalid UTF-8 text"),
        (b"\x9b\x00\x00\x00\x00\x00\x00\x00\x02", "truncated array"),
        (b"\xbb\x00\x00\x00\x00\x00\x00\x00\x02", "truncated map"),
    ]
    for data, label in cases:
        _expect_raises(
            CBORError,
            lambda data=data: decode_cbor(data),
            f"CBOR decoder accepted {label}",
        )


def _test_manifest_roundtrip() -> None:
    manifest = _sample_manifest()
    data = manifest_to_cbor(manifest)
    decoded = manifest_from_cbor(data)
    _check(decoded == manifest, "CBOR manifest roundtrip changed the value")
    _check(
        manifest_to_cbor(decoded) == data,
        "CBOR manifest roundtrip is not byte-stable",
    )

    json_value = manifest_to_json_dict(manifest)
    json_roundtrip = manifest_from_json_dict(
        json.loads(json.dumps(json_value))
    )
    _check(
        json_roundtrip == manifest,
        "debug JSON manifest roundtrip changed the value",
    )

    _check(
        manifest_from_dict(manifest_to_dict(manifest)) == manifest,
        "manifest dict roundtrip changed the value",
    )

    null_pack = replace(manifest, pack=None)
    _check(
        manifest_from_cbor(manifest_to_cbor(null_pack)) == null_pack,
        "null pack manifest roundtrip failed",
    )
    _expect_raises(
        ManifestError,
        lambda: manifest_to_cbor(
            replace(manifest, spill_sha256=b"\x01" * 32)
        ),
        "invalid manifest was written",
    )

    profile_a = replace(
        manifest,
        guest=replace(manifest.guest, abi="glibc-x86_64", profile="A"),
    )
    _check(
        manifest_from_dict(manifest_to_dict(profile_a)) == profile_a,
        "profile A with glibc was rejected",
    )

    musl_a = replace(
        manifest,
        guest=replace(manifest.guest, abi="musl-x86_64", profile="A"),
    )
    _check(
        manifest_from_dict(manifest_to_dict(musl_a)) == musl_a,
        "profile A with musl was rejected",
    )

    _expect_raises(
        ManifestError,
        lambda: manifest_from_json_dict({"$bytes": "0"}),
        "odd-length JSON byte string was accepted",
    )
    _expect_raises(
        ManifestError,
        lambda: manifest_from_json_dict({"$bytes": "zz"}),
        "non-hex JSON byte string was accepted",
    )
    _expect_raises(
        ManifestError,
        lambda: manifest_from_json_dict({"$bytes": "00", "x": 1}),
        "JSON byte object with an extra key was accepted",
    )
    _expect_raises(
        ManifestError,
        lambda: json.loads(
            '{"a": 1, "a": 2}',
            object_pairs_hook=_json_object_pairs,
        ),
        "duplicate JSON key was accepted",
    )


def _test_artifact_hashes() -> None:
    base = _sample_manifest()
    with tempfile.TemporaryDirectory(prefix="xra_module_manifest_") as temporary:
        root = Path(temporary)
        module = root / "module.so"
        pcmap = root / "pcmap.bin"
        guest = root / "guest.elf"
        module.write_bytes(b"module")
        pcmap.write_bytes(b"pcmap")
        guest.write_bytes(b"guest")
        manifest = replace(
            base,
            module_sha256=hashlib.sha256(b"module").digest(),
            pcmap_sha256=hashlib.sha256(b"pcmap").digest(),
            guest=replace(
                base.guest,
                elf_sha256=hashlib.sha256(b"guest").digest(),
            ),
        )
        verify_artifact_hashes(
            manifest, module=module, pcmap=pcmap, guest_elf=guest
        )
        verify_artifact_hashes(manifest)
        _expect_raises(
            ManifestError,
            lambda: verify_artifact_hashes(
                replace(manifest, module_sha256=b"\x00" * 32),
                module=module,
            ),
            "module_sha256 mismatch was accepted",
        )
        _expect_raises(
            ManifestError,
            lambda: verify_artifact_hashes(
                replace(manifest, pcmap_sha256=b"\x00" * 32),
                pcmap=pcmap,
            ),
            "pcmap_sha256 mismatch was accepted",
        )
        _expect_raises(
            ManifestError,
            lambda: verify_artifact_hashes(
                replace(
                    manifest,
                    guest=replace(manifest.guest, elf_sha256=b"\x00" * 32),
                ),
                guest_elf=guest,
            ),
            "guest.elf_sha256 mismatch was accepted",
        )
        _expect_raises(
            ManifestError,
            lambda: verify_artifact_hashes(
                manifest, module=root / "missing.so"
            ),
            "missing module artifact was accepted",
        )


def _test_manifest_rejections() -> None:
    base = manifest_to_dict(_sample_manifest())

    def reject(label: str, mutate: Callable[[dict[str, Any]], None]) -> None:
        payload = copy.deepcopy(base)
        mutate(payload)
        _expect_raises(
            ManifestError,
            lambda payload=payload: manifest_from_dict(payload),
            f"manifest accepted {label}",
        )
        encoded = encode_canonical(payload)
        _expect_raises(
            ManifestError,
            lambda encoded=encoded: manifest_from_cbor(encoded),
            f"CBOR manifest accepted {label}",
        )

    reject("an extra top-level key", lambda p: p.__setitem__("extra", 1))
    reject("a missing top-level key", lambda p: p.pop("module_key"))
    reject("wrong magic", lambda p: p.__setitem__("magic", "X86AOTM2"))
    reject("wrong schema", lambda p: p.__setitem__("schema", 2))
    reject("short module_key", lambda p: p.__setitem__("module_key", b"x" * 31))
    reject("long module_sha256", lambda p: p.__setitem__(
        "module_sha256", b"x" * 33))
    reject("negative module_abi", lambda p: p.__setitem__("module_abi", -1))
    reject("oversized module_abi", lambda p: p.__setitem__(
        "module_abi", 1 << 32))

    reject("guest extra key", lambda p: p["guest"].__setitem__("extra", 1))
    reject("guest missing key", lambda p: p["guest"].pop("abi"))
    reject("unknown guest abi", lambda p: p["guest"].__setitem__(
        "abi", "linux-x86_64"))
    reject("profile S", lambda p: p["guest"].__setitem__("profile", "S"))
    reject("profile B with glibc", lambda p: p["guest"].update(
        {"profile": "B", "abi": "glibc-x86_64"}))
    reject("short elf_sha256", lambda p: p["guest"].__setitem__(
        "elf_sha256", b"x" * 31))
    reject("text build_id", lambda p: p["guest"].__setitem__(
        "build_id", "deadbeef"))
    reject("negative entry_off", lambda p: p["guest"].__setitem__(
        "entry_off", -1))
    reject("entry outside all units", lambda p: p["guest"].__setitem__(
        "entry_off", 0x3000))
    reject("empty interp", lambda p: p["guest"].__setitem__("interp", ""))
    surrogate = copy.deepcopy(base)
    surrogate["guest"]["interp"] = "\ud800"
    _expect_raises(
        ManifestError,
        lambda: manifest_from_dict(surrogate),
        "surrogate text was accepted",
    )

    reject("non-aarch64 host", lambda p: p["host"].__setitem__(
        "arch", "x86_64"))
    reject("empty host triple", lambda p: p["host"].__setitem__("triple", ""))
    reject("zero page size", lambda p: p["host"].__setitem__("page_size", 0))
    reject("non-power-of-two page size", lambda p: p["host"].__setitem__(
        "page_size", 3000))
    reject("zero va_bits", lambda p: p["host"].__setitem__("va_bits", 0))
    reject("va_bits above 64", lambda p: p["host"].__setitem__("va_bits", 65))
    reject("duplicate host feature", lambda p: p["host"].__setitem__(
        "features", ["neon", "neon"]))
    reject("non-text host feature", lambda p: p["host"].__setitem__(
        "features", ["neon", 1]))

    reject("empty llvm version", lambda p: p["toolchain"].__setitem__(
        "llvm", ""))
    reject("negative xir version", lambda p: p["toolchain"].__setitem__(
        "xir", -1))
    reject("empty linker version", lambda p: p["toolchain"].__setitem__(
        "linker", ""))

    reject("unknown tso mode", lambda p: p["codegen"].__setitem__(
        "tso", "partial"))
    reject("unknown x87 mode", lambda p: p["codegen"].__setitem__(
        "x87", "f32"))
    reject("unknown smc mode", lambda p: p["codegen"].__setitem__(
        "smc", "partial"))
    reject("unknown pc_map mode", lambda p: p["codegen"].__setitem__(
        "pc_map", "dwarf"))
    reject("empty opt string", lambda p: p["codegen"].__setitem__("opt", ""))
    reject("negative lowering", lambda p: p["codegen"].__setitem__(
        "lowering", -1))
    reject("empty pipeline", lambda p: p["codegen"].__setitem__(
        "pipeline", ""))
    reject("unknown guest_inline", lambda p: p["codegen"].__setitem__(
        "guest_inline", "always"))
    reject("integer lse", lambda p: p["codegen"].__setitem__("lse", 1))

    reject("unit extra key", lambda p: p["units"][0].__setitem__("extra", 1))
    reject("unit missing key", lambda p: p["units"][0].pop("flags"))
    reject("short unit key", lambda p: p["units"][0].__setitem__(
        "key", b"x" * 31))
    reject("unsorted units", lambda p: p["units"].reverse())
    reject("duplicate unit key", lambda p: p["units"][1].__setitem__(
        "key", p["units"][0]["key"]))
    reject("guest range overflow", lambda p: p["units"][0].update(
        {"guest_off": (1 << 64) - 1, "guest_size": 2}))
    reject("guest range ending at u64 boundary", lambda p: p["units"][0].update(
        {"guest_off": (1 << 64) - 1, "guest_size": 1}))
    reject("code range overflow", lambda p: p["units"][0].update(
        {"code_off": (1 << 64) - 1, "code_len": 2}))
    reject("pcmap range overflow", lambda p: p["units"][0].update(
        {"pcmap_off": (1 << 64) - 1, "pcmap_len": 2}))
    reject("negative unit flags", lambda p: p["units"][0].__setitem__(
        "flags", -1))

    reject("short pcmap_sha256", lambda p: p.__setitem__(
        "pcmap_sha256", b"x" * 31))
    reject("short spill_sha256", lambda p: p.__setitem__(
        "spill_sha256", b"x" * 31))
    reject("non-zero MVP spill_sha256", lambda p: p.__setitem__(
        "spill_sha256", b"\x01" * 32))
    reject("negative hle_abi", lambda p: p.__setitem__("hle_abi", -1))
    reject("rtapi missing minor", lambda p: p["rtapi"].pop("minor"))
    reject("negative rtapi major", lambda p: p["rtapi"].__setitem__(
        "major", -1))
    reject("duplicate import", lambda p: p.__setitem__(
        "imports", ["libc.so", "libc.so"]))
    reject("non-text import", lambda p: p.__setitem__(
        "imports", ["libc.so", 1]))

    reject("pack extra key", lambda p: p["pack"].__setitem__("extra", 1))
    reject("short pack profile_key", lambda p: p["pack"].__setitem__(
        "profile_key", b"x" * 31))
    reject("negative pack seed_count", lambda p: p["pack"].__setitem__(
        "seed_count", -1))
    reject("pack count overflow", lambda p: p["pack"].update(
        {"seed_count": 10, "matched": 9, "skipped": 2}))
    reject("non-map pack", lambda p: p.__setitem__("pack", 1))

    _expect_raises(
        ManifestError,
        lambda: manifest_from_dict([]),
        "non-map top-level manifest was accepted",
    )
    _expect_raises(
        CBORError,
        lambda: manifest_from_cbor(b""),
        "empty CBOR manifest was accepted",
    )
    _expect_raises(
        ManifestError,
        lambda: manifest_from_cbor(b"\x00"),
        "non-map CBOR manifest was accepted",
    )
    _expect_raises(
        CBORError,
        lambda: manifest_from_cbor(manifest_to_cbor(_sample_manifest()) + b"\x00"),
        "trailing byte after a CBOR manifest was accepted",
    )


def run_self_test() -> None:
    _test_cbor_roundtrip()
    _test_cbor_rejections()
    _test_manifest_roundtrip()
    _test_artifact_hashes()
    _test_manifest_rejections()
    print(
        "PASS: module manifest codec and schema-1 validator self-test "
        "(CBOR, JSON view, artifact hashes, schema negatives, "
        "fail-closed limits)"
    )


# ---------------------------------------------------------------------------
# CLI


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, help="CBOR manifest to validate")
    parser.add_argument(
        "--from-json",
        type=Path,
        help="read the debug JSON view and write a CBOR manifest",
    )
    parser.add_argument("--out", type=Path, help="output path with --from-json")
    parser.add_argument("--dump", action="store_true",
                        help="print the debug JSON view of --input")
    parser.add_argument("--verify-module", type=Path,
                        help="verify module_sha256 against this file")
    parser.add_argument("--verify-pcmap", type=Path,
                        help="verify pcmap_sha256 against this file")
    parser.add_argument("--verify-guest", type=Path,
                        help="verify guest.elf_sha256 against this file")
    parser.add_argument("--self-test", action="store_true",
                        help="run the built-in codec/schema checks")
    args = parser.parse_args(argv)

    verify_paths = (args.verify_module, args.verify_pcmap, args.verify_guest)
    if args.self_test:
        if (
            args.input is not None
            or args.from_json is not None
            or any(path is not None for path in verify_paths)
        ):
            parser.error(
                "--self-test cannot be combined with manifest input or "
                "artifact verification"
            )
        try:
            run_self_test()
        except AssertionError as exc:
            print(f"FAIL: {exc}")
            return 1
        return 0

    if args.from_json is not None:
        if args.input is not None:
            parser.error("use either --input or --from-json, not both")
        if any(path is not None for path in verify_paths):
            parser.error("--verify-* is only valid with --input")
        if args.out is None:
            parser.error("--from-json requires --out")
        try:
            value = json.loads(
                args.from_json.read_text(encoding="utf-8"),
                object_pairs_hook=_json_object_pairs,
            )
            manifest = manifest_from_json_dict(value)
            args.out.parent.mkdir(parents=True, exist_ok=True)
            write_manifest(args.out, manifest)
        except (
            OSError,
            UnicodeError,
            json.JSONDecodeError,
            ManifestError,
            CBORError,
        ) as exc:
            print(f"FAIL: {exc}")
            return 1
        print(
            f"PASS: {args.from_json} -> {args.out}: schema {SCHEMA}, "
            f"{len(manifest.units)} unit(s), {len(manifest.imports)} import(s)"
        )
        return 0

    if args.input is None:
        parser.error("--input, --from-json or --self-test is required")
    if args.out is not None:
        parser.error("--out is only valid with --from-json")
    try:
        manifest = load_manifest(args.input)
        verify_artifact_hashes(
            manifest,
            module=args.verify_module,
            pcmap=args.verify_pcmap,
            guest_elf=args.verify_guest,
        )
    except (OSError, ManifestError, CBORError) as exc:
        print(f"FAIL: {exc}")
        return 1
    print(
        f"PASS: {args.input}: schema {SCHEMA}, {len(manifest.units)} unit(s), "
        f"{len(manifest.imports)} import(s), "
        f"{'pack' if manifest.pack is not None else 'no pack'}"
    )
    verified = [
        label
        for label, path in (
            ("module", args.verify_module),
            ("pcmap", args.verify_pcmap),
            ("guest", args.verify_guest),
        )
        if path is not None
    ]
    if verified:
        print(f"PASS: artifact hashes match: {', '.join(verified)}")
    if args.dump:
        print(json.dumps(
            manifest_to_json_dict(manifest), indent=2, sort_keys=True
        ))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Smoke-check `--obj-out` against the real segment helper and raw output.

The fixtures are minimal far16/segment PE32 images.  The product emitter
writes an ET_REL AArch64 object with `R_AARCH64_CALL26` records for the external
segment helpers.  This script compiles the real
`src/backend/a64/segment_adjust.cpp` object with the NDK clang (or accepts an
already-built AArch64 helper object with `--helper-object`), links both
objects, extracts the program prefix of `.text`, and checks:

  * the program object's `.text` size equals the raw `--bin-out` size;
  * every non-`bl` word matches the raw image byte for byte;
  * every `bl` target maps to the same helper symbol, or to the same local
    offset after subtracting the raw text base;
  * the object has exactly the expected 4-byte-aligned `R_AARCH64_CALL26`
    records, with the expected symbols and the same offsets as the raw
    external `bl` sites;
  * the linked ELF has no unresolved `R_AARCH64_*` relocations;
  * publishing the generated `module_config.json` produces a validated cache
    entry whose entry candidate and pc-map lookups agree with the manifest.

With `--emitter-manifest`, the emitter must also write its schema-1
`--manifest-out` sidecar; the script requires it to equal the manifest built
from the object before linking.  The emitter must be built from a source
revision that supports `--manifest-out`.

This is development tooling, not a product build.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.dont_write_bytecode = True

import bin_out_resolve_diff as raw_smoke  # noqa: E402
import link_manifest as link_driver  # noqa: E402
import module_cache as cache_codec  # noqa: E402
import module_link as module_assembler  # noqa: E402
import module_manifest as module_codec  # noqa: E402
import unit_object as unit_codec  # noqa: E402

TREE = HERE.parents[2]
SEGMENT_CPP = TREE / "src" / "backend" / "a64" / "segment_adjust.cpp"
SEGMENT_H = TREE / "src" / "backend" / "a64" / "segment_adjust.h"

CODE_VA = raw_smoke.CODE_VA
TEXT_BASE = raw_smoke.TEXT_BASE
HELPER_A = raw_smoke.HELPER_A
HELPER_B = raw_smoke.HELPER_B


def host_tag() -> str:
    if sys.platform == "win32":
        return "windows-x86_64"
    if sys.platform == "darwin":
        return "darwin-x86_64"
    return "linux-x86_64"


def tool_name(name: str) -> str:
    return f"{name}.exe" if sys.platform == "win32" else name


def version_key(path: Path) -> tuple[int, ...]:
    parts = re.findall(r"\d+", path.name)
    return tuple(int(part) for part in parts)


def ndk_roots() -> list[Path]:
    roots: list[Path] = []
    for variable in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "ANDROID_NDK"):
        value = os.environ.get(variable)
        if value:
            roots.append(Path(value))
    for candidate in (
        Path(r"E:\Android\Sdk\ndk"),
        Path.home() / "Android" / "Sdk" / "ndk",
        Path("/opt/android-sdk/ndk"),
        Path("/usr/local/lib/android/sdk/ndk"),
    ):
        if candidate.is_dir():
            roots.append(candidate)
    return roots


def ndk_bin_dir(ndk: Path) -> Path | None:
    prebuilt = ndk / "toolchains" / "llvm" / "prebuilt" / host_tag() / "bin"
    return prebuilt if prebuilt.is_dir() else None


def find_ndk(explicit: Path | None) -> Path:
    candidates: list[Path] = []
    if explicit is not None:
        candidates.append(explicit)
    for root in ndk_roots():
        if ndk_bin_dir(root) is not None:
            candidates.append(root)
            continue
        if root.is_dir():
            candidates.extend(sorted(
                (child for child in root.iterdir() if child.is_dir()),
                key=version_key,
                reverse=True,
            ))
    for candidate in candidates:
        if ndk_bin_dir(candidate) is not None:
            return candidate
    raise SystemExit(
        "cannot find an Android NDK with toolchains/llvm/prebuilt/"
        f"{host_tag()}/bin; pass --ndk or set ANDROID_NDK_HOME"
    )


def ndk_tools(ndk: Path) -> dict[str, Path]:
    bin_dir = ndk_bin_dir(ndk)
    if bin_dir is None:
        raise SystemExit(f"missing NDK bin directory: {ndk}")
    names = {
        "clang": tool_name("clang"),
        "objcopy": tool_name("llvm-objcopy"),
        "readobj": tool_name("llvm-readobj"),
    }
    tools = {key: bin_dir / name for key, name in names.items()}
    for key, path in tools.items():
        if not path.is_file():
            raise SystemExit(f"missing NDK {key}: {path}")
    return tools


def cxx_include(ndk: Path) -> Path:
    path = (
        ndk / "toolchains" / "llvm" / "prebuilt" / host_tag()
        / "sysroot" / "usr" / "include" / "c++" / "v1"
    )
    if not path.is_dir():
        raise SystemExit(f"missing NDK libc++ headers: {path}")
    return path


def run_checked(cmd: list[str], what: str) -> subprocess.CompletedProcess[str]:
    completed = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if completed.returncode != 0:
        raise RuntimeError(
            f"{what} failed ({completed.returncode})\n"
            f"{completed.stdout}\n{completed.stderr}"
        )
    return completed


def require(condition: bool, message: str) -> None:
    if condition:
        return
    print(f"FAIL: {message}")
    raise SystemExit(1)


def decode_bl(word: int, site: int, base: int) -> int:
    immediate = word & 0x03FFFFFF
    if immediate & 0x02000000:
        immediate -= 0x04000000
    return base + site + (immediate << 2)


def read_word(data: bytes, offset: int) -> int:
    return int.from_bytes(data[offset:offset + 4], "little")


def compile_helper(ndk: Path, work: Path) -> Path:
    helper = work / "segment_adjust.o"
    cmd = [
        str(ndk_tools(ndk)["clang"]),
        "--target=aarch64-linux-gnu",
        "-std=c++17",
        "-O2",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-pic",
        "-fno-asynchronous-unwind-tables",
        "-fno-unwind-tables",
        "-ffreestanding",
        "-isystem", str(cxx_include(ndk)),
        "-c",
        "-I", str(TREE / "src"),
        "-o", str(helper),
        str(SEGMENT_CPP),
    ]
    run_checked(cmd, "helper compile")
    return helper


def make_far_indirect_call_code() -> bytes:
    code = bytearray(0x100)
    code[0:7] = bytes.fromhex("66ff1d20100000")
    code[7] = 0xC3
    code[8:10] = bytes.fromhex("66cb")
    code[0x20:0x24] = bytes.fromhex("08101b00")
    return bytes(code)


def make_spanning_pe(code: bytes) -> bytes:
    """One .text section at RVA 0x1000 covering the whole buffer."""
    headers = 0x400
    virtual_size = max(len(code), 0x1000)
    virtual_size = (virtual_size + 0xFFF) & ~0xFFF
    raw_size = (len(code) + 0x1FF) & ~0x1FF
    buf = bytearray(headers + raw_size)
    buf[0:2] = b"MZ"
    raw_smoke.put32(buf, 0x3C, 0x40)
    raw_smoke.put32(buf, 0x40, 0x00004550)
    raw_smoke.put16(buf, 0x44, 0x014C)
    raw_smoke.put16(buf, 0x46, 1)
    raw_smoke.put16(buf, 0x54, 224)
    opt = 0x58
    raw_smoke.put16(buf, opt, 0x010B)
    raw_smoke.put32(buf, opt + 16, 0x1000)
    raw_smoke.put32(buf, opt + 28, 0)
    raw_smoke.put32(buf, opt + 56, (CODE_VA + virtual_size + 0xFFF) & ~0xFFF)
    raw_smoke.put32(buf, opt + 60, headers)
    raw_smoke.put16(buf, opt + 68, 3)
    sec = opt + 224
    buf[sec:sec + 5] = b".text"
    raw_smoke.put32(buf, sec + 8, virtual_size)
    raw_smoke.put32(buf, sec + 12, CODE_VA)
    raw_smoke.put32(buf, sec + 16, raw_size)
    raw_smoke.put32(buf, sec + 20, headers)
    raw_smoke.put32(buf, sec + 36, 0x60000020)
    buf[headers:headers + len(code)] = code
    return bytes(buf)


def make_mixed_far_code() -> bytes:
    code = bytearray(0x100)
    code[0:6] = bytes.fromhex("669a08101b00")
    code[6:8] = b"\x90\x90"
    code[8:15] = bytes.fromhex("0fb20520100000")
    code[15] = 0xC3
    code[0x20:0x24] = bytes.fromhex("08101b00")
    return bytes(code)


def make_far_jmp_code() -> bytes:
    code = bytearray(0x100)
    code[0:6] = bytes.fromhex("66ea08101b00")
    code[6] = 0x90
    code[7] = 0x90
    code[8] = 0xC3
    return bytes(code)


def make_far_indirect_jmp_code() -> bytes:
    code = bytearray(0x100)
    code[0:7] = bytes.fromhex("66ff2d20100000")
    code[7] = 0x90
    code[8] = 0xC3
    code[0x20:0x24] = bytes.fromhex("08101b00")
    return bytes(code)


def make_high_far_jmp_code() -> bytes:
    code = bytearray(0xF000)
    code[0] = 0xC3
    code[0xEFFA:0xF000] = bytes.fromhex("66ea00101b00")
    return bytes(code)


def make_retf_imm_code() -> bytes:
    code = bytearray(0x100)
    code[0:4] = bytes.fromhex("66ca0400")
    return bytes(code)


def make_lss_code() -> bytes:
    code = bytearray(0x100)
    code[0:7] = bytes.fromhex("0fb20520100000")
    code[7] = 0xC3
    code[0x20:0x24] = bytes.fromhex("08101b00")
    return bytes(code)


def cases() -> list[dict]:
    return [
        {
            "name": "far16_call",
            "code": raw_smoke.CODE,
            "entry": CODE_VA,
            "description": "direct far call/retf fixture",
            "expected_external": 3,
            "expected_local": 1,
            "expected_symbols": {"x86aot_segment_load"},
        },
        {
            "name": "far16_indirect_call",
            "code": make_far_indirect_call_code(),
            "entry": 0x1008,
            "description": "far call through m16:16 at 0x1020",
            "expected_external": 2,
            "expected_local": 1,
            "expected_symbols": {"x86aot_segment_load"},
        },
        {
            "name": "far16_mixed",
            "code": make_mixed_far_code(),
            "entry": CODE_VA,
            "description": "direct far call followed by LSS using both helpers",
            "expected_external": 3,
            "expected_local": 1,
            "expected_symbols": {
                "x86aot_segment_load",
                "x86aot_segment_load_far",
            },
        },
        {
            "name": "far16_jmp",
            "code": make_far_jmp_code(),
            "entry": 0x1008,
            "description": "direct far jmp 0x001b:0x1008",
            "expected_external": 1,
            "expected_local": 0,
            "expected_symbols": {"x86aot_segment_load"},
        },
        {
            "name": "far16_indirect_jmp",
            "code": make_far_indirect_jmp_code(),
            "entry": 0x1008,
            "description": "far jmp through m16:16 at 0x1020",
            "expected_external": 1,
            "expected_local": 0,
            "expected_symbols": {"x86aot_segment_load"},
        },
        {
            "name": "far16_retf_imm",
            "code": make_retf_imm_code(),
            "entry": CODE_VA,
            "description": "16-bit far return with 4-byte immediate cleanup",
            "expected_external": 1,
            "expected_local": 0,
            "expected_symbols": {"x86aot_segment_load"},
        },
        {
            "name": "far16_high_jmp",
            "code": make_high_far_jmp_code(),
            "entry": 0xFFFA,
            "description": "far jmp at 0xFFFA across the 64 KiB boundary",
            "expected_external": 1,
            "expected_local": 0,
            "expected_symbols": {"x86aot_segment_load"},
        },
        {
            "name": "lss_far_pointer",
            "code": make_lss_code(),
            "entry": CODE_VA,
            "description": "LSS eax, m16:32 at 0x1020",
            "expected_external": 1,
            "expected_local": 0,
            "expected_symbols": {"x86aot_segment_load_far"},
        },
    ]


def emit_case(
    emitter: Path,
    work: Path,
    case: dict,
    emitter_manifest: bool,
) -> tuple[Path, Path, Path | None]:
    name = case["name"]
    code = case["code"]
    pe = work / f"{name}.exe"
    asm = work / f"{name}.s"
    obj = work / f"{name}.o"
    raw = work / f"{name}.bin"
    manifest = work / f"{name}.emitter.link.json"
    pe.write_bytes(
        make_spanning_pe(code) if len(code) > 0x1000 else raw_smoke.make_pe(code)
    )

    base = [
        "--image", str(pe),
        "--va", hex(CODE_VA),
        "--size", str(len(code)),
        "--out", str(asm),
        "--program",
        "--entry", hex(case["entry"]),
    ]
    object_command = [str(emitter), *base, "--obj-out", str(obj)]
    if emitter_manifest:
        object_command += ["--manifest-out", str(manifest)]
    run_checked(object_command, f"{name}: object emission")
    run_checked(
        [
            str(emitter), *base,
            "--bin-out", str(raw),
            "--bin-base", hex(TEXT_BASE),
            "--reloc", f"x86aot_segment_load:{hex(HELPER_A)}",
            "--reloc", f"x86aot_segment_load_far:{hex(HELPER_B)}",
        ],
        f"{name}: raw emission",
    )
    return obj, raw, manifest if emitter_manifest else None


def check_case(
    emitter: Path,
    tools: dict[str, Path],
    work: Path,
    helper: Path,
    case: dict,
    emitter_manifest: bool,
) -> tuple[int, int, int, int]:
    name = case["name"]
    obj, raw, emitted_manifest = emit_case(
        emitter, work, case, emitter_manifest
    )

    program_bin = work / f"{name}_program.bin"
    run_checked(
        [
            str(tools["objcopy"]),
            "-O", "binary",
            "--only-section=.text",
            str(obj),
            str(program_bin),
        ],
        f"{name}: program .text extraction",
    )
    program_bytes = program_bin.read_bytes()
    require(
        len(program_bytes) % 4 == 0,
        f"{name}: program .text size is not a multiple of 4",
    )

    object_relocs = run_checked(
        [str(tools["readobj"]), "-r", str(obj)],
        f"{name}: object relocations",
    )
    relocations: list[tuple[int, str, str]] = []
    for line in object_relocs.stdout.splitlines():
        match = re.search(
            r"(0x[0-9A-Fa-f]+)\s+(R_AARCH64_\w+)\s+(\S+)", line)
        if match:
            relocations.append((
                int(match.group(1), 16),
                match.group(2),
                match.group(3),
            ))
    require(
        len(relocations) == case["expected_external"],
        f"{name}: expected {case['expected_external']} object relocations, "
        f"got {len(relocations)}",
    )
    require(
        all(kind == "R_AARCH64_CALL26" for _, kind, _ in relocations),
        f"{name}: object has a non-CALL26 relocation: {relocations}",
    )
    require(
        {symbol for _, _, symbol in relocations}
        == set(case["expected_symbols"]),
        f"{name}: object relocation symbols "
        f"{sorted({symbol for _, _, symbol in relocations})} do not match "
        f"{sorted(case['expected_symbols'])}",
    )
    require(
        len({offset for offset, _, _ in relocations}) == len(relocations),
        f"{name}: duplicate object relocation offsets",
    )
    for offset, _, _ in relocations:
        require(
            offset % 4 == 0,
            f"{name}: object relocation offset is unaligned: {offset:#x}",
        )
        require(
            offset + 4 <= len(program_bytes),
            f"{name}: object relocation offset {offset:#x} is outside "
            f"the {len(program_bytes):#x}-byte program .text",
        )
    reloc_by_offset = {
        offset: symbol for offset, _, symbol in relocations
    }

    expected_manifest = link_driver.build_manifest(
        module=name,
        text_size=len(program_bytes),
        entry=0,
        relocations=[
            link_driver.Relocation(offset, symbol, kind)
            for offset, kind, symbol in relocations
        ],
    )
    python_manifest_path = work / f"{name}.link.json"
    link_driver.write_manifest(python_manifest_path, expected_manifest)
    if emitter_manifest:
        require(
            emitted_manifest is not None,
            f"{name}: emitter did not return a manifest path",
        )
        actual_manifest = link_driver.load_manifest(emitted_manifest)
        require(
            actual_manifest == expected_manifest,
            f"{name}: emitter --manifest-out differs from the "
            "object-derived manifest",
        )
        manifest_path = emitted_manifest
        print(
            f"PASS: {name}: emitter --manifest-out matches the "
            "object-derived manifest"
        )
    else:
        manifest_path = python_manifest_path

    elf = work / f"{name}_linked.elf"
    result = link_driver.link(
        manifest_path,
        obj,
        [helper],
        text_base=0,
        output=elf,
        cc=tools["clang"],
        readobj=tools["readobj"],
        objcopy=tools["objcopy"],
    )
    linked_bin = result.binary

    raw_bytes = raw.read_bytes()
    linked_bytes = linked_bin.read_bytes()
    require(
        len(program_bytes) == len(raw_bytes),
        f"{name}: program .text is {len(program_bytes)} bytes, "
        f"raw is {len(raw_bytes)}",
    )
    require(
        len(linked_bytes) >= len(program_bytes),
        f"{name}: linked .text is shorter than the program prefix",
    )
    require(len(raw_bytes) % 4 == 0, f"{name}: raw size is not a multiple of 4")

    symbols = result.symbols
    for symbol in ("x86aot_segment_load", "x86aot_segment_load_far"):
        require(symbol in symbols, f"{name}: linked ELF has no {symbol} symbol")

    external = 0
    local = 0
    used_symbols: set[str] = set()
    external_offsets: set[int] = set()
    for offset in range(0, len(raw_bytes), 4):
        raw_word = read_word(raw_bytes, offset)
        linked_word = read_word(linked_bytes, offset)
        raw_is_bl = (raw_word & 0xFC000000) == 0x94000000
        linked_is_bl = (linked_word & 0xFC000000) == 0x94000000
        require(
            raw_is_bl == linked_is_bl,
            f"{name}: BL classification differs at {offset:#x}",
        )
        if not raw_is_bl:
            require(
                raw_word == linked_word,
                f"{name}: non-BL word differs at {offset:#x}: "
                f"{raw_word:#010x} != {linked_word:#010x}",
            )
            continue

        raw_target = decode_bl(raw_word, offset, TEXT_BASE)
        linked_target = decode_bl(linked_word, offset, 0)
        if raw_target in (HELPER_A, HELPER_B):
            symbol = (
                "x86aot_segment_load"
                if raw_target == HELPER_A
                else "x86aot_segment_load_far"
            )
            require(
                linked_target == symbols[symbol],
                f"{name}: BL at {offset:#x} targets {linked_target:#x}, "
                f"expected {symbol} at {symbols[symbol]:#x}",
            )
            require(
                reloc_by_offset.get(offset) == symbol,
                f"{name}: raw external BL at {offset:#x} targets {symbol}, "
                f"but the object relocation is "
                f"{reloc_by_offset.get(offset)!r}",
            )
            used_symbols.add(symbol)
            external_offsets.add(offset)
            external += 1
        elif TEXT_BASE <= raw_target < TEXT_BASE + len(raw_bytes):
            require(
                linked_target == raw_target - TEXT_BASE,
                f"{name}: local BL at {offset:#x} targets "
                f"{linked_target:#x}, expected {raw_target - TEXT_BASE:#x}",
            )
            local += 1
        else:
            require(
                False,
                f"{name}: raw BL at {offset:#x} targets neither helper "
                f"nor local text: {raw_target:#x}",
            )

    require(
        set(reloc_by_offset) == external_offsets,
        f"{name}: object relocation offsets {sorted(reloc_by_offset)} do not "
        f"match the raw external BL sites {sorted(external_offsets)}",
    )
    require(
        external == case["expected_external"],
        f"{name}: expected {case['expected_external']} external BL sites, "
        f"got {external}",
    )
    require(
        local == case["expected_local"],
        f"{name}: expected {case['expected_local']} local BL sites, "
        f"got {local}",
    )
    require(
        used_symbols == set(case["expected_symbols"]),
        f"{name}: expected helper symbols {sorted(case['expected_symbols'])}, "
        f"got {sorted(used_symbols)}",
    )
    return (
        external,
        local,
        len(program_bytes),
        len(linked_bytes),
        obj,
        manifest_path,
    )


def check_manifest_rejections(
    work: Path,
    tools: dict[str, Path],
    helper: Path,
    name: str,
    manifest_path: Path,
) -> None:
    obj = work / f"{name}.o"
    valid = json.loads(manifest_path.read_text(encoding="utf-8"))

    def reject(payload: dict, label: str) -> None:
        path = work / f"bad_{label}.json"
        path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        try:
            link_driver.load_manifest(path)
        except link_driver.ManifestError:
            return
        require(False, f"manifest {label} was accepted")

    reject({**valid, "schema": 2}, "schema")
    reject({**valid, "kind": "other"}, "kind")
    reject({**valid, "module": "../bad"}, "module")
    reject({**valid, "text_size": valid["text_size"] + 2}, "text_size_align")
    reject({**valid, "entry": valid["text_size"]}, "entry")
    reject({**valid, "symbols": list(reversed(valid["symbols"]))},
           "symbols_order")
    reject({**valid, "symbols": valid["symbols"] + [valid["symbols"][0]]},
           "symbols_duplicate")
    reject({**valid, "extra": 1}, "extra_key")

    relocations = [dict(item) for item in valid["relocations"]]
    bad = {**valid, "relocations": [dict(item) for item in relocations]}
    bad["relocations"][0]["offset"] += 1
    reject(bad, "relocation_align")

    bad = {**valid, "relocations": [dict(item) for item in relocations]}
    bad["relocations"][0]["type"] = "R_AARCH64_ABS64"
    reject(bad, "relocation_type")

    bad = {**valid, "relocations": [dict(item) for item in relocations]}
    bad["relocations"][0]["symbol"] = "missing_symbol"
    reject(bad, "relocation_symbol")

    bad = {**valid, "relocations": [dict(item) for item in relocations]}
    bad["relocations"][0]["offset"] = valid["text_size"]
    reject(bad, "relocation_range")

    bad = {**valid, "relocations": [dict(item) for item in relocations]}
    bad["relocations"].append(dict(relocations[0]))
    reject(bad, "relocation_duplicate")

    duplicate_path = work / "bad_duplicate_key.json"
    duplicate_text = json.dumps(valid)
    duplicate_path.write_text(
        duplicate_text[:-1] + ', "schema": 1}',
        encoding="utf-8",
    )
    try:
        link_driver.load_manifest(duplicate_path)
    except link_driver.ManifestError:
        pass
    else:
        require(False, "duplicate JSON key was accepted")

    mismatch_path = work / "bad_object_size.json"
    mismatch_path.write_text(
        json.dumps({**valid, "text_size": valid["text_size"] + 4}),
        encoding="utf-8",
    )
    try:
        link_driver.link(
            mismatch_path,
            obj,
            [helper],
            text_base=0,
            output=work / "bad_object_size.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        )
    except (link_driver.ManifestError, link_driver.LinkError):
        pass
    else:
        require(False, "manifest/object size mismatch was accepted")

    try:
        link_driver.link(
            manifest_path,
            obj,
            [],
            text_base=0,
            output=work / "bad_missing_symbol.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        )
    except link_driver.LinkError:
        pass
    else:
        require(False, "link without the helper was accepted")
    print("PASS: link manifest validation and unresolved-symbol link fail closed")


def check_multi_unit_link(
    tools: dict[str, Path],
    work: Path,
    helper: Path,
    results: dict[str, tuple[Path, Path, int]],
) -> None:
    names = ("far16_call", "far16_mixed")
    units = [(results[name][0], results[name][1]) for name in names]
    output = work / "multi_fixture_linked.elf"
    result = link_driver.link_units(
        units,
        [helper],
        module="multi_fixture",
        text_base=0,
        output=output,
        cc=tools["clang"],
        readobj=tools["readobj"],
        objcopy=tools["objcopy"],
    )
    require(
        len(result.units) == len(names),
        f"multi-unit link returned {len(result.units)} units, "
        f"expected {len(names)}",
    )
    expected_off = 0
    for name, unit in zip(names, result.units):
        require(
            unit.code_off == expected_off,
            f"multi-unit {name}: code_off {unit.code_off:#x}, "
            f"expected {expected_off:#x}",
        )
        require(
            unit.code_len == results[name][2],
            f"multi-unit {name}: code_len {unit.code_len:#x}, "
            f"expected {results[name][2]:#x}",
        )
        expected_off += unit.code_len
    require(
        result.unit_text_size == expected_off,
        f"multi-unit total text {result.unit_text_size:#x}, "
        f"expected {expected_off:#x}",
    )
    require(result.entry_va == 0, f"multi-unit entry {result.entry_va:#x}, expected 0")

    linked = result.binary.read_bytes()
    require(
        len(linked) >= expected_off,
        f"multi-unit linked .text is {len(linked)} bytes, "
        f"shorter than {expected_off}",
    )
    for name, unit in zip(names, result.units):
        raw = (work / f"{name}.bin").read_bytes()
        require(
            len(raw) == unit.code_len,
            f"multi-unit {name}: raw image is {len(raw)} bytes, "
            f"unit is {unit.code_len}",
        )
        linked_unit = linked[unit.code_off:unit.code_off + unit.code_len]
        for offset in range(0, len(raw), 4):
            raw_word = read_word(raw, offset)
            linked_word = read_word(linked_unit, offset)
            if (raw_word & 0xFC000000) == 0x94000000:
                require(
                    (linked_word & 0xFC000000) == 0x94000000,
                    f"multi-unit {name}: linked word at {offset:#x} is not "
                    f"a BL: {linked_word:#010x}",
                )
            else:
                require(
                    raw_word == linked_word,
                    f"multi-unit {name}: non-BL word differs at "
                    f"{offset:#x}: {raw_word:#010x} != {linked_word:#010x}",
                )

    report = json.loads(result.report.read_text(encoding="utf-8"))
    require(
        report["kind"] == "x86aot-multi-link-report",
        f"multi-unit report kind is {report['kind']!r}",
    )
    require(report["module"] == "multi_fixture", "multi-unit report module")
    require(report["entry"] == 0, "multi-unit report entry")
    require(
        report["unit_text_size"] == expected_off,
        "multi-unit report unit_text_size",
    )
    require(
        report["linked_text_size"] == len(linked),
        "multi-unit report linked_text_size",
    )
    require(
        report["linked_text_sha256"] == hashlib.sha256(linked).hexdigest(),
        "multi-unit report linked_text_sha256",
    )
    require(
        len(report["units"]) == len(names),
        "multi-unit report unit count",
    )
    for index, (name, unit) in enumerate(zip(names, result.units)):
        item = report["units"][index]
        require(item["object"] == f"{name}.o", f"multi-unit report object {index}")
        require(item["code_off"] == unit.code_off, f"multi-unit report off {index}")
        require(item["code_len"] == unit.code_len, f"multi-unit report len {index}")
        require(item["entry_off"] == unit.entry_off, f"multi-unit report entry {index}")
        require(
            item["object_text_sha256"] == unit.object_text_sha256.hex(),
            f"multi-unit report hash {index}",
        )

    def expect_failure(label: str, callable_) -> None:
        try:
            callable_()
        except (link_driver.ManifestError, link_driver.LinkError):
            return
        require(False, f"multi-unit {label} was accepted")

    expect_failure(
        "empty unit list",
        lambda: link_driver.link_units(
            [],
            [helper],
            module="multi_fixture",
            text_base=0,
            output=work / "multi_empty.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        ),
    )
    expect_failure(
        "manifest/object mismatch",
        lambda: link_driver.link_units(
            [(units[0][0], units[1][1])],
            [helper],
            module="multi_fixture",
            text_base=0,
            output=work / "multi_mismatch.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        ),
    )
    expect_failure(
        "duplicate unit object",
        lambda: link_driver.link_units(
            [(units[0][0], units[0][1]), (units[1][0], units[0][1])],
            [helper],
            module="multi_fixture",
            text_base=0,
            output=work / "multi_duplicate.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        ),
    )
    expect_failure(
        "invalid module name",
        lambda: link_driver.link_units(
            units,
            [helper],
            module="../bad",
            text_base=0,
            output=work / "multi_bad_module.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        ),
    )
    expect_failure(
        "missing helper",
        lambda: link_driver.link_units(
            units,
            [],
            module="multi_fixture",
            text_base=0,
            output=work / "multi_missing_helper.elf",
            cc=tools["clang"],
            readobj=tools["readobj"],
            objcopy=tools["objcopy"],
        ),
    )
    print(
        f"PASS: multi-unit link: {len(names)} units, {expected_off} program "
        f"bytes, {len(linked)} linked text bytes; unit slices match the raw "
        "images and all BLs remain linked"
    )
    print("PASS: multi-unit negative cases fail closed")


def check_unit_objects(
    work: Path,
    fixtures: list[dict],
    results: dict[str, tuple[Path, Path, int]],
) -> int:
    total = 0
    last_encoded = b""
    for case in fixtures:
        name = case["name"]
        _, obj, program_size = results[name]
        object_bytes = obj.read_bytes()
        require(
            unit_codec.elf_text_size(object_bytes) == program_size,
            f"{name}: Unit object ELF .text size does not match the object",
        )
        guest_off = case["entry"]
        guest_size = 0x100
        require(
            guest_off + guest_size <= 0x100000000,
            f"{name}: guest range exceeds the 32-bit guest",
        )
        guest_bytes = bytes(
            (index * 37 + 11) & 0xFF for index in range(guest_size)
        )
        pc_map = unit_codec.PcMap(
            flags=unit_codec.PC_MAP_UNIT_RELATIVE,
            entries=(
                unit_codec.PcMapEntry(
                    host_start=0,
                    host_end=program_size,
                    pc_index=1,
                    flags=unit_codec.PC_FAULTABLE,
                ),
            ),
            pc_table=(0, guest_off),
        )
        meta = unit_codec.UnitMeta(
            leaders=(guest_off,),
            pc_map=pc_map,
            flags=0,
        )
        unit = unit_codec.UnitObject(
            unit_key=hashlib.sha256(
                b"x86aot-unit-dev-v1"
                + name.encode("ascii")
                + object_bytes
            ).digest(),
            codegen_abi=unit_codec.CODEGEN_ABI,
            guest_off=guest_off,
            guest_size=guest_size,
            guest_bytes_sha256=hashlib.sha256(guest_bytes).digest(),
            object_bytes=object_bytes,
            object_text_size=program_size,
            meta=meta,
        )
        encoded = unit_codec.encode_unit_object(unit)
        decoded = unit_codec.decode_unit_object(
            encoded,
            guest_bytes=guest_bytes,
        )
        require(
            decoded.object_bytes == object_bytes,
            f"{name}: Unit object embedded object differs",
        )
        require(
            decoded.object_text_size == program_size,
            f"{name}: Unit object .text size differs",
        )
        require(
            decoded.meta == meta,
            f"{name}: Unit object meta differs",
        )
        require(
            decoded.unit_key == unit.unit_key,
            f"{name}: Unit object key differs",
        )
        require(
            decoded.guest_off == guest_off,
            f"{name}: Unit object guest_off differs",
        )
        require(
            unit_codec.encode_unit_object(decoded) == encoded,
            f"{name}: Unit object byte round-trip differs",
        )
        expected_size = (
            unit_codec.HEADER_SIZE
            + len(object_bytes)
            + len(unit_codec.encode_meta(meta))
            + unit_codec.TRAILER_SIZE
        )
        require(
            len(encoded) == expected_size,
            f"{name}: Unit object size {len(encoded)} != {expected_size}",
        )
        (work / f"{name}.unit").write_bytes(encoded)
        last_encoded = encoded
        total += len(encoded)
        print(
            f"PASS: {name}: Unit object {len(encoded)} bytes; object .text "
            f"{program_size} bytes, pc-map 1 entry"
        )

    bad = bytearray(last_encoded)
    bad[-1] ^= 1
    try:
        unit_codec.decode_unit_object(bytes(bad))
    except unit_codec.UnitObjectError:
        pass
    else:
        require(False, "Unit object trailer mismatch was accepted")
    print("PASS: Unit object trailer mismatch fails closed")
    return total


def check_module_manifest(
    work: Path,
    results: dict[str, tuple[Path, Path, int]],
) -> tuple[int, int]:
    names = ("far16_call", "far16_mixed")
    for name in names:
        require(
            (work / f"{name}.unit").is_file(),
            f"{name}: Unit object is missing",
        )
    report = work / "multi_fixture_linked.link.json"
    module = work / "multi_fixture_linked.elf"
    require(report.is_file(), "multi-unit link report is missing")
    require(module.is_file(), "multi-unit linked ELF is missing")
    guest = work / "guest.elf"
    guest.write_bytes(b"x86aot development guest\n")

    manifest = module_codec.manifest_to_json_dict(
        module_codec._sample_manifest()
    )
    manifest["module_key"] = {"$bytes": (b"\x5a" * 32).hex()}
    manifest["module_sha256"] = {"$bytes": bytes(32).hex()}
    manifest["guest"]["elf_sha256"] = {"$bytes": bytes(32).hex()}
    manifest["units"] = []
    manifest["pcmap_sha256"] = {"$bytes": bytes(32).hex()}
    manifest["spill_sha256"] = {"$bytes": bytes(32).hex()}
    manifest["pack"] = None
    config = {
        "schema": module_assembler.SCHEMA,
        "kind": module_assembler.KIND,
        "manifest": manifest,
        "link_report": report.name,
        "module": module.name,
        "guest_elf": guest.name,
        "units": [f"{name}.unit" for name in names],
        "pcmap_out": "pcmap.bin",
        "manifest_out": "manifest.cbor",
    }
    config_path = work / "module_config.json"
    config_path.write_text(
        json.dumps(config, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    assembled = module_assembler.assemble_module(config_path)
    require(
        len(assembled.manifest.units) == len(names),
        "module manifest unit count",
    )
    require(
        len(assembled.pcmap_bytes) == 88,
        "module pc-map size",
    )
    pc_map = unit_codec.parse_pc_map_blob(
        assembled.pcmap_bytes,
        2664,
    )
    require(
        [entry.flags for entry in pc_map.entries]
        == [unit_codec.PC_FAULTABLE, unit_codec.PC_FAULTABLE,
            unit_codec.PC_NONE],
        "module pc-map entry flags",
    )
    require(
        [entry.pc_index for entry in pc_map.entries] == [1, 2, 0],
        "module pc-map pc_index",
    )
    require(
        len(pc_map.pc_table) == 3 and pc_map.pc_table[0] == 0,
        "module pc-table",
    )
    by_code_off = {
        unit.code_off: unit for unit in assembled.manifest.units
    }
    call = by_code_off.get(0)
    mixed = by_code_off.get(results["far16_call"][2])
    require(call is not None, "module manifest has no far16_call unit")
    require(mixed is not None, "module manifest has no far16_mixed unit")
    require(
        call.code_len == results["far16_call"][2],
        "module manifest far16_call code_len",
    )
    require(
        mixed.code_len == results["far16_mixed"][2],
        "module manifest far16_mixed code_len",
    )
    require(
        call.pcmap_off == 16 and call.pcmap_len == 16,
        "module manifest far16_call pcmap slice",
    )
    require(
        mixed.pcmap_off == 32 and mixed.pcmap_len == 16,
        "module manifest far16_mixed pcmap slice",
    )
    require(
        assembled.manifest.module_sha256
        == hashlib.sha256(module.read_bytes()).digest(),
        "module manifest module hash",
    )
    require(
        assembled.manifest.pcmap_sha256
        == hashlib.sha256(assembled.pcmap_bytes).digest(),
        "module manifest pcmap hash",
    )
    require(
        assembled.manifest.guest.elf_sha256
        == hashlib.sha256(guest.read_bytes()).digest(),
        "module manifest guest hash",
    )
    loaded = module_codec.load_manifest(work / "manifest.cbor")
    require(loaded == assembled.manifest, "module manifest reload")
    module_codec.verify_artifact_hashes(
        loaded,
        module=module,
        pcmap=work / "pcmap.bin",
        guest_elf=guest,
    )

    cache_root = Path(tempfile.mkdtemp(prefix="cache_e2e_", dir=work))
    cached = cache_codec.publish(config_path, cache_root)
    require(cached.manifest == assembled.manifest, "cache manifest mismatch")
    require(cached.module_bytes == module.read_bytes(), "cache module mismatch")
    require(len(cached.index) == len(assembled.manifest.units), "cache unit count")
    require(
        cached.complete.entry_unit_key == assembled.entry_unit.unit.unit_key,
        "cache entry unit mismatch",
    )
    scan = cache_codec.scan_cache_root(cache_root)
    require(
        len(scan.caches) == 1 and not scan.skipped,
        "cache root scan",
    )
    candidates = cache_codec.entry_candidates(
        cached, unit_key=cached.complete.entry_unit_key
    )
    require(len(candidates) == 1, "cache entry candidate count")
    host = cache_codec.lookup_host_pc(cached, candidates[0])
    require(
        host is not None
        and host.guest_pc == cached.manifest.guest.entry_off,
        "cache entry host lookup",
    )
    guest_hits = cache_codec.lookup_guest_pc(
        cached,
        cached.manifest.guest.entry_off,
        unit_key=cached.complete.entry_unit_key,
    )
    require(
        len(guest_hits) == 1 and guest_hits[0].host_start == candidates[0],
        "cache entry guest lookup",
    )
    print(
        f"PASS: cache publish: {len(cached.index)} units, "
        f"{len(cached.text_bytes)} text bytes, entry host {candidates[0]:#x}"
    )

    bad_report = json.loads(report.read_text(encoding="utf-8"))
    bad_report["units"][0]["object_text_sha256"] = bytes(32).hex()
    bad_report_path = work / "bad_multi_fixture.link.json"
    bad_report_path.write_text(
        json.dumps(bad_report, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    bad_config = dict(config)
    bad_config["link_report"] = bad_report_path.name
    bad_config["pcmap_out"] = "bad_pcmap.bin"
    bad_config["manifest_out"] = "bad_manifest.cbor"
    bad_config_path = work / "bad_module_config.json"
    bad_config_path.write_text(
        json.dumps(bad_config, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    try:
        module_assembler.assemble_module(bad_config_path)
    except module_assembler.ModuleLinkError:
        pass
    else:
        require(False, "module manifest accepted a mismatched unit hash")
    print(
        f"PASS: module manifest: {len(assembled.pcmap_bytes)} pcmap bytes, "
        f"{len(assembled.manifest_bytes)} manifest bytes; artifacts verified"
    )
    print("PASS: module manifest rejects a mismatched unit hash")
    return len(assembled.pcmap_bytes), len(assembled.manifest_bytes)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emitter", type=Path, help="path to x86aot_s1emit")
    parser.add_argument("--ndk", type=Path, help="Android NDK root")
    parser.add_argument("--work-dir", type=Path, help="keep artifacts here")
    parser.add_argument(
        "--helper-object",
        type=Path,
        help="prebuilt AArch64 segment_adjust.o; skips compiling the helper source",
    )
    parser.add_argument(
        "--emitter-manifest",
        action="store_true",
        help="require the emitter's --manifest-out sidecar "
             "(requires an emitter built with --manifest-out)",
    )
    args = parser.parse_args()

    emitter = args.emitter or raw_smoke.default_emitter()
    require(emitter.is_file(), f"emitter not found: {emitter}")
    if args.helper_object is None:
        require(SEGMENT_CPP.is_file(), f"helper source not found: {SEGMENT_CPP}")
        require(SEGMENT_H.is_file(), f"helper header not found: {SEGMENT_H}")
    else:
        require(
            args.helper_object.is_file(),
            f"helper object not found: {args.helper_object}",
        )
        unit_codec.elf_text(args.helper_object.read_bytes())

    ndk = find_ndk(args.ndk)
    tools = ndk_tools(ndk)

    context = None
    if args.work_dir is not None:
        work = args.work_dir
        work.mkdir(parents=True, exist_ok=True)
    else:
        context = tempfile.TemporaryDirectory(prefix="xra_object_link_")
        work = Path(context.name)

    if args.helper_object is None:
        helper = compile_helper(ndk, work)
        print(f"PASS: helper source {SEGMENT_CPP}")
    else:
        helper = args.helper_object
        print(f"PASS: helper object {helper}")
    print(f"PASS: emitter {emitter}")
    print(f"PASS: NDK {ndk}")
    print(
        "PASS: manifest source: "
        + (
            "emitter --manifest-out"
            if args.emitter_manifest
            else "object-derived Python builder"
        )
    )

    fixtures = cases()
    results: dict[str, tuple[Path, Path, int]] = {}
    for case in fixtures:
        (
            external,
            local,
            program_size,
            linked_size,
            obj,
            manifest_path,
        ) = check_case(
            emitter, tools, work, helper, case, args.emitter_manifest,
        )
        results[case["name"]] = (manifest_path, obj, program_size)
        print(
            f"PASS: {case['name']}: {external} external and {local} local "
            f"BL sites; object .text {program_size} bytes, linked .text "
            f"{linked_size} bytes"
        )

    check_multi_unit_link(tools, work, helper, results)
    unit_bytes = check_unit_objects(work, fixtures, results)
    print(
        f"PASS: {len(fixtures)} Unit objects round-trip, "
        f"{unit_bytes} total bytes"
    )
    check_module_manifest(work, results)

    manifest_case = next(
        case for case in fixtures if len(case["expected_symbols"]) > 1
    )
    manifest_name = manifest_case["name"]
    manifest_path = results[manifest_name][0]
    check_manifest_rejections(
        work, tools, helper, manifest_name, manifest_path
    )
    print(f"PASS: {len(fixtures)} link fixtures; all non-BL words match the "
          "raw image and every BL target is resolved")
    if args.work_dir is not None:
        print(f"artifacts: {work}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

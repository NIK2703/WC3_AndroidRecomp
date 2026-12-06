#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Smoke-check standalone `--bin-out` external relocation resolution.

The fixture is a minimal PE32 image whose far16 call lowers to four AArch64
`bl` sites: three calls to the `x86aot_segment_load` helper and one local
direct call.  The emitter must patch the external sites from `--reloc` or
`--reloc-file` in both directions and leave the local call in range, then
reject a missing or duplicate symbol, a malformed or unreadable relocation
file, an unaligned base or target, an address overflow and an out-of-range
displacement without writing a successful image.

This is development tooling, not product code.  It uses the canonical
`build/ci_local` emitter when present and falls back to `build/dev`.
"""

from __future__ import annotations

import argparse
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TREE = Path(__file__).resolve().parents[2]
CODE_VA = 0x1000
TEXT_BASE = 0x200000000
HELPER_A = 0x207000000
HELPER_B = 0x207001000
CODE = bytes.fromhex("669a08101b00909066cb")


def put16(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<H", buf, offset, value)


def put32(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<I", buf, offset, value)


def make_pe(code: bytes) -> bytes:
    buf = bytearray(0x800)
    buf[0:2] = b"MZ"
    put32(buf, 0x3C, 0x40)
    put32(buf, 0x40, 0x00004550)
    put16(buf, 0x44, 0x014C)
    put16(buf, 0x46, 1)
    put16(buf, 0x54, 224)
    opt = 0x58
    put16(buf, opt, 0x010B)
    put32(buf, opt + 16, 0x1000)
    put32(buf, opt + 28, 0)
    put32(buf, opt + 56, 0x2000)
    put32(buf, opt + 60, 0x400)
    put16(buf, opt + 68, 3)
    sec = opt + 224
    buf[sec:sec + 5] = b".text"
    put32(buf, sec + 8, 0x1000)
    put32(buf, sec + 12, 0x1000)
    put32(buf, sec + 16, 0x400)
    put32(buf, sec + 20, 0x400)
    put32(buf, sec + 36, 0x60000020)
    buf[0x400:0x400 + len(code)] = code
    return bytes(buf)


def read_word(data: bytes, offset: int) -> int:
    return int.from_bytes(data[offset:offset + 4], "little")


def bl_sites(binary: bytes, base: int) -> list[tuple[int, int]]:
    sites: list[tuple[int, int]] = []
    for index in range(0, len(binary), 4):
        word = read_word(binary, index)
        if (word & 0xFC000000) != 0x94000000:
            continue
        immediate = word & 0x03FFFFFF
        if immediate & 0x02000000:
            immediate -= 0x04000000
        sites.append((index, base + index + (immediate << 2)))
    return sites


def bl_targets(binary: bytes, base: int) -> list[int]:
    return [target for _, target in bl_sites(binary, base)]


def default_emitter() -> Path:
    suffix = ".exe" if sys.platform == "win32" else ""
    for build in ("ci_local", "dev", "release"):
        candidate = TREE / "build" / build / "src" / f"x86aot_s1emit{suffix}"
        if candidate.is_file():
            return candidate
    return TREE / "build" / "ci_local" / "src" / f"x86aot_s1emit{suffix}"


def run_emitter(emitter: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(emitter), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def require(
    condition: bool,
    message: str,
    completed: subprocess.CompletedProcess[str] | None = None,
) -> None:
    if condition:
        return
    print(f"FAIL: {message}")
    if completed is not None:
        if completed.stdout:
            print(completed.stdout)
        if completed.stderr:
            print(completed.stderr)
    raise SystemExit(1)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emitter", type=Path, help="path to x86aot_s1emit")
    parser.add_argument(
        "--work-dir", type=Path, help="keep artifacts in this directory"
    )
    args = parser.parse_args()

    emitter = args.emitter or default_emitter()
    require(emitter.is_file(), f"emitter not found: {emitter}")

    work_context = None
    if args.work_dir is not None:
        work = args.work_dir
        work.mkdir(parents=True, exist_ok=True)
    else:
        work_context = tempfile.TemporaryDirectory(prefix="xra_bin_out_")
        work = Path(work_context.name)

    pe = work / "far16_call.exe"
    asm = work / "far16_call.s"
    raw = work / "far16_call.bin"
    pe.write_bytes(make_pe(CODE))

    base = [
        "--image", str(pe),
        "--va", hex(CODE_VA),
        "--size", str(len(CODE)),
        "--out", str(asm),
        "--program",
        "--entry", hex(CODE_VA),
    ]
    relocs = [
        "--reloc", f"x86aot_segment_load:{hex(HELPER_A)}",
        "--reloc", f"x86aot_segment_load_far:{hex(HELPER_B)}",
    ]

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        *relocs,
    ])
    require(completed.returncode == 0, "resolved --bin-out failed", completed)

    text = asm.read_text(encoding="utf-8")
    bl_lines = [line.strip() for line in text.splitlines()
                if line.strip().startswith("bl ")]
    require(len(bl_lines) == 4, f"expected 4 bl lines, got {len(bl_lines)}")

    binary = raw.read_bytes()
    require(len(binary) % 4 == 0, f"raw size is not a multiple of 4: {len(binary)}")
    targets = bl_targets(binary, TEXT_BASE)

    require(len(targets) == 4, f"expected 4 bl targets, got {len(targets)}: {targets}")
    require(targets.count(HELPER_A) == 3,
            f"expected 3 helper targets, got {targets}")
    local = [target for target in targets if target != HELPER_A]
    require(len(local) == 1, f"expected one local target, got {targets}")
    require(TEXT_BASE <= local[0] < TEXT_BASE + len(binary),
            f"local target is outside the raw image: {local[0]:#x}")
    require((local[0] & 3) == 0, f"local target is unaligned: {local[0]:#x}")

    sites = bl_sites(binary, TEXT_BASE)
    external_sites = [offset for offset, target in sites if target == HELPER_A]
    require(len(external_sites) == 3,
            f"expected 3 external bl sites, got {external_sites}")
    first_site = external_sites[0]
    last_site = external_sites[-1]
    first_site_va = TEXT_BASE + first_site
    last_site_va = TEXT_BASE + last_site

    forward_boundary = work / "far16_call_forward_boundary.bin"
    forward_target = first_site_va + 0x07FFFFFC
    completed = run_emitter(emitter, base + [
        "--bin-out", str(forward_boundary),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(forward_target)}",
    ])
    require(completed.returncode == 0,
            "forward boundary --reloc failed", completed)
    forward_data = forward_boundary.read_bytes()
    require(bl_targets(forward_data, TEXT_BASE).count(forward_target) == 3,
            "forward boundary did not resolve all external bl sites")
    require(read_word(forward_data, first_site) == 0x95FFFFFF,
            "forward boundary encoded the wrong immediate")

    backward_boundary = work / "far16_call_backward_boundary.bin"
    backward_target = last_site_va - 0x08000000
    completed = run_emitter(emitter, base + [
        "--bin-out", str(backward_boundary),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(backward_target)}",
    ])
    require(completed.returncode == 0,
            "backward boundary --reloc failed", completed)
    backward_data = backward_boundary.read_bytes()
    require(bl_targets(backward_data, TEXT_BASE).count(backward_target) == 3,
            "backward boundary did not resolve all external bl sites")
    require(read_word(backward_data, last_site) == 0x96000000,
            "backward boundary encoded the wrong immediate")

    backward = TEXT_BASE - 0x1000
    raw_back = work / "far16_call_back.bin"
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw_back),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(backward)}",
    ])
    require(completed.returncode == 0, "backward --reloc failed", completed)
    back_targets = bl_targets(raw_back.read_bytes(), TEXT_BASE)
    require(len(back_targets) == 4,
            f"expected 4 backward bl targets, got {back_targets}")
    require(back_targets.count(backward) == 3,
            f"expected 3 backward helper targets, got {back_targets}")
    require(len([target for target in back_targets if target != backward]) == 1,
            f"expected one backward local target, got {back_targets}")

    reloc_file = work / "relocs.txt"
    reloc_file.write_text(
        "# external segment helpers\n"
        f"x86aot_segment_load:{hex(HELPER_A)}\n"
        "\n"
        f"x86aot_segment_load_far:{hex(HELPER_B)}  # inline comment\n",
        encoding="utf-8",
    )
    raw_file = work / "far16_call_file.bin"
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw_file),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(reloc_file),
    ])
    require(completed.returncode == 0, "resolved --reloc-file failed", completed)
    require(raw_file.read_bytes() == binary,
            "--reloc-file output differs from --reloc output")

    reloc_file_a = work / "relocs_a.txt"
    reloc_file_a.write_text(
        f"x86aot_segment_load:{hex(HELPER_A)}\n", encoding="utf-8")
    reloc_file_b = work / "relocs_b.txt"
    reloc_file_b.write_text(
        f"x86aot_segment_load_far:{hex(HELPER_B)}\n", encoding="utf-8")
    raw_multi = work / "far16_call_multi.bin"
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw_multi),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(reloc_file_a),
        "--reloc-file", str(reloc_file_b),
    ])
    require(completed.returncode == 0,
            "multiple --reloc-file inputs failed", completed)
    require(raw_multi.read_bytes() == binary,
            "multiple --reloc-file inputs differ from --reloc output")

    far_only = work / "far_only.txt"
    far_only.write_text(
        f"x86aot_segment_load_far:{hex(HELPER_B)}\n", encoding="utf-8")
    raw_split = work / "far16_call_split.bin"
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw_split),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(HELPER_A)}",
        "--reloc-file", str(far_only),
    ])
    require(completed.returncode == 0,
            "split --reloc/--reloc-file inputs failed", completed)
    require(raw_split.read_bytes() == binary,
            "split --reloc/--reloc-file inputs differ from --reloc output")

    crlf_file = work / "relocs_crlf.txt"
    crlf_file.write_bytes(
        (f"x86aot_segment_load:{hex(HELPER_A)}\r\n"
         f"x86aot_segment_load_far:{hex(HELPER_B)}\r\n").encode("utf-8"))
    raw_crlf = work / "far16_call_crlf.bin"
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw_crlf),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(crlf_file),
    ])
    require(completed.returncode == 0,
            "CRLF --reloc-file failed", completed)
    require(raw_crlf.read_bytes() == binary,
            "CRLF --reloc-file output differs from --reloc output")

    out_dir = work / "bin_out_dir"
    out_dir.mkdir()
    completed = run_emitter(emitter, base + [
        "--bin-out", str(out_dir),
        "--bin-base", hex(TEXT_BASE),
        *relocs,
    ])
    require(completed.returncode != 0,
            "directory --bin-out unexpectedly succeeded")
    require("cannot write" in completed.stderr,
            "directory --bin-out was not reported as unwritable", completed)
    require(out_dir.is_dir(), "directory --bin-out was replaced")

    completed = run_emitter(emitter, base + [
        "--reloc-file", str(reloc_file),
    ])
    require(completed.returncode != 0,
            "--reloc-file without --bin-out unexpectedly succeeded")
    require("--reloc-file" in completed.stderr and "--bin-out" in completed.stderr,
            "--reloc-file dependency was not reported", completed)

    bad_file = work / "bad_relocs.txt"
    bad_file.write_text("x86aot_segment_load\n", encoding="utf-8")
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(bad_file),
    ])
    require(completed.returncode != 0, "malformed --reloc-file unexpectedly succeeded")
    require(
        "invalid relocation" in completed.stderr
        and str(bad_file) in completed.stderr,
        "malformed --reloc-file was not reported with its path",
        completed,
    )
    require(raw.read_bytes() == binary,
            "malformed --reloc-file modified the raw image")

    long_file = work / "long_relocs.txt"
    long_file.write_text("x" * 4097 + "\n", encoding="utf-8")
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(long_file),
    ])
    require(completed.returncode != 0,
            "overlong --reloc-file line unexpectedly succeeded")
    require("relocation line is too long" in completed.stderr,
            "overlong --reloc-file line was not reported", completed)
    require(raw.read_bytes() == binary,
            "overlong --reloc-file line modified the raw image")

    duplicate_file = work / "duplicate_relocs.txt"
    duplicate_file.write_text(
        f"x86aot_segment_load:{hex(HELPER_A)}\n"
        f"x86aot_segment_load:{hex(HELPER_A)}\n",
        encoding="utf-8",
    )
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(duplicate_file),
    ])
    require(completed.returncode != 0,
            "duplicate --reloc-file entry unexpectedly succeeded")
    require("duplicate relocation symbol" in completed.stderr,
            "duplicate --reloc-file entry was not reported", completed)
    require(raw.read_bytes() == binary,
            "duplicate --reloc-file entry modified the raw image")

    duplicate_a = work / "duplicate_a.txt"
    duplicate_a.write_text(
        f"x86aot_segment_load:{hex(HELPER_A)}\n", encoding="utf-8")
    duplicate_b = work / "duplicate_b.txt"
    duplicate_b.write_text(
        f"x86aot_segment_load:{hex(HELPER_A + 4)}\n", encoding="utf-8")
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(duplicate_a),
        "--reloc-file", str(duplicate_b),
    ])
    require(completed.returncode != 0,
            "duplicate across --reloc-file inputs unexpectedly succeeded")
    require("duplicate relocation symbol" in completed.stderr,
            "duplicate across --reloc-file inputs was not reported", completed)
    require(raw.read_bytes() == binary,
            "duplicate across --reloc-file inputs modified the raw image")

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(HELPER_A)}",
        "--reloc-file", str(reloc_file),
    ])
    require(completed.returncode != 0,
            "duplicate --reloc/--reloc-file entry unexpectedly succeeded")
    require("duplicate relocation symbol" in completed.stderr,
            "duplicate --reloc/--reloc-file entry was not reported", completed)
    require(raw.read_bytes() == binary,
            "duplicate --reloc/--reloc-file entry modified the raw image")

    missing_file = work / "missing_relocs.txt"
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(missing_file),
    ])
    require(completed.returncode != 0, "missing --reloc-file unexpectedly succeeded")
    require("cannot read relocation file" in completed.stderr,
            "missing --reloc-file was not reported", completed)
    require(raw.read_bytes() == binary,
            "missing --reloc-file modified the raw image")

    unreadable_file = work / "relocs_dir"
    unreadable_file.mkdir()
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(unreadable_file),
    ])
    require(completed.returncode != 0,
            "directory --reloc-file unexpectedly succeeded")
    require("cannot read relocation file" in completed.stderr,
            "directory --reloc-file was not reported as unreadable", completed)
    require(raw.read_bytes() == binary,
            "directory --reloc-file modified the raw image")

    partial_file = work / "partial_relocs.txt"
    partial_file.write_text(
        f"x86aot_segment_load_far:{hex(HELPER_B)}\n",
        encoding="utf-8",
    )
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc-file", str(partial_file),
    ])
    require(completed.returncode != 0,
            "partial --reloc-file unexpectedly succeeded")
    require("unresolved external symbol" in completed.stderr,
            "partial --reloc-file did not report the missing symbol", completed)
    require(raw.read_bytes() == binary,
            "partial --reloc-file modified the raw image")

    raw.write_bytes(b"sentinel")
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
    ])
    require(completed.returncode != 0, "missing --reloc unexpectedly succeeded")
    require("unresolved external symbol" in completed.stderr,
            "missing --reloc did not report an unresolved symbol", completed)
    require(raw.read_bytes() == b"sentinel",
            "failed --bin-out modified the raw image")

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(HELPER_A)}",
        "--reloc", f"x86aot_segment_load:{hex(HELPER_A + 4)}",
    ])
    require(completed.returncode != 0, "duplicate --reloc unexpectedly succeeded")
    require("duplicate relocation symbol" in completed.stderr,
            "duplicate --reloc did not report the duplicate", completed)
    require(raw.read_bytes() == b"sentinel",
            "duplicate --reloc modified the raw image")

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE + 2),
        *relocs,
    ])
    require(completed.returncode != 0, "unaligned --bin-base unexpectedly succeeded")
    require("text base is not 4-byte aligned" in completed.stderr,
            "unaligned --bin-base did not report alignment", completed)
    require(raw.read_bytes() == b"sentinel",
            "unaligned --bin-base modified the raw image")

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(HELPER_A + 2)}",
        "--reloc", f"x86aot_segment_load_far:{hex(HELPER_B)}",
    ])
    require(completed.returncode != 0, "unaligned --reloc unexpectedly succeeded")
    require("not 4-byte aligned" in completed.stderr,
            "unaligned --reloc did not report alignment", completed)
    require(raw.read_bytes() == b"sentinel",
            "unaligned --reloc modified the raw image")

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex((1 << 64) - 4),
        *relocs,
    ])
    require(completed.returncode != 0, "overflowing --bin-base unexpectedly succeeded")
    require("relocation site address overflows" in completed.stderr,
            "overflowing --bin-base did not report the overflow", completed)
    require(raw.read_bytes() == b"sentinel",
            "overflowing --bin-base modified the raw image")

    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(last_site_va + 0x08000000)}",
        "--reloc", f"x86aot_segment_load_far:{hex(HELPER_B)}",
    ])
    require(completed.returncode != 0,
            "forward boundary+4 --reloc unexpectedly succeeded")
    require("outside the bl range" in completed.stderr,
            "forward boundary+4 --reloc did not report the range", completed)
    require(raw.read_bytes() == b"sentinel",
            "forward boundary+4 --reloc modified the raw image")

    backward_far = first_site_va - 0x08000004
    completed = run_emitter(emitter, base + [
        "--bin-out", str(raw),
        "--bin-base", hex(TEXT_BASE),
        "--reloc", f"x86aot_segment_load:{hex(backward_far)}",
    ])
    require(completed.returncode != 0,
            "backward boundary-4 --reloc unexpectedly succeeded")
    require("outside the bl range" in completed.stderr,
            "backward boundary-4 --reloc did not report the range", completed)
    require(raw.read_bytes() == b"sentinel",
            "backward boundary-4 --reloc modified the raw image")

    print(f"PASS: {emitter}")
    print(f"PASS: 4 bl sites (3 external, 1 local), local={local[0]:#x}")
    print("PASS: backward bl target resolves; exact +128 MiB / -128 MiB "
          "boundaries encode and boundary+4 fails closed")
    print("PASS: --reloc-file matches --reloc (inline comments, CRLF, "
          "multiple and split inputs); missing, malformed, unreadable, "
          "duplicate and partial file entries fail closed; unwritable "
          "output fails closed")
    print("PASS: missing, duplicate, unaligned base/target, overflow and "
          "out-of-range relocations fail closed; raw image untouched")
    return 0


if __name__ == "__main__":
    sys.exit(main())

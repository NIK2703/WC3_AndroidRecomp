#!/usr/bin/env python3
"""Generate, assemble and compile one import-free A64 integer slice.

This is the build-side companion of ``tools/x86aot_s1/slice_table.py``.  The
generator runs on the build host against the licensed ``war3.exe``; the two
outputs are then assembled/compiled for the product ABI and handed to CMake as
external objects.

The objects are linked *directly* into the final target (``wc3gameactivity``,
or ``wc3_headless`` when that target exists).  A lazy static-library member
would not do: the weak ``wc3_a64_slice_install()`` in ``a64_bridge.c`` already
satisfies the reference, so the linker would skip the strong generated table.

Usage (the exact NDK wrapper and flags depend on the product build):

    python tools/android/gen_a64_slice.py \
        --image <licensed>/war3.exe \
        --emit <x86-tree>/build/ci_local/src/x86aot_s1emit.exe \
        --entry 0x40C050:0xE --entry 0x40C240:0x3E \
        --name war3_getbyte --out-dir build/a64_slice/war3_getbyte \
        --cc <ndk>/toolchains/llvm/prebuilt/windows-x86_64/bin/ccache.exe \
        --cc-arg <ndk>/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android26-clang.cmd \
        --cflag=-DWC3_DEBUG=0 --cflag=-DWC3_WITH_X86AOT=1

``--no-compile`` stops after the generator; it is useful for a host-only
review.  All C/C++ translations must go through ccache in the product build;
pass the ccache launcher as ``--cc`` and the compiler as ``--cc-arg``.
Use ``--cflag=<flag>`` and ``--asmflag=<flag>`` when the flag itself starts
with ``-`` (argparse would otherwise treat it as an option).

The script writes ``<out-dir>/<name>_slice.cmake`` with
``WC3_A64_SLICE_OBJECTS``.  Pass that variable with ``-D`` or load the file as
an initial cache (``-C``); ``cmake/Wc3X86Aot.cmake`` attaches the objects.

The product corpus already defines every guest VA as a C function, so the A64
closure must not use the same global symbol names.  ``--symbol-prefix`` renames
every ``L_XXXXXXXX`` defined by the A64 object and the matching references in
the generated table through ``llvm-objcopy --redefine-syms``.  The C corpus
keeps its canonical names for direct calls, while the bridge table dispatches
the same VAs to the prefixed A64 bodies.  Tests that link the slice without a
corpus keep the unprefixed names and omit this option.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import NoReturn

ROOT = Path(__file__).resolve().parents[2]
GENERATOR = ROOT / "tools" / "x86aot_s1" / "slice_table.py"


def fail(message: str) -> NoReturn:
    print(f"gen_a64_slice: error: {message}", file=sys.stderr)
    raise SystemExit(1)


def run(command: list[str], what: str) -> None:
    print("+ " + subprocess.list2cmdline(command))
    try:
        result = subprocess.run(
            command,
            text=True,
            capture_output=True,
            check=False,
        )
    except FileNotFoundError as exc:
        fail(f"{what}: command not found: {exc.filename}")
    if result.stdout:
        print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr)
    if result.returncode != 0:
        fail(f"{what} failed with exit code {result.returncode}")


def absolute(path: Path) -> Path:
    return path.expanduser().resolve()


def tool_path(explicit: str, name: str) -> str:
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            fail(f"{name} not found: {path}")
        return str(path)
    found = shutil.which(name)
    if not found:
        fail(f"{name} not found on PATH; pass its path explicitly")
    return found


def prefix_slice_symbols(assembly_obj: Path, table_obj: Path, prefix: str,
                         nm_exe: str, objcopy_exe: str) -> int:
    """Rename L_XXXXXXXX definitions and references in both slice objects.

    The table object holds undefined references to the same names, so both
    objects must receive the same redefine map.  Only the generated guest
    entry symbols are touched; install/dispatch API names stay canonical.
    """
    result = subprocess.run(
        [nm_exe, "-g", "--defined-only", str(assembly_obj)],
        text=True,
        capture_output=True,
        check=False,
    )
    if result.returncode != 0:
        fail(f"llvm-nm failed: {result.stderr.strip()}")
    symbols: list[str] = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if fields and re.fullmatch(r"L_[0-9A-Fa-f]{8}", fields[-1]):
            symbols.append(fields[-1])
    if not symbols:
        fail("--symbol-prefix found no L_XXXXXXXX definitions in the slice")
    symbols = sorted(set(symbols))

    # The table must only point at bodies emitted in this object.  A missing
    # definition would otherwise silently resolve to the C corpus and the
    # bridge would call it with the A64 working-register contract.
    undefined = subprocess.run(
        [nm_exe, "-u", str(table_obj)],
        text=True,
        capture_output=True,
        check=False,
    )
    if undefined.returncode != 0:
        fail(f"llvm-nm failed on the table object: {undefined.stderr.strip()}")
    missing = []
    for line in undefined.stdout.splitlines():
        fields = line.split()
        if fields and re.fullmatch(r"L_[0-9A-Fa-f]{8}", fields[-1]):
            if fields[-1] not in symbols:
                missing.append(fields[-1])
    if missing:
        fail("slice table references A64 symbols that were not emitted: "
             + ", ".join(sorted(set(missing))))

    out_dir = assembly_obj.parent
    symbol_map = out_dir / f"{assembly_obj.stem}_symbols.map"
    symbol_map.write_text(
        "".join(f"{symbol} {prefix}{symbol}\n" for symbol in symbols),
        encoding="ascii",
    )
    for obj in (assembly_obj, table_obj):
        temporary = obj.with_name(obj.name + ".prefixed")
        run(
            [objcopy_exe, f"--redefine-syms={symbol_map}",
             str(obj), str(temporary)],
            f"rename slice symbols in {obj.name}",
        )
        temporary.replace(obj)

    manifest = out_dir / f"{assembly_obj.stem}_manifest.json"
    if manifest.is_file():
        data = json.loads(manifest.read_text(encoding="utf-8"))
        data["symbol_prefix"] = prefix
        for entry in data.get("symbols", []):
            symbol = entry.get("symbol", "")
            if re.fullmatch(r"L_[0-9A-Fa-f]{8}", symbol):
                entry["symbol"] = prefix + symbol
        manifest.write_text(
            json.dumps(data, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

    print(f"gen_a64_slice: renamed {len(symbols)} A64 symbol(s) with "
          f"prefix {prefix!r}")
    return len(symbols)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Generate an A64 integer slice and its external objects.",
    )
    parser.add_argument("--image", required=True, type=Path,
                        help="licensed war3.exe")
    parser.add_argument("--emit", required=True, type=Path,
                        help="host x86aot_s1emit executable")
    parser.add_argument("--entry", required=True, action="append",
                        metavar="VA:SIZE",
                        help="function entry and region size; repeatable")
    parser.add_argument("--name", required=True,
                        help="slice name (also the generated file prefix)")
    parser.add_argument("--out-dir", required=True, type=Path,
                        help="directory for .s, table, objects and fragment")
    parser.add_argument("--cc", default="",
                        help="compiler or ccache executable")
    parser.add_argument("--cc-arg", action="append", default=[],
                        metavar="ARG",
                        help="argument after --cc (e.g. the real compiler)")
    parser.add_argument("--cflag", action="append", default=[],
                        metavar="FLAG",
                        help="extra C compiler flag; repeatable")
    parser.add_argument("--asmflag", action="append", default=[],
                        metavar="FLAG",
                        help="extra assembler flag; repeatable")
    parser.add_argument("--emit-arg", action="append", default=[],
                        metavar="ARG",
                        help="extra x86aot_s1emit flag, e.g. "
                             "--emit-arg=--elide-unused-frame")
    parser.add_argument("--symbol-prefix", default="", metavar="PREFIX",
                        help="rename every L_XXXXXXXX A64 symbol (product "
                             "path uses a prefix to avoid colliding with the "
                             "C corpus)")
    parser.add_argument("--nm", default="", metavar="PATH",
                        help="llvm-nm executable used with --symbol-prefix")
    parser.add_argument("--objcopy", default="", metavar="PATH",
                        help="llvm-objcopy executable used with --symbol-prefix")
    parser.add_argument("--no-compile", action="store_true",
                        help="only run the generator")
    args = parser.parse_args()

    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", args.name):
        fail(f"unsafe slice name: {args.name!r}")
    if args.symbol_prefix and not re.fullmatch(
            r"[A-Za-z_][A-Za-z0-9_]*", args.symbol_prefix):
        fail(f"unsafe symbol prefix: {args.symbol_prefix!r}")
    if not GENERATOR.is_file():
        fail(f"generator not found: {GENERATOR}")

    image = absolute(args.image)
    emitter = absolute(args.emit)
    out_dir = absolute(args.out_dir)
    if not image.is_file():
        fail(f"image not found: {image}")
    if not emitter.is_file():
        fail(f"emitter not found: {emitter}")
    out_dir.mkdir(parents=True, exist_ok=True)

    source = out_dir / f"{args.name}.s"
    table = out_dir / f"{args.name}_table.c"

    generator = [
        sys.executable,
        str(GENERATOR),
        "--image", str(image),
        "--emit", str(emitter),
        "--out-dir", str(out_dir),
        "--name", args.name,
    ]
    for arg in args.emit_arg:
        generator += [f"--emit-arg={arg}"]
    for entry in args.entry:
        generator += ["--entry", entry]
    run(generator, "slice_table")

    if not source.is_file():
        fail(f"generator did not write {source}")
    if not table.is_file():
        fail(f"generator did not write {table}")

    if args.no_compile:
        print(f"gen_a64_slice: generated {source} and {table}; compile skipped")
        return 0

    if not args.cc:
        fail("--cc is required unless --no-compile is set")
    compiler = [args.cc] + list(args.cc_arg)
    cflags = [
        "-std=c11",
        "-O2",
        "-fPIC",
        "-Wall",
        "-Wextra",
        "-Werror",
    ] + list(args.cflag)
    includes = [
        "-I", str(ROOT / "runtime" / "guest"),
        "-I", str(ROOT / "runtime" / "cpu"),
    ]
    assembly_obj = out_dir / f"{args.name}.o"
    table_obj = out_dir / f"{args.name}_table.o"

    run(
        compiler + list(args.asmflag)
        + ["-c", str(source), "-o", str(assembly_obj)],
        "assemble slice",
    )
    run(
        compiler + cflags + includes
        + ["-c", str(table), "-o", str(table_obj)],
        "compile slice table",
    )

    for obj in (assembly_obj, table_obj):
        if not obj.is_file() or obj.stat().st_size == 0:
            fail(f"compiler did not produce a non-empty object: {obj}")

    if args.symbol_prefix:
        nm_exe = tool_path(args.nm, "llvm-nm")
        objcopy_exe = tool_path(args.objcopy, "llvm-objcopy")
        prefix_slice_symbols(assembly_obj, table_obj, args.symbol_prefix,
                             nm_exe, objcopy_exe)

    objects = [assembly_obj.as_posix(), table_obj.as_posix()]
    fragment = out_dir / f"{args.name}_slice.cmake"
    fragment.write_text(
        "set(WC3_A64_SLICE_OBJECTS \""
        + ";".join(objects)
        + "\" CACHE STRING \"Generated A64 integer slice objects (direct link)\" FORCE)\n",
        encoding="utf-8",
    )

    print(f"gen_a64_slice: ok ({args.name}, 2 object(s))")
    print(f'  -DWC3_A64_SLICE_OBJECTS="{";".join(objects)}"')
    print(f"  fragment: {fragment}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

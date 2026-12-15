#!/usr/bin/env python3
"""Single entry point for host-side checks.

Android device tests are unavailable in this workspace (no SDK/NDK/adb), so
they are listed as `unavailable` and never reported as passed.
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
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "host"

# cpu.h includes SoftFloat's public header.  Product targets add these
# directories explicitly; host tests share one compiler environment so a test
# that includes an HLE header does not have to repeat the vendor paths.
_SOFTFLOAT = ROOT / "third_party" / "softfloat"
_softfloat_paths = [
    str(_SOFTFLOAT),
    str(_SOFTFLOAT / "source" / "include"),
    str(_SOFTFLOAT / "source" / "8086-SSE"),
]
_old_include_path = os.environ.get("C_INCLUDE_PATH", "")
os.environ["C_INCLUDE_PATH"] = os.pathsep.join(
    [*_softfloat_paths, *([_old_include_path] if _old_include_path else [])])

# The guest executor is split across the routing core and the extracted
# camera, grid, hero, inventory, command, portrait, field, minimap, geometry
# and trace units.  Textual architecture gates read the whole executor, not
# one file, so a later split cannot hide a wiring regression from the scanner.
DT_EXECUTOR_SOURCES = (
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_state.h",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_context.h",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_actions.h",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_camera_pan.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_camera_scroll.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_grid.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_hero.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_inventory.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_command.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_portrait.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_field.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_minimap.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_rects.c",
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_trace.c",
)


def read_dt_executor() -> str:
    return "\n".join(
        source.read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n")
        for source in DT_EXECUTOR_SOURCES)


HLE_ANDROID_MAIN = (ROOT / "runtime" / "hle" / "android"
                    / "hle_android.c")


def read_hle_android() -> str:
    """Read the as-built HLE and every implementation part it includes.

    The file is kept in same-translation-unit parts to satisfy R4.  Architecture
    gates must scan the whole translation unit, not only the include list.
    """
    text = (HLE_ANDROID_MAIN.read_text(encoding="utf-8", errors="replace")
            .replace("\r\n", "\n"))
    parts = re.findall(r'#include\s+"(hle_android_part[0-9]+\.h)"', text)
    return "\n".join(
        [text] + [(HLE_ANDROID_MAIN.parent / name)
                  .read_text(encoding="utf-8", errors="replace")
                  .replace("\r\n", "\n")
                  for name in parts])


_CCACHE = None
_CCACHE_CANDIDATES = (
    "C:/msys64/usr/bin/ccache.exe",
    "C:/msys64/ucrt64/bin/ccache.exe",
    "C:/msys64/mingw64/bin/ccache.exe",
    "C:/msys64/clang64/bin/ccache.exe",
    "C:/ProgramData/chocolatey/bin/ccache.exe",
    "C:/Program Files/ccache/ccache.exe",
)


def find_ccache() -> str | None:
    """Return ccache using the same discovery order as the CMake module."""
    candidates = []
    if os.environ.get("CCACHE"):
        candidates.append(os.environ["CCACHE"])
    candidates.extend(("ccache", "ccache.exe"))
    if os.name == "nt":
        candidates.extend(_CCACHE_CANDIDATES)
    for candidate in candidates:
        resolved = shutil.which(candidate)
        if not resolved and Path(candidate).is_file():
            resolved = candidate
        if resolved:
            return str(Path(resolved)).replace("\\", "/")
    return None


_CCACHE = find_ccache()


def softfloat_library(cc: str) -> Path | None:
    """Build and cache the host copy of the pinned SoftFloat sources.

    cpu.h/cpu tests exercise the same extF80 helpers as the product, so a host
    link has to provide SoftFloat's state and arithmetic objects.  The source
    set and flags mirror wc3_softfloat in cmake/Wc3LegacyBoot.cmake; the
    manifest is the single owner of the list, so a host test cannot silently
    link a different subset.
    """
    softfloat = ROOT / "third_party" / "softfloat"
    manifest = softfloat / "android_sources.txt"
    if not manifest.is_file():
        print("softfloat: unavailable (source manifest missing)")
        return None
    rels = [
        line.strip().replace("\\", "/")
        for line in manifest.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]
    flags = [
        "-std=c11", "-O2", "-fno-strict-aliasing", "-fwrapv",
        "-ffp-contract=off", "-Wno-unused-parameter",
        "-DSOFTFLOAT_FAST_INT64", "-DLITTLEENDIAN",
        "-DTHREAD_LOCAL=_Thread_local",
        "-I" + str(softfloat),
        "-I" + str(softfloat / "source" / "include"),
        "-I" + str(softfloat / "source" / "8086-SSE"),
    ]
    digest = hashlib.sha256()
    digest.update(("\0".join([str(cc), *flags])).encode())
    for rel in rels:
        digest.update(rel.encode())
        digest.update((softfloat / rel).read_bytes())
    digest = digest.hexdigest()[:16]
    outdir = BUILD / "softfloat"
    objdir = outdir / f"objects-{digest}"
    lib = outdir / f"libsoftfloat-{digest}.a"
    if lib.is_file():
        return lib
    ar = (shutil.which("ar") or shutil.which("llvm-ar")
          or shutil.which("ar.exe"))
    if not ar:
        print("softfloat: unavailable (no host archiver)")
        return None
    objdir.mkdir(parents=True, exist_ok=True)
    objects: list[str] = []
    for index, rel in enumerate(rels):
        source = softfloat / rel
        obj = objdir / f"{index:03d}_{source.stem}.o"
        objects.append(str(obj))
        if not obj.is_file():
            rc = run([cc, *flags, "-c", str(source), "-o", str(obj)])
            if rc != 0:
                print(f"softfloat: failed to compile {rel}")
                return None
    outdir.mkdir(parents=True, exist_ok=True)
    rc = run([ar, "rcs", str(lib), *objects])
    if rc != 0 or not lib.is_file():
        print("softfloat: failed to archive host objects")
        return None
    return lib


def _is_compiler(path: object) -> bool:
    name = Path(str(path)).name.lower()
    return name in {"gcc", "gcc.exe", "g++", "g++.exe",
                    "clang", "clang.exe", "clang++", "clang++.exe",
                    "cc", "cc.exe", "c++", "c++.exe"}


def _with_ccache(cmd: list[object]) -> list[object]:
    actual = list(cmd)
    if _CCACHE and actual and _is_compiler(actual[0]):
        actual = [_CCACHE, str(actual[0]).replace("\\", "/"), *actual[1:]]
    return actual


def _execute(cmd: list[object], cwd: Path = ROOT) -> int:
    actual = _with_ccache(cmd)
    print("+ " + " ".join(str(x) for x in actual))
    return subprocess.run(actual, cwd=cwd).returncode


def _compile_and_link(cmd: list[str], cwd: Path) -> int | None:
    """Split a one-shot compile+link so ccache can cache the compile stage.

    ccache marks a compiler invocation with sources and ``-o executable`` as
    "called for linking" and cannot cache it.  Host tests and small tools are
    usually written that way, so compile each source with ``-c`` first and then
    link the objects.  Commands that already use ``-c``, preprocess, or dump
    assembly are left alone.
    """
    actual = [str(x) for x in cmd]
    if len(actual) < 2 or not _is_compiler(actual[0]):
        return None
    if any(flag in actual for flag in ("-c", "-E", "-S")):
        return None
    try:
        out_index = actual.index("-o")
        output = actual[out_index + 1]
    except (ValueError, IndexError):
        return None
    if Path(output).suffix.lower() in {".o", ".obj"}:
        return None

    source_suffixes = {".c", ".cc", ".cpp", ".cxx", ".s", ".asm"}

    def is_source(arg: str) -> bool:
        path = Path(arg)
        if not path.is_absolute():
            path = cwd / path
        return path.suffix.lower() in source_suffixes and path.is_file()

    sources = [arg for arg in actual[1:] if is_source(arg)]
    if not sources:
        return None

    source_set = set(sources)
    base = [actual[0]]
    skip_output = False
    for arg in actual[1:]:
        if skip_output:
            skip_output = False
            continue
        if arg == "-o":
            skip_output = True
            continue
        if arg in source_set:
            continue
        base.append(arg)

    # Linker-only inputs must not reach the per-source -c invocations: clang
    # rejects them under -Werror ("linker input unused").  Keep them for the
    # final link instead.
    def is_link_flag(arg: str) -> bool:
        return (arg.startswith("-l") or arg.startswith("-L") or
                arg.startswith("-Wl,") or
                Path(arg).suffix.lower() in {".a", ".o", ".obj", ".lib"})

    link_flags = [arg for arg in base[1:] if is_link_flag(arg)]
    if link_flags:
        base = [base[0], *[arg for arg in base[1:] if not is_link_flag(arg)]]

    digest = hashlib.sha256(
        ("\0".join(base) + "\0" + "\0".join(sources)).encode()).hexdigest()[:16]
    objdir = BUILD / "ccache-objects" / digest
    objdir.mkdir(parents=True, exist_ok=True)

    objects: list[str] = []
    for index, source in enumerate(sources):
        obj = objdir / f"{index:02d}_{Path(source).stem}.o"
        objects.append(str(obj))
        rc = _execute([*base, "-c", source, "-o", str(obj)], cwd)
        if rc != 0:
            return rc
    return _execute([*base, *objects, *link_flags, "-o", output], cwd)


def run(cmd: list[str], cwd: Path = ROOT) -> int:
    split_rc = _compile_and_link(cmd, cwd)
    if split_rc is not None:
        return split_rc
    return _execute(cmd, cwd=cwd)


def gcc() -> str | None:
    return shutil.which("gcc") or shutil.which("clang")


def cxx() -> str | None:
    return shutil.which("g++") or shutil.which("clang++")


LIFT_TOOLS = Path(os.environ.get("WC3_LIFT_TOOLS",
                                 ROOT / "build" / "lift-tools"))


def host_tool(name: str) -> Path:
    suffix = ".exe" if os.name == "nt" else ""
    return LIFT_TOOLS / f"{name}{suffix}"


def run_host_tool(name: str, args: list[str]) -> int:
    exe = host_tool(name)
    if not exe.is_file():
        print(f"{name}: unavailable (run tools/lift/build_tools.ps1)")
        return 2
    return run([str(exe), *args])


def test_cpu_helpers() -> int:
    """T0: integer CPU helpers keep x86 flag and count semantics."""
    cc = gcc()
    if not cc:
        print("cpu helpers: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    lib = softfloat_library(cc)
    if lib is None:
        return 2
    exe = BUILD / "cpu_helpers_test.exe"
    obj = BUILD / "cpu_helpers_test.o"
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "third_party" / "softfloat"),
        "-I" + str(ROOT / "third_party" / "softfloat" / "source" / "include"),
        "-I" + str(ROOT / "third_party" / "softfloat" / "source" / "8086-SSE"),
    ]
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
              *include, "-c", str(ROOT / "tests" / "cpu_helpers_test.c"),
              "-o", str(obj)])
    if rc != 0:
        return rc
    rc = run([cc, str(obj), str(lib), "-lm", "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_flags_lazy_pf() -> int:
    """T0: lazy PF (P-23) keeps PF observable-identical in both modes.

    The same fixture is built with -DWC3_LAZY_PF=0 (PF stored as a bit) and
    -DWC3_LAZY_PF=1 (PF stored as the result byte, WC3_PF() converts).  Both
    builds check PF against __builtin_parity() of the result, so the two modes
    are never compared against each other.
    """
    cc = gcc()
    if not cc:
        print("flags lazy pf: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = ["-I" + str(ROOT / "runtime" / "cpu")]
    src = str(ROOT / "tests" / "flags_lazy_pf_test.c")
    for mode in (0, 1):
        exe = BUILD / f"flags_lazy_pf_test_{mode}.exe"
        obj = BUILD / f"flags_lazy_pf_test_{mode}.o"
        rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                  f"-DWC3_LAZY_PF={mode}", *include, "-c", src, "-o", str(obj)])
        if rc != 0:
            return rc
        rc = run([cc, str(obj), "-lm", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def _check_perf_dump_contract(dump: Path) -> int:
    """The summariser must parse the dump the emitter actually writes.

    The unit test pins the dump text; this pins the contract with the reader.
    A renamed field on either side then fails here instead of producing an
    empty device summary after a 30 s capture.
    """
    script = ROOT / "tools" / "analysis" / "summarize_perf_log.py"
    proc = subprocess.run([sys.executable, str(script), "--json", str(dump)],
                          capture_output=True, text=True)
    if proc.returncode != 0:
        print("perf counters: FAILED the summariser rejected its own dump")
        print((proc.stderr or proc.stdout).strip())
        return 1
    data = json.loads(proc.stdout)
    window = data.get("window") or {}
    qsort = window.get("qsort") or {}
    derived = window.get("derived") or {}
    problems = []
    if data.get("complete_groups", 0) < 1:
        problems.append("no complete group")
    if (qsort.get("calls"), qsort.get("elems"),
            qsort.get("cmps")) != (1, 7, 42):
        problems.append(f"qsort counters {qsort}")
    if derived.get("qsort_elems_per_call") != 7.0:
        problems.append("elems per call")
    if derived.get("qsort_cmps_per_elem") != 6.0:
        problems.append("comparisons per element")
    if derived.get("answered_minus_calls") != 0:
        problems.append("guest_ok cross-check")
    if problems:
        print("perf counters: FAILED emitter/summariser contract: "
              + "; ".join(problems))
        return 1
    return 0


def test_perf_counters() -> int:
    """T0: W0 counters exist under PERF and cost nothing outside it.

    The same fixture is built twice: with -DWC3_DEBUG=1 -DWC3_DEBUG_PERF=1 the
    arithmetic, bounds and dump text are checked; with -DWC3_DEBUG=0 the
    counter module is not linked at all, so the build succeeds only when
    WC3_PC/WC3_PC_ADD expand to nothing (BV-10 release cost).
    """
    cc = gcc()
    if not cc:
        print("perf counters: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = ["-I" + str(ROOT / "runtime" / "diag")]
    src = str(ROOT / "tests" / "perf_counters_test.c")
    module = str(ROOT / "runtime" / "diag" / "wc3_perf_counters.c")
    modes = (
        ("counting", ["-DWC3_DEBUG=1", "-DWC3_DEBUG_PERF=1"], True),
        ("noop", ["-DWC3_DEBUG=0", "-DWC3_DEBUG_PERF=0"], False),
    )
    for name, defines, with_module in modes:
        exe = BUILD / f"perf_counters_test_{name}.exe"
        obj = BUILD / f"perf_counters_test_{name}.o"
        rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                  *defines, *include, "-c", src, "-o", str(obj)])
        if rc != 0:
            return rc
        inputs = [str(obj)]
        if with_module:
            mobj = BUILD / f"perf_counters_module_{name}.o"
            rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                      *defines, *include, "-c", module, "-o", str(mobj)])
            if rc != 0:
                return rc
            inputs.append(str(mobj))
        rc = run([cc, *inputs, "-o", str(exe)])
        if rc != 0:
            return rc
        if with_module:
            # Keep the dump and make the reader parse it: the emitter and the
            # summariser are two files that must agree on every field name.
            dump = BUILD / "perf_counters_dump.txt"
            rc = run([str(exe), str(dump)], cwd=str(BUILD))
            if rc != 0:
                return rc
            rc = _check_perf_dump_contract(dump)
            if rc != 0:
                return rc
        else:
            rc = run([str(exe)], cwd=str(BUILD))
            if rc != 0:
                return rc
    return 0


def test_thread_affinity() -> int:
    """T0: pure CPU affinity mask helpers (child/fast/count/has)."""
    cc = gcc()
    if not cc:
        print("thread affinity: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "thread_affinity_test.exe"
    obj = BUILD / "thread_affinity_test.o"
    include = [
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
    ]
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
              *include, "-c", str(ROOT / "tests" / "thread_affinity_test.c"),
              "-o", str(obj)])
    if rc != 0:
        return rc
    rc = run([cc, str(obj), "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_affinity_report() -> int:
    """T0: M1 aggregation parser and steal_share math (synthetic fixtures)."""
    py = sys.executable or "python3"
    return run([py, str(ROOT / "tools" / "affinity_report.py"), "--selftest"])


def test_grid_pattern() -> int:
    """T0: half-resolution grid phase and darken mapping."""
    cc = gcc()
    if not cc:
        print("grid pattern: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "grid_pattern_test.exe"
    obj = BUILD / "grid_pattern_test.o"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-c", str(ROOT / "tests" / "grid_pattern_test.c"),
        "-o", str(obj),
    ])
    if rc != 0:
        return rc
    rc = run([cc, str(obj), "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_present_scale() -> int:
    """T0: integer factor, rectangle and crop of the present pass."""
    cc = gcc()
    if not cc:
        print("present scale: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "present_scale_test.exe"
    obj = BUILD / "present_scale_test.o"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "gfx" / "android"),
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-c", str(ROOT / "tests" / "present_scale_test.c"),
        "-o", str(obj),
    ])
    if rc != 0:
        return rc
    rc = run([cc, str(obj), "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_cpu_selftest() -> int:
    """T0: SoftFloat x87 codec, BCD, environment, tags and rounding."""
    cc = gcc()
    if not cc:
        print("cpu selftest: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    lib = softfloat_library(cc)
    if lib is None:
        return 2
    exe = BUILD / "cpu_selftest.exe"
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "third_party" / "softfloat"),
        "-I" + str(ROOT / "third_party" / "softfloat" / "source" / "include"),
        "-I" + str(ROOT / "third_party" / "softfloat" / "source" / "8086-SSE"),
    ]
    # cpu.h pulls guest_host.h, whose inline helpers read g_guest_host_base, so
    # the test must link the one-line definition as well.
    objdir = BUILD / "cpu_selftest.objects"
    objdir.mkdir(parents=True, exist_ok=True)
    objects: list[str] = []
    for source in (ROOT / "tests" / "cpu_selftest.c",
                   ROOT / "runtime" / "cpu" / "guest_host.c"):
        obj = objdir / f"{source.stem}.o"
        rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                  *include, "-c", str(source), "-o", str(obj)])
        if rc != 0:
            return rc
        objects.append(str(obj))
    rc = run([cc, *objects, str(lib), "-lm", "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_hle_abi() -> int:
    cc = gcc()
    if not cc:
        print("hle ABI: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    lib = softfloat_library(cc)
    if lib is None:
        print("hle ABI: unavailable (SoftFloat host archive missing)")
        return 2
    softfloat = ROOT / "third_party" / "softfloat"
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "abi"),
        "-I" + str(softfloat),
        "-I" + str(softfloat / "source" / "include"),
        "-I" + str(softfloat / "source" / "8086-SSE"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "abi" / "hle_abi.c"),
        str(ROOT / "tests" / "hle_abi_test.c"),
        str(lib),
    ]
    for name, debug in (("hle_abi_test_debug.exe", 1), ("hle_abi_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_imports() -> int:
    kind = "table"
    fixture = ROOT / "config" / "imports.1.27b.json"
    try:
        if json.loads(fixture.read_text(encoding="utf-8")).get(
            "pe_fixture_status"
        ) == "available":
            kind = "pe"
    except (OSError, ValueError):
        pass
    return run([sys.executable, str(ROOT / "tools" / "hle_coverage.py"),
                "--corpus", "1.27b", "--fixture-kind", kind])


def test_thread_audit() -> int:
    # No weakening flag here.  Until the T2 evidence exists this test reports
    # unavailable (exit 2); the default report-only run may summarise it, but
    # the acceptance run may not call it with --allow-unavailable (V1.4).
    return run([sys.executable, str(ROOT / "tools" / "check_thread_audit.py"),
                "--corpus", "1.27b"])


def game_dir() -> str | None:
    """Licensed corpus root: WC3_GAME_DIR, else the sibling "Warcraft III".

    The manifest keeps the Windows source paths, but a Termux/Android checkout
    keeps the same hash-checked bytes under a local root.  Every T0 gate that
    needs the fixture resolves it here so the runner has one answer.
    """
    env = os.environ.get("WC3_GAME_DIR")
    if env:
        return env
    sibling = ROOT.parent / "Warcraft III"
    return str(sibling) if sibling.is_dir() else None


def test_layout() -> int:
    # G-05: the canonical gate must refuse a corpus with no sealed identity.
    cmd = [sys.executable, str(ROOT / "tools" / "check_layout.py"),
           "--corpus", "1.27b", "--require-corpus"]
    src = game_dir()
    if src:
        cmd += ["--source-root", src]
    return run(cmd)


def test_config_schema() -> int:
    """R10: every config/*.json matches its config/schema/*.schema.json."""
    return run([sys.executable, str(ROOT / "tools" / "check_config_schema.py")])


def test_profile_corpus() -> int:
    """O-19/O-30: static profile counters and identity checks are sane."""
    return run([sys.executable, str(ROOT / "tools" / "profile_corpus.py"),
                "--self-test"])


def test_boot_dispatch_hash() -> int:
    """O-24/O-53: the generated merged table matches the runtime lookup."""
    return run_host_tool("gen_boot_dispatch", ["--self-test"])


def test_dispatch_product() -> int:
    """T0: the shipped dispatcher on the ABI scenario set (see test_dispatch).

    Same source, built twice: without the define the scenario runs against the
    ABI-3.4 reference from tools/gen_dispatch.py, with -DWC3_DISPATCH_PRODUCT=1
    against runtime/boot/dispatch_boot.c.
    """
    cc = gcc()
    if not cc:
        print("dispatch product: unavailable (no host C compiler)")
        return 2

    work = BUILD / "dispatch_product"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    addresses = (
        "00401000", "00401010",
        "00401200", "00401210", "00401220", "00401230", "00401240",
        "00401300", "00401310", "00401320", "00401400",
        "00401600", "00401610", "00401620",
        "00401700", "00401800", "00401810", "00401820",
    )
    funcs = work / "funcs.h"
    funcs.write_text(
        "#define LIFTED_FUNCS(X) "
        + " ".join(f"X({va})" for va in addresses) + "\n",
        encoding="ascii")
    gen_list = work / "boot_dispatch_list.h"
    gen_hash = work / "boot_dispatch_hash.h"
    rc = run_host_tool("gen_boot_dispatch",
                       ["--list", str(funcs), "--prefix", "004",
                        "--out", str(gen_list), "--hash-out", str(gen_hash)])
    if rc != 0:
        return rc

    # Same include set as test_boot_dispatch_compile: a moved HLE header must
    # fail here too.
    include_dirs = [
        ROOT / "runtime" / "cpu",
        ROOT / "runtime" / "guest",
        ROOT / "runtime" / "boot",
        ROOT / "runtime" / "hle",
        ROOT / "runtime" / "hle" / "android",
        ROOT / "runtime" / "platform",
        ROOT / "runtime" / "platform" / "android",
        ROOT / "runtime" / "diag",
    ]
    include_dirs.extend(
        path for path in (ROOT / "runtime" / "hle").rglob("*")
        if path.is_dir())
    include = ["-I" + str(path) for path in include_dirs]
    sectioned = ["-ffunction-sections", "-fdata-sections"]

    # The product dispatcher's install chain is not part of this unit: the
    # test never calls wc3_dispatch_init(), and --gc-sections drops that
    # function together with the forty install references it carries.
    # Both preprocessor configurations run: release is what ships, and debug
    # executes the W3b invariant (`abort` when dispatch_common() is entered with
    # a non-empty pending slot) on every scenario below.  The only symbol the
    # debug dispatcher needs is wc3_legacy_note_cpu, whose shipped body is the
    # same no-op off Android; tests/dispatch_test.c defines it under WC3_DEBUG.
    for suffix, debug in (("", 0), ("_debug", 1)):
        obj_disp = work / f"dispatch_boot{suffix}.o"
        rc = run([cc, "-std=c11", "-O1", f"-DWC3_DEBUG={debug}", *sectioned,
                  "-I" + str(work), *include, "-c",
                  str(ROOT / "runtime" / "boot" / "dispatch_boot.c"),
                  "-o", str(obj_disp)])
        if rc != 0:
            return rc

        obj_test = work / f"dispatch_test{suffix}.o"
        rc = run([cc, "-std=c11", "-O1", f"-DWC3_DEBUG={debug}",
                  "-DWC3_DISPATCH_PRODUCT=1", "-Wall", "-Wextra", "-Werror",
                  *sectioned, "-I" + str(work), *include, "-c",
                  str(ROOT / "tests" / "dispatch_test.c"),
                  "-o", str(obj_test)])
        if rc != 0:
            return rc

        exe = work / f"dispatch_product_test{suffix}.exe"
        rc = run([cc, str(obj_disp), str(obj_test),
                  "-Wl,--gc-sections", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_pass9_release_preprocess() -> int:
    """DirectSound audio: the timer and dead-end WINMM guard install in both
    variants."""
    cc = gcc()
    if not cc:
        print("pass9 release preprocess: unavailable (no host C compiler)")
        return 2

    work = BUILD / "pass9_release_preprocess"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    funcs = work / "funcs.h"
    funcs.write_text(
        "#define LIFTED_FUNCS(X) X(00400000) X(00400004) X(35000000)\n",
        encoding="ascii")
    gen_list = work / "boot_dispatch_list.h"
    gen_hash = work / "boot_dispatch_hash.h"
    rc = run_host_tool("gen_boot_dispatch",
                       ["--list", str(funcs), "--prefix", "004",
                        "--out", str(gen_list), "--hash-out", str(gen_hash)])
    if rc != 0:
        return rc

    include_dirs = [
        ROOT / "runtime" / "cpu",
        ROOT / "runtime" / "guest",
        ROOT / "runtime" / "boot",
        ROOT / "runtime" / "hle",
        ROOT / "runtime" / "hle" / "android",
        ROOT / "runtime" / "platform",
        ROOT / "runtime" / "platform" / "android",
        ROOT / "runtime" / "diag",
    ]
    include_dirs.extend(
        path for path in (ROOT / "runtime" / "hle").rglob("*")
        if path.is_dir())
    include = ["-I" + str(path) for path in include_dirs]
    dispatch = ROOT / "runtime" / "boot" / "dispatch_boot.c"

    def preprocess(debug: int) -> str:
        cmd = _with_ccache([
            cc, "-std=c11", "-E", "-P", f"-DWC3_DEBUG={debug}",
            "-I" + str(work), *include, str(dispatch)])
        print("+ " + " ".join(str(x) for x in cmd))
        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                              errors="replace")
        if proc.returncode != 0:
            print(proc.stderr, file=sys.stderr)
            raise RuntimeError("dispatch preprocessing failed")
        return proc.stdout

    try:
        release = preprocess(0)
        debug = preprocess(1)
    except RuntimeError:
        return 1

    timer = "wc3_hle_mss_timer_install"
    guard = "wc3_hle_winmm_guard_install"
    dsound = "wc3_hle_dsound_install"
    problems = []
    for label, text in (("release", release), ("debug", debug)):
        for name in (timer, guard, dsound):
            if name not in text:
                problems.append(f"{label} dispatch lost {name}")
        if "wc3_hle_winmm_waveout_install" in text:
            problems.append(f"{label} dispatch still installs old waveOut")
        if "wc3_hle_winmm_fast_bind_rows" in text:
            problems.append(f"{label} dispatch still uses old fast-bind")
    if problems:
        for problem in problems:
            print(f"pass9_release_preprocess: {problem}", file=sys.stderr)
        return 1
    print("pass9_release_preprocess: release and debug install timer, guard, and DirectSound")
    return 0


def test_no_softfloat() -> int:
    """Exact SoftFloat x87 guard (kept under its historical test name)."""
    return run([sys.executable, str(ROOT / "tools" / "check_x87_guard.py")])


def test_splitcorpus_packing() -> int:
    """O-23: keep the component-aware planner in the splitter source."""
    return run([sys.executable, str(ROOT / "tools" / "check_splitcorpus_packing.py")])


def test_splitcorpus_order() -> int:
    """O-23: splitcorpus must emit caller/callee neighbours together."""
    exe = ROOT / "build" / "lift-tools" / "splitcorpus.exe"
    if not exe.is_file():
        print("splitcorpus_order: unavailable (prebuilt splitcorpus.exe missing)")
        return 2
    work = BUILD / "splitcorpus_order"
    if work.exists():
        shutil.rmtree(work)
    outdir = work / "out"
    outdir.mkdir(parents=True)
    src = work / "fixture.c"
    src.write_text(
        "void L_00401000(CPU *c) {\n"
        "    dispatch(c, 0x00404000u);\n"
        "}\n"
        "void L_00402000(CPU *c) {\n"
        "    dispatch(c, 0x00402010u);\n"
        "}\n"
        "void L_00404000(CPU *c) {\n"
        "    dispatch(c, 0x00401000u);\n"
        "}\n"
        "void L_00403000(CPU *c) {\n"
        "    dispatch(c, 0x00403010u);\n"
        "}\n",
        encoding="ascii")
    rc = run([str(exe), str(src), str(outdir), "o23", "500", "16"])
    if rc != 0:
        return rc
    chunks = sorted(outdir.glob("o23_*.c"))
    if len(chunks) != 1:
        print(f"splitcorpus_order: expected 1 chunk, got {len(chunks)}")
        return 1
    order = re.findall(r"^void L_([0-9A-Fa-f]+)\(",
                       chunks[0].read_text(encoding="ascii"), re.M)
    expected = ["00401000", "00404000", "00402000", "00403000"]
    if order != expected:
        print(f"splitcorpus_order: got {order}, expected {expected}")
        return 1
    print("splitcorpus_order: graph order verified")
    return 0


def test_splitcorpus_source_order() -> int:
    """O-23: rebuild splitcorpus from source and verify the graph order."""
    cc = gcc()
    if not cc:
        print("splitcorpus_source_order: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "splitcorpus_source.exe"
    source = ROOT / "tools" / "lift" / "csrc_local" / "splitcorpus.c"
    dirwalk = ROOT / "tools" / "lift" / "csrc_local" / "dirwalk.c"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra",
        "-I" + str(source.parent),
        str(source), str(dirwalk), "-o", str(exe),
    ])
    if rc != 0:
        return rc
    work = BUILD / "splitcorpus_source_order"
    if work.exists():
        shutil.rmtree(work)
    outdir = work / "out"
    outdir.mkdir(parents=True)
    src = work / "fixture.c"
    src.write_text(
        "void L_00401000(CPU *c) {\n"
        "    dispatch(c, 0x00404000u);\n"
        "}\n"
        "void L_00402000(CPU *c) {\n"
        "    dispatch(c, 0x00402010u);\n"
        "}\n"
        "void L_00404000(CPU *c) {\n"
        "    dispatch(c, 0x00401000u);\n"
        "}\n"
        "void L_00403000(CPU *c) {\n"
        "    dispatch(c, 0x00403010u);\n"
        "}\n",
        encoding="ascii")
    rc = run([str(exe), str(src), str(outdir), "o23src", "500", "16"])
    if rc != 0:
        return rc
    chunks = sorted(outdir.glob("o23src_*.c"))
    if len(chunks) != 1:
        print(f"splitcorpus_source_order: expected 1 chunk, got {len(chunks)}")
        return 1
    order = re.findall(r"^void L_([0-9A-Fa-f]+)\(",
                       chunks[0].read_text(encoding="ascii"), re.M)
    expected = ["00401000", "00404000", "00402000", "00403000"]
    if order != expected:
        print(f"splitcorpus_source_order: got {order}, expected {expected}")
        return 1
    print("splitcorpus_source_order: source graph order verified")
    return 0


def test_dxvk3_gate() -> int:
    """DXVK 3.1.1: Turnip below 26.0.0 must stay on 1.10.3."""
    cc = gcc()
    if not cc:
        print("dxvk3_gate: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "dxvk3_gate_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "gfx" / "android"),
        str(ROOT / "tests" / "dxvk3_gate_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_dxvk_probe_cache() -> int:
    """O-25: a second Vulkan probe is served from the process memo."""
    cc = gcc()
    if not cc:
        print("dxvk_probe_cache: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "dxvk_probe_cache_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "diag"),
        str(ROOT / "runtime" / "gfx" / "dxvk_probe_cache.c"),
        str(ROOT / "tests" / "dxvk_probe_cache_test.c"),
        str(ROOT / "tests" / "dxvk_probe_cache_real_stub.c"),
        "-pthread", "-Wl,--wrap=wc3_vulkan_major_minor",
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_vulkan_driver_package() -> int:
    """ADR-036/DRV-1..DRV-13: ADPkg directory and registry contract."""
    cc = gcc()
    if not cc:
        print("vulkan_driver_package: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "vulkan_driver_package_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        str(ROOT / "runtime" / "platform" / "android" /
            "vulkan_driver_package.c"),
        str(ROOT / "tests" / "vulkan_driver_package_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_kernel32_file() -> int:
    """O-26/O-27: leaf-case cache and live invalidation on the M5 seam."""
    cc = gcc()
    if not cc:
        print("kernel32_file: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "file"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "file"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "file" /
            "kernel32_file_hle.c"),
        str(ROOT / "tests" / "kernel32_file_test.c"),
        "-pthread",
        "-Wl,--wrap=access",
    ]
    for name, debug, tag in (
            ("kernel32_file_test_debug.exe", 1, 1),
            ("kernel32_file_test_release.exe", 0, 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_HLE={tag}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_lazy_pf_corpus() -> int:
    """W9/P-23: -DWC3_LAZY_PF=1 needs WC3_PF(c) readers in the corpus.

    The switch stores the result byte in CPU.pf, so a generated file that still
    reads the field directly would compare a byte against a bit.  The scan is
    the same one cmake/Wc3ReliftedCorpus.cmake runs at configure time.
    """
    script = ROOT / "tools" / "analysis" / "check_lazy_pf_corpus.py"
    rc = run([sys.executable, str(script), "--self-test"])
    if rc != 0:
        return rc
    corpus = ROOT / "build" / "corpus-full"
    if not corpus.is_dir():
        print("lazy PF corpus: source self-test only (no build/corpus-full)")
        return 0
    return run([sys.executable, str(script), "--corpus", str(corpus)])


def test_profile_compare() -> int:
    """PM-19: the capture diff parses both report layouts and stays exact.

    The comparator never claims a speedup; this gate only proves that it reads
    a flat `simpleperf report` correctly (percentage and count columns, single
    -space legacy rows, C++ symbols with spaces), that a self-comparison is
    exactly zero, and that the series mode takes medians with a missing
    symbol counted as zero.
    """
    script = ROOT / "tools" / "analysis" / "compare_simpleperf.py"
    return run([sys.executable, str(script), "--self-test"])


def test_shell_syntax() -> int:
    """T0: every shipped shell script parses before anyone has to run it.

    `tools/android/*.sh` drives the product build and the CP-0 capture, and a
    syntax error in them is otherwise found only when the command is typed --
    or, worse, after a long build has started.  `bash -n` is a pure parse: no
    execution, no assets, no device.  A host without bash reports
    `unavailable` instead of passing.
    """
    bash = shutil.which("bash")
    if not bash:
        print("shell syntax: unavailable (no bash)")
        return 0
    scripts = sorted(p for p in (ROOT / "tools").rglob("*.sh")
                     if "third_party" not in p.parts)
    if not scripts:
        print("shell syntax: unavailable (no scripts under tools/)")
        return 0

    # Negative control: a detector that accepts a broken script would make
    # every green run meaningless.
    with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False) as fh:
        fh.write("if then\n")
        probe = fh.name
    try:
        bad = subprocess.run([bash, "-n", probe], capture_output=True, text=True)
    finally:
        os.unlink(probe)
    if bad.returncode == 0:
        print("shell syntax: FAILED detector accepted an unparsable script")
        return 1

    failures = []
    for path in scripts:
        result = subprocess.run([bash, "-n", str(path)],
                                capture_output=True, text=True)
        if result.returncode != 0:
            detail = (result.stderr or result.stdout).strip().splitlines()
            failures.append(f"{path.relative_to(ROOT)}: "
                            f"{detail[0] if detail else 'parse failed'}")
    if failures:
        for line in failures:
            print(f"shell syntax: FAILED {line}")
        return 1
    print(f"shell syntax: OK ({len(scripts)} script(s))")
    return 0


def test_perf_log_summary() -> int:
    """W0: the counter-log summary picks the last complete dump and is exact.

    The tool never declares a gain; this gate proves that it finds the last
    complete `[perf]` group instead of the first, keeps an incomplete group
    from replacing a complete one, treats a counter that went backwards as a
    process restart, reports a pending-FN-tail gap as a gap (not an error,
    because that path has no bump), and cross-checks the fast path against the
    wrapper.  It also pins the frames-probe field order against the parser,
    because that line is the only source of the PM-19 frame pair.
    """
    script = ROOT / "tools" / "analysis" / "summarize_perf_log.py"
    rc = run([sys.executable, str(script), "--self-test"])
    if rc != 0:
        return rc
    return _check_probe_contracts(script)


def test_corpus_identity() -> int:
    """G-05: the sealed manifest digest must match the real input hash.

    corpusinput.exe and corpus.sha256 are build artefacts, so a clean checkout
    honestly reports `unavailable` instead of a pass (V1.2).
    """
    tool = ROOT / "build" / "lift-tools" / "corpusinput.exe"
    digest = ROOT / "reports" / "generated" / "corpus.sha256"
    if not tool.is_file() or not digest.is_file():
        print("corpus identity: unavailable (run build_tools.ps1 and "
              "corpusinput prepare / corpus hash)")
        return 2
    return run([str(tool), "verify",
                "--layout", str(ROOT / "config" / "layout.1.27b.json"),
                "--hash", str(digest),
                "--evidence", str(ROOT / "reports" / "generated" / "gate_status.json")])


def test_atomic_lift() -> int:
    """T0/V5.9: relifted C uses atomic helpers for memory xchg and lock RMW."""
    tool = ROOT / "build" / "lift-tools" / "atomiccheck.exe"
    corpus = ROOT / "build" / "corpus-full"
    manifest = corpus / "corpus_manifest.json"
    if not tool.is_file() or not manifest.is_file():
        print("atomic lift: unavailable (run build_tools.ps1 and relift)")
        return 2
    try:
        data = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"atomic lift: unavailable (manifest: {exc})")
        return 2
    files = []
    for module in data.get("modules", []):
        name = module.get("name")
        if not name:
            continue
        for kind in ("seed", "closed"):
            path = corpus / name / f"{kind}.c"
            if path.is_file():
                files.append(path)
    if not files:
        print("atomic lift: unavailable (manifest has no corpus sources)")
        return 2
    (ROOT / "reports" / "generated").mkdir(parents=True, exist_ok=True)
    args = [str(tool), "--require-any",
            "--report", str(ROOT / "reports" / "generated" / "corpus_atomic.json")]
    for path in files:
        args.extend(["--file", str(path)])
    return run(args)


def test_posix_shim() -> int:
    """BP-8.3: every compiled tool source builds in the POSIX branch.

    The pinned csrc/*.c files are byte-frozen, so portability comes from the
    include-path shim.  WC3_FORCE_POSIX selects that branch even on a Windows
    host; on real POSIX it is harmless because _WIN32 is undefined.
    """
    cc = gcc()
    if not cc:
        print("posix shim: unavailable (no host C compiler)")
        return 2
    shim = ROOT / "tools" / "lift" / "posix_shim"
    csrc = ROOT / "tools" / "lift" / "csrc"
    local = ROOT / "tools" / "lift" / "csrc_local"
    inc = ROOT / "third_party" / "capstone" / "include"
    if not (shim / "windows.h").is_file():
        print("posix shim: unavailable (shim header missing)")
        return 2
    files = sorted(csrc.glob("*.c")) + sorted(local.glob("*.c"))
    # liftcore.c includes the generated state_hooks_gen.h.  It is produced by
    # gen_state_hooks.py (build_tools.sh writes it next to the tools); when the
    # host tools have not been built yet, generate it here instead of failing
    # the gate for a missing generated header.
    gen_inc = LIFT_TOOLS
    if not (gen_inc / "state_hooks_gen.h").is_file():
        gen_inc = BUILD / "posix_shim_include"
        gen_inc.mkdir(parents=True, exist_ok=True)
        rc = _execute([sys.executable,
                       str(ROOT / "tools" / "lift" / "gen_state_hooks.py"),
                       "--out", str(gen_inc / "state_hooks_gen.h")])
        if rc != 0 or not (gen_inc / "state_hooks_gen.h").is_file():
            print("posix shim: unavailable (state_hooks_gen.h missing)")
            return 2
    common = [cc, "-fsyntax-only", "-std=c11", "-Wall", "-Wextra",
              "-DWC3_FORCE_POSIX", "-I", str(shim), "-I", str(local),
              "-I", str(csrc), "-I", str(inc), "-I", str(gen_inc)]
    failed: list[str] = []
    warnings = 0
    for src in files:
        proc = subprocess.run(_with_ccache([*common, str(src)]), cwd=ROOT,
                              capture_output=True, text=True)
        if proc.returncode != 0:
            failed.append(src.name)
            print(proc.stderr.strip()[:400], file=sys.stderr)
        elif proc.stderr.strip():
            warnings += 1
    print(f"posix shim: {len(files) - len(failed)}/{len(files)} sources, "
          f"{warnings} pre-existing warning(s)")
    if failed:
        print("posix shim FAILED: " + ", ".join(failed), file=sys.stderr)
        return 1
    return 0


def test_guest_runner() -> int:
    cc = gcc()
    if not cc:
        print("guest runner: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "app"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "tests"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "app" / "guest_runner.c"),
        str(ROOT / "runtime" / "ipc" / "mailbox.c"),
        str(ROOT / "runtime" / "platform" / "platform.c"),
        str(ROOT / "tests" / "fake_platform.c"),
        str(ROOT / "tests" / "guest_runner_test.c"),
        "-pthread",
    ]
    for name, debug in (("guest_runner_test_debug.exe", 1),
                        ("guest_runner_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_asset_api() -> int:
    cc = gcc()
    if not cc:
        print("asset API: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "app"),
        "-I" + str(ROOT / "runtime" / "platform"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "app" / "asset_check.c"),
        str(ROOT / "tests" / "asset_api_test.c"),
    ]
    for name, debug in (("asset_api_test_debug.exe", 1),
                        ("asset_api_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_asset_snapshot() -> int:
    """T0: O-45 snapshot growth, truncation and open-failure state."""
    cc = gcc()
    if not cc:
        print("asset snapshot: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "asset_snapshot_test.exe"
    return run([
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        str(ROOT / "runtime" / "platform" / "android" / "asset_snapshot.c"),
        str(ROOT / "tests" / "asset_snapshot_test.c"),
        "-o", str(exe),
    ]) or run([str(exe)])


def test_platform_contract() -> int:
    return run([sys.executable, str(ROOT / "tools" / "check_arch.py"),
                "--platform-contract", "--concurrency", "--lifecycle", "--release"])


def test_platform_headless() -> int:
    """T0: the verification platform implements all Wc3Platform APIs.

    Real host primitives (memory, files, threads, sync) plus null
    window/audio/surface.  No corpus and no device are required.
    """
    cc = gcc()
    if not cc:
        print("platform headless: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "platform" / "headless"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    headless = ROOT / "runtime" / "platform" / "headless"
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "platform" / "platform.c"),
        str(headless / "headless_mem.c"),
        str(headless / "headless_file.c"),
        str(headless / "headless_time.c"),
        str(headless / "headless_schedule.c"),
        str(headless / "headless_sched.c"),
        str(headless / "headless_thread.c"),
        str(headless / "headless_sync.c"),
        str(headless / "headless_services.c"),
        str(headless / "headless_init.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        str(ROOT / "tests" / "platform_headless_test.c"),
        "-pthread",
    ]
    for name, debug in (("platform_headless_test_debug.exe", 1),
                        ("platform_headless_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_guest_memory() -> int:
    """T0: dynamic range page hints stay hints and are updated on remove."""
    cc = gcc()
    if not cc:
        print("guest memory: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    exe = BUILD / "guest_memory_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        *include,
        str(ROOT / "tests" / "guest_memory_test.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        "-pthread",
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_hle_guest_mem() -> int:
    """T0: guest_commit publishes to the single target range registry."""
    cc = gcc()
    if not cc:
        print("hle guest memory: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    exe = BUILD / "hle_guest_mem_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        *include,
        str(ROOT / "tests" / "hle_guest_mem_test.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_cs_table() -> int:
    """T0: guest critical-section table keeps one mutex per address, is
    recursive, wins the create race, and does not scan (CP-3)."""
    cc = gcc()
    if not cc:
        print("cs table: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "cs_table_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        str(ROOT / "tests" / "cs_table_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_pe_dynamic() -> int:
    """T0: strict dynamic PE mapping, relocations and imports."""
    cc = gcc()
    if not cc:
        print("pe dynamic: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
    ]
    exe = BUILD / "pe_dynamic_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DWC3_DEBUG=0",
        *include,
        str(ROOT / "tests" / "pe_dynamic_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_guest_image() -> int:
    """T0: dynamic image placement excludes the static layout and lowmem."""
    cc = gcc()
    if not cc:
        print("guest image: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "third_party" / "dxvk" / "shim"),
    ]
    exe = BUILD / "guest_image_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DWC3_DEBUG=0",
        *include,
        str(ROOT / "tests" / "guest_image_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_dxvk_movemask() -> int:
    """T0: the DXVK shim keeps x86 movemask byte order and sign bits."""
    cc = gcc()
    if not cc:
        print("dxvk movemask: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "dxvk_movemask_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        str(ROOT / "tests" / "dxvk_movemask_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_window_settle() -> int:
    """T0: cold-start surface settle rule shared with the Android shell."""
    cc = gcc()
    if not cc:
        print("window settle: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "apps" / "android_gameactivity" / "src" / "main" /
                    "cpp"),
    ]
    for name, debug in (("window_settle_test_debug.exe", 1),
                        ("window_settle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([
            cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            *include, f"-DWC3_DEBUG={debug}",
            str(ROOT / "tests" / "window_settle_test.c"),
            "-o", str(exe),
        ])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_dsound_hle() -> int:
    """DirectSound activation: synthetic DSOUND.DLL, Mss32 probe, voice path."""
    cc = gcc()
    if not cc:
        print("dsound hle: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "dsound"),
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "dsound" / "dsound_hle.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        str(ROOT / "tests" / "dsound_hle_test.c"),
    ]
    for name, debug in (("dsound_hle_test_debug.exe", 1),
                        ("dsound_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_HLE={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_winmm_guard_timer() -> int:
    """T0: dead-end waveOut rows and the standalone Mss32 USER32 timer."""
    cc = gcc()
    if not cc:
        print("winmm guard/timer: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "winmm"),
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
    ]
    common = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *include,
        str(ROOT / "runtime" / "hle" / "win32" / "winmm" / "winmm_guard_hle.c"),
        str(ROOT / "runtime" / "hle" / "win32" / "winmm" / "mss_timer_hle.c"),
        str(ROOT / "tests" / "winmm_guard_timer_test.c"),
    ]
    for name, debug in (("winmm_guard_timer_test_debug.exe", 1),
                        ("winmm_guard_timer_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_AUDIO={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_ws2_32_hle() -> int:
    """T0: winsock ordinal split, guest layouts, AcceptEx/IOCP bridge."""
    cc = gcc()
    if not cc:
        print("ws2_32 hle: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "ws2_32"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "ws2_32" / "ws2_32_hle.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        str(ROOT / "tests" / "ws2_32_hle_test.c"),
        "-pthread",
    ]
    for name, debug in (("ws2_32_hle_test_debug.exe", 1),
                        ("ws2_32_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_NET={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_release_hygiene() -> int:
    """T0: BV-10 marker/source self-test and the live source audit."""
    rc = run([
        sys.executable,
        str(ROOT / "tools" / "check_release_hygiene.py"),
        "--self-test",
    ])
    if rc != 0:
        return rc
    return run([
        sys.executable,
        str(ROOT / "tools" / "check_release_hygiene.py"),
        "--source-audit",
    ])


def test_null_gfx() -> int:
    """T0: canonical D3D9 stream and the three V5.9 invariants."""
    cc = gcc()
    if not cc:
        print("null gfx: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "gfx" / "null"),
        str(ROOT / "runtime" / "gfx" / "null" / "null_stream.c"),
        str(ROOT / "runtime" / "gfx" / "null" / "null_invariants.c"),
        str(ROOT / "tests" / "null_gfx_test.c"),
    ]
    for name, debug in (("null_gfx_test_debug.exe", 1),
                        ("null_gfx_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_difftest() -> int:
    """T1 harness self-test (V5.4): corrupted stream/save/marker fail."""
    return run([sys.executable, str(ROOT / "tools" / "difftest.py"), "self-test"])


def test_dispatch() -> int:
    cc = gcc()
    if not cc:
        print("dispatch: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generated = BUILD / "wc3_dispatch.c"
    rc = run([sys.executable, str(ROOT / "tools" / "gen_dispatch.py"),
              str(ROOT / "tests" / "fixtures" / "lifted_list.h"), str(generated)])
    if rc != 0:
        return rc
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "abi"),
        "-I" + str(BUILD),
        "-I" + str(ROOT / "tests" / "fixtures"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(generated),
        str(ROOT / "runtime" / "hle" / "abi" / "hle_abi.c"),
        str(ROOT / "tests" / "dispatch_test.c"),
    ]
    for name, debug in (("dispatch_test_debug.exe", 1),
                        ("dispatch_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_direct_call() -> int:
    """P0-1 contract: devirtualized calls must drain deferred tail targets."""
    cc = gcc()
    if not cc:
        print("direct_call: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "direct_call_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "guest"),
        str(ROOT / "tests" / "direct_call_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_gs_cookie_call() -> int:
    """MSVC /GS helper: exact success, mismatch, depth and drain order."""
    cc = gcc()
    if not cc:
        print("gs_cookie_call: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "gs_cookie_call_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        str(ROOT / "tests" / "gs_cookie_call_test.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        str(ROOT / "runtime" / "guest" / "gs_cookie_call.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


# R4: case bodies live in same-module parts.  exec keeps the shared
# helpers and the TESTS registry in one namespace, so the split cannot
# change how a gate is called or which helper it sees.
for _part in ('run_tests_part01.py', 'run_tests_part02.py',
              'run_tests_part03.py', 'run_tests_part04.py'):
    _part_path = Path(__file__).with_name(_part)
    exec(compile(_part_path.read_text(encoding="utf-8"),
                str(_part_path), "exec"), globals())

TESTS = {
    "native_press_barrier": test_native_press_barrier,
    "group_chord": test_group_chord,
    "inventory_gesture": test_inventory_gesture,
    "hero_target": test_hero_target,
    "cpu_helpers": test_cpu_helpers,
    "flags_lazy_pf": test_flags_lazy_pf,
    "perf_counters": test_perf_counters,
    "cpu_selftest": test_cpu_selftest,
    "thread_affinity": test_thread_affinity,
    "affinity_report": test_affinity_report,
    "grid_pattern": test_grid_pattern,
    "present_scale": test_present_scale,
    "hle_abi": test_hle_abi,
    "direct_call": test_direct_call,
    "direct_call_multi_tu": test_direct_call_multi_tu,
    "gs_cookie_call": test_gs_cookie_call,
    "guest_base_local": test_guest_base_local,
    "guest_base_pass": test_guest_base_pass,
    "devirtualize_pass": test_devirtualize_pass,
    "dead_flags_pass": test_dead_flags_pass,
    "patch_pipeline": test_patch_pipeline,
    "leaf_call_pass": test_leaf_call_pass,
    "elf_ab": test_elf_ab,
    "tree_hash": test_tree_hash,
    "x87_fpsr_pass": test_x87_fpsr_pass,
    "x87_invalid_outline_pass": test_x87_invalid_outline_pass,
    "lift_cond_fold": test_lift_cond_fold,
    "lift_flag_plan": test_lift_flag_plan,
    "lift_x87_summary": test_lift_x87_summary,
    "save_list_display_pass": test_save_list_display_pass,
    "required_save_fixes": test_required_save_fixes,
    "w3l_compat": test_w3l_compat,
    "w3l_compat_pass": test_w3l_compat_pass,
    "w3l_defaults": test_w3l_defaults,
    "return_address_elide_pass": test_return_address_elide_pass,
    "flag_read_audit": test_flag_read_audit,
    "audit_tls": test_audit_tls,
    "corpus_flag_policy": test_corpus_flag_policy,
    "pass5_build_guards": test_pass5_build_guards,
    "thin_split": test_thin_split,
    "pass6_build_guards": test_pass6_build_guards,
    "pass7_build_guards": test_pass7_build_guards,
    "audio_tap": test_audio_tap,
    "audio_snapshot": test_audio_snapshot,
    "pass11_tree_snapshot": test_pass11_tree_snapshot,
    "pass9_build_guards": test_pass9_build_guards,
    "pass9_release_preprocess": test_pass9_release_preprocess,
    "icf_audit": test_icf_audit,
    "plt_audit": test_plt_audit,
    "pass8_static_audit": test_pass8_static_audit,
    "wait_clock_audit": test_wait_clock_audit,
    "gva_fold": test_gva_fold,
    "module_registry": test_module_registry,
    "corpus_binding": test_corpus_binding,
    "game_state": test_game_state,
    "state_hooks": test_state_hooks,
    "overlay_mode": test_overlay_mode,
    "profile_simple": test_profile_simple,
    "profile_dp": test_profile_dp,
    "mailbox_set": test_mailbox_set,
    "hle_time": test_hle_time,
    "hle_process": test_hle_process,
    "user32_window": test_user32_window,
    "window_facts": test_window_facts,
    "user_object": test_user_object,
    "user32_display": test_user32_display,
    "hle_system": test_hle_system,
    "hle_memory": test_hle_memory,
    "hle_string": test_hle_string,
    "hle_resource": test_hle_resource,
    "comctl32_imagelist": test_comctl32_imagelist,
    "gdi_dc": test_gdi_dc,
    "gdi_objects": test_gdi_objects,
    "gdi_device": test_gdi_device,
    "gdi_palette": test_gdi_palette,
    "dragdrop": test_dragdrop,
    "scroll_hle": test_scroll_hle,
    "user32_menu": test_user32_menu,
    "registry_hle": test_registry_hle,
    "msvcr80_heap": test_msvcr80_heap,
    "guest_heap": test_guest_heap,
    "msvcr80_math": test_msvcr80_math,
    "msvcr80_file": test_msvcr80_file,
    "msvcr80_stdio": test_msvcr80_stdio,
    "msvcr80_convert": test_msvcr80_convert,
    "msvcr80_crt": test_msvcr80_crt,
    "msvcr80_secure": test_msvcr80_secure,
    "msvcr80_error": test_msvcr80_error,
    "msvcr80_sort": test_msvcr80_sort,
    "msvcr80_qsort_oracle": test_msvcr80_qsort_oracle,
    "msvcr80_time": test_msvcr80_time,
    "msvcr80_string": test_msvcr80_string,
    "msvcr80_rand": test_msvcr80_rand,
    "hle_bridge": test_hle_bridge,
    "pass4_build": test_pass4_build,
    "controls_idle": test_controls_idle,
    "controls_mode": test_controls_mode,
    "direct_touch": test_direct_touch,
    "direct_touch_minimap": test_direct_touch_minimap,
    "direct_touch_inventory": test_direct_touch_inventory,
    "direct_touch_command": test_direct_touch_command,
    "direct_touch_lifted": test_direct_touch_lifted,
    "direct_touch_production": test_direct_touch_production,
    "direct_touch_live_empty_burrow": test_direct_touch_live_empty_burrow,
    "direct_touch_live_burrow_cargohold":
        test_direct_touch_live_burrow_cargohold,
    "direct_touch_live_airship": test_direct_touch_live_airship,
    "direct_touch_live_eaom": test_direct_touch_live_eaom,
    "direct_touch_live_moonwell": test_direct_touch_live_moonwell,
    "direct_touch_action_contract": test_direct_touch_action_contract,
    "direct_touch_wiring": test_direct_touch_wiring,
    "gesture_lifetime": test_gesture_lifetime,
    "gesture_button_swipe": test_gesture_button_swipe,
    "gesture_mode": test_gesture_mode,
    "input_adapter": test_input_adapter,
    "overlay": test_overlay,
    "file_layout": test_file_layout,
    "no_junk": test_no_junk,
    "docs": test_docs,
    "upstream_pin": test_upstream_pin,
    "layout": test_layout,
    "config_schema": test_config_schema,
    "corpus_identity": test_corpus_identity,
    "profile_corpus": test_profile_corpus,
    "boot_dispatch_hash": test_boot_dispatch_hash,
    "boot_dispatch_compile": test_boot_dispatch_compile,
    "dispatch_product": test_dispatch_product,
    "boot_dispatch_runtime": test_boot_dispatch_runtime,
    "no_softfloat": test_no_softfloat,
    "splitcorpus_packing": test_splitcorpus_packing,
    "splitcorpus_order": test_splitcorpus_order,
    "splitcorpus_source_order": test_splitcorpus_source_order,
    "dxvk3_gate": test_dxvk3_gate,
    "dxvk_probe_cache": test_dxvk_probe_cache,
    "vulkan_driver_package": test_vulkan_driver_package,
    "kernel32_file": test_kernel32_file,
    "atomic_lift": test_atomic_lift,
    "lazy_pf_corpus": test_lazy_pf_corpus,
    "profile_compare": test_profile_compare,
    "perf_log_summary": test_perf_log_summary,
    "shell_syntax": test_shell_syntax,
    "posix_shim": test_posix_shim,
    "dispatch": test_dispatch,
    "imports": test_imports,
    "thread_audit": test_thread_audit,
    "guest_runner": test_guest_runner,
    "asset_api": test_asset_api,
    "asset_snapshot": test_asset_snapshot,
    "platform_contract": test_platform_contract,
    "platform_headless": test_platform_headless,
    "guest_memory": test_guest_memory,
    "hle_guest_mem": test_hle_guest_mem,
    "cs_table": test_cs_table,
    "pe_dynamic": test_pe_dynamic,
    "guest_image": test_guest_image,
    "dxvk_movemask": test_dxvk_movemask,
    "window_settle": test_window_settle,
    "dsound_hle": test_dsound_hle,
    "ole32_hle": test_ole32_hle,
    "hle_cursor127": test_hle_cursor127,
    "hle_widescreen127": test_hle_widescreen127,
    "bolt_release_contract": test_bolt_release_contract,
    "winmm_guard_timer": test_winmm_guard_timer,
    "ws2_32_hle": test_ws2_32_hle,
    "release_hygiene": test_release_hygiene,
    "null_gfx": test_null_gfx,
    "difftest": test_difftest,
    "aa_halo": test_aa_halo,
    "aa_protocol": test_aa_protocol,
    "aa_keys": test_aa_keys,
    "aa_methods": test_aa_methods,
    "aa_blobs": test_aa_blobs,
    "aa_ubo": test_aa_ubo,
    "aa_mask": test_aa_mask,
    "aa_state": test_aa_state,
    "aa_maskflow": test_aa_maskflow,
    "aa_modes": test_aa_modes,
    "aa_present_compile": test_aa_present_compile,
}

T0_TESTS = list(TESTS)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--test", action="append", choices=sorted(TESTS))
    parser.add_argument("--unit", action="store_true",
                        help="run all asset-free T0 gates")
    parser.add_argument("--t1", action="store_true",
                        help="run the Windows oracle difftest gate")
    parser.add_argument("--t2", action="store_true",
                        help="run the Android device end-to-end gate")
    parser.add_argument("--e2e", action="store_true",
                        help="alias for --t2")
    parser.add_argument("--list", action="store_true")
    args = parser.parse_args(argv)
    if args.list:
        for name in TESTS:
            print(name)
        print("t1")
        print("t2")
        return 0

    if not _CCACHE:
        print("ccache: unavailable; host tests run without a compiler cache",
              file=sys.stderr)

    modes = [args.unit, args.t1, args.t2, args.e2e]
    if sum(bool(x) for x in modes) > 1:
        parser.error("choose one of --unit, --t1, --t2, --e2e")
    if args.test and any(modes):
        parser.error("--test cannot be combined with a gate mode")

    if args.t1:
        names = ["t1"]
    elif args.t2 or args.e2e:
        names = ["t2"]
    elif args.unit:
        names = T0_TESTS
    else:
        names = args.test or list(TESTS)

    functions = dict(TESTS)
    functions["t1"] = test_t1
    functions["t2"] = test_t2
    strict = bool(args.test or any(modes))

    unavailable: list[str] = []
    failed: list[str] = []
    for name in names:
        print(f"=== {name} ===")
        rc = functions[name]()
        if rc == 2:
            unavailable.append(name)
        elif rc != 0:
            failed.append(name)
    if failed:
        print("FAILED: " + ", ".join(failed), file=sys.stderr)
        return 1
    if unavailable:
        print("UNAVAILABLE (not pass): " + ", ".join(unavailable), file=sys.stderr)
        if strict:
            return 2
        return 0
    print("ALL AVAILABLE TESTS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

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
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "host"

# The guest executor is split across the routing core and the extracted
# camera, grid, hero, inventory, command, portrait, field, minimap, geometry
# and trace units.  Textual architecture gates read the whole executor, not
# one file, so a later split cannot hide a wiring regression from the scanner.
DT_EXECUTOR_SOURCES = (
    ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch.c",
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
                arg.startswith("-Wl,"))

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
    exe = BUILD / "cpu_helpers_test.exe"
    obj = BUILD / "cpu_helpers_test.o"
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
    ]
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
              *include, "-c", str(ROOT / "tests" / "cpu_helpers_test.c"),
              "-o", str(obj)])
    if rc != 0:
        return rc
    rc = run([cc, str(obj), "-lm", "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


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
    """T0: native x87 codec, BCD, environment, tags and rounding."""
    cc = gcc()
    if not cc:
        print("cpu selftest: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "cpu_selftest.exe"
    obj = BUILD / "cpu_selftest.o"
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
    ]
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
              *include, "-c", str(ROOT / "tests" / "cpu_selftest.c"),
              "-o", str(obj)])
    if rc != 0:
        return rc
    rc = run([cc, str(obj), "-lm", "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_hle_abi() -> int:
    cc = gcc()
    if not cc:
        print("hle ABI: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "abi"),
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


def test_layout() -> int:
    # G-05: the canonical gate must refuse a corpus with no sealed identity.
    return run([sys.executable, str(ROOT / "tools" / "check_layout.py"),
                "--corpus", "1.27b", "--require-corpus"])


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


def test_pass5_build_guards() -> int:
    """O-52/O-55: native TLS, mandatory relift, no SoftFloat, hardening on."""
    cmake = (ROOT / "CMakeLists.txt").read_text(
        encoding="utf-8", errors="replace")
    legacy = (ROOT / "cmake" / "Wc3LegacyBoot.cmake").read_text(
        encoding="utf-8", errors="replace")
    build_app = (ROOT / "tools" / "android" / "build_app.ps1").read_text(
        encoding="utf-8", errors="replace")
    build_apk = (ROOT / "tools" / "android" / "build_apk.ps1").read_text(
        encoding="utf-8", errors="replace")
    problems: list[str] = []

    if "set(_wc3_native_tls_default ON)" not in cmake:
        problems.append("CMake does not default native TLS ON for products")
    if "WC3_SOFTFLOAT_CONTEXT" in cmake:
        problems.append("CMake still exposes the SoftFloat context option")
    if "wc3_softfloat" in legacy:
        problems.append("Wc3LegacyBoot.cmake still references wc3_softfloat")
    if "no_softfloat_symbols" not in cmake:
        problems.append("CMake is missing the post-link no_softfloat gate")
    if "SoftFloat was removed from the product" not in legacy:
        problems.append("Wc3LegacyBoot.cmake does not reject the legacy corpus")
    hardening = ('option(WC3_HOST_HARDENING\n'
                 '       "Keep NDK stack-protector and Fortify on non-corpus '
                 'targets" ON)')
    if hardening not in cmake:
        problems.append("CMake does not keep hardening ON by default")
    if "-fno-emulated-tls" not in cmake:
        problems.append("CMake does not wire native ELF TLS")
    if "        -fno-stack-protector\n" not in cmake:
        problems.append("CMake does not wire the O-55 opt-out")

    for needle in (
        "$nativeTlsValue = 'ON'",
        '"-DWC3_NATIVE_TLS=$nativeTlsValue"',
        "$hostHardeningValue = if ($NoHostHardening) { 'OFF' } else { 'ON' }",
        '"-DWC3_HOST_HARDENING=$hostHardeningValue"',
        'Write-Host "[app] debug $($Variant -eq \'debug\')"',
    ):
        if needle not in build_app:
            problems.append(f"build_app.ps1 missing {needle}")
    if "WC3_SOFTFLOAT_CONTEXT" in build_app:
        problems.append("build_app.ps1 still configures SoftFloat context")
    if "$nativeParams['NoHostHardening'] = $true" not in build_apk:
        problems.append("build_apk.ps1 missing NoHostHardening forwarding")
    if "$nativeParams['NativeTls']" in build_apk:
        problems.append("build_apk.ps1 still requires a NativeTls switch")

    if problems:
        for problem in problems:
            print(f"pass5_build_guards: {problem}", file=sys.stderr)
        return 1
    print("pass5_build_guards: native TLS, relift required, no SoftFloat")
    return 0


def test_boot_dispatch_compile() -> int:
    """O-53: the generated LiftEnt table compiles in the product dispatcher."""
    cc = gcc()
    if not cc:
        print("boot dispatch compile: unavailable (no host C compiler)")
        return 2

    work = BUILD / "boot_dispatch_compile"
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

    # dispatch_boot.c includes the bridge headers on purpose.  Build the
    # include set from the real tree so a moved HLE header fails this check.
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
    return run([cc, "-std=c11", "-fsyntax-only", "-DWC3_DEBUG=0",
                "-I" + str(work), *include,
                str(ROOT / "runtime" / "boot" / "dispatch_boot.c")])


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
    """SoftFloat is absent from the native x87 source and both lifters."""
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


def test_a64_slice_table() -> int:
    """M2: the slice-table generator self-test (VA:SIZE, symbols, guards)."""
    return run([sys.executable,
                str(ROOT / "tools" / "x86aot_s1" / "slice_table.py"),
                "--self-test"])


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
    common = [cc, "-fsyntax-only", "-std=c11", "-Wall", "-Wextra",
              "-DWC3_FORCE_POSIX", "-I", str(shim), "-I", str(local),
              "-I", str(csrc), "-I", str(inc)]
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
    ]
    headless = ROOT / "runtime" / "platform" / "headless"
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DWC3_WITH_X86AOT=1",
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
    """T0: HLE range coalescing keeps the exact full-scan fallback."""
    cc = gcc()
    if not cc:
        print("hle guest memory: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    exe = BUILD / "hle_guest_mem_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        *include,
        str(ROOT / "tests" / "hle_guest_mem_test.c"),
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


def test_guest_base_local() -> int:
    """Explicit-base guest access: widths, stack, scalar and vector helpers."""
    cc = gcc()
    if not cc:
        print("guest_base_local: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "guest_base_local_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        str(ROOT / "tests" / "guest_base_local_test.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_guest_base_pass() -> int:
    """Source check: only canonical lifted functions with memory helpers."""
    return run_host_tool("guest_base", ["--self-test"])


def test_devirtualize_pass() -> int:
    """P0-1/G-15 source check: only constant dispatch sites are rewritten."""
    return run_host_tool("devirtualize", ["--self-test"])


def test_dead_flags_pass() -> int:
    """P0-2 source check: only fully overwritten flag writes are elided."""
    return run_host_tool("dead_flags", ["--self-test"])


def test_leaf_call_pass() -> int:
    """D4 source check: only calls to proven leaf functions lose the frame."""
    return run_host_tool("leaf_call", ["--self-test"])


def test_sibling_merge_pass() -> int:
    """P1 source check: only external-free tail fragments merge into a group."""
    return run_host_tool("sibling_merge", ["--self-test"])


def test_sibling_merge_stats() -> int:
    """P1 stats JSON survives Windows path separators."""
    exe = host_tool("sibling_merge")
    if not exe.is_file():
        print("sibling_merge: unavailable (run tools/lift/build_tools.ps1)")
        return 2
    work = BUILD / "sibling_merge_stats_test"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    src = work / "closed.c"
    src.write_text(
        "void L_10000000(CPU *restrict c)\n"
        "{\n"
        "    c->eax = 1; /* 10000000: mov eax, 1 */\n"
        "    dispatch_jmp(c, 0x10000010u); return; /* 10000005: jmp 10000010 */\n"
        "}\n"
        "void L_10000010(CPU *restrict c)\n"
        "{\n"
        "    c->eax = 2; /* 10000010: mov eax, 2 */\n"
        "    return; /* 10000015: ret */\n"
        "}\n",
        encoding="utf-8")
    out = work / "closed.merged.c"
    stats = work / "stats.json"
    proc = subprocess.run(
        [str(exe), "--in", str(src), "--out", str(out),
         "--allow", "0x10000000,0x10000010", "--stats", str(stats)],
        cwd=ROOT,
        text=True,
        capture_output=True)
    if proc.returncode != 0:
        print(f"sibling_merge stats failed: {proc.stderr.strip()}")
        return proc.returncode
    try:
        data = json.loads(stats.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        print(f"sibling_merge stats is not valid JSON: {exc}")
        return 1
    if data.get("input") != str(src) or data.get("group") != 2:
        print(f"sibling_merge stats mismatch: {data!r}")
        return 1
    merged = out.read_text(encoding="utf-8")
    if "dispatch_jmp(c, 0x10000010u)" in merged or "L_10000010:" not in merged:
        print("sibling_merge stats fixture did not merge the tail jump")
        return 1
    print("sibling_merge: stats JSON is valid and paths round-trip")
    return 0


def test_sibling_merge_auto() -> int:
    """P1b: structural auto-merge is deterministic across worker counts."""
    exe = host_tool("sibling_merge")
    if not exe.is_file():
        print("sibling_merge: unavailable (run tools/lift/build_tools.ps1)")
        return 2
    work = BUILD / "sibling_merge_auto_test"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    src = work / "closed.c"
    pieces = []
    for i in range(3):
        base = 0x20000000 + i * 0x100
        pieces.append(
            f"void L_{base:08X}(CPU *restrict c)\n"
            "{\n"
            f"    push32(c, c->ebp); /* {base:08X}: push ebp */\n"
            f"    c->ebp = c->esp; /* {base + 1:08X}: mov ebp, esp */\n"
            f"    dispatch_jmp(c, 0x{base + 0x10:08X}u); return; "
            f"/* {base + 3:08X}: jmp */\n"
            "}\n"
            f"void L_{base + 0x10:08X}(CPU *restrict c)\n"
            "{\n"
            f"    c->eax = {i + 2}; /* {base + 0x10:08X}: mov eax, {i + 2} */\n"
            f"    return; /* {base + 0x15:08X}: ret */\n"
            "}\n")
    src.write_text("".join(pieces), encoding="utf-8")
    outputs = []
    for jobs in (1, 4):
        out = work / f"closed_{jobs}.c"
        stats = work / f"stats_{jobs}.json"
        proc = subprocess.run(
            [str(exe), "--in", str(src), "--out", str(out), "--auto",
             "--jobs", str(jobs), "--stats", str(stats)],
            cwd=ROOT, text=True, capture_output=True)
        if proc.returncode != 0:
            print(f"sibling_merge auto --jobs {jobs} failed: {proc.stderr.strip()}")
            return proc.returncode
        data = json.loads(stats.read_text(encoding="utf-8"))
        if data.get("merged_groups") != 3 or data.get("merged_fragments") != 3:
            print(f"sibling_merge auto stats mismatch: {data!r}")
            return 1
        outputs.append(out.read_bytes())
    if outputs[0] != outputs[1]:
        print("sibling_merge auto: --jobs 1 and --jobs 4 produced different output")
        return 1
    text = outputs[0].decode("ascii")
    for i in range(3):
        base = 0x20000000 + i * 0x100
        if f"void L_{base + 0x10:08X}" in text:
            print("sibling_merge auto: fragment was not removed")
            return 1
    if text.count("goto L_") != 3:
        print("sibling_merge auto: intra-group tail jump was not rewritten")
        return 1
    print("sibling_merge auto: deterministic and structurally merged")
    return 0


def test_known_parallel() -> int:
    """Known: --jobs 1 and --jobs N produce the same deduplicated catalog."""
    exe = host_tool("known")
    if not exe.is_file():
        print("known: unavailable (run tools/lift/build_tools.ps1)")
        return 2
    work = BUILD / "known_parallel_test"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    (work / "a.c").write_text(
        "void L_10000000(CPU *c) { }\n"
        "void L_10000010(CPU *c) { }\n",
        encoding="utf-8")
    (work / "b.c").write_text(
        "void L_10000010(CPU *c) { }\n"
        "void L_10000020(CPU *c) { }\n",
        encoding="utf-8")
    outputs = []
    for jobs in (1, 4):
        out = work / f"list_{jobs}.h"
        funcs = work / f"funcs_{jobs}.txt"
        proc = subprocess.run(
            [str(exe), str(work), "--list", str(out), "--funcs", str(funcs),
             "--jobs", str(jobs), "--quiet"],
            cwd=ROOT,
            text=True,
            capture_output=True)
        if proc.returncode != 0:
            print(f"known --jobs {jobs} failed: {proc.stderr.strip()}")
            return proc.returncode
        outputs.append((out.read_bytes(), funcs.read_bytes()))
    if outputs[0] != outputs[1]:
        print("known: --jobs 1 and --jobs 4 produced different output")
        return 1
    text = outputs[0][0].decode("ascii")
    for addr in ("10000000", "10000010", "10000020"):
        if f"X({addr})" not in text:
            print(f"known: missing {addr}")
            return 1
    if text.count("X(") != 3:
        print("known: duplicate definitions were not deduplicated")
        return 1
    print("known: parallel scan is deterministic and deduplicated")
    return 0


def test_elf_ab() -> int:
    """ELF A/B measurement: sections, function totals and self-test."""
    return run_host_tool("elf_ab", ["--self-test"])


def test_tree_hash() -> int:
    """Deterministic tree identity: hash and changed-file detection."""
    return run_host_tool("tree_hash", ["--self-test"])


def test_x87_fpsr_pass() -> int:
    """FPSR source check: no guest calls, observers or dead abort bodies."""
    return run_host_tool("x87_fpsr", ["--self-test"])


def test_x87_invalid_outline_pass() -> int:
    """x87 IE outlining: only non-FPSR functions above the site threshold."""
    return run_host_tool("x87_invalid_outline", ["--self-test"])


def test_patch_pipeline() -> int:
    """Build-time patch registry: modes, DAG, assertions and provenance."""
    return subprocess.call(
        [sys.executable, str(ROOT / "tools" / "lift" /
                              "patch_pipeline.py"), "self-test"],
        cwd=ROOT,
    )


def test_hot_opt_general() -> int:
    """Generalized Q1g/Q3g/Q5g accept exact templates and reject near misses."""
    exe = host_tool("hot_opt")
    if not exe.is_file():
        print("hot_opt_general: unavailable (run tools/lift/build_tools.ps1)")
        return 2
    work = BUILD / "hot_opt_general"
    shutil.rmtree(work, ignore_errors=True)
    out_dir = work / "out"
    out_dir.mkdir(parents=True)
    inputs = work / "inputs.txt"
    report = work / "report.json"
    fixture = ROOT / "tests" / "fixtures" / "hot_opt_general" / "input.c"
    inputs.write_text(str(fixture) + "\n", encoding="ascii")
    rc = subprocess.call([
        str(exe),
        "--inputs", str(inputs),
        "--out-dir", str(out_dir),
        "--modes", "q1g,q3g,q5g",
        "--report", str(report),
        "--quiet",
    ], cwd=ROOT)
    if rc != 0:
        print(f"hot_opt_general: hot_opt exited {rc}")
        return 1
    data = json.loads(report.read_text(encoding="utf-8"))
    general = data.get("general", {})
    expected = {"q1g": 1, "q3g": 1, "q5g": 1, "q3g_wrappers": 1}
    problems = []
    for key, value in expected.items():
        if general.get(key) != value:
            problems.append(f"{key}={general.get(key)!r}, expected {value}")
    output = (out_dir / fixture.name).read_text(encoding="utf-8")
    positive = [
        "fpush(c, x87_ld_f32((GVA(0x6FCE4A38))));",
        "_wc3_xmm_local[0].f64[0] = (double)(uint32_t)c->eax;",
        "WC3_DIRECT_CALL_COLLAPSED_TAIL(L_10004000, c);",
        "extern void L_10004000(CPU *c);",
    ]
    for needle in positive:
        if needle not in output:
            problems.append(f"missing rewrite: {needle}")
    if output.count("c->eax = 0;") != 1:
        problems.append("near-miss Q1g function was rewritten")
    if output.count("WC3_DIRECT_TAIL(L_10004000, c); return;") != 1:
        problems.append("Q3g wrapper definition was changed")
    if problems:
        for problem in problems:
            print(f"hot_opt_general: {problem}")
        return 1
    print("hot_opt_general: exact templates accepted, near miss rejected")
    return 0


def test_lift_cond_fold() -> int:
    """A.29 source check: fused branch conditions fold only exact constants."""
    return run_host_tool("lift32", ["--self-test-cond"])


def test_lift_flag_plan() -> int:
    """Exact external-tail edges do not force flag materialisation."""
    return run_host_tool("lift32", ["--self-test-flags"])


def test_lift_x87_summary() -> int:
    """D1 source check: only proven x87/MMX-free callees skip the flush."""
    return run_host_tool("lift32", ["--self-test-x87"])


def test_save_list_display_pass() -> int:
    """V10/T2-save: the save-list LiftPass is idempotent and emits its marker."""
    return run_host_tool("save_list_display", ["--self-test"])


def test_required_save_fixes() -> int:
    """V10/T2-save: both save fixes stay wired into every product build.

    This is a source contract, not a behavioral proof: T2 remains the
    behavioral gate.  It exists because the default legacy corpus bypassed the
    save-list LiftPass entirely and an ordinary rebuild shipped without it.
    """
    required = {
        ROOT / "cmake" / "Wc3LegacyBoot.cmake": [
            "Wc3LegacyCorpusFixes.cmake",
            "game_extra_0012",
            "h_ov_offset",
            "pwrite(",
        ],
        ROOT / "cmake" / "Wc3LegacyCorpusFixes.cmake": [
            "--expect-sites",
            "13",
            "--marker",
        ],
        ROOT / "cmake" / "Wc3ReliftedCorpus.cmake": [
            "WC3_SAVE_LIST_DISPLAY_EXE",
            "--expect-sites",
            "2",
            "--marker",
        ],
        ROOT / "runtime" / "hle" / "android" / "hle_android.c": [
            "h_ov_offset",
            "pwrite(g->fd",
            "guest_thread_get(h)",
            "guest_thread_is_done",
        ],
        ROOT / "apps" / "android_gameactivity" / "app" / "build.gradle.kts": [
            "setSrcDirs(emptyList<String>())",
            "must not package src/main/jniLibs",
        ],
    }
    failed = False
    for path, needles in required.items():
        if not path.is_file():
            print(f"required_save_fixes: missing {path}")
            failed = True
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for needle in needles:
            if needle not in text:
                print(f"required_save_fixes: {path.name} lacks {needle!r}")
                failed = True
    return 1 if failed else 0


def test_w3l_compat() -> int:
    """W3L compat: PvPGN hash and the rubattle 0x83 helper keep the guest ABI."""
    cc = gcc()
    if not cc:
        print("w3l_compat: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "w3l_compat_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "compat"),
        str(ROOT / "tests" / "w3l_compat_test.c"),
        str(ROOT / "runtime" / "compat" / "w3l_compat.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_w3l_compat_pass() -> int:
    """W3L compat LiftPass: profile, idempotence, fail-closed and coverage."""
    return run_host_tool("w3l_compat", ["--self-test"])


def test_w3l_defaults() -> int:
    """A plain product build must be rubattle, not a silent exact baseline."""
    build_app = (ROOT / "tools" / "android" / "build_app.ps1").read_text(
        encoding="utf-8", errors="replace")
    build_apk = (ROOT / "tools" / "android" / "build_apk.ps1").read_text(
        encoding="utf-8", errors="replace")
    cmake = (ROOT / "CMakeLists.txt").read_text(
        encoding="utf-8", errors="replace")
    problems: list[str] = []
    for name, text in (("build_app.ps1", build_app),
                       ("build_apk.ps1", build_apk)):
        if "[string]$W3LCompat = 'rubattle'" not in text:
            problems.append(f"{name}: W3LCompat default is not rubattle")
        if "[string]$CorpusRoot = 'build/corpus-full'" not in text:
            problems.append(f"{name}: CorpusRoot default is not build/corpus-full")
    if "$nativeParams['CorpusRoot'] = $CorpusRoot" not in build_apk:
        problems.append("build_apk.ps1: explicit -CorpusRoot '' is not forwarded")
    if "$nativeParams['W3LCompat'] = $W3LCompat" not in build_apk:
        problems.append("build_apk.ps1: W3LCompat is not forwarded")
    if "set(WC3_W3L_COMPAT_DEFAULT ON)" not in cmake:
        problems.append("CMakeLists.txt: product default is not ON")
    if problems:
        for problem in problems:
            print(f"w3l_defaults: {problem}", file=sys.stderr)
        return 1
    print("w3l_defaults: plain build is rubattle on build/corpus-full")
    return 0


def test_return_address_elide_pass() -> int:
    """P0-6 source check: only proven non-readers lose the return-address store."""
    return run_host_tool("return_address_elide", ["--self-test"])


def test_flag_read_audit() -> int:
    """P0-10 proof step: a live PF/AF read must fail the audit."""
    return run_host_tool("flag_read_audit", ["--self-test"])


def test_audit_tls() -> int:
    """O-51/O-52: the TLS audit tool parses ELF metadata correctly."""
    return run_host_tool("audit_tls", ["--self-test"])


def test_corpus_flag_policy() -> int:
    """O-61: the relifted corpus is built at -O2 with -g0 last."""
    source = (ROOT / "cmake" / "Wc3ReliftedCorpus.cmake").read_text(
        encoding="utf-8", errors="replace")
    block_start = source.find("target_compile_options(wc3_corpus_relifted")
    block_end = source.find(")", block_start)
    block = source[block_start:block_end] if block_start >= 0 else ""
    if "-O2" not in block or "-g0" not in block:
        print("corpus_flag_policy: -O2/-g0 missing from corpus flags",
              file=sys.stderr)
        return 1
    if block.find("-O2") > block.find("-g0"):
        print("corpus_flag_policy: -g0 is not after -O2 in the block",
              file=sys.stderr)
        return 1

    build_ninja = (ROOT / "build" / "android_app" / "debug" / "cmake" /
                   "build.ninja")
    if not build_ninja.is_file():
        print("corpus_flag_policy: source policy OK (no build.ninja)")
        return 0
    text = build_ninja.read_text(encoding="utf-8", errors="replace")
    marker = "CMakeFiles/wc3_corpus_relifted.dir/"
    checked = 0
    for block_text in text.split("\nbuild "):
        if marker not in block_text:
            continue
        for line in block_text.splitlines():
            if not line.startswith("  FLAGS = "):
                continue
            flags = line[len("  FLAGS = "):].split()
            if "-g0" not in flags:
                print("corpus_flag_policy: corpus object lacks -g0",
                      file=sys.stderr)
                return 1
            optimizations = [flag for flag in flags
                             if re.fullmatch(r"-O[0-3sg]", flag)]
            if not optimizations or optimizations[-1] != "-O2":
                print(f"corpus_flag_policy: last -O flag is "
                      f"{optimizations[-1] if optimizations else 'missing'}",
                      file=sys.stderr)
                return 1
            debug_flags = [flag for flag in flags
                           if re.fullmatch(r"-g[0-3]?", flag)]
            if not debug_flags or debug_flags[-1] != "-g0":
                print(f"corpus_flag_policy: last -g flag is "
                      f"{debug_flags[-1] if debug_flags else 'missing'}",
                      file=sys.stderr)
                return 1
            checked += 1
            break
    if checked == 0:
        print("corpus_flag_policy: build.ninja has no corpus object flags",
              file=sys.stderr)
        return 1
    print(f"corpus_flag_policy: {checked} corpus object(s) use -O2 -g0")
    return 0


def test_pass6_build_guards() -> int:
    """O-64: ICF is on in every Android product build; -fno-plt is absent."""
    cmake = (ROOT / "CMakeLists.txt").read_text(
        encoding="utf-8", errors="replace")
    build_app = (ROOT / "tools" / "android" / "build_app.ps1").read_text(
        encoding="utf-8", errors="replace")
    build_apk = (ROOT / "tools" / "android" / "build_apk.ps1").read_text(
        encoding="utf-8", errors="replace")
    problems: list[str] = []

    if "set(_wc3_icf_default ON)" not in cmake:
        problems.append("CMake does not default ICF ON")
    if "WC3_FNO_PLT" in cmake or "add_compile_options(-fno-plt)" in cmake:
        problems.append("CMake still wires -fno-plt")
    if not re.search(
            r'option\(WC3_ICF_PRINT_SECTIONS\s+"[^"]*"\s+ON\)', cmake, re.S):
        problems.append("WC3_ICF_PRINT_SECTIONS default is not ON")
    mode = re.search(
        r'set\(WC3_ICF_MODE\s+"([^"]+)"\s+CACHE STRING', cmake, re.S)
    if not mode or mode.group(1) != "safe":
        problems.append("WC3_ICF_MODE default is not safe")
    if '"-Wl,--icf=${WC3_ICF_MODE}"' not in cmake:
        problems.append("CMake does not pass -Wl,--icf=... to the link")

    for needle in (
        "$icfValue = 'ON'",
        '"-DWC3_ICF=$icfValue"',
        '"-DWC3_ICF_MODE=safe"',
        '"-DWC3_ICF_PRINT_SECTIONS=ON"',
    ):
        if needle not in build_app:
            problems.append(f"build_app.ps1 missing {needle}")
    if "WC3_FNO_PLT" in build_app or "fnoPltValue" in build_app:
        problems.append("build_app.ps1 still passes -fno-plt")
    for needle in ("$nativeParams['Icf']", "$nativeParams['FnoPlt']"):
        if needle in build_apk:
            problems.append(f"build_apk.ps1 still requires {needle}")

    if problems:
        for problem in problems:
            print(f"pass6_build_guards: {problem}", file=sys.stderr)
        return 1
    print("pass6_build_guards: ICF is a product default; -fno-plt is absent")
    return 0


def test_pass7_build_guards() -> int:
    """O-70/O-74: packed relocations and P0-6 (global index) are defaults."""
    cmake = (ROOT / "CMakeLists.txt").read_text(
        encoding="utf-8", errors="replace")
    corpus = (ROOT / "cmake" / "Wc3ReliftedCorpus.cmake").read_text(
        encoding="utf-8", errors="replace")
    build_app = (ROOT / "tools" / "android" / "build_app.ps1").read_text(
        encoding="utf-8", errors="replace")
    build_apk = (ROOT / "tools" / "android" / "build_apk.ps1").read_text(
        encoding="utf-8", errors="replace")
    problems: list[str] = []

    if "set(_wc3_pack_dyn_relocs_default ON)" not in cmake:
        problems.append("CMake does not default packed relocations ON")
    if "set(_wc3_thin_skip_writeonly_default ON)" not in cmake:
        problems.append("CMake does not default the thin copy-in skip ON")
    for name in ("WC3_DEVIRTUALIZE_P0_1", "WC3_DEAD_FLAGS_P0_2",
                 "WC3_RETURN_ADDRESS_ELIDE_P0_6"):
        if f"set({name} ON)" not in cmake:
            problems.append(f"CMake does not force {name} unconditionally")
    mode = re.search(
        r'set\(WC3_PACK_DYN_RELOCS_MODE\s+"([^"]+)"\s+CACHE STRING',
        cmake, re.S)
    if not mode or mode.group(1) != "android":
        problems.append("WC3_PACK_DYN_RELOCS_MODE default is not android")
    if '"-Wl,--pack-dyn-relocs=${WC3_PACK_DYN_RELOCS_MODE}"' not in cmake:
        problems.append("CMake does not pass the selected relocation mode")
    if "if(WC3_RETURN_ADDRESS_ELIDE_P0_6)" not in corpus:
        problems.append("relifted corpus does not gate P0-6")
    if "WC3_RETURN_ADDRESS_ELIDE_EXE" not in corpus:
        problems.append("relifted corpus does not invoke return_address_elide")
    if ("--index-out" not in corpus or "--index " not in corpus):
        problems.append("relifted corpus does not build/use the global P0-6 index")
    if '"${_ra_index}" IS_NEWER_THAN "${_ra_out}"' not in corpus:
        problems.append("relifted corpus does not refresh chunks on index change")
    if '"-DWC3_PACK_DYN_RELOCS_MODE=$packDynRelocsMode"' not in build_app:
        problems.append("build_app.ps1 does not pass the relocation mode")
    for needle in ('"-DWC3_DEVIRTUALIZE_P0_1=$liftOptValue"',
                   '"-DWC3_DEAD_FLAGS_P0_2=$liftOptValue"',
                   '"-DWC3_RETURN_ADDRESS_ELIDE_P0_6=$liftOptValue"'):
        if needle in build_app:
            problems.append(f"build_app.ps1 still exposes {needle}")
    if '"-DWC3_THIN_SKIP_WRITEONLY_COPYIN=$thinSkipCopyinValue"' not in build_app:
        problems.append("build_app.ps1 missing the thin copy-in skip switch")
    if "$nativeParams['PackDynRelocsMode']" in build_apk:
        problems.append("build_apk.ps1 still requires a pack switch")

    if problems:
        for problem in problems:
            print(f"pass7_build_guards: {problem}", file=sys.stderr)
        return 1
    print("pass7_build_guards: packed relocations and P0 passes are unconditional")
    return 0


def test_audio_tap() -> int:
    """N-16b: post-mix tap ring conversion, wrap and drop accounting."""
    cc = gcc()
    if not cc:
        print("audio_tap: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "audio_tap_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "platform"),
        str(ROOT / "tests" / "audio_tap_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_audio_snapshot() -> int:
    """N-17/N-18: region-atomic primary voice, refs, NOMEM and 1M-frame race."""
    cc = gcc()
    if not cc:
        print("audio_snapshot: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    for name, debug in (("audio_snapshot_test_debug.exe", 1),
                        ("audio_snapshot_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([
            cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I" + str(ROOT / "runtime" / "platform"),
            f"-DWC3_DEBUG={debug}", f"-DWC3_DEBUG_AUDIO={debug}",
            str(ROOT / "tests" / "audio_snapshot_test.c"),
            "-pthread", "-o", str(exe),
        ])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_pass11_tree_snapshot() -> int:
    """O-114: the PASS11 snapshot tool is reproducible and self-checks."""
    script = ROOT / "tools" / "pass11_tree_snapshot.py"
    return run([sys.executable, str(script), "--self-test"])


def test_pass9_build_guards() -> int:
    """DirectSound audio: DirectSound is the only transport; WINMM is a dead
    end."""
    boot = (ROOT / "cmake" / "Wc3LegacyBoot.cmake").read_text(
        encoding="utf-8", errors="replace")
    dispatch = (ROOT / "runtime" / "boot" / "dispatch_boot.c").read_text(
        encoding="utf-8", errors="replace")
    problems: list[str] = []

    base = re.search(
        r"add_library\(wc3_hle_modules STATIC(.*?)\)", boot, re.S)
    base_block = base.group(1) if base else ""
    for required in ("mss_timer_hle.c", "winmm_guard_hle.c", "dsound_hle.c"):
        if required not in base_block:
            problems.append(f"release HLE list is missing {required}")
    for forbidden in ("waveout_hle.c", "winmm_fast_bind.c"):
        if forbidden in base_block:
            problems.append(f"old audio file is still compiled: {forbidden}")

    for header in ("mss_timer_hle.h", "winmm_guard_hle.h", "dsound_hle.h"):
        if f'#include "{header}"' not in dispatch:
            problems.append(f"dispatch does not include {header}")
    for install in ("wc3_hle_mss_timer_install()",
                    "wc3_hle_winmm_guard_install()",
                    "wc3_hle_dsound_install()"):
        if f"WC3_INSTALL_STEP({install});" not in dispatch:
            problems.append(f"dispatch does not install {install}")
    if "waveout_hle" in dispatch or "winmm_fast_bind" in dispatch:
        problems.append("dispatch still references the old WINMM path")

    if problems:
        for problem in problems:
            print(f"pass9_build_guards: {problem}", file=sys.stderr)
        return 1
    print("pass9_build_guards: DirectSound product path; timer kept; WINMM guarded")
    return 0


def test_icf_audit() -> int:
    """O-64 source check: duplicate grouping folds aliases by VA."""
    return run([sys.executable,
                str(ROOT / "tools" / "icf_audit.py"),
                "--self-test"])


def test_plt_audit() -> int:
    """Static PLT audit: AArch64 BL and PLT-slot mapping."""
    return run([sys.executable,
                str(ROOT / "tools" / "plt_audit.py"),
                "--self-test"])


def test_pass8_static_audit() -> int:
    """O-78/O-79/O-80 source check: owner buckets and addend repeats."""
    return run([sys.executable,
                str(ROOT / "tools" / "pass8_static_audit.py"),
                "--self-test"])


def test_wait_clock_audit() -> int:
    """O-66 guard: legacy wall-clock waits stay read-only and visible."""
    rc = run([sys.executable,
              str(ROOT / "tools" / "wait_clock_audit.py"),
              "--self-test"])
    if rc != 0:
        return rc
    return run([sys.executable,
                str(ROOT / "tools" / "wait_clock_audit.py"),
                "--strict"])


def test_gva_fold() -> int:
    """P0-3 source invariant: the default path must not load g_image_delta."""
    cpu_h = (ROOT / "runtime" / "cpu" / "cpu.h").read_text(
        encoding="utf-8", errors="replace")
    missing = []
    if "#define GVA_DELTA 0" not in cpu_h:
        missing.append("cpu.h: GVA_DELTA default is not 0")
    if "#define GVA(abs) ((uint32_t)(abs))" not in cpu_h:
        missing.append("cpu.h: GVA does not fold the delta")
    for rel in ("cmake/Wc3ReliftedCorpus.cmake", "cmake/Wc3LegacyBoot.cmake"):
        text = (ROOT / rel).read_text(encoding="utf-8", errors="replace")
        if "GVA_DELTA=0" not in text:
            missing.append(f"{rel}: no explicit GVA_DELTA=0")
    if missing:
        for item in missing:
            print(f"gva_fold: {item}", file=sys.stderr)
        return 1
    print("gva_fold: OK")
    return 0


def test_lift_equivalence_checker() -> int:
    """G-15 checker self-test: a corrupted body must fail closed."""
    return run([sys.executable,
                str(ROOT / "tools" / "lift_equivalence.py"),
                "--checker-self-test"])


def test_direct_call_multi_tu() -> int:
    """G-14: direct/tail state must span TUs and survive mixed dispatch."""
    cc = gcc()
    if not cc:
        print("direct_call_multi_tu: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generated = BUILD / "wc3_dispatch_multi_tu.c"
    rc = run([sys.executable, str(ROOT / "tools" / "gen_dispatch.py"),
              str(ROOT / "tests" / "fixtures" / "direct_call_list.h"),
              str(generated)])
    if rc != 0:
        return rc
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "abi"),
        "-I" + str(ROOT / "tests"),
        "-I" + str(ROOT / "tests" / "fixtures"),
        "-I" + str(BUILD),
    ]
    common = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        *include,
        str(generated),
        str(ROOT / "runtime" / "hle" / "abi" / "hle_abi.c"),
        str(ROOT / "tests" / "direct_call_multi_tu_a.c"),
        str(ROOT / "tests" / "direct_call_multi_tu_b.c"),
        str(ROOT / "tests" / "direct_call_multi_tu_test.c"),
        "-pthread",
    ]
    for name, debug in (("direct_call_multi_tu_debug.exe", 1),
                        ("direct_call_multi_tu_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_file_layout() -> int:
    """R1-R14 from docs/FILE_LAYOUT.md; warnings are known M2-M6 debt."""
    return run([sys.executable, str(ROOT / "tools" / "check_file_layout.py"),
                "--strict"])


def test_no_junk() -> int:
    """Reject tracked runtime artifacts, caches, and oversized dumps."""
    return run([sys.executable, str(ROOT / "tools" / "check_no_junk.py"),
                "--tracked"])


def test_docs() -> int:
    """R11: index/link/policy checks; full path inventory arrives with M6."""
    return run([sys.executable, str(ROOT / "tools" / "check_docs.py")])


def test_pass4_build() -> int:
    """T0: PASS4 build inputs without linking the product.

    The real lld smoke is deliberately outside the default gate: it needs the
    Android NDK.  This check keeps the retired O-42 hide policy out of the
    product, the O-43 deterministic pack-relocation switches, the O-44
    constructor counter, the O-45 asset snapshot fallbacks, and the O-46
    release dispatch path from silently drifting.
    """
    failures: list[str] = []

    def check(condition: bool, message: str) -> None:
        if not condition:
            failures.append(message)

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    check("WC3_HIDE_DYNSYM" not in cmake,
          "O-42 hide option is still present; release crash logs need .dynsym")
    check("wc3_exports.map" not in cmake,
          "O-42 version script is still linked")
    check("--pack-dyn-relocs=${WC3_PACK_DYN_RELOCS_MODE}" in cmake,
          "O-43 pack mode not wired")

    build_app = (ROOT / "tools" / "android" / "build_app.ps1").read_text(
        encoding="utf-8")
    check(re.search(r"\$packDynRelocsValue\s*=\s*'ON'", build_app) is not None,
          "O-43 packed relocations are not a product default")
    check(re.search(r'"-DWC3_PACK_DYN_RELOCS=\$packDynRelocsValue"',
                    build_app) is not None,
          "O-43 pack option is not deterministic")
    check("WC3_HIDE_DYNSYM" not in build_app and
          "KeepDynsym" not in build_app,
          "release still wires the O-42 hide policy")

    build_apk = (ROOT / "tools" / "android" / "build_apk.ps1").read_text(
        encoding="utf-8")
    check("L_[0-9A-Fa-f]{8}" in build_apk,
          "release L_* crash-symbol check missing")
    check(r"\bwc3_" in build_apk,
          "release wc3_* crash-symbol check missing")

    snapshot = (ROOT / "runtime" / "platform" / "android" /
                "asset_snapshot.c").read_text(encoding="utf-8")
    snapshot_h = (ROOT / "runtime" / "platform" / "android" /
                  "asset_snapshot.h").read_text(encoding="utf-8")
    platform = (ROOT / "runtime" / "platform" / "android" /
                "platform_android.c").read_text(encoding="utf-8")
    check("char (*names)[WC3_ASSET_NAME_MAX];" in snapshot_h,
          "O-45 asset snapshot is not count-allocated")
    check("realloc(snapshot->names" in snapshot,
          "O-45 asset snapshot does not grow its name table")
    check("wc3_asset_snapshot_build(&g_asset_snapshot, g_asset_root);" in platform,
          "O-45 platform does not use the count-allocated snapshot")
    check("asset_snapshot.c" in cmake,
          "O-45 snapshot module is not in the platform target")
    check("if (!g_asset_snapshot.truncated)" in platform and
          "asset_scan_enumerate_locked(index, name, cap)" in platform,
          "O-45 truncated snapshot indexing fallback missing")

    legacy_cmake = (ROOT / "cmake" / "Wc3LegacyBoot.cmake").read_text(
        encoding="utf-8")
    app_boot = (ROOT / "runtime" / "boot" / "app_boot.c").read_text(
        encoding="utf-8")
    init_probe = (ROOT / "runtime" / "boot" / "init_array_probe.c").read_text(
        encoding="utf-8")
    check("init_array_probe.c" in legacy_cmake,
          "O-44 constructor counter is not in the boot target")
    check("#if WC3_DEBUG && WC3_DEBUG_BOOT" in app_boot and
          "wc3_init_array_count()" in app_boot,
          "O-44 constructor counter is not wired into the boot log")
    check("__attribute__((constructor(101)))" in init_probe and
          "dl_iterate_phdr" in init_probe and
          "DT_INIT_ARRAYSZ" in init_probe and
          "WC3_DEBUG && WC3_DEBUG_BOOT" in init_probe,
          "O-44 counter does not read the loaded .init_array")

    dispatch_boot = (ROOT / "runtime" / "boot" / "dispatch_boot.c").read_text(
        encoding="utf-8")
    check("wc3_legacy_hle_call(target, c);" in dispatch_boot,
          "O-46 product dispatcher bypasses the legacy shim")
    bridge = (ROOT / "runtime" / "hle" / "hle_bridge.c").read_text(
        encoding="utf-8")
    direct_start = bridge.find("static void legacy_call_direct")
    direct_end = bridge.find("\n}\n", direct_start)
    direct_body = (bridge[direct_start:direct_end + 3]
                   if direct_start >= 0 and direct_end >= 0 else "")
    check(bool(direct_body) and "e->calls++" not in direct_body,
          "O-46 release direct path still runs the diagnostic counter")

    if failures:
        for message in failures:
            print(f"FAIL {message}", file=sys.stderr)
        return 1
    print("PASS4 build contract OK")
    return 0


def test_upstream_pin() -> int:
    """BP-4.2: vendored C lift sources must match config/build_upstream.json."""
    return run([sys.executable, str(ROOT / "tools" / "lift" / "check_upstream.py")])


def test_t1() -> int:
    """T1: execute the headless DUT and compare it with the oracle.

    V5.7 requires the harness to execute H (`wc3_headless`).  A report-only
    comparison is useful while the DUT is being built, but it is not this gate;
    the historical Windows host is not a substitute (ADR-026/027).
    """
    print("T1: unavailable (wc3_headless is not built; no Windows oracle host)")
    return 2


def test_t2() -> int:
    """Run the device end-to-end gate.  No device is never a pass."""
    script = ROOT / "tools" / "device_test.py"
    if not script.exists():
        print("T2: unavailable (tools/device_test.py is not implemented)")
        return 2
    return run([sys.executable, str(script), "--corpus", "1.27b"])


def test_module_registry() -> int:
    """Cross-module binding: lifted export, HLE thunk, unresolved import."""
    cc = gcc()
    if not cc:
        print("module registry: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "cpu"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "guest" / "guest_modules.c"),
        str(ROOT / "runtime" / "guest" / "pe.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "tests" / "module_registry_test.c"),
    ]
    for name, debug in (("module_registry_test_debug.exe", 1),
                        ("module_registry_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_corpus_binding() -> int:
    """Real 1.27b corpus through wc3_pe_load and the module registry.

    Asset-gated: build/corpus-inputs comes from `corpusinput prepare`.  When it
    is absent the test reports `unavailable`, never a pass.
    """
    cc = gcc()
    if not cc:
        print("corpus binding: unavailable (no host C compiler)")
        return 2
    corpus = ROOT / "build" / "corpus-inputs"
    if not (corpus / "war3.exe").is_file():
        print("corpus binding: unavailable (build/corpus-inputs missing)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "cpu"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "guest" / "guest_modules.c"),
        str(ROOT / "runtime" / "guest" / "pe.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "tests" / "corpus_binding_test.c"),
    ]
    for name, debug in (("corpus_binding_test_debug.exe", 1),
                        ("corpus_binding_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe), str(corpus)])
        if rc != 0:
            return rc
    return 0


def test_hle_process() -> int:
    """T0: kernel32/process identity handlers against a fake platform."""
    cc = gcc()
    if not cc:
        print("hle process: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "process"),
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
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "process" / "process_hle.c"),
        str(ROOT / "tests" / "process_hle_test.c"),
    ]
    for name, debug in (("process_hle_test_debug.exe", 1),
                        ("process_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_user32_window() -> int:
    """T0: USER32 display metrics, desktop window and cursor counter."""
    cc = gcc()
    if not cc:
        print("user32 window: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "user32" / "window"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "user32" / "window" / "window_hle.c"),
        str(ROOT / "tests" / "user32_window_test.c"),
    ]
    for name, debug in (("user32_window_test_debug.exe", 1),
                        ("user32_window_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_user32_display() -> int:
    """T0: USER32 display enumeration and mode-change contracts."""
    cc = gcc()
    if not cc:
        print("user32 display: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "user32" / "display"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "user32" / "display" / "display_hle.c"),
        str(ROOT / "tests" / "user32_display_test.c"),
    ]
    for name, debug in (("user32_display_test_debug.exe", 1),
                        ("user32_display_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_hle_system() -> int:
    """T0: kernel32 version and machine-information handlers."""
    cc = gcc()
    if not cc:
        print("hle system: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "process"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "process" / "system_hle.c"),
        str(ROOT / "tests" / "system_hle_test.c"),
    ]
    for name, debug in (("system_hle_test_debug.exe", 1),
                        ("system_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_hle_memory() -> int:
    """T0: kernel32/memory heap handlers against a fake guest heap."""
    cc = gcc()
    if not cc:
        print("hle memory: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "memory"),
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
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "memory" / "memory_hle.c"),
        str(ROOT / "tests" / "memory_hle_test.c"),
    ]
    for name, debug in (("memory_hle_test_debug.exe", 1),
                        ("memory_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_hle_string() -> int:
    """T0: kernel32 lstrlenA/lstrcpynA against a fake guest arena."""
    cc = gcc()
    if not cc:
        print("hle string: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "string"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "string" / "string_hle.c"),
        str(ROOT / "tests" / "string_hle_test.c"),
    ]
    for name, debug in (("string_hle_test_debug.exe", 1),
                        ("string_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_hle_resource() -> int:
    """T0: kernel32 PE resource lookup against a synthetic guest image."""
    cc = gcc()
    if not cc:
        print("hle resource: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "resource"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "resource" / "resource_hle.c"),
        str(ROOT / "tests" / "kernel32_resource_test.c"),
    ]
    for name, debug in (("kernel32_resource_test_debug.exe", 1),
                        ("kernel32_resource_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_comctl32_imagelist() -> int:
    """T0: COMCTL32 image-list handles and drag state."""
    cc = gcc()
    if not cc:
        print("comctl32 imagelist: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "comctl32" / "imagelist"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "comctl32" / "imagelist" / "imagelist_hle.c"),
        str(ROOT / "tests" / "comctl32_imagelist_test.c"),
        "-pthread",
    ]
    for name, debug in (("comctl32_imagelist_test_debug.exe", 1),
                        ("comctl32_imagelist_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_gdi_dc() -> int:
    """T0: GDI32 per-DC color, mode and alignment state."""
    cc = gcc()
    if not cc:
        print("gdi dc: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "dc"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "dc" / "gdi_dc_hle.c"),
        str(ROOT / "tests" / "gdi_dc_test.c"),
        "-pthread",
    ]
    for name, debug in (("gdi_dc_test_debug.exe", 1),
                        ("gdi_dc_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_user32_menu() -> int:
    """T0: USER32 menu objects and MENUITEMINFO accessors."""
    cc = gcc()
    if not cc:
        print("user32 menu: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "user32" / "menu"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "user32" / "menu" / "menu_hle.c"),
        str(ROOT / "tests" / "user32_menu_test.c"),
        "-pthread",
    ]
    for name, debug in (("user32_menu_test_debug.exe", 1),
                        ("user32_menu_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_scroll_hle() -> int:
    """T0: USER32 scroll-bar state and SCROLLINFO accessors."""
    cc = gcc()
    if not cc:
        print("scroll: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "user32" / "scroll"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "user32" / "scroll" / "scroll_hle.c"),
        str(ROOT / "tests" / "scroll_hle_test.c"),
        "-pthread",
    ]
    for name, debug in (("scroll_hle_test_debug.exe", 1),
                        ("scroll_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_gdi_objects() -> int:
    """T0: GDI32 regions, pens and per-DC line state."""
    cc = gcc()
    if not cc:
        print("gdi objects: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "objects"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "objects" / "gdi_obj_hle.c"),
        str(ROOT / "tests" / "gdi_obj_test.c"),
        "-pthread",
    ]
    for name, debug in (("gdi_obj_test_debug.exe", 1),
                        ("gdi_obj_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_window_facts() -> int:
    """T0: USER32 window facts recorded through the chained as-built handlers."""
    cc = gcc()
    if not cc:
        print("window facts: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "user32" / "window_facts"),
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
        str(ROOT / "runtime" / "hle" / "win32" / "user32" / "window_facts" / "window_facts_hle.c"),
        str(ROOT / "tests" / "user32_window_facts_test.c"),
        "-pthread",
    ]
    for name, debug in (("user32_window_facts_test_debug.exe", 1),
                        ("user32_window_facts_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_user_object() -> int:
    """T0: USER32 process window station and object information."""
    cc = gcc()
    if not cc:
        print("user object: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "user32" / "user_object"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "user32" / "user_object" / "user_object_hle.c"),
        str(ROOT / "tests" / "user_object_test.c"),
        "-pthread",
    ]
    for name, debug in (("user_object_test_debug.exe", 1),
                        ("user_object_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_gdi_device() -> int:
    """T0: GDI32 gamma-ramp state and display device caps."""
    cc = gcc()
    if not cc:
        print("gdi device: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "device"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "device" / "gdi_device_hle.c"),
        str(ROOT / "tests" / "gdi_device_test.c"),
        "-pthread",
    ]
    for name, debug in (("gdi_device_test_debug.exe", 1),
                        ("gdi_device_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_dragdrop() -> int:
    """T0: SHELL32 drag/drop reports the empty Android drop list."""
    cc = gcc()
    if not cc:
        print("drag/drop: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "shell32" / "dragdrop"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "shell32" / "dragdrop" / "dragdrop_hle.c"),
        str(ROOT / "tests" / "dragdrop_test.c"),
        "-pthread",
    ]
    for name, debug in (("dragdrop_test_debug.exe", 1),
                        ("dragdrop_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_gdi_palette() -> int:
    """T0: GDI32 palette handles, selection and system-palette entries."""
    cc = gcc()
    if not cc:
        print("gdi palette: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "palette"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "win32" / "gdi32" / "palette" / "gdi_palette_hle.c"),
        str(ROOT / "tests" / "gdi_palette_test.c"),
        "-pthread",
    ]
    for name, debug in (("gdi_palette_test_debug.exe", 1),
                        ("gdi_palette_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_registry_hle() -> int:
    """T0: ADVAPI32 registry store, handles and enumeration."""
    cc = gcc()
    if not cc:
        print("registry: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "advapi32" / "registry"),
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
        str(ROOT / "runtime" / "hle" / "win32" / "advapi32" / "registry" / "registry_hle.c"),
        str(ROOT / "tests" / "registry_hle_test.c"),
        "-pthread",
    ]
    for name, debug, extra in (
            ("registry_hle_test_debug.exe", 1, []),
            ("registry_hle_test_release.exe", 0, []),
            ("registry_hle_test_gateway_debug.exe", 1,
             ["-DWC3_W3L_GATEWAY_RUBATTLE=1"])):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", *extra, "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_string() -> int:
    """T0: MSVCR80 string/memory handlers over a fake guest arena."""
    cc = gcc()
    if not cc:
        print("msvcr80 string: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "string"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "string" / "string_hle.c"),
        str(ROOT / "tests" / "msvcr80_string_test.c"),
    ]
    for name, debug in (("msvcr80_string_test_debug.exe", 1),
                        ("msvcr80_string_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_rand() -> int:
    """T0: MSVCR80 srand/rand must match the MSVC LCG sequence."""
    cc = gcc()
    if not cc:
        print("msvcr80 rand: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "rand"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "rand" / "rand_hle.c"),
        str(ROOT / "tests" / "msvcr80_rand_test.c"),
    ]
    for name, debug in (("msvcr80_rand_test_debug.exe", 1),
                        ("msvcr80_rand_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_math() -> int:
    """T0: MSVCR80 math ABIs (x87 stack, cdecl doubles, SSE2)."""
    cc = gcc()
    if not cc:
        print("msvcr80 math: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "math"),
    ]
    sources = [
        ROOT / "runtime" / "hle" / "msvcr80" / "math" / "math_hle.c",
        ROOT / "tests" / "msvcr80_math_test.c",
    ]
    flags = [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *include]
    for name, debug in (("msvcr80_math_test_debug.exe", 1),
                        ("msvcr80_math_test_release.exe", 0)):
        objdir = BUILD / f"{name}.objects"
        objdir.mkdir(parents=True, exist_ok=True)
        objects: list[str] = []
        for source in sources:
            obj = objdir / f"{source.stem}.o"
            rc = run([*flags, f"-DWC3_DEBUG={debug}", "-c",
                      str(source), "-o", str(obj)])
            if rc != 0:
                return rc
            objects.append(str(obj))
        exe = BUILD / name
        rc = run([cc, *objects, "-lm", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_convert() -> int:
    """T0: MSVCR80 numeric conversion and CP1251 predicates."""
    cc = gcc()
    if not cc:
        print("msvcr80 convert: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "convert"),
    ]
    sources = [
        ROOT / "runtime" / "hle" / "msvcr80" / "convert" / "convert_hle.c",
        ROOT / "tests" / "msvcr80_convert_test.c",
    ]
    flags = [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *include]
    for name, debug in (("msvcr80_convert_test_debug.exe", 1),
                        ("msvcr80_convert_test_release.exe", 0)):
        objdir = BUILD / f"{name}.objects"
        objdir.mkdir(parents=True, exist_ok=True)
        objects: list[str] = []
        for source in sources:
            obj = objdir / f"{source.stem}.o"
            rc = run([*flags, f"-DWC3_DEBUG={debug}", "-c",
                      str(source), "-o", str(obj)])
            if rc != 0:
                return rc
            objects.append(str(obj))
        exe = BUILD / name
        rc = run([cc, *objects, "-lm", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_crt() -> int:
    """T0: MSVCR80 CRT va_list copy and fatal runtime helpers."""
    cc = gcc()
    if not cc:
        print("msvcr80 crt: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "crt"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "crt" / "crt_hle.c"),
        str(ROOT / "tests" / "msvcr80_crt_test.c"),
    ]
    for name, debug in (("msvcr80_crt_test_debug.exe", 1),
                        ("msvcr80_crt_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_HLE={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_file() -> int:
    """T0: MSVCR80 low-level file descriptors over Wc3FileApi."""
    cc = gcc()
    if not cc:
        print("msvcr80 file: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "file"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "file" / "file_hle.c"),
        str(ROOT / "tests" / "msvcr80_file_test.c"),
        "-pthread",
    ]
    for name, debug in (("msvcr80_file_test_debug.exe", 1),
                        ("msvcr80_file_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_stdio() -> int:
    """T0: MSVCR80 stdio streams over Wc3FileApi and shared descriptors."""
    cc = gcc()
    if not cc:
        print("msvcr80 stdio: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "file"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "stdio"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "file" / "file_hle.c"),
        str(ROOT / "runtime" / "hle" / "msvcr80" / "stdio" / "stdio_hle.c"),
        str(ROOT / "tests" / "msvcr80_stdio_test.c"),
        "-pthread",
    ]
    for name, debug in (("msvcr80_stdio_test_debug.exe", 1),
                        ("msvcr80_stdio_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_sort() -> int:
    """T0: MSVCR80 qsort over a fake guest dispatcher."""
    cc = gcc()
    if not cc:
        print("msvcr80 sort: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "sort"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "sort" / "sort_hle.c"),
        str(ROOT / "tests" / "msvcr80_sort_test.c"),
    ]
    for name, debug in (("msvcr80_sort_test_debug.exe", 1),
                        ("msvcr80_sort_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_secure() -> int:
    """T0: MSVCR80 strcpy_s over a fake guest range."""
    cc = gcc()
    if not cc:
        print("msvcr80 secure: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "secure"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "secure" / "secure_hle.c"),
        str(ROOT / "tests" / "msvcr80_secure_test.c"),
    ]
    for name, debug in (("msvcr80_secure_test_debug.exe", 1),
                        ("msvcr80_secure_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_error() -> int:
    """T0: MSVCR80 strerror messages and per-thread buffer reuse."""
    cc = gcc()
    if not cc:
        print("msvcr80 error: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "error"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "error" / "strerror_hle.c"),
        str(ROOT / "tests" / "msvcr80_error_test.c"),
    ]
    for name, debug in (("msvcr80_error_test_debug.exe", 1),
                        ("msvcr80_error_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_time() -> int:
    """T0: MSVCR80 _time64/_ctime64 over fake platform and shim."""
    cc = gcc()
    if not cc:
        print("msvcr80 time: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "time"),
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
        str(ROOT / "runtime" / "hle" / "msvcr80" / "time" / "crt_time_hle.c"),
        str(ROOT / "tests" / "msvcr80_time_test.c"),
    ]
    for name, debug in (("msvcr80_time_test_debug.exe", 1),
                        ("msvcr80_time_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_msvcr80_heap() -> int:
    """T0: MSVCR80 malloc/free/realloc/calloc over the guest heap shim."""
    cc = gcc()
    if not cc:
        print("msvcr80 heap: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "heap"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "msvcr80" / "heap" / "heap_hle.c"),
        str(ROOT / "tests" / "msvcr80_heap_test.c"),
    ]
    for name, debug in (("msvcr80_heap_test_debug.exe", 1),
                        ("msvcr80_heap_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_hle_bridge() -> int:
    """T0: real H6.3 bridge against a fake registry and low guest mapping."""
    cc = gcc()
    if not cc:
        print("hle bridge: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "abi"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "platform"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-parameter",
        "-Wno-sign-compare",
        *include,
        str(ROOT / "runtime" / "hle" / "hle_bridge.c"),
        str(ROOT / "runtime" / "hle" / "abi" / "hle_abi.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "tests" / "hle_bridge_test.c"),
    ]
    for name, debug in (("hle_bridge_test_debug.exe", 1),
                        ("hle_bridge_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_a64_bridge() -> int:
    """T0: A64 host-entry C core (ADR-040/041)."""
    cc = gcc()
    if not cc:
        print("a64_bridge: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "a64_bridge_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        str(ROOT / "runtime" / "guest" / "a64_bridge.c"),
        str(ROOT / "tests" / "a64_bridge_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def _a64_toolchain() -> tuple[str, str] | None:
    """Return (clang, llvm-objdump) for the static host-entry check."""
    cc = os.environ.get("WC3_A64_CC")
    candidates = [cc] if cc else []
    candidates.extend(shutil.which(name) for name in
                      ("aarch64-linux-gnu-clang", "aarch64-linux-gnu-gcc",
                       "clang"))
    host = gcc()
    if host:
        prefix = Path(host).resolve().parent.parent.parent
        candidates.extend(prefix / sub for sub in
                          ("clang64/bin/clang.exe", "mingw64/bin/clang.exe"))
    cc_path = next((str(p) for p in candidates if p and Path(p).is_file()),
                   None)
    if not cc_path:
        return None
    od = os.environ.get("WC3_A64_OBJDUMP")
    od_path = (str(Path(od)) if od and Path(od).is_file() else
               shutil.which("llvm-objdump") or
               str(Path(cc_path).with_name("llvm-objdump.exe")))
    if not Path(od_path).is_file():
        od_path = str(Path(cc_path).with_name("llvm-objdump"))
    if not Path(od_path).is_file():
        return None
    return cc_path, od_path


def test_a64_host_entry() -> int:
    """T0: the A64 wrapper shape and the bridge's AArch64 compile."""
    tools = _a64_toolchain()
    if not tools:
        print("a64_host_entry: unavailable (no AArch64 clang/llvm-objdump)")
        return 2
    cc, objdump = tools
    BUILD.mkdir(parents=True, exist_ok=True)
    # The wrapper is position-independent asm and needs no libc headers.
    obj = BUILD / "a64_host_entry_static.o"
    env = os.environ.copy()
    env["PATH"] = str(Path(cc).parent) + os.pathsep + env.get("PATH", "")
    cmd = _with_ccache([
        cc, "--target=aarch64-linux-gnu", "-O2", "-Wall", "-Wextra",
        "-Werror", "-c", str(ROOT / "runtime" / "guest" / "a64_host_entry.c"),
        "-o", str(obj),
    ])
    print("+ " + " ".join(str(x) for x in cmd))
    proc = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True,
                          text=True, errors="replace")
    if proc.returncode != 0:
        print(proc.stderr.strip()[:800], file=sys.stderr)
        return proc.returncode
    # The C core is checked against an AArch64 target so __aarch64__ branches
    # and the NEON headers are parsed.  A native AArch64 host uses the Linux
    # triple directly; an x86 host has no Linux sysroot, so use the host's
    # arch-neutral headers with the Windows ARM64 triple.  The Linux-only
    # __linux__ path is exercised by tests/a64_guest_fn_exec.c on a real
    # AArch64 host.
    host_triple = subprocess.run([cc, "-dumpmachine"], capture_output=True,
                                 text=True, errors="replace").stdout.strip()
    bridge_extra: list[str] = []
    if "aarch64" in host_triple or "arm64" in host_triple:
        bridge_target = "aarch64-linux-gnu"
    else:
        sys_inc = Path(cc).resolve().parent.parent / "include"
        if not sys_inc.is_dir():
            print("a64_host_entry: bridge check unavailable (no header sysroot)")
            return 2
        bridge_target = "aarch64-w64-windows-gnu"
        bridge_extra = ["-isystem", str(sys_inc)]
    bridge_obj = BUILD / "a64_bridge_static.o"
    cmd = _with_ccache([
        cc, "--target=" + bridge_target, "-O2", "-Wall", "-Wextra",
        "-Werror", *bridge_extra,
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-c", str(ROOT / "runtime" / "guest" / "a64_bridge.c"),
        "-o", str(bridge_obj),
    ])
    print("+ " + " ".join(str(x) for x in cmd))
    proc = subprocess.run(cmd, cwd=ROOT, env=env, capture_output=True,
                          text=True, errors="replace")
    if proc.returncode != 0:
        print(proc.stderr.strip()[:800], file=sys.stderr)
        return proc.returncode
    proc = subprocess.run([objdump, "-dr", "--no-show-raw-insn", str(obj)],
                          cwd=ROOT, capture_output=True, text=True,
                          errors="replace")
    if proc.returncode != 0:
        print(proc.stderr.strip()[:800], file=sys.stderr)
        return proc.returncode
    text = "\n".join(re.sub(r"\s+", " ", line.strip())
                     for line in proc.stdout.splitlines()).lower()
    checks = {
        "96-byte frame": "sub sp, sp, #0x60" in text or
                         "sub sp, sp, #96" in text,
        "saves x30": "str x30, [sp, #0x48]" in text or
                     "str x30, [sp, #72]" in text,
        "calls the C core": "wc3_a64_bridge_enter" in text,
        "checks the result": "cbnz w0" in text,
        "restores NZCV": "msr nzcv, x9" in text,
        "restores x30": "ldr x30, [sp, #0x48]" in text or
                        "ldr x30, [sp, #72]" in text,
        "returns": " ret" in text or "\nret" in text,
        "call shell": "wc3_a64_call_guest_asm" in text,
        "shell loads guest base": "ldr x27, [x1, #0x40]" in text or
                                  "ldr x27, [x1, #64]" in text,
        "shell calls the entry": "blr x8" in text,
    }
    missing = [name for name, ok in checks.items() if not ok]
    if missing:
        print("a64_host_entry: missing " + ", ".join(missing), file=sys.stderr)
        print(proc.stdout[:4000], file=sys.stderr)
        return 1
    return 0


def test_x86aot_slot_consistency() -> int:
    """T0: the C slot constant and the emitted import flag are the same."""
    layout = (ROOT / "runtime" / "guest" / "guest_layout.h").read_text(
        encoding="utf-8")
    cmake = (ROOT / "cmake" / "Wc3X86Aot.cmake").read_text(encoding="utf-8")
    match = re.search(r"GUEST_AOT_SLOT_BASE\s+(0x[0-9A-Fa-f]+)", layout)
    if not match:
        print("x86aot_slot: GUEST_AOT_SLOT_BASE not found", file=sys.stderr)
        return 1
    c_slot = int(match.group(1), 16)
    match = re.search(r"--host-entry-slot\s+(0x[0-9A-Fa-f]+)", cmake)
    if not match:
        print("x86aot_slot: --host-entry-slot not found", file=sys.stderr)
        return 1
    cmake_slot = int(match.group(1), 16)
    if c_slot != cmake_slot:
        print(f"x86aot_slot: C {c_slot:#x} != cmake {cmake_slot:#x}",
              file=sys.stderr)
        return 1
    if c_slot & 0xFFF:
        print(f"x86aot_slot: {c_slot:#x} is not page aligned", file=sys.stderr)
        return 1
    return 0


def test_game_state() -> int:
    """T0: atomic game-state bits, transitions and wake publication."""
    cc = gcc()
    if not cc:
        print("game_state: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "game_state_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "ipc"),
        str(ROOT / "tests" / "game_state_test.c"),
        str(ROOT / "runtime" / "ipc" / "game_state.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_state_hooks() -> int:
    """T0: JSON hooks match game.dll and both lifters emit them."""
    return run([sys.executable, str(ROOT / "tests" / "state_hooks_test.py")])


def test_overlay_mode() -> int:
    """T0: product mode precedence, including replay/observer over cinematic."""
    cc = gcc()
    if not cc:
        print("overlay_mode: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "overlay_mode_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android" / "controls"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        str(ROOT / "tests" / "overlay_mode_test.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_profile_simple() -> int:
    """T0: SIMPLE keeps authored ESC geometry and exactly one LMB tap."""
    cc = gcc()
    if not cc:
        print("profile_simple: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "profile_simple_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android" / "controls"),
        "-I" + str(ROOT / "third_party" / "winlator-input"),
        str(ROOT / "tests" / "profile_simple_test.c"),
        str(ROOT / "runtime" / "platform" / "android" / "controls" /
            "profile_mode.c"),
        str(ROOT / "third_party" / "winlator-input" / "profile" / "bind.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_profile_dp() -> int:
    """T0: the authored profile parses whole-dp gesture thresholds."""
    cc = gcc()
    if not cc:
        print("profile_dp: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    vendor = ROOT / "third_party" / "winlator-input"
    profile = (ROOT / "apps" / "android_gameactivity" / "app" / "src"
               / "main" / "assets" / "Warcraft 3.icp")
    exe = BUILD / "profile_dp_test.exe"
    rc = run([
        cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function",
        "-I" + str(vendor),
        str(ROOT / "tests" / "profile_dp_test.c"),
        str(vendor / "profile" / "loader.c"),
        str(vendor / "profile" / "json.c"),
        str(vendor / "profile" / "bind.c"),
        "-lm", "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe), str(profile)])


def test_mailbox_set() -> int:
    """P0-8: four concurrent producers, one consumer, zero loss, FIFO."""
    cc = gcc()
    if not cc:
        print("mailbox_set: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "mailbox_set_test.exe"
    rc = run([
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
        "-I" + str(ROOT / "runtime" / "ipc"),
        str(ROOT / "tests" / "mailbox_set_test.c"),
        str(ROOT / "runtime" / "ipc" / "mailbox.c"),
        str(ROOT / "runtime" / "ipc" / "mailbox_set.c"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_hle_time() -> int:
    """T0: kernel32/time handlers against fake platform and shim."""
    cc = gcc()
    if not cc:
        print("hle time: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "time"),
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
        str(ROOT / "runtime" / "hle" / "win32" / "kernel32" / "time" / "time_hle.c"),
        str(ROOT / "tests" / "hle_time_test.c"),
    ]
    for name, debug in (("hle_time_test_debug.exe", 1),
                        ("hle_time_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_controls_idle() -> int:
    """T0: the input-thread idle gate tracks real timer state."""
    cc = gcc()
    if not cc:
        print("controls_idle: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "controls_idle_test.exe"
    rc = run([
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "third_party" / "winlator-input"),
        str(ROOT / "third_party" / "winlator-input" / "core" / "tick.c"),
        str(ROOT / "third_party" / "winlator-input" / "core" / "timer_registry.c"),
        str(ROOT / "tests" / "controls_idle_test.c"),
        "-lpthread",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_gesture_lifetime() -> int:
    """T0: a far pointer retires a lifted double-tap main finger."""
    cc = gcc()
    if not cc:
        print("gesture_lifetime: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    vendor = ROOT / "third_party" / "winlator-input"
    profile = (ROOT / "apps" / "android_gameactivity" / "app" / "src"
               / "main" / "assets" / "Warcraft 3.icp")
    sources = sorted(str(path) for path in vendor.rglob("*.c"))
    sources.append(str(ROOT / "tests" / "host_shims" / "gesture_host.c"))
    exe = BUILD / "gesture_lifetime_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-Wno-unused-variable",
        "-Wno-sign-compare",
        "-Wno-switch",
        "-I" + str(vendor),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        "-Dclock_gettime=wc3_test_clock_gettime",
        "-Dopen_memstream=wc3_host_open_memstream",
        *sources,
        str(ROOT / "tests" / "gesture_lifetime_test.c"),
        "-lpthread",
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe), str(profile)])


def test_gesture_button_swipe() -> int:
    """T0: a HOVER button swipe counts the path outside its rect."""
    cc = gcc()
    if not cc:
        print("gesture_button_swipe: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    vendor = ROOT / "third_party" / "winlator-input"
    profile = (ROOT / "apps" / "android_gameactivity" / "app" / "src"
               / "main" / "assets" / "Warcraft 3.icp")
    sources = sorted(str(path) for path in vendor.rglob("*.c"))
    sources.append(str(ROOT / "tests" / "host_shims" / "gesture_host.c"))
    exe = BUILD / "gesture_button_swipe_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-Wno-unused-variable",
        "-Wno-sign-compare",
        "-Wno-switch",
        "-I" + str(vendor),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        "-Dclock_gettime=wc3_test_clock_gettime",
        "-Dopen_memstream=wc3_host_open_memstream",
        *sources,
        str(ROOT / "tests" / "gesture_button_swipe_test.c"),
        "-lpthread",
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe), str(profile)])


def test_gesture_mode() -> int:
    """T0: direct mode and timer overrides are applied after profile parsing."""
    cc = gcc()
    if not cc:
        print("gesture_mode: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    vendor = ROOT / "third_party" / "winlator-input"
    controls = ROOT / "runtime" / "platform" / "android" / "controls"
    profile = (ROOT / "apps" / "android_gameactivity" / "app" / "src"
               / "main" / "assets" / "Warcraft 3.icp")
    sources = sorted(str(path) for path in vendor.rglob("*.c"))
    sources.append(str(controls / "profile_mode.c"))
    sources.append(str(ROOT / "tests" / "host_shims" / "gesture_host.c"))
    exe = BUILD / "gesture_mode_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-Wno-unused-variable",
        "-Wno-sign-compare",
        "-Wno-switch",
        "-I" + str(vendor),
        "-I" + str(controls),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        "-Dclock_gettime=wc3_test_clock_gettime",
        "-Dopen_memstream=wc3_host_open_memstream",
        *sources,
        str(ROOT / "tests" / "gesture_mode_test.c"),
        "-lpthread",
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe), str(profile)])


def test_controls_mode() -> int:
    """T0: FULL/SIMPLE switch, idle guard, resize and transform preservation."""
    cc = gcc()
    if not cc:
        print("controls_mode: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    vendor = ROOT / "third_party" / "winlator-input"
    controls = ROOT / "runtime" / "platform" / "android" / "controls"
    profile = (ROOT / "apps" / "android_gameactivity" / "app" / "src"
               / "main" / "assets" / "Warcraft 3.icp")
    sources = sorted(str(path) for path in vendor.rglob("*.c"))
    sources += [
        str(controls / "controls.c"),
        str(controls / "profile_mode.c"),
        str(controls / "overlay.c"),
        str(controls / "direct_touch.c"),
        str(ROOT / "runtime" / "ipc" / "direct_touch_event.c"),
        str(ROOT / "tests" / "host_shims" / "gesture_host.c"),
        str(ROOT / "tests" / "controls_mode_test.c"),
    ]
    exe = BUILD / "controls_mode_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-w",
        "-DWC3_DEBUG=0",
        "-I" + str(vendor),
        "-I" + str(controls),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        "-Dclock_gettime=wc3_test_clock_gettime",
        "-Dopen_memstream=wc3_host_open_memstream",
        *sources,
        "-lpthread",
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe), str(profile)])


def test_direct_touch() -> int:
    """T0: direct-touch queue ordering/overflow and the host recognizer."""
    cc = gcc()
    if not cc:
        print("direct_touch: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    test_src = (ROOT / "tests" / "direct_touch_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("wc3_dt_target_verdict(", "wc3_dt_gesture_decision(",
                  "DtSelectionVerdictFn", "wc3_dt_selection_verdict;",
                  "burrow-empty", "burrow-full", "burrow-cargo-handled",
                  "test_gesture_context(", "test_gesture_temporal_harness(",
                  "wc3_dt_gesture_context_valid(",
                  "WC3_DT_CACHED_UNIT", "WC3_DT_CACHED_NONUNIT_POINT"):
        if token not in test_src:
            print(f"direct_touch: test lost {token}", file=sys.stderr)
            return 1
    controls = ROOT / "runtime" / "platform" / "android" / "controls"
    sources = [
        str(ROOT / "runtime" / "ipc" / "direct_touch_event.c"),
        str(controls / "direct_touch.c"),
        str(ROOT / "tests" / "direct_touch_test.c"),
    ]
    exe = BUILD / "direct_touch_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(controls),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
        *sources,
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_minimap() -> int:
    """T0: cursor-free minimap camera follow and the recycled-id reset.

    The unit is compiled alone with a guest word map and recording stubs for
    the native camera setter, the pick-event conversion and the published
    panel/frame rects, so the rules that the follow never posts a mouse button,
    uses the native inverse matrix, and can never outlive its contact are
    executable without a guest image or a device.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_minimap: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    test_src = (ROOT / "tests" / "direct_touch_minimap_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("test_routed_drag_is_cursor_free(",
                  "test_lost_release_recycled_id(",
                  "test_second_pointer_independent(",
                  "test_pause_ends_follow(",
                  "test_degenerate_matrix_drops_update(",
                  "dt_minimap_camera_apply(", "DT_FN_CAMERA_SET",
                  "dt_minimap_native_pause("):
        if token not in test_src:
            print(f"direct_touch_minimap: test lost {token}", file=sys.stderr)
            return 1
    sources = [
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch"
            / "hle_direct_touch_minimap.c"),
        str(ROOT / "tests" / "direct_touch_minimap_test.c"),
    ]
    exe = BUILD / "direct_touch_minimap_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DWC3_DEBUG=0",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "hle" / "android" / "direct_touch"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-I" + str(BUILD),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        *sources,
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_inventory() -> int:
    """T0: inventory drag takes at the pickup and confirms once on release.

    The unit is compiled alone with a guest word map and recording stubs, so
    the gesture order (a right click when the finger leaves the source slot,
    exactly one confirming left click on UP) is executable without a guest
    image or a device.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_inventory: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    test_src = (ROOT / "tests" / "direct_touch_inventory_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("test_drag_to_slot(",
                  "test_release_ignores_empty_source_and_target_mode(",
                  "test_recycled_id_puts_back(",
                  "test_second_finger_is_swallowed(",
                  "dt_inventory_pointer(", "dt_native_right_click(",
                  "dt_native_move("):
        if token not in test_src:
            print(f"direct_touch_inventory: test lost {token}",
                  file=sys.stderr)
            return 1
    sources = [
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch"
            / "hle_direct_touch_inventory.c"),
        str(ROOT / "tests" / "direct_touch_inventory_test.c"),
    ]
    exe = BUILD / "direct_touch_inventory_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DWC3_DEBUG=0",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "hle" / "android" / "direct_touch"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-I" + str(BUILD),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        *sources,
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_command() -> int:
    """T0: command-card press, long-press autocast, drag commit and cancel.

    The unit is compiled alone with a guest word map and recording stubs, so
    the branch order (nothing on DOWN, one tap click on release, one autocast
    right click at the configured deadline, one commit click past the 6 dp
    trigger and one confirm click on a field release) is executable without a
    guest image or a device.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_command: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    test_src = (ROOT / "tests" / "direct_touch_command_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("test_tap_posts_on_release(",
                  "test_long_press_toggles_autocast(",
                  "test_late_swipe_without_right_entry_aims(",
                  "test_late_release_without_move_commits(",
                  "test_swipe_before_deadline_survives_slow_pump(",
                  "test_gesture_trigger_is_six_dp(",
                  "test_density_change_mid_gesture_keeps_threshold(",
                  "test_slow_crossing_before_deadline_commits(",
                  "test_move_after_deadline_is_not_drag(",
                  "test_drag_commits_once_and_confirms(",
                  "test_drag_release_on_hud_cancels(",
                  "test_recycled_id_forgets_without_click(",
                  "test_second_finger_is_swallowed(",
                  "test_rebuilt_page_never_clicks(",
                  "dt_command_pointer(", "dt_command_gesture_tick(",
                  "wc3_direct_touch_set_long_press_ms(",
                  "wc3_direct_touch_set_density_milli("):
        if token not in test_src:
            print(f"direct_touch_command: test lost {token}",
                  file=sys.stderr)
            return 1
    sources = [
        str(ROOT / "runtime" / "ipc" / "direct_touch_event.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch"
            / "hle_direct_touch_command.c"),
        str(ROOT / "tests" / "direct_touch_command_test.c"),
    ]
    exe = BUILD / "direct_touch_command_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DWC3_DEBUG=0",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "hle" / "android" / "direct_touch"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-I" + str(BUILD),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        *sources,
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_lifted() -> int:
    """T0: execute the curated lifted native bodies on a fixed guest arena."""
    cc = gcc()
    if not cc:
        print("direct_touch_lifted: unavailable (no host C compiler)")
        return 2
    if os.name == "nt":
        print("direct_touch_lifted: unavailable (fixed guest mapping)")
        return 2
    corpus = ROOT / "build" / "corpus-full" / "game"
    if not (corpus / "closed.c").is_file() or not (corpus / "seed.c").is_file():
        print("direct_touch_lifted: unavailable (no build/corpus-full)")
        return 2
    test_src = (ROOT / "tests" / "direct_touch_lifted_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("DT_VA_SELECTION_DESC", "wc3_dt_smart_decide_policy(",
                  "wc3_dt_target_accepts_for_selection(",
                  "wc3_dt_native_smart_is_ambiguous_high(",
                  "scenario_ambiguous_high(", "scenario_low_target(",
                  "scenario_target_order_inventory(",
                  "scenario_cargo_kind_inventory(",
                  "burrow_peon_empty_live", "burrow_peon_full_live",
                  "burrow_peon_full_bc_live", "capacity_answer"):
        if token not in test_src:
            print(f"direct_touch_lifted: test lost {token}", file=sys.stderr)
            return 1
    BUILD.mkdir(parents=True, exist_ok=True)
    fixture_c = BUILD / "dt_lifted_fixture.c"
    fixture_h = BUILD / "dt_lifted_fixture.h"
    fixture_gen = ROOT / "tools" / "extract_lifted_dt.py"
    # The fixture is already generated on disk.  Never rescan the 355 MB
    # corpus for an ordinary test run: regenerate only when it is missing or
    # when WC3_DT_FORCE_EXTRACT=1 explicitly asks for it.
    force = os.environ.get("WC3_DT_FORCE_EXTRACT") == "1"
    if force or not fixture_c.is_file() or not fixture_h.is_file():
        print("direct_touch_lifted: generating lifted fixture")
        rc = run([sys.executable, str(fixture_gen)])
        if rc != 0:
            return rc
    else:
        print("direct_touch_lifted: using existing lifted fixture")
    sources = [
        str(ROOT / "tests" / "dt_lifted_stubs.c"),
        str(ROOT / "tests" / "direct_touch_lifted_test.c"),
        str(BUILD / "dt_lifted_fixture.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
    ]
    exe = BUILD / "direct_touch_lifted_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "tests"),
        "-I" + str(BUILD),
        *sources,
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_production() -> int:
    """T0: run production dt_smart_decide over the lifted native bodies."""
    cc = gcc()
    if not cc:
        print("direct_touch_production: unavailable (no host C compiler)")
        return 2
    if os.name == "nt":
        print("direct_touch_production: unavailable (fixed guest mapping)")
        return 2
    fixture_c = BUILD / "dt_lifted_fixture.c"
    fixture_h = BUILD / "dt_lifted_fixture.h"
    if not fixture_c.is_file() or not fixture_h.is_file():
        print("direct_touch_production: unavailable "
              "(lifted fixture missing; run direct_touch_lifted)")
        return 2

    prod_src = read_dt_executor()
    test_src = (ROOT / "tests" / "direct_touch_production_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("WC3_DT_TEST_HOOKS", "wc3_dt_test_smart_decide(",
                  "dt_cargo_is_unit_cargo", "dt_order_attack_point(",
                  "dt_attack_selection_allowed(", "dt_execute_terrain_smart(",
                  "dt_order_attack_marker(", "dt_order_attack_feedback(",
                  "DT_FN_ORDER_MARKER", "DT_FN_ORDER_FEEDBACK"):
        if token not in prod_src:
            print(f"direct_touch_production: production lost {token}",
                  file=sys.stderr)
            return 1
    for token in ("wc3_dt_test_smart_decide(",
                  "wc3_dt_test_tap_unit_order(",
                  "wc3_dt_test_tap_unit_uses_native_fallback(",
                  "wc3_dt_test_order_attack_point(",
                  "wc3_dt_test_attack_selection_allowed(",
                  "scenario_attack_point_order(",
                  "scenario_attack_selection_guard(",
                  "scenario_tap_tree_right_pick_fallback(",
                  "scenario_tap_terrain_right_pick_terrain(",
                  "scenario_tap_terrain_right_pick_no_hit(",
                  "scenario_attack_marker_after_point_order(",
                  "scenario_attack_marker_not_called_for_smart_ground(",
                  "wc3_dt_test_execute_plan(",
                  "dt_lifted_marker_calls", "dt_lifted_feedback_calls",
                  "dt_lifted_feedback_this", "dt_lifted_feedback_seq",
                  "dt_lifted_pick_calls",
                  "dt_lifted_ground_order_calls",
                  "dt_lifted_point_order_args",
                  "wc3_dt_gesture_decision(",
                  "DT_SMART_ORDER_GLOBAL", "scenario_ambiguous_high(",
                  "scenario_ambiguous_undamaged_target(",
                  "scenario_ambiguous_target_owner_matrix(",
                  "scenario_low_target(", "scenario_low_target_owned(",
                  "scenario_low_target_matrix(",
                  "scenario_low_target_owner_matrix(",
                  "scenario_unambiguous_high(",
                  "worker_damaged_full_burrow",
                  "scenario_burrow_descriptor(",
                  "scenario_ordinary_unit_live(",
                  "scenario_eaom_attack_not_cargo(",
                  "scenario_owner_gate(",
                  "scenario_burrow_capacity_live(",
                  "scenario_cargo_source_gate_reject(",
                  "scenario_cargo_source_gate_reject_owned(",
                  "scenario_cargo_native_owned(",
                  "scenario_cargo_kind_reject(",
                  "scenario_cargo_kind_missing(",
                  "scenario_cargo_kind_unreadable(",
                  "scenario_cargo_middle_ability(",
                  "cargo_garbage_target_type",
                  "cargo_garbage_source_type",
                  "scenario_cargo_foreign_validator(",
                  "scenario_cargo_shared_validator_matrix(",
                  "scenario_cargo_full_families(",
                  "dt_lifted_source_gate_answer",
                  "transport_live_empty", "burrow_peon_empty_live",
                  "burrow_peon_full_live", "burrow_peon_room_live",
                  "burrow_peon_full", "burrow_descriptor_capability",
                  "burrow_descriptor_zero",
                  "dt_lifted_unit_order_calls",
                  "dt_lifted_unit_order_target",
                  "dt_lifted_unit_order_button",
                  "dt_lifted_capacity_answer",
                  "dt_lifted_capacity_calls",
                  "wc3_dt_test_capacity_order",
                  "dt_lifted_cargo_kind_real_calls",
                  "DT_VA_CARGO_KIND_HOLD",
                  "DT_VA_CARGO_KIND_MEAT",
                  "DT_VA_CARGO_KIND_DEVOUR",
                  "DT_VA_CARGO_BASE_VALIDATOR",
                  "DT_VA_CARGO_LOAD_VALIDATOR",
                  "DT_VA_CARGO_DROP_VALIDATOR",
                  "DT_VA_COUPLE_VALIDATOR",
                  "DT_VA_SACRIFICE_VALIDATOR"):
        if token not in test_src:
            print(f"direct_touch_production: test lost {token}",
                  file=sys.stderr)
            return 1

    # The production regressions cite a live trace excerpt.  Pin both its
    # hash and the observed row so the evidence cannot be edited into the
    # expected answer: the device observed LOW/SELECT, the contract is
    # HIGH/ORDER.  The excerpt still contains the health fields that used to
    # demote the answer; the policy no longer reads them, so those fields are
    # historical evidence rather than a test input.
    mine_trace = (ROOT / "tests" / "device_gestures" / "traces" /
                  "neutral_mine_worker_tap_20261202.txt")
    if not mine_trace.is_file():
        print("direct_touch_production: neutral mine evidence missing",
              file=sys.stderr)
        return 1
    mine_bytes = mine_trace.read_bytes()
    if hashlib.sha256(mine_bytes).hexdigest() != (
            "151b2b7b6184d899b566338f130f3a11a534095ba6a78e5ffc3a1a9db3b32d84"):
        print("direct_touch_production: neutral mine evidence hash changed",
              file=sys.stderr)
        return 1
    mine_text = mine_bytes.decode("utf-8", errors="replace")
    for token in ("type=6E676F6C",
                  "result=00000000 flag=0 branch_low=0",
                  "damaged=0 life=48127C00 max_life=48127C00",
                  "selection_verdict=0",
                  "priority=low reason=low-order tap=1 long=3",
                  "tap action result=1"):
        if token not in mine_text:
            print(f"direct_touch_production: mine evidence lost {token}",
                  file=sys.stderr)
            return 1

    BUILD.mkdir(parents=True, exist_ok=True)
    sources = [
        str(ROOT / "tests" / "dt_lifted_stubs.c"),
        str(ROOT / "tests" / "direct_touch_production_test.c"),
        str(fixture_c),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_camera_pan.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_camera_scroll.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_grid.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_hero.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_inventory.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_command.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_portrait.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_field.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_minimap.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_rects.c"),
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch" / "hle_direct_touch_trace.c"),
    ]
    exe = BUILD / "direct_touch_production_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        # The production file has WC3_DEBUG-only locals and helpers.  The
        # test build compiles the same file with logging off, so those names
        # are intentionally unused.
        "-Wno-unused-variable",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-ffunction-sections",
        "-fdata-sections",
        "-DWC3_DEBUG=0",
        "-DWC3_DT_TEST_HOOKS",
        # Compile the shipping path.  The capacity query is unconditional and
        # guarded by its callee allowlist, so this test must not need a
        # test-only capacity define.
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "platform" / "android"),
        "-I" + str(ROOT / "tests"),
        "-I" + str(ROOT / "tests" / "host_shims"),
        "-I" + str(BUILD),
        "-include", str(ROOT / "tests" / "host_shims" / "open_memstream.h"),
        *sources,
        "-Wl,--gc-sections",
        "-lpthread",
        "-lm",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_live_empty_burrow() -> int:
    """T0: live empty-Burrow trace must demand ORDER, not SELECT.

    This is intentionally separate from direct_touch_action_contract.  The
    action-contract guard correctly refuses to certify the captured raw=0/0
    evidence as roomy; this regression keeps the user-visible contract red
    until the production path produces a real capacity answer for the empty
    case.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_empty_burrow: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_empty_burrow_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_empty_burrow_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_empty_burrow: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_empty_burrow_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_empty_burrow_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "cargo_facts.raw",
                  "ACCEPT_EXECUTION"):
        if token not in test_src:
            print(f"direct_touch_live_empty_burrow: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_empty_burrow_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_empty_burrow_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_live_burrow_cargohold() -> int:
    """T0: selected peons must load into an empty Cargo-Hold Burrow.

    The 2026-12-02 device trace has two controlled LOW-selection taps on the
    same Orc Burrow (`otrb`, 6F747262).  Its real Cargo Hold validator
    6F5823F0 returns the empty-hold shape raw=0xDD, slot_ret=0xDD,
    slot_out=-1 with source_gate=1/0.  The target's +0x260 query answers
    0xDD for this source, and the installed airship-source gate treats that
    as a refusal: observed LOW/SELECT/ORDER.  The required load contract is
    HIGH/ORDER/SELECT.  This is separate from the historical raw-zero
    Burrow row because the current Cargo Hold path uses the 0xDD/-1 shape.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_burrow_cargohold: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_burrow_cargohold_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_burrow_cargohold_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_burrow_cargohold: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_burrow_cargohold_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_burrow_cargohold_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "cargo_facts.raw",
                  "ACCEPT_EXECUTION",
                  "WC3_DT_ACTION_SMART_ORDER",
                  "0x6F747262u"):
        if token not in test_src:
            print(f"direct_touch_live_burrow_cargohold: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_burrow_cargohold_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_burrow_cargohold_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_live_airship() -> int:
    """T0: only a valid source may order boarding on an empty airship hold.

    The 2026-12-01 over-permissive trace has four controlled, LOW selections
    and the same `nzep` target.  Its named Cargo Hold validator asks
    L_6F4968E0 once; every source gets the empty-candidate B80 shape
    raw=0xDD, slot_ret=0xDD, slot_out=-1 with source_gate=1/0.  Two selected
    sources answer the target's +0x260 unit query with 0 and must board
    (HIGH/ORDER/SELECT).  Two answer 0xDC and must refuse (LOW/SELECT/ORDER).
    The installed build ignored that answer and observed HIGH/ORDER/SELECT
    for all four, so invalid units/buildings also ordered boarding.  This
    gate is separate from the action-contract generator because it is a live
    user failure, not a certified policy row.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_airship: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_airship_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_airship_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_airship: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_airship_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_airship_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "cargo_facts.raw",
                  "cargo_facts.source_gate_known",
                  "ACCEPT_EXECUTION",
                  "WC3_DT_TARGET_REFUSE",
                  "WC3_DT_ACTION_SMART_ORDER"):
        if token not in test_src:
            print(f"direct_touch_live_airship: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_airship_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_airship_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_live_eaom() -> int:
    """T0: live Tree-of-War tap must not treat Attack as Cargo Hold.

    The 2026-12-01 post-install trace at t=115885535 has a controlled wisp
    selection and an `eaom` target.  The target's generic unit and descriptor
    validators answer 0; the cargo walker finds an ability with vtable
    6FADB5A4 (CAbilityAttack) and validator 6F4965D0, asks the capacity
    helper, gets raw=0/0/0, and the installed build orders on a short tap.
    The required behavior is LOW/SELECT/ORDER.  This gate is intentionally
    separate from the action-contract generator because it is a live
    user-visible failure, not a certified cargo row.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_eaom: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_eaom_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_eaom_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_eaom: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_eaom_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_eaom_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "cargo_facts.raw",
                  "WC3_DT_TARGET_REFUSE"):
        if token not in test_src:
            print(f"direct_touch_live_eaom: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_eaom_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_eaom_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_live_moonwell() -> int:
    """T0: live Moon Well tap must order the selected archer to the well.

    The 2026-12-01 post-install trace shows a controlled archer selection and
    a Moon Well target whose unit and descriptor validators both answer 0.
    The installed build observed LOW/SELECT/ORDER, but the user-visible
    contract is HIGH/ORDER/SELECT.  The Moon Well exposes the named Replenish
    wrapper 0x6F6261F0 on its +0x2FC slot; the policy honors that named
    evidence while the generic 0/0 shape alone remains a refusal.  This
    regression pins the live user-visible contract.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_moonwell: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_moonwell_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_moonwell_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_moonwell: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_moonwell_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_moonwell_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "unit_answer",
                  "descriptor_answer",
                  "ACCEPT_EXECUTION"):
        if token not in test_src:
            print(f"direct_touch_live_moonwell: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_moonwell_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_moonwell_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_action_contract() -> int:
    """T0: tap/long-tap table plus trace-hashed device scenarios."""
    cc = gcc()
    if not cc:
        print("direct_touch_action_contract: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_action_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_action_fixture.h"
    if not fixture.is_file():
        print("direct_touch_action_contract: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" / "direct_touch_action_contract_test.c"
                ).read_text(encoding="utf-8", errors="replace")
    for token in ("dt_action_fixture.h", "wc3_dt_cargo_answer_from_facts(",
                  "wc3_dt_cargo_capacity_state(",
                  "wc3_dt_action_for_gesture", "action_fn(",
                  "kDtActionScenarios", "test_action_table(",
                  "test_identifiability(", "BLOCKED"):
        if token not in test_src:
            print(f"direct_touch_action_contract: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_action_contract_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_action_contract_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_input_adapter() -> int:
    """T0: the input adapter ticks on a batch/fault or a due deadline only."""
    cc = gcc()
    if not cc:
        print("input_adapter: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "input_adapter_test.exe"
    controls = ROOT / "runtime" / "platform" / "android" / "controls"
    rc = run([
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(controls),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "third_party" / "winlator-input"),
        str(controls / "input_ring.c"),
        str(controls / "input_adapter.c"),
        str(ROOT / "tests" / "input_adapter_test.c"),
        "-lpthread",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_overlay() -> int:
    """T0: cached overlay compositor has no software-rasteriser fallback."""
    cc = gcc()
    if not cc:
        print("overlay: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android" / "controls"),
        str(ROOT / "runtime" / "platform" / "android" / "controls" / "overlay.c"),
        str(ROOT / "tests" / "overlay_test.c"),
    ]
    for name, debug in (("overlay_test_debug.exe", 1),
                        ("overlay_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_native_press_barrier() -> int:
    """T0: Native Input Gateway is the only way touch code can press a button.

    The gateway has no synchronous press path and no per-call-site DOWN
    defer: a normal press is published from the idle GetCursorPos pass, behind
    the dispatched move.  The one policy bit is the modal fallback for a
    late-resolved native UI release; a field selection must keep it off and
    wait for the idle pass.  The camera triplet keeps its own LEFT UP
    cleanup; a normal press does not.  Direct touch has no raw button-posting
    API at all.  A future fast path or menu-only special case would
    reintroduce the whole "first tap after the panel is idle" class, so that
    shape is part of the contract.
    """
    def strip_comments(text: str) -> str:
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        return re.sub(r"//[^\n]*", "", text)

    dt = strip_comments(read_dt_executor())
    # The host-test hook is compiled only with WC3_DT_TEST_HOOKS.  Keep the
    # production audit on the shipping path so the hook is not mistaken for a
    # second smart-decision entry point.
    dt = re.sub(r"#ifdef WC3_DT_TEST_HOOKS.*?#endif", "", dt, flags=re.S)
    smart_hdr = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_smart_order.h")
        .read_text(encoding="utf-8", errors="replace"))
    ha = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "hle_android.c")
        .read_text(encoding="utf-8", errors="replace"))
    hdr = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "hle_android.h")
        .read_text(encoding="utf-8", errors="replace"))
    bridge = strip_comments(
        (ROOT / "runtime" / "hle" / "hle_bridge.c")
        .read_text(encoding="utf-8", errors="replace"))
    gateway_hdr = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "native_input_gateway.h")
        .read_text(encoding="utf-8", errors="replace"))
    private_hdr = (ROOT / "runtime" / "hle" / "android"
                   / "hle_android_mouse_private.h")

    forbidden = (
        "hle_android_mouse_button_ex",
        "hle_android_mouse_button_down_force",
        "hle_android_mouse_button(",
        "hle_android_mouse_move_defer_down",
        "u_msg_post",
    )
    errors: list[str] = []
    for token in forbidden:
        if token in dt:
            errors.append(f"direct-touch core posts a button directly: {token}")
    for token in ("hle_android_mouse_button_ex",
                  "hle_android_mouse_button_down_force",
                  "hle_android_mouse_move_defer_down"):
        if token in hdr:
            errors.append(f"hle_android.h exposes a bypass: {token}")
    for token in ("g_pending_action", "pending_arm_locked(&g_pending_action",
                  "hle_android_mouse_press",
                  "hle_android_guest_mouse_button"):
        if token not in ha:
            errors.append(f"hle_android.c lost gateway primitive: {token}")
    # The architecture has no synchronous press path and no menu/HUD-only
    # special case.  A future "fast path" or a second pending slot would
    # reintroduce the whole class.
    for token in ("g_hot_control_dirty", "g_pending_down", "g_pending_press",
                  "g_pending_camera", "g_native_synthetic",
                  "dt_native_ui_pointer", "dt_native_pointer_impl",
                  "defer_down)"):
        if token in dt or token in ha:
            errors.append(f"gateway bypass reintroduced: {token}")
    if "hle_android_guest_mouse_button" not in bridge:
        errors.append("hle_bridge.c must use the legacy-only button boundary")
    # Compile-time boundary: raw mouse posting is not visible through the
    # public header or the gateway; it lives only in the private header.
    if not private_hdr.is_file():
        errors.append("hle_android_mouse_private.h is missing")
    if "native_input_gateway.h" not in hdr:
        errors.append("hle_android.h must expose only the gateway")
    for token in ("hle_android_mouse_move_delta", "hle_android_mouse_button(",
                  "hle_android_guest_mouse_button", "hle_android_mouse_wheel"):
        if token in hdr or token in gateway_hdr:
            errors.append(f"raw mouse API leaked into public surface: {token}")
    for token in ("hle_android_mouse_press", "hle_android_mouse_press_replay",
                  "hle_android_mouse_move", "hle_android_mouse_button_up_force"):
        if token not in gateway_hdr:
            errors.append(f"gateway header lost primitive: {token}")
    if "hle_android_mouse_private.h" in dt:
        errors.append("direct touch must not include the raw mouse header")
    # A late-deferred field release is an ordinary native UI click unless a
    # live target mode selects the validated replay.  Both names must stay in
    # the source: removing the deferred path reintroduces the pause-menu
    # stale-hot-control bug, and removing the classifier makes every native
    # release a replay again.
    for token in ("dt_native_press_deferred",
                  "wc3_dt_native_release_replay",
                  "dt_pause_menu_active"):
        if token not in dt:
            errors.append(f"late native release bypasses the idle gateway: "
                          f"{token} missing")
    # A touch-originated world selection is not a modal replay.  The
    # select-unit action must arm the idle gateway in the single executor;
    # the synchronous replay is reserved for target/placement confirmation.
    tap_block = dt.split("static void dt_tap(", 1)
    tap_block = tap_block[1].split("\n}\n", 1)[0] if len(tap_block) == 2 else ""
    if "case WC3_DT_ACTION_NATIVE_LEFT:" not in tap_block:
        errors.append("select-unit action case missing")
    elif 'dt_trace("tap-select-unit-native"' not in tap_block:
        errors.append("select-unit action lost its tap trace")
    if "dt_native_left_click" in tap_block:
        errors.append("select-unit tap uses the modal replay")
    exec_fn = dt.split("static DtOrderResult dt_execute_tap_plan(", 1)
    if len(exec_fn) != 2:
        errors.append("tap plan executor missing")
    else:
        block = exec_fn[1].split("\n}\n", 1)[0]
        if "case WC3_DT_ACTION_NATIVE_LEFT:" not in block:
            errors.append("executor lost native-left action")
        if "dt_native_press_deferred(ev, 0)" not in block:
            errors.append("native-left action bypasses the idle gateway")
    # The message-pump fallback is only for a late native UI release whose
    # modal loop may stop polling GetCursorPos.  A field release must not use
    # it: the first world tap would be hit-tested against stale hot control.
    native_case = dt.split("case WC3_DT_FIELD_RELEASE_NATIVE:", 1)
    if len(native_case) != 2:
        errors.append("native field release case missing")
    else:
        block = native_case[1].split("case ", 1)[0]
        if "dt_native_press_deferred(ev, 1)" not in block:
            errors.append("late native release lost its modal fallback")
    if "g_native_up_modal &&" not in dt:
        errors.append("native-up fallback is not gated by the modal policy")
    # A long tap no longer falls back to a release-point click: one
    # NATIVE_LEFT arm in dt_execute_tap_plan is the only field press.  The
    # single ev=1 call belongs to the late native UI release.
    if dt.count("dt_native_press_deferred(ev, 0)") != 1:
        errors.append("field deferred press is not owned by the executor")
    if dt.count("dt_native_press_deferred(ev, 1)") != 1:
        errors.append("modal fallback used outside the native UI release")
    # Pause entry must be detected before the deferred-press branch returns;
    # otherwise an armed field DOWN keeps the service in that branch and the
    # menu entry edge is never observed.
    service = dt.split("void wc3_hle_direct_touch_service", 1)
    if len(service) != 2:
        errors.append("direct-touch service entry missing")
    else:
        body = service[1]
        sync_pos = body.find("dt_pause_menu_sync()")
        pending_pos = body.find("if (g_native_up_pending)")
        if (sync_pos < 0 or pending_pos < 0 or sync_pos > pending_pos):
            errors.append("pause entry is detected after the deferred-press return")
    enter = dt.split("static void dt_pause_menu_enter_state", 1)
    if len(enter) != 2:
        errors.append("pause entry teardown missing")
    else:
        block = enter[1].split("static int dt_pause_menu_sync", 1)[0]
        # Phase 1 moved the teardown into the named DT_RESET_PAUSE policy.
        # Accept either the direct clear or the policy call, but require the
        # policy itself to own the armed-press clear.
        reset_owns_press = False
        pause = dt.split("case DT_RESET_PAUSE:", 1)
        if len(pause) == 2:
            pause_block = pause[1].split("case DT_RESET_STALE:", 1)[0]
            reset_owns_press = ("dt_state_reset(DT_RESET_PAUSE" in block and
                                "g_native_up_pending" in pause_block)
        if "g_native_up_pending" not in block and not reset_owns_press:
            errors.append("pause entry does not clear an armed field press")
    # Deferred field clicks are cancelled by a monotonic input epoch, not by a
    # timeout.  The timeout constants were the crutch: a slow load or a paused
    # guest could expire the click, and a long timeout could confirm a stale
    # target.  The epoch advances in the same queue lock as the new input.
    for token in ("DT_FIELD_CLICK_TIMEOUT_MS", "DT_FIELD_NATIVE_CLICK_TIMEOUT_MS",
                  "g_field_click_ms"):
        if token in dt:
            errors.append(f"field click still uses a timeout: {token}")
    for token in ("g_field_click_input_epoch", "hle_android_input_epoch()",
                  "hle_android_mouse_click_if_epoch("):
        if token not in dt:
            errors.append(f"field click lost its epoch cancellation: {token}")
    if "hle_android_mouse_click_if_epoch" not in gateway_hdr:
        errors.append("gateway header lost the epoch-checked click")
    click_fn = ha.split("int hle_android_mouse_click_if_epoch", 1)
    if len(click_fn) != 2:
        errors.append("hle_android.c lost hle_android_mouse_click_if_epoch")
    else:
        block = click_fn[1].split("\n}\n", 1)[0]
        lock = block.find("pthread_mutex_lock(&g_uq_lock)")
        check = block.find("g_input_epoch")
        down = block.find("u_msg_push_locked(")
        unlock = block.rfind("pthread_mutex_unlock(&g_uq_lock)")
        if min(lock, check, down, unlock) < 0 or not (lock < check < down < unlock):
            errors.append(
                "epoch check and click are not in one queue critical section")
    # A key or button input advances the epoch in the same critical section as
    # its queue push.  A plain u_msg_post here would leave the click race open.
    if "u_msg_post_input(" not in ha:
        errors.append("hle_android.c lost the epoch-advancing input post")
    key_fn = ha.split("static void key_event_post", 1)
    if (len(key_fn) != 2 or
            "u_msg_post_input(" not in key_fn[1].split("\n}\n", 1)[0]):
        errors.append(
            "key events do not advance the input epoch under the queue lock")
    user_key_fn = ha.split("void hle_android_key_event(int vk, int down)", 1)
    if (len(user_key_fn) != 2 or
            "key_event_post(vk, down, 1)" not in
            user_key_fn[1].split("\n}\n", 1)[0]):
        errors.append("user key events bypass the epoch-advancing path")
    btn_fn = ha.split("static void mouse_button_ex", 1)
    if (len(btn_fn) != 2 or
            "u_msg_post_input(" not in btn_fn[1].split("\n}\n", 1)[0]):
        errors.append(
            "mouse buttons do not advance the input epoch under the queue lock")
    if "hle_android_input_epoch_bump" not in dt:
        errors.append("direct-touch enqueue does not advance the input epoch")
    # Attack-move is a direct native point order.  The old synthetic A plus
    # deferred click must not survive: it depended on target mode appearing on
    # a later guest update.  Pin the seven-argument wrapper and the live
    # selection guard here.
    if "hle_android_key_event_synthetic(0x41" in dt:
        errors.append("attack-move still synthesizes the A key")
    for forbidden in ("dt_field_attack_move_click_queue_at",
                      "g_field_click_attack_move",
                      "field-attack-move-click",
                      "field-attack-move-superseded"):
        if forbidden in dt:
            errors.append(
                f"attack-move deferred-click path still present: {forbidden}")
    order_fn = dt.split("DtOrderResult dt_execute_plan(", 1)
    if len(order_fn) != 2:
        errors.append("shared plan executor missing")
    else:
        block = order_fn[1].split("\n}\n", 1)[0]
        # The plan already carries the resolved target class.  Execution must
        # dispatch on it rather than pick again, and each class must keep its
        # one native leg.
        unit_case = block.find("case WC3_DT_CACHED_UNIT:")
        ghost_case = block.find("case WC3_DT_CACHED_GHOST:")
        terrain_case = block.find("case WC3_DT_CACHED_TERRAIN:")
        nonunit_case = block.find("case WC3_DT_CACHED_NONUNIT_POINT:")
        fallback = block.find("dt_native_right_fallback(c, ctx, &at)")
        if (min(unit_case, ghost_case, terrain_case, nonunit_case,
                fallback) < 0 or
                not (unit_case < ghost_case < terrain_case <
                     nonunit_case < fallback)):
            errors.append("plan executor target routes are missing or out "
                          "of order")
        for token in (
                "dt_cached_unit_order(c, ctx, target, target->unit, 0u)",
                "dt_execute_terrain_smart(c, ctx, plan, release,",
                "if (target->kind != WC3_DT_CACHED_TERRAIN &&",
                "target->kind != WC3_DT_CACHED_NO_HIT"):
            if token not in block:
                errors.append(f"plan executor lost target leg: {token}")
        terrain = dt.split(
            "static DtOrderResult dt_execute_terrain_smart(", 1)
        if len(terrain) != 2:
            errors.append("terrain smart-order helper missing")
        else:
            helper_block = terrain[1].split("\n}\n", 1)[0]
            for token in ("dt_order_ground(",
                          "dt_native_right_fallback("):
                if token not in helper_block:
                    errors.append(
                        f"terrain smart-order helper lost target leg: {token}")
            if ("dt_order_ground(c, ctx, plan->target.wx, "
                    "plan->target.wy)") not in helper_block:
                errors.append(
                    "terrain smart-order helper lost the plan target")
        attack = block.split("case WC3_DT_ACTION_ATTACK_MOVE:", 1)
        if len(attack) != 2:
            errors.append("attack-move executor branch missing")
        else:
            attack_block = attack[1].split(
                "case WC3_DT_ACTION_NATIVE_RIGHT:", 1)[0]
            plan_guard = attack_block.find(
                "if (!dt_plan_allowed(c, ctx, plan))")
            selection_guard = attack_block.find(
                "if (!dt_attack_selection_allowed(c, ctx, &primary))")
            direct = attack_block.find(
                "dt_order_attack_point(c, ctx, target->wx, target->wy)")
            marker = attack_block.find(
                "dt_order_attack_marker(c, ctx, target->wx, target->wy)")
            feedback = attack_block.find(
                "dt_order_attack_feedback(c, primary)")
            if min(plan_guard, selection_guard, direct, marker,
                   feedback) < 0 or not (
                    plan_guard < selection_guard < direct < marker <
                    feedback):
                errors.append(
                    "attack-move guard/order/marker/feedback order is wrong")
            if "return DT_ORDER_ATTACK_MOVE;" not in attack_block:
                errors.append("attack-move executor lost its result")
            for forbidden in ("hle_android_key_event_synthetic(",
                              "hle_android_input_epoch()",
                              "dt_field_target_click_queue",
                              "dt_native_right_click("):
                if forbidden in attack_block:
                    errors.append(
                        f"attack-move still uses a synthetic/deferred path: "
                        f"{forbidden}")
        for forbidden in ("dt_pick_at_prepare(", "dt_pick_at_execute(",
                          "dt_smart_order_at(", "dt_resolve_target_at("):
            if forbidden in block:
                errors.append(f"plan executor re-picks target: {forbidden}")

    attack_helper = dt.split("static void dt_order_attack_point(", 1)
    if len(attack_helper) != 2:
        errors.append("direct attack point-order helper missing")
    else:
        helper_block = attack_helper[1].split("\n}\n", 1)[0]
        for token in ("DT_ORDER_ATTACK", "DT_POINT_TARGET",
                      "DT_FN_POINT_ORDER", "args[7]",
                      "DT_FN_POINT_ORDER, 7, args"):
            if token not in helper_block:
                errors.append(
                    f"direct attack point-order helper missing: {token}")
        if "0xD000F" in helper_block or "0x6F3CBD70" in helper_block:
            errors.append(
                "direct attack point-order helper duplicates its constants")
    attack_guard = dt.split("static int dt_attack_selection_allowed(", 1)
    if len(attack_guard) != 2:
        errors.append("attack selection guard missing")
    else:
        guard_block = attack_guard[1].split("\n}\n", 1)[0]
        for token in ("dt_selection(c, ctx)", "dt_selection_nonempty(",
                      "DT_FN_SELECTION_PRIMARY_UNIT", "dt_unit_authority(",
                      "authority.can_order"):
            if token not in guard_block:
                errors.append(f"attack selection guard missing: {token}")
    # The tap must ask the game's smart-order query before the single
    # field-tap decision point, not classify the target from a rawcode
    # exception list.  The rawcode helper must be gone from both the
    # executor and the pure header.
    tap_fn = dt.split("static void dt_tap(", 1)
    if len(tap_fn) != 2:
        errors.append("tap executor missing")
    else:
        block = tap_fn[1].split("\n}\n", 1)[0]
        resolve = block.find("dt_resolve_target_at(")
        classify = block.find("dt_decide_target(")
        action = block.find("decision.tap_action")
        plan = block.find("dt_action_plan_from_resolution(")
        execute = block.find("dt_execute_tap_plan(")
        if (min(resolve, classify, action, plan, execute) < 0 or
                not (resolve < classify < action < plan < execute)):
            errors.append("tap executor bypasses the smart-order classifier")
        if "dt_smart_order_at(" in block:
            errors.append("tap executor bypasses the plan executor")
        if ("dt_pick_at_prepare(" in block or
                "dt_pick_at_execute(" in block):
            errors.append("tap executor re-picks the resolved target")
        if ("dt_smart_decide(" in block or
                "dt_native_target_accepts(" in block):
            errors.append("tap executor bypasses the one smart-decision point")
        if "dt_field_target_from_kind(" not in block:
            errors.append("tap executor bypasses the target-kind mapping")
        if "switch (target.kind)" in block:
            errors.append("tap executor duplicates the target-kind mapping")
        if "dt_validate_unit(" in block or "dt_unit_controlled(" in block:
            errors.append("tap executor bypasses the target resolver")
    if "wc3_dt_unit_type_tap_order" in dt:
        errors.append("rawcode tap-order exception still present")

    # The control must not classify the target or enumerate abilities.
    # The game's own query is the only resolver; these legacy probes must
    # stay deleted.
    for token in ("dt_unit_ability_flags(", "dt_smart_source_facts(",
                  "dt_smart_target_facts(", "dt_collect_smart_sources(",
                  "wc3_dt_smart_unit_class(", "manual_low",
                  "transport", "DT_VT_ABILITY_", "DT_ABILITY_"):
        if token in dt:
            errors.append(
                f"legacy target/ability classifier still present: {token}")
    # RALLY_TO_GOLD_MINE is the documented narrow exception: it runs only
    # after the Town Hall source gate and asks the game's own ability
    # classifier.  Remove those known symbols before the blanket scan so any
    # other gold-mine target classifier still fails the gate.
    gold_mine = dt
    for allowed in ("dt_unit_has_gold_mine",
                    "wc3_dt_rally_to_gold_mine_source_ok",
                    "wc3_dt_rally_to_gold_mine_intent",
                    "target.gold_mine", "target_gold_mine",
                    '"gold_mine=%d'):
        gold_mine = gold_mine.replace(allowed, "")
    if "gold_mine" in gold_mine:
        errors.append(
            "legacy target/ability classifier still present: gold_mine")

    # Smart probes, target evidence, the one decision point and the long-tap
    # cache are audited by direct_touch_wiring.  Keeping a second rev2 copy
    # here made two gates disagree; this gate stays on the input barrier and
    # grid/selection ownership.

    # A selected neutral unit is not an order source, even though the broad
    # native 0x6F66EC60 predicate accepted it in the 2026-11-27 device log.
    # The selection gate must read the primary owner and apply the pure
    # owner/neutrality rule before any tap can take the order leg.
    selection_fn = dt.split("int dt_selection_snapshot(", 1)
    if len(selection_fn) != 2:
        errors.append("selection controllability gate missing")
    else:
        block = selection_fn[1].split("\n}\n", 1)[0]
        authority = block.find("dt_unit_authority(c, primary, &authority)")
        gate = block.find("out->controlled = authority.can_order;")
        if authority < 0 or gate < 0 or authority > gate:
            errors.append("selection controllability bypasses unit authority")
    # The target path must not use the owner gate.  A neutral gold mine is a
    # valid order recipient: tap orders, long tap selects.  The selection
    # source keeps can_order; the target helper uses the native predicate
    # only.
    unit_fn = dt.split("static int dt_unit_controlled(", 1)
    if len(unit_fn) != 2:
        errors.append("target controllability helper missing")
    else:
        block = unit_fn[1].split("\n}\n", 1)[0]
        if "dt_unit_native_controllable(c, unit)" not in block:
            errors.append("target controllability bypasses the native predicate")
        if ("dt_unit_authority" in block or "can_order" in block or
                "0x58u" in block):
            errors.append("target controllability still uses the owner gate")
    native_fn = dt.split("static int dt_unit_native_controllable(", 1)
    if len(native_fn) != 2:
        errors.append("native target controllability helper missing")
    else:
        block = native_fn[1].split("\n}\n", 1)[0]
        if "DT_FN_UNIT_CONTROLLABLE" not in block:
            errors.append("native target controllability lost 0x6F66EC60")
        if "0x58u" in block or "can_order" in block:
            errors.append("native target controllability reads the owner slot")
    authority_fn = dt.split("static int dt_unit_authority(", 1)
    if len(authority_fn) != 2:
        errors.append("unit authority helper missing")
    else:
        block = authority_fn[1].split("\n}\n", 1)[0]
        owner = block.find("wc3_rd16g(unit + 0x58u)")
        gate = block.find("wc3_dt_selection_can_order(")
        if owner < 0 or gate < 0 or owner > gate:
            errors.append("unit authority ignores neutral owner")
    # The selected-unit grid's buttons use the +0x90 visible flag, not the
    # CFrame +0x54 flag that dt_console_rect_snapshot() checks.  Reading the
    # rect through the snapshot helper silently rejected every cell, so keep
    # the direct rect read and the grid gate/tap rules wired.
    grid_fn = dt.split("static uint32_t dt_grid_button_at", 1)
    if len(grid_fn) != 2:
        errors.append("selected-unit grid hit test missing")
    else:
        block = grid_fn[1].split("\n}\n", 1)[0]
        if "DT_GRID_BUTTON_VISIBLE" not in block:
            errors.append("grid hit test lost the +0x90 visibility check")
        if "dt_console_rect_read(button" not in block:
            errors.append("grid hit test uses the +0x54 rect snapshot gate")
    for token in ("dt_grid_snapshot(", "wc3_hle_direct_touch_grid_rect",
                  "wc3_dt_grid_release_select("):
        if token not in dt:
            errors.append(f"selected-unit grid tap/gate rule missing: {token}")

    if errors:
        for line in errors:
            print(f"native-press-barrier: {line}", file=sys.stderr)
        return 1
    print("native-press-barrier: single press entry point, no touch-side bypass")
    return 0


def test_direct_touch_wiring() -> int:
    """T0: guest-executor wiring for reset, grid, field, long tap and portrait.

    The pure rules are covered by direct_touch_test.  This gate keeps the
    guest call order that the pure tests cannot see: reset policies must keep
    their exact composition/order, a grid gesture must keep DOWN/MOVE/UP
    ownership, a tap/long tap must resolve their target once and execute the
    resulting plan without a second pick, and portrait follow must take the
    holder published at [portrait+0x238] rather than rebuilding it.
    """
    def strip_comments(text: str) -> str:
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        return re.sub(r"//[^\n]*", "", text)

    dt = strip_comments(read_dt_executor())
    host = strip_comments(
        (ROOT / "runtime" / "platform" / "android" / "controls"
         / "direct_touch.c").read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    controls = strip_comments(
        (ROOT / "runtime" / "platform" / "android" / "controls"
         / "controls.c").read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    intent = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_intent.h")
        .read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    # The smart-order policy now lives in its own pure header; both headers
    # are the same logical rule for the wiring audit.
    intent += "\n" + strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_smart_order.h")
        .read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    camera_math = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_camera_math.h")
        .read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    errors: list[str] = []

    # Camera target math is pure: it may not reach into guest memory or the
    # dispatcher.  The state machine that owns those calls stays in the core.
    if re.search(r"\b0x6[0-9A-Fa-f]{7}\b", camera_math):
        errors.append("pure camera math contains a guest address")
    for token in ("wc3_rd32g(", "wc3_wr32g(", "dt_call_thiscall("):
        if token in camera_math:
            errors.append(
                f"pure camera math depends on guest state: {token}")

    # The rev3 pure rule exposes one selection verdict, one target verdict and
    # one gesture decision.  It must not grow a second tap/long-tap policy or
    # a target-side classifier.
    for token in ("wc3_dt_native_smart_is_low", "wc3_dt_low_order_is_low",
                  "wc3_dt_concrete_move_authoritative",
                  "wc3_dt_concrete_low",
                  "wc3_dt_smart_needs_concrete",
                  "wc3_dt_selection_verdict", "wc3_dt_target_verdict",
                  "wc3_dt_gesture_decision",
                  "WC3_DT_TARGET_ACCEPT_CAPABILITY",
                  "WC3_DT_TARGET_ACCEPT_EXECUTION",
                  "WC3_DT_PRIORITY_NONE", "WC3_DT_PRIORITY_FALLBACK",
                  "WC3_DT_ACTION_SMART_ORDER", "WC3_DT_ACTION_ATTACK_MOVE"):
        if token not in intent:
            errors.append(f"smart-order pure rule missing: {token}")
    if "wc3_dt_tap_action" in intent:
        errors.append("gesture-specific tap override still in the pure header")
    for token in ("wc3_dt_smart_is_target_action", "WC3_DT_SMART_TARGET_ACTION",
                  "wc3_dt_smart_unit_class", "Wc3DtSmartTargetFacts",
                  "Wc3DtSmartSourceFacts",
                  "manual_low", "Wc3DtTapIntent", "Wc3DtSmartPriority",
                  "WC3_DT_ACTION_CLEAR",
                  "wc3_dt_ambiguous_result_is_move",
                  "wc3_dt_selection_verdict_with_target",
                  "target_repairable", "target_damage_known",
                  "target_damaged"):
        if token in intent:
            errors.append(
                f"rejected target classifier or legacy API still in the pure "
                f"header: {token}")
    # The pure header keeps one documented gold-mine exception: the native
    # target fact and the two source/target functions.  Any other classifier
    # spelling still fails the gate.
    gold_mine = intent
    for allowed in ("int gold_mine;",
                    "wc3_dt_rally_to_gold_mine_source_ok",
                    "wc3_dt_rally_to_gold_mine_intent",
                    "target_gold_mine"):
        gold_mine = gold_mine.replace(allowed, "")
    if "gold_mine" in gold_mine:
        errors.append(
            "rejected target classifier or legacy API still in the pure "
            "header: gold_mine")
    if "wc3_dt_unit_type_tap_order" in intent:
        errors.append("rawcode tap-order exception still in the pure header")
    # 0x6F370DA0 maps only 3..0xDB; codes 1 and 2 are no-ability fallbacks
    # and must stay low even when the 0xDC flag is set.
    if "static inline int wc3_dt_native_smart_is_low(" in intent:
        body = intent.split("static inline int wc3_dt_native_smart_is_low(",
                            1)[1].split("}\n", 1)[0]
        if "result < 3u" not in body:
            errors.append("smart branch predicate drops the 1/2 fallback codes")

    def function_body(marker: str) -> str:
        start = dt.rfind(marker)
        if start < 0:
            return ""
        end = dt.find("\n}\n", start)
        return dt[start:end] if end >= 0 else ""

    def require_order(block: str, tokens: tuple[str, ...], label: str) -> None:
        pos = -1
        for token in tokens:
            found = block.find(token, pos + 1)
            if found < 0:
                errors.append(f"{label}: missing {token}")
            else:
                pos = found

    # Phase 1 reset policies.  FULL drops every game-owned gesture, PAUSE
    # keeps the context but cancels an armed press/follow, STALE touches only
    # native owners.  The order is part of the behavior.
    reset = function_body("static void dt_state_reset(")
    if not reset:
        errors.append("dt_state_reset definition missing")
    else:
        full = reset.split("case DT_RESET_FULL:", 1)
        pause = reset.split("case DT_RESET_PAUSE:", 1)
        stale = reset.split("case DT_RESET_STALE:", 1)
        if len(full) != 2 or len(pause) != 2 or len(stale) != 2:
            errors.append("reset policy case missing")
        else:
            require_order(
                full[1].split("case DT_RESET_PAUSE:", 1)[0],
                ("dt_scratch_invalidate", "dt_grid_reset", "dt_hero_reset",
                 "dt_inventory_reset", "dt_command_reset",
                 "dt_command_target_reset", "dt_field_reset",
                 "dt_camera_pan_reset", "dt_field_click_reset",
                 "dt_native_release", "dt_portrait_release",
                 "wc3_direct_touch_clear"),
                "reset FULL")
            require_order(
                pause[1].split("case DT_RESET_STALE:", 1)[0],
                ("dt_grid_reset", "dt_hero_reset", "dt_inventory_reset",
                 "dt_command_reset", "dt_command_target_reset",
                 "dt_field_reset", "dt_camera_pan_reset",
                 "dt_minimap_native_pause",
                 "g_native_up_pending", "dt_native_abort",
                 "g_field_defer_active", "dt_field_click_reset",
                 "dt_beacon_cancel", "dt_portrait_request_release_if_active"),
                "reset PAUSE")
            require_order(
                stale[1],
                ("dt_grid_reset", "dt_hero_reset", "dt_inventory_reset", "dt_command_reset",
                 "dt_command_target_reset", "dt_field_click_reset",
                 "dt_native_release"),
                "reset STALE")

    # A minimap drag is one contact bound to one pointer id.  The dispatch
    # must close a stale drag before any consumer sees the new DOWN, resolve
    # the MINIMAP route before the HUD/tap paths, and end the drag on the
    # pause transition.
    dispatch = function_body("static void dt_dispatch(")
    if not dispatch:
        errors.append("dt_dispatch definition missing")
    else:
        require_order(
            dispatch,
            ("dt_minimap_note_down", "g_pause_menu_active",
             "dt_beacon_pointer", "WC3_DIRECT_TOUCH_ROUTE_MINIMAP",
             "dt_minimap_native_pointer(c, ev, width, height)"),
            "dispatch minimap")
    if "wc3_dt_minimap_contact_ended(" not in dt:
        errors.append("minimap contact lifetime rule is not applied")

    # Phase 1 snapshot: the three pump boundaries must publish the same
    # frames in the same order.
    snapshot = function_body("void dt_snapshot_all(")
    if not snapshot:
        errors.append("dt_snapshot_all definition missing")
    else:
        require_order(
            snapshot,
            ("dt_portrait_snapshot", "dt_minimap_snapshot",
             "dt_minimap_panel_snapshot", "dt_beacon_snapshot",
             "dt_command_snapshot", "dt_grid_snapshot",
             "dt_inventory_snapshot"),
            "snapshot all")

    # Start/reset clear the same eight frames through one entry point.  Keep
    # the order and count pinned so a future publisher cannot be cleared at
    # only one lifecycle boundary.
    cleared = function_body("void dt_snapshot_clear_all(")
    if not cleared:
        errors.append("dt_snapshot_clear_all definition missing")
    else:
        require_order(
            cleared,
            ("dt_portrait_publish", "dt_minimap_publish",
             "dt_minimap_panel_publish", "dt_beacon_publish",
             "dt_command_publish", "dt_grid_publish",
             "dt_inventory_publish", "dt_hero_publish"),
            "snapshot clear all")
    if dt.count("dt_snapshot_clear_all();") != 2:
        errors.append("start/reset do not share the snapshot clear")

    # Phase 2 grid ownership.  DOWN arms one pointer and resolves target or
    # subgroup once; MOVE switches only after crossing a cell; UP re-tests
    # only a possible tap and always releases the grid state.
    grid = function_body("int dt_grid_pointer(")
    if not grid:
        errors.append("dt_grid_pointer definition missing")
    else:
        down = grid.split("case WC3_DIRECT_TOUCH_POINTER_DOWN:", 1)
        move = grid.split("case WC3_DIRECT_TOUCH_POINTER_MOVE:", 1)
        up = grid.split("case WC3_DIRECT_TOUCH_POINTER_UP:", 1)
        if len(down) != 2 or len(move) != 2 or len(up) != 2:
            errors.append("grid pointer phase case missing")
        else:
            require_order(
                down[1].split("case WC3_DIRECT_TOUCH_POINTER_MOVE:", 1)[0],
                ("g_grid.active = 1", "g_grid.pointer = ev->pointer_id",
                 "g_grid.moved = 0", "g_grid.target = 0",
                 "g_grid.switched = 0", "if (target)", "dt_grid_target",
                 "g_grid.target = 1",
                 "g_grid.switched = (uint8_t)dt_grid_switch"),
                "grid DOWN")
            require_order(
                move[1].split("case WC3_DIRECT_TOUCH_POINTER_UP:", 1)[0],
                ("if (g_grid.target)", "dt_grid_button_at",
                 "g_grid.moved = 1", "dt_grid_switch"),
                "grid MOVE")
            require_order(
                up[1].split("default:", 1)[0],
                ("!g_grid.target && !g_grid.moved && !g_grid.switched",
                 "dt_grid_button_at", "wc3_dt_grid_release_select",
                 "g_grid.switched))", "dt_grid_select_unit",
                 "dt_grid_reset"),
                "grid UP")

    # Phase 2/3 long tap: the deadline owns the single resolve and decision.
    # The release adapter validates the cached context and passes a plan to
    # the shared executor; neither path may pick, resolve or re-decide.
    deadline = function_body("DtLongDecision dt_long_tap_select_ready(")
    if not deadline:
        errors.append("dt_long_tap_select_ready definition missing")
    else:
        if "dt_pick_at_prepare(" in deadline:
            errors.append("long tap bypasses the shared target resolver")
        if "dt_event_point(" in deadline:
            errors.append("long tap repeats coordinate conversion")
        require_order(
            deadline,
            ("dt_resolve_target_at(", "dt_decide_target(",
             "gesture.long_action", "dt_action_plan_from_resolution(",
             "&context_out->plan"),
            "long tap deadline")
        if "dt_execute_action(" in deadline:
            errors.append("long tap executes before the release")
        if "dt_smart_order_at(" in deadline:
            errors.append("long tap bypasses the plan executor")
    executor = function_body("DtOrderResult dt_execute_plan(")
    if not executor:
        errors.append("dt_execute_plan definition missing")
    else:
        for token in ("plan->action", "plan->target", "dt_cached_unit_order(",
                      "dt_native_right_fallback(",
                      "dt_order_attack_point(", "dt_attack_selection_allowed(",
                      "DT_ORDER_ATTACK_MOVE", "WC3_DT_CACHED_GHOST"):
            if token not in executor:
                errors.append(f"plan executor missing: {token}")
        if "hle_android_key_event_synthetic(" in executor:
            errors.append("plan executor still synthesizes a key")
        # The terrain smart-order leg is its own helper because it needs one
        # execution-time right pick.  The executor must call it, and the
        # helper must keep both native legs.
        terrain_smart = function_body(
            "static DtOrderResult dt_execute_terrain_smart(")
        if not terrain_smart:
            errors.append("terrain smart-order helper missing")
        else:
            for token in ("dt_order_ground(",
                          "dt_native_right_fallback(",
                          "DT_ORDER_GROUND", "DT_ORDER_NONE"):
                if token not in terrain_smart:
                    errors.append(
                        f"terrain smart-order helper missing: {token}")
            if ("dt_order_ground(c, ctx, plan->target.wx, "
                    "plan->target.wy)") not in terrain_smart:
                errors.append(
                    "terrain smart-order helper lost the plan target")
        if "dt_execute_terrain_smart(" not in executor:
            errors.append("plan executor lost the terrain smart-order leg")
        cached_unit = function_body(
            "static DtOrderResult dt_cached_unit_order(")
        if not cached_unit:
            errors.append("cached unit-order helper missing")
        else:
            for token in ("dt_scratch_alloc()", "dt_order_unit(",
                          "dt_scratch_free(", "dt_unit_order_result("):
                if token not in cached_unit:
                    errors.append(f"cached unit-order helper missing: {token}")
        fallback = function_body("static int dt_native_right_fallback(")
        if not fallback:
            errors.append("native-right fallback helper missing")
        else:
            for token in ("dt_world_click_allowed(", "dt_native_right_click("):
                if token not in fallback:
                    errors.append(f"native-right fallback missing: {token}")
        for forbidden in ("dt_resolve_target_at(", "dt_decide_target(",
                          "dt_pick_at_prepare(", "dt_pick_at_execute(",
                          "dt_smart_order_at(", "dt_execute_action(",
                          "dt_smart_decide("):
            if forbidden in executor:
                errors.append(
                    f"plan executor re-resolves or re-decides: {forbidden}")
    if "static DtOrderResult dt_execute_cached_order(" in dt:
        errors.append("cached executor adapter must not rebuild the plan")
    if "static DtOrderResult dt_long_tap_at(" in dt:
        errors.append("old re-resolving long-tap path is still present")
    release = function_body("void dt_field_select_end(")
    if not release:
        errors.append("deferred release path missing")
    else:
        require_order(
            release,
            ("wc3_dt_gesture_context_valid(", "dt_execute_plan(",
             "dt_cached_target_release("),
            "deferred release")
        if "deferred.plan.target" not in release:
            errors.append("deferred release does not use the cached plan target")
        for forbidden in ("dt_resolve_target_at(", "dt_decide_target(",
                          "dt_pick_at_prepare(", "dt_smart_order_at("):
            if forbidden in release:
                errors.append(f"deferred release re-resolves: {forbidden}")
    release_tap = function_body("static void dt_field_release_tap(")
    if not release_tap:
        errors.append("tap-release resolver missing")
    else:
        for forbidden in ("dt_ready_route(", "dt_pause_menu_active()"):
            if forbidden in release_tap:
                errors.append(
                    f"tap-release resolver repeats a pump probe: {forbidden}")
        if ("dt_field_target_tap_ready(c, ev->x, ev->y, pause_menu)"
                not in release_tap):
            errors.append("tap-release resolver does not use the pump pause")
    dispatch = function_body("static void dt_dispatch(")
    if not dispatch:
        errors.append("dispatch definition missing")
    elif "dt_field_release_tap(c, ctx, route, pause_menu, ev" not in dispatch:
        errors.append("dispatch does not pass the pump state to tap release")
    if dt.count("static Wc3DtFieldTarget dt_field_target_from_kind(") != 1:
        errors.append("target-kind mapping must have one definition")
    if dt.count("DtOrderResult dt_execute_plan(") != 1:
        errors.append("plan executor must have one definition")
    if "dt_plan_allowed(c, ctx, plan)" not in executor:
        errors.append("plan executor lost its world-order guard")

    # Phase 7 invariants.  A tap resolves at release and decides once.  A
    # long tap resolves and decides once at the deadline.  Both share the
    # resolver and the plan executor, but only the tap executes directly.
    for marker in ("static void dt_tap(",
                   "DtLongDecision dt_long_tap_select_ready("):
        body = function_body(marker)
        if not body:
            errors.append(f"gesture entry point missing: {marker}")
        elif "dt_resolve_target_at(" not in body:
            errors.append(f"gesture entry point bypasses the resolver: {marker}")
    tap = function_body("static void dt_tap(")
    if tap:
        require_order(
            tap,
            ("dt_resolve_target_at(", "dt_decide_target(",
             "dt_action_plan_from_resolution(", "dt_execute_tap_plan("),
            "tap plan")
        for forbidden in ("dt_pick_at_prepare(", "dt_pick_at_execute(",
                          "dt_smart_order_at(", "dt_execute_action("):
            if forbidden in tap:
                errors.append(f"tap re-resolves before execution: {forbidden}")
    if "static DtOrderResult dt_smart_order_at(" in dt:
        errors.append("old second-pick tap executor is still present")
    # The resolver owns the one left-button pick.  The terrain smart-order
    # helper has a separate right pick, so this check stays on the exact
    # left-button call rather than every pick invocation.
    left_pick = "dt_pick_at_execute(c, ctx, &at, 1u)"
    resolver = function_body("DtPickAtStatus dt_resolve_target_at(")
    if not resolver:
        errors.append("target resolver missing")
    elif left_pick not in resolver:
        errors.append("left pick resolver lost its left-button pick")
    if dt.count(left_pick) != 1:
        errors.append("left pick must have one call site in the resolver")
    decide = function_body("static Wc3DtDecision dt_smart_decide(")
    if not decide:
        errors.append("dt_smart_decide definition missing")
    else:
        source_gate = decide.find("wc3_dt_rally_to_gold_mine_source_ok(")
        townhall = decide.find("dt_unit_is_townhall(")
        gold_call = decide.find("dt_unit_has_gold_mine(")
        if (min(source_gate, townhall, gold_call) < 0 or
                not (source_gate < townhall < gold_call)):
            errors.append(
                "gold-mine ability classifier is not behind the Town Hall "
                "source gate")
        if "dt_selection_nonempty(" in decide:
            errors.append("dt_smart_decide re-reads the selection count")
        probe_pos = decide.find("dt_native_target_snapshot(")
        guard_pos = decide.find("if (selection_verdict == WC3_DT_SELECTION_LOW)")
        if probe_pos < 0:
            errors.append("dt_smart_decide lost the native target query")
        elif guard_pos < 0 or guard_pos > probe_pos:
            errors.append(
                "target query is not gated by the LOW selection verdict")
        elif "target_controllable" in decide[guard_pos:probe_pos]:
            errors.append("target query is still gated by target controllability")
        if "target_controllable" in decide:
            errors.append("dt_smart_decide is still gated by target controllability")
        if "wc3_dt_native_smart_is_ambiguous_high(" not in decide:
            errors.append("dt_smart_decide lost the ambiguous-high input")
        for forbidden in ("dt_target_health(", "target_health",
                          "target_repairable", "target_damage_known",
                          "target_damaged",
                          "selection_verdict_with_target",
                          "wc3_rd16g(target_unit + 0x58u)",
                          "dt_unit_authority(", "can_order"):
            if forbidden in decide:
                errors.append(
                    f"dt_smart_decide uses target ownership/health: {forbidden}")
        if "wc3_dt_gesture_decision(" not in decide:
            errors.append("dt_smart_decide lost the one pure gesture decision")
    decide_target = function_body("Wc3DtDecision dt_decide_target(")
    if not decide_target:
        errors.append("dt_decide_target definition missing")
    else:
        for forbidden in ("target->controllable", "target.controllable",
                          "0x58u", "can_order", "dt_unit_authority("):
            if forbidden in decide_target:
                errors.append(
                    f"dt_decide_target uses target ownership/controllability: "
                    f"{forbidden}")
    oracle = function_body("static int dt_native_target_snapshot(")
    if not oracle:
        errors.append("dt_native_target_snapshot definition missing")
    else:
        if "UINT32_MAX" not in oracle:
            errors.append("target oracle lost its failure sentinel")
        if ("const uint32_t args[4] = { order, player_id, 0u, source_unit }"
                not in oracle):
            errors.append("target oracle call shape drifted")
        if "DT_FN_SMART_TARGET_DESC 0x6F69E040u" not in dt:
            errors.append("target descriptor validator missing")
        for token in ("DT_FN_SMART_TARGET_DESC", "DT_FN_SMART_DESC_BUILD_UNIT",
                      "dt_scratch_alloc()", "descriptor_status",
                      "descriptor_answer", "unit_status", "unit_answer",
                      "cargo_status", "cargo_answer", "replenish_status",
                      "replenish_answer"):
            if token not in oracle:
                errors.append(f"target evidence slot missing: {token}")
        for token in ("0x58u", "wc3_rd16g(target_unit", "dt_unit_authority(",
                      "wc3_dt_selection_can_order(", "can_order"):
            if token in oracle:
                errors.append(
                    f"target oracle reads target ownership: {token}")
    probe = function_body("static int dt_smart_probe_begin(")
    if not probe:
        errors.append("smart probe builder definition missing")
    else:
        for token in ("DT_FN_SMART_DESC_BUILD_UNIT", "target_unit",
                      "DT_FN_SMART_TARGET_KIND", "target_kind",
                      "probe->target_unit", "probe->player_id"):
            if token not in probe:
                errors.append(f"smart probe builder lost: {token}")
        for token in ("DT_FN_SMART_DESC_BUILD_CLICK", "desc_source",
                      "target_link", "DT_FN_SMART_TARGET_LINK"):
            if token in probe:
                errors.append(f"smart probe builder still uses: {token}")
    smart_query = function_body("static int dt_native_smart_is_low(")
    if not smart_query:
        errors.append("native smart query definition missing")
    else:
        for token in ("DT_FN_SMART_QUERY_UNIT", "probe->target_unit",
                      "wc3_dt_smart_needs_concrete(", "if (answer->concrete_queried)",
                      "wc3_dt_concrete_low("):
            if token not in smart_query:
                errors.append(f"native smart query lost: {token}")
        for token in ("DT_FN_SMART_QUERY_DESC", "probe->target_link",
                      "DT_FN_SMART_TARGET_LINK"):
            if token in smart_query:
                errors.append(f"native smart query still uses: {token}")
    low_query = function_body("static int dt_native_low_order_query(")
    if not low_query:
        errors.append("concrete low-order query definition missing")
    else:
        for token in ("dt_smart_query_run(", "DT_FN_SMART_QUERY_DESC",
                      "probe->desc"):
            if token not in low_query:
                errors.append(f"concrete low-order query lost: {token}")
        if "DT_FN_SMART_TARGET_UNIT" in low_query:
            errors.append("concrete low-order query absorbed the target oracle")
    guarded_query = function_body("static int dt_smart_query_run_raw(")
    if not guarded_query:
        errors.append("native query lock/flag guard definition missing")
    else:
        for token in ("DT_FN_SMART_LOCK", "DT_FN_SMART_UNLOCK",
                      "DT_SMART_FLAG_GLOBAL"):
            if token not in guarded_query:
                errors.append(f"query guard lost: {token}")
    specific = function_body("static int dt_native_target_specific_answers(")
    if not specific:
        errors.append("dt_native_target_specific_answers definition missing")
    else:
        for token in ("WC3_DT_ADAPTER_NOT_APPLICABLE",
                      "WC3_DT_ADAPTER_FAILED", "WC3_DT_ADAPTER_OK",
                      "dt_cargo_validator_known(",
                      "dt_replenish_validator_known("):
            if token not in specific:
                errors.append(
                    f"target specific applicability status missing: {token}")
    if ("DT_FN_REPLENISH_WRAPPER" not in dt
            or "0x6F6261F0u" not in dt):
        errors.append("named Replenish wrapper allowlist missing")
    if "typedef Wc3DtGestureContext DtDeferredHold;" not in dt:
        errors.append("DtDeferredHold must be the rev3 gesture context")
    context = re.search(r"typedef struct \{([^}]*)\} Wc3DtGestureContext\s*;",
                        intent, re.S)
    if not context:
        errors.append("Wc3DtGestureContext definition missing")
    else:
        for field in ("plan", "selection", "pointer", "active"):
            if not re.search(r"\b" + field + r"\b", context.group(1)):
                errors.append(f"gesture context lost field: {field}")
        for field in ("decision", "target", "hold_x", "hold_y",
                      "selection_verdict", "target_verdict", "priority",
                      "answer", "object"):
            if re.search(r"\b" + field + r"\b", context.group(1)):
                errors.append(f"gesture context leaks stale field: {field}")
    if "void dt_field_deferred_clear(CPU *c)" not in dt:
        errors.append("deferred release does not take a CPU for ref release")
    snapshot = function_body("int dt_selection_snapshot(")
    if not snapshot:
        errors.append("selection snapshot definition missing")
    else:
        for token in ("out->count", "out->hash", "out->generation"):
            if token not in snapshot:
                errors.append(f"selection identity lost {token}")
    if "static inline int wc3_dt_selection_equal(" not in intent:
        errors.append("selection equality helper missing")
    if "static inline int wc3_dt_gesture_context_valid(" not in intent:
        errors.append("gesture context validation helper missing")

    # Tap and long tap are one pure decision.  Both action fields must come
    # from the same priority/verdict computation, and there must be no second
    # gesture-specific wrapper that can drift from it.
    decision_marker = "static inline Wc3DtDecision wc3_dt_gesture_decision("
    start = intent.rfind(decision_marker)
    end = intent.find("\n}\n", start) if start >= 0 else -1
    decision_body = intent[start:end] if start >= 0 and end >= 0 else ""
    if not decision_body:
        errors.append("wc3_dt_gesture_decision definition missing")
    else:
        for token in ("decision.tap_action", "decision.long_action",
                      "WC3_DT_PRIORITY_NONE", "WC3_DT_PRIORITY_FALLBACK",
                      "WC3_DT_TARGET_ACCEPT_EXECUTION"):
            if token not in decision_body:
                errors.append(f"gesture decision bypassed: {token}")
    for stale in ("wc3_dt_tap_unit_intent(", "wc3_dt_long_tap_unit_intent(",
                  "wc3_dt_unit_gesture_policy(", "wc3_dt_gesture_action("):
        if stale in intent:
            errors.append(f"legacy gesture policy still present: {stale}")

    # Phase 2/3 portrait: the published holder is used for follow; the CUnit
    # is resolved separately for position/target mode.
    portrait = function_body("int dt_portrait_lookup(")
    follow = function_body("void dt_portrait_follow_start(")
    if not portrait or not follow:
        errors.append("portrait lookup/follow missing")
    else:
        for token in ("DT_UI_PORTRAIT", "DT_PORTRAIT_UNIT",
                      "dt_handle_unit"):
            if token not in portrait:
                errors.append(f"portrait lookup lost {token}")
        require_order(
            follow,
            ("dt_portrait_lookup(c, ctx, &holder, &unit)",
             "dt_unit_holder", "DT_FN_CAMERA_FOLLOW",
             "g_portrait_follow_active = 1"),
            "portrait follow")

    # Phase 3: one UI probe per pump feeds both decisions, but only the
    # semantic context may require manager+0x60.  The physical route must not.
    route = function_body(
        "static Wc3DirectTouchRoute dt_route_snapshot_from_probe(")
    context = function_body("static int dt_context_from_probe(")
    route_wrapper = function_body(
        "static Wc3DirectTouchRoute dt_route_snapshot(void)")
    context_wrapper = function_body("static int dt_context_impl(")
    pump = function_body("static void dt_pump_routes(")
    if (not route or not context or not route_wrapper or not context_wrapper
            or not pump):
        errors.append("route/context/pump definition missing")
    else:
        if "dt_ui_probe(&probe)" not in route_wrapper:
            errors.append("physical route wrapper does not use dt_ui_probe")
        if "dt_ui_probe(&probe)" not in context_wrapper:
            errors.append("semantic context wrapper does not use dt_ui_probe")
        if "dt_ui_probe(" in route:
            errors.append("physical route probes twice")
        if "dt_ui_probe(" in context:
            errors.append("semantic context probes twice")
        if "probe->manager_ok" in route:
            errors.append("physical route requires manager+0x60")
        if "probe->manager_ok" not in context:
            errors.append("semantic context lost the manager+0x60 gate")
        if "dt_ui_probe(&probe)" not in pump:
            errors.append("pump route does not use one shared UI probe")
        if "dt_ready_route_from_probe(" not in pump:
            errors.append("pump route bypasses the shared readiness probe")
        if "dt_route_snapshot_from_probe(" not in pump:
            errors.append("pump route bypasses the shared physical probe")

    # Boundary semantics stay explicit: the field is inclusive, the HUD
    # rectangles are half-open.
    field = function_body("int dt_field_contains(")
    hud = function_body("int dt_field_hud_contains(")
    if "wc3_dt_rect_contains_inclusive" not in field:
        errors.append("field rectangle does not use the inclusive helper")
    if "wc3_dt_point_in_rect" not in hud:
        errors.append("HUD rectangle does not use the half-open helper")

    # D16: host gates keep the explicit inclusive helper.  D17/D18: pointer
    # activity and surface normalisation have one named host helper.
    if "direct_touch_rect_contains_inclusive" not in controls:
        errors.append("host inclusive rect helper missing")
    if "direct_touch_gate_contains_inclusive" not in controls:
        errors.append("host rect gate helper missing")
    if "direct_touch_rect_contains(" in controls:
        errors.append("host rect gate still uses an unnamed contains helper")
    if "static int dt_pointer_active(" not in host:
        errors.append("host pointer-active helper missing")
    if "event.x = normalized_x(dt, x)" not in host:
        errors.append("host event x is not normalised through the helper")
    if "event.y = normalized_y(dt, y)" not in host:
        errors.append("host event y is not normalised through the helper")

    # Beacon placement must use the native ally-ping sender.  AddSignal only
    # draws the local ring; the network command is what allies receive.  The
    # local fallback stays for a non-network game, where there is no echo.
    beacon = function_body("static int dt_add_beacon(")
    if not beacon:
        errors.append("dt_add_beacon definition missing")
    else:
        if not re.search(r"#define\s+DT_FN_SEND_ALLY_PING\s+0x6F3C4DE0u", dt):
            errors.append("ally-ping sender address changed")
        require_order(
            beacon,
            ("DT_FN_SEND_ALLY_PING", "DT_GAME_FLAG_NETWORK",
             "DT_FN_ADD_SIGNAL"),
            "beacon send/fallback")
    minimap_place = function_body("static int dt_beacon_place_minimap(")
    if "dt_add_beacon(" not in minimap_place:
        errors.append("minimap beacon does not use dt_add_beacon")

    # The field unit owns the selection/target/deferred state.  The core may
    # call its entry points and query ownership, but must not reach into the
    # state or read the native-button globals from the field unit.
    core_file = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch.c").read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    field_file = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_field.c").read_text(
             encoding="utf-8", errors="replace").replace("\r\n", "\n"))
    if "g_field_drag" in core_file:
        errors.append("field gesture state leaked into the routing core")
    if "g_field_drag" not in field_file:
        errors.append("field gesture state missing from the field unit")
    for name in ("dt_field_select_begin", "dt_field_select_drag_begin",
                 "dt_field_select_move", "dt_field_select_end",
                 "dt_field_target_gesture_begin",
                 "dt_field_target_gesture_move",
                 "dt_field_target_gesture_end", "dt_field_reset"):
        if f"void {name}(" not in field_file:
            errors.append(f"field entry point missing: {name}")
    if "dt_field_target_gesture_active()" not in core_file:
        errors.append("core does not query the field target gesture owner")
    if "g_native_down" in field_file or "g_native_release.left" in field_file:
        errors.append("field unit reads native button state directly")

    if errors:
        for line in errors:
            print(f"direct-touch-wiring: {line}", file=sys.stderr)
        return 1
    print("direct-touch-wiring: reset, grid, tap/long plan and portrait order kept")
    return 0


def test_inventory_gesture() -> int:
    """T0: inventory gate and release stay on the exact native click path."""
    errors: list[str] = []
    hle = read_dt_executor()
    hle_h = (ROOT / "runtime/hle/android/direct_touch/hle_direct_touch.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    controls = (ROOT / "runtime/platform/android/controls/controls.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    host = (ROOT / "apps/android_gameactivity/src/main/cpp/host_shell.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")

    # Phase 1 routes all three pump boundaries through dt_snapshot_all(),
    # which owns the inventory snapshot call.  Keep the three call sites plus
    # the definition and verify the inventory snapshot remains inside it.
    if hle.count("dt_snapshot_all(") < 4:
        errors.append("inventory snapshot is not published from idle/service/final")
    else:
        snapshot = hle.split("void dt_snapshot_all(", 1)
        snapshot_body = snapshot[1].split("\n}\n", 1)[0] if len(snapshot) == 2 else ""
        if "dt_inventory_snapshot(" not in snapshot_body:
            errors.append("snapshot_all does not publish the inventory rect")
    if "int wc3_hle_direct_touch_inventory_rect(" not in hle:
        errors.append("inventory rect read function missing")
    if "int wc3_hle_direct_touch_inventory_rect(" not in hle_h:
        errors.append("inventory rect declaration missing")
    if "dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);" not in hle:
        errors.append("inventory snapshot is not cleared")

    finish = hle.split("void dt_inventory_finish(", 1)
    if len(finish) != 2:
        errors.append("inventory finish missing")
    else:
        body = finish[1].split("\n}\n", 1)[0]
        if "wc3_dt_inventory_release(" not in body:
            errors.append("inventory finish bypasses the pure release rule")
        if "dt_inventory_hud_contains(" not in body:
            errors.append("inventory finish has no HUD exclusion")
        # The release posts exactly one confirming click.  The taking right
        # click belongs to the move that leaves the source slot, and the
        # release must not re-read the slot contents or the target mode: a
        # real drag has already emptied the slot and turned the mode on.
        if "dt_native_right_click(" in body:
            errors.append("inventory finish still pairs the clicks on UP")
        if "dt_native_left_click(" not in body:
            errors.append("inventory finish posts no confirming click")
        if "dt_inventory_slot_at(bar, down_x, down_y" in body:
            errors.append("inventory finish re-validates the source slot")

    hud = hle.split("int dt_inventory_hud_contains(", 1)
    if len(hud) != 2:
        errors.append("inventory HUD exclusion missing")
    else:
        block = hud[1].split("\n}\n", 1)[0]
        if "dt_field_hud_contains(nx, ny)" not in block:
            errors.append("inventory HUD exclusion bypasses the gated field HUD rects")
        for name in ("g_command_snapshot", "g_inventory_snapshot",
                     "g_grid_snapshot", "g_minimap_snapshot",
                     "g_minimap_panel_snapshot", "g_portrait_snapshot",
                     "g_beacon_snapshot"):
            if name in block:
                errors.append(f"inventory HUD exclusion reads raw snapshot {name}")

    pointer = hle.split("int dt_inventory_pointer(", 1)
    if len(pointer) != 2:
        errors.append("inventory pointer handler missing")
    else:
        block = pointer[1].split("\n}\n", 1)[0]
        if "WC3_DIRECT_TOUCH_ROUTE_NATIVE" not in block:
            errors.append("inventory pointer does not require the NATIVE route")
        if "height, 1, NULL)" not in block:
            errors.append("inventory press does not require an occupied slot")
        if "dt_native_right_click(" not in block:
            errors.append("inventory pointer never takes the item")
        if "dt_native_move(" not in block:
            errors.append("inventory drag does not follow the finger")
        if "inv-recycle" not in block:
            errors.append("inventory pointer never closes a recycled contact")

    route = controls.split("static Wc3DirectTouchRoute direct_touch_route_for(", 1)
    if len(route) != 2:
        errors.append("controls route resolver missing")
    else:
        block = route[1]
        gate = block.find("direct_touch_inventory_contains(x, y)")
        field = block.find(
            "if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&\n"
            "        direct_touch_field_contains(x, y))")
        if gate < 0:
            errors.append("controls route misses the inventory gate")
        elif field < 0 or gate > field:
            errors.append("inventory gate is not checked before the field")
    if "void controls_set_direct_touch_inventory_gate(" not in controls:
        errors.append("inventory gate setter missing")
    if "controls_set_direct_touch_inventory_gate(" not in host:
        errors.append("host does not wire the inventory gate")

    if errors:
        for line in errors:
            print(f"inventory-gesture: {line}", file=sys.stderr)
        return 1
    print("inventory-gesture: NATIVE gate, occupied source, pure release rule")
    return 0


def test_hero_target() -> int:
    """T0: hero-bar slots are gated natively and target through 0x50065."""
    errors: list[str] = []
    hle = read_dt_executor()
    hle_h = (ROOT / "runtime/hle/android/direct_touch/hle_direct_touch.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    controls = (ROOT / "runtime/platform/android/controls/controls.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    controls_h = (ROOT / "runtime/platform/android/controls/controls.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    host = (ROOT / "apps/android_gameactivity/src/main/cpp/host_shell.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")

    snapshot = hle.split("void dt_snapshot_all(", 1)
    snapshot_body = snapshot[1].split("\n}\n", 1)[0] if len(snapshot) == 2 else ""
    if "dt_hero_snapshot(" not in snapshot_body:
        errors.append("snapshot_all does not publish the hero-bar rect")
    if "int wc3_hle_direct_touch_hero_rect(" not in hle:
        errors.append("hero rect read function missing")
    if "int wc3_hle_direct_touch_hero_rect(" not in hle_h:
        errors.append("hero rect declaration missing")
    if "dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);" not in hle:
        errors.append("hero snapshot is not cleared")

    # The hero bar is a HUD frame in the fixed 0.8x0.6 DDC space: its slot
    # rect must use the same console scale as the portrait/minimap/beacon.
    hero_at = hle.split("static uint32_t dt_hero_unit_at(", 1)
    if len(hero_at) != 2:
        errors.append("hero hit-test missing")
    else:
        block = hero_at[1].split("\n}\n", 1)[0]
        if "dt_console_rect_read(" not in block:
            errors.append("hero hit-test does not apply the DDC scale")
        if "dt_frame_rect_read(" in block:
            errors.append("hero hit-test bypasses the DDC scale")
        if "DT_HERO_SLOT_VISIBLE" not in block:
            errors.append("hero hit-test ignores the slot visibility flag")

    pointer = hle.split("int dt_hero_pointer(", 1)
    if len(pointer) != 2:
        errors.append("hero pointer handler missing")
    else:
        block = pointer[1].split("\n}\n", 1)[0]
        if "WC3_DIRECT_TOUCH_ROUTE_NATIVE" not in block:
            errors.append("hero pointer does not require the NATIVE route")
        if "dt_grid_target_mode(" not in block:
            errors.append("hero pointer does not gate on a live target mode")
        if "dt_grid_target(" not in block:
            errors.append("hero pointer bypasses the 0x50065 target path")

    route = controls.split("static Wc3DirectTouchRoute direct_touch_route_for(", 1)
    if len(route) != 2:
        errors.append("controls route resolver missing")
    else:
        block = route[1]
        gate = block.find("direct_touch_hero_contains(x, y)")
        field = block.find(
            "if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&\n"
            "        direct_touch_field_contains(x, y))")
        if gate < 0:
            errors.append("controls route misses the hero gate")
        elif field < 0 or gate > field:
            errors.append("hero gate is not checked before the field")
    if "void controls_set_direct_touch_hero_gate(" not in controls:
        errors.append("hero gate setter missing")
    if "Wc3DirectTouchHeroRectGate" not in controls_h:
        errors.append("hero gate type missing")
    if "controls_set_direct_touch_hero_gate(" not in host:
        errors.append("host does not wire the hero gate")

    for policy in ("DT_RESET_FULL", "DT_RESET_PAUSE", "DT_RESET_STALE"):
        chunk = hle.split(f"case {policy}:", 1)
        if len(chunk) != 2 or "dt_hero_reset();" not in chunk[1].split(
                "break;", 1)[0]:
            errors.append(f"hero gesture is not reset in {policy}")

    if errors:
        for line in errors:
            print(f"hero-target: {line}", file=sys.stderr)
        return 1
    print("hero-target: NATIVE gate, DDC-scaled slots, 0x50065 target")
    return 0


def test_group_chord() -> int:
    """T0: a group-button swipe is add-to-group, never store."""
    errors: list[str] = []
    controls = (ROOT / "runtime/platform/android/controls/controls.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    vendor_lp = (ROOT / "third_party/winlator-input/core/long_press.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    profile = (ROOT / "apps/android_gameactivity/app/src/main/assets/Warcraft 3.icp").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")

    # The adapter must let Shift beat Ctrl when a gesture batch resolves
    # both modifiers; a later Ctrl must not downgrade add to store.
    chunk = controls.split("int chord_action = 0;", 1)
    if len(chunk) != 2:
        errors.append("group chord action resolution missing")
    else:
        block = chunk[1].split("if (has_digit) chord_action = digit_action;", 1)[0]
        if "if (action == 2) digit_action = 2;" not in block:
            errors.append("gesture Shift does not outrank long-press Ctrl")
        if "digit_action != 2" not in block:
            errors.append("Ctrl may downgrade an add-to-group chord")

    if "TOUCH_BIT_LONG_PRESS_DEFERRED" not in vendor_lp:
        errors.append("long press is not deferred for gesture buttons")

    selection = (ROOT / "runtime/features/selection.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    if "#define SEL_STRUCT_CAP 40u" not in selection:
        errors.append("selection profile no longer has a 40-unit structural cap")

    hle = read_dt_executor()
    if "#define DT_GROUP_SET_MAX     40u" not in hle:
        errors.append("group merge still uses the original 12-unit cap")
    merge = hle.split("static void dt_group_merge_set(", 1)
    if len(merge) != 2:
        errors.append("group merge helper missing")
    else:
        block = merge[1].split("\n}\n", 1)[0]
        if "live_count >= DT_GROUP_SET_MAX" not in block:
            errors.append("group merge does not clamp to the structural cap")
        if "live_array = wc3_rd32g(dst + DT_GROUP_SET_ARRAY)" not in block:
            errors.append("group merge reuses a stale vector pointer after grow")
        if "wc3_rd32g(live_array + j * 4u)" not in block:
            errors.append("group merge duplicate check reads the stale array")
        if "src_count && (!src_array" not in block:
            errors.append("group merge rejects an empty selection set")
        if "dst_count && (!dst_array" not in block:
            errors.append("group merge rejects an empty group set")
        if "live_count && (!live_array" not in block:
            errors.append("group merge cannot append to an empty group set")
        if "group-add-bad-count" not in block:
            errors.append("group merge failure is not traced")

    signal = hle.split("} else if (action == 2u)", 1)
    if len(signal) != 2:
        errors.append("Shift group path missing")
    else:
        block = signal[1].split("\n    }\n    dt_scratch_free(set);", 1)[0]
        if "DT_FN_EXPORT_GROUP, 2, group_args" not in block:
            errors.append("Shift does not start the union with the group")
        if "dt_group_merge_set(c, set, selection_set)" not in block:
            errors.append("Shift does not merge the selection into the group")
        if block.find("DT_FN_EXPORT_GROUP") > block.find("DT_FN_EXPORT_SELECT"):
            errors.append("Shift exports the selection before the group")

    for group in range(1, 9):
        if f'"KEY_{group}","MOD_CTRL"' not in profile:
            errors.append(f"group {group} has no Ctrl store long press")
        if f'"KEY_{group}","MOD_SHIFT"' not in profile:
            errors.append(f"group {group} has no Shift add gesture")

    if errors:
        for line in errors:
            print(f"group-chord: {line}", file=sys.stderr)
        return 1
    print("group-chord: swipe adds, long press stores")
    return 0


def test_a64_emit_cache() -> int:
    """E1: the emission cache stores, restores, self-heals and fails closed."""
    cc = gcc()
    if not cc:
        print("a64_emit_cache: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "a64_emit_cache_test.exe"
    local = ROOT / "tools" / "lift" / "csrc_local"
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra",
              "-I" + str(local),
              str(ROOT / "tools" / "x86aot_s1" / "a64_emit_cache.c"),
              str(local / "sha256.c"), "-o", str(exe)])
    if rc != 0:
        return rc

    work = BUILD / "a64_emit_cache_case"
    if work.exists():
        shutil.rmtree(work)
    (work / "out").mkdir(parents=True)
    cache = work / "cache"
    corpus = work / "input.txt"
    corpus.write_text("corpus\n", encoding="ascii")
    runs = work / "runs.txt"
    body = "L_00401000:\n    ret\n"
    fake = work / "fake_emit.py"
    fake.write_text(
        "import pathlib\n"
        "import sys\n"
        f"pathlib.Path({str(runs)!r}).open('a').write('run\\n')\n"
        "for arg in sys.argv[1:]:\n"
        f"    pathlib.Path(arg).write_text({body!r})\n",
        encoding="ascii")
    failing = work / "fake_fail.py"
    failing.write_text("raise SystemExit(3)\n", encoding="ascii")
    silent = work / "fake_silent.py"
    silent.write_text("raise SystemExit(0)\n", encoding="ascii")

    out_s = work / "out" / "case.s"
    out_extra = work / "out" / "case.entry"

    def emit(command_tail: list[str], out: Path, extra: Path) -> int:
        cmd = [str(exe), "emit", "--cache-dir", str(cache),
               "--out", str(out), "--extra", str(extra),
               "--input", str(corpus), "--"] + command_tail
        return run(cmd, cwd=work)

    def store_dirs() -> list[Path]:
        if not cache.exists():
            return []
        return sorted(path for path in cache.glob("*") if path.is_dir())

    def run_count() -> int:
        return runs.read_text(encoding="ascii").count("run") \
            if runs.exists() else 0

    rc = emit([sys.executable, str(fake), str(out_s), str(out_extra)],
              out_s, out_extra)
    if rc != 0 or not out_s.is_file() \
            or out_s.read_text(encoding="ascii") != body:
        print("a64_emit_cache: the first emission did not store its outputs")
        return 1
    stores = store_dirs()
    if len(stores) != 1 or not (stores[0] / "COMPLETE").is_file():
        print("a64_emit_cache: a miss did not publish a complete store")
        return 1
    if run_count() != 1:
        print("a64_emit_cache: a miss did not run the command exactly once")
        return 1

    out_s.unlink()
    out_extra.unlink()
    rc = emit([sys.executable, str(fake), str(out_s), str(out_extra)],
              out_s, out_extra)
    if rc != 0 or not out_s.is_file() \
            or out_s.read_text(encoding="ascii") != body:
        print("a64_emit_cache: a hit did not restore the outputs")
        return 1
    if run_count() != 1:
        print("a64_emit_cache: a hit ran the emitter again")
        return 1

    (stores[0] / "out.0").write_text("corrupt\n", encoding="ascii")
    out_s.unlink()
    rc = emit([sys.executable, str(fake), str(out_s), str(out_extra)],
              out_s, out_extra)
    if rc != 0 or run_count() != 2:
        print("a64_emit_cache: a store that fails its own hash is not rebuilt")
        return 1
    if not (stores[0] / "COMPLETE").is_file():
        print("a64_emit_cache: the rebuilt store is incomplete")
        return 1

    bad_out = work / "out" / "bad.s"
    bad_extra = work / "out" / "bad.entry"
    rc = emit([sys.executable, str(failing)], bad_out, bad_extra)
    if rc == 0 or bad_out.exists():
        print("a64_emit_cache: a failing command published an output")
        return 1
    before = len(store_dirs())
    rc = emit([sys.executable, str(silent)], bad_out, bad_extra)
    if rc == 0 or bad_out.exists():
        print("a64_emit_cache: an empty run was accepted as a store")
        return 1
    if len(store_dirs()) != before or before != 1:
        print("a64_emit_cache: a failed run left a store or a temp directory")
        return 1

    print("a64_emit_cache: miss stores, hit restores, corrupt heals, "
          "failures stay unpublished")
    return 0


def test_a64_split_asm() -> int:
    """E2: the assembly split is byte preserving and verify catches damage."""
    cc = gcc()
    if not cc:
        print("a64_split_asm: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "a64_split_asm_test.exe"
    local = ROOT / "tools" / "lift" / "csrc_local"
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra",
              "-I" + str(local),
              "-I" + str(ROOT / "tools" / "x86aot_s1"),
              str(ROOT / "tools" / "x86aot_s1" / "a64_split_asm.c"),
              str(local / "sha256.c"), "-o", str(exe)])
    if rc != 0:
        return rc

    work = BUILD / "a64_split_asm_case"
    if work.exists():
        shutil.rmtree(work)
    (work / "out").mkdir(parents=True)
    header = ("// Generated by x86aot S1 textual backend\n"
              "    .text\n"
              "    .p2align 2\n")
    body = []
    for i in range(6):
        va = 0x401000 + i * 0x10
        body.append(f"    .global L_{va:08X}\n")
        body.append(f"    .type L_{va:08X}, %function\n")
        body.append(f"L_{va:08X}:\n")
        for k in range(12):
            body.append(f"    add w{k}, w{k}, #{k}\n")
        body.append(f"    .size L_{va:08X}, .-L_{va:08X}\n")
    source = work / "corpus.s"
    source.write_text(header + "".join(body), encoding="ascii")

    listing = work / "parts.txt"
    manifest = work / "split.json"
    rc = run([str(exe), "split", "--in", str(source),
              "--out-dir", str(work / "out"), "--base", "case",
              "--max-bytes", "500", "--manifest", str(manifest),
              "--list", str(listing)])
    if rc != 0:
        return rc
    parts = [line.strip() for line in
             listing.read_text(encoding="ascii").splitlines() if line.strip()]
    if len(parts) < 2:
        print(f"a64_split_asm: expected several parts, got {len(parts)}")
        return 1
    restored = []
    for part in parts:
        text = Path(part).read_text(encoding="ascii")
        if not text.startswith(header):
            print("a64_split_asm: a part does not repeat the file header")
            return 1
        restored.append(text[len(header):])
    if "".join(restored) != "".join(body):
        print("a64_split_asm: the parts do not reconstruct the input")
        return 1

    rc = run([str(exe), "verify", "--in", str(source), "--list", str(listing)])
    if rc != 0:
        print("a64_split_asm: verify rejected an intact split")
        return 1

    damaged = Path(parts[1])
    original = damaged.read_bytes()
    flipped = bytearray(original)
    flipped[len(header) + 4] ^= 0x01
    damaged.write_bytes(bytes(flipped))
    rc = run([str(exe), "verify", "--in", str(source), "--list", str(listing)])
    if rc == 0:
        print("a64_split_asm: verify accepted a damaged part")
        return 1
    damaged.write_bytes(original)
    rc = run([str(exe), "verify", "--in", str(source), "--list", str(listing)])
    if rc != 0:
        print("a64_split_asm: verify rejected the restored split")
        return 1

    print("a64_split_asm: parts repeat the header, reconstruct the input, "
          "and damage is detected")
    return 0


TESTS = {
    "native_press_barrier": test_native_press_barrier,
    "group_chord": test_group_chord,
    "inventory_gesture": test_inventory_gesture,
    "hero_target": test_hero_target,
    "cpu_helpers": test_cpu_helpers,
    "cpu_selftest": test_cpu_selftest,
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
    "hot_opt_general": test_hot_opt_general,
    "leaf_call_pass": test_leaf_call_pass,
    "sibling_merge_pass": test_sibling_merge_pass,
    "sibling_merge_stats": test_sibling_merge_stats,
    "sibling_merge_auto": test_sibling_merge_auto,
    "known_parallel": test_known_parallel,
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
    "lift_equivalence_checker": test_lift_equivalence_checker,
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
    "msvcr80_math": test_msvcr80_math,
    "msvcr80_file": test_msvcr80_file,
    "msvcr80_stdio": test_msvcr80_stdio,
    "msvcr80_convert": test_msvcr80_convert,
    "msvcr80_crt": test_msvcr80_crt,
    "msvcr80_secure": test_msvcr80_secure,
    "msvcr80_error": test_msvcr80_error,
    "msvcr80_sort": test_msvcr80_sort,
    "msvcr80_time": test_msvcr80_time,
    "msvcr80_string": test_msvcr80_string,
    "msvcr80_rand": test_msvcr80_rand,
    "hle_bridge": test_hle_bridge,
    "a64_bridge": test_a64_bridge,
    "a64_host_entry": test_a64_host_entry,
    "x86aot_slot_consistency": test_x86aot_slot_consistency,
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
    "no_softfloat": test_no_softfloat,
    "splitcorpus_packing": test_splitcorpus_packing,
    "splitcorpus_order": test_splitcorpus_order,
    "splitcorpus_source_order": test_splitcorpus_source_order,
    "a64_emit_cache": test_a64_emit_cache,
    "a64_split_asm": test_a64_split_asm,
    "dxvk3_gate": test_dxvk3_gate,
    "dxvk_probe_cache": test_dxvk_probe_cache,
    "vulkan_driver_package": test_vulkan_driver_package,
    "kernel32_file": test_kernel32_file,
    "atomic_lift": test_atomic_lift,
    "a64_slice_table": test_a64_slice_table,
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
    "pe_dynamic": test_pe_dynamic,
    "guest_image": test_guest_image,
    "dxvk_movemask": test_dxvk_movemask,
    "window_settle": test_window_settle,
    "dsound_hle": test_dsound_hle,
    "winmm_guard_timer": test_winmm_guard_timer,
    "ws2_32_hle": test_ws2_32_hle,
    "release_hygiene": test_release_hygiene,
    "null_gfx": test_null_gfx,
    "difftest": test_difftest,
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

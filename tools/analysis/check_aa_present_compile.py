#!/usr/bin/env python3
"""T0: the layer-AA present side compiles for the product target.

`runtime/gfx/android/present_aa.cpp` and `present_pass.cpp` include Vulkan and
android/log.h, and `runtime/hle/d3d9/layer_aa.cpp` includes the DXVK shim and
the D3D9 headers.  Nothing else in T0 touches them: they are not covered by the
textual gates (`aa_keys`, `aa_strings`, `aa_methods`, `aa_ubo`, `aa_blobs`
read the sources, they do not compile them) and the product build only runs on
an explicit user command.  That left a whole class of mistake - a typo, a
missing declaration, a member that does not exist - invisible until the next
full build, which is exactly where it costs the most time.

The Android NDK ships the real target headers (`vulkan/vulkan.h`,
`android/log.h`) and the real target compiler, so the check is exact rather than
an approximation: every translation unit is compiled with
`--target=aarch64-linux-android26` against the NDK sysroot, at both
WC3_DEBUG=0 and WC3_DEBUG=1, because the release build has to drop every
debug-only branch on its own.

`-fsyntax-only` produces no object file, so there is nothing for ccache to
store and BP-12 (every compile goes through the launcher) does not apply; the
canonical build path is untouched.  When the NDK is absent the check reports
`unavailable` (V1.2) instead of pretending to pass.

Usage:
    python3 tools/analysis/check_aa_present_compile.py [--self-test]
"""

import argparse
import os
import pathlib
import platform
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]

def host_order():
    """Prebuilt tags for this host, the native one first.

    Running an x86_64 clang on an aarch64 host (or the other way round) works
    only under emulation; `linux-aarch64` is both faster and closer to what the
    product's build uses there.
    """
    machine = platform.machine().lower()
    tags = ["linux-x86_64", "linux-aarch64", "darwin-x86_64",
            "darwin-aarch64", "windows-x86_64"]
    native = []
    if machine in ("aarch64", "arm64"):
        native = ["linux-aarch64", "darwin-aarch64"]
    elif machine in ("x86_64", "amd64"):
        native = ["linux-x86_64", "darwin-x86_64", "windows-x86_64"]
    return tuple(native + [t for t in tags if t not in native])

# Each entry: source, extra flags.  The flags mirror the product's own include
# lists (cmake/Wc3LegacyBoot.cmake, targets wc3_dxvk_entry and wc3_hle_d3d9).
PRESENT_FLAGS = [
    "-I", str(ROOT / "runtime" / "gfx" / "android"),
    "-I", str(ROOT / "runtime" / "diag"),
    "-I", str(ROOT / "runtime" / "platform"),
    "-I", str(ROOT / "runtime" / "platform" / "android"),
]
HLE_FLAGS = [
    "-D_WIN32_WINNT=0xa00",
    "-I", str(ROOT / "runtime" / "hle" / "d3d9"),
    "-I", str(ROOT / "runtime" / "hle" / "android"),
    "-I", str(ROOT / "runtime" / "diag"),
    "-I", str(ROOT / "runtime" / "cpu"),
    "-I", str(ROOT / "runtime" / "guest"),
    "-I", str(ROOT / "runtime" / "platform"),
    "-I", str(ROOT / "third_party" / "dxvk" / "shim"),
    "-I", str(ROOT / "third_party" / "dxvk" / "3.1.1" / "include" / "native"
           / "directx"),
]

TARGETS = [
    ("present_aa", "runtime/gfx/android/present_aa.cpp", PRESENT_FLAGS),
    # The present pass is the only unit that may see the Android surface
    # declarations; the product sets the define per source file.
    ("present_pass", "runtime/gfx/android/present_pass.cpp",
     PRESENT_FLAGS + ["-DVK_USE_PLATFORM_ANDROID_KHR=1"]),
    ("layer_aa", "runtime/hle/d3d9/layer_aa.cpp", HLE_FLAGS),
]


def find_ndk():
    env = os.environ
    roots = [env.get("ANDROID_NDK_HOME"), env.get("ANDROID_NDK_ROOT"),
             env.get("WC3_NDK")]
    home = pathlib.Path.home()
    roots.append(str(home / "tools" / "android-ndk-r29"))
    for root in roots:
        if not root:
            continue
        path = pathlib.Path(root)
        if (path / "toolchains" / "llvm" / "prebuilt").is_dir():
            for tag in host_order():
                base = path / "toolchains" / "llvm" / "prebuilt" / tag
                for exe in ("clang++", "clang++.exe"):
                    cxx = base / "bin" / exe
                    if cxx.is_file():
                        return cxx, base / "sysroot"
    for tag in HOME_NDK_GLOBS():
        for exe in ("clang++", "clang++.exe"):
            cxx = pathlib.Path(tag) / "bin" / exe
            if cxx.is_file():
                return cxx, pathlib.Path(tag) / "sysroot"
    return None, None


def HOME_NDK_GLOBS():
    """NDK installs that were unpacked under ~/android-ndk-*."""
    out = []
    home = pathlib.Path.home()
    for parent in (home, home / "tools"):
        if not parent.is_dir():
            continue
        try:
            for child in sorted(parent.iterdir()):
                base = child / "toolchains" / "llvm" / "prebuilt"
                if base.is_dir():
                    for tag in host_order():
                        out.append(str(base / tag))
        except OSError:
            continue
    return out


def compile_one(cxx, sysroot, source, flags, debug):
    cmd = [str(cxx), "--target=aarch64-linux-android26",
           "--sysroot", str(sysroot), "-std=c++17", "-fsyntax-only",
           "-Wall", "-Wextra",
           f"-DWC3_DEBUG={debug}", f"-DWC3_DEBUG_GRAPHICS={debug}",
           *flags, str(ROOT / source)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    return proc.returncode, (proc.stderr or "").strip()


def self_test(cxx, sysroot, tmp):
    """The invocation has to fail on a broken unit, or 'ok' means nothing."""
    bad = 0
    ok_src = pathlib.Path(tmp) / "ok.cpp"
    ok_src.write_text("int f() { return 0; }\n")
    rc, err = compile_one(cxx, sysroot, str(ok_src), [], 0)
    good = rc == 0
    print("  %s valid unit                       rc=%d"
          % ("ok  " if good else "FAIL", rc))
    if not good:
        bad += 1
        print("     " + err.replace("\n", "\n     ")[:600])

    bad_src = pathlib.Path(tmp) / "bad.cpp"
    bad_src.write_text("int f() { return undefined_symbol_here; }\n")
    rc, err = compile_one(cxx, sysroot, str(bad_src), [], 0)
    good = rc != 0 and "undefined_symbol_here" in err
    print("  %s broken unit is rejected          rc=%d"
          % ("ok  " if good else "FAIL", rc))
    if not good:
        bad += 1
        print("     " + err.replace("\n", "\n     ")[:600])
    return bad


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true",
                    help="check that this checker fails on a broken unit")
    a = ap.parse_args(argv)

    cxx, sysroot = find_ndk()
    if cxx is None:
        print("layer AA present compile: unavailable (Android NDK not found)")
        return 2

    bad = 0
    if a.self_test:
        print("layer AA present compile self-test (%s)" % cxx)
        with tempfile.TemporaryDirectory() as tmp:
            bad += self_test(cxx, sysroot, tmp)

    for name, source, flags in TARGETS:
        for debug in (0, 1):
            rc, err = compile_one(cxx, sysroot, source, flags, debug)
            label = "%s debug=%d" % (name, debug)
            if rc == 0:
                print("  ok   %-24s %s" % (label, source))
            else:
                bad += 1
                print("  FAIL %-24s %s" % (label, source))
                print("     " + err.replace("\n", "\n     ")[:2000])
    print("layer AA present compile: %s (%d unit(s) x 2 variants)"
          % ("FAILED" if bad else "ok", len(TARGETS)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

from __future__ import annotations

# Dispatcher host gates moved out of run_tests.py to keep R4 headroom.
# run_tests.py execs this file into its own namespace, so ROOT, BUILD,
# run(), run_host_tool() and gcc() are the same helpers as before.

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


def test_boot_dispatch_runtime() -> int:
    """W3: exercise the product dispatcher, not the legacy host generator.

    The two fixture VAs collide in the generated open-addressing map, so this
    covers the first probe and the collision walk.  The stub calls keep the
    release build linkable without the HLE install tree; --gc-sections drops
    wc3_dispatch_init() and its install references because main never calls it.
    """
    cc = gcc()
    if not cc:
        print("boot dispatch runtime: unavailable (no host C compiler)")
        return 2

    work = BUILD / "boot_dispatch_runtime"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    funcs = work / "funcs.h"
    funcs.write_text(
        "#define LIFTED_FUNCS(X) X(00400010) X(00459105)\n",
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
    exe = work / "boot_dispatch_runtime.exe"
    rc = run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
              "-DWC3_DEBUG=0", "-ffunction-sections", "-fdata-sections",
              "-I" + str(work), *include,
              str(ROOT / "runtime" / "boot" / "dispatch_boot.c"),
              str(ROOT / "tests" / "boot_dispatch_runtime_test.c"),
              "-Wl,--gc-sections", "-o", str(exe)])
    if rc != 0:
        return rc
    return run([str(exe)])

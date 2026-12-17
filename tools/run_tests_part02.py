from __future__ import annotations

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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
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
        "-I" + str(ROOT / "runtime" / "diag"),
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
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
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
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "msvcr80" / "sort"),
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


def test_msvcr80_qsort_oracle() -> int:
    """T0: execute the installed MSVCR80 qsort as a tie-order oracle."""
    dll = Path(os.environ.get(
        "WC3_MSVCR80", str(ROOT.parent / "Warcraft III" / "msvcr80.dll")))
    if not dll.is_file():
        print("msvcr80 qsort oracle: unavailable (no msvcr80.dll)")
        return 2
    return run([sys.executable,
                str(ROOT / "tools" / "msvcr80_qsort_oracle.py"),
                "--dll", str(dll), "--self-test"])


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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "diag"),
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


def test_guest_heap() -> int:
    """T0: HLE guest heap - invariants, O(1) steps, first-fit parity."""
    cc = gcc()
    if not cc:
        print("guest heap: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-pthread",
        *include,
        str(ROOT / "runtime" / "hle" / "android" / "guest_heap.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
        str(ROOT / "tests" / "guest_heap_test.c"),
    ]
    for name, flags in (
        ("guest_heap_test_debug.exe",
         ["-DWC3_DEBUG=1", "-DWC3_DEBUG_MEMORY=1"]),
        ("guest_heap_test_release.exe", ["-DWC3_DEBUG=0"]),
    ):
        exe = BUILD / name
        rc = run([*common, *flags, "-o", str(exe)])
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
        "-I" + str(ROOT / "runtime" / "diag"),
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
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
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
    """T0: JSON hooks match game.dll and both lifters emit them.

    The hook table pins VAs inside game.dll, so the gate needs the fixture.
    `tests/state_hooks_test.py` reads WC3_GAME_DIR; resolve it with the same
    rule as the layout gate instead of reporting unavailable on a checkout
    whose corpus sits next to the tree.
    """
    src = game_dir()
    cmd = [sys.executable, str(ROOT / "tests" / "state_hooks_test.py")]
    if not src or os.environ.get("WC3_GAME_DIR"):
        return run(cmd)
    # Scope the override to this gate so no later test inherits it.
    os.environ["WC3_GAME_DIR"] = src
    try:
        return run(cmd)
    finally:
        del os.environ["WC3_GAME_DIR"]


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
        "-I" + str(ROOT / "runtime" / "diag"),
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
    scenario_h = ROOT / "tests" / "direct_touch_test_scenarios.h"
    if scenario_h.is_file():
        test_src += "\n" + scenario_h.read_text(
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


def test_direct_touch_field() -> int:
    """T0: field-selection reset aborts an armed press without a lone UP.

    The unit is compiled alone with recording stubs for the native gateway.
    It pins the reset/cancel ordering that keeps a latched pending LEFT DOWN
    from being posted after a synthetic LEFT UP: reset cancels an unpublished
    press with no UP, releases a published one, and FIELD_SELECT_END with
    time_ms 0 aborts instead of replaying a click.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_field: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    test_src = (ROOT / "tests" / "direct_touch_field_test.c").read_text(
        encoding="utf-8", errors="replace")
    for token in ("test_reset_cancels_unpublished_press(",
                  "test_reset_releases_published_press(",
                  "test_reset_end_aborts_without_click(",
                  "test_normal_end_still_releases(",
                  "test_end_during_up_pending_does_not_leak(",
                  "test_second_pointer_begin_ignored_while_select_active(",
                  "dt_field_reset(", "dt_field_select_end(",
                  "WC3_DIRECT_TOUCH_FIELD_SELECT_END"):
        if token not in test_src:
            print(f"direct_touch_field: test lost {token}", file=sys.stderr)
            return 1
    sources = [
        str(ROOT / "runtime" / "hle" / "android" / "direct_touch"
            / "hle_direct_touch_field.c"),
        str(ROOT / "tests" / "direct_touch_field_test.c"),
    ]
    exe = BUILD / "direct_touch_field_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-variable",
        "-Wno-unused-parameter",
        "-Wno-unused-function",
        "-ffunction-sections",
        "-fdata-sections",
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
        "-Wl,--gc-sections",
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
    scenario_h = ROOT / "tests" / "direct_touch_lifted_scenarios.h"
    if scenario_h.is_file():
        test_src += "\n" + scenario_h.read_text(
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
    scenario_h = ROOT / "tests" / "direct_touch_production_scenarios.h"
    if scenario_h.is_file():
        test_src += "\n" + scenario_h.read_text(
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


def test_ole32_hle() -> int:
    """T0: DirectShow facade behind the cinematics (COM rows + notify)."""
    cc = gcc()
    if not cc:
        print("ole32 hle: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "hle"),
        "-I" + str(ROOT / "runtime" / "hle" / "win32" / "ole32"),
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
        str(ROOT / "runtime" / "hle" / "win32" / "ole32" / "ole32_hle.c"),
        str(ROOT / "tests" / "ole32_hle_test.c"),
    ]
    for name, debug in (("ole32_hle_test_debug.exe", 1),
                        ("ole32_hle_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_HLE={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_hle_cursor127() -> int:
    """T0: the cursor suppression state machine (name lookup -> submission)."""
    cc = gcc()
    if not cc:
        print("hle_cursor127: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        str(ROOT / "runtime" / "hle" / "android" / "hle_cursor127.c"),
        str(ROOT / "tests" / "hle_cursor127_test.c"),
    ]
    # The launch setting is latched once per process, so each configuration
    # runs the binary in several env modes instead of trying to reset it.
    for name, debug, graphics in (
            ("hle_cursor127_test_release.exe", 0, 0),
            ("hle_cursor127_test_debug.exe", 1, 1)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_GRAPHICS={graphics}", "-o", str(exe)])
        if rc != 0:
            return rc
        for mode in ("hide", "visible", "zero", "malformed"):
            rc = run([str(exe), mode])
            if rc != 0:
                return rc
    return 0


def test_hle_widescreen127() -> int:
    """T0: the 1.27 widescreen factor, its guards and its apply order."""
    cc = gcc()
    if not cc:
        print("hle_widescreen127: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
    ]
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        *include,
        # The file selects its host display query with __ANDROID__.  The test
        # stubs that query, so force the branch instead of depending on the
        # build host's target: on Android the predefined value is identical.
        "-D__ANDROID__=1",
        str(ROOT / "runtime" / "hle" / "android" / "hle_widescreen127.c"),
        str(ROOT / "tests" / "hle_widescreen127_test.c"),
    ]
    for name, debug, resolution in (
            ("hle_widescreen127_test_release.exe", 0, 0),
            ("hle_widescreen127_test_debug.exe", 1, 1)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  f"-DWC3_DEBUG_RESOLUTION={resolution}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_bolt_release_contract() -> int:
    """T0: the BOLT build policy, evaluated on the scripts' own guard text.

    AGENTS forbids a release without BOLT.  BOLT lives only in the POSIX
    pipeline: on Windows/MSYS2 both entry points delegate to build_*.ps1, which
    has no BOLT step, so the delegation must refuse the shipped release and an
    explicit --bolt-profile request.  The PGO training pass and perf never run
    BOLT by contract and stay allowed.  A --no-bolt release is an A/B image:
    both scripts must name its native directory and APK release-nobolt, since
    build_apk.sh reads the library from the directory build_app.sh wrote.  The
    real guard text is run through bash, so a weakened condition fails here
    instead of shipping a silent non-BOLT image.
    """
    bash = shutil.which("bash")
    if not bash:
        print("bolt release contract: unavailable (no bash)")
        return 0
    apk_path = ROOT / "tools" / "android" / "build_apk.sh"
    app_path = ROOT / "tools" / "android" / "build_app.sh"
    apk = apk_path.read_text(encoding="utf-8")
    app = app_path.read_text(encoding="utf-8")
    failures = []

    if re.search(r'^\s*--skip-native\)', apk, re.M):
        failures.append("build_apk.sh parses --skip-native")

    profile = "tools/android/bolt/wc3-1.27b-taskclock.profile"
    for name, text in ((apk_path.name, apk), (app_path.name, app)):
        if profile not in text:
            failures.append(f"{name}: release does not default to {profile}")

    guard = re.compile(r'^    if (\{ \[ "\$variant" = [^\]]+ \].*?)\s*; then$',
                       re.S | re.M)
    match_apk = guard.search(apk)
    match_app = guard.search(app)
    condition = None
    if not match_apk or not match_app:
        failures.append("Windows BOLT guard not found")
    else:
        condition = " ".join(match_apk.group(1).split())
        if condition != " ".join(match_app.group(1).split()):
            failures.append("Windows BOLT guards diverged between entry points")
    if failures:
        for message in failures:
            print(f"bolt release contract: FAILED {message}")
        return 1

    probe = ("set -u\n"
             "variant=$1; is_profile=$2; bolt_profile=$3\n"
             f"if {condition}; then echo 1; else echo 0; fi\n")
    cases = (
        # variant, is_profile, bolt_profile, must refuse the build
        ("release", "0", "", 1),
        ("release", "0", "profile", 1),
        ("release", "1", "", 0),
        ("perf", "0", "", 0),
        ("debug", "0", "", 0),
        ("debug", "0", "profile", 1),
    )
    for variant, is_profile, bolt_profile, want in cases:
        result = subprocess.run([bash, "-c", probe, "probe",
                                 variant, is_profile, bolt_profile],
                                capture_output=True, text=True)
        if result.returncode != 0:
            failures.append(f"{variant}/profile={is_profile}: probe failed: "
                            f"{result.stderr.strip()}")
            continue
        got = result.stdout.strip()
        if got != str(want):
            failures.append(f"{variant}/profile={is_profile}/"
                            f"bolt={bool(bolt_profile)}: refuse={got}, "
                            f"want {want}")

    rename = re.compile(r'^if \[ "\$variant" = release \] && '
                        r'\[ "\$is_profile" = 0 \] && '
                        r'\[ "\$no_bolt" = 1 \]; then$.*?^fi$', re.S | re.M)
    for name, text in ((apk_path.name, apk), (app_path.name, app)):
        match = rename.search(text)
        if not match:
            failures.append(f"{name} lost the --no-bolt artifact rename")
            continue
        block = match.group(0)
        for no_bolt, want in (("1", "release-nobolt"), ("0", "release")):
            script = ("set -u\n"
                      f"variant=release; is_profile=0; no_bolt={no_bolt}; "
                      "artifact_variant=release\n"
                      f"{block}\n"
                      'echo "$artifact_variant"\n')
            result = subprocess.run([bash, "-c", script],
                                    capture_output=True, text=True)
            got = (result.stdout.strip().splitlines()[-1]
                   if result.returncode == 0 else "")
            if got != want:
                failures.append(f"{name} --no-bolt={no_bolt}: artifact "
                                f"{got!r}, want {want!r}")

    if failures:
        for message in failures:
            print(f"bolt release contract: FAILED {message}")
        return 1
    print("bolt release contract: guard, artifact names and truth table ok")
    return 0

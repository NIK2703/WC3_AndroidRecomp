from __future__ import annotations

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
    return run_host_tool("patch_pipeline", ["self-test"])


def test_lift_cond_fold() -> int:
    """A.29 source check: fused branch conditions fold only exact constants."""
    return run_host_tool("lift32", ["--self-test-cond"])


def test_lift_flag_plan() -> int:
    """Exact external-tail edges do not force flag materialisation."""
    return run_host_tool("lift32", ["--self-test-flags"])


def test_lift_x87_summary() -> int:
    """D1 source check: only proven x87/MMX-free callees skip the flush."""
    return run_host_tool("lift32", ["--self-test-x87"])


def test_aa_halo() -> int:
    """P8 gate self-test: the halo comparison must fail on a leak."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "aa_halo_check.py"),
                "--self-test"])


def test_aa_ubo() -> int:
    """UBO slot/binding/offset and push-constant size vs the shaders."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_aa_ubo.py")])


def test_aa_blobs() -> int:
    """Header SPIR-V blobs vs the .spv next to each shader (and a recompile)."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_aa_blobs.py")])


def test_aa_methods() -> int:
    """Key -> method/arity contract against runtime/hle/android/d3d9_tables.h."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_layer_aa_methods.py")])


def test_aa_keys() -> int:
    """Layer-AA fast path and handler must list the same device keys."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_layer_aa_keys.py")])


def test_aa_mask() -> int:
    """Shader-side layer mask: kernel taps, threshold, early-out, 3 weights."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_aa_mask.py")])


def test_aa_state() -> int:
    """Shadow, restore, GetRenderState and defaults cover the same state set."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_aa_state.py")])


def test_aa_maskflow() -> int:
    """The alpha mask never outlives the image it was written into."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_aa_maskflow.py")])


def test_aa_modes() -> int:
    """One AA mode string from the Kotlin list to the shaders and back."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_aa_modes.py")])


def test_aa_present_compile() -> int:
    """Target-exact syntax check of the layer-AA present side (NDK clang)."""
    rc = run([sys.executable,
              str(ROOT / "tools" / "analysis" / "check_aa_present_compile.py")])
    # 2 = NDK not installed on this host; the file compiles or it does not, and
    # the gate reports `unavailable` rather than a pass (V1.2).
    return rc


def test_aa_protocol() -> int:
    """Execute the layer mask protocol on a fake D3D9 device (T0).

    The 18 scenarios pin the mask state machine in the product build
    (WC3_DEBUG=0).  One process per scenario: the mode and the `lost` latch
    are per loaded module.
    """
    cx = cxx()
    if not cx:
        print("layer AA protocol: unavailable (no host C++ compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "hle" / "d3d9"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "third_party" / "dxvk" / "shim"),
        "-I" + str(ROOT / "third_party" / "dxvk" / "3.1.1" / "include"
                   / "native" / "directx"),
    ]
    base = [cx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
            # The stubs below d3d9.h intentionally ignore their arguments.
            "-Wno-unused-parameter", "-DNDEBUG", "-D_WIN32_WINNT=0xa00",
            *include,
            str(ROOT / "tests" / "layer_aa_protocol_test.cpp"),
            str(ROOT / "runtime" / "hle" / "d3d9" / "layer_aa.cpp")]
    # One process per scenario: the mode and the `lost` latch are per module.
    scenarios = ("layer", "reseed", "seed", "afterui", "mrt", "rt-resume",
                 "carrier", "drop", "surface",
                 "surface-first", "nosize", "phase", "off", "apply",
                 "swapchain", "front", "unfixable", "masklost")
    exe = BUILD / ("layer_aa_protocol" + (".exe" if os.name == "nt" else ""))
    rc = run(base + ["-o", str(exe)])
    if rc != 0:
        return rc
    for scenario in scenarios:
        rc = run([str(exe), scenario])
        if rc != 0:
            print(f"layer AA protocol: scenario '{scenario}' failed")
            return rc
    return 0



def test_thin_lock_switch() -> int:
    """T0: low_cached() honours the direct-upload switch after warm-up."""
    cx = cxx()
    if not cx:
        print("thin lock switch: unavailable (no host C++ compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "hle" / "d3d9"),
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(ROOT / "runtime" / "diag"),
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "third_party" / "dxvk" / "shim"),
        "-I" + str(ROOT / "third_party" / "dxvk" / "3.1.1" / "include"
                   / "native" / "directx"),
    ]
    gc = (["-Wl,-dead_strip"] if sys.platform == "darwin"
          else ["-ffunction-sections", "-fdata-sections",
                "-Wl,--gc-sections"])
    exe = BUILD / ("thin_lock_switch_test"
                   + (".exe" if os.name == "nt" else ""))
    rc = run([
        cx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-sign-compare", "-Wno-unused-function",
        "-DNDEBUG", "-DWC3_DEBUG=0", "-D_WIN32_WINNT=0xa00",
        *gc, *include,
        str(ROOT / "tests" / "thin_lock_switch_test.cpp"),
        "-o", str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_save_list_display_pass() -> int:
    """V10/T2-save: the save-list LiftPass is idempotent and emits its marker."""
    return run_host_tool("save_list_display", ["--self-test"])


def test_required_save_fixes() -> int:
    """V10/T2-save: both save fixes stay wired into every product build.

    This is a source contract, not a behavioral proof: T2 remains the
    behavioral gate.  It exists because the default legacy corpus bypassed the
    save-list LiftPass entirely and an ordinary rebuild shipped without it.

    The prebuilt legacy corpus is retired.  The relifted corpus applies the
    same pass at configure time, so requiring Wc3LegacyCorpusFixes.cmake in
    the boot file would demand the removed prebuilt object list.  Check the
    actual product wiring instead, and fail closed if the retired module is
    ever re-included (that would silently bring the prebuilt chunks back).
    """
    required = {
        ROOT / "cmake" / "Wc3ReliftedCorpus.cmake": [
            "WC3_SAVE_LIST_DISPLAY_EXE",
            "--expect-sites 2",
            "--marker",
            "save-list",
        ],
        ROOT / "cmake" / "Wc3LegacyCorpusFixes.cmake": [
            "--expect-sites",
            "13",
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
        text = (read_hle_android() if path == HLE_ANDROID_MAIN
                else path.read_text(encoding="utf-8", errors="replace"))
        for needle in needles:
            if needle not in text:
                print(f"required_save_fixes: {path.name} lacks {needle!r}")
                failed = True

    boot = ROOT / "cmake" / "Wc3LegacyBoot.cmake"
    if not boot.is_file():
        print(f"required_save_fixes: missing {boot}")
        failed = True
    else:
        text = boot.read_text(encoding="utf-8", errors="replace")
        if "set(WC3_CORPUS_OBJECTS)" not in text:
            print("required_save_fixes: boot does not retire the prebuilt "
                  "WC3_CORPUS_OBJECTS list")
            failed = True
        for retired in ("Wc3LegacyCorpusFixes.cmake", "game_extra_0012"):
            if retired in text:
                print(f"required_save_fixes: boot re-includes retired "
                      f"{retired!r}")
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
        # cpu.h -> guest_host.h inline helpers need the base definition.
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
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
    # The corpus level is passed through WC3_CORPUS_COMPILE_OPTIONS (O2 by
    # default, O3 only in the optimized release profile); the literal -O2 no
    # longer appears in this block.  Keep -g0 mandatory and let the build.ninja
    # check below verify the effective optimization order.
    if (("-O2" not in block and "WC3_CORPUS_COMPILE_OPTIONS" not in block)
            or "-g0" not in block):
        print("corpus_flag_policy: -O2/-g0 missing from corpus flags",
              file=sys.stderr)
        return 1
    if "-O2" in block and block.find("-O2") > block.find("-g0"):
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
    if not re.search(r"\}\s*else\s*\{\s*'armv8-a'\s*\}", build_app):
        problems.append("build_app.ps1 default Arch is not plain armv8-a")
    if "'armv8-a+simd'" in build_app:
        problems.append("build_app.ps1 still defaults to armv8-a+simd")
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
    """O-70/O-74: packed relocations, P0-1/AF-prune/P0-6 are defaults."""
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
    for name in ("WC3_DEVIRTUALIZE_P0_1", "WC3_AF_PRUNE",
                 "WC3_RETURN_ADDRESS_ELIDE_P0_6"):
        if f"set({name} ON)" not in cmake:
            problems.append(f"CMake does not force {name} unconditionally")
    # P0-2 was retired: the lifter now emits no flag stores that nothing
    # reads (flagless liveness in flag_live_written), so dead_flags measured
    # 0 changed functions on the 202 409-function corpus.  Re-adding the
    # stage would only lengthen configure.
    if "WC3_DEAD_FLAGS_P0_2" in cmake:
        problems.append("CMake re-adds retired WC3_DEAD_FLAGS_P0_2")
    if "WC3_DEAD_FLAGS_P0_2" in build_app:
        problems.append("build_app.ps1 exposes retired WC3_DEAD_FLAGS_P0_2")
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
    print("pass7_build_guards: packed relocations, P0-1/AF-prune/P0-6 "
          "are unconditional; P0-2 retired")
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
        str(ROOT / "runtime" / "guest" / "guest_modules.c"),
        str(ROOT / "runtime" / "guest" / "pe.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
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
        str(ROOT / "runtime" / "guest" / "guest_modules.c"),
        str(ROOT / "runtime" / "guest" / "pe.c"),
        str(ROOT / "runtime" / "guest" / "guest_memory.c"),
        str(ROOT / "runtime" / "cpu" / "guest_host.c"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "diag"),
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
        "-I" + str(ROOT / "runtime" / "platform"),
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


def test_frame_pacer() -> int:
    """T0: Present frame pacer core, parser, stall and sleep failures."""
    cx = cxx()
    cc = gcc()
    if not cx or not cc:
        print("frame pacer: unavailable (no host C/C++ compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    includes = [
        "-I" + str(ROOT / "runtime" / "hle" / "d3d9"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "runtime" / "platform" / "android" / "controls"),
    ]
    for name, debug in (("frame_pacer_test_debug.exe", 1),
                        ("frame_pacer_test_release.exe", 0)):
        exe = BUILD / name
        pacer_obj = BUILD / (name + ".pacer.o")
        platform_obj = BUILD / (name + ".platform.o")
        state_obj = BUILD / (name + ".state.o")
        test_obj = BUILD / (name + ".test.o")
        common = ["-O2", "-Wall", "-Wextra", "-Werror",
                  *includes, f"-DWC3_DEBUG={debug}"]
        rc = run([cx, "-std=c++17", *common, "-c",
                  str(ROOT / "runtime" / "hle" / "d3d9" / "frame_pacer.cpp"),
                  "-o", str(pacer_obj)])
        if rc != 0:
            return rc
        rc = run([cc, "-std=c11", *common, "-c",
                  str(ROOT / "runtime" / "platform" / "platform.c"),
                  "-o", str(platform_obj)])
        if rc != 0:
            return rc
        rc = run([cc, "-std=c11", *common, "-c",
                  str(ROOT / "runtime" / "ipc" / "game_state.c"),
                  "-o", str(state_obj)])
        if rc != 0:
            return rc
        rc = run([cc, "-std=c11", *common, "-c",
                  str(ROOT / "tests" / "frame_pacer_test.c"),
                  "-o", str(test_obj)])
        if rc != 0:
            return rc
        rc = run([cx, str(pacer_obj), str(platform_obj), str(state_obj),
                  str(test_obj), "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_frame_limit() -> int:
    """T0: frame-rate cap contract from settings/JNI to the Present pacer."""
    return run([sys.executable,
                str(ROOT / "tools" / "analysis" / "check_frame_limit.py")])


def test_selection_profile() -> int:
    """T0: adaptive dual-body state machine, net guards and save markers."""
    cc = gcc()
    if not cc:
        print("selection_profile: unavailable (no host C compiler)")
        return 2
    problems: list[str] = []
    hle = (ROOT / "runtime" / "hle" / "win32" / "ws2_32" /
           "ws2_32_hle.c").read_text(encoding="utf-8", errors="replace")
    core = (ROOT / "runtime" / "hle" / "win32" / "ws2_32" /
            "ws2_32_core.h").read_text(encoding="utf-8", errors="replace")
    n_hle = len(re.findall(
        r'if \(WC3_SEL_NET_REFUSE\(c,', hle))
    n_core = len(re.findall(
        r'if \(WC3_SEL_NET_REFUSE\(c,', core))
    if n_hle != 12 or n_core != 2:
        problems.append(
            f"network points: ws2_32_hle={n_hle} (want 12), "
            f"ws2_32_core={n_core} (want 2)")
    if "wc3_sel_profile_net_enter(c, call)" not in core:
        problems.append("ws2_32_core.h dual branch does not call the profile")
    if "#define WC3_SEL_NET_REFUSE(c, call) ((void)0, 0)" not in core:
        problems.append("ws2_32_core.h release path is not a no-op")
    if core.count("#if defined(WC3_SELECTION_DUAL) && WC3_SELECTION_DUAL") < 1:
        problems.append("ws2_32_core.h dual guard missing")
    host = (ROOT / "apps" / "android_gameactivity" / "src" / "main" /
            "cpp" / "host_shell.c").read_text(
                encoding="utf-8", errors="replace")
    if '#include "selection_profile.h"' not in host:
        problems.append("host_shell.c dual include missing")
    if host.count("wc3_sel_profile_boot_check();") < 1:
        problems.append("host_shell.c dual boot check missing")
    strict_boot = host.find("wc3_selection_boot_check();")
    strict_branch = host.find("#elif defined(WC3_SELECTION_PROFILE)")
    if host.count("wc3_selection_boot_check();") != 1 or \
            strict_branch < 0 or strict_boot < strict_branch:
        problems.append(
            "host_shell.c strict selection boot check must stay only in "
            "the non-dual WC3_SELECTION_PROFILE branch")
    contract = (ROOT / "apps" / "android_gameactivity" / "app" / "src" /
                "main" / "java" / "wc3" / "recomp" / "launch" /
                "LaunchContract.kt").read_text(
                    encoding="utf-8", errors="replace")
    if "KEY_SELECTION_CAP" not in contract or \
            "DEFAULT_SELECTION_CAP = 12" not in contract:
        problems.append("LaunchContract.kt selection cap setting missing")
    overlay = (ROOT / "apps" / "android_gameactivity" / "src" / "main" /
               "cpp" / "host_shell_overlay.h").read_text(
                   encoding="utf-8", errors="replace")
    if 'setenv("WC3_SELECTION_CAP"' not in overlay or \
            "jint selection_cap" not in overlay:
        problems.append(
            "host_shell_overlay.h does not publish WC3_SELECTION_CAP")
    profile_src = (ROOT / "runtime" / "features" /
                   "selection_profile.c").read_text(
                       encoding="utf-8", errors="replace")
    selection_src = (ROOT / "runtime" / "features" /
                     "selection.c").read_text(
                         encoding="utf-8", errors="replace")
    if "WC3_SELECTION_CAP" not in profile_src:
        problems.append("selection_profile.c boot check lost the env name")
    if "if (__builtin_expect(cap != 0u, 1))" not in selection_src:
        problems.append("selection.c cap accessor lost the latched fast path")
    if "if (cap >= 40u) {" not in selection_src or \
            "if (cap >= 40u && grid40" not in selection_src:
        problems.append("selection.c grid/panel cap caching regressed to "
                        "repeated wc3_sel_cap() calls")
    if "if (active == grid12)" not in selection_src or \
            "grid24 = cap >= 24u ? rd32(group + SEL_GROUP_GRID24) : 0u;" \
            not in selection_src or \
            "grid40 = cap >= 40u ? rd32(group + SEL_GROUP_GRID40) : 0u;" \
            not in selection_src:
        problems.append("selection.c panel grid reads regressed to eager "
                        "grid24/grid40 loads")
    if "if (total > SEL_GRID12_ROWS * SEL_GRID12_COLS || old != grid12) {" \
            not in selection_src:
        problems.append("selection.c panel_select regressed to eager "
                        "grid24/grid40 reads")
    if "col = index - row * cols;" not in selection_src:
        problems.append("selection.c panel_fill regressed to a second "
                        "division for the column")
    if selection_src.count("sel_group_ensure(c, group);") < 4 or \
            "static void sel_group_ensure(CPU *c, uint32_t group)" \
            not in selection_src:
        problems.append("selection.c lost lazy group init for groups "
                        "constructed before the SEL commit")
    if "memset(guest_host_ptr(pair_base), 0, SEL_STRUCT_CAP * 8u);" \
            not in selection_src:
        problems.append("selection.c workspace_init regressed to per-dword "
                        "zero stores")
    if "_Atomic uint32_t g_sel_cap;" not in selection_src:
        problems.append("selection.c cap latch lost its atomic type")
    if "if ((state & WC3_SD_READY_BIT) == 0u)" not in profile_src:
        problems.append("selection_profile.c slots_success regressed to an "
                        "unconditional fetch_or")
    if "if (atomic_load_explicit(&g_replay_seen, memory_order_relaxed) == 0u)" \
            not in profile_src:
        problems.append("selection_profile.c mark_replay regressed to an "
                        "unconditional release store")
    profile_lift = (ROOT / "tools" / "lift" / "csrc_local" /
                    "selection_profile.c").read_text(
                        encoding="utf-8", errors="replace")
    if "0x00000100u" not in profile_lift or \
            "0x00000300u" in profile_lift:
        problems.append(
            "selection_profile lift pass must mark replay only on the "
            "0x100 flag, not the 0x200 save/load flag")
    if not re.search(r'K_MARK_REPLAY,\s*"6F2A0FD0"', profile_lift) or \
            re.search(r'K_MARK_REPLAY,\s*"6F2A0D70"', profile_lift):
        problems.append(
            "selection_profile lift pass must hook mark_replay only in "
            "L_6F2A0FD0, not the L_6F2A0D70 save/load branch")
    if not re.search(
            r'K_SAVE_READY,\s*"6F2A24C0",\s*"6F2A267B",\s*"6f29f370",\s*'
            r'"6F2A2676",\s*"6f29dfb0"', profile_lift):
        problems.append(
            "selection_profile lift pass must hook save_ready in "
            "L_6F2A24C0 after L_6F29DFB0 returns and before L_6F29F370")
    if "void wc3_sel_profile_save_ready(void)" not in profile_src:
        problems.append("selection_profile.c lost the save_ready hook")
    dual_src = (ROOT / "tools" / "lift" / "csrc_local" /
                "selection_dual.c").read_text(
                    encoding="utf-8", errors="replace")
    if '"6F2A24C0"' not in dual_src or '"6F2A0D70"' in dual_src:
        problems.append(
            "selection_dual.c must treat L_6F2A24C0 as the save-ready hook "
            "and must not reference L_6F2A0D70")
    if "if ((old & (WC3_SD_PROFILE_MASK | WC3_SD_READY_BIT)) != 0u)" \
            not in profile_src:
        problems.append("selection_profile.c session_reset regressed to an "
                        "unconditional fetch_and")
    if "if (atomic_load_explicit(&g_replay_seen, memory_order_relaxed) != 0u)" \
            not in profile_src:
        problems.append("selection_profile.c session_reset regressed to an "
                        "unconditional replay clear")
    if "if (atomic_load_explicit(&g_provider_kind, memory_order_relaxed) != kind)" \
            not in profile_src:
        problems.append("selection_profile.c provider_set regressed to an "
                        "unconditional release store")
    if "WC3_SD_PROVIDER_NONE)" not in profile_src or \
            "memory_order_relaxed) !=\n        WC3_SD_PROVIDER_NONE" \
            not in profile_src:
        problems.append("selection_profile.c provider_clear regressed to an "
                        "unconditional release store")
    if profile_src.count("memory_order_relaxed)") < 6:
        problems.append("selection_profile.c repeat/publish checks lost "
                        "their relaxed loads")
    if "0x6F06A270u" not in profile_src:
        problems.append("selection_profile.c no longer reinitialises the "
                        "embedded pool with L_6F06A270")
    if "0x2C8u" not in profile_src or "0x108u" not in profile_src:
        problems.append("selection_profile.c lost the pool strides "
                        "0x2C8/0x108")
    if "0x40u" not in profile_src:
        problems.append("selection_profile.c lost the 0x40 block capacity")
    for banned in ("0x6F05320Eu", "0x6F053110u", "0x6F053194u",
                   "0x6F04EEC0u", "0x6F157610u"):
        if banned in profile_src:
            problems.append("selection_profile.c invokes the forbidden "
                            f"manager teardown/recreate path {banned}")
    if "sd_manager_pool_empty" not in profile_src:
        problems.append("selection_profile.c lost the empty-pool guard")
    if "if ((state & WC3_SD_NET_BIT) == 0u)" not in profile_src:
        problems.append("selection_profile.c repeated provider_request "
                        "regressed to an unconditional fetch_or")
    if "memory_order_seq_cst" in profile_src:
        problems.append("selection_profile.c regressed the hot NET_BIT path "
                        "to seq_cst")
    if "FS_WR32(" in profile_src:
        problems.append("selection_profile.c must not synthesize an SEH "
                        "frame for the pool initializer")
    cmake_src = (ROOT / "CMakeLists.txt").read_text(
        encoding="utf-8", errors="replace")
    relifted = (ROOT / "cmake" / "Wc3ReliftedCorpus.cmake").read_text(
        encoding="utf-8", errors="replace")
    boot_cmake = (ROOT / "cmake" / "Wc3LegacyBoot.cmake").read_text(
        encoding="utf-8", errors="replace")
    if "option(WC3_SELECTION_DUAL" not in cmake_src:
        problems.append("CMakeLists.txt WC3_SELECTION_DUAL option missing")
    if "runtime/features/selection_profile.c" not in boot_cmake:
        problems.append("Wc3LegacyBoot.cmake dual helper unit missing")
    if "WC3_SELECTION_DUAL=1" not in boot_cmake:
        problems.append("Wc3LegacyBoot.cmake dual compile definition missing")
    if "WC3_SELECTION_DUAL_EXE" not in relifted or \
            "selection_dual.json" not in relifted:
        problems.append("Wc3ReliftedCorpus.cmake dual merge wiring missing")
    if '--patch selection_profile' not in relifted:
        problems.append("Wc3ReliftedCorpus.cmake profile stage missing")
    if problems:
        for problem in problems:
            print(f"selection_profile: {problem}", file=sys.stderr)
        return 1

    BUILD.mkdir(parents=True, exist_ok=True)
    include = [
        "-I" + str(ROOT / "runtime" / "cpu"),
        "-I" + str(ROOT / "runtime" / "guest"),
        "-I" + str(ROOT / "runtime" / "platform"),
        "-I" + str(ROOT / "runtime" / "features"),
        "-I" + str(ROOT / "runtime" / "diag"),
    ]
    common = [
        cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        *include,
        str(ROOT / "runtime" / "features" / "selection_profile.c"),
        str(ROOT / "tests" / "selection_profile_test.c"),
        "-pthread",
    ]
    for name, debug in (("selection_profile_test_debug.exe", 1),
                        ("selection_profile_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}",
                  "-DWC3_DEBUG_SELECTION=0", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0

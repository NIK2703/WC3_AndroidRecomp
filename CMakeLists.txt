# Canonical Android build for wc3_android_recomp.
#
# There is deliberately no Windows target here.  The product target is the
# Android arm64-v8a libwc3gameactivity.so; the platform test is a device-side
# T0/T2 harness, not a shipped artifact.  The optional headless target lives in
# its own CMake file and is never part of this link graph.
cmake_minimum_required(VERSION 3.22)
project(wc3_android_recomp C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# BP-4.2 / BP-3.3: the read-only legacy tree is a pinned INPUT declared in
# config/build_upstream.json.  No machine-specific absolute path belongs in
# this file.  A checkout can override with -DWC3_LEGACY_ROOT=... without
# editing the tree, but the pinned revision is still the source of truth.
set(WC3_UPSTREAM_PIN "${CMAKE_CURRENT_SOURCE_DIR}/config/build_upstream.json")
if(NOT EXISTS "${WC3_UPSTREAM_PIN}")
    message(FATAL_ERROR "upstream pin missing: ${WC3_UPSTREAM_PIN}")
endif()
file(READ "${WC3_UPSTREAM_PIN}" WC3_UPSTREAM_JSON)
string(JSON WC3_UPSTREAM_ROOT GET "${WC3_UPSTREAM_JSON}" upstream path)
string(JSON WC3_UPSTREAM_REV GET "${WC3_UPSTREAM_JSON}" upstream revision)
if(NOT WC3_UPSTREAM_ROOT OR NOT WC3_UPSTREAM_REV)
    message(FATAL_ERROR
        "upstream pin must declare upstream.path and upstream.revision")
endif()
set(WC3_LEGACY_ROOT "${WC3_UPSTREAM_ROOT}" CACHE PATH
    "Read-only legacy tree (pinned upstream.path, rev ${WC3_UPSTREAM_REV})")
message(STATUS "pinned upstream: ${WC3_LEGACY_ROOT} @ ${WC3_UPSTREAM_REV}")

# The product boot link graph consumes the relifted multi-module corpus
# produced by corpusclosure.  The relifted root contains corpus_manifest.json
# and wc3_all_list.h; see cmake/Wc3ReliftedCorpus.cmake.  The prebuilt legacy
# corpus is not linkable after the SoftFloat removal.
set(WC3_RELIFTED_CORPUS_ROOT "" CACHE PATH
    "Generated multi-module corpus root (e.g. build/corpus-full)")

# Keep platform-only builds usable without a corpus.  Enabling the boot graph
# without a relifted root would reach the fatal legacy-corpus path in
# cmake/Wc3LegacyBoot.cmake, so the default tracks only the relifted input.
if(WC3_RELIFTED_CORPUS_ROOT)
    set(WC3_WITH_ASBUILT_HLE_DEFAULT ON)
else()
    set(WC3_WITH_ASBUILT_HLE_DEFAULT OFF)
endif()

option(WC3_BUILD_PLATFORM_TEST "Build the arm64 device platform test" ON)
option(WC3_BUILD_APP "Build libwc3gameactivity.so" OFF)
option(WC3_WITH_ASBUILT_HLE "Link the transitional lifted corpus and as-built HLE"
       ${WC3_WITH_ASBUILT_HLE_DEFAULT})
# O-51/O-52: the NDK defaults to compiler-rt emulated TLS for the Android
# target, so host-thread-local runtime state becomes an __emutls_get_address
# call.  Native ELF TLS is supported by bionic on this product's minSdk 26.
# The lifted corpus and HLE use it by default; the legacy corpus is not a
# supported product path after the SoftFloat removal.
set(_wc3_native_tls_default OFF)
if(ANDROID)
    set(_wc3_native_tls_default ON)
endif()
option(WC3_NATIVE_TLS
       "Use native ELF TLS for product code"
       ${_wc3_native_tls_default})
# The product is always an Android dlopen'ed library on bionic.  Keep the
# option for the explicit T0/headless A/B, but never let a product configure
# silently select the emulated-TLS runtime.
if(ANDROID AND WC3_BUILD_APP AND NOT WC3_NATIVE_TLS)
    message(FATAL_ERROR
        "WC3_NATIVE_TLS=OFF is not supported for libwc3gameactivity.so; "
        "the product path always uses native ELF TLS.")
endif()
# O-52: initial-exec is not deployable for a dlopen'ed Android app library.
# Bionic only allocates a static TLS offset before the process starts; after
# that, an IE relocation in a dlopen'ed module fails at load with
# "using IE access model".  Keep the evidence in the audit, but never let a
# build select the dead end.
set(WC3_TLS_MODEL "global-dynamic" CACHE STRING
    "TLS model for native-TLS product code (only global-dynamic is valid)")
set_property(CACHE WC3_TLS_MODEL PROPERTY STRINGS global-dynamic)
if(NOT WC3_TLS_MODEL STREQUAL "global-dynamic")
    message(FATAL_ERROR
        "WC3_TLS_MODEL='${WC3_TLS_MODEL}' is not supported: bionic rejects "
        "initial-exec TLS in a dlopen'ed Android app library (static_offset "
        "== SIZE_MAX).  Use global-dynamic.")
endif()
# O-55: hardening is the product default; this switch only makes the
# unmeasured A/B possible without editing the build.  Turning it off removes
# the stack canary and Fortify from non-corpus targets (the corpus already
# carries the same flags), so it must be paired with PM-22/T0/T1 evidence.
option(WC3_HOST_HARDENING
       "Keep NDK stack-protector and Fortify on non-corpus targets" ON)
# Variant identity.  WC3_VARIANT is the label passed by build_app.ps1; it is
# not the master switch (WC3_DEBUG is), but an unknown value is rejected so a
# typo cannot silently produce a differently named artifact with the wrong
# profile.  There are exactly two variants: release is the optimized product
# and debug is the diagnostic build with conservative O2 code generation,
# WC3_DEBUG=1, a reduced tag set, and no LTO/PGO.
set(WC3_VARIANT "" CACHE STRING "Build variant label")
set_property(CACHE WC3_VARIANT PROPERTY STRINGS release debug)
if(WC3_VARIANT AND NOT WC3_VARIANT MATCHES "^(release|debug)$")
    message(FATAL_ERROR
        "WC3_VARIANT='${WC3_VARIANT}' is not a known build variant")
endif()
# The crash report carries the same label so a file pulled from Download
# identifies the build that produced it.  The check above restricts the value
# to release/debug, so it is safe inside a C string literal and a file name.
set(WC3_BUILD_VARIANT "${WC3_VARIANT}")
if(NOT WC3_BUILD_VARIANT)
    set(WC3_BUILD_VARIANT "release")
endif()
option(WC3_DEBUG "Build with debug-only diagnostics" OFF)
# PM-14 (docs/PERFORMANCE_CONTRACT.md §Валидность измерений): the measurement
# profile is release code generation with release hygiene (WC3_DEBUG=0,
# NDEBUG) plus this compile-time label.  It is selected by
# tools/android/build_app.sh --profile perf, keeps -DWC3_VARIANT=release so the
# native profile is exactly the shipped one, and ships under the product
# package id with a debuggable manifest (BV-15/ADR-040), so an external
# profiler can attach without <profileable> in the product manifest.  The
# artifact is never shipped.  There are no consumers of the label yet: PM-14
# stays `missing` until frame instrumentation exists and its own cost is
# measured, so this is a seam, not a claimed measurement.
option(WC3_PERF "Never-shipped measurement build (PM-14)" OFF)
if(WC3_PERF)
    if(WC3_DEBUG)
        message(FATAL_ERROR "WC3_PERF=ON requires WC3_DEBUG=OFF (PM-14)")
    endif()
    message(STATUS "PM-14: measurement build; this artifact never ships")
    add_compile_definitions(WC3_PERF=1)
endif()
# Phase 2 of docs/THIN_D3D9_COPY_PLAN.md.  D3DUSAGE_WRITEONLY promises the
# application will not read the resource, so the copy-in from DXVK's mapping
# into the low shadow is not observable.  This is part of the normal Android
# graphics path; a debug build can still force the old copy-in with
# WC3_THIN_WO_SKIP for a no-rebuild A/B.
set(_wc3_thin_skip_writeonly_default OFF)
if(ANDROID)
    set(_wc3_thin_skip_writeonly_default ON)
endif()
option(WC3_THIN_SKIP_WRITEONLY_COPYIN
       "Skip the thin D3D9 buffer copy-in for D3DUSAGE_WRITEONLY resources"
       ${_wc3_thin_skip_writeonly_default})
if(WC3_THIN_SKIP_WRITEONLY_COPYIN)
    set(WC3_THIN_SKIP_WRITEONLY_COPYIN_DEFINE 1)
else()
    set(WC3_THIN_SKIP_WRITEONLY_COPYIN_DEFINE 0)
endif()
# P0-1/P0-2/P0-6 are unconditional parts of the relifted-corpus pipeline.
# They require the generated corpus; the legacy prebuilt chunks cannot be
# rewritten.  There is no per-optimization CMake switch: a product or headless
# configure must not silently produce the older, slower form.
# P0-1: replace dispatch(c, VA) with the direct lifted entry point where the
# callee is known to the same corpus.  The pass is self-tested and keeps the
# HLE/hash path for every unresolved target.
set(WC3_DEVIRTUALIZE_P0_1 ON)
# P0-2 (post-lift dead-flag elimination) was removed: the lifter already emits
# no flag stores that nothing reads (flagless liveness in flag_live_written),
# so the pass measured 0 changed functions on all 202 409 functions of the
# 1.27b corpus (0 dead writes, 0 masked writes).  Keeping a no-op stage only
# lengthened configure; the detector source stays in csrc_local for reuse.
# CP-1b: AF materialisation is dropped by the lifter itself (liftcore.c,
# af_visible + flag_mask_visible), so the corpus is born AF-free and the
# af_prune stage is a verifier: it runs with --verify and asserts
# totals.changed_functions == 0.  A non-zero count means the emitter lost the
# rule.  The 9 functions that pack EFlags (12 pushfd sites) stay byte-identical.
# PF is never pruned: dyn_cc() in runtime/cpu/dyn_x86.c reads c->pf for
# jp/jnp in runtime-generated guest code.
set(WC3_AF_PRUNE ON)
# P0-6: elide only the return-address store before a direct call whose callee
# proves it never reads the entry [esp] slot.  The callee's return sequence and
# the esp slot are unchanged.
set(WC3_RETURN_ADDRESS_ELIDE_P0_6 ON)
# D3b is part of the normal relifted-corpus pipeline.  It promotes XMM in
# label-free leaf functions without a guest call (WC3_DIRECT_CALL,
# WC3_GUEST_DRAIN or generic dispatch()); dispatch_jmp/WC3_DIRECT_TAIL exits
# are flushed before and reloaded after.  The pass refuses labels, loops and
# unbraced branches; cmake/Wc3ReliftedCorpus.cmake runs it unconditionally.
# P0-10 stays OFF until a corpus audit proves no live PF/AF read; it is a
# semantic variant, not a free compiler flag.
option(WC3_FLAGS_FAST_PF_AF
       "P0-10: skip PF/AF computation in flag helpers" OFF)
set(WC3_FLAGS_FAST_PF_AF_AUDIT "" CACHE FILEPATH
    "flag_read_audit JSON for the active corpus (required by P0-10)")
if(WC3_FLAGS_FAST_PF_AF)
    if(NOT WC3_FLAGS_FAST_PF_AF_AUDIT OR
       NOT EXISTS "${WC3_FLAGS_FAST_PF_AF_AUDIT}")
        message(FATAL_ERROR
            "P0-10 requires WC3_FLAGS_FAST_PF_AF_AUDIT=<report.json> from "
            "build/lift-tools/flag_read_audit.exe; an unaudited build must "
            "keep the option OFF.")
    endif()
    file(READ "${WC3_FLAGS_FAST_PF_AF_AUDIT}" _wc3_pf_af_audit)
    if(NOT "${_wc3_pf_af_audit}" MATCHES "\"status\": \"pass\"" OR
       NOT "${_wc3_pf_af_audit}" MATCHES "\"total\": 0")
        message(FATAL_ERROR
            "P0-10 audit is not a pass: ${WC3_FLAGS_FAST_PF_AF_AUDIT}")
    endif()
    set(WC3_FLAGS_FAST_PF_AF_DEFINE 1)
    message(WARNING
        "P0-10 skips PF/AF computation.  Keep the audit report tied to the "
        "exact corpus and keep a full CPU flag snapshot (PM-10); Storm "
        "currently fails the audit.")
else()
    set(WC3_FLAGS_FAST_PF_AF_DEFINE 0)
endif()
# O-43: packed dynamic relocations are supported by bionic on the product's
# minSdk 26.  They are part of every Android product build: the smaller load
# image is the default, not an opt-in experiment.
set(_wc3_pack_dyn_relocs_default OFF)
if(ANDROID)
    set(_wc3_pack_dyn_relocs_default ON)
endif()
option(WC3_PACK_DYN_RELOCS
       "Pack dynamic relocations with lld (Android only)"
       ${_wc3_pack_dyn_relocs_default})
# O-70: lld supports RELR and APS2 either separately or together.  Keep the
# mode explicit so the A/B run can compare `android`, `relr` and
# `android+relr` without changing the product default (the option above stays
# OFF).  DT_RELR loading on the product's minSdk 26 is a T2 check.
set(WC3_PACK_DYN_RELOCS_MODE "android" CACHE STRING
    "Dynamic relocation packing: android, relr, or android+relr")
set_property(CACHE WC3_PACK_DYN_RELOCS_MODE PROPERTY STRINGS
    android relr android+relr)
# O-42 (retired): canonical release and debug keep the full dynamic symbol
# table so an on-device crash report resolves L_<va> and wc3_* names through
# dladdr().  The unstripped .symtab remains the offline fallback.  Hiding the
# table saved ~12 MB of loaded metadata but made release crash logs unreadable
# without a matching build artifact.  The optimized release profile hides
# internal names through -fvisibility=hidden.
# O-64: lld can fold byte-identical function bodies.  Safe mode is the product
# default: it refuses bodies whose address is significant and is the only mode
# that may be reached through the guest dispatcher.  ICF changes artifact
# identity and makes dladdr-based crash symbolization ambiguous; keep
# --print-icf-sections, RELACOUNT and cold-start data tied to the artifact.
set(_wc3_icf_default OFF)
if(ANDROID)
    set(_wc3_icf_default ON)
endif()
option(WC3_ICF
       "Fold identical function bodies with lld (Android only)"
       ${_wc3_icf_default})
set(WC3_ICF_MODE "safe" CACHE STRING
    "Identical code folding mode: safe or all")
set_property(CACHE WC3_ICF_MODE PROPERTY STRINGS safe all)
option(WC3_ICF_PRINT_SECTIONS
       "Pass --print-icf-sections when ICF is enabled" ON)
if(WC3_ICF)
    if(NOT ANDROID)
        message(FATAL_ERROR "WC3_ICF requires the Android toolchain")
    endif()
    if(NOT WC3_ICF_MODE MATCHES "^(safe|all)$")
        message(FATAL_ERROR "WC3_ICF_MODE must be safe or all")
    endif()
    message(STATUS
        "O-64 ICF is enabled (${WC3_ICF_MODE}); record "
        "--print-icf-sections and RELACOUNT with the artifact.")
endif()
# Host-toolchain escape hatch.  NDK r29-aarch64 ships LLD 21.0.0, which
# segfaults while building the --gc-sections/--icf graph of the full product;
# a newer native LLD links the same objects with the canonical flags.  Keep
# the default empty so the NDK toolchain stays the reproducible default; the
# POSIX build script opts in only when its host LLD is known to work.
set(WC3_LD_PATH "" CACHE FILEPATH
    "Optional host linker executable passed to clang with --ld-path")
if(WC3_LD_PATH)
    if(NOT EXISTS "${WC3_LD_PATH}")
        message(FATAL_ERROR "WC3_LD_PATH does not exist: ${WC3_LD_PATH}")
    endif()
    add_link_options("--ld-path=${WC3_LD_PATH}")
    message(STATUS "linker: ${WC3_LD_PATH} (--ld-path)")
endif()
if(WC3_DEBUG)
    set(WC3_DEBUG_DEFINE 1)
else()
    set(WC3_DEBUG_DEFINE 0)
endif()

# Optimized release native profile.  It is the Android release product (same
# app id, Gradle release build type, corpus, HLE, graphics and hardening) with
# a compiler-profile delta: O3 code generation, ThinLTO across the product link
# graph, PGO, corpus Polly and optional profile-guided layout.  The
# profile-generation pass is intentionally not LTO: it collects counters, while
# the final build applies profile-use and -flto=thin.  Every new switch is
# dormant unless the build scripts pass it; build_app.ps1 does so for release
# and its internal training mode, while debug keeps the conservative defaults.
set(WC3_LTO "OFF" CACHE STRING
    "Interprocedural optimization: OFF or THIN (ThinLTO)")
set_property(CACHE WC3_LTO PROPERTY STRINGS OFF THIN)
set(WC3_PGO_MODE "off" CACHE STRING
    "Profile-guided optimization: off, generate, or use")
set_property(CACHE WC3_PGO_MODE PROPERTY STRINGS off generate use)
set(WC3_PGO_KIND "instr" CACHE STRING
    "PGO instrumentation kind: instr (front-end) or ir (IRPGO)")
set_property(CACHE WC3_PGO_KIND PROPERTY STRINGS instr ir)
set(WC3_PGO_PROFILE "" CACHE FILEPATH
    "Path to the merged .profdata for WC3_PGO_MODE=use")
set(WC3_PGO_RAW_DIR "" CACHE STRING
    "On-device directory for .profraw files when WC3_PGO_MODE=generate")
set(WC3_PGO_SCOPE "all" CACHE STRING
    "Training instrumentation scope: all (product objects too) or renderer (link the runtime only)")
set_property(CACHE WC3_PGO_SCOPE PROPERTY STRINGS all renderer)
set(WC3_PGO_INTERVAL_SEC "30" CACHE STRING
    "Profile snapshot interval in seconds for the training writer")
set(WC3_OPT_LEVEL "O2" CACHE STRING
    "Optimization level for product code: O2 or O3")
set_property(CACHE WC3_OPT_LEVEL PROPERTY STRINGS O2 O3)
set(WC3_CORPUS_OPT_LEVEL "" CACHE STRING
    "Optimization level for generated corpus: O2 or O3 (empty follows WC3_OPT_LEVEL)")
set(WC3_ARCH "" CACHE STRING
    "Optional AArch64 -march value (for example armv8-a or armv8.2-a+dotprod+fp16); empty keeps the NDK baseline")
set(WC3_MTUNE "" CACHE STRING
    "Optional AArch64 -mtune value (for example cortex-a76); empty keeps generic")
option(WC3_OMIT_FRAME_POINTER
    "Omit the AArch64 frame pointer in product/corpus code" OFF)
option(WC3_SPLIT_MACHINE_FUNCTIONS
    "Use -fsplit-machine-functions with profile-use (release only)" OFF)
set(WC3_CALL_GRAPH_SORT "none" CACHE STRING
    "LLD call-graph layout: none, hfsort, or cdsort")
set_property(CACHE WC3_CALL_GRAPH_SORT PROPERTY STRINGS none hfsort cdsort)
set(WC3_LTO_OPT_LEVEL "O2" CACHE STRING
    "Optimization level for the ThinLTO backend: O2 or O3")
set_property(CACHE WC3_LTO_OPT_LEVEL PROPERTY STRINGS O2 O3)
option(WC3_LTO_WHOLE_PROGRAM_VISIBILITY
    "Assume whole-program visibility in ThinLTO (requires -Bsymbolic)" OFF)
option(WC3_THINLTO_CACHE
    "Reuse a ThinLTO backend cache across links" OFF)
set(WC3_THINLTO_CACHE_DIR "" CACHE PATH
    "ThinLTO cache directory (empty uses <build>/thinlto-cache)")
option(WC3_EMIT_RELOCS
    "Keep relocations in the product .so for a future post-link optimizer" OFF)
# The CMake default stays OFF so a direct release configure cannot inherit the
# experiment.  build_app.ps1 passes ON by default for release and explicitly
# passes OFF for debug; -Polly:$false disables it for an A/B.
option(WC3_POLLY
    "Enable Polly for the generated corpus (exactness-sensitive experiment)" OFF)
# AArch64 machine outliner.  Unlike the source-level WC3_CALLSITE_OUTLINE
# helper it shares repeated machine sequences after register allocation, so
# it never changes which lifted functions the compiler inlines.  On the
# regression-heavy chunks it leaves only +1/+2 instruction growth in a handful
# of functions while shrinking .text by ~33%; the source-level call_outline
# helper still regresses and is deliberately not ported.  Enabled for the
# arm64 product by explicit user request; the device performance A/B is still
# outstanding, so -DWC3_CORPUS_MACHINE_OUTLINER=OFF remains an A/B path.
if(ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a")
    set(WC3_CORPUS_MACHINE_OUTLINER_DEFAULT ON)
else()
    set(WC3_CORPUS_MACHINE_OUTLINER_DEFAULT OFF)
endif()
option(WC3_CORPUS_MACHINE_OUTLINER
    "Enable the AArch64 machine outliner for the generated corpus"
    ${WC3_CORPUS_MACHINE_OUTLINER_DEFAULT})
option(WC3_HIDDEN_VISIBILITY
    "Compile product code with hidden visibility (JNI surface stays default)" OFF)
option(WC3_NO_SEMANTIC_INTERPOSITION
    "Assume local definitions cannot be interposed (requires -Bsymbolic)" OFF)
set(WC3_SYMBOL_ORDER_FILE "" CACHE FILEPATH
    "Optional LLD symbol ordering file for profile-guided layout")

string(TOUPPER "${WC3_LTO}" _wc3_lto_upper)
if(_wc3_lto_upper STREQUAL "THIN")
    message(STATUS "release: ThinLTO enabled")
    add_compile_options(-flto=thin)
    add_link_options(-flto=thin)
elseif(NOT _wc3_lto_upper STREQUAL "OFF")
    message(FATAL_ERROR "WC3_LTO must be OFF or THIN, got '${WC3_LTO}'")
endif()

string(TOUPPER "${WC3_OPT_LEVEL}" _wc3_opt_upper)
if(NOT _wc3_opt_upper MATCHES "^O[23]$")
    message(FATAL_ERROR
        "WC3_OPT_LEVEL must be O2 or O3, got '${WC3_OPT_LEVEL}'")
endif()
if(WC3_CORPUS_OPT_LEVEL)
    string(TOUPPER "${WC3_CORPUS_OPT_LEVEL}" _wc3_corpus_opt_upper)
else()
    set(_wc3_corpus_opt_upper "${_wc3_opt_upper}")
endif()
if(NOT _wc3_corpus_opt_upper MATCHES "^O[23]$")
    message(FATAL_ERROR
        "WC3_CORPUS_OPT_LEVEL must be empty, O2, or O3, got "
        "'${WC3_CORPUS_OPT_LEVEL}'")
endif()
set(WC3_CORPUS_OPT_LEVEL_EFFECTIVE "${_wc3_corpus_opt_upper}")
if(WC3_MTUNE AND NOT WC3_MTUNE MATCHES "^[A-Za-z0-9+_.-]+$")
    message(FATAL_ERROR
        "WC3_MTUNE contains unsupported characters: '${WC3_MTUNE}'")
endif()
if(WC3_ARCH AND NOT WC3_ARCH MATCHES "^[A-Za-z0-9+_.-]+$")
    message(FATAL_ERROR
        "WC3_ARCH contains unsupported characters: '${WC3_ARCH}'")
endif()
if(WC3_ARCH AND NOT (ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a") AND
   NOT CMAKE_C_COMPILER_TARGET MATCHES "aarch64" AND
   NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)")
    message(FATAL_ERROR
        "WC3_ARCH is an AArch64-only option; got '${WC3_ARCH}' for a "
        "non-AArch64 target")
endif()
if(NOT WC3_PGO_INTERVAL_SEC MATCHES "^[0-9]+$")
    message(FATAL_ERROR
        "WC3_PGO_INTERVAL_SEC must be an integer >= 5, got "
        "'${WC3_PGO_INTERVAL_SEC}'")
endif()
if(WC3_PGO_INTERVAL_SEC LESS 5)
    message(FATAL_ERROR
        "WC3_PGO_INTERVAL_SEC must be an integer >= 5, got "
        "'${WC3_PGO_INTERVAL_SEC}'")
endif()
string(TOLOWER "${WC3_PGO_KIND}" _wc3_pgo_kind_lower)
if(NOT _wc3_pgo_kind_lower MATCHES "^(instr|ir)$")
    message(FATAL_ERROR
        "WC3_PGO_KIND must be instr or ir, got '${WC3_PGO_KIND}'")
endif()
string(TOLOWER "${WC3_CALL_GRAPH_SORT}" _wc3_cg_sort_lower)
if(NOT _wc3_cg_sort_lower MATCHES "^(none|hfsort|cdsort)$")
    message(FATAL_ERROR
        "WC3_CALL_GRAPH_SORT must be none, hfsort, or cdsort, got "
        "'${WC3_CALL_GRAPH_SORT}'")
endif()
string(TOUPPER "${WC3_LTO_OPT_LEVEL}" _wc3_lto_opt_upper)
if(NOT _wc3_lto_opt_upper MATCHES "^O[23]$")
    message(FATAL_ERROR
        "WC3_LTO_OPT_LEVEL must be O2 or O3, got '${WC3_LTO_OPT_LEVEL}'")
endif()
if(NOT _wc3_cg_sort_lower STREQUAL "none" AND
   NOT _wc3_lto_upper STREQUAL "THIN")
    message(FATAL_ERROR
        "WC3_CALL_GRAPH_SORT=${WC3_CALL_GRAPH_SORT} requires WC3_LTO=THIN")
endif()
if(WC3_LTO_WHOLE_PROGRAM_VISIBILITY)
    if(NOT _wc3_lto_upper STREQUAL "THIN")
        message(FATAL_ERROR
            "WC3_LTO_WHOLE_PROGRAM_VISIBILITY requires WC3_LTO=THIN")
    endif()
    # The product always links with -Wl,-Bsymbolic, so local definitions are
    # not interposable even when .dynsym keeps the full crash-triage names.
endif()
if(WC3_THINLTO_CACHE AND NOT _wc3_lto_upper STREQUAL "THIN")
    message(FATAL_ERROR "WC3_THINLTO_CACHE requires WC3_LTO=THIN")
endif()
if(WC3_SYMBOL_ORDER_FILE AND NOT EXISTS "${WC3_SYMBOL_ORDER_FILE}")
    message(FATAL_ERROR
        "WC3_SYMBOL_ORDER_FILE does not exist: ${WC3_SYMBOL_ORDER_FILE}")
endif()

# Product compile options are target-local so vendor archives and the DXVK
# shim keep their own policy.  The project floor is -O2 in every variant, so
# the configured level is always appended explicitly: an empty or Debug build
# type would otherwise leave the compiler at its -O0 default, and Release
# spells -O3 before the debug variant's -O2.
set(WC3_PRODUCT_COMPILE_OPTIONS "-${_wc3_opt_upper}")
if(WC3_ARCH)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS "-march=${WC3_ARCH}")
endif()
if(WC3_MTUNE)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS "-mtune=${WC3_MTUNE}")
endif()
if(WC3_OMIT_FRAME_POINTER)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS -fomit-frame-pointer)
endif()
if(WC3_NO_SEMANTIC_INTERPOSITION)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS -fno-semantic-interposition)
endif()
if(WC3_HIDDEN_VISIBILITY)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS -fvisibility=hidden)
endif()
if(WC3_SPLIT_MACHINE_FUNCTIONS)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS -fsplit-machine-functions)
endif()
if(WC3_SYMBOL_ORDER_FILE)
    list(APPEND WC3_PRODUCT_COMPILE_OPTIONS -ffunction-sections -fdata-sections)
endif()

string(SUBSTRING "${_wc3_lto_opt_upper}" 1 -1 _wc3_lto_opt_digit)
set(WC3_PRODUCT_LINK_OPTIONS)
if(_wc3_lto_upper STREQUAL "THIN")
    list(APPEND WC3_PRODUCT_LINK_OPTIONS
        "-Wl,--lto-O${_wc3_lto_opt_digit}")
    if(NOT _wc3_cg_sort_lower STREQUAL "none")
        list(APPEND WC3_PRODUCT_LINK_OPTIONS
            "-Wl,--call-graph-profile-sort=${_wc3_cg_sort_lower}")
    endif()
    if(WC3_LTO_WHOLE_PROGRAM_VISIBILITY)
        list(APPEND WC3_PRODUCT_LINK_OPTIONS
            -Wl,--lto-whole-program-visibility)
    endif()
    if(WC3_THINLTO_CACHE)
        if(NOT WC3_THINLTO_CACHE_DIR)
            set(WC3_THINLTO_CACHE_DIR
                "${CMAKE_CURRENT_BINARY_DIR}/thinlto-cache")
        endif()
        file(MAKE_DIRECTORY "${WC3_THINLTO_CACHE_DIR}")
        file(TO_CMAKE_PATH "${WC3_THINLTO_CACHE_DIR}" _wc3_thinlto_cache_cmake)
        list(APPEND WC3_PRODUCT_LINK_OPTIONS
            "-Wl,--thinlto-cache-dir=${_wc3_thinlto_cache_cmake}")
    endif()
endif()
if(WC3_EMIT_RELOCS)
    list(APPEND WC3_PRODUCT_LINK_OPTIONS -Wl,--emit-relocs)
endif()
if(WC3_SYMBOL_ORDER_FILE)
    file(TO_CMAKE_PATH "${WC3_SYMBOL_ORDER_FILE}" _wc3_order_cmake)
    list(APPEND WC3_PRODUCT_LINK_OPTIONS
        "-Wl,--symbol-ordering-file=${_wc3_order_cmake}")
endif()
if(WC3_PRODUCT_COMPILE_OPTIONS)
    message(STATUS
        "release: product flags ${WC3_PRODUCT_COMPILE_OPTIONS}")
endif()
if(WC3_PRODUCT_LINK_OPTIONS)
    message(STATUS
        "release: link flags ${WC3_PRODUCT_LINK_OPTIONS}")
endif()

# Corpus options mirror the product profile but keep the exactness constraints
# that already live in Wc3ReliftedCorpus.cmake.  Polly, machine-function
# splitting and the AArch64 machine outliner are experiments: debug passes OFF
# for all three; release enables Polly and the outliner by default
# (split-MF remains profile/warning-gated).
# The generated corpus calls the full-mask flag helpers at many sites.  LLVM
# otherwise inlines a fresh copy of the add/sub/logicz/adc/sbb classification
# into every site.  Outlining only those full helpers keeps the exact-mask
# helpers inline (their mask is a compile-time constant) and leaves the tiny
# inc/dec wrappers inline around the outlined add/sub.  This is a code-size
# option, not a semantic change; the runtime call cost is measured separately.
option(WC3_NOINLINE_FULL_FLAGS
    "Outline full-mask flag helpers in the generated corpus" ON)

# W9 / P-23 (docs/research/CP0_PROFILE_PERF_2026-12-13.md §11.4): lazy PF.
# With the switch ON, CPU.pf keeps the low byte of the last result and every
# reader converts with parity8() (runtime/cpu/cpu.h), which removes parity8()
# from ~154k static flag sites.  That is only correct for a corpus whose
# generated C reads PF through WC3_PF(c): cmake/Wc3ReliftedCorpus.cmake runs
# tools/analysis/check_lazy_pf_corpus.py over the actual corpus and refuses the
# build otherwise.  The gain is unmeasured (PM-19), so the switch is its own
# build and never mixed into a profile that is attributed to another change.
option(WC3_LAZY_PF
    "P-23: store the result byte in CPU.pf, convert in WC3_PF(c)" OFF)
if(WC3_LAZY_PF)
    add_compile_definitions(WC3_LAZY_PF=1)
endif()

set(WC3_CORPUS_COMPILE_OPTIONS "-${WC3_CORPUS_OPT_LEVEL_EFFECTIVE}")
if(WC3_NOINLINE_FULL_FLAGS)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -DWC3_NOINLINE_FULL_FLAGS=1)
else()
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -DWC3_NOINLINE_FULL_FLAGS=0)
endif()
if(WC3_ARCH)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS "-march=${WC3_ARCH}")
endif()
if(WC3_MTUNE)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS "-mtune=${WC3_MTUNE}")
endif()
if(WC3_OMIT_FRAME_POINTER)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -fomit-frame-pointer)
endif()
if(WC3_NO_SEMANTIC_INTERPOSITION)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -fno-semantic-interposition)
endif()
if(WC3_HIDDEN_VISIBILITY)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -fvisibility=hidden)
endif()
if(WC3_SPLIT_MACHINE_FUNCTIONS)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -fsplit-machine-functions)
endif()
if(WC3_SYMBOL_ORDER_FILE)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -ffunction-sections -fdata-sections)
endif()
# Use the joined -mllvm=<flag> form for every LLVM pass flag.  CMake removes
# duplicate compile options, so two separate "-mllvm <flag>" pairs collapse to
# one bare -mllvm and the second flag is passed to the driver instead of LLVM.
if(WC3_POLLY)
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -mllvm=-polly)
endif()
if(WC3_CORPUS_MACHINE_OUTLINER)
    if(ANDROID AND NOT ANDROID_ABI STREQUAL "arm64-v8a")
        message(FATAL_ERROR
            "WC3_CORPUS_MACHINE_OUTLINER is AArch64-only; got ANDROID_ABI=${ANDROID_ABI}")
    endif()
    if(NOT ANDROID AND NOT CMAKE_C_COMPILER_TARGET MATCHES "aarch64")
        message(FATAL_ERROR
            "WC3_CORPUS_MACHINE_OUTLINER requires an AArch64 target")
    endif()
    list(APPEND WC3_CORPUS_COMPILE_OPTIONS -mllvm=-enable-machine-outliner)
endif()
if(NOT _wc3_corpus_opt_upper STREQUAL "O2" OR
   WC3_ARCH OR WC3_MTUNE OR WC3_OMIT_FRAME_POINTER OR
   WC3_NO_SEMANTIC_INTERPOSITION OR WC3_HIDDEN_VISIBILITY OR
   WC3_SPLIT_MACHINE_FUNCTIONS OR WC3_SYMBOL_ORDER_FILE OR WC3_POLLY OR
   WC3_CORPUS_MACHINE_OUTLINER)
    message(STATUS
        "release: corpus flags ${WC3_CORPUS_COMPILE_OPTIONS}")
endif()

string(TOLOWER "${WC3_PGO_MODE}" _wc3_pgo_lower)
string(TOLOWER "${WC3_PGO_SCOPE}" _wc3_pgo_scope_lower)
if(NOT _wc3_pgo_scope_lower MATCHES "^(all|renderer)$")
    message(FATAL_ERROR
        "WC3_PGO_SCOPE must be all or renderer, got '${WC3_PGO_SCOPE}'")
endif()
# Renderer-only training is not a codegen mode of its own: the product objects
# keep their profile-use codegen and only the profiling runtime is linked, so
# the counters of the renderer archives (built by build_dxvk.sh --pgo generate)
# are written by pgo_profile.c.  It therefore requires a profile to compile
# against and must not be combined with WC3_PGO_MODE=generate.
if(_wc3_pgo_scope_lower STREQUAL "renderer" AND
   NOT _wc3_pgo_lower STREQUAL "use")
    message(FATAL_ERROR
        "WC3_PGO_SCOPE=renderer requires WC3_PGO_MODE=use (dummy profile not needed)")
endif()
if(_wc3_pgo_lower STREQUAL "generate")
    if(NOT WC3_PGO_RAW_DIR)
        message(FATAL_ERROR
            "WC3_PGO_MODE=generate requires WC3_PGO_RAW_DIR")
    endif()
    if(_wc3_pgo_kind_lower STREQUAL "instr")
        # %p is expanded by the LLVM profile runtime, so concurrent app
        # processes and reruns do not overwrite one another's counters.
        set(_wc3_profraw_file "${WC3_PGO_RAW_DIR}/wc3-%p.profraw")
        message(STATUS
            "release: front-end PGO generate -> ${_wc3_profraw_file}")
        add_compile_options(
            "-fprofile-instr-generate=${_wc3_profraw_file}")
        add_link_options(
            "-fprofile-instr-generate=${_wc3_profraw_file}")
    else()
        # -fprofile-generate treats its argument as a directory and appends
        # default_%m.profraw.  pgo_profile.c overrides the filename with the
        # device path before every snapshot, so this is only the runtime
        # default and never the file that the training flow consumes.
        message(STATUS
            "release: IRPGO generate -> ${WC3_PGO_RAW_DIR}")
        add_compile_options("-fprofile-generate=${WC3_PGO_RAW_DIR}")
        add_link_options("-fprofile-generate=${WC3_PGO_RAW_DIR}")
    endif()
    # Atomic counters reduce lost updates from guest threads.  This is a
    # training-only cost; the final profile-use build does not carry it.
    add_compile_options(-fprofile-update=atomic)
elseif(_wc3_pgo_lower STREQUAL "use")
    if(NOT WC3_PGO_PROFILE OR NOT EXISTS "${WC3_PGO_PROFILE}")
        message(FATAL_ERROR
            "WC3_PGO_MODE=use requires an existing WC3_PGO_PROFILE "
            "(got '${WC3_PGO_PROFILE}')")
    endif()
    # ccache keys on the command line and the source bytes, not on the file a
    # -fprofile-use path points at.  Compiling against a hash-named copy makes
    # the key content-addressed: a profile update invalidates every object
    # instead of mixing old and new ProfileSummary metadata, which ThinLTO
    # rejects at import time ("module flags 'ProfileSummary'").
    file(SHA1 "${WC3_PGO_PROFILE}" _wc3_pgo_sha1)
    set(_wc3_pgo_use_dir "${CMAKE_BINARY_DIR}/pgo")
    set(_wc3_pgo_use "${_wc3_pgo_use_dir}/wc3-${_wc3_pgo_sha1}.profdata")
    if(NOT EXISTS "${_wc3_pgo_use}")
        file(MAKE_DIRECTORY "${_wc3_pgo_use_dir}")
        configure_file("${WC3_PGO_PROFILE}" "${_wc3_pgo_use}" COPYONLY)
    endif()
    message(STATUS
        "release: ${WC3_PGO_KIND} PGO use <- ${WC3_PGO_PROFILE} (sha1 ${_wc3_pgo_sha1})")
    if(_wc3_pgo_kind_lower STREQUAL "instr")
        add_compile_options(
            "-fprofile-instr-use=${_wc3_pgo_use}")
    else()
        add_compile_options(
            "-fprofile-use=${_wc3_pgo_use}")
    endif()
    # A partial training run is expected on a device.  Suppress the flood of
    # unprofiled-function warnings, but keep profile-read errors fatal.
    add_compile_options(
        -Wno-profile-instr-unprofiled
        -Wno-profile-instr-out-of-date)
    if(_wc3_pgo_scope_lower STREQUAL "renderer")
        # Renderer-only training: product codegen stays exactly the product's
        # (same profile-use flags, so no object is recompiled), and only the
        # profiling runtime is linked so the counters of the DXVK archives
        # built by build_dxvk.sh --pgo generate can be written to the device.
        if(NOT WC3_PGO_RAW_DIR)
            message(FATAL_ERROR
                "WC3_PGO_SCOPE=renderer requires WC3_PGO_RAW_DIR")
        endif()
        if(_wc3_pgo_kind_lower STREQUAL "instr")
            set(_wc3_profraw_file "${WC3_PGO_RAW_DIR}/wc3-%p.profraw")
            add_link_options("-fprofile-instr-generate=${_wc3_profraw_file}")
        else()
            add_link_options("-fprofile-generate=${WC3_PGO_RAW_DIR}")
        endif()
        message(STATUS
            "release: ${WC3_PGO_KIND} renderer-only training <- ${WC3_PGO_RAW_DIR}")
    endif()
elseif(NOT _wc3_pgo_lower STREQUAL "off")
    message(FATAL_ERROR
        "WC3_PGO_MODE must be off, generate, or use, got '${WC3_PGO_MODE}'")
endif()
if(WC3_SPLIT_MACHINE_FUNCTIONS AND
   NOT _wc3_pgo_lower STREQUAL "use")
    message(FATAL_ERROR
        "WC3_SPLIT_MACHINE_FUNCTIONS requires WC3_PGO_MODE=use: the split "
        "decision needs a profile")
endif()

# BV-5.3: WC3_DEBUG_TAGS is the single source of subsystem tags.  A tag is a
# compile definition only in a debug build; release never activates one even
# if a caller passes a non-empty list.
set(WC3_DEBUG_TAG_DEFINITIONS)
if(WC3_DEBUG)
    foreach(_wc3_tag IN LISTS WC3_DEBUG_TAGS)
        string(STRIP "${_wc3_tag}" _wc3_tag)
        if(_wc3_tag)
            string(TOUPPER "${_wc3_tag}" _wc3_tag)
            list(APPEND WC3_DEBUG_TAG_DEFINITIONS "WC3_DEBUG_${_wc3_tag}=1")
        endif()
    endforeach()
endif()
if(WC3_DEBUG_TAG_DEFINITIONS)
    list(REMOVE_DUPLICATES WC3_DEBUG_TAG_DEFINITIONS)
    add_compile_definitions(${WC3_DEBUG_TAG_DEFINITIONS})
endif()

set(WC3_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

# W3L / PvPGN / rubattle compatibility profile.  This is a build profile, not
# a third applicationId: the exact baseline is WC3_W3L_COMPAT=OFF, and the
# compat code and corpus edits exist only when it is ON.  The profile edits
# generated C through the compiled w3l_compat LiftPass; no source file under
# build/corpus-full is modified in place.  See docs/research/W3L_COMPAT.md.
if(WC3_RELIFTED_CORPUS_ROOT AND WC3_BUILD_APP AND WC3_WITH_ASBUILT_HLE)
    set(WC3_W3L_COMPAT_DEFAULT ON)
else()
    set(WC3_W3L_COMPAT_DEFAULT OFF)
endif()
option(WC3_W3L_COMPAT
       "Apply the W3L/PvPGN/rubattle compatibility profile to the relifted corpus"
       ${WC3_W3L_COMPAT_DEFAULT})
set(WC3_W3L_PROFILE "rubattle" CACHE STRING
    "W3L compat profile: rubattle (PvPGN + rubattle extras) or pvpgn")
set_property(CACHE WC3_W3L_PROFILE PROPERTY STRINGS rubattle pvpgn)
set(WC3_W3L_LATENCY "100" CACHE STRING
    "wl27 delay_reducer latency in milliseconds (30..255)")
if(WC3_W3L_COMPAT)
    if(NOT WC3_RELIFTED_CORPUS_ROOT)
        message(FATAL_ERROR
            "WC3_W3L_COMPAT=ON requires WC3_RELIFTED_CORPUS_ROOT; the legacy "
            "prebuilt corpus cannot be patched through a LiftPass.  Pass "
            "-W3LCompat off for an exact baseline build.")
    endif()
    if(NOT WC3_BUILD_APP OR NOT WC3_WITH_ASBUILT_HLE)
        message(FATAL_ERROR
            "WC3_W3L_COMPAT=ON requires WC3_BUILD_APP=ON and "
            "WC3_WITH_ASBUILT_HLE=ON; the compat LiftPass and wc3_compat "
            "library are part of the product link graph.")
    endif()
    if(NOT WC3_W3L_PROFILE MATCHES "^(rubattle|pvpgn)$")
        message(FATAL_ERROR
            "WC3_W3L_PROFILE must be rubattle or pvpgn, got '${WC3_W3L_PROFILE}'")
    endif()
    if(NOT WC3_W3L_LATENCY MATCHES "^[0-9]+$")
        message(FATAL_ERROR
            "WC3_W3L_LATENCY must be an integer in 30..255, got "
            "'${WC3_W3L_LATENCY}'")
    elseif(WC3_W3L_LATENCY LESS 30 OR WC3_W3L_LATENCY GREATER 255)
        message(FATAL_ERROR
            "WC3_W3L_LATENCY must be in the wl27 range 30..255, got "
            "${WC3_W3L_LATENCY}")
    endif()
    message(STATUS
        "w3l compat: profile ${WC3_W3L_PROFILE}, latency ${WC3_W3L_LATENCY} ms")
endif()

# 12/24/40 selection profile (gameplay/UI, not HLE).  This experimental
# profile is an explicit debug-only lab opt-in; release/perf product builds,
# the headless DUT and standard 12-unit play keep the original corpus, the
# 12-unit cap and the 6x2 grid.  The pass edits generated C through the
# compiled selection LiftPass; no source file under build/corpus-full is
# modified in place.  See docs/research/SELECTION_24_ANALYSIS.md.
set(WC3_SELECTION_DEFAULT OFF)
# Registry-driven cutover: the relifted corpus uses the pipeline by default.
# The old per-stage blocks remain as an explicit OFF fallback until a configure
# and product build are compared.
if(WC3_RELIFTED_CORPUS_ROOT)
    set(WC3_PATCH_PIPELINE_DEFAULT ON)
else()
    set(WC3_PATCH_PIPELINE_DEFAULT OFF)
endif()
option(WC3_PATCH_PIPELINE
       "Run the registry-driven build-time patch pipeline over the relifted corpus"
       ${WC3_PATCH_PIPELINE_DEFAULT})
if(WC3_PATCH_PIPELINE AND NOT WC3_RELIFTED_CORPUS_ROOT)
    message(FATAL_ERROR
        "WC3_PATCH_PIPELINE=ON requires WC3_RELIFTED_CORPUS_ROOT")
endif()

option(WC3_SELECTION
       "Apply the 12/24/40-unit selection / 6x2, 8x3, 10x4 panel profile to the relifted corpus"
       ${WC3_SELECTION_DEFAULT})
if(WC3_SELECTION)
    if(NOT WC3_DEBUG)
        message(FATAL_ERROR
            "WC3_SELECTION=ON is an explicit debug-only lab profile; "
            "release/perf builds must use the exact unpatched corpus with "
            "WC3_SELECTION=OFF so standard 12-unit play and network sessions "
            "never carry the selection changes.")
    endif()
    if(NOT WC3_RELIFTED_CORPUS_ROOT)
        message(FATAL_ERROR
            "WC3_SELECTION=ON requires WC3_RELIFTED_CORPUS_ROOT; the legacy "
            "prebuilt corpus cannot be patched through a LiftPass.  Pass "
            "-DWC3_SELECTION=OFF for the exact baseline.")
    endif()
    if(NOT WC3_BUILD_APP)
        message(FATAL_ERROR
            "WC3_SELECTION=ON is a product profile; the headless DUT must "
            "keep the original 12-unit cap.  Pass -DWC3_SELECTION=OFF.")
    endif()
    if(NOT WC3_WITH_ASBUILT_HLE)
        message(FATAL_ERROR
            "WC3_SELECTION=ON requires WC3_WITH_ASBUILT_HLE=ON; the helper "
            "is linked into wc3gameactivity, which does not exist otherwise.")
    endif()
    message(STATUS
        "selection: debug-only lab profile, runtime cap 24/40 only, "
        "fixed 40-entry layout, guest network blocked")
endif()

option(WC3_SELECTION_DUAL
       "Merge OFF/ON selection bodies into one debug-only adaptive corpus"
       OFF)
if(WC3_SELECTION_DUAL)
    if(NOT WC3_SELECTION)
        message(FATAL_ERROR
            "WC3_SELECTION_DUAL=ON requires WC3_SELECTION=ON")
    endif()
    if(NOT WC3_DEBUG)
        message(FATAL_ERROR
            "WC3_SELECTION_DUAL=ON requires WC3_DEBUG=ON")
    endif()
    if(NOT WC3_PATCH_PIPELINE)
        message(FATAL_ERROR
            "WC3_SELECTION_DUAL=ON requires WC3_PATCH_PIPELINE=ON")
    endif()
    message(STATUS
        "selection: dual-body adaptive debug profile, "
        "runtime ORIG/SEL selection")
endif()

# MSVC /GS guard specialization: three guard functions, 24 651 call sites.
# Enabled in the product configuration on 2026-11-21 by explicit user request.
# No PM-19 device A/B has been run yet, so this is an adoption by request, not
# a measured speed claim.  It is a leaf_call stage parameter, not a corpus or
# target change; the legacy prebuilt path cannot apply it.
option(WC3_LEAF_GS_COOKIE
       "Enable leaf_call MSVC /GS guard specialization"
       ON)
if(WC3_LEAF_GS_COOKIE AND NOT WC3_PATCH_PIPELINE)
    message(FATAL_ERROR
        "WC3_LEAF_GS_COOKIE=ON requires WC3_PATCH_PIPELINE=ON")
endif()

# Cache the write-once guest window base once per lifted function.  The pass
# is an optimization, not a new addressing model: the snapshot is taken from
# g_guest_host_base after boot and the pointer arithmetic is unchanged.
# Enabled in the product configuration on 2026-11-21 by explicit user request;
# the PM-19 device A/B is still outstanding, so no speed claim follows from
# the static instruction-count reduction alone.
option(WC3_GUEST_BASE_LOCAL
       "Snapshot the write-once guest window base per lifted function"
       ON)
if(WC3_GUEST_BASE_LOCAL AND NOT WC3_PATCH_PIPELINE)
    message(FATAL_ERROR
        "WC3_GUEST_BASE_LOCAL=ON requires WC3_PATCH_PIPELINE=ON")
endif()

# The inline WC3_DIRECT_CALL_CLEAN frame spends most of its code on the drain
# loop.  One noinline copy per translation unit cuts the game-chunk instruction
# count by 14.86% while keeping the direct callee call.  Enabled in the product
# configuration on 2026-11-21 by explicit user request; the PM-19 device A/B
# is still outstanding.  Standalone consumers of direct_call.h keep the inline
# form unless they define the macro themselves.
option(WC3_OUTLINE_CLEAN_DRAIN
       "Outline the WC3_DIRECT_CALL_CLEAN drain helper"
       ON)
if(WC3_OUTLINE_CLEAN_DRAIN)
    add_compile_definitions(WC3_OUTLINE_CLEAN_DRAIN=1)
endif()

# Per-target clean-call helpers are part of the standard build, not an opt-in
# experiment (owner decision 2026-11-30).  Global scope emits one hidden
# helper body for the whole corpus and the generic fallback covers targets
# that do not justify a dedicated body.  Full-corpus pre-link evidence:
# docs/CLEAN_HELPER_PROGRESS_2026-11-30.md §3.9 (-6 482 688 B of
# .text* + .eh_frame*, -7.76%, 254 improved / 9 unchanged / 0 regressed
# chunks).  PM-19/T1/T2/device A/B runtime evidence is still outstanding and
# is recorded as risk, not as a build switch.
# Remove cached opt-in switches left by older configure trees: a stale
# -DWC3_LEAF_CLEAN_HELPER=OFF must not be able to disable the pass.
foreach(_wc3_clean_opt IN ITEMS
        WC3_LEAF_CLEAN_HELPER
        WC3_LEAF_CLEAN_HELPER_SCOPE
        WC3_LEAF_CLEAN_HELPER_GENERIC)
    unset(${_wc3_clean_opt} CACHE)
endforeach()
set(WC3_LEAF_CLEAN_HELPER 1)
set(WC3_LEAF_CLEAN_HELPER_SCOPE "global")
set(WC3_LEAF_CLEAN_HELPER_GENERIC 1)
set(_wc3_clean_helper_generic 1)
message(STATUS
    "leaf_call clean helper: scope=global, generic=1 (always on, no option)")

# Deferred x87 IE for eligible leaf functions.  The x87_fpsr patch stage
# rewrites the corpus; on arm64 the hot path uses FPSR.IOC instead of per-op
# software NaN classification.  Headless/x86 keeps the exact software path.
option(WC3_X87_FPSR
       "Defer x87 IE to ARM64 FPSR.IOC in eligible leaf functions"
       ON)
if(WC3_X87_FPSR)
    add_compile_definitions(WC3_X87_FPSR=1)
else()
    add_compile_definitions(WC3_X87_FPSR=0)
endif()

# Outlined x87 IE classification for non-FPSR x87-heavy functions.  The
# x87_invalid_outline patch stage runs after x87_fpsr and rewrites only plain
# x87_add/sub/mul/div calls.  Below the site threshold a call would turn a
# small leaf function into a non-leaf one and be a net size regression; the
# measured break-even on the x87-heavy corpus is four sites.
option(WC3_X87_INVALID_OUTLINE
       "Outline x87 IE classification in non-FPSR x87-heavy functions"
       ON)
set(WC3_X87_INVALID_OUTLINE_MIN_SITES "4" CACHE STRING
    "Minimum x87 add/sub/mul/div sites before outlining IE classification")
set_property(CACHE WC3_X87_INVALID_OUTLINE_MIN_SITES
             PROPERTY STRINGS 4 8)

# Optional post-lift parallel raycast.  The pass rewrites exactly one call to
# L_6F749F90 in the generated leaf corpus; it needs a generated corpus, the
# Android app target and the as-built HLE library that owns the runtime pool.
option(WC3_PARALLEL_RAYCAST
    "Rewrite the L_6F749F90 call for deterministic multi-core raycasts" OFF)
if(WC3_PARALLEL_RAYCAST)
    if(NOT WC3_RELIFTED_CORPUS_ROOT)
        message(FATAL_ERROR
            "WC3_PARALLEL_RAYCAST=ON requires WC3_RELIFTED_CORPUS_ROOT; the "
            "prebuilt legacy corpus has no L_6F749F90 call site to rewrite.")
    endif()
    if(NOT WC3_BUILD_APP)
        message(FATAL_ERROR
            "WC3_PARALLEL_RAYCAST=ON is an app profile; set "
            "-DWC3_BUILD_APP=ON.")
    endif()
    if(NOT WC3_WITH_ASBUILT_HLE)
        message(FATAL_ERROR
            "WC3_PARALLEL_RAYCAST=ON requires WC3_WITH_ASBUILT_HLE=ON; the "
            "worker pool is linked into wc3_hle_android.")
    endif()
    message(STATUS
        "parallel_raycast: one L_6F749F90 site, deterministic chunk merge")
endif()

# Function-scope guest GPR locals (eax/ebx/ecx/edx/esi/edi/ebp), the same
# model the accepted esp_local/xmm_local passes use.  The 20 304 -> 18 676 A64
# (-8.02 %, -12.25 % weighted) hot-set figure was measured on the 2026-12-08
# corpus before the SET8L/SET8H/SET16 write-back fix of 2026-12-11; that build
# was semantically wrong and the counts must be re-measured
# (docs/RECOMP_GPR_LOCAL_SEMANTICS_2026-12-11.md).  Enabled in the
# product configuration on 2026-12-11 by explicit user request; T1 difftest and
# PM-19 A/B are still outstanding, so this is an adoption by request, not a
# measured speed claim.  -DWC3_GPR_LOCAL=OFF is the A/B opt-out.  The default
# follows the pipeline: a host T0 configure without the pipeline keeps it OFF
# instead of failing.
set(WC3_GPR_LOCAL_DEFAULT ON)
if(NOT WC3_PATCH_PIPELINE)
    set(WC3_GPR_LOCAL_DEFAULT OFF)
endif()
option(WC3_GPR_LOCAL
       "Promote guest GPRs to function-scope locals with call-boundary flush"
       ${WC3_GPR_LOCAL_DEFAULT})
if(WC3_GPR_LOCAL AND NOT WC3_PATCH_PIPELINE)
    message(FATAL_ERROR
        "WC3_GPR_LOCAL=ON requires WC3_PATCH_PIPELINE=ON")
endif()

# One host pointer per function for the guest frame base: [ebp+disp] accesses
# become a single load/store with an immediate offset instead of forming the
# 32-bit guest address and indexing the window.  Measures 18 676 -> 18 377 A64
# (-299, -1.60 %, -0.95 % weighted) on the gpr_local hot set; needs gpr_local
# (ebp must already be a local).  Enabled in the product configuration on
# 2026-12-11 by the same explicit user request; T1 difftest and PM-19 A/B are
# outstanding, and -DWC3_EBP_HOST=OFF is the A/B opt-out.
set(WC3_EBP_HOST_DEFAULT ON)
if(NOT WC3_PATCH_PIPELINE OR NOT WC3_GPR_LOCAL)
    set(WC3_EBP_HOST_DEFAULT OFF)
endif()
option(WC3_EBP_HOST
       "Keep a host pointer for the guest ebp and rewrite [ebp+disp] accesses"
       ${WC3_EBP_HOST_DEFAULT})
if(WC3_EBP_HOST AND NOT WC3_GPR_LOCAL)
    message(FATAL_ERROR
        "WC3_EBP_HOST=ON requires WC3_GPR_LOCAL=ON")
endif()
if(WC3_EBP_HOST AND NOT WC3_PATCH_PIPELINE)
    message(FATAL_ERROR
        "WC3_EBP_HOST=ON requires WC3_PATCH_PIPELINE=ON")
endif()

# One host pointer per eligible non-ebp guest GPR (eax/ebx/ecx/edx/esi/edi):
# direct [reg+disp] accesses become a single load/store with an immediate
# offset.  A register is selected only when it has at least three direct
# accessor sites and more sites than assignments.  Measures 18 676 -> 17 253
# A64 (-1 423, -7.62 %) on the gpr_local hot set with the C pass; the Python
# prototype measured 17 240.  Needs gpr_local; ebp_host is independent and
# owns ebp.  Enabled in the product configuration on 2026-12-11 by explicit
# user request; T1 difftest and PM-19 A/B are outstanding, so this is an
# adoption by request, not a measured speed claim.  The default follows the
# pipeline: every product configure with gpr_local gets it without an extra
# flag, while a host T0 configure without the pipeline keeps it OFF.
# -DWC3_GPR_HOST=OFF is the A/B opt-out.
set(WC3_GPR_HOST_DEFAULT ON)
if(NOT WC3_PATCH_PIPELINE OR NOT WC3_GPR_LOCAL)
    set(WC3_GPR_HOST_DEFAULT OFF)
endif()
option(WC3_GPR_HOST
       "Keep host pointers for eligible guest GPRs and fold [reg+disp] accesses"
       ${WC3_GPR_HOST_DEFAULT})
if(WC3_GPR_HOST AND NOT WC3_GPR_LOCAL)
    message(FATAL_ERROR
        "WC3_GPR_HOST=ON requires WC3_GPR_LOCAL=ON")
endif()
if(WC3_GPR_HOST AND NOT WC3_PATCH_PIPELINE)
    message(FATAL_ERROR
        "WC3_GPR_HOST=ON requires WC3_PATCH_PIPELINE=ON")
endif()

include("${WC3_ROOT}/cmake/Wc3CompilerCache.cmake")
# O-51/O-52: this must be a directory-level option, before every target that
# can contain a THREAD_LOCAL object (corpus, boot, shim, HLE, platform and the
# DXVK bridge).  Prebuilt vendor archives are inputs; they are not recompiled
# here and keep their own TLS model.
if(ANDROID AND WC3_NATIVE_TLS)
    add_compile_options(-fno-emulated-tls -ftls-model=global-dynamic)
    # ThinLTO re-emits TLS accesses at link time, so the link step needs the
    # same choice as the compile step.  Without it the driver's link-time
    # default turns surviving THREAD_LOCAL objects back into
    # __emutls_get_address calls: the release .so carried 188 of them in
    # product code (guest_ok's range cache and hle_call's g_last_cpu), i.e. a
    # function call per access on the two hottest validators.  The configure
    # audit below reports the product call count, so a regression is visible
    # on the next configure instead of only in a profile.
    add_link_options(-fno-emulated-tls)
    message(STATUS
        "O-52: native ELF TLS enabled (global-dynamic); verify T2 and the "
        "removed __emutls_get_address calls before claiming a speedup.")
endif()
# O-55: this is an opt-in baseline, never the product default.  The corpus
# already sets these flags; this block extends the same release policy to the
# remaining host targets (boot, shim, HLE, legacy and the DXVK bridge).
if(ANDROID AND NOT WC3_HOST_HARDENING AND NOT WC3_DEBUG)
    message(WARNING
        "O-55 host hardening is disabled.  Record PM-22 (so_bytes, "
        "compile_seconds), T0/T1 and the guest-visible delta; do not ship "
        "this configuration without an ADR/BV-10 decision.")
    add_compile_options(
        -fno-stack-protector
        -U_FORTIFY_SOURCE
        -D_FORTIFY_SOURCE=0)
endif()
set(WC3_INCLUDES
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/guest"
    "${WC3_ROOT}/runtime/boot"
    "${WC3_ROOT}/runtime/hle"
    "${WC3_ROOT}/runtime/ipc"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/runtime/platform/android")

add_library(wc3_platform STATIC
    "${WC3_ROOT}/runtime/cpu/guest_host.c"
    "${WC3_ROOT}/runtime/diag/wc3_crash.c"
    "${WC3_ROOT}/runtime/diag/wc3_perf_counters.c"
    "${WC3_ROOT}/runtime/platform/platform.c"
    "${WC3_ROOT}/runtime/platform/android/asset_snapshot.c"
    "${WC3_ROOT}/runtime/platform/android/guest_window_android.c"
    "${WC3_ROOT}/runtime/platform/android/grid_android.c"
    "${WC3_ROOT}/runtime/platform/android/net_android.c"
    "${WC3_ROOT}/runtime/platform/android/platform_android.c"
    "${WC3_ROOT}/runtime/platform/android/thread_affinity.c"
    "${WC3_ROOT}/runtime/platform/android/present_target.c"
    "${WC3_ROOT}/runtime/ipc/direct_touch_event.c"
    "${WC3_ROOT}/runtime/ipc/game_state.c")
target_include_directories(wc3_platform PUBLIC
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/ipc"
    "${WC3_ROOT}/runtime/diag"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/runtime/platform/android"
    "${WC3_ROOT}/third_party/dxvk/shim")
target_compile_definitions(wc3_platform PUBLIC WC3_DEBUG=${WC3_DEBUG_DEFINE})
target_compile_definitions(wc3_platform PRIVATE
    WC3_BUILD_VARIANT=${WC3_BUILD_VARIANT})
if(WC3_PRODUCT_COMPILE_OPTIONS)
    target_compile_options(wc3_platform PRIVATE ${WC3_PRODUCT_COMPILE_OPTIONS})
endif()

add_library(wc3_guest STATIC
    "${WC3_ROOT}/runtime/guest/guest_memory.c"
    "${WC3_ROOT}/runtime/guest/guest_modules.c"
    "${WC3_ROOT}/runtime/guest/gs_cookie_call.c"
    "${WC3_ROOT}/runtime/guest/pe.c")
target_include_directories(wc3_guest PUBLIC ${WC3_INCLUDES})
target_link_libraries(wc3_guest PUBLIC wc3_platform)
if(WC3_PRODUCT_COMPILE_OPTIONS)
    target_compile_options(wc3_guest PRIVATE ${WC3_PRODUCT_COMPILE_OPTIONS})
endif()

if(WC3_BUILD_PLATFORM_TEST)
    add_executable(wc3_platform_test
        "${WC3_ROOT}/tests/platform_android_test.c")
    target_link_libraries(wc3_platform_test PRIVATE wc3_guest wc3_platform
        android log aaudio m)
endif()

if(WC3_BUILD_APP)
    if(NOT GAMEACTIVITY_ROOT)
        message(FATAL_ERROR "GAMEACTIVITY_ROOT must point at the extracted games-activity AAR")
    endif()

    set(GA_INCLUDE "${GAMEACTIVITY_ROOT}/prefab/modules/game-activity_static/include")
    set(GA_ARCHIVE
        "${GAMEACTIVITY_ROOT}/prefab/modules/game-activity_static/libs/android.arm64-v8a/libgame-activity_static.a")
    if(NOT EXISTS "${GA_INCLUDE}")
        message(FATAL_ERROR "GameActivity include directory missing: ${GA_INCLUDE}")
    endif()
    if(NOT EXISTS "${GA_ARCHIVE}")
        message(FATAL_ERROR "GameActivity archive missing: ${GA_ARCHIVE}")
    endif()

    add_library(game_activity_static STATIC IMPORTED)
    set_target_properties(game_activity_static PROPERTIES
        IMPORTED_LOCATION "${GA_ARCHIVE}")
    target_include_directories(game_activity_static INTERFACE "${GA_INCLUDE}")

    # FFmpeg 7.1.1 is the ASP video decoder for campaign movies; the platform
    # MPEG-4 decoder on the target device is Simple Profile only and cannot
    # reorder the B-frames in these AVI files.  Only the arm64-v8a product has
    # a matching vendor build.
    if(NOT ANDROID OR NOT ANDROID_ABI STREQUAL "arm64-v8a")
        message(FATAL_ERROR
            "campaign movie FFmpeg path requires the Android arm64-v8a target")
    endif()
    set(WC3_FFMPEG_ROOT "${WC3_ROOT}/third_party/ffmpeg")
    foreach(_wc3_ffmpeg_lib avformat avcodec swscale avutil)
        set(_wc3_ffmpeg_archive
            "${WC3_FFMPEG_ROOT}/lib/arm64-v8a/lib${_wc3_ffmpeg_lib}.a")
        if(NOT EXISTS "${_wc3_ffmpeg_archive}")
            message(FATAL_ERROR
                "FFmpeg vendor archive missing: ${_wc3_ffmpeg_archive}; "
                "restore third_party/ffmpeg before configuring")
        endif()
        add_library(wc3_ffmpeg_${_wc3_ffmpeg_lib} STATIC IMPORTED)
        set_target_properties(wc3_ffmpeg_${_wc3_ffmpeg_lib} PROPERTIES
            IMPORTED_LOCATION "${_wc3_ffmpeg_archive}")
    endforeach()
    # Winlator C touch engine, vendored under third_party.  It is a pinned
    # third-party input library, not imported build logic: the overlay adapter
    # in runtime/platform/android/controls is the only consumer.  Vendor code
    # keeps its own warnings/strings (R9/VENDOR_MANIFEST.md).
    file(GLOB_RECURSE WC3_WINLATOR_INPUT_SOURCES CONFIGURE_DEPENDS
        "${WC3_ROOT}/third_party/winlator-input/*.c")
    add_library(winlator_input STATIC ${WC3_WINLATOR_INPUT_SOURCES})
    target_include_directories(winlator_input PUBLIC
        "${WC3_ROOT}/third_party/winlator-input")
    target_compile_options(winlator_input PRIVATE -w)
    set_target_properties(winlator_input PROPERTIES
        C_EXTENSIONS ON
        POSITION_INDEPENDENT_CODE ON)

    # Overlay host boundary: profile/view model, software RGBA8 renderer,
    # Android SurfaceView presentation, the input ring/wake/adapter, and the
    # direct-JNI haptics sink.  No guest ABI or legacy header is visible here;
    # the action bridge (runtime/app) is the only file that reaches the shim.
    add_library(wc3_overlay STATIC
        "${WC3_ROOT}/runtime/platform/android/controls/controls.c"
        "${WC3_ROOT}/runtime/platform/android/controls/direct_touch.c"
        "${WC3_ROOT}/runtime/platform/android/controls/haptics_android.c"
        "${WC3_ROOT}/runtime/platform/android/controls/input_adapter.c"
        "${WC3_ROOT}/runtime/platform/android/controls/input_ring.c"
        "${WC3_ROOT}/runtime/platform/android/controls/input_wake.c"
        "${WC3_ROOT}/runtime/platform/android/controls/overlay.c"
        "${WC3_ROOT}/runtime/platform/android/controls/overlay_android.c"
        "${WC3_ROOT}/runtime/platform/android/controls/overlay_canvas.c"
        "${WC3_ROOT}/runtime/platform/android/controls/overlay_profile.c"
        "${WC3_ROOT}/runtime/platform/android/controls/profile_mode.c")
    target_include_directories(wc3_overlay PUBLIC
        "${WC3_ROOT}/runtime/platform/android/controls"
        "${WC3_ROOT}/runtime/ipc"
        "${WC3_ROOT}/runtime/diag"
        "${WC3_ROOT}/third_party/winlator-input")
    target_link_libraries(wc3_overlay PUBLIC winlator_input android log
        jnigraphics m)
    target_compile_definitions(wc3_overlay PUBLIC
        WC3_DEBUG=${WC3_DEBUG_DEFINE})
    # Keep the historical -O2 for release/debug; an experimental -O3 is
    # appended after it and therefore wins only when explicitly requested.
    target_compile_options(wc3_overlay PRIVATE
        -Wall -Wextra -O2 ${WC3_PRODUCT_COMPILE_OPTIONS})
    set_target_properties(wc3_overlay PROPERTIES
        C_EXTENSIONS ON
        POSITION_INDEPENDENT_CODE ON)

    add_library(wc3gameactivity SHARED
        "${WC3_ROOT}/apps/android_gameactivity/src/main/cpp/host_shell.c"
        "${WC3_ROOT}/apps/android_gameactivity/src/main/cpp/movie_ffmpeg.c"
        "${WC3_ROOT}/runtime/diag/wc3_log_tee.c")
    if(_wc3_pgo_lower STREQUAL "generate" OR
       (_wc3_pgo_lower STREQUAL "use" AND
        _wc3_pgo_scope_lower STREQUAL "renderer"))
        # The Android process has no reliable atexit on a force-stop.  This
        # training-only writer snapshots the counters after startup so the
        # final profile-use build can be produced from a real device run.
        # Generate the device path in a header instead of a compile definition:
        # MSYS2 rewrites an absolute /data/... command-line argument to a
        # C:/msys64/... path and strips the C-string quoting, which made the
        # macro expand as an identifier rather than a string literal.
        string(REPLACE "\\" "/" _wc3_pgo_dir_for_c "${WC3_PGO_RAW_DIR}")
        string(REPLACE "\"" "\\\"" _wc3_pgo_dir_for_c
            "${_wc3_pgo_dir_for_c}")
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/wc3_pgo_config.h"
            "/* Generated by CMake for the release training writer. */\n"
            "#pragma once\n"
            "#define WC3_PGO_DIR \"${_wc3_pgo_dir_for_c}\"\n"
            "#define WC3_PGO_INTERVAL_SEC ${WC3_PGO_INTERVAL_SEC}\n")
        target_sources(wc3gameactivity PRIVATE
            "${WC3_ROOT}/apps/android_gameactivity/src/main/cpp/pgo_profile.c")
    endif()
    target_include_directories(wc3gameactivity PRIVATE
        ${WC3_INCLUDES}
        "${WC3_ROOT}/runtime/diag"
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${WC3_ROOT}/runtime/app"
        "${WC3_FFMPEG_ROOT}/include")
    target_compile_definitions(wc3gameactivity PRIVATE
        WC3_BUILD_VARIANT=${WC3_BUILD_VARIANT})
    # Link every FFmpeg archive the movie module uses directly: static link
    # order is avformat -> avcodec -> swscale -> avutil, and an archive that
    # only arrives transitively is easy to miss.
    target_link_libraries(wc3gameactivity PRIVATE
        wc3_platform
        wc3_overlay
        wc3_ffmpeg_avformat
        wc3_ffmpeg_avcodec
        wc3_ffmpeg_swscale
        wc3_ffmpeg_avutil
        -Wl,--whole-archive game_activity_static -Wl,--no-whole-archive
        android log aaudio mediandk m)
    if(NOT WC3_WITH_ASBUILT_HLE)
        target_link_libraries(wc3gameactivity PRIVATE wc3_guest)
    endif()
    target_compile_options(wc3gameactivity PRIVATE
        -fPIC -O2 -Wall -Wextra ${WC3_PRODUCT_COMPILE_OPTIONS})
    target_link_options(wc3gameactivity PRIVATE
        -Wl,-z,max-page-size=16384
        -Wl,-Bsymbolic
        -Wl,-u,JNI_OnLoad
        # The game main thread is pinned to one selected core; Linux makes new
        # threads inherit affinity, so every pthread created by this library
        # (guest, host and vendored DXVK) passes through the host-shell
        # trampoline that restores the process cpuset.
        -Wl,--wrap=pthread_create
        ${WC3_PRODUCT_LINK_OPTIONS})
    if(WC3_DEBUG)
        # Mirror logcat-only diagnostics into the boot log so a user crash
        # report contains the GPU/present/input path, not just the signal
        # handler's register dump.  Release keeps a no-op stub and no wrap.
        target_link_options(wc3gameactivity PRIVATE
            -Wl,--wrap=__android_log_print
            -Wl,--wrap=__android_log_vprint)
    endif()
    if(WC3_PACK_DYN_RELOCS)
        if(NOT ANDROID)
            message(FATAL_ERROR "WC3_PACK_DYN_RELOCS requires the Android toolchain")
        endif()
        if(NOT WC3_PACK_DYN_RELOCS_MODE MATCHES "^(android|relr|android\\+relr)$")
            message(FATAL_ERROR
                "WC3_PACK_DYN_RELOCS_MODE must be android, relr, or android+relr")
        endif()
        # O-43/O-70: keep this opt-in until a T2 run proves bionic API 26
        # loads the selected table and PM-22/GB-5.2 show a benefit over the
        # unpacked image.
        target_link_options(wc3gameactivity PRIVATE
            "-Wl,--pack-dyn-relocs=${WC3_PACK_DYN_RELOCS_MODE}")
    endif()
    if(WC3_ICF)
        # O-64: safe mode is the only supported default for a body that may be
        # reached through the guest dispatcher; --icf=all is an explicit A/B
        # experiment, never a silent product choice.
        target_link_options(wc3gameactivity PRIVATE
            "-Wl,--icf=${WC3_ICF_MODE}")
        if(WC3_ICF_PRINT_SECTIONS)
            target_link_options(wc3gameactivity PRIVATE
                -Wl,--print-icf-sections)
        endif()
    endif()
    set_target_properties(wc3gameactivity PROPERTIES
        OUTPUT_NAME wc3gameactivity
        PREFIX "lib")

    # Transitional first-run link graph: the lifted corpus + the as-built
    # Android HLE, consumed as normal inputs and sharing the registry through
    # runtime/hle/hle_bridge.  The option is ON by default because the product
    # path needs it; a platform-only build can set WC3_WITH_ASBUILT_HLE=OFF.
    if(WC3_WITH_ASBUILT_HLE)
        include("${WC3_ROOT}/cmake/Wc3LegacyBoot.cmake")

        # SoftFloat removal is a product invariant, not a source-review
        # convention.  Check the final shared object after the link so a stale
        # prebuilt object or a vendored archive cannot silently reintroduce it.
        if(CMAKE_NM)
            add_custom_command(TARGET wc3gameactivity POST_BUILD
                COMMAND "${CMAKE_COMMAND}"
                    -DWC3_NM=${CMAKE_NM}
                    -DWC3_SO=$<TARGET_FILE:wc3gameactivity>
                    -P "${WC3_ROOT}/cmake/CheckNoSoftFloat.cmake"
                COMMENT "Auditing the product for SoftFloat symbols"
                VERBATIM)
        endif()
    endif()

    # O-51/O-52: the TLS A/B is meaningful only if the final .so is audited.
    # The target checks symbols, the TLS program header and direct emutls call
    # sites; it runs after the link and fails when WC3_NATIVE_TLS=ON still
    # leaves product emutls references.  Prebuilt vendor archives (GameActivity,
    # DXVK, and the toolchain C++ runtime) carry their own emulated-TLS
    # references; those symbols are classified as vendor by name rather than
    # being mistaken for lifted-corpus code.  The C++ runtime is a static
    # toolchain input, not a WC3 source file.
    if(ANDROID)
        find_program(WC3_AUDIT_TLS_EXE
            NAMES audit_tls audit_tls.exe
            HINTS "${WC3_ROOT}/build/lift-tools"
            NO_DEFAULT_PATH)
        if(NOT WC3_AUDIT_TLS_EXE)
            message(FATAL_ERROR
                "audit_tls.exe missing; run tools/lift/build_tools.ps1 "
                "before configuring")
        endif()
        set(_wc3_tls_expect "emulated")
        if(WC3_NATIVE_TLS)
            set(_wc3_tls_expect "native")
        endif()
        set(_wc3_tls_vendor_archives "${GA_ARCHIVE}")
        if(WC3_WITH_ASBUILT_HLE)
            list(APPEND _wc3_tls_vendor_archives ${WC3_DXVK_ARCHIVES})
        endif()
        if(CMAKE_NM)
            get_filename_component(_wc3_ndk_bin "${CMAKE_NM}" DIRECTORY)
            get_filename_component(_wc3_ndk_prebuilt "${_wc3_ndk_bin}" DIRECTORY)
            if(ANDROID_ABI STREQUAL "arm64-v8a")
                set(_wc3_android_triple "aarch64-linux-android")
            elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
                set(_wc3_android_triple "arm-linux-androideabi")
            elseif(ANDROID_ABI STREQUAL "x86")
                set(_wc3_android_triple "i686-linux-android")
            elseif(ANDROID_ABI STREQUAL "x86_64")
                set(_wc3_android_triple "x86_64-linux-android")
            else()
                set(_wc3_android_triple "")
            endif()
            if(_wc3_android_triple)
                foreach(_wc3_cxx_runtime libc++_static.a libc++abi.a)
                    set(_wc3_archive
                        "${_wc3_ndk_prebuilt}/sysroot/usr/lib/${_wc3_android_triple}/${_wc3_cxx_runtime}")
                    if(NOT EXISTS "${_wc3_archive}")
                        message(FATAL_ERROR
                            "TLS audit vendor archive missing: ${_wc3_archive}")
                    endif()
                    list(APPEND _wc3_tls_vendor_archives "${_wc3_archive}")
                endforeach()
            endif()
        endif()
        set(_wc3_tls_tool_args)
        if(CMAKE_NM)
            list(APPEND _wc3_tls_tool_args --nm "${CMAKE_NM}")
        endif()
        if(CMAKE_READELF)
            list(APPEND _wc3_tls_tool_args --readelf "${CMAKE_READELF}")
        endif()
        if(CMAKE_OBJDUMP)
            list(APPEND _wc3_tls_tool_args --objdump "${CMAKE_OBJDUMP}")
        endif()
        set(_wc3_tls_vendor_args)
        foreach(_wc3_archive IN LISTS _wc3_tls_vendor_archives)
            list(APPEND _wc3_tls_vendor_args
                 --vendor-archive "${_wc3_archive}")
        endforeach()
        add_custom_target(wc3_tls_audit
            COMMAND "${WC3_AUDIT_TLS_EXE}"
                --so "$<TARGET_FILE:wc3gameactivity>"
                --expect ${_wc3_tls_expect}
                --json "${CMAKE_CURRENT_BINARY_DIR}/tls_audit.json"
                ${_wc3_tls_tool_args}
                ${_wc3_tls_vendor_args}
            DEPENDS wc3gameactivity
            COMMENT "Auditing ELF TLS model (${_wc3_tls_expect})"
            VERBATIM)
    endif()
endif()

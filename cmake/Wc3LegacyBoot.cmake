# Transitional first-run link: lifted corpus + as-built HLE.
#
# The lifted C objects and the as-built Android HLE are normal target inputs.
# They are consumed as pinned sources, not as build scripts.  Target modules
# share the registry through runtime/hle/hle_bridge.
#
# Set WC3_WITH_ASBUILT_HLE=OFF for configurations that only build platform
# targets; the product path in this milestone needs the corpus.

if(NOT DEFINED WC3_FLAGS_FAST_PF_AF_DEFINE)
    set(WC3_FLAGS_FAST_PF_AF_DEFINE 0)
endif()

if(WC3_RELIFTED_CORPUS_ROOT)
    set(_wc3_corpus_kind "relifted")
    set(_wc3_save_list_sites 2)
    get_filename_component(WC3_RELIFTED_ROOT_ABS "${WC3_RELIFTED_CORPUS_ROOT}"
                           ABSOLUTE BASE_DIR "${WC3_ROOT}")
    set(WC3_BOOT_LIST "${WC3_RELIFTED_ROOT_ABS}/wc3_all_list.h")
    set(WC3_RELIFTED_MANIFEST "${WC3_RELIFTED_ROOT_ABS}/corpus_manifest.json")
    if(NOT EXISTS "${WC3_BOOT_LIST}")
        message(FATAL_ERROR "relifted corpus list missing: ${WC3_BOOT_LIST}")
    endif()
    if(NOT EXISTS "${WC3_RELIFTED_MANIFEST}")
        message(FATAL_ERROR "relifted corpus manifest missing: ${WC3_RELIFTED_MANIFEST}")
    endif()
    file(READ "${WC3_RELIFTED_MANIFEST}" _wc3_manifest)
    string(JSON _wc3_verdict GET "${_wc3_manifest}" verdict)
    string(JSON _wc3_merged_sha GET "${_wc3_manifest}" merged sha256)
    string(JSON _wc3_merged_entries GET "${_wc3_manifest}" merged entries)
    if(NOT _wc3_verdict STREQUAL "pass")
        message(FATAL_ERROR "relifted corpus manifest verdict is ${_wc3_verdict}, not pass")
    endif()
    file(SHA256 "${WC3_BOOT_LIST}" _wc3_list_sha)
    if(NOT _wc3_list_sha STREQUAL _wc3_merged_sha)
        message(FATAL_ERROR
            "relifted list hash ${_wc3_list_sha} does not match manifest ${_wc3_merged_sha}")
    endif()
    string(JSON _wc3_npref LENGTH "${_wc3_manifest}" merged prefixes)
    set(WC3_RELIFTED_PREFIXES)
    if(_wc3_npref GREATER 0)
        math(EXPR _wc3_last "${_wc3_npref} - 1")
        foreach(_i RANGE 0 ${_wc3_last})
            string(JSON _p GET "${_wc3_manifest}" merged prefixes ${_i})
            list(APPEND WC3_RELIFTED_PREFIXES "${_p}")
        endforeach()
    endif()
    if(NOT WC3_RELIFTED_PREFIXES)
        message(FATAL_ERROR "relifted corpus manifest has no dispatch prefixes")
    endif()
    # ver-IX86-3.dll is downloaded at Battle.net login, but its DllMain and
    # CheckRevision are lifted code.  A corpus built without the 0x354 module
    # makes probe_load_dll call dispatch_unknown(0x3540287F) and abort the
    # process.  The module used to be added out-of-band and was lost by a
    # relift; fail configure instead of building a product that cannot log in
    # (docs/VER_IX86_DLLMAIN_CRASH.md).
    if(NOT "354" IN_LIST WC3_RELIFTED_PREFIXES)
        message(FATAL_ERROR
            "relifted corpus has no 354 prefix: ver-IX86-3 is missing from the "
            "declared lift inputs. Add it to config/corpus.1.27b.json, relift, "
            "and rebuild the corpus (docs/VER_IX86_DLLMAIN_CRASH.md).")
    endif()
    message(STATUS "relifted corpus: ${_wc3_merged_entries} definitions, list sha256 ${_wc3_list_sha}")
else()
    message(FATAL_ERROR
        "the product requires a relifted corpus: configure with "
        "-DWC3_RELIFTED_CORPUS_ROOT=build/corpus-full after relifting with the "
        "SoftFloat x87 lifter.")
endif()
if(NOT ANDROID)
    message(FATAL_ERROR "the product corpus requires the Android toolchain")
endif()

# The legacy boot path uses the C gen_boot_dispatch tool; it has no Python
# dependency.  Keep the boot dispatch generated from the same merged list as
# the relifted corpus.

find_program(WC3_GEN_BOOT_DISPATCH_EXE
    NAMES gen_boot_dispatch gen_boot_dispatch.exe
    HINTS "${WC3_ROOT}/build/lift-tools"
    NO_DEFAULT_PATH)
if(NOT WC3_GEN_BOOT_DISPATCH_EXE)
    message(FATAL_ERROR
        "gen_boot_dispatch.exe missing; run tools/lift/build_tools.ps1 "
        "before configuring")
endif()

set(WC3_BOOT_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/legacy_boot_generated")
set(WC3_BOOT_DISPATCH_LIST "${WC3_BOOT_GEN_DIR}/boot_dispatch_list.h")
# O-24/O-53: the dispatcher map is published as a generated constant instead
# of being rebuilt at every startup.  Both headers come from the same tool run;
# the map stores guest VAs and function pointers directly, so there are no
# g_lift indices that could drift from the generated list.
set(WC3_BOOT_DISPATCH_HASH "${WC3_BOOT_GEN_DIR}/boot_dispatch_hash.h")
file(MAKE_DIRECTORY "${WC3_BOOT_GEN_DIR}")

set(_wc3_prefix_args)
set(_wc3_expect_args)
foreach(_p IN LISTS WC3_RELIFTED_PREFIXES)
    list(APPEND _wc3_prefix_args --prefix "${_p}")
endforeach()
list(APPEND _wc3_expect_args --expect-count "${_wc3_merged_entries}")

add_custom_command(
    OUTPUT
        "${WC3_BOOT_DISPATCH_LIST}"
        "${WC3_BOOT_DISPATCH_HASH}"
    COMMAND "${WC3_GEN_BOOT_DISPATCH_EXE}"
            --list "${WC3_BOOT_LIST}"
            --out "${WC3_BOOT_DISPATCH_LIST}"
            --hash-out "${WC3_BOOT_DISPATCH_HASH}"
            ${_wc3_prefix_args}
            ${_wc3_expect_args}
    DEPENDS
        "${WC3_GEN_BOOT_DISPATCH_EXE}"
        "${WC3_BOOT_LIST}"
    COMMENT "Generating boot dispatcher VA list and hash table"
    VERBATIM)
add_custom_target(wc3_boot_dispatch_gen
    DEPENDS "${WC3_BOOT_DISPATCH_LIST}" "${WC3_BOOT_DISPATCH_HASH}")

# --- exact x87 arithmetic (Berkeley SoftFloat extF80) ---------------------
# The x87 register file and every arithmetic helper use SoftFloat's 80-bit
# implementation.  Keep the source set pinned to the 302-object manifest; the
# product does not silently fall back to a host double or a prebuilt archive.
set(_wc3_softfloat_manifest
    "${WC3_ROOT}/third_party/softfloat/android_sources.txt")
if(NOT EXISTS "${_wc3_softfloat_manifest}")
    message(FATAL_ERROR
        "SoftFloat source manifest missing: ${_wc3_softfloat_manifest}")
endif()
file(STRINGS "${_wc3_softfloat_manifest}" _wc3_softfloat_rel)
set(_wc3_softfloat_sources)
foreach(_rel IN LISTS _wc3_softfloat_rel)
    string(STRIP "${_rel}" _rel)
    if(_rel STREQUAL "" OR _rel MATCHES "^#")
        continue()
    endif()
    string(REPLACE "\\" "/" _rel "${_rel}")
    list(APPEND _wc3_softfloat_sources
        "${WC3_ROOT}/third_party/softfloat/${_rel}")
endforeach()
list(LENGTH _wc3_softfloat_sources _wc3_softfloat_count)
if(NOT _wc3_softfloat_count EQUAL 302)
    message(FATAL_ERROR
        "SoftFloat manifest has ${_wc3_softfloat_count} sources, expected 302")
endif()
add_library(wc3_softfloat STATIC ${_wc3_softfloat_sources})
target_include_directories(wc3_softfloat PUBLIC
    "${WC3_ROOT}/third_party/softfloat"
    "${WC3_ROOT}/third_party/softfloat/source/include"
    "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
target_compile_definitions(wc3_softfloat PUBLIC
    SOFTFLOAT_FAST_INT64
    LITTLEENDIAN
    THREAD_LOCAL=_Thread_local)
target_compile_options(wc3_softfloat PRIVATE
    -O2
    -fno-strict-aliasing
    -fwrapv
    -ffp-contract=off
    -Wno-unused-parameter)
set_target_properties(wc3_softfloat PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

# --- target-side boot code ------------------------------------------------
add_library(wc3_boot STATIC
    "${WC3_ROOT}/runtime/boot/app_boot.c"
    "${WC3_ROOT}/runtime/boot/dispatch_boot.c"
    "${WC3_ROOT}/runtime/boot/init_array_probe.c"
    "${WC3_ROOT}/runtime/cpu/dyn_x86.c"
    "${WC3_ROOT}/runtime/diag/wc3_lock_trace.c")
add_dependencies(wc3_boot wc3_boot_dispatch_gen)
target_include_directories(wc3_boot PRIVATE
    "${WC3_BOOT_GEN_DIR}"
    "${WC3_ROOT}/runtime/diag"
    "${WC3_ROOT}/runtime/hle"
    "${WC3_ROOT}/runtime/hle/msvcr80/convert"
    "${WC3_ROOT}/runtime/hle/msvcr80/crt"
    "${WC3_ROOT}/runtime/hle/msvcr80/error"
    "${WC3_ROOT}/runtime/hle/msvcr80/file"
    "${WC3_ROOT}/runtime/hle/msvcr80/stdio"
    "${WC3_ROOT}/runtime/hle/msvcr80/heap"
    "${WC3_ROOT}/runtime/hle/msvcr80/math"
    "${WC3_ROOT}/runtime/hle/msvcr80/rand"
    "${WC3_ROOT}/runtime/hle/msvcr80/secure"
    "${WC3_ROOT}/runtime/hle/msvcr80/sort"
    "${WC3_ROOT}/runtime/hle/msvcr80/string"
    "${WC3_ROOT}/runtime/hle/msvcr80/time"
    "${WC3_ROOT}/runtime/hle/win32/advapi32/registry"
    "${WC3_ROOT}/runtime/hle/win32/comctl32/imagelist"
    "${WC3_ROOT}/runtime/hle/win32/shell32/dragdrop"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/dc"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/device"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/objects"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/palette"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/memory"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/file"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/process"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/resource"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/string"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/time"
    "${WC3_ROOT}/runtime/hle/win32/user32/display"
    "${WC3_ROOT}/runtime/hle/win32/user32/menu"
    "${WC3_ROOT}/runtime/hle/win32/user32/scroll"
    "${WC3_ROOT}/runtime/hle/win32/user32/user_object"
    "${WC3_ROOT}/runtime/hle/win32/user32/window"
    "${WC3_ROOT}/runtime/hle/win32/user32/window_facts"
    "${WC3_ROOT}/runtime/hle/win32/winmm"
    "${WC3_ROOT}/runtime/hle/win32/dsound"
    "${WC3_ROOT}/runtime/hle/win32/ole32"
    "${WC3_ROOT}/runtime/hle/win32/ws2_32"
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/guest"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/runtime/platform/android"
    "${WC3_ROOT}/third_party/softfloat"
    "${WC3_ROOT}/third_party/softfloat/source/include"
    "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
target_compile_definitions(wc3_boot PRIVATE
    GVA_DELTA=0
    WC3_FLAGS_FAST_PF_AF=${WC3_FLAGS_FAST_PF_AF_DEFINE}
    WC3_BUILD_VARIANT=${WC3_BUILD_VARIANT})
if(WC3_DEBUG)
    target_compile_definitions(wc3_boot PRIVATE WC3_DEBUG=1)
endif()
target_compile_options(wc3_boot PRIVATE
    -fno-strict-aliasing
    -fwrapv
    -ffp-contract=off
    -Wno-unused-parameter
    -Wno-sign-compare)
set_target_properties(wc3_boot PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- registry bridge shared by target HLE modules --------------------------
add_library(wc3_hle_bridge STATIC
    "${WC3_ROOT}/runtime/hle/hle_bridge.c"
    "${WC3_ROOT}/runtime/hle/abi/hle_abi.c")
target_include_directories(wc3_hle_bridge PRIVATE
    "${WC3_ROOT}/runtime/hle"
    "${WC3_ROOT}/runtime/hle/abi"
    "${WC3_ROOT}/runtime/hle/android"
    "${WC3_ROOT}/runtime/diag"
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/guest"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/third_party/softfloat"
    "${WC3_ROOT}/third_party/softfloat/source/include"
    "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
target_compile_definitions(wc3_hle_bridge PRIVATE
    WC3_DEBUG=${WC3_DEBUG_DEFINE})
target_compile_options(wc3_hle_bridge PRIVATE
    -fno-strict-aliasing
    -fwrapv
    -ffp-contract=off
    -Wno-unused-parameter
    -U_FORTIFY_SOURCE
    -D_FORTIFY_SOURCE=0)
set_target_properties(wc3_hle_bridge PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- optional W3L/PvPGN/rubattle compat helpers ----------------------------
# Not HLE and not part of the exact baseline: this library exists only when
# WC3_W3L_COMPAT=ON, and the generated corpus calls it through the LiftPass.
if(WC3_W3L_COMPAT)
    add_library(wc3_compat STATIC
        "${WC3_ROOT}/runtime/compat/w3l_compat.c")
    target_include_directories(wc3_compat PRIVATE
        "${WC3_ROOT}/runtime/compat"
        "${WC3_ROOT}/runtime/cpu"
        "${WC3_ROOT}/runtime/guest"
        "${WC3_ROOT}/third_party/softfloat"
        "${WC3_ROOT}/third_party/softfloat/source/include"
        "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
    target_compile_definitions(wc3_compat PRIVATE
        GVA_DELTA=0
        WC3_W3L_LATENCY=${WC3_W3L_LATENCY}
        WC3_DEBUG=${WC3_DEBUG_DEFINE})
    target_compile_options(wc3_compat PRIVATE
        -fno-strict-aliasing
        -fwrapv
        -ffp-contract=off
        -Wno-unused-parameter
        -Wno-sign-compare
        -U_FORTIFY_SOURCE
        -D_FORTIFY_SOURCE=0)
    set_target_properties(wc3_compat PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# --- optional selection helpers -------------------------------------------
# Gameplay/UI code, not HLE: this library exists only when
# WC3_SELECTION=ON, and the generated corpus calls it through the
# selection LiftPass.  The runtime cap is 12/24/40; the corpus structure is
# the fixed 40-entry layout.  The exact baseline and the headless DUT keep the
# original 12-unit cap and the 6x2 grid.
if(WC3_SELECTION)
    add_library(wc3_selection STATIC
        "${WC3_ROOT}/runtime/features/selection.c")
    target_include_directories(wc3_selection PRIVATE
        "${WC3_ROOT}/runtime/features"
        "${WC3_ROOT}/runtime/cpu"
        "${WC3_ROOT}/runtime/guest"
        "${WC3_ROOT}/runtime/diag"
        "${WC3_ROOT}/third_party/softfloat"
        "${WC3_ROOT}/third_party/softfloat/source/include"
        "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
    target_compile_definitions(wc3_selection PRIVATE
        GVA_DELTA=0
        WC3_DEBUG=${WC3_DEBUG_DEFINE})
    target_compile_options(wc3_selection PRIVATE
        -fno-strict-aliasing
        -fwrapv
        -ffp-contract=off
        -Wno-unused-parameter
        -Wno-sign-compare
        -U_FORTIFY_SOURCE
        -D_FORTIFY_SOURCE=0)
    set_target_properties(wc3_selection PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# --- target HLE modules (M5 migration, H6.2 order) -------------------------
# Each module is a normal target translation unit: no as-built headers, OS
# services only through Wc3Platform, and registration over the shared table
# through the bridge.
add_library(wc3_hle_modules STATIC
    "${WC3_ROOT}/runtime/hle/msvcr80/convert/convert_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/crt/crt_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/error/strerror_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/file/file_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/stdio/stdio_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/heap/heap_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/math/math_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/rand/rand_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/secure/secure_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/sort/sort_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/string/string_hle.c"
    "${WC3_ROOT}/runtime/hle/msvcr80/time/crt_time_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/advapi32/registry/registry_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/comctl32/imagelist/imagelist_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/shell32/dragdrop/dragdrop_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/dc/gdi_dc_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/device/gdi_device_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/objects/gdi_obj_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/palette/gdi_palette_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/memory/memory_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/file/kernel32_file_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/process/process_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/process/system_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/resource/resource_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/string/string_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/time/time_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/user32/display/display_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/user32/menu/menu_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/user32/scroll/scroll_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/user32/user_object/user_object_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/user32/window/window_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/user32/window_facts/window_facts_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/winmm/mss_timer_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/winmm/winmm_guard_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/dsound/dsound_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/ole32/ole32_hle.c"
    "${WC3_ROOT}/runtime/hle/win32/ws2_32/ws2_32_hle.c")

# DirectSound audio architecture: DirectSound is the only transport.
# mss_timer_hle keeps Mss32's USER32 mixer timer alive; winmm_guard_hle
# makes the frozen waveOut imports explicit no-driver rows; the as-built
# waveOut sink is gone.
# All diagnostics in these slices are WC3_DEBUG-gated.

target_include_directories(wc3_hle_modules PRIVATE
    "${WC3_ROOT}/runtime/hle"
    "${WC3_ROOT}/runtime/diag"
    "${WC3_ROOT}/runtime/hle/msvcr80/convert"
    "${WC3_ROOT}/runtime/hle/msvcr80/crt"
    "${WC3_ROOT}/runtime/hle/msvcr80/error"
    "${WC3_ROOT}/runtime/hle/msvcr80/file"
    "${WC3_ROOT}/runtime/hle/msvcr80/stdio"
    "${WC3_ROOT}/runtime/hle/msvcr80/heap"
    "${WC3_ROOT}/runtime/hle/msvcr80/math"
    "${WC3_ROOT}/runtime/hle/msvcr80/rand"
    "${WC3_ROOT}/runtime/hle/msvcr80/secure"
    "${WC3_ROOT}/runtime/hle/msvcr80/sort"
    "${WC3_ROOT}/runtime/hle/msvcr80/string"
    "${WC3_ROOT}/runtime/hle/msvcr80/time"
    "${WC3_ROOT}/runtime/hle/win32/advapi32/registry"
    "${WC3_ROOT}/runtime/hle/win32/comctl32/imagelist"
    "${WC3_ROOT}/runtime/hle/win32/shell32/dragdrop"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/dc"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/device"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/objects"
    "${WC3_ROOT}/runtime/hle/win32/gdi32/palette"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/memory"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/file"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/process"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/resource"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/string"
    "${WC3_ROOT}/runtime/hle/win32/kernel32/time"
    "${WC3_ROOT}/runtime/hle/win32/user32/display"
    "${WC3_ROOT}/runtime/hle/win32/user32/menu"
    "${WC3_ROOT}/runtime/hle/win32/user32/scroll"
    "${WC3_ROOT}/runtime/hle/win32/user32/user_object"
    "${WC3_ROOT}/runtime/hle/win32/user32/window"
    "${WC3_ROOT}/runtime/hle/win32/user32/window_facts"
    "${WC3_ROOT}/runtime/hle/win32/winmm"
    "${WC3_ROOT}/runtime/hle/win32/dsound"
    "${WC3_ROOT}/runtime/hle/win32/ole32"
    "${WC3_ROOT}/runtime/hle/win32/ws2_32"
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/guest"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/third_party/softfloat"
    "${WC3_ROOT}/third_party/softfloat/source/include"
    "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
target_compile_definitions(wc3_hle_modules PRIVATE
    GVA_DELTA=0
    WC3_FLAGS_FAST_PF_AF=${WC3_FLAGS_FAST_PF_AF_DEFINE}
    WC3_BUILD_VARIANT=${WC3_BUILD_VARIANT})
if(WC3_DEBUG)
    target_compile_definitions(wc3_hle_modules PRIVATE WC3_DEBUG=1)
endif()
if(WC3_W3L_COMPAT AND WC3_W3L_PROFILE STREQUAL "rubattle")
    target_compile_definitions(wc3_hle_modules PRIVATE
        WC3_W3L_GATEWAY_RUBATTLE=1)
endif()
target_compile_options(wc3_hle_modules PRIVATE
    -fno-strict-aliasing
    -fwrapv
    -ffp-contract=off
    -Wno-unused-parameter
    -Wno-sign-compare)
target_link_libraries(wc3_hle_modules PUBLIC wc3_hle_bridge wc3_platform)
set_target_properties(wc3_hle_modules PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- as-built Android HLE (normal target inputs) --------------------------
add_library(wc3_hle_android STATIC
    "${WC3_ROOT}/runtime/hle/android/boot_probe.c"
    "${WC3_ROOT}/runtime/hle/android/hle_android.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_camera_pan.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_camera_scroll.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_grid.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_hero.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_inventory.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_command.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_portrait.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_field.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_minimap.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_rects.c"
    "${WC3_ROOT}/runtime/hle/android/direct_touch/hle_direct_touch_trace.c"
    "${WC3_ROOT}/runtime/hle/android/pe32.c"
    "${WC3_ROOT}/runtime/hle/android/guest_image.c"
    "${WC3_ROOT}/runtime/hle/android/guest_mem.c"
    "${WC3_ROOT}/runtime/hle/android/guest_heap.c"
    "${WC3_ROOT}/runtime/hle/android/cs_table.c"
    "${WC3_ROOT}/runtime/hle/android/hle_cursor127.c"
    "${WC3_ROOT}/runtime/hle/android/hle_widescreen127.c"
    "${WC3_ROOT}/runtime/hle/android/parallel_raycast.c")
target_include_directories(wc3_hle_android PRIVATE
    "${WC3_ROOT}/runtime/hle/android"
    "${WC3_ROOT}/runtime/diag"
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/guest"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/third_party/softfloat"
    "${WC3_ROOT}/third_party/softfloat/source/include"
    "${WC3_ROOT}/third_party/softfloat/source/8086-SSE")
# guest_image.c and the D3D9 thin bridge publish committed ranges to the one
# validator in wc3_guest; this archive has no range table of its own.
target_link_libraries(wc3_hle_android PUBLIC wc3_platform wc3_guest)
target_compile_definitions(wc3_hle_android PRIVATE
    GVA_DELTA=0
    WC3_FLAGS_FAST_PF_AF=${WC3_FLAGS_FAST_PF_AF_DEFINE}
    WC3_NO_MAIN=1
    WC3_BUILD_VARIANT=${WC3_BUILD_VARIANT})
if(WC3_DEBUG)
    target_compile_definitions(wc3_hle_android PRIVATE WC3_DEBUG=1)
endif()
if(WC3_W3L_COMPAT AND WC3_W3L_PROFILE STREQUAL "rubattle")
    target_compile_definitions(wc3_hle_android PRIVATE
        WC3_W3L_GATEWAY_RUBATTLE=1)
endif()
target_compile_options(wc3_hle_android PRIVATE
    -fno-strict-aliasing
    -fwrapv
    -ffp-contract=off
    -Wno-unused-parameter
    -Wno-sign-compare
    -U_FORTIFY_SOURCE
    -D_FORTIFY_SOURCE=0)
set_target_properties(wc3_hle_android PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- thin D3D9 bridge: source-built guest COM surface ----------------------
# The guest COM surface, the lock layer and the generated dispatcher are all
# compiled from target-owned sources.  The dispatcher used to be the pinned
# hle_d3d9_thin_gen.o; that object contains its own copy of thin_arg() with a
# raw guest-stack dereference, which cannot work once guest memory lives in the
# host window.  d3d9_thin_gen.cpp is the upstream generated source, rebuilt
# here against this tree's thin_arg() (rd32g).  It calls the source-built
# thin_after_out()/thin_hw_call() below, so the leak and OOM fixes apply to
# every generated method.  ThinGuestObj, ThinObj, ThinSlot and the mangled
# thin_lock_* signatures stay compatible with the frozen guest ABI; this is a
# source port, not a new ABI.
add_library(wc3_hle_d3d9 OBJECT
    "${WC3_ROOT}/runtime/hle/d3d9/d3d9_thin.cpp"
    "${WC3_ROOT}/runtime/hle/d3d9/d3d9_thin_lock.cpp"
    "${WC3_ROOT}/runtime/hle/d3d9/d3d9_thin_gen.cpp"
    "${WC3_ROOT}/runtime/hle/d3d9/d3d9_thin_gen_hw.cpp"
    "${WC3_ROOT}/runtime/hle/d3d9/layer_aa.cpp")
target_include_directories(wc3_hle_d3d9 PRIVATE
    "${WC3_ROOT}/runtime/hle/d3d9"
    "${WC3_ROOT}/runtime/hle/android"
    "${WC3_ROOT}/runtime/diag"
    "${WC3_ROOT}/runtime/cpu"
    "${WC3_ROOT}/runtime/guest"
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/third_party/softfloat"
    "${WC3_ROOT}/third_party/softfloat/source/include"
    "${WC3_ROOT}/third_party/softfloat/source/8086-SSE"
    "${WC3_ROOT}/third_party/dxvk/shim"
    "${WC3_ROOT}/third_party/dxvk/3.1.1/include/native/directx")
target_compile_features(wc3_hle_d3d9 PRIVATE cxx_std_17)
target_compile_definitions(wc3_hle_d3d9 PRIVATE
    WC3_DEBUG=${WC3_DEBUG_DEFINE}
    WC3_THIN_SKIP_WRITEONLY_COPYIN=${WC3_THIN_SKIP_WRITEONLY_COPYIN_DEFINE}
    NOMINMAX
    _WIN32_WINNT=0xa00)
target_compile_options(wc3_hle_d3d9 PRIVATE
    -fdeclspec
    -fno-strict-aliasing
    -fwrapv
    -ffp-contract=off
    -Wno-unused-parameter
    -Wno-sign-compare
    -U_FORTIFY_SOURCE
    -D_FORTIFY_SOURCE=0)
# This target used to add -fshort-wchar and, under WC3_LTO=THIN, -fno-lto.
# -fshort-wchar exists for Windows wchar_t ABI compatibility, but none of
# the four translation units uses wchar_t, WCHAR, L"" or a W-suffixed entry
# point, and every sizeof() it marshals is a D3D struct with no WCHAR field.
# Keeping it only diverged the wchar_size module flag (2 against the product
# default of 4) and forced these objects out of ThinLTO: the bridge kept its
# cross-TU calls native while the rest of the product was optimized, so
# hle_entry, thin_arg and the wr32g layer stayed real frames on the D3D9
# call path.  With the flag gone the module flags match and this target takes
# part in the same ThinLTO link as the corpus and the C HLE.
set_target_properties(wc3_hle_d3d9 PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- DXVK entry point ------------------------------------------------------
# Target-owned shim.  The system Vulkan loader is the default; a user-installed
# ADPkg driver is opened by vulkan_driver_android.c through libadrenotools and
# only its vkGetInstanceProcAddr is handed to the two DXVK copies.
find_program(WC3_PYTHON3 NAMES python3 python py)
if(NOT WC3_PYTHON3)
    message(FATAL_ERROR "python3 is required to generate the AA lookup tables")
endif()
set(_wc3_aa_luts_c "${CMAKE_CURRENT_BINARY_DIR}/generated/aa_shaders_luts.c")
add_custom_command(
    OUTPUT "${_wc3_aa_luts_c}"
    COMMAND "${WC3_PYTHON3}" "${WC3_ROOT}/tools/gen_aa_shaders.py"
            --luts-c "${_wc3_aa_luts_c}"
    DEPENDS
        "${WC3_ROOT}/tools/gen_aa_shaders.py"
        "${WC3_ROOT}/runtime/gfx/android/shaders/smaa_area_rgba.bin"
        "${WC3_ROOT}/runtime/gfx/android/shaders/smaa_search_rgba.bin"
    COMMENT "Generating AA SMAA lookup-table source"
    VERBATIM)
add_library(wc3_dxvk_entry STATIC
    "${WC3_ROOT}/runtime/gfx/android/dxvk_entry.cpp"
    "${WC3_ROOT}/runtime/gfx/android/dxvk_trace.cpp"
    "${WC3_ROOT}/runtime/gfx/android/present_aa.cpp"
    "${WC3_ROOT}/runtime/gfx/android/present_grid.cpp"
    "${WC3_ROOT}/runtime/gfx/android/present_pass.cpp"
    "${_wc3_aa_luts_c}")
target_include_directories(wc3_dxvk_entry PRIVATE
    "${WC3_ROOT}/runtime/platform"
    "${WC3_ROOT}/runtime/platform/android"
    "${WC3_ROOT}/runtime/diag")
target_compile_features(wc3_dxvk_entry PRIVATE cxx_std_17)
target_compile_definitions(wc3_dxvk_entry PRIVATE
    WC3_DEBUG=${WC3_DEBUG_DEFINE})
target_compile_options(wc3_dxvk_entry PRIVATE
    -fno-strict-aliasing
    -U_FORTIFY_SOURCE
    -D_FORTIFY_SOURCE=0)
# The present pass creates surfaces on ANativeWindow objects, so only this
# translation unit needs Vulkan's Android platform declarations.  Keeping the
# define local stops the Win32 shim and trace units from seeing them.
set_source_files_properties("${WC3_ROOT}/runtime/gfx/android/present_pass.cpp"
    PROPERTIES COMPILE_DEFINITIONS "VK_USE_PLATFORM_ANDROID_KHR=1")
set_target_properties(wc3_dxvk_entry PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Apply the release code-generation profile to every first-party
# product target, not only to the final DSO.  The exactness flags above
# (-fno-strict-aliasing, -fwrapv, -ffp-contract=off) stay in effect; the
# profile only appends optimization/visibility options.  Vendor archives and
# prebuilt inputs are deliberately excluded.
if(WC3_PRODUCT_COMPILE_OPTIONS)
    foreach(_wc3_opt_target IN ITEMS
            wc3_boot
            wc3_hle_bridge
            wc3_compat
            wc3_selection
            wc3_hle_modules
            wc3_hle_android
            wc3_hle_d3d9
            wc3_dxvk_entry)
        if(TARGET ${_wc3_opt_target})
            target_compile_options(${_wc3_opt_target} PRIVATE
                ${WC3_PRODUCT_COMPILE_OPTIONS})
        endif()
    endforeach()
endif()

# --- libadrenotools / liblinkernsbypass ------------------------------------
# BSD-2-Clause vendor inputs for ADR-036.  Two provenances are accepted:
# the historical pinned legacy build and a source build from the commits in
# third_party/libadrenotools/VENDOR_COMMIT (tools/android/build_adrenotools.sh).
# The second set is what a Termux/Linux host uses; the first keeps an existing
# pinned legacy tree valid without silently changing its bytes.
# third_party/VENDOR_MANIFEST.md records the licence and source evidence.
set(WC3_ADRENOTOOLS_DIR
    "${WC3_LEGACY_ROOT}/build/android-shared/adrenotools"
    CACHE PATH "Directory with libadrenotools.a / liblinkernsbypass.a")
set(WC3_ADRENOTOOLS_ARCHIVE "${WC3_ADRENOTOOLS_DIR}/libadrenotools.a")
set(WC3_LINKERNSBYPASS_ARCHIVE
    "${WC3_ADRENOTOOLS_DIR}/liblinkernsbypass.a")
set(WC3_ADRENOTOOLS_HASHES
    "libadrenotools.a=22d71eb19343af4a0a524c860b7caf258a7b92fdb1cd71c2eb44d49a91a69f1d,45e4cc2d2cf6ef29f1e96b9565983ca47c4afcec1a16c0ad782bd63cf91be73e"
    "liblinkernsbypass.a=91a5893282ce4839e887e35e8726c2e5c6436c9e8192031039339abd968222fc,36c16f6a23c97d7aa33010ece92d6b5eda1a8b6f43782c0c7206a9153882622e")
# A source build can produce host-dependent archive bytes.  build_adrenotools.sh
# records the two source commits and the produced hashes in source-build.json;
# this opt-in trusts that manifest only after rechecking the commits against
# VENDOR_COMMIT.  Legacy pinned archives stay on the fixed list above.
option(WC3_ADRENOTOOLS_TRUST_MANIFEST
    "Accept archive hashes from the source-build.json generated from VENDOR_COMMIT"
    OFF)
if(WC3_ADRENOTOOLS_TRUST_MANIFEST)
    set(_manifest "${WC3_ADRENOTOOLS_DIR}/source-build.json")
    if(NOT EXISTS "${_manifest}")
        message(FATAL_ERROR "adrenotools manifest missing: ${_manifest}")
    endif()
    file(READ "${_manifest}" _manifest_text)
    string(JSON _manifest_schema GET "${_manifest_text}" schema)
    if(NOT _manifest_schema EQUAL 1)
        message(FATAL_ERROR "unsupported adrenotools manifest schema: ${_manifest_schema}")
    endif()
    file(STRINGS "${WC3_ROOT}/third_party/libadrenotools/VENDOR_COMMIT" _pin_lines)
    set(_pin_adrenotools "")
    set(_pin_linker "")
    foreach(_line IN LISTS _pin_lines)
        if(_line MATCHES "^libadrenotools +[^ ]+ +([0-9a-f]+)$")
            set(_pin_adrenotools "${CMAKE_MATCH_1}")
        elseif(_line MATCHES "^liblinkernsbypass +[^ ]+ +([0-9a-f]+)$")
            set(_pin_linker "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    string(JSON _adrenotools_commit GET "${_manifest_text}" libadrenotools_commit)
    string(JSON _linker_commit GET "${_manifest_text}" liblinkernsbypass_commit)
    if(NOT _adrenotools_commit STREQUAL _pin_adrenotools OR
       NOT _linker_commit STREQUAL _pin_linker)
        message(FATAL_ERROR
            "source-build.json commits do not match VENDOR_COMMIT")
    endif()
    string(JSON _main_hash GET "${_manifest_text}" archives "libadrenotools.a")
    string(JSON _linker_hash GET "${_manifest_text}" archives "liblinkernsbypass.a")
    set(WC3_ADRENOTOOLS_HASHES
        "libadrenotools.a=${_main_hash}"
        "liblinkernsbypass.a=${_linker_hash}")
endif()
foreach(_entry IN LISTS WC3_ADRENOTOOLS_HASHES)
    string(REPLACE "=" ";" _pair "${_entry}")
    list(GET _pair 0 _name)
    list(GET _pair 1 _spec)
    string(REPLACE "," ";" _expected "${_spec}")
    set(_path "${WC3_ADRENOTOOLS_DIR}/${_name}")
    if(NOT EXISTS "${_path}")
        message(FATAL_ERROR "adrenotools input missing: ${_path}")
    endif()
    file(SHA256 "${_path}" _actual)
    if(NOT _actual IN_LIST _expected)
        message(FATAL_ERROR
            "adrenotools input ${_name} sha256 ${_actual} is not an accepted "
            "pinned/source-built hash (${_spec})")
    endif()
endforeach()

add_library(wc3_adrenotools STATIC IMPORTED)
set_target_properties(wc3_adrenotools PROPERTIES
    IMPORTED_LOCATION "${WC3_ADRENOTOOLS_ARCHIVE}")
add_library(wc3_linkernsbypass STATIC IMPORTED)
set_target_properties(wc3_linkernsbypass PROPERTIES
    IMPORTED_LOCATION "${WC3_LINKERNSBYPASS_ARCHIVE}")

# --- lifted corpus and the thin D3D9 -> DXVK bridge ------------------------
set(WC3_CORPUS_LIBS)
include("${WC3_ROOT}/cmake/Wc3ReliftedCorpus.cmake")
list(APPEND WC3_CORPUS_LIBS wc3_corpus_relifted)
# The relifted corpus is source-built, so it has no prebuilt object list.
set(WC3_CORPUS_OBJECTS)

# V10/T2-save: the overlapped-file and thread-handle fixes are part of the
# product, not an experiment.  A source revert used to reach an APK silently;
# fail configure instead.  This is a presence guard, not a semantic proof: T2
# remains the behavioral gate.
set(_wc3_hle_source "${WC3_ROOT}/runtime/hle/android/hle_android.c")
if(NOT EXISTS "${_wc3_hle_source}")
    message(FATAL_ERROR "as-built HLE source missing: ${_wc3_hle_source}")
endif()
file(READ "${_wc3_hle_source}" _wc3_hle_text)
# The source is split into same-translation-unit parts to satisfy R4.  The
# guard reads the whole translation unit, not only the include list.
file(GLOB _wc3_hle_parts
     "${WC3_ROOT}/runtime/hle/android/hle_android_part*.h")
foreach(_wc3_hle_part ${_wc3_hle_parts})
    file(READ "${_wc3_hle_part}" _wc3_hle_part_text)
    string(APPEND _wc3_hle_text "\n${_wc3_hle_part_text}")
endforeach()
foreach(_need
        "h_ov_offset"
        "pwrite("
        "guest_thread_get(h)"
        "guest_thread_is_done")
    string(FIND "${_wc3_hle_text}" "${_need}" _wc3_need_pos)
    if(_wc3_need_pos EQUAL -1)
        message(FATAL_ERROR
            "required save-I/O fix is missing from ${_wc3_hle_source}: "
            "text '${_need}' not found")
    endif()
endforeach()

# The DXVK archives are built from the vendored sources in third_party/dxvk
# by tools/android/build_dxvk.ps1.  The old tree supplies no DXVK binary: these
# archives are target build products, not pinned inputs.  The debug variant
# differs because the Win32 shim carries WC3_DEBUG_GRAPHICS.
if(WC3_DEBUG)
    set(_wc3_dxvk_variant debug)
else()
    set(_wc3_dxvk_variant release)
endif()
set(WC3_DXVK_DIR
    "${WC3_ROOT}/build/android/dxvk/${_wc3_dxvk_variant}"
    CACHE PATH "Directory containing the source-built isolated DXVK archives")
set(WC3_DXVK_ARCHIVES
    "${WC3_DXVK_DIR}/libdxvk1_iso.a"
    "${WC3_DXVK_DIR}/libdxvk3_iso.a"
    "${WC3_DXVK_DIR}/libdxvkll_iso.a")

foreach(_required
        ${WC3_CORPUS_OBJECTS} ${WC3_DXVK_ARCHIVES})
    if(NOT EXISTS "${_required}")
        message(FATAL_ERROR
            "target input missing: ${_required}\n"
            "Build the vendored DXVK archives first: "
            "powershell -File tools/android/build_dxvk.ps1 -Variant "
            "${_wc3_dxvk_variant}")
    endif()
endforeach()

target_sources(wc3gameactivity PRIVATE
    "${WC3_ROOT}/runtime/app/overlay_actions_legacy.c"
    "${WC3_ROOT}/runtime/gfx/dxvk_probe_cache.c"
    "${WC3_ROOT}/runtime/platform/android/vulkan_driver_package.c"
    "${WC3_ROOT}/runtime/platform/android/vulkan_driver_android.c"
    ${WC3_CORPUS_OBJECTS}
    $<TARGET_OBJECTS:wc3_hle_d3d9>)
target_include_directories(wc3gameactivity PRIVATE
    "${WC3_ROOT}/runtime/diag")

target_link_libraries(wc3gameactivity PRIVATE
    wc3_boot
    wc3_hle_modules
    wc3_hle_bridge
    wc3_guest
    wc3_hle_android
    ${WC3_CORPUS_LIBS}
    wc3_softfloat
    wc3_dxvk_entry
    wc3_adrenotools
    wc3_linkernsbypass
    -Wl,--whole-archive
    ${WC3_DXVK_ARCHIVES}
    -Wl,--no-whole-archive
    -Wl,-Bstatic
    c++
    c++abi
    -Wl,-Bdynamic
    dl
    m)

if(WC3_W3L_COMPAT)
    # Static link order: after the corpus that references wc3_w3l_*.
    target_link_libraries(wc3gameactivity PRIVATE wc3_compat)
endif()

if(WC3_SELECTION)
    # Static link order: after the corpus that references wc3_sel_*.
    target_link_libraries(wc3gameactivity PRIVATE wc3_selection)
    # The marker is otherwise a candidate for section GC; keep the member and
    # the string visible for the build_app.ps1 artifact check.
    target_link_options(wc3gameactivity PRIVATE
        -Wl,--undefined=wc3_selection_build_marker)
endif()

# The widescreen and cursor wrappers are linked with --wrap so neither the
# generated dispatcher nor the generated corpus is edited for these hooks.
target_link_options(wc3gameactivity PRIVATE
    -Wl,--wrap=L_6F126E30
    -Wl,--wrap=L_6F654E20
    # The sprite submit function and the named image lookup: the product
    # launch setting can suppress the guest's own cursor draw (every UI
    # draws the same cursor image) without a second corpus.
    -Wl,--wrap=L_6F1A47B0
    -Wl,--wrap=L_6F342220
    -Wl,--undefined=wc3_cursor127_build_marker
    -Wl,--wrap=wc3_vulkan_major_minor
    -Wl,--wrap=wc3_dxvk1_Direct3DCreate9
    -Wl,--wrap=wc3_dxvk3_Direct3DCreate9
    -Wl,--wrap=wc3_dxvkll_Direct3DCreate9
    # DXVK 1.10.3 references this symbol directly.  The target-owned hidden
    # shim replaces -lvulkan; force the archive member in regardless of link
    # order so the product has no DT_NEEDED libvulkan.so.
    -Wl,--undefined=vkGetInstanceProcAddr
    # V10/T2-save: the save-list marker is emitted by the applied LiftPass and
    # is checked in the final .so.  --undefined keeps the marker member even if
    # a future link uses section GC.
    -Wl,--undefined=wc3_save_list_display_fix_marker
    -nostdlib++)

target_compile_definitions(wc3gameactivity PRIVATE WC3_WITH_ASBUILT_HLE=1)

# One machine-readable contract for build_app.ps1/build_apk.ps1.  It is
# written at configure time from the same inputs that selected the corpus, so
# the scripts verify the artifact that was actually built, not a remembered
# command line.
file(MAKE_DIRECTORY "${WC3_ROOT}/reports/generated")
# string(CONCAT), not set(): a multi-argument set() creates a CMake list and
# file(WRITE) joins its elements with semicolons, which is not valid JSON.
string(CONCAT _wc3_fix_json
    "{\n"
    "  \"schema\": 1,\n"
    "  \"corpus\": \"${_wc3_corpus_kind}\",\n"
    "  \"fixes\": {\n"
    "    \"save_list_display\": {\n"
    "      \"pass_rev\": 5,\n"
    "      \"sites\": ${_wc3_save_list_sites},\n"
    "      \"marker\": \"WC3_SAVE_LIST_STRIP_W3Z\"\n"
    "    },\n"
    "    \"overlapped_save_io\": {\n"
    "      \"source\": \"runtime/hle/android/hle_android.c\",\n"
    "      \"marker\": \"pwrite\"\n"
    "    }\n"
    "  }\n"
    "}\n")
file(WRITE "${WC3_ROOT}/reports/generated/required_fixes.json"
     "${_wc3_fix_json}")
message(STATUS
    "required fixes: ${_wc3_corpus_kind} corpus, "
    "save-list ${_wc3_save_list_sites} site(s), overlapped save I/O present")

# Migration foundation: the x86aot recompiler as the A64 code generator.
#
# Normative plan: docs/MIGRATION_X86AOT.md.  Responsibility boundary: the
# recompiler owns x86 semantics and A64 code generation; this tree owns the
# corpus, HLE, runtime, platform, graphics and the product link.  This module
# only *locates* the recompiler — it does not teach it anything about WC3.
#
# Why the driver is not built here: x86aot is a host tool (it runs on the build
# machine), while this project configures with the Android NDK toolchain.  A
# host binary cannot be produced from an Android configure, so the driver is
# built in its own tree the same way tools/lift/build_tools.ps1 builds the
# existing host tools into build/lift-tools.
#
# M0 scope: this module is inert by default.  With WC3_WITH_X86AOT=OFF nothing
# is configured, nothing is linked and the product is byte-identical.  Turning
# it ON only proves the toolchain is present and usable; wiring generated A64
# into the product link graph is M2 (docs/MIGRATION_X86AOT.md §4).

option(WC3_WITH_X86AOT
    "Prepare the x86aot A64 code generator (migration M0; product unchanged)"
    OFF)

# The bridge and the slot page are part of the product only when the A64
# migration is enabled.  With OFF the existing link graph and behavior stay
# byte-identical; the bridge sources are still compiled but nothing references
# them, so the final .so does not change.
if(WC3_WITH_X86AOT)
    set(WC3_X86AOT_DEFINE 1)
else()
    set(WC3_X86AOT_DEFINE 0)
endif()

# The submodule mount point.  Kept as a cache path so a checkout can point at
# a sibling working tree during development without editing the file.
set(WC3_X86AOT_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tools/recompiler"
    CACHE PATH "x86aot recompiler submodule root")

# The host driver.  The recompiler is built in its own tree (and its build
# directory never becomes part of the Android build); override with
# -DWC3_X86AOT_DRIVER=... to reuse an existing binary.
set(WC3_X86AOT_DRIVER "${WC3_X86AOT_SOURCE_DIR}/build/dev/src/x86aot_s1emit.exe"
    CACHE FILEPATH "x86aot host driver (x86aot_s1emit)")

# Optional prebuilt integer slice.  tools/android/gen_a64_slice.py runs the
# generator on the licensed image and compiles two AArch64 objects.  They are
# linked directly into the final target: a lazy static-library member would
# lose the strong wc3_a64_slice_install() to the weak default in a64_bridge.c.
# Unset by default, so the product link graph and the output stay unchanged.
set(WC3_A64_SLICE_OBJECTS "" CACHE STRING
    "Prebuilt AArch64 objects for the generated integer slice (direct link)")

if(NOT WC3_WITH_X86AOT)
    if(WC3_A64_SLICE_OBJECTS)
        message(FATAL_ERROR
            "WC3_A64_SLICE_OBJECTS is set but WC3_WITH_X86AOT=OFF; "
            "enable the A64 migration or unset the slice objects.")
    endif()
    message(STATUS "[wc3] x86aot: disabled (WC3_WITH_X86AOT=OFF)")
    return()
endif()

# Provenance: the submodule must be present and must carry the import contract
# this migration depends on.  A missing submodule is a configuration error, not
# a silent fallback to the C lifter: a build that claims to use x86aot while
# silently using something else is worse than a failed configure.
if(NOT EXISTS "${WC3_X86AOT_SOURCE_DIR}/src/backend/a64/import_abi.h")
    message(FATAL_ERROR
        "WC3_WITH_X86AOT=ON but the recompiler submodule is missing or "
        "incomplete: ${WC3_X86AOT_SOURCE_DIR}/src/backend/a64/import_abi.h "
        "not found.  Run 'git submodule update --init tools/recompiler'.")
endif()

if(NOT EXISTS "${WC3_X86AOT_DRIVER}")
    message(FATAL_ERROR
        "WC3_WITH_X86AOT=ON but the host driver is missing: "
        "${WC3_X86AOT_DRIVER}\n"
        "Build it in its own tree, e.g.\n"
        "  cmake -S ${WC3_X86AOT_SOURCE_DIR} -B ${WC3_X86AOT_SOURCE_DIR}/build/dev -G Ninja\n"
        "  cmake --build ${WC3_X86AOT_SOURCE_DIR}/build/dev --target x86aot_s1emit\n"
        "or pass -DWC3_X86AOT_DRIVER=<path>.")
endif()

# The import contract this migration relies on.  WC3 is `thunk` + `host_all`:
# the HLE thunk window is a guest VA (0x7F000000, stride 16) and the host owns
# the guest frame (`stack_cleanup = 4 + (cdecl ? 0 : argc*4)`, GUEST_ABI ABI-1).
# These are WC3 values and stay in WC3; the recompiler only receives them.
set(WC3_X86AOT_IMPORT_ARGS
    --import-mode thunk
    --import-thunk-base 0x7F000000
    --import-thunk-stride 16
    --import-cleanup host
    --host-entry-mode slot
    --host-entry-slot 0x7F100000
    CACHE STRING "x86aot import-contract flags for this product")

message(STATUS "[wc3] x86aot: enabled")
message(STATUS "[wc3] x86aot: source ${WC3_X86AOT_SOURCE_DIR}")
message(STATUS "[wc3] x86aot: driver ${WC3_X86AOT_DRIVER}")
message(STATUS "[wc3] x86aot: import contract thunk+host_all "
               "(base 0x7F000000, stride 16)")

if(WC3_A64_SLICE_OBJECTS)
    set(_wc3_a64_slice_objects_abs)
    foreach(_obj IN LISTS WC3_A64_SLICE_OBJECTS)
        if(NOT EXISTS "${_obj}")
            message(FATAL_ERROR
                "WC3_A64_SLICE_OBJECTS entry is missing: ${_obj}")
        endif()
        get_filename_component(_obj_abs "${_obj}" ABSOLUTE)
        list(APPEND _wc3_a64_slice_objects_abs "${_obj_abs}")
    endforeach()
    set_source_files_properties(${_wc3_a64_slice_objects_abs}
        PROPERTIES EXTERNAL_OBJECT TRUE)
    set(WC3_A64_SLICE_OBJECTS_ABS "${_wc3_a64_slice_objects_abs}"
        CACHE INTERNAL "Absolute A64 integer-slice objects")
    cmake_language(DEFER DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        CALL wc3_a64_slice_attach)

    function(wc3_a64_slice_attach)
        set(_targets)
        if(TARGET wc3gameactivity)
            list(APPEND _targets wc3gameactivity)
        endif()
        if(TARGET wc3_headless)
            list(APPEND _targets wc3_headless)
        endif()
        if(NOT _targets)
            message(FATAL_ERROR
                "WC3_A64_SLICE_OBJECTS is set but neither wc3gameactivity "
                "nor wc3_headless exists in this configure.")
        endif()
        foreach(_target IN LISTS _targets)
            target_sources(${_target} PRIVATE ${WC3_A64_SLICE_OBJECTS_ABS})
        endforeach()
        message(STATUS
            "[wc3] x86aot: attached the integer slice to ${_targets}")
    endfunction()
endif()

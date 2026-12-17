#!/usr/bin/env bash
# Build the vendored DXVK trees for Android arm64.
#
# The NDK host prebuilt is selected from uname, so the same launcher works on
# Termux, Linux and macOS.  On Windows/MSYS2 it delegates to the canonical
# PowerShell pipeline.  Every compiler call goes through ccache (BP-12).  The
# output layout is identical on every host:
#
#   build/android/dxvk/<variant>/libdxvk1_iso.a
#   build/android/dxvk/<variant>/libdxvk3_iso.a
#   build/android/dxvk/<variant>/libdxvkll_iso.a
#
# Usage:
#   tools/android/build_dxvk.sh --variant debug [--api 26] [--jobs N] [--full]
#                               [--opt-stage 0..3] [--opt-level O2|O3]
#                               [--pgo off|generate|use]
#                               [--pgo-profile FILE|1=FILE,3=FILE,ll=FILE]
#                               [--pgo-kind ir|instr] [--pgo-trees 1,3,ll]
#                               [--lto off|thin|full] [--lto-trees all|1,3,ll]
#                               [--no-deps] [--no-dist]
#
# --opt-level also takes a per-tree list (1=O2,3=O2,ll=O3); a bare level
# applies to all three trees.  No tree may be built below -O2.  --pgo selects
# profile-guided codegen for the
# trees named by --pgo-trees (default all): `generate` instruments, `use`
# consumes a .profdata from the same --pgo-kind as the rest of the product.
# --pgo-profile either names one profile for every selected tree or a per-tree
# list ("1=FILE,3=FILE,ll=FILE").  Profiles from different DXVK trees are not
# interchangeable: their front-end records were compiled from different
# sources, and merging them puts two ProfileSummary blocks in one file.
# PGO is orthogonal to --opt-stage.
#
# --opt-stage is kept for command-line compatibility (0..3); every renderer
# tree is always built at the policy level -O2 or above.  See
# third_party/dxvk/README.md, "Codegen policy".
#
# --lto merges the selected trees into one native object with ld.lld -r, which
# is where ThinLTO (or full LTO) actually runs.  It cannot be a plain -flto on
# the translation units: symbol isolation renames every global through
# llvm-objcopy, and objcopy cannot rewrite LLVM bitcode.  The merge therefore
# happens per tree, before isolation and before archiving, so the two vendored
# DXVK versions stay separately prefixed.  The default is off.
#
# Exit codes: 0 built, 1 failure, 2 unavailable (SDK/NDK/ccache missing).
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$root/tools/lib/wc3_env.sh"

variant=release
api=26
jobs=""
jobs_explicit=0
full=0
no_deps=0
no_dist=0
ndk_arg=""
opt_stage=""
opt_all=""
pgo=off
pgo_profile=build/pgo/wc3.profdata
pgo_kind=ir
pgo_trees="all"
lto="off"
lto_trees="all"

while [ $# -gt 0 ]; do
    case "$1" in
        --variant) variant=${2:-}; shift 2 ;;
        --variant=*) variant=${1#*=}; shift ;;
        --api) api=${2:-}; shift 2 ;;
        --api=*) api=${1#*=}; shift ;;
        --jobs) jobs=${2:-}; jobs_explicit=1; shift 2 ;;
        --jobs=*) jobs=${1#*=}; jobs_explicit=1; shift ;;
        --full) full=1; shift ;;
        --opt-stage) opt_stage=${2:-}; shift 2 ;;
        --opt-stage=*) opt_stage=${1#*=}; shift ;;
        --opt-level) opt_all=${2:-}; shift 2 ;;
        --opt-level=*) opt_all=${1#*=}; shift ;;
        --pgo) pgo=${2:-}; shift 2 ;;
        --pgo=*) pgo=${1#*=}; shift ;;
        --pgo-profile) pgo_profile=${2:-}; shift 2 ;;
        --pgo-profile=*) pgo_profile=${1#*=}; shift ;;
        --pgo-kind) pgo_kind=${2:-}; shift 2 ;;
        --pgo-kind=*) pgo_kind=${1#*=}; shift ;;
        --pgo-trees) pgo_trees=${2:-}; shift 2 ;;
        --pgo-trees=*) pgo_trees=${1#*=}; shift ;;
        --lto) lto=${2:-}; shift 2 ;;
        --lto=*) lto=${1#*=}; shift ;;
        --lto-trees) lto_trees=${2:-}; shift 2 ;;
        --lto-trees=*) lto_trees=${1#*=}; shift ;;
        --no-deps) no_deps=1; shift ;;
        --no-dist) no_dist=1; shift ;;
        --ndk) ndk_arg=${2:-}; shift 2 ;;
        --ndk=*) ndk_arg=${1#*=}; shift ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "build_dxvk.sh: unknown argument: $1" >&2; exit 1 ;;
    esac
done
case "$variant" in release|debug) ;; *) echo "build_dxvk.sh: bad variant: $variant" >&2; exit 1 ;; esac
case "$opt_stage" in
    ''|0|1|2|3) ;;
    *) echo "build_dxvk.sh: bad --opt-stage: $opt_stage" >&2; exit 1 ;;
esac
opt1_set=""; opt3_set=""; optll_set=""
case "$opt_all" in
    '') ;;
    O2|O3)
        # One level for all three trees: the A/B and profiling spelling.
        opt1_set=$opt_all; opt3_set=$opt_all; optll_set=$opt_all ;;
    *)
        # Per-tree list ("1=O2,3=O2,ll=O3"); levels below O2 are rejected.
        opt1_set=""; opt3_set=""; optll_set=""
        IFS=',' read -r -a _pairs <<< "$opt_all"
        for _p in "${_pairs[@]}"; do
            case "$_p" in
                1=O[23]) opt1_set=${_p#1=} ;;
                3=O[23]) opt3_set=${_p#3=} ;;
                ll=O[23]) optll_set=${_p#ll=} ;;
                *) echo "build_dxvk.sh: bad --opt-level (minimum O2): $opt_all" >&2; exit 1 ;;
            esac
        done
        ;;
esac
case "$pgo" in
    off|generate|use) ;;
    *) echo "build_dxvk.sh: bad --pgo: $pgo" >&2; exit 1 ;;
esac
case "$pgo_kind" in
    ir|instr) ;;
    *) echo "build_dxvk.sh: bad --pgo-kind: $pgo_kind" >&2; exit 1 ;;
esac
case "$pgo_trees" in
    all|'') pgo_on1=1; pgo_on3=1; pgo_onll=1 ;;
    *)
        pgo_on1=0; pgo_on3=0; pgo_onll=0
        IFS=',' read -r -a _trees <<< "$pgo_trees"
        for _t in "${_trees[@]}"; do
            case "$_t" in
                1) pgo_on1=1 ;;
                3) pgo_on3=1 ;;
                ll) pgo_onll=1 ;;
                *) echo "build_dxvk.sh: bad --pgo-trees: $pgo_trees" >&2; exit 1 ;;
            esac
        done
        ;;
esac
pgo_profile_all=$pgo_profile
pgo_profile_1=""; pgo_profile_3=""; pgo_profile_ll=""
case "$pgo_profile" in
    *=*)
        IFS=',' read -r -a _profiles <<< "$pgo_profile"
        for _pr in "${_profiles[@]}"; do
            case "$_pr" in
                1=*) pgo_profile_1=${_pr#1=} ;;
                3=*) pgo_profile_3=${_pr#3=} ;;
                ll=*) pgo_profile_ll=${_pr#ll=} ;;
                *) echo "build_dxvk.sh: bad --pgo-profile: $pgo_profile" >&2; exit 1 ;;
            esac
        done
        ;;
esac
case "$lto" in
    off|thin|full) ;;
    *) echo "build_dxvk.sh: bad --lto: $lto (off|thin|full)" >&2; exit 1 ;;
esac
case "$lto_trees" in
    all|'') lto_on1=1; lto_on3=1; lto_onll=1 ;;
    *)
        lto_on1=0; lto_on3=0; lto_onll=0
        IFS=',' read -r -a _ltrees <<< "$lto_trees"
        for _t in "${_ltrees[@]}"; do
            case "$_t" in
                1) lto_on1=1 ;;
                3) lto_on3=1 ;;
                ll) lto_onll=1 ;;
                *) echo "build_dxvk.sh: bad --lto-trees: $lto_trees" >&2; exit 1 ;;
            esac
        done
        ;;
esac
if [ "$lto" = off ]; then
    lto_on1=0; lto_on3=0; lto_onll=0
fi
if [ "$no_dist" = 1 ]; then
    export WC3_DIST_AUTO=0
fi
. "$root/tools/dist/distcc_env.sh"
if [ "$no_dist" = 1 ] || [ "${WC3_DIST_AUTO:-1}" = 0 ]; then
    wc3_dist_clear_env
fi

if [ "$WC3_IS_WINDOWS" = 1 ]; then
    if [ "$no_deps" = 0 ] &&
       { [ ! -f "$root/build/lift-tools/dxvk_android_probe.exe" ] ||
         wc3_lift_tools_stale; }; then
        "$root/tools/lift/build_tools.sh"
    fi
    ps_args=(-Variant "$variant" -Api "$api")
    [ "$jobs_explicit" = 1 ] && ps_args+=(-Jobs "$jobs")
    [ "$full" = 1 ] && ps_args+=(-Full)
    [ -n "$opt_stage" ] && ps_args+=(-OptStage "$opt_stage")
    [ -n "$opt_all" ] && ps_args+=(-OptLevel "$opt_all")
    [ -n "$ndk_arg" ] && ps_args+=(-Ndk "$(wc3_win_arg_path "$(wc3_abs "$ndk_arg")")")
    wc3_delegate_ps1 tools/android/build_dxvk.ps1 "${ps_args[@]}"
    exit $?
fi

ndk=$(wc3_find_ndk "$ndk_arg") || {
    echo "[dxvk] unavailable: Android NDK (${WC3_HOST_TAG:-unknown host}) not found" >&2
    exit 2
}
bin=$(wc3_ndk_bin "$ndk")
sysroot=$(wc3_ndk_sysroot "$ndk")
ccache=$(wc3_find_ccache || true)
if [ -z "$ccache" ]; then
    echo '[dxvk] unavailable: ccache not found (BP-12 requires it)' >&2
    exit 2
fi

# A standalone DXVK target uses the same desktop-PC worker as build_app.sh.
# When build_app.sh already owns the transport this call only inherits its
# environment; it never opens a second tunnel.  Without --jobs the worker's
# slots are added to every local core.
if [ "$no_dist" = 0 ]; then
    WC3_DIST_NDK_ROOT=${WC3_DIST_NDK_ROOT:-$ndk}
    export WC3_DIST_NDK_ROOT
    if wc3_dist_enable "$variant"; then
        trap 'wc3_dist_cleanup' EXIT
        if [ "$jobs_explicit" = 0 ] && [ "${WC3_DIST_JOBS_EFFECTIVE:-0}" -gt 0 ] 2>/dev/null; then
            jobs=$WC3_DIST_JOBS_EFFECTIVE
        fi
    fi
fi
if [ -z "$jobs" ] || ! [ "$jobs" -gt 0 ] 2>/dev/null; then
    if [ -n "${WC3_DIST_JOBS:-}" ] && [ "$WC3_DIST_JOBS" -gt 0 ] 2>/dev/null; then
        jobs=$WC3_DIST_JOBS
    else
        jobs=$(wc3_cpu_count)
    fi
fi

dxvk_root=$root/third_party/dxvk
dxvk1=$dxvk_root/1.10.3
dxvk3=$dxvk_root/3.1.1
dxvk_ll=$dxvk_root/low-latency
shim=$dxvk_root/shim
directx=$dxvk3/include/native/directx
probe=$(wc3_lift_tool dxvk_android_probe)
isolate=$(wc3_lift_tool dxvk_isolate_archive_elf)

if [ ! -f "$probe" ] || [ ! -f "$isolate" ] || wc3_lift_tools_stale; then
    if [ "$no_deps" = 1 ]; then
        echo "[dxvk] unavailable: lift tools missing; run tools/lift/build_tools.sh" >&2
        exit 2
    fi
    "$root/tools/lift/build_tools.sh"
fi

for p in "$dxvk1" "$dxvk3" "$dxvk_ll" "$shim" \
         "$dxvk1/build-win64-ucrt/compile_commands.json" \
         "$dxvk3/build-win64-ucrt/compile_commands.json" \
         "$dxvk_ll/build-win64-ucrt/compile_commands.json" \
         "$dxvk_root/patches/dxvk-3.1.1-wc3-d3d9.patch" \
         "$dxvk_root/patches/dxvk-3.1.1-lowmem-placed.patch" \
         "$dxvk_root/patches/dxvk-1.10.3-lowmem-placed.patch" \
         "$dxvk_root/patches/dxvk-1.10.3-wc3-d3d9.patch" \
         "$dxvk_root/patches/dxvk-1.10.3-wc3-bc-feature.patch" \
         "$dxvk_root/patches/dxvk-1.10.3-vertex-input-limit.patch" \
         "$shim/wc3_lowmem.h" "$shim/wc3_vulkan_lowmem.h" \
         "$probe" "$isolate"; do
    [ -e "$p" ] || { echo "[dxvk] vendored input missing: $p" >&2; exit 1; }
done

# ---- source pin checks (same markers as build_dxvk.ps1) -------------------
fail() { echo "[dxvk] source pin check failed: $*" >&2; exit 1; }
need() { grep -Fq -- "$2" "$1" || fail "missing '$2' in $1"; }
forbid() { ! grep -Fq -- "$2" "$1" || fail "unexpected '$2' in $1"; }
need_re() { grep -Eq -- "$2" "$1" || fail "missing /$2/ in $1"; }
need_archive() {
    grep -a -q -F -- "$2" "$1" || {
        echo "[dxvk] archive verification failed: $1 lacks '$2'" >&2
        echo "[dxvk] DXVK archive is stale; rerun with --full" >&2
        exit 1
    }
}

feature=$dxvk3/src/dxvk/dxvk_device_info.cpp
cmdlist=$dxvk3/src/dxvk/dxvk_cmdlist.h
options=$dxvk3/src/dxvk/dxvk_options.cpp
options_h=$dxvk3/src/dxvk/dxvk_options.h
device_h=$dxvk3/src/dxvk/dxvk_device_info.h
graphics=$dxvk3/src/dxvk/dxvk_graphics.cpp
context=$dxvk3/src/dxvk/dxvk_context.cpp
shader=$dxvk3/src/dxvk/dxvk_shader.cpp
shader_h=$dxvk3/src/dxvk/dxvk_shader.h
fixed_function=$dxvk3/src/d3d9/d3d9_fixed_function.cpp
memory3=$dxvk3/src/dxvk/dxvk_memory.cpp
presenter3=$dxvk3/src/dxvk/dxvk_presenter.cpp
swapchain3=$dxvk3/src/d3d9/d3d9_swapchain.cpp
sleep_h3=$dxvk3/src/util/util_sleep.h
sleep3=$dxvk3/src/util/util_sleep.cpp

need "$feature" 'storageBuffer8BitAccess, false'
need "$feature" 'khrMaintenance6, maintenance6, false'
need "$feature" 'Ignoring missing required extension feature'
need "$feature" 'm_ignoreMissingExtensions'
need "$feature" 'extMapMemoryPlaced'
need "$cmdlist" 'vkCmdBindDescriptorSets2KHR != nullptr'
need "$cmdlist" 'vkCmdPushConstants2KHR != nullptr'
need "$cmdlist" 'vkCmdBindIndexBuffer2KHR != nullptr'
need "$cmdlist" 'vkCmdSetDepthClipEnableEXT != nullptr'
need "$options" 'WC3_DXVK_VERSION'
need "$options" 'ignoreMissingExtensions'
need "$options" 'useShaderModules'
need "$options_h" 'ignoreMissingExtensions'
need "$options_h" 'useShaderModules'
need "$device_h" 'm_ignoreMissingExtensions'
need "$graphics" 'extDepthClipEnable.depthClipEnable'
need "$context" 'khrLoadStoreOpNone'
need "$shader" 'useShaderModules'
need "$shader" 'vkCreateShaderModule'
need "$shader_h" 'm_modules'
need "$fixed_function" 'must be SPIR-V 1.3'
need "$memory3" 'wc3_lowmem.h'
need "$memory3" 'm_usePlacedMemory'
need "$presenter3" 'if (m_acquireStatus < 0 || !m_swapchain)'
need "$presenter3" 'Presenter: VK_SUBOPTIMAL_KHR (surface is not pre-rotated), keeping swapchain'
forbid "$swapchain3" 'SynchronizePresent'
forbid "$swapchain3" 'm_presentStatus'
need "$sleep_h3" 'defined(_WIN32) && !defined(__ANDROID__)'
need "$sleep3" 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME'
need "$dxvk3/src/util/util_bit.h" 'DXVK_ARCH_ARM64_NEON'
need "$dxvk3/src/util/util_bit.h" 'vmaxvq_u32'
need "$dxvk3/src/util/util_bit.h" '__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__'
need "$dxvk3/src/util/util_bit.h" 'switch (size - idx)'

for ff in vert frag frag_sample; do
    h=$dxvk3/build-win64-ucrt/src/d3d9/libd3d9.a.p/d3d9_fixed_function_$ff.h
    [ -f "$h" ] || fail "fixed-function header missing: $h"
    need_re "$h" '0x07230203,[[:space:]]*0x00010300'
    need "$h" 'SPIRV_VERSION 0x00010300u'
done

# DXVK 1.10.3 low-memory patch and Android pacing.
need "$dxvk1/src/dxvk/dxvk_memory.cpp" 'm_usePlacedMemory'
need "$dxvk1/src/dxvk/dxvk_memory.cpp" 'wc3_lowmem_acquire'
need "$dxvk1/src/dxvk/dxvk_adapter.cpp" 'extMapMemoryPlaced'
need "$dxvk1/src/dxvk/dxvk_adapter.cpp" 'khrMapMemory2'
need "$dxvk1/src/dxvk/dxvk_options.cpp" 'lowMemoryPlaced'
need "$dxvk1/src/util/util_fps_limiter.cpp" 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME'
need "$dxvk1/src/d3d9/d3d9_swapchain.cpp" 'if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)'
need "$dxvk1/src/d3d9/d3d9_swapchain.cpp" 'the frame was displayed, so that result must not destroy'

# DXVK 1.10.3 vertex-input limit.  The limit is read from the physical device
# and the filter activates only when a declaration exceeds it.  Maleoon 910
# (limit 16, 18-attribute declaration) is the measured case.
need "$dxvk1/src/dxvk/dxvk_graphics.cpp" 'filterUnused'
need "$dxvk1/src/dxvk/dxvk_graphics.cpp" 'maxVertexInputAttributes'
need "$dxvk1/src/dxvk/dxvk_graphics.cpp" 'm_vsIn & (1u << attribute.location())'
need "$dxvk1/src/util/util_bit.h" 'DXVK_ARCH_ARM64_NEON'
need "$dxvk1/src/util/util_bit.h" 'vmaxvq_u32'

# DXVK 1.10.3 optional-feature compatibility.  Forced VkPhysicalDeviceFeatures
# flags come from adapter support; BC is additionally requested when the BC
# formats are actually usable (Adreno reports the feature bit false), and the
# dependent paths must stay gated.
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'enabled.core.features.fillModeNonSolid = supported.core.features.fillModeNonSolid'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'enabled.core.features.shaderClipDistance = supported.core.features.shaderClipDistance'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'supported.core.features.textureCompressionBC || bcFormats'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'BC formats usable='
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'enabled.extHostQueryReset.hostQueryReset = supported.extHostQueryReset.hostQueryReset'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'if (!m_dxvkDevice->features().core.features.fillModeNonSolid)'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'if (!m_dxvkDevice->features().core.features.samplerAnisotropy)'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'supported.extCustomBorderColor.customBorderColors'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'enabled.extVertexAttributeDivisor.vertexAttributeInstanceRateZeroDivisor = supported.extVertexAttributeDivisor.vertexAttributeInstanceRateDivisor'
need "$dxvk1/src/d3d9/d3d9_device.h" 'GetMaxClipPlanes'
need "$dxvk1/src/d3d9/d3d9_adapter.cpp" 'core.features.shaderClipDistance'
need "$dxvk1/src/d3d9/d3d9_adapter.cpp" 'textureCompressionBC'
need "$dxvk1/src/d3d9/d3d9_adapter.cpp" 'D3DPRASTERCAPS_ANISOTROPY'
need "$dxvk1/src/d3d9/d3d9_adapter.cpp" 'MaxAnisotropy'
need "$dxvk1/src/d3d9/d3d9_common_texture.cpp" 'textureCompressionBC'
need "$dxvk1/src/d3d9/d3d9_query.cpp" 'occlusionQueryPrecise'
need "$dxvk1/src/d3d9/d3d9_query.cpp" 'pipelineStatisticsQuery'
need "$dxvk1/src/d3d9/d3d9_fixed_function.cpp" 'if (m_vsKey.Data.Contents.VertexClipping)'
need "$dxvk1/src/dxso/dxso_options.h" 'supportsClipDistance'
need "$dxvk1/src/dxso/dxso_compiler.cpp" 'm_moduleInfo.options.supportsClipDistance'
need "$dxvk1/src/dxvk/dxvk_cmdlist.cpp" 'extHostQueryReset'
need "$dxvk1/src/dxvk/dxvk_cmdlist.cpp" 'vkResetQueryPoolEXT'
need "$dxvk1/src/dxvk/dxvk_cmdlist.cpp" 'vkCmdResetQueryPool'
need "$dxvk1/src/dxvk/dxvk_adapter.cpp" 'vkCreateDevice rejected forced'
need "$dxvk1/src/dxvk/dxvk_unbound.cpp" 'core.features.imageCubeArray'

# DXVK 1.10.3 startup diagnostics.  These are debug-level vendor log lines
# activated by DXVK_LOG_LEVEL=debug (ELF constructor before dxvk::Logger,
# repeated in wc3_dxvk_prepare()); they name the device-creation stage and
# the exact optional features that were dropped.
need "$dxvk1/src/d3d9/d3d9_interface.cpp" 'WC3 D3D9: CreateDeviceEx'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'WC3 D3D9: missing adapter core features'
need "$dxvk1/src/d3d9/d3d9_device.cpp" 'WC3 D3D9: InitialReset: ResetSwapChain begin'
need "$dxvk1/src/d3d9/d3d9_swapchain.cpp" 'WC3 D3D9: Presenter extent='
need "$dxvk1/src/dxvk/dxvk_adapter.cpp" 'WC3 DXVK: vkCreateDevice result='

# Low-latency fork: the same patch set replayed on DXVK 3.1.1 plus upstream's
# frame pacer.  The loader setter and the Android futex path are required here
# because this archive does not link the 1.10.3 Win32 shim.
ll_feature=$dxvk_ll/src/dxvk/dxvk_device_info.cpp
ll_cmdlist=$dxvk_ll/src/dxvk/dxvk_cmdlist.h
ll_options=$dxvk_ll/src/dxvk/dxvk_options.cpp
ll_options_h=$dxvk_ll/src/dxvk/dxvk_options.h
ll_device_h=$dxvk_ll/src/dxvk/dxvk_device_info.h
ll_graphics=$dxvk_ll/src/dxvk/dxvk_graphics.cpp
ll_context=$dxvk_ll/src/dxvk/dxvk_context.cpp
ll_shader=$dxvk_ll/src/dxvk/dxvk_shader.cpp
ll_shader_h=$dxvk_ll/src/dxvk/dxvk_shader.h
ll_memory=$dxvk_ll/src/dxvk/dxvk_memory.cpp
ll_sleep=$dxvk_ll/src/util/util_sleep.cpp
ll_presenter=$dxvk_ll/src/dxvk/dxvk_presenter.cpp
ll_swapchain=$dxvk_ll/src/d3d9/d3d9_swapchain.cpp
ll_fixed=$dxvk_ll/src/d3d9/d3d9_fixed_function.cpp
ll_device=$dxvk_ll/src/d3d9/d3d9_device.cpp
ll_device_h_d3d9=$dxvk_ll/src/d3d9/d3d9_device.h
ll_loader=$dxvk_ll/src/vulkan/vulkan_loader.cpp
ll_sync_signal=$dxvk_ll/src/util/sync/sync_signal.h
ll_sync_atomic=$dxvk_ll/src/util/sync/sync_atomic_signal.h

need "$ll_feature" 'storageBuffer8BitAccess, false'
need "$ll_feature" 'khrMaintenance6, maintenance6, false'
need "$ll_feature" 'm_ignoreMissingExtensions'
need "$ll_feature" 'extMapMemoryPlaced'
need "$ll_cmdlist" 'vkCmdBindDescriptorSets2KHR != nullptr'
need "$ll_cmdlist" 'vkCmdPushConstants2KHR != nullptr'
need "$ll_cmdlist" 'vkCmdBindIndexBuffer2KHR != nullptr'
need "$ll_cmdlist" 'vkCmdSetDepthClipEnableEXT != nullptr'
need "$ll_options" 'lowMemoryPlaced'
need "$ll_options" 'ignoreMissingExtensions'
need "$ll_options_h" 'ignoreMissingExtensions'
need "$ll_device_h" 'm_ignoreMissingExtensions'
need "$ll_options" "forcedVersion[0] == 'l'"
need "$ll_options" 'useShaderModules'
need "$ll_options_h" 'useShaderModules'
need "$ll_shader" 'useShaderModules'
need "$ll_shader" 'vkCreateShaderModule'
need "$ll_shader_h" 'm_modules'
need "$ll_graphics" 'extDepthClipEnable.depthClipEnable'
need "$ll_context" 'khrLoadStoreOpNone'
need "$ll_device" 'm_ffViewValid'
need "$ll_device_h_d3d9" 'm_ffCachedLights'
need "$ll_memory" 'wc3_lowmem.h'
need "$ll_sleep" 'clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME'
need "$ll_presenter" 'keeping swapchain'
need "$dxvk_ll/src/util/util_bit.h" 'DXVK_ARCH_ARM64_NEON'
need "$dxvk_ll/src/util/util_bit.h" 'vmaxvq_u32'
need "$dxvk_ll/src/util/util_bit.h" '__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__'
need "$dxvk_ll/src/util/util_bit.h" 'switch (size - idx)'
need "$ll_presenter" 'm_lastSignaled = frameId'
forbid "$ll_presenter" 'if (m_hasPresentWait) {'
need "$ll_fixed" 'must be SPIR-V 1.3'
need "$ll_loader" 'dxvk_set_vulkan_get_instance_proc_addr'
need "$ll_sync_signal" 'defined(_WIN32) && !defined(__ANDROID__)'
need "$ll_sync_atomic" 'defined(_WIN32) && !defined(__ANDROID__)'
forbid "$ll_swapchain" 'SynchronizePresent'
forbid "$ll_swapchain" 'm_presentStatus'

for ff in vert frag frag_sample; do
    h=$dxvk_ll/build-win64-ucrt/src/d3d9/libd3d9.a.p/d3d9_fixed_function_$ff.h
    [ -f "$h" ] || fail "low-latency fixed-function header missing: $h"
    need_re "$h" '0x07230203,[[:space:]]*0x00010300'
    need "$h" 'SPIRV_VERSION 0x00010300u'
done
for unit in dxvk_hud_item_latency.cpp dxvk_framepacer.cpp \
            dxvk_framepacer_mode_low_latency.cpp \
            dxvk_calibrated_device_timestamps.cpp \
            dxvk_calibrated_swapchain_timestamps.cpp; do
    need "$dxvk_ll/build-win64-ucrt/compile_commands.json" "$unit"
done

# ---- variant flags --------------------------------------------------------
debug=0
[ "$variant" = debug ] && debug=1
debug_flags=()
graphics_debug=0
dxvk_debug=0
if [ "$debug" = 1 ]; then
    debug_flags+=(-DWC3_DEBUG=1)
    if [ -f "$root/config/debug_tags.txt" ]; then
        tags=$(sed 's/#.*//' "$root/config/debug_tags.txt" |
               tr ';,' '\n' | tr -d '[:space:]')
        echo "$tags" | grep -qx GRAPHICS && graphics_debug=1 || true
        echo "$tags" | grep -qx DXVK_DEBUG && dxvk_debug=1 || true
    fi
fi
[ "$graphics_debug" = 1 ] && debug_flags+=(-DWC3_DEBUG_GRAPHICS=1)
[ "$dxvk_debug" = 1 ] && debug_flags+=(-DWC3_DEBUG_DXVK_DEBUG=1)

build_root=$root/build/android/dxvk
obj1=$build_root/obj/1.10.3
obj3=$build_root/obj/3.1.1
objll=$build_root/obj/low-latency
out=$build_root/$variant
mkdir -p "$obj1" "$obj3" "$objll" "$out" "$build_root/tmp"

# DXVK objects are shared across variants.  Changing the TLS policy must
# invalidate them, otherwise cached emutls objects survive a native-TLS build.
tls_flags=(-fno-emulated-tls -ftls-model=global-dynamic)
tls_stamp="${tls_flags[*]}"

# ---- DXVK optimization level ----------------------------------------------
# Every renderer tree is built at -O2 or above; levels below -O2 are not
# accepted anywhere in the project.  --opt-stage 0..3 stays accepted for
# command-line compatibility, but all values now select the same -O2 policy
# for 1.10.3, 3.1.1 and low-latency.  --opt-level overrides all three or a
# per-tree list (O2 or O3 only) for explicit A/B and profiling runs.
#
# The policy level is -O2 for every variant.  -O3 was the historical release
# level, but every -O3 DXVK build so far kills the product during startup
# (EXIT_SELF 139), and the PGO profile is trained and consumed at -O2, so a
# level change would silently invalidate the profile.  A -O3 build is therefore
# always explicit and is called out on the console.
stage_level=O2
dxvk_opt_stage=${opt_stage:-0}
case "$dxvk_opt_stage" in
    0|1|2|3) opt1=$stage_level; opt3=$stage_level; optll=$stage_level ;;
esac
if [ -n "$opt1_set" ]; then opt1=$opt1_set; fi
if [ -n "$opt3_set" ]; then opt3=$opt3_set; fi
if [ -n "$optll_set" ]; then optll=$optll_set; fi
for _lvl in "$opt1" "$opt3" "$optll"; do
    if [ "$_lvl" = O3 ]; then
        echo "[dxvk] warning: -O3 is the level that killed every startup attempt so far; use it only for an explicit A/B run" >&2
        break
    fi
done

# Every input that changes the object file belongs in the stamp, otherwise a
# cached object is silently reused under a different policy.  Besides the
# optimization level and the TLS model that means the API level, the NDK (it
# supplies clang and sysroot), the two WC3-local build tools that build the
# command line, and the replayed Meson recipe of that tree.
file_sha() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        python3 -c 'import hashlib,sys
print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$1"
    fi
}
probe_sha=$(file_sha "$root/tools/lift/csrc_local/dxvk_android_probe.c")
isolate_sha=$(file_sha "$root/tools/lift/csrc_local/dxvk_isolate_archive_elf.c")

# The Windows shim and the DirectX headers live outside the vendored trees but
# are force-included into every DXVK translation unit, so their content is part
# of the compiler input just like the recipe.  tree_stale() only watches paths
# under the tree, therefore an edit to shim/windows.h used to leave objects
# compiled against the old header in place.  Hash the contents instead of
# trusting a timestamp: the header set is small and this runs once per build.
dirs_sha() {
    ( cd "$1" && find . -type f -name '*.h' -print0 2>/dev/null |
      LC_ALL=C sort -z | xargs -0 cat ) |
    if command -v sha256sum >/dev/null 2>&1; then sha256sum | cut -d' ' -f1
    else python3 -c 'import hashlib,sys
print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())'
    fi
}
shim_sha=$(dirs_sha "$shim")
directx_sha=$(dirs_sha "$directx")

# ---- PGO for the renderer trees -------------------------------------------
# Every DXVK translation unit is compiled straight to a native object (no LTO
# in this pipeline), so profile-guided codegen is a compile-time flag pair:
# instrument in the training build, consume the merged profile in the product
# build.  The kind must match the rest of the product, because a single process
# writes one .profraw set through the LLVM profile runtime the app links and
# llvm-profdata does not merge IRPGO and front-end profiles together.
pgo_flag1=(); pgo_flag3=(); pgo_flagll=()
pgo_id1=off; pgo_id3=off; pgo_idll=off
pgo_abs1=""; pgo_abs3=""; pgo_absll=""
if [ "$pgo" != off ]; then
    pgo_flags=()
    pgo_id=off
    pgo_abs=""
    pgo_prepare() {
        local profile=$1
        pgo_flags=()
        pgo_id=off
        pgo_abs=""
        case "$pgo" in
            generate)
                if [ "$pgo_kind" = instr ]; then
                    pgo_flags=(-fprofile-instr-generate)
                else
                    pgo_flags=(-fprofile-generate)
                fi
                # The renderer runs on several guest threads; non-atomic
                # counters lose increments under that contention.
                pgo_flags+=(-fprofile-update=atomic)
                pgo_id="gen:$pgo_kind"
                ;;
            use)
                pgo_abs=$(wc3_abs "$profile")
                [ -f "$pgo_abs" ] || {
                    echo "[dxvk] PGO profile not found: $pgo_abs" >&2
                    echo "[dxvk] run the training build (--pgo generate) first" >&2
                    exit 1; }
                # ccache keys on the command line, not on the file a
                # -fprofile-use path points at.  A hash-named copy makes the
                # key content-addressed: a new profile invalidates the tree
                # instead of mixing two ProfileSummary revisions in one cache.
                local sha
                sha=$(file_sha "$pgo_abs")
                mkdir -p "$build_root/pgo"
                local copy=$build_root/pgo/wc3-$sha.profdata
                [ -f "$copy" ] || cp "$pgo_abs" "$copy"
                if [ "$pgo_kind" = instr ]; then
                    pgo_flags=("-fprofile-instr-use=$copy")
                else
                    pgo_flags=("-fprofile-use=$copy")
                fi
                # A device training run never covers every function; keep the
                # unprofiled/out-of-date chatter out of the log without hiding
                # a real profile-read error.
                pgo_flags+=(-Wno-profile-instr-unprofiled
                            -Wno-profile-instr-out-of-date)
                pgo_id="use:$pgo_kind:${sha:0:12}"
                ;;
        esac
    }
    if [ "$pgo_on1" = 1 ]; then
        pgo_prepare "${pgo_profile_1:-$pgo_profile_all}"
        pgo_flag1=("${pgo_flags[@]}"); pgo_id1=$pgo_id; pgo_abs1=$pgo_abs
    fi
    if [ "$pgo_on3" = 1 ]; then
        pgo_prepare "${pgo_profile_3:-$pgo_profile_all}"
        pgo_flag3=("${pgo_flags[@]}"); pgo_id3=$pgo_id; pgo_abs3=$pgo_abs
    fi
    if [ "$pgo_onll" = 1 ]; then
        pgo_prepare "${pgo_profile_ll:-$pgo_profile_all}"
        pgo_flagll=("${pgo_flags[@]}"); pgo_idll=$pgo_id; pgo_absll=$pgo_abs
    fi
    # 1.10.3 and the 3.x trees are different implementations.  A profile from
    # one has no matching counters in the other and a merged file carries both
    # summaries, so sharing a file across that boundary is a build error.
    if [ "$pgo" = use ] && [ -n "$pgo_abs1" ]; then
        if [ "$pgo_abs1" = "$pgo_abs3" ] || [ "$pgo_abs1" = "$pgo_absll" ]; then
            echo "[dxvk] 1.10.3 and 3.x must not share a PGO profile:" >&2
            echo "[dxvk] pass per-tree profiles (--pgo-profile 1=FILE,3=FILE,ll=FILE)" >&2
            exit 1
        fi
    fi
fi

# ---- LTO for the renderer trees -------------------------------------------
# LTO runs inside one tree, at the ld.lld -r merge below, and never across
# trees: version isolation renames every global with llvm-objcopy, which only
# accepts native ELF.  The compile step therefore emits bitcode, the merge
# produces one native object per tree, and only that object is isolated.  This
# keeps the version prefix invariant and still lets the optimizer inline across
# translation units within d3d9/dxvk.
lto_flags=()
lto_flag1=(); lto_flag3=(); lto_flagll=()
if [ "$lto" = thin ]; then
    lto_flags=(-flto=thin)
elif [ "$lto" = full ]; then
    lto_flags=(-flto)
fi
if [ "$lto_on1" = 1 ]; then lto_flag1=("${lto_flags[@]}"); fi
if [ "$lto_on3" = 1 ]; then lto_flag3=("${lto_flags[@]}"); fi
if [ "$lto_onll" = 1 ]; then lto_flagll=("${lto_flags[@]}"); fi
tree_lto_id() {
    if [ "$1" = 1 ]; then printf '%s' "$lto"; else printf 'off'; fi
}

stamp_base="api=$api ndk=$ndk probe=$probe_sha isolate=$isolate_sha shim=$shim_sha directx=$directx_sha $tls_stamp"
stamp1="opt=$opt1 pgo=$pgo_id1 lto=$(tree_lto_id "$lto_on1") recipe=$(file_sha "$dxvk1/build-win64-ucrt/compile_commands.json") $stamp_base"
stamp3="opt=$opt3 pgo=$pgo_id3 lto=$(tree_lto_id "$lto_on3") recipe=$(file_sha "$dxvk3/build-win64-ucrt/compile_commands.json") $stamp_base"
stampll="opt=$optll pgo=$pgo_idll lto=$(tree_lto_id "$lto_onll") recipe=$(file_sha "$dxvk_ll/build-win64-ucrt/compile_commands.json") $stamp_base"
full1=$full
full3=$full
fullll=$full
# Objects and their cache are shared across variants and stages, so the
# codegen policy (optimization level and TLS model) is part of a per-tree
# stamp.  A stamp change invalidates only that tree, not all three.
stage_stale() {
    local obj_dir=$1 stamp=$2 name=$3
    local f=$obj_dir/build-flags.txt
    if [ ! -f "$f" ] || [ "$(cat "$f")" != "$stamp" ]; then
        echo "[dxvk] $name codegen policy changed or object cache is new; forcing full rebuild"
        return 0
    fi
    rm -f "$obj_dir/tls-flags.txt"
    return 1
}
if stage_stale "$obj1" "$stamp1" '1.10.3'; then full1=1; fi
if stage_stale "$obj3" "$stamp3" '3.1.1'; then full3=1; fi
if stage_stale "$objll" "$stampll" 'low-latency'; then fullll=1; fi

# The probe's --stale-only compares a translation unit with its own object, so a
# header-only change would keep the stale object.  Any source or generated
# header in the tree that is newer than the last successful codegen stamp
# therefore forces a full rebuild of that tree.
tree_stale() {
    local tree=$1 obj_dir=$2 name=$3
    local stamp_file=$obj_dir/build-flags.txt
    [ -f "$stamp_file" ] || return 0
    if [ -n "$(find "$tree" -type f \
        \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' \
           -o -name '*.inl' \) -newer "$stamp_file" -print -quit 2>/dev/null)" ]; then
        echo "[dxvk] $name source or header newer than cached objects; forcing full rebuild"
        return 0
    fi
    return 1
}
if [ "$full1" != 1 ] && tree_stale "$dxvk1" "$obj1" '1.10.3'; then full1=1; fi
if [ "$full3" != 1 ] && tree_stale "$dxvk3" "$obj3" '3.1.1'; then full3=1; fi
if [ "$fullll" != 1 ] && tree_stale "$dxvk_ll" "$objll" 'low-latency'; then fullll=1; fi

echo "[dxvk] variant $variant api $api -> $out"
echo "[dxvk] opt stage $dxvk_opt_stage: 1.10.3=-$opt1 3.1.1=-$opt3 low-latency=-$optll"
echo "[dxvk] pgo trees 1.10.3=$pgo_id1 3.1.1=$pgo_id3 low-latency=$pgo_idll kind $pgo_kind"
echo "[dxvk] lto $lto trees 1.10.3=$lto_on1 3.1.1=$lto_on3 low-latency=$lto_onll"
echo "[dxvk] ndk $ndk"
echo "[dxvk] ccache $ccache"
echo "[dxvk] jobs $jobs full $full"

run_probe() {
    local tree=$1 objdir=$2 name=$3 level=$4 force=$5
    shift 5
    local args=(--dxvk "$tree" --ndk "$ndk" --api "$api" --objdir "$objdir"
                --codegen --jobs "$jobs" --ccache "$ccache"
                --opt-level "$level")
    local f
    for f in "$@"; do args+=(--extra-flag "$f"); done
    if [ "$force" != 1 ]; then args+=(--stale-only); fi
    echo "[dxvk] compiling $name objects (-$level${*:+ $*})"
    "$probe" "${args[@]}"
}

run_probe "$dxvk1" "$obj1" '1.10.3' "$opt1" "$full1" ${pgo_flag1[@]+"${pgo_flag1[@]}"} ${lto_flag1[@]+"${lto_flag1[@]}"}
run_probe "$dxvk3" "$obj3" '3.1.1' "$opt3" "$full3" ${pgo_flag3[@]+"${pgo_flag3[@]}"} ${lto_flag3[@]+"${lto_flag3[@]}"}
run_probe "$dxvk_ll" "$objll" 'low-latency' "$optll" "$fullll" ${pgo_flagll[@]+"${pgo_flagll[@]}"} ${lto_flagll[@]+"${lto_flagll[@]}"}

objects1=(); objects3=(); objectsll=()
while IFS= read -r f; do objects1+=("$f"); done < <(find "$obj1" -type f -name '*.o' | LC_ALL=C sort)
while IFS= read -r f; do objects3+=("$f"); done < <(find "$obj3" -type f -name '*.o' | LC_ALL=C sort)
while IFS= read -r f; do objectsll+=("$f"); done < <(find "$objll" -type f -name '*.o' | LC_ALL=C sort)
[ "${#objects1[@]}" -ge 100 ] || { echo "[dxvk] only ${#objects1[@]} 1.10.3 objects; rerun with --full" >&2; exit 1; }
[ "${#objects3[@]}" -ge 190 ] || { echo "[dxvk] only ${#objects3[@]} 3.1.1 objects; rerun with --full" >&2; exit 1; }
[ "${#objectsll[@]}" -ge 201 ] || { echo "[dxvk] only ${#objectsll[@]} low-latency objects; rerun with --full" >&2; exit 1; }

# ---- intra-tree LTO merge -------------------------------------------------
# ld.lld -r is the step that turns the bitcode into native code and performs the
# inlining; -r keeps every global, so isolation still sees and renames the full
# API surface.  The merged object lives outside the object directory, so the
# per-tree object cache stays a plain list of translation units.
ldlld=$(wc3_ndk_tool "$ndk" ld.lld)
objcopy_lto=$(wc3_ndk_tool "$ndk" llvm-objcopy)
readobj_lto=$(wc3_ndk_tool "$ndk" llvm-readobj)
lto_merge() {
    local obj_dir=$1 out_obj=$2 name=$3
    local newest
    local -a inputs=()
    if [ -f "$out_obj" ]; then
        newest=$(find "$obj_dir" -type f -name '*.o' -newer "$out_obj" \
            -print -quit 2>/dev/null || true)
        if [ -z "$newest" ]; then
            echo "[dxvk] lto $name up to date"
            return 0
        fi
    fi
    while IFS= read -r f; do inputs+=("$f"); done \
        < <(find "$obj_dir" -type f -name '*.o' | LC_ALL=C sort)
    echo "[dxvk] lto $name: merging ${#inputs[@]} objects ($lto)"
    rm -f "$out_obj"
    "$ldlld" -r --lto-O2 -o "$out_obj" "${inputs[@]}"
    [ -f "$out_obj" ] || {
        echo "[dxvk] lto merge produced no object: $out_obj" >&2; exit 1; }
    # Fail closed if the merge left bitcode: llvm-objcopy cannot prefix a
    # bitcode object, and symbol isolation is not optional.
    magic=$(head -c 4 "$out_obj" | od -An -tx1 | tr -d ' \n')
    if [ "$magic" != "7f454c46" ]; then
        echo "[dxvk] lto merge left non-ELF object: $out_obj" >&2
        exit 1
    fi
    # ThinLTO emits SHT_LLVM_ADDRSIG so --icf=safe can fold address-untaken
    # functions.  llvm-objcopy cannot remap that section's symbol indices when
    # it applies the version prefix, which leaves sh_link=0 and makes the
    # product link fail on a fatal warning.  The section only carries ICF
    # guidance and is marked SHF_EXCLUDE, so dropping it here is safe: without
    # it lld treats the renderer symbols as address-significant, which is the
    # conservative choice, and LTO has already run its own optimizations.
    "$objcopy_lto" --remove-section=.llvm_addrsig "$out_obj"
    if "$readobj_lto" --sections "$out_obj" 2>/dev/null |
        grep -q 'SHT_LLVM_ADDRSIG'; then
        echo "[dxvk] lto merge kept SHT_LLVM_ADDRSIG: $out_obj" >&2
        exit 1
    fi
    echo "[dxvk] lto $name $(wc3_file_size "$out_obj") bytes"
}
if [ "$lto_on1" = 1 ]; then
    lto_merge "$obj1" "$out/lto-1.10.3.o" '1.10.3'
    objects1=("$out/lto-1.10.3.o")
fi
if [ "$lto_on3" = 1 ]; then
    lto_merge "$obj3" "$out/lto-3.1.1.o" '3.1.1'
    objects3=("$out/lto-3.1.1.o")
fi
if [ "$lto_onll" = 1 ]; then
    lto_merge "$objll" "$out/lto-low-latency.o" 'low-latency'
    objectsll=("$out/lto-low-latency.o")
fi
printf '%s' "$stamp1" > "$obj1/build-flags.txt"
printf '%s' "$stamp3" > "$obj3/build-flags.txt"
printf '%s' "$stampll" > "$objll/build-flags.txt"

# ---- Win32 surface --------------------------------------------------------
win32_src=$shim/dxvk_win32.cpp
win32_obj=$out/dxvk_win32.o
shim_stamp=$out/dxvk_win32.build-flags.txt
# The shim is the one TU that is never replayed through the probe, so its own
# codegen flags belong in the stamp: without them a change of this line would
# keep the cached object.  It follows the project floor of -O2 like every other
# target translation unit.
shim_opts=(-std=c++17 -O2 -fPIC -fshort-wchar -fdeclspec
           -DNOMINMAX -D_WIN32_WINNT=0xa00)
shim_stamp_value="api=$api ndk=$ndk shim=$(file_sha "$shim/dxvk_win32.cpp") hdrs=$shim_sha directx=$directx_sha opts=${shim_opts[*]} $tls_stamp"
needs_shim=0
if [ "$full" = 1 ] || [ ! -f "$win32_obj" ] ||
   [ ! -f "$shim_stamp" ] ||
   [ "$(cat "$shim_stamp")" != "$shim_stamp_value" ] ||
   [ "$win32_src" -nt "$win32_obj" ] ||
   [ "$shim/wc3_lowmem.h" -nt "$win32_obj" ]; then
    needs_shim=1
fi
if [ "$needs_shim" = 1 ]; then
    echo "[dxvk] compiling dxvk_win32.cpp ($variant)"
    "$ccache" "$bin/clang++" \
        "--target=aarch64-linux-android$api" "--sysroot=$sysroot" \
        "${shim_opts[@]}" \
        -I "$shim" -I "$directx" ${debug_flags[@]+"${debug_flags[@]}"} \
        -fno-emulated-tls -ftls-model=global-dynamic \
        -c "$win32_src" -o "$win32_obj"
    printf '%s' "$shim_stamp_value" > "$shim_stamp"
fi

# ---- archives and symbol isolation ---------------------------------------
ar=$(wc3_ndk_tool "$ndk" llvm-ar)
archive1=$out/libdxvk1.a
archive3=$out/libdxvk3.a
archivell=$out/libdxvkll.a
iso1=$out/libdxvk1_iso.a
iso3=$out/libdxvk3_iso.a
isoll=$out/libdxvkll_iso.a
rm -f "$archive1" "$archive3" "$archivell" "$iso1" "$iso3" "$isoll"

echo "[dxvk] archiving ${#objects1[@]} 1.10.3 objects"
"$ar" rcs "$archive1" "${objects1[@]}" "$win32_obj"
echo "[dxvk] archiving ${#objects3[@]} 3.1.1 objects"
"$ar" rcs "$archive3" "${objects3[@]}"
echo "[dxvk] archiving ${#objectsll[@]} low-latency objects"
"$ar" rcs "$archivell" "${objectsll[@]}"

export AR=$ar
export NM=$(wc3_ndk_tool "$ndk" llvm-nm)
export OBJCOPY=$(wc3_ndk_tool "$ndk" llvm-objcopy)
export TMPDIR=$build_root/tmp
echo '[dxvk] isolating 1.10.3 symbols'
"$isolate" wc3_dxvk1_ "$iso1" "$archive1"
echo '[dxvk] verifying WC3 markers in 1.10.3 archive'
need_archive "$iso1" 'WC3 DXVK: createDevice begin'
need_archive "$iso1" 'WC3 DXVK: vkCreateDevice result='
need_archive "$iso1" 'WC3 D3D9: InitialReset'
need_archive "$iso1" 'WC3 D3D9: missing adapter core features'
need_archive "$iso1" 'WC3 D3D9: BC formats usable='
echo '[dxvk] isolating 3.1.1 symbols'
"$isolate" wc3_dxvk3_ "$iso3" "$archive3"
echo '[dxvk] isolating low-latency symbols'
"$isolate" wc3_dxvkll_ "$isoll" "$archivell"

nm=$(wc3_ndk_tool "$ndk" llvm-nm)
for a in "$iso1" "$iso3" "$isoll"; do
    [ -f "$a" ] || { echo "[dxvk] archive was not produced: $a" >&2; exit 1; }
    # Whole output, not `nm | grep -q`: grep would exit on the first match,
    # nm would die of SIGPIPE and `pipefail` would turn the hit into a miss.
    undef="$("$nm" -u "$a" 2>/dev/null || true)"
    if grep -q '__emutls_get_address' <<<"$undef"; then
        echo "[dxvk] archive still references emulated TLS: $a" >&2
        exit 1
    fi
    echo "[dxvk] $(basename "$a") $(wc3_file_size "$a") bytes"
done
echo "[dxvk] built ($variant)"

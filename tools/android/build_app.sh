#!/usr/bin/env bash
# Build libwc3gameactivity.so for Android arm64.
#
# The native half is the same CMake target on every host.  On Termux/Linux/
# macOS the NDK prebuilt is selected automatically; on Windows/MSYS2 the
# launcher delegates to build_app.ps1 so the existing pipeline stays canonical.
# Release is the optimized product: -O3, ThinLTO, IRPGO, Polly and the
# layout/visibility profile.  The PGO training pass is not a variant: use
# --variant release --pgo generate, which writes build/android_app/release-pgo.
# Debug keeps the product code generation: Release build type, -O2, WC3_DEBUG=ON
# and config/debug_tags.txt.  Standard release also compiles vendored DXVK
# with the checked-in per-tree PGO profiles and ThinLTO; debug keeps -O2 with
# DXVK PGO/LTO off.  Override with WC3_DXVK_PGO/WC3_DXVK_LTO (for example
# WC3_DXVK_PGO=off WC3_DXVK_LTO=off for the historical baseline).
#
# Usage:
#   tools/android/build_app.sh [--variant release|debug|perf] [--profile perf]
#                              [--pgo off|generate|use]
#                              [--pgo-profile <file>] [--pgo-raw-dir <dir>]
#                              [--bolt-profile <file>]
#                              [--bolt-mode lite|full] [--no-bolt]
#                              [--corpus build/corpus-full]
#                              [--relift | --no-relift] [--aar <file>]
#                              [--ndk <dir>] [--cmake-args "<args>"] [--no-deps]
#                              [--selection on|off]
#                              [--dxvk-opt-stage 0..3]
#                              [--dxvk-opt-level O2|O3]
#
# --selection selects the explicit debug-only lab profile for the 24/40-unit
# selection corpus.  The default is off and release/perf reject on: the
# standard 12-unit game and every network session must use the unpatched
# corpus.  The on profile additionally requires WC3_SELECTION_CAP=24|40 at
# runtime and blocks guest sockets.
#
# --dxvk-opt-stage/-opt-level select the vendored DXVK codegen policy stage
# (BP-13.8); the default is stage 0, the historical baseline.  See
# third_party/dxvk/README.md, "Codegen policy".  WC3_DXVK_OPT_STAGE and
# WC3_DXVK_OPT_LEVEL set the same values from the environment.
#
# --bolt-profile links with --emit-relocs and runs llvm-bolt on the unstripped
# product .so (release only).  Release applies the checked-in portable profile
# by default; the image is larger (duplicate .eh_frame costs more than the
# layout saves) and the speed gain is not measured yet, but the profile remains
# part of the standard release pipeline.  The NDK 21.0.0 BOLT does not
# rewrite the R_AARCH64_RELATIVE addends that target the code it moves, so
# the step runs
# tools/android/bolt/patch_relocs.c afterwards: it maps every addend through the
# function ordinal of the two symbol tables, rewrites the packed
# SHT_ANDROID_RELA table in place and fails the build if any stale addend is
# left (see §13 of docs/research/BOLT_PROFILE_2026-12-13.md).  The profile file
# is either a portable "<function name> <samples>" list, whose names are
# resolved to entry addresses in the binary being rewritten, or a
# pre-aggregated ".pa" of "B <outside> <entry> <count> 0" records.
# tools/android/bolt/ holds the portable profile from the 2026-12-13 capture;
# release applies it by default.  Pass --bolt-profile <file> to override it or
# --no-bolt for an explicit A/B/debug build without BOLT.  The .so in the
# build tree is replaced by the BOLT copy, the original stays as
# libwc3gameactivity.so.prebolt.  perf2bolt is not used: it needs an external
# perf that Termux, the NDK and the device do not provide.  Why the pipeline
# looks like this: docs/research/BOLT_PROFILE_2026-12-13.md.
#
# --bolt-mode chooses how much of the image BOLT rewrites.  full (default)
# builds a CFG for every function and lays the whole .text out again, reusing
# the original text in place (-use-old-text) so no dead copy stays in the
# package; lite builds a CFG only for the functions the profile names and moves
# those to the front, keeping the old text.  Before BOLT runs, the linked image
# gets a size-preserving CFI rewrite (tools/android/bolt/patch_eh_frame.c) for
# the one FDE that NDK-BOLT 21.0.0 cannot annotate; see
# docs/research/BOLT_PROFILE_2026-12-13.md.
#
# --profile perf is the PM-14 measurement profile (BV-15/ADR-040): release
# code generation and release hygiene plus -DWC3_PERF=ON, packaged under the
# product package id with a debuggable manifest so a profiler can attach.  It
# is never shipped and the PowerShell pipeline does not implement it.
#
# --no-deps skips the lift-tools/adrenotools bootstrap.  DXVK is target code,
# not a bootstrap dependency: its archives are always built and verified so a
# patched DXVK source can never be skipped silently.
#
# Release defaults to --pgo use.  Debug rejects any non-off PGO mode.
#
# By default the native job count is derived from the reachable distcc
# workers; WC3_DIST_AUTO=0 forces a local build.  There is no --jobs or
# --no-dist switch.
#
# Exit codes: 0 built, 1 failure, 2 unavailable (SDK/NDK/CMake/AAR).
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$root/tools/lib/wc3_env.sh"

variant=debug
pgo=""
pgo_profile=build/pgo/wc3.profdata
pgo_raw_dir=${WC3_PGO_RAW_DIR:-/data/data/wc3.recomp/files/pgo}
bolt_profile=""
bolt_mode=full
no_bolt=0
jobs=""
corpus=build/corpus-full
corpus_mode=auto
aar=""
ndk_arg=""
no_deps=0
cmake_args=()
selection=off
# DXVK codegen policy (BP-13.8).  Empty keeps the build_dxvk.sh default: -O2
# for every renderer tree; levels below -O2 are rejected.  See
# third_party/dxvk/README.md, "Codegen policy".  PGO is a separate axis:
# WC3_DXVK_PGO=generate instruments the renderer trees for the training build,
# =use compiles them against the matching profile.  Standard release/perf
# enables PGO use and ThinLTO; debug keeps both off.  An explicit environment
# value always wins (for example WC3_DXVK_PGO=off WC3_DXVK_LTO=off).
dxvk_opt_stage=${WC3_DXVK_OPT_STAGE:-}
dxvk_opt_level=${WC3_DXVK_OPT_LEVEL:-}
dxvk_pgo=${WC3_DXVK_PGO:-}
dxvk_pgo_profile=${WC3_DXVK_PGO_PROFILE:-}
# DXVK 1.10.3 and the 3.x trees have different implementations; never merge
# their profiles.  The checked-in split profiles follow the tree split:
# 1.10.3 uses wc3-dxvk1.profdata, both 3.x trees use wc3-dxvkll.profdata.
dxvk_pgo_profile_1=${WC3_DXVK_PGO_PROFILE_1:-}
dxvk_pgo_profile_3=${WC3_DXVK_PGO_PROFILE_3:-}
dxvk_pgo_profile_ll=${WC3_DXVK_PGO_PROFILE_LL:-}
dxvk_pgo_kind=${WC3_DXVK_PGO_KIND:-ir}
dxvk_pgo_trees=${WC3_DXVK_PGO_TREES:-all}
# DXVK LTO is a third, independent axis: the selected trees are compiled to
# bitcode and merged per tree by ld.lld -r, which is where the inlining runs.
# It stays inside one tree because symbol isolation renames globals with
# llvm-objcopy, which cannot read bitcode.  Standard release/perf uses ThinLTO
# on all three trees; debug keeps it off.
dxvk_lto=${WC3_DXVK_LTO:-}
dxvk_lto_trees=${WC3_DXVK_LTO_TREES:-all}

while [ $# -gt 0 ]; do
    case "$1" in
        --variant) variant=${2:-}; shift 2 ;;
        --variant=*) variant=${1#*=}; shift ;;
        --profile)
            # PM-14 spelling: only the measurement variant has a profile name.
            [ "${2:-}" = perf ] || {
                echo "build_app.sh: --profile accepts only 'perf'" >&2; exit 1; }
            variant=perf; shift 2 ;;
        --profile=*)
            [ "${1#*=}" = perf ] || {
                echo "build_app.sh: --profile accepts only 'perf'" >&2; exit 1; }
            variant=perf; shift ;;
        --pgo) pgo=${2:-}; shift 2 ;;
        --pgo=*) pgo=${1#*=}; shift ;;
        --pgo-profile) pgo_profile=${2:-}; shift 2 ;;
        --pgo-profile=*) pgo_profile=${1#*=}; shift ;;
        --pgo-raw-dir) pgo_raw_dir=${2:-}; shift 2 ;;
        --pgo-raw-dir=*) pgo_raw_dir=${1#*=}; shift ;;
        --bolt-profile) bolt_profile=${2:-}; shift 2 ;;
        --bolt-profile=*) bolt_profile=${1#*=}; shift ;;
        --bolt-mode) bolt_mode=${2:-}; shift 2 ;;
        --bolt-mode=*) bolt_mode=${1#*=}; shift ;;
        --no-bolt) no_bolt=1; shift ;;
        --corpus) corpus=${2:-}; shift 2 ;;
        --corpus=*) corpus=${1#*=}; shift ;;
        --relift) corpus_mode=relift; shift ;;
        --no-relift) corpus_mode=no-relift; shift ;;
        --aar) aar=${2:-}; shift 2 ;;
        --aar=*) aar=${1#*=}; shift ;;
        --ndk) ndk_arg=${2:-}; shift 2 ;;
        --ndk=*) ndk_arg=${1#*=}; shift ;;
        --cmake-args) read -r -a _extra <<<"${2:-}"; cmake_args+=(${_extra[@]+"${_extra[@]}"}); shift 2 ;;
        --cmake-args=*) read -r -a _extra <<<"${1#*=}"; cmake_args+=(${_extra[@]+"${_extra[@]}"}); shift ;;
        --no-deps) no_deps=1; shift ;;
        --selection) selection=${2:-}; shift 2 ;;
        --selection=*) selection=${1#*=}; shift ;;
        --dxvk-opt-stage) dxvk_opt_stage=${2:-}; shift 2 ;;
        --dxvk-opt-stage=*) dxvk_opt_stage=${1#*=}; shift ;;
        --dxvk-opt-level) dxvk_opt_level=${2:-}; shift 2 ;;
        --dxvk-opt-level=*) dxvk_opt_level=${1#*=}; shift ;;
        -h|--help)
            sed -n '2,/^[^#]/p' "$0" | sed '$d'
            exit 0 ;;
        *) echo "build_app.sh: unknown argument: $1" >&2; exit 1 ;;
    esac
done
case "$variant" in release|debug|perf) ;;
    *) echo "build_app.sh: bad variant: $variant" >&2; exit 1 ;;
esac
case "$bolt_mode" in lite|full) ;;
    *) echo "build_app.sh: bad BOLT mode: $bolt_mode" >&2; exit 1 ;;
esac
is_debug=0; [ "$variant" = debug ] && is_debug=1
is_perf=0; [ "$variant" = perf ] && is_perf=1
# The 12/24/40 selection corpus is structural, so it cannot be neutralized by
# a runtime flag.  It is an explicit debug-only lab opt-in; release, perf and
# default debug builds use the exact unpatched 12-unit corpus.
case "$selection" in
    on|off) ;;
    *) echo "build_app.sh: bad selection mode: $selection (on|off)" >&2; exit 1 ;;
esac
if [ "$selection" = on ] && [ "$is_debug" = 0 ]; then
    echo "build_app.sh: selection profile is an explicit debug-only lab opt-in; release/perf builds must use --selection off" >&2
    exit 1
fi
selection_cmake=OFF
[ "$selection" = on ] && selection_cmake=ON
# Release-equivalent code generation (release and perf) consumes the DXVK
# PGO profiles and ThinLTO by default; debug keeps the conservative O2-only
# renderer.  Explicit WC3_DXVK_PGO/WC3_DXVK_LTO values remain authoritative.
if [ "$is_debug" = 1 ]; then
    dxvk_pgo=${dxvk_pgo:-off}
    dxvk_lto=${dxvk_lto:-off}
else
    dxvk_pgo=${dxvk_pgo:-use}
    dxvk_lto=${dxvk_lto:-thin}
fi
if [ "$dxvk_pgo" = use ]; then
    # WC3_DXVK_PGO_PROFILE is the explicit all-tree override; otherwise use
    # the checked-in per-tree profiles, filling only the trees left unset.
    if [ -n "$dxvk_pgo_profile" ]; then
        dxvk_pgo_profile_1=${dxvk_pgo_profile_1:-$dxvk_pgo_profile}
        dxvk_pgo_profile_3=${dxvk_pgo_profile_3:-$dxvk_pgo_profile}
        dxvk_pgo_profile_ll=${dxvk_pgo_profile_ll:-$dxvk_pgo_profile}
    else
        dxvk_pgo_profile_1=${dxvk_pgo_profile_1:-build/pgo/wc3-dxvk1.profdata}
        dxvk_pgo_profile_3=${dxvk_pgo_profile_3:-build/pgo/wc3-dxvkll.profdata}
        dxvk_pgo_profile_ll=${dxvk_pgo_profile_ll:-build/pgo/wc3-dxvkll.profdata}
    fi
fi
# perf is release-equivalent code generation, so it consumes the same PGO
# profile as release.  The training pass itself stays a release-only mode.
case "$pgo" in
    '') if [ "$variant" = release ] || [ "$is_perf" = 1 ]; then pgo=use; else pgo=off; fi ;;
    off|generate|use) ;;
    *) echo "build_app.sh: bad PGO mode: $pgo" >&2; exit 1 ;;
esac
if [ "$is_debug" = 1 ] && [ "$pgo" != off ]; then
    echo "build_app.sh: --pgo is only valid with --variant release" >&2
    exit 1
fi
if [ "$is_perf" = 1 ] && [ "$pgo" = generate ]; then
    echo "build_app.sh: --pgo generate is the release training pass, not a perf build" >&2
    exit 1
fi
# Relative profile paths are relative to the repository root, matching
# build_app.ps1 and build_dist.ps1, not to the caller's current directory.
pgo_profile_path=$pgo_profile
case "$pgo_profile_path" in
    /*|[A-Za-z]:[\\/]*) ;;
    *) pgo_profile_path=$root/$pgo_profile_path ;;
esac
is_profile=0
if [ "$pgo" = generate ]; then is_profile=1; fi
if [ "$pgo" = use ] && [ "${WC3_PGO_SCOPE:-all}" = renderer ]; then is_profile=1; fi
if [ "${WC3_PGO_SCOPE:-all}" = renderer ] && [ "$dxvk_pgo" != generate ]; then
    echo 'build_app.sh: WC3_PGO_SCOPE=renderer needs WC3_DXVK_PGO=generate' >&2
    exit 1
fi
# The training pass keeps WC3_VARIANT=release.  A full training build gets its
# own object cache (release-pgo) because every product object carries counters.
# Renderer-only training instruments nothing in the product: it reuses the
# product cache and only relinks, so its APK is named separately and can never
# be taken for the final release product.
artifact_dir=$variant
if [ "$is_profile" = 1 ]; then
    if [ "${WC3_PGO_SCOPE:-all}" = renderer ]; then
        artifact_variant=release-train
    else
        artifact_variant=release-pgo
        artifact_dir=$artifact_variant
    fi
else
    artifact_variant=$variant
fi
# build_apk.sh reads its native library from this directory, so the --no-bolt
# release rename must match there exactly.  Keeping the A/B image out of the
# product directory also means a product build never inherits it.
if [ "$variant" = release ] && [ "$is_profile" = 0 ] && [ "$no_bolt" = 1 ]; then
    artifact_variant=release-nobolt
    echo 'build_app.sh: --no-bolt release is an A/B image, not the product' >&2
fi
# BOLT is part of the standard release pipeline: release applies the
# checked-in portable profile without a flag.  --bolt-profile <file> overrides
# it; --no-bolt is the explicit escape hatch for A/B or debugging.  The
# training pass (--pgo generate) never runs BOLT.  The image is larger (the
# duplicate .eh_frame costs more than the layout saves) and the speed gain is
# not measured yet; the stale R_AARCH64_RELATIVE addends of the NDK 21.0.0
# BOLT (measured: 0 of 324 795 rewritten) are repaired afterwards by
# tools/android/bolt/patch_relocs.c, and the gate below rejects any image the
# repair could not map.  The profile lives in tools/android/bolt/.
# A ".pa" file is pre-aggregated and used as-is; every other file is read as
# the portable "<function name> <samples>" list.
# Relative profile paths are resolved against the repository root, like --pgo.
if [ "$no_bolt" = 1 ]; then
    bolt_profile=""
elif [ "$variant" = release ] && [ "$is_profile" = 0 ] &&
     [ -z "$bolt_profile" ]; then
    bolt_profile=tools/android/bolt/wc3-1.27b-taskclock.profile
fi
if [ -n "$bolt_profile" ]; then
    case "$bolt_profile" in
        /*|[A-Za-z]:[\\/]*) ;;
        *) bolt_profile=$root/$bolt_profile ;;
    esac
fi
# Probe the configured distcc workers (ideapad and ideacentre) by default.
# WC3_DIST_AUTO=0 is the documented local-build escape hatch; keep it and
# discard any transport inherited from a parent build.
: "${WC3_DIST_AUTO:=1}"
export WC3_DIST_AUTO
. "$root/tools/dist/distcc_env.sh"
if [ "$WC3_DIST_AUTO" = 0 ]; then
    wc3_dist_clear_env
fi
[ -n "$aar" ] || aar=${WC3_GAMEACTIVITY_AAR:-}

if [ "$WC3_IS_WINDOWS" = 1 ]; then
    if [ "$is_perf" = 1 ]; then
        echo "build_app.sh: --profile perf is implemented only in the POSIX pipeline; build_app.ps1 has no perf variant" >&2
        exit 2
    fi
    # BOLT is a post-link step of the POSIX pipeline; build_app.ps1 has none.
    # A product release must never leave this host without BOLT, so fail; the
    # PGO training pass and perf never run BOLT by contract and stay allowed.
    # --bolt-profile requests a BOLT image this path cannot produce.
    if { [ "$variant" = release ] && [ "$is_profile" = 0 ]; } ||
       [ -n "$bolt_profile" ]; then
        echo 'build_app.sh: release and --bolt-profile/--no-bolt need the POSIX BOLT step; build_app.ps1 implements no BOLT' >&2
        echo 'build_app.sh: build release on Termux/Linux, or use --variant debug on this host' >&2
        exit 2
    fi
    if [ -n "${WC3_SDK:-}" ]; then
        sdk_win=$(wc3_win_path "$(wc3_abs "$WC3_SDK")")
        export WC3_SDK=$sdk_win
        export ANDROID_HOME=$sdk_win
        export ANDROID_SDK_ROOT=$sdk_win
    fi
    if [ -n "$ndk_arg" ]; then
        ndk_win=$(wc3_win_path "$(wc3_abs "$ndk_arg")")
        export WC3_NDK=$ndk_win
        export ANDROID_NDK_HOME=$ndk_win
        export ANDROID_NDK_ROOT=$ndk_win
    elif [ -n "${WC3_NDK:-}" ]; then
        ndk_win=$(wc3_win_path "$(wc3_abs "$WC3_NDK")")
        export WC3_NDK=$ndk_win
        export ANDROID_NDK_HOME=$ndk_win
        export ANDROID_NDK_ROOT=$ndk_win
    fi
    if [ -n "${WC3_ADRENOTOOLS_DIR:-}" ]; then
        export WC3_ADRENOTOOLS_DIR=$(wc3_win_path "$(wc3_abs "$WC3_ADRENOTOOLS_DIR")")
    fi
    [ -n "${WC3_CMAKE:-}" ] && export WC3_CMAKE=$(wc3_win_arg_path "$WC3_CMAKE")
    [ -n "${WC3_NINJA:-}" ] && export WC3_NINJA=$(wc3_win_arg_path "$WC3_NINJA")
    if [ "$no_deps" = 0 ] &&
       { [ ! -f "$root/build/lift-tools/dxvk_android_probe.exe" ] ||
         wc3_lift_tools_stale; }; then
        "$root/tools/lift/build_tools.sh"
    fi
    ps_args=(-Variant "$variant")
    [ "$variant" = release ] && ps_args+=(-Pgo "$pgo")
    [ "$pgo" = use ] && ps_args+=(-PgoProfile "$(wc3_win_arg_path "$(wc3_abs "$pgo_profile_path")")")
    [ "$pgo" = generate ] && ps_args+=(-PgoRawDir "$pgo_raw_dir")
    [ "$corpus" != build/corpus-full ] &&
        ps_args+=(-CorpusRoot "$(wc3_win_arg_path "$(wc3_abs "$corpus")")")
    [ -n "$aar" ] &&
        ps_args+=(-GamesActivityAar "$(wc3_win_arg_path "$(wc3_abs "$aar")")")
    # Leave the native job count unset so build_app.ps1 can use every local
    # and distributed slot.
    [ "${#cmake_args[@]}" -gt 0 ] && ps_args+=(-CMakeArgs "${cmake_args[*]}")
    wc3_delegate_ps1 tools/android/build_app.ps1 "${ps_args[@]}"
    exit $?
fi

ndk=$(wc3_find_ndk "$ndk_arg") || {
    echo "[app] unavailable: Android NDK (${WC3_HOST_TAG:-unknown host}) not found" >&2
    exit 2
}
sdk=$(wc3_find_sdk 2>/dev/null || true)
cmake=$(wc3_find_cmake) || { echo '[app] unavailable: cmake not found' >&2; exit 2; }
ninja=$(wc3_find_ninja "$sdk") || { echo '[app] unavailable: ninja not found' >&2; exit 2; }
ccache=$(wc3_find_ccache) || {
    echo '[app] unavailable: ccache not found (BP-12)' >&2; exit 2; }
python=$(wc3_find_python) || { echo '[app] unavailable: python3 not found' >&2; exit 2; }
bin=$(wc3_ndk_bin "$ndk")
toolchain=$ndk/build/cmake/android.toolchain.cmake
[ -f "$toolchain" ] || { echo "[app] unavailable: $toolchain" >&2; exit 2; }

corpus_abs=$(wc3_abs "$corpus")

out=$root/build/android_app/$artifact_dir
cmake_dir=$out/cmake
ga=$out/gameactivity-aar
# The training pass shares the release DXVK archives: only the native profile
# instrumentation differs, not the renderer.  The perf build is release
# code generation too, so it uses the release archives (BV-14).
if [ "$variant" = debug ]; then dxvk_variant=debug; else dxvk_variant=release; fi
if [ -n "${WC3_ADRENOTOOLS_DIR:-}" ]; then
    adrenotools_dir=$(wc3_abs "$WC3_ADRENOTOOLS_DIR")
else
    adrenotools_dir=$root/build/android-shared/adrenotools
fi
mkdir -p "$out" "$cmake_dir"

# Resolve the GameActivity AAR before the expensive dependency builds so a
# clean host fails immediately when the Gradle/Maven cache is empty.
if [ -z "$aar" ]; then
    aar=$(wc3_find_gameactivity_aar "$out" || true)
    if [ -z "$aar" ] && [ "$artifact_variant" != "$variant" ]; then
        aar=$(wc3_find_gameactivity_aar \
            "$root/build/android_app/$variant" || true)
    fi
fi
[ -n "$aar" ] && [ -f "$aar" ] || {
    echo '[app] unavailable: games-activity-4.4.2.aar not found; pass --aar' >&2; exit 2; }
aar=$(wc3_abs "$aar")
if [ "$aar" != "$out/games-activity-4.4.2.aar" ]; then
    cp "$aar" "$out/games-activity-4.4.2.aar"
fi
pom=$(wc3_find_gameactivity_pom "$out" || true)
if [ -z "$pom" ] && [ "$artifact_variant" != "$variant" ]; then
    pom=$(wc3_find_gameactivity_pom \
        "$root/build/android_app/$variant" || true)
fi
if [ -n "$pom" ]; then
    pom=$(wc3_abs "$pom")
    if [ "$pom" != "$out/games-activity-4.4.2.pom" ]; then
        cp "$pom" "$out/games-activity-4.4.2.pom"
    fi
fi
if [ ! -d "$ga/prefab" ] || [ "$aar" -nt "$ga/prefab" ]; then
    rm -rf "$ga"; mkdir -p "$ga"
    "$python" -m zipfile -e "$aar" "$ga"
fi

# Start the distcc workers before the dependency builds so DXVK, adrenotools
# and the corpus all share them.  Every worker is optional: an unreachable
# worker leaves the exact same build running locally.
if [ "$WC3_IS_WINDOWS" = 0 ]; then
    WC3_DIST_NDK_ROOT=${WC3_DIST_NDK_ROOT:-$ndk}
    export WC3_DIST_NDK_ROOT
    if wc3_dist_enable "$variant"; then
        trap 'wc3_dist_cleanup' EXIT
        [ -n "$jobs" ] || jobs=$WC3_DIST_JOBS_EFFECTIVE
    else
        # The parent already probed the workers and found none usable.  Keep
        # the local fallback for this invocation and do not make every nested
        # target repeat the same timeout; a standalone target still probes.
        export WC3_DIST_AUTO=0
    fi
fi
if [ -z "$jobs" ] || ! [ "$jobs" -gt 0 ] 2>/dev/null; then
    if [ -n "${WC3_DIST_JOBS:-}" ] && [ "$WC3_DIST_JOBS" -gt 0 ] 2>/dev/null; then
        jobs=$WC3_DIST_JOBS
    else
        jobs=$(wc3_cpu_count)
    fi
fi

if [ "$no_deps" = 0 ]; then
    if [ ! -f "$(wc3_lift_tool jobpool)" ] ||
       [ ! -f "$(wc3_lift_tool dxvk_android_probe)" ] ||
       wc3_lift_tools_stale; then
        "$root/tools/lift/build_tools.sh"
    fi
    if [ -z "${WC3_ADRENOTOOLS_DIR:-}" ] &&
       { [ ! -f "$adrenotools_dir/libadrenotools.a" ] ||
         [ ! -f "$adrenotools_dir/liblinkernsbypass.a" ]; }; then
        "$root/tools/android/build_adrenotools.sh"
    fi
fi

# Reuse the relifted corpus while its sealed identity and the local lifter
# stamp match.  The default corpus is rebuilt cleanly when a lift input
# changed; a custom --corpus is never deleted implicitly.  The helper removes
# corpus-full-work and the per-variant generated C copies before a relift, so
# a stale corpus cannot accumulate beside the new one.
case "$corpus_mode" in
    relift) corpus_ensure_mode=--relift ;;
    no-relift) corpus_ensure_mode=--no-relift ;;
    *)
        if [ "$corpus" = build/corpus-full ]; then
            corpus_ensure_mode=--ensure
        else
            corpus_ensure_mode=--no-relift
        fi ;;
esac
"$python" "$root/tools/lift/corpus_ensure.py" --root "$root" \
    --corpus "$corpus_abs" "$corpus_ensure_mode" || exit 1
# --ensure can create the default corpus.  Resolve the path again so the
# configure step never receives a relative path from before the relift.
corpus_abs=$(wc3_abs "$corpus")

# DXVK is target code, not a bootstrap dependency.  Keep this outside the
# --no-deps block: otherwise a stale libdxvk1_iso.a silently links old D3D9
# code and the Mali feature negotiation never reaches the APK.
if [ -n "$dxvk_pgo_profile_1$dxvk_pgo_profile_3$dxvk_pgo_profile_ll" ]; then
    dxvk_pgo_profile_arg="1=${dxvk_pgo_profile_1:-$dxvk_pgo_profile},3=${dxvk_pgo_profile_3:-$dxvk_pgo_profile},ll=${dxvk_pgo_profile_ll:-$dxvk_pgo_profile}"
else
    dxvk_pgo_profile_arg=${dxvk_pgo_profile:-build/pgo/wc3.profdata}
fi
"$root/tools/android/build_dxvk.sh" --variant "$dxvk_variant" \
    ${dxvk_opt_stage:+--opt-stage "$dxvk_opt_stage"} \
    ${dxvk_opt_level:+--opt-level "$dxvk_opt_level"} \
    --pgo "$dxvk_pgo" --pgo-profile "$dxvk_pgo_profile_arg" \
    --pgo-kind "$dxvk_pgo_kind" --pgo-trees "$dxvk_pgo_trees" \
    --lto "$dxvk_lto" --lto-trees "$dxvk_lto_trees"
for f in libadrenotools.a liblinkernsbypass.a; do
    [ -f "$adrenotools_dir/$f" ] || {
        echo "[app] unavailable: $adrenotools_dir/$f; run tools/android/build_adrenotools.sh" >&2
        exit 2; }
done
for a in libdxvk1_iso.a libdxvk3_iso.a libdxvkll_iso.a; do
    [ -f "$root/build/android/dxvk/$dxvk_variant/$a" ] || {
        echo "[app] unavailable: build/android/dxvk/$dxvk_variant/$a; run tools/android/build_dxvk.sh --variant $dxvk_variant" >&2
        exit 2; }
done
# A present archive is not enough: it must be the WC3-patched 1.10.3 build.
# This is the fast failure for a --no-deps or cached-archive build.
dxvk1_iso=$root/build/android/dxvk/$dxvk_variant/libdxvk1_iso.a
for m in \
    'WC3 DXVK: createDevice begin' \
    'WC3 DXVK: vkCreateDevice result=' \
    'WC3 D3D9: InitialReset' \
    'WC3 D3D9: missing adapter core features' \
    'WC3 D3D9: BC formats usable='; do
    grep -a -q -F -- "$m" "$dxvk1_iso" || {
        echo "[app] DXVK archive is stale: $dxvk1_iso lacks '$m'" >&2
        echo "[app] rebuild: tools/android/build_dxvk.sh --variant $dxvk_variant --full" >&2
        exit 1; }
done

# Parse and validate the debug tag registry exactly like build_app.ps1.
debug_tags=""
if [ "$is_debug" = 1 ]; then
    tag_file=$root/config/debug_tags.txt
    [ -f "$tag_file" ] || { echo "[app] debug tag file missing: $tag_file" >&2; exit 1; }
    declared=$(grep -oE '#define[[:space:]]+WC3_DEBUG_[A-Za-z0-9_]+' \
        "$root/runtime/diag/wc3_debug.h" | sed -E 's/.*WC3_DEBUG_//' | sort -u || true)
    tags=$(sed 's/#.*//' "$tag_file" | tr ';,' '\n' |
        sed 's/[[:space:]]//g' | sed '/^$/d' | tr '[:lower:]' '[:upper:]')
    for t in $tags; do
        if ! grep -qx "$t" <<<"$declared"; then
            echo "[app] unknown debug tag '$t' in $tag_file" >&2; exit 1
        fi
    done
    debug_tags=$(echo "$tags" | paste -sd ';' -)
fi

# NDK r29-aarch64 bundles LLD 21.0.0, which segfaults while computing
# --gc-sections/--icf over the full 200k-function product.  Termux's native
# aarch64 LLD links the same objects and flags.  Other hosts can opt in with
# WC3_LD_PATH; the NDK remains the default everywhere else.
ld_path=${WC3_LD_PATH:-}
if [ -z "$ld_path" ] && [ "$WC3_IS_TERMUX" = 1 ]; then
    if [ -x "${PREFIX:-}/bin/ld.lld" ]; then
        ld_path=${PREFIX:-}/bin/ld.lld
    elif command -v ld.lld >/dev/null 2>&1; then
        ld_path=$(command -v ld.lld)
    fi
fi
if [ -n "$ld_path" ]; then
    [ -x "$ld_path" ] || {
        echo "[app] WC3_LD_PATH is not executable: $ld_path" >&2; exit 2; }
fi

# Release is the optimized product.  The internal training pass keeps the same
# O3/codegen base but skips LTO and profile-use layout decisions.  Debug keeps
# the conservative profile.  The perf build (BV-14) is release code generation:
# the same branch, with -DWC3_PERF=ON passed to CMake below.
pgo_configure=()
if [ "$variant" = release ] || [ "$is_perf" = 1 ]; then
    pgo_kind=ir
    opt_level=O3
    corpus_opt_level=O3
    omit_frame_pointer=ON
    polly=ON
    # AArch64 machine outliner: only +1/+2 instruction growth in a handful of
    # functions on the regression-heavy chunks, .text ~33% smaller.  Enabled
    # by explicit user request; --cmake-args can override for an A/B.
    machine_outliner=ON
    hidden_visibility=ON
    no_semantic_interposition=ON
    lto=THIN
    lto_opt_level=O3
    lto_whole_program_visibility=ON
    thinlto_cache=ON
    call_graph_sort=cdsort
    split_machine_functions=OFF
    if [ "$pgo" = generate ]; then
        lto=OFF
        lto_whole_program_visibility=OFF
        thinlto_cache=OFF
        call_graph_sort=none
        pgo_configure+=(-DWC3_PGO_MODE=generate "-DWC3_PGO_RAW_DIR=$pgo_raw_dir"
                        "-DWC3_PGO_SCOPE=${WC3_PGO_SCOPE:-all}")
    elif [ "$pgo" = use ]; then
        split_machine_functions=ON
        profile_abs=$(wc3_abs "$pgo_profile_path")
        [ -f "$profile_abs" ] || {
            echo "[app] PGO profile not found: $profile_abs (run --pgo generate first)" >&2
            exit 1; }
        profdata=$(wc3_ndk_tool "$ndk" llvm-profdata)
        [ -x "$profdata" ] || {
            echo "[app] llvm-profdata not found in NDK: $profdata" >&2
            exit 2; }
        level=$("$profdata" show "$profile_abs" 2>/dev/null |
            sed -n 's/.*Instrumentation level:[[:space:]]*//p' | head -n 1 || true)
        case "$level" in
            IR*) actual_pgo_kind=ir ;;
            Front-end*) actual_pgo_kind=instr ;;
            *) actual_pgo_kind="" ;;
        esac
        [ "$actual_pgo_kind" = "$pgo_kind" ] || {
            echo "[app] PGO profile kind '$actual_pgo_kind' does not match '$pgo_kind'" >&2
            exit 1; }
        pgo_configure+=(-DWC3_PGO_MODE=use "-DWC3_PGO_PROFILE=$profile_abs"
                        "-DWC3_PGO_SCOPE=${WC3_PGO_SCOPE:-all}")
        if [ "${WC3_PGO_SCOPE:-all}" = renderer ]; then
            # The product codegen stays profile-use; only the runtime is linked
            # so the renderer counters collected by the training APK are
            # written to the device.
            pgo_configure+=("-DWC3_PGO_RAW_DIR=$pgo_raw_dir")
        fi
    else
        pgo_configure+=(-DWC3_PGO_MODE=off)
    fi
else
    pgo_kind=instr
    opt_level=O2
    corpus_opt_level=O2
    omit_frame_pointer=OFF
    polly=OFF
    machine_outliner=OFF
    hidden_visibility=OFF
    no_semantic_interposition=OFF
    lto=OFF
    lto_opt_level=O2
    lto_whole_program_visibility=OFF
    thinlto_cache=OFF
    call_graph_sort=none
    split_machine_functions=OFF
    pgo_configure+=(-DWC3_PGO_MODE=off)
fi

# BOLT rewrites the linked image and needs the relocations that lld keeps only
# with --emit-relocs.  It is a post-link step, so the flag list above is
# unchanged; only the linker output grows.
emit_relocs=OFF
if [ -n "$bolt_profile" ]; then
    [ "$variant" = release ] || {
        echo '[app] --bolt-profile is release-only' >&2; exit 1; }
    [ -f "$bolt_profile" ] || {
        echo "[app] BOLT profile not found: $bolt_profile" >&2; exit 1; }
    emit_relocs=ON
fi

configure=(
    -S "$root" -B "$cmake_dir" -G Ninja
    "-DCMAKE_MAKE_PROGRAM=$ninja"
    "-DWC3_CCACHE=$ccache"
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain"
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 "-DANDROID_NDK=$ndk"
    -DCMAKE_BUILD_TYPE=Release
    "-DWC3_VARIANT=$([ "$is_perf" = 1 ] && echo release || echo "$variant")"
    "-DWC3_DEBUG=$([ "$is_debug" = 1 ] && echo ON || echo OFF)"
    "-DWC3_PERF=$([ "$is_perf" = 1 ] && echo ON || echo OFF)"
    "-DWC3_DEBUG_TAGS=$debug_tags"
    -DWC3_USE_CCACHE=ON -DWC3_REQUIRE_CCACHE=ON
    -DWC3_BUILD_PLATFORM_TEST=OFF -DWC3_BUILD_APP=ON
    "-DGAMEACTIVITY_ROOT=$ga"
    "-DWC3_RELIFTED_CORPUS_ROOT=$corpus_abs"
    -DWC3_W3L_COMPAT=ON -DWC3_W3L_PROFILE=rubattle -DWC3_W3L_LATENCY=100
    "-DWC3_SELECTION=$selection_cmake"
    -DWC3_PATCH_PIPELINE=ON
    # Codegen optimizations adopted on 2026-11-21 by explicit user request.
    # -CMakeArgs, appended below, can still override any of them for A/B.
    -DWC3_OUTLINE_CLEAN_DRAIN=ON
    # W9/P-23 lazy PF (2026-12-14).  CPU.pf keeps the result byte and WC3_PF(c)
    # converts, which drops parity8() from ~154k static flag sites.  The gate in
    # cmake/Wc3ReliftedCorpus.cmake refuses a corpus whose generated C reads
    # CPU.pf directly, so this cannot silently lose the parity bit.  The gain
    # is unmeasured (PM-19); pass -DWC3_LAZY_PF=OFF via --cmake-args for an A/B.
    -DWC3_LAZY_PF=ON
    -DWC3_LEAF_GS_COOKIE=ON
    -DWC3_GUEST_BASE_LOCAL=ON
    -DWC3_CORPUS_WERROR=OFF
    "-DWC3_CORPUS_JOBS=$jobs"
    -DWC3_CORPUS_RETRIES=5
    "-DWC3_LTO=$lto" "${pgo_configure[@]}" "-DWC3_PGO_KIND=$pgo_kind"
    "-DWC3_OPT_LEVEL=$opt_level" "-DWC3_CORPUS_OPT_LEVEL=$corpus_opt_level" -DWC3_MTUNE=
    "-DWC3_OMIT_FRAME_POINTER=$omit_frame_pointer"
    "-DWC3_SPLIT_MACHINE_FUNCTIONS=$split_machine_functions"
    "-DWC3_CALL_GRAPH_SORT=$call_graph_sort" "-DWC3_LTO_OPT_LEVEL=$lto_opt_level"
    "-DWC3_LTO_WHOLE_PROGRAM_VISIBILITY=$lto_whole_program_visibility"
    "-DWC3_THINLTO_CACHE=$thinlto_cache"
    -DWC3_EMIT_RELOCS=$emit_relocs "-DWC3_POLLY=$polly"
    "-DWC3_CORPUS_MACHINE_OUTLINER=$machine_outliner"
    "-DWC3_HIDDEN_VISIBILITY=$hidden_visibility"
    "-DWC3_NO_SEMANTIC_INTERPOSITION=$no_semantic_interposition"
    -DWC3_SYMBOL_ORDER_FILE=
    -DWC3_PACK_DYN_RELOCS=ON -DWC3_PACK_DYN_RELOCS_MODE=android
    -DWC3_NATIVE_TLS=ON -DWC3_TLS_MODEL=global-dynamic
    -DWC3_THIN_SKIP_WRITEONLY_COPYIN=ON -DWC3_HOST_HARDENING=ON
    -DWC3_ICF=ON -DWC3_ICF_MODE=safe -DWC3_ICF_PRINT_SECTIONS=ON
    "-DWC3_ADRENOTOOLS_DIR=$adrenotools_dir"
    "-DWC3_ADRENOTOOLS_TRUST_MANIFEST=$([ -f "$adrenotools_dir/source-build.json" ] && echo ON || echo OFF)"
    "-DWC3_LD_PATH=$ld_path"
)
# Keep the original serial corpus for every variant.  The post-lift parallel
# pass rewrites guest call sites (raycast/vertex/triangle/phase); with the pass
# off the generated C keeps the untouched lifted calls and the game executes
# the sequential path.  This is passed explicitly so a stale ON in the CMake
# cache cannot re-enable it.  Use --cmake-args "-DWC3_PARALLEL_RAYCAST=ON" only
# for an explicit parallel experiment.
configure+=(-DWC3_PARALLEL_RAYCAST=OFF)
[ "${#cmake_args[@]}" -gt 0 ] && configure+=("${cmake_args[@]}")

echo "[app] ndk     $ndk"
echo "[app] linker  ${ld_path:-$bin/ld.lld (NDK default)}"
echo "[app] variant $variant output $artifact_variant dir $artifact_dir pgo $pgo kind $pgo_kind scope ${WC3_PGO_SCOPE:-all}"
echo "[app] debug_tags '$debug_tags'"
echo "[app] corpus  $corpus_abs"
echo "[app] patch   registry pipeline (default ON; --cmake-args can override)"
echo "[app] jobs    $jobs"
echo "[app] opt     $opt_level corpus $corpus_opt_level lto $lto polly $polly machine_outliner $machine_outliner"
"$cmake" "${configure[@]}" || { echo '[app] configure failed' >&2; exit 1; }
# BOLT cache.  The post-link pass is a pure function of the image it rewrites
# (already patched by patch_eh_frame), the aggregated profile, the BOLT binary,
# the relocation patcher and the argument list; two runs on the same input
# produced byte-identical images (link product 2e8f583d..., BOLT 6da11fcc...
# twice), so an input already in the cache cannot yield different bytes.  A hit
# is proven by hashing the stored image, never by size or timestamp; a miss, a
# corrupt entry or WC3_BOLT_CACHE=verify runs BOLT.  The product handed to
# packaging remains a BOLT image: `.bolt-output` records the input/output pair,
# so "this is our BOLT product" is decided by sha256 rather than by size.
bolt_cache_mode=${WC3_BOLT_CACHE:-1}
case "$bolt_cache_mode" in
    1|yes|on|verify) ;;
    0|no|off) bolt_cache_mode=0 ;;
    *) echo "[app] bad WC3_BOLT_CACHE: $bolt_cache_mode" >&2; exit 1 ;;
esac
bolt_cache_dir=$root/build/android_app/.bolt-cache
bolt_cache_budget_mb=${WC3_BOLT_CACHE_MB:-1024}
bolt_cache_used=
bolt_key=
bolt_input_sha=
bolt_output_sha=
bolt_profile_sha=
bolt_tool_id=
bolt_relocs_id=
bolt_arg_pa=

# BOLT rewrites the linked .so in place (mv), so a tree left over from an
# earlier release build holds a BOLT image, not a link product.  Ninja compares
# timestamps only: the BOLT output is newer than every input, so it would be
# treated as up to date and the next run would feed an already rewritten,
# relocation-consumed image back into BOLT.  Drop the recorded BOLT product to
# force the link (ninja stays the authority on whether a link is needed at
# all).  The v2 marker names the output by sha256; an older size-only marker
# still falls back to the .bolt.* section heuristic.  The same rule keeps
# --no-bolt and debug builds from silently shipping a stale BOLT image.
bolt_marker=$cmake_dir/.bolt-output
bolt_linked=$cmake_dir/libwc3gameactivity.so
if [ -f "$bolt_linked" ]; then
    bolt_stale=0
    if [ -f "$bolt_marker" ]; then
        bolt_mark_v=
        bolt_mark_out=
        read -r bolt_mark_v bolt_mark_out _ < "$bolt_marker" || true
        case "$bolt_mark_out" in
            output=*) bolt_mark_out=${bolt_mark_out#output=} ;;
        esac
        if [ "$bolt_mark_v" = v2 ] && [ -n "$bolt_mark_out" ] &&
           [ "$(wc3_sha256 "$bolt_linked")" = "$bolt_mark_out" ]; then
            bolt_stale=1
        fi
    fi
    if [ "$bolt_stale" = 0 ]; then
        # A tree written before the marker existed has no recorded sha; BOLT
        # output is still recognisable by its .bolt.* sections.
        bolt_sections=$("$(wc3_ndk_tool "$ndk" llvm-readelf)" -SW "$bolt_linked" 2>/dev/null || true)
        case "$bolt_sections" in *".bolt."*) bolt_stale=1 ;; esac
    fi
    if [ "$bolt_stale" = 1 ]; then
        echo '[app] bolt     previous BOLT image in the tree; relinking'
        rm -f "$bolt_linked"
    fi
fi
rm -f "$bolt_marker"
"$cmake" --build "$cmake_dir" --parallel "$jobs" || {
    echo '[app] build failed' >&2; exit 1; }

so=$cmake_dir/libwc3gameactivity.so
[ -f "$so" ] || so=$(find "$cmake_dir" -name libwc3gameactivity.so -print 2>/dev/null | head -n 1 || true)
[ -f "$so" ] || { echo '[app] build produced no libwc3gameactivity.so' >&2; exit 1; }

if [ -n "$bolt_profile" ]; then
    bolt=$(wc3_ndk_tool "$ndk" llvm-bolt) || {
        echo '[app] unavailable: llvm-bolt not found in the NDK' >&2; exit 2; }
    bolt_readelf=$(wc3_ndk_tool "$ndk" llvm-readelf)
    bolt_out=$so.bolt
    rm -f "$bolt_out"
    # NDK-BOLT 21.0.0 dies with SIGSEGV in BinaryFunction::annotateCFIState()
    # on one FDE of this image (avpriv_packet_list_get, from the vendored
    # ffmpeg prebuilt).  The CFI program opens with DW_CFA_remember_state before
    # the first location advance; BOLT 21.0.0 sends every entry-offset
    # directive to CIEFrameInstructions and the guard that keeps
    # remember_state out of that list only exists after 21.0.0, so the replayed
    # program starts with DW_CFA_restore_state and pops an empty std::stack
    # (assert compiled out under NDEBUG).  BOLT cannot be rebuilt here and the
    # FDE comes from a prebuilt archive, so patch_eh_frame.c rewrites that one
    # program without changing its size.  The profile carries function
    # execution counts only (pre-aggregated "B" records keyed by entry
    # address), therefore block reordering and hot/cold splitting have no
    # data: -split-functions would move every block except the entry one into
    # .text.cold.  hfsort+ is deprecated in LLVM 21, cdsort replaces it.
    # Details: docs/research/BOLT_PROFILE_2026-12-13.md.
    bolt_cfi_src=$root/tools/android/bolt/patch_eh_frame.c
    bolt_cfi_bin=$out/patch_eh_frame
    bolt_relocs_src=$root/tools/android/bolt/patch_relocs.c
    bolt_relocs_bin=$out/patch_relocs
    bolt_ccache=$(wc3_find_ccache) || {
        echo '[app] unavailable: ccache for the BOLT patches (BP-12)' >&2; exit 2; }
    bolt_cc=$(command -v cc || command -v clang || command -v gcc || true)
    [ -n "$bolt_cc" ] || {
        echo '[app] unavailable: host C compiler for the BOLT patches' >&2; exit 2; }
    "$bolt_ccache" "$bolt_cc" -O2 -std=c11 -o "$bolt_cfi_bin" "$bolt_cfi_src" \
        || { echo '[app] BOLT CFI patch did not compile' >&2; exit 1; }
    "$bolt_ccache" "$bolt_cc" -O2 -std=c11 -o "$bolt_relocs_bin" "$bolt_relocs_src" \
        || { echo '[app] BOLT relocation patch did not compile' >&2; exit 1; }
    "$bolt_cfi_bin" "$so" || { echo '[app] BOLT CFI patch failed' >&2; exit 1; }
    bolt_args=()
    bolt_mode_args=()
    # The image is ~70 MiB of code and every branch target is within the
    # AArch64 +/-128 MiB range.  Without -compact-code-model BOLT 21.0.0 still
    # rewrites some inter-function branches as a long jump through x16
    # ("b .+4; adrp x16; br x16").  LLD's Cortex-A53 erratum 843419 veneers
    # are 2-instruction functions (ldr xN,[xM,#off]; b continuation) whose
    # continuation may use x16 as a live register, so that rewrite corrupts
    # it (observed as a SIGSEGV in guest code L_6F0A13F8: x16 was csp/esp).
    # With the compact code model BOLT relaxes those branches to direct b
    # and all veneers stay 8 bytes; the check below enforces that invariant.
    bolt_common_args=(-compact-code-model -reorder-functions=cdsort
                      -reorder-blocks=none -use-gnu-stack)
    if [ "$bolt_mode" = lite ]; then
        bolt_mode_args=(--lite --lite-threshold-pct=0)
    else
        # full: reuse the original text instead of emitting the rewritten
        # functions into fresh sections and keeping the old ones as the dead
        # .bolt.org.text (76.8 MB of the APK).  -use-old-text needs
        # relocations, which the profile path always requests, and it is
        # incompatible with --lite.  -no-huge-pages keeps 4 KB page
        # granularity.  The profile has function counts only, so every
        # non-entry block looks cold: -split-functions=0 keeps each function
        # whole instead of emitting cold fragments with branch stubs (+1.8 MB
        # measured).  Whole functions without profile still go to .text.cold;
        # that is AssignSections, not splitting.  -align-functions=4 is the
        # only value that fits: 16-byte alignment needs 77 827 208 bytes and the
        # old .text offers 76 787 608, and BOLT answers a shortfall by silently
        # keeping the whole old text as .bolt.org.text (226 824 160 B output).
        # 4 bytes is the AArch64 instruction size, so it costs no padding; the
        # check below fails the build if BOLT ever has to fall back again.
        # -align-text=16384 matches the 16 KB max-page-size of the link: the
        # 64 KB default wasted up to 64 KB of the old .text at its start and
        # left the full rewrite no room for the PGO image.
        bolt_mode_args=(-use-old-text -no-huge-pages -split-functions=0
                        -align-functions=4 -align-text=16384)
    fi
    case "$bolt_profile" in
        *.pa) bolt_args=(-data="$bolt_profile" -pa); bolt_arg_pa=$bolt_profile ;;
        *)
            # Portable profile: "<function name> <samples>" per line.  The
            # names are resolved to entry addresses in the binary that is
            # being rewritten, so a rebuild keeps the profile valid and a
            # function that disappeared just drops out.  BOLT cannot do this
            # itself: its YAML reader looks names up with
            # getBinaryDataByName, which does not resolve local symbols.
            bolt_nm=$(wc3_ndk_tool "$ndk" llvm-nm)
            bolt_pa=$so.bolt-profile.pa
            "$bolt_nm" --numeric-sort --defined-only "$so" |
                awk '$2 ~ /^[TtWwVv]$/ &&
                     $3 ~ /^[A-Za-z_][A-Za-z0-9_.$]*$/ { print $3, $1 }' \
                > "$so.bolt-nm"
            awk 'NR == FNR { addr[$1] = $2; next }
                 !/^#/ && $2 ~ /^[0-9]+$/ && ($1 in addr) {
                     printf "B 7fffffff %s %s 0\n", addr[$1], $2
                     entries += 1; samples += $2 }
                 END { printf "[app] bolt     profile %d functions %d samples\n",
                              entries + 0, samples + 0 > "/dev/stderr" }' \
                "$so.bolt-nm" "$bolt_profile" > "$bolt_pa"
            rm -f "$so.bolt-nm"
            [ -s "$bolt_pa" ] || {
                echo "[app] BOLT profile matched no function: $bolt_profile" >&2
                exit 1; }
            bolt_args=(-data="$bolt_pa" -pa); bolt_arg_pa=$bolt_pa
            ;;
    esac
    echo "[app] bolt     $bolt mode=$bolt_mode ${bolt_args[*]}"
    # The key hashes exactly what BOLT consumes: the image after patch_eh_frame
    # (already applied above), the aggregated .pa, the BOLT binary, the
    # relocation patcher and the canonical BOLT flags (without the profile
    # path, whose content is already covered by profile_sha).  Everything else
    # (DXVK flags, corpus, PGO) reaches the key through the image hash, so no
    # second place can drift out of date.
    bolt_input_sha=$(wc3_sha256 "$so")
    bolt_profile_sha=$(wc3_sha256 "$bolt_arg_pa")
    bolt_tool_id=$(wc3_sha256 "$bolt")
    bolt_relocs_id=$(wc3_sha256 "$bolt_relocs_src")
    bolt_args_id=$("$python" - "${bolt_args[@]}" \
        ${bolt_mode_args[@]+"${bolt_mode_args[@]}"} \
        "${bolt_common_args[@]}" <<'PY'
import hashlib, sys
args = [a for a in sys.argv[1:] if not a.startswith("-data=")]
print(hashlib.sha256("\0".join(args).encode("utf-8")).hexdigest())
PY
)
    bolt_key=$("$python" "$root/tools/android/bolt_cache.py" key \
        --input-sha "$bolt_input_sha" --profile-sha "$bolt_profile_sha" \
        --tool-id "$bolt_tool_id" --relocs-id "$bolt_relocs_id" \
        --args-id "$bolt_args_id" \
        --mode "$bolt_mode" --variant "$variant" --name "$artifact_variant")
    if [ "$bolt_cache_mode" = 0 ]; then
        echo "[app] bolt cache off  key=${bolt_key:0:12}"
    elif [ "$bolt_cache_mode" = verify ]; then
        echo "[app] bolt cache verify key=${bolt_key:0:12} (BOLT runs, result compared)"
    elif "$python" "$root/tools/android/bolt_cache.py" lookup \
            --dir "$bolt_cache_dir" --key "$bolt_key" \
            --input-sha "$bolt_input_sha" >/dev/null; then
        mv -f "$so" "$so.prebolt"
        cp -f "$bolt_cache_dir/$bolt_key.so" "$so"
        bolt_cache_used=$bolt_key
        echo "[app] bolt cache hit  key=${bolt_key:0:12} source=link input=${bolt_input_sha:0:12}"
    else
        echo "[app] bolt cache miss key=${bolt_key:0:12} input=${bolt_input_sha:0:12}"
    fi
    # Non-zero only when the cache missed or was disabled; the body below is
    # left at its original indentation so the diff stays a structural one.
    if [ -z "$bolt_cache_used" ]; then
    "$bolt" "$so" -o "$bolt_out" "${bolt_args[@]}" \
        ${bolt_mode_args[@]+"${bolt_mode_args[@]}"} \
        "${bolt_common_args[@]}" \
        || { echo '[app] BOLT failed' >&2; exit 1; }
    [ -s "$bolt_out" ] || { echo '[app] BOLT produced no output' >&2; exit 1; }
    if [ "$bolt_mode" = full ]; then
        # -use-old-text is the only way to keep the old text out of the image,
        # and BOLT falls back to keeping *all* of it ("original .text too small
        # to fit the new code") with a warning on stdout and exit code 0.  A
        # small remainder is normal: the reused .text is section-aligned, so the
        # bytes before the new start cannot be overwritten.  That remainder is
        # bounded by the .text alignment (64 KiB today: 0x2800, 2 MiB at worst
        # with huge pages), while the fallback keeps 73 MiB, so 8 MiB separates
        # the two cases by an order of magnitude either way.
        # awk must consume the whole readelf stream: exiting on the first match
        # closes the pipe, readelf dies on SIGPIPE and `set -o pipefail` turns
        # that into a silent script exit before the checks below can report.
        bolt_left=$("$bolt_readelf" -SW "$bolt_out" 2>/dev/null |
            awk '$2 == ".bolt.org.text" { v=$6 } END { print v }')
        if [ -n "$bolt_left" ] && [ $((0x$bolt_left)) -gt 8388608 ]; then
            echo "[app] BOLT kept $((0x$bolt_left)) bytes of the old .text: the new code" >&2
            echo '[app] did not fit. Lower -align-functions or use --bolt-mode lite' >&2
            echo '[app] (see docs/research/BOLT_PROFILE_2026-12-13.md).' >&2
            exit 1
        fi
    fi
    bolt_hot=$("$bolt_readelf" -SW "$bolt_out" 2>/dev/null |
        awk '$2 == ".text" { v="0x" $6 } END { print v }')
    echo "[app] bolt     hot .text ${bolt_hot:-unknown} bytes"
    # Android 15+ maps the product with 16 KB pages; a post-link rewriter that
    # resets p_align would produce an APK that fails to install or load.
    bolt_align=$("$bolt_readelf" -lW "$bolt_out" |
        awk '/LOAD/{print $NF}' | sort -u | tr '\n' ' ')
    case " $bolt_align " in
        *" 0x4000 "*|*" 0x10000 "*) ;;
        *) echo "[app] BOLT output lost 16 KB page alignment: $bolt_align" >&2
           exit 1 ;;
    esac
    # BOLT 21.0.0 does not rewrite R_AARCH64_RELATIVE addends that point into
    # the code it moves: measured 0 changed of 324 795 on this image, with
    # 312 905 targets inside the original .text.  The loader applies
    # base+addend, so the first static constructor lands in the middle of an
    # unrelated function (init_have_lse_atomics -> codecvt::do_out+260 ->
    # SIGSEGV at launch).  patch_relocs maps each addend through the STT_FUNC
    # ordinal shared by both symbol tables (name lookup is ambiguous: 2 562
    # names cover 5 642 addresses), rewrites the packed SHT_ANDROID_RELA table
    # in place and the second run proves that every code addend is a symbol
    # start.  Details: docs/research/BOLT_PROFILE_2026-12-13.md §13.
    rm -f "$bolt_out.reloc-patched"
    "$bolt_relocs_bin" "$so" "$bolt_out" --apply \
        || { echo '[app] BOLT relocation patch failed' >&2; exit 1; }
    "$bolt_relocs_bin" "$so" "$bolt_out" \
        || { echo '[app] BOLT left stale code relocations' >&2; exit 1; }
    mv "$so" "$so.prebolt"
    mv "$bolt_out" "$so"
    rm -f "$bolt_out.reloc-patched"
    fi
    if [ -n "$bolt_cache_used" ]; then
        # A cached image must satisfy the same post-conditions as a fresh one.
        # Cheap structural checks first, then the relocation table, which is
        # re-derived from the freshly linked input: that proves the cached
        # bytes belong to *this* input and not merely to a similar one.
        bolt_left=$("$bolt_readelf" -SW "$so" 2>/dev/null |
            awk '$2 == ".bolt.org.text" { v=$6 } END { print v }')
        if [ -n "$bolt_left" ] && [ $((0x$bolt_left)) -gt 8388608 ]; then
            echo "[app] cached BOLT image kept $((0x$bolt_left)) bytes of the old .text" >&2
            "$python" "$root/tools/android/bolt_cache.py" drop \
                --dir "$bolt_cache_dir" --key "$bolt_cache_used" || true
            echo '[app] bolt cache entry dropped; rerun the build' >&2
            exit 1
        fi
        bolt_align=$("$bolt_readelf" -lW "$so" |
            awk '/LOAD/{print $NF}' | sort -u | tr '\n' ' ')
        case " $bolt_align " in
            *" 0x4000 "*|*" 0x10000 "*) ;;
            *) echo "[app] cached BOLT image lost 16 KB page alignment: $bolt_align" >&2
               exit 1 ;;
        esac
        "$bolt_relocs_bin" "$so.prebolt" "$so" \
            || { echo '[app] cached BOLT image has stale code relocations' >&2; exit 1; }
    fi
    # Guard the exact regression that -compact-code-model prevents: LLD's
    # Cortex-A53 erratum 843419 veneers are 8-byte `ldr; b` functions and the
    # branch must remain a direct B.  BOLT's default code model expands some of
    # these inter-function branches to a 20-byte `b .+4; adrp x16; add x16;
    # br x16`, clobbering a live x16 in the continuation.
    if ! "$python" - "$so" <<'PY'
import struct, sys
path = sys.argv[1]
with open(path, "rb") as f:
    data = f.read()
if data[:5] != b"\x7fELF\x02":
    sys.exit("not ELF64")
e_shoff, = struct.unpack_from("<Q", data, 0x28)
e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3a)
if e_shentsize != 64 or e_shnum == 0 or e_shstrndx >= e_shnum:
    sys.exit("bad ELF section headers")
shdrs = [struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * 64)
         for i in range(e_shnum)]
shstr = data[shdrs[e_shstrndx][4]:shdrs[e_shstrndx][4] + shdrs[e_shstrndx][5]]
def cname(table, off):
    if off >= len(table):
        return ""
    end = table.find(b"\0", off)
    return table[off:end].decode("utf-8", "replace")
total = 0
bad = []
for sh in shdrs:
    if sh[1] != 2:  # SHT_SYMTAB
        continue
    sym_off, sym_size, link, entsize = sh[4], sh[5], sh[6], sh[9]
    if entsize != 24 or link >= e_shnum:
        sys.exit("bad symtab")
    str_sh = shdrs[link]
    strtab = data[str_sh[4]:str_sh[4] + str_sh[5]]
    for off in range(sym_off, sym_off + sym_size, 24):
        st_name, _, _, st_shndx, st_value, st_size = \
            struct.unpack_from("<IBBHQQ", data, off)
        name = cname(strtab, st_name)
        if not name.startswith("__CortexA53843419_"):
            continue
        total += 1
        if st_size != 8 or st_shndx >= e_shnum:
            bad.append(f"{name}: size {st_size} at {st_value:#x}")
            continue
        sec = shdrs[st_shndx]
        foff = sec[4] + (st_value - sec[3])
        if foff + 8 > len(data):
            bad.append(f"{name}: outside file")
            continue
        w0, w1 = struct.unpack_from("<II", data, foff)
        if ((w1 & 0xfc000000) != 0x14000000 or
                (w0 & 0x9f000000) == 0x90000000 or
                (w0 & 0xfffffc1f) == 0xd61f0000):
            bad.append(f"{name}: {w0:08x} {w1:08x}")
if bad:
    print("unsafe linker veneers after BOLT: " + ", ".join(bad[:4]),
          file=sys.stderr)
    sys.exit(1)
print(f"[app] bolt     {total} cortex-a53 veneers verified 8-byte ldr+b")
PY
    then
        echo '[app] BOLT clobbered a Cortex-A53 linker veneer' >&2
        exit 1
    fi
    bolt_output_sha=$(wc3_sha256 "$so")
    if [ "$bolt_cache_mode" = verify ]; then
        bolt_cached=$("$python" "$root/tools/android/bolt_cache.py" lookup \
            --dir "$bolt_cache_dir" --key "$bolt_key" \
            --input-sha "$bolt_input_sha" || true)
        if [ -n "$bolt_cached" ] && [ "$bolt_cached" != "$bolt_output_sha" ]; then
            echo "[app] bolt cache verify: fresh ${bolt_output_sha:0:12} != cached ${bolt_cached:0:12}" >&2
            echo '[app] BOLT is not reproducible on this toolchain; the cache is unsafe' >&2
            exit 1
        fi
        echo "[app] bolt cache verify: ${bolt_output_sha:0:12} reproduced"
    fi
    if [ -z "$bolt_cache_used" ] && [ "$bolt_cache_mode" != 0 ]; then
        "$python" "$root/tools/android/bolt_cache.py" store \
            --dir "$bolt_cache_dir" --key "$bolt_key" \
            --input-sha "$bolt_input_sha" --output-sha "$bolt_output_sha" \
            --profile-sha "$bolt_profile_sha" --tool-id "$bolt_tool_id" \
            --relocs-id "$bolt_relocs_id" --args-id "$bolt_args_id" \
            --mode "$bolt_mode" \
            --variant "$variant" --name "$artifact_variant" \
            --image "$so" --link "$so.prebolt" \
            --budget-mb "$bolt_cache_budget_mb" >/dev/null \
            || echo '[app] bolt cache store failed (build continues)' >&2
    fi
    # Name the product by content, together with the input that produced it:
    # the next build must neither feed this image back into BOLT nor mistake it
    # for another build's output.
    printf 'v2 output=%s input=%s key=%s profile=%s tool=%s mode=%s\n' \
        "$bolt_output_sha" "$bolt_input_sha" "$bolt_key" \
        "$bolt_profile_sha" "$bolt_tool_id" "$bolt_mode" > "$bolt_marker"
    echo "[app] bolt     $(wc3_file_size "$so") bytes (pre-BOLT copy: libwc3gameactivity.so.prebolt)"
fi

readelf=$(wc3_ndk_tool "$ndk" llvm-readelf)
nm=$(wc3_ndk_tool "$ndk" llvm-nm)
strings=$(wc3_ndk_tool "$ndk" llvm-strings)
dynsyms=$("$readelf" --dyn-syms "$so")
for s in android_main JNI_OnLoad Java_com_google_androidgamesdk_GameActivity_initializeNativeCode; do
    grep -qw "$s" <<<"$dynsyms" || { echo "[app] missing symbol: $s" >&2; exit 1; }
done

corpus_archive=$cmake_dir/libwc3_corpus_relifted.a
[ -f "$corpus_archive" ] || {
    echo "[app] relifted corpus archive missing: $corpus_archive" >&2; exit 1; }
corpus_syms=$("$nm" -u "$corpus_archive")
if [ "$selection" = on ]; then
for s in wc3_sel_grid_init wc3_sel_panel_note wc3_sel_panel_select \
         wc3_sel_panel_hide wc3_sel_panel_fill wc3_sel_cap; do
    grep -qw "$s" <<<"$corpus_syms" || {
        echo "[app] selection call site absent from corpus: $s" >&2; exit 1; }
done
else
if grep -Eq '(^|[^A-Za-z0-9_])wc3_sel_[A-Za-z0-9_]+' <<<"$corpus_syms"; then
    echo '[app] selection call sites present in a selection=off corpus' >&2
    exit 1
fi
fi

fix_report=$root/reports/generated/required_fixes.json
[ -f "$fix_report" ] || { echo "[app] required-fix report missing: $fix_report" >&2; exit 1; }
"$python" - "$fix_report" <<'PY' || exit 1
import json, sys
d = json.load(open(sys.argv[1]))
f = d.get("fixes", {})
s = f.get("save_list_display")
if not s or int(s.get("sites", 0)) < 1:
    raise SystemExit("[app] required-fix report lacks the save-list fix")
if f.get("overlapped_save_io") is None:
    raise SystemExit("[app] required-fix report lacks the overlapped save-I/O fix")
PY

so_strings=$("$strings" "$so" |
    grep -E 'WC3_SAVE_LIST_STRIP_W3Z|WC3_HIDE_CURSOR|WC3_SELECTION|WC3_SELECTION_CAP|WC3 DXVK: createDevice begin|WC3 DXVK: vkCreateDevice result=|WC3 D3D9: InitialReset|WC3 D3D9: missing adapter core features|WC3 D3D9: BC formats usable=' || true)
grep -q WC3_SAVE_LIST_STRIP_W3Z <<<"$so_strings" || {
    echo '[app] save-list marker absent from the product .so' >&2; exit 1; }
grep -q WC3_HIDE_CURSOR <<<"$so_strings" || {
    echo '[app] cursor-hide marker absent from the product .so' >&2; exit 1; }
if [ "$selection" = on ]; then
grep -q WC3_SELECTION <<<"$so_strings" || {
    echo '[app] selection marker absent from the product .so' >&2; exit 1; }
grep -q WC3_SELECTION_CAP <<<"$so_strings" || {
    echo '[app] selection-cap runtime marker absent from the product .so' >&2; exit 1; }
else
if grep -Eq 'WC3_SELECTION(_CAP)?' <<<"$so_strings"; then
    echo '[app] selection markers present in a selection=off product .so' >&2
    exit 1
fi
if "$nm" "$so" | grep -Eq '(^|[^A-Za-z0-9_])wc3_sel(ection)?_[A-Za-z0-9_]+'; then
    echo '[app] selection symbols present in a selection=off product .so' >&2
    exit 1
fi
fi
# The final link must contain the patched DXVK 1.10.3, not a cached archive.
# This catches a prebuilt .so packaged without a fresh native build and any
# future CMake dependency slip.
for m in \
    'WC3 DXVK: createDevice begin' \
    'WC3 DXVK: vkCreateDevice result=' \
    'WC3 D3D9: InitialReset' \
    'WC3 D3D9: missing adapter core features' \
    'WC3 D3D9: BC formats usable='; do
    grep -q -F -- "$m" <<<"$so_strings" || {
        echo "[app] DXVK WC3 marker absent from the product .so: $m" >&2
        echo "[app] rebuild DXVK: tools/android/build_dxvk.sh --variant $dxvk_variant --full" >&2
        exit 1; }
done

so_wraps=$("$nm" "$so" |
    grep -E '__wrap_L_(6F1A47B0|6F342220)' || true)
for s in __wrap_L_6F1A47B0 __wrap_L_6F342220; do
    grep -qw "$s" <<<"$so_wraps" || {
        echo "[app] cursor-hide wrapper absent: $s" >&2; exit 1; }
done
grep -qw pwrite <<<"$dynsyms" || { echo '[app] pwrite missing' >&2; exit 1; }
grep -qw pread <<<"$dynsyms" || { echo '[app] pread missing' >&2; exit 1; }

echo "[app] so      $so ($(wc3_file_size "$so") bytes)"
echo "[app] syms    android_main/JNI_OnLoad/GameActivity present; selection and save fixes verified"
echo "[app] built $variant"

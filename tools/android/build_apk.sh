#!/usr/bin/env bash
# Build the Android APK from this tree.
#
# Native code is built by build_app.sh/CMake; Gradle only packages the Java
# activity and the already-built libwc3gameactivity.so.  The host prebuilt is
# selected from uname, so the same launcher works on Termux, Linux and macOS.
# On Windows/MSYS2 it delegates to build_apk.ps1, keeping one entry point on a
# PC and in Termux without a second implementation.
#
# Usage:
#   tools/android/build_apk.sh [--variant release|debug|perf] [--profile perf]
#                              [--pgo off|generate|use]
#                              [--bolt-profile <fdata>] [--no-bolt]
#                              [--install] [--launch] [--offline]
#                              [--aar <file>] [--ndk <dir>]
#                              [--selection on|off (default on)] [--cmake-args "<args>"]
#                              [--serial <adb-serial>]
#
# --profile perf packages the PM-14 measurement profile (BV-15/ADR-040); it
# keeps the product package id, is never shipped, and the PowerShell pipeline
# does not implement it.
#
# --github-release packages the final BOLT release with alternate launcher
# icons from /storage/emulated/0/Documents/Icons (override --icons-dir) and
# the short labels RoC/TFT; output wc3-github-release.apk.  The normal release
# product build is unchanged without this flag.
#
# Release defaults to --pgo use.  The internal training pass is
# --variant release --pgo generate and produces wc3-release-pgo.apk.  Debug
# rejects any non-off PGO mode.
#
# Release always runs BOLT with the checked-in portable profile.  Pass
# --bolt-profile <fdata> to override it; --no-bolt is the explicit escape
# hatch for A/B and debugging.  The PGO training pass and perf do not run BOLT.
#
# By default the native job count is derived from the reachable distcc
# workers; WC3_DIST_AUTO=0 forces a local build.  There is no --jobs or
# --no-dist switch.
#
# There is deliberately no --skip-native switch: an APK must always come from
# a fresh native build so the release BOLT post-link pass cannot be bypassed.
#
# Exit codes: 0 built, 1 failure, 2 unavailable (SDK/JDK/Gradle/AAR).
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$root/tools/lib/wc3_env.sh"

variant=debug
pgo=""
install=0
launch=0
offline=0
serial=""
aar_arg=""
ndk_arg=""
bolt_profile=""
no_bolt=0
selection=on
github_release=0
icons_dir=""
cmake_args=()
while [ $# -gt 0 ]; do
    case "$1" in
        --variant) variant=${2:-}; shift 2 ;;
        --variant=*) variant=${1#*=}; shift ;;
        --profile)
            [ "${2:-}" = perf ] || {
                echo "build_apk.sh: --profile accepts only 'perf'" >&2; exit 1; }
            variant=perf; shift 2 ;;
        --profile=*)
            [ "${1#*=}" = perf ] || {
                echo "build_apk.sh: --profile accepts only 'perf'" >&2; exit 1; }
            variant=perf; shift ;;
        --pgo) pgo=${2:-}; shift 2 ;;
        --pgo=*) pgo=${1#*=}; shift ;;
        --bolt-profile) bolt_profile=${2:-}; shift 2 ;;
        --bolt-profile=*) bolt_profile=${1#*=}; shift ;;
        --no-bolt) no_bolt=1; shift ;;
        --github-release) github_release=1; shift ;;
        --icons-dir) icons_dir=${2:-}; shift 2 ;;
        --icons-dir=*) icons_dir=${1#*=}; shift ;;
        --install) install=1; shift ;;
        --launch) launch=1; shift ;;
        --offline) offline=1; shift ;;
        --serial) serial=${2:-}; shift 2 ;;
        --serial=*) serial=${1#*=}; shift ;;
        --aar) aar_arg=${2:-}; shift 2 ;;
        --aar=*) aar_arg=${1#*=}; shift ;;
        --ndk) ndk_arg=${2:-}; shift 2 ;;
        --ndk=*) ndk_arg=${1#*=}; shift ;;
        --selection) selection=${2:-}; shift 2 ;;
        --selection=*) selection=${1#*=}; shift ;;
        --cmake-args) read -r -a _extra <<<"${2:-}"; cmake_args+=(${_extra[@]+"${_extra[@]}"}); shift 2 ;;
        --cmake-args=*) read -r -a _extra <<<"${1#*=}"; cmake_args+=(${_extra[@]+"${_extra[@]}"}); shift ;;
        -h|--help) sed -n '2,31p' "$0"; exit 0 ;;
        *) echo "build_apk.sh: unknown argument: $1" >&2; exit 1 ;;
    esac
done
case "$variant" in release|debug|perf) ;;
    *) echo "build_apk.sh: bad variant: $variant" >&2; exit 1 ;;
esac
case "$selection" in on|off) ;;
    *) echo "build_apk.sh: bad selection mode: $selection (on|off)" >&2; exit 1 ;;
esac
is_debug=0; [ "$variant" = debug ] && is_debug=1
is_perf=0; [ "$variant" = perf ] && is_perf=1
case "$pgo" in
    '') if [ "$variant" = release ] || [ "$is_perf" = 1 ]; then pgo=use; else pgo=off; fi ;;
    off|generate|use) ;;
    *) echo "build_apk.sh: bad PGO mode: $pgo" >&2; exit 1 ;;
esac
if [ "$is_debug" = 1 ] && [ "$pgo" != off ]; then
    echo "build_apk.sh: --pgo is only valid with --variant release" >&2
    exit 1
fi
if [ "$is_perf" = 1 ] && [ "$pgo" = generate ]; then
    echo "build_apk.sh: --pgo generate is the release training pass, not a perf build" >&2
    exit 1
fi
is_profile=0
if [ "$pgo" = generate ]; then is_profile=1; fi
if [ "$pgo" = use ] && [ "${WC3_PGO_SCOPE:-all}" = renderer ]; then is_profile=1; fi
# Mirror build_app.sh: a full training pass has its own object cache and APK
# name (release-pgo); renderer-only training reuses the product cache, so only
# the APK name is distinct (release-train).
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
# A release image without BOLT is not the product.  --no-bolt stays usable for
# an explicit BOLT A/B, but its APK must never occupy the product artifact
# name, or a later install would ship a non-BOLT image as the product.
if [ "$variant" = release ] && [ "$is_profile" = 0 ] && [ "$no_bolt" = 1 ]; then
    artifact_variant=release-nobolt
    echo '[apk] warning: --no-bolt release is an A/B image, not the product' >&2
    echo '[apk] warning: writing wc3-release-nobolt.apk' >&2
fi
# BOLT is part of the standard release pipeline: the checked-in portable
# profile is applied without a flag.  --bolt-profile overrides the file;
# --no-bolt is the explicit escape hatch for A/B or debugging.  The training
# pass (--pgo generate) and perf builds never run BOLT.
if [ "$no_bolt" = 1 ]; then
    bolt_profile=""
elif [ "$variant" = release ] && [ "$is_profile" = 0 ] &&
     [ -z "$bolt_profile" ]; then
    bolt_profile=tools/android/bolt/wc3-1.27b-taskclock.profile
fi
# The GitHub release target is the final BOLT release product with a packaging
# resource overlay.  It must not be a training pass, debug/perf or --no-bolt
# image, and it writes its own APK so the product artifact name stays exact.
if [ "$github_release" = 1 ]; then
    if [ "$variant" != release ] || [ "$is_profile" = 1 ] || [ "$no_bolt" = 1 ]; then
        echo 'build_apk.sh: --github-release needs the final BOLT release build' >&2
        exit 1
    fi
    artifact_variant=github-release
    : "${icons_dir:=/storage/emulated/0/Documents/Icons}"
elif [ -n "$icons_dir" ]; then
    echo 'build_apk.sh: --icons-dir requires --github-release' >&2
    exit 1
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
gradle_variant=$variant
gradle_task=assembleDebug
[ "$is_debug" = 0 ] && gradle_task=assembleRelease
[ "$is_perf" = 1 ] && gradle_task=assemblePerf
jni_prop=Release
[ "$is_debug" = 1 ] && jni_prop=Debug
[ "$is_perf" = 1 ] && jni_prop=Perf
[ -n "$aar_arg" ] || aar_arg=${WC3_GAMEACTIVITY_AAR:-}

if [ "$WC3_IS_WINDOWS" = 1 ]; then
    if [ "$is_perf" = 1 ]; then
        echo '[apk] --profile perf is implemented only in the POSIX pipeline; build_apk.ps1 has no perf variant' >&2
        exit 2
    fi
    # BOLT is a post-link step of the POSIX pipeline; build_app.ps1 and
    # build_apk.ps1 have none.  A product release built here would be a
    # non-BOLT image under the product name, so fail; the PGO training pass and
    # perf never run BOLT by contract and stay allowed.  --bolt-profile is a
    # request for a BOLT image that this path cannot honour; fail rather than
    # drop it.
    if { [ "$variant" = release ] && [ "$is_profile" = 0 ]; } ||
       [ -n "$bolt_profile" ]; then
        echo '[apk] release and --bolt-profile/--no-bolt need the POSIX BOLT step; the PowerShell pipeline implements no BOLT' >&2
        echo '[apk] build release on Termux/Linux, or use --variant debug on this host' >&2
        exit 2
    fi
    if [ -n "${WC3_SDK:-}" ]; then
        sdk_win=$(wc3_win_path "$(wc3_abs "$WC3_SDK")")
        export WC3_SDK=$sdk_win
        export ANDROID_HOME=$sdk_win
        export ANDROID_SDK_ROOT=$sdk_win
    fi
    if [ -n "${WC3_JAVA_HOME:-}" ]; then
        java_win=$(wc3_win_path "$(wc3_abs "$WC3_JAVA_HOME")")
        export WC3_JAVA_HOME=$java_win
        export JAVA_HOME=$java_win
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
    if [ -n "${WC3_GRADLE:-}" ]; then
        export WC3_GRADLE=$(wc3_win_arg_path "$WC3_GRADLE")
    fi
    if [ -n "${WC3_ADRENOTOOLS_DIR:-}" ]; then
        export WC3_ADRENOTOOLS_DIR=$(wc3_win_path "$(wc3_abs "$WC3_ADRENOTOOLS_DIR")")
    fi
    if [ -n "${WC3_GAMEACTIVITY_POM:-}" ]; then
        export WC3_GAMEACTIVITY_POM=$(wc3_win_path "$(wc3_abs "$WC3_GAMEACTIVITY_POM")")
    fi
    if [ ! -f "$root/build/lift-tools/dxvk_android_probe.exe" ] ||
       wc3_lift_tools_stale; then
        "$root/tools/lift/build_tools.sh"
    fi
    ps_args=(-Variant "$variant")
    [ "$variant" = release ] && ps_args+=(-Pgo "$pgo")
    [ "$install" = 1 ] && ps_args+=(-Install)
    [ "$launch" = 1 ] && ps_args+=(-Launch)
    [ -n "$serial" ] && ps_args+=(-Serial "$serial")
    [ -n "$aar_arg" ] &&
        ps_args+=(-GamesActivityAar "$(wc3_win_arg_path "$(wc3_abs "$aar_arg")")")
    # Leave the native job count unset.  build_app.ps1 then uses
    # CMAKE_BUILD_PARALLEL_LEVEL from its auto-distribution helper, which
    # includes every reachable worker.
    wc3_delegate_ps1 tools/android/build_apk.ps1 "${ps_args[@]}"
    exit $?
fi

sdk=$(wc3_find_sdk) || { echo '[apk] unavailable: Android SDK not found' >&2; exit 2; }
ndk=$(wc3_find_ndk "$ndk_arg") || {
    echo "[apk] unavailable: NDK (${WC3_HOST_TAG:-unknown host}) not found" >&2; exit 2; }
java_home=$(wc3_find_java) || { echo '[apk] unavailable: JDK not found' >&2; exit 2; }
[ -f "$java_home/bin/java" ] || { echo "[apk] unavailable: $java_home/bin/java" >&2; exit 2; }
gradle=$(wc3_find_gradle) || { echo '[apk] unavailable: gradle not found' >&2; exit 2; }
build_tools=$(wc3_find_build_tools "$sdk") || {
    echo '[apk] unavailable: Android build-tools (aapt2/zipalign)' >&2; exit 2; }
aapt2=$build_tools/aapt2$WC3_EXE
zipalign=$build_tools/zipalign$WC3_EXE
adb=$sdk/platform-tools/adb$WC3_EXE
readelf=$(wc3_ndk_tool "$ndk" llvm-readelf)
strip=$(wc3_ndk_tool "$ndk" llvm-strip)
libcxx=$ndk/toolchains/llvm/prebuilt/$WC3_HOST_TAG/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so
[ -f "$aapt2" ] || { echo "[apk] unavailable: $aapt2" >&2; exit 2; }
[ -f "$zipalign" ] || { echo "[apk] unavailable: $zipalign" >&2; exit 2; }
[ -f "$libcxx" ] || { echo "[apk] unavailable: $libcxx" >&2; exit 2; }

out=$root/build/android_app/$artifact_dir
jni_root=$out/jniLibs
jni_dir=$jni_root/arm64-v8a
mkdir -p "$jni_dir"
so_src=$out/cmake/libwc3gameactivity.so

app_args=(--variant "$variant" --pgo "$pgo" --selection "$selection")
[ -n "$bolt_profile" ] && app_args+=(--bolt-profile "$bolt_profile")
[ "$no_bolt" = 1 ] && app_args+=(--no-bolt)
[ -n "$ndk_arg" ] && app_args+=(--ndk "$ndk_arg")
[ -n "$aar_arg" ] && app_args+=(--aar "$aar_arg")
[ "${#cmake_args[@]}" -gt 0 ] && app_args+=(--cmake-args "${cmake_args[*]}")
"$root/tools/android/build_app.sh" "${app_args[@]}" || exit 1
[ -f "$so_src" ] || { echo "[apk] native library missing: $so_src" >&2; exit 1; }
cp "$so_src" "$jni_dir/libwc3gameactivity.so"
jni_so=$jni_dir/libwc3gameactivity.so

lift_tools=$root/build/lift-tools
zip_tool=$lift_tools/zip_tool$WC3_EXE
[ -f "$zip_tool" ] || {
    echo '[apk] unavailable: build/lift-tools/zip_tool missing; run tools/lift/build_tools.sh' >&2
    exit 2; }

# Packaging must not ship a stale DXVK.  The native build checks the same
# markers; this also covers an APK assembled from a prebuilt .so.
for m in \
    'WC3 DXVK: createDevice begin' \
    'WC3 DXVK: vkCreateDevice result=' \
    'WC3 D3D9: InitialReset' \
    'WC3 D3D9: missing adapter core features'; do
    grep -a -q -F -- "$m" "$jni_so" || {
        echo "[apk] DXVK WC3 marker absent from $jni_so: $m" >&2
        echo "[apk] rebuild the native library: tools/android/build_app.sh --variant $variant" >&2
        exit 1; }
done

# The product link deliberately has no DT_NEEDED libvulkan.so.
# The dynamic section is read whole: `readelf -d | grep -q` would let grep exit
# on the first match, readelf would then die of SIGPIPE, and `pipefail` would
# report 141 -- the check would silently pass on the case it exists to catch.
dynamic="$("$readelf" -d "$jni_so" 2>/dev/null || true)"
if grep -q 'NEEDED.*libvulkan\.so' <<<"$dynamic"; then
    echo '[apk] product .so has DT_NEEDED libvulkan.so; ADR-036 requires the hidden shim' >&2
    exit 1
fi

# Only the final release product is stripped.  Release hides internal symbols
# at compile time through -fvisibility=hidden, so .dynsym keeps the JNI surface
# only.  Debug keeps the unstripped symbols for wc3.recomp.debug, and the
# release-pgo training APK is not a product: its counters must stay mergeable.
strip_product=0
[ "$variant" = release ] && [ "$is_profile" = 0 ] && strip_product=1
if [ "$strip_product" = 1 ]; then
    "$strip" --strip-all "$jni_so"
    sections=$("$readelf" -S "$jni_so")
    if ! grep -q '\.dynsym' <<<"$sections" || grep -q '\.symtab' <<<"$sections" ||
       grep -q '\.debug_' <<<"$sections"; then
        echo '[apk] release strip removed .dynsym or kept .symtab/.debug_*' >&2
        exit 1
    fi
    dynsyms=$("$readelf" --dyn-syms "$jni_so")
    if ! grep -q 'Java_wc3_recomp_' <<<"$dynsyms" ||
       ! grep -qw android_main <<<"$dynsyms" ||
       ! grep -qw JNI_OnLoad <<<"$dynsyms"; then
        echo '[apk] release JNI/android_main surface missing from .dynsym' >&2
        exit 1
    fi
    echo '[apk] hidden visibility release: .dynsym has the JNI surface only'
fi

# Pinned hooks, copied from the vendor directory.  A previous APK can seed the
# hooks on a clean checkout, matching the old-tree workflow without copying
# binaries into the repository.
hook_main=be1cbb5774d76d1a06be0e2f67d4c11d681f9af9cb8959d5e2a6c0fa285bc103
hook_impl=f95475bd98254c9172c9efa29ced69dc3404631fff96fbb589b4c919e6e9d855
adrenotools=$root/build/android-shared/adrenotools
if [ -n "${WC3_ADRENOTOOLS_DIR:-}" ]; then
    custom=$(wc3_abs "$WC3_ADRENOTOOLS_DIR")
    # Use custom hooks only when they are the pinned bytes.  A custom archive
    # directory may be a read-only legacy tree; never seed it from an APK.
    if [ "$(wc3_sha256 "$custom/libmain_hook.so" 2>/dev/null || true)" = "$hook_main" ] &&
       [ "$(wc3_sha256 "$custom/libhook_impl.so" 2>/dev/null || true)" = "$hook_impl" ]; then
        adrenotools=$custom
    fi
fi
hooks_ok=1
[ "$(wc3_sha256 "$adrenotools/libmain_hook.so" 2>/dev/null || true)" = "$hook_main" ] ||
    hooks_ok=0
[ "$(wc3_sha256 "$adrenotools/libhook_impl.so" 2>/dev/null || true)" = "$hook_impl" ] ||
    hooks_ok=0
old_apk=$root/build/android_app/wc3-$artifact_variant.apk
if [ ! -f "$old_apk" ] && [ "$artifact_variant" != "$variant" ]; then
    old_apk=$root/build/android_app/wc3-$variant.apk
fi
[ -f "$old_apk" ] || old_apk=$root/build/android_app/wc3-debug.apk
if [ "$hooks_ok" = 0 ] && [ -f "$old_apk" ]; then
    # Seed only the two hook DSOs; rebuilding the archives is unnecessary for
    # packaging and would require the git source tree on an offline host.
    mkdir -p "$adrenotools"
    "$zip_tool" extract-hooks "$old_apk" "$adrenotools" || exit 1
fi
for pair in "libmain_hook.so=$hook_main" "libhook_impl.so=$hook_impl"; do
    f=${pair%%=*}; want=${pair#*=}
    [ -f "$adrenotools/$f" ] || {
        echo "[apk] unavailable: $adrenotools/$f; run tools/android/build_adrenotools.sh --from-apk <apk>" >&2
        exit 2; }
    got=$(wc3_sha256 "$adrenotools/$f")
    [ "$got" = "$want" ] || { echo "[apk] $f sha256 $got != pinned $want" >&2; exit 1; }
    cp "$adrenotools/$f" "$jni_dir/$f"
done
cp "$libcxx" "$jni_dir/libc++_shared.so"

# Resolve the GameActivity AAR once and keep a local Maven repository next to
# the variant output.  The Gradle cache is only a source, never a required
# network dependency.
if [ -n "$aar_arg" ]; then
    aar=$aar_arg
else
    aar=$(wc3_find_gameactivity_aar "$out" || true)
    if [ -z "$aar" ] && [ "$artifact_variant" != "$variant" ]; then
        aar=$(wc3_find_gameactivity_aar \
            "$root/build/android_app/$variant" || true)
    fi
fi
[ -n "$aar" ] && [ -f "$aar" ] || {
    echo '[apk] unavailable: games-activity-4.4.2.aar; pass --aar' >&2; exit 2; }
aar=$(wc3_abs "$aar")
if [ "$aar" != "$out/games-activity-4.4.2.aar" ]; then
    cp "$aar" "$out/games-activity-4.4.2.aar"
fi
local_maven=$out/local-maven
dest=$local_maven/androidx/games/games-activity/4.4.2
mkdir -p "$dest"
cp "$aar" "$dest/games-activity-4.4.2.aar"
pom=$(wc3_find_gameactivity_pom "$out" || true)
if [ -z "$pom" ] && [ "$artifact_variant" != "$variant" ]; then
    pom=$(wc3_find_gameactivity_pom \
        "$root/build/android_app/$variant" || true)
fi
if [ -n "$pom" ]; then
    pom=$(wc3_abs "$pom")
    cp "$pom" "$dest/games-activity-4.4.2.pom"
else
    # The AAR carries no transitive dependency of its own.  Keep the local
    # Maven repository usable even if a source snapshot omitted libs/*.pom.
    cat > "$dest/games-activity-4.4.2.pom" <<'POM'
<project xmlns="http://maven.apache.org/POM/4.0.0">
  <modelVersion>4.0.0</modelVersion>
  <groupId>androidx.games</groupId>
  <artifactId>games-activity</artifactId>
  <version>4.4.2</version>
  <packaging>aar</packaging>
</project>
POM
fi

gradle_app=$out/gradle-app
gradle_cache=$out/gradle-cache
mkdir -p "$gradle_app" "$gradle_cache"
github_res_dir=""
if [ "$github_release" = 1 ]; then
    github_res_dir=$out/github-release-res
    rm -rf "$github_res_dir"
    mkdir -p "$github_res_dir"
    python_bin=$(command -v python3 || true)
    [ -n "$python_bin" ] || {
        echo '[apk] unavailable: python3 not found (Pillow required for --github-release)' >&2
        exit 2; }
    "$python_bin" "$root/tools/android/github_release_branding.py" \
        --icons-dir "$icons_dir" --out-dir "$github_res_dir" || exit 1
fi
gradle_args=(
    --no-daemon --console=plain
    --project-cache-dir "$gradle_cache"
    -p "$root/apps/android_gameactivity"
    "-Pwc3GameActivityBuildDir=$gradle_app"
    "-Pwc3JniLibs$jni_prop=$jni_root"
    "-Pwc3LocalMaven=$local_maven"
    "-Pandroid.aapt2FromMavenOverride=$aapt2"
    ':app:clean' "$gradle_task"
)
[ "$github_release" = 1 ] &&
    gradle_args+=("-Pwc3ReleaseResOverlay=$github_res_dir")
[ "$offline" = 1 ] && gradle_args=(--offline "${gradle_args[@]}")

export JAVA_HOME=$java_home
export ANDROID_HOME=$sdk
export ANDROID_SDK_ROOT=$sdk
# Honor a writable custom Gradle home; otherwise use the per-user cache that
# already contains the offline dependency set.
gradle_home=${GRADLE_USER_HOME:-$HOME/.gradle}
if ! mkdir -p "$gradle_home" 2>/dev/null || [ ! -w "$gradle_home" ]; then
    gradle_home=$HOME/.gradle
    mkdir -p "$gradle_home"
fi
export GRADLE_USER_HOME=$gradle_home
export GRADLE_OPTS=${GRADLE_OPTS:--Xmx1536m -Dorg.gradle.native=false -Dfile.encoding=UTF-8}

echo "[apk] gradle  $gradle"
echo "[apk] home    $GRADLE_USER_HOME"
echo "[apk] jdk     $java_home"
echo "[apk] variant $variant output $artifact_variant"
"$gradle" "${gradle_args[@]}"

apk_dir=$gradle_app/outputs/apk/$gradle_variant
apk=$apk_dir/app-$gradle_variant.apk
[ -f "$apk" ] || apk=$(find "$apk_dir" -name '*.apk' -print 2>/dev/null | head -n 1 || true)
[ -f "$apk" ] || { echo '[apk] no APK produced' >&2; exit 1; }
final=$root/build/android_app/wc3-$artifact_variant.apk
cp "$apk" "$final"

"$zipalign" -c -P 16 4 "$final" || { echo '[apk] APK is not 16 KiB page aligned' >&2; exit 1; }

so_hash=$(wc3_sha256 "$jni_so")
"$zip_tool" verify-apk "$final" "$so_hash" || exit 1

echo "[apk] apk     $final ($(wc3_file_size "$final") bytes)"

if [ "$github_release" = 1 ]; then
    badging=$("$aapt2" dump badging "$final") || {
        echo '[apk] failed to inspect GitHub release APK labels' >&2; exit 1; }
    if ! grep -Eq "launchable-activity: name='wc3\.recomp\.Wc3RocLauncherActivity'.*label='RoC'" <<<"$badging" ||
       ! grep -Eq "launchable-activity: name='wc3\.recomp\.Wc3TftLauncherActivity'.*label='TFT'" <<<"$badging"; then
        echo '[apk] GitHub release labels RoC/TFT missing from APK' >&2
        exit 1
    fi
    echo '[apk] GitHub release labels verified: RoC, TFT'
fi

if [ "$install" = 1 ] || [ "$launch" = 1 ]; then
    [ -f "$adb" ] || { echo '[apk] unavailable: adb not found' >&2; exit 2; }
    adb_args=()
    [ -n "$serial" ] && adb_args=(-s "$serial")
    "$adb" ${adb_args[@]+"${adb_args[@]}"} install -r "$final"
    if [ "$launch" = 1 ]; then
        package=wc3.recomp
        [ "$is_debug" = 1 ] && package=wc3.recomp.debug
        # Wake and dismiss the keyguard when the device permits it.  Neither
        # command is required for am start, so older devices may ignore them.
        "$adb" ${adb_args[@]+"${adb_args[@]}"} shell cmd power wakeup >/dev/null 2>&1 || true
        "$adb" ${adb_args[@]+"${adb_args[@]}"} shell wm dismiss-keyguard >/dev/null 2>&1 || true
        "$adb" ${adb_args[@]+"${adb_args[@]}"} shell am start -n "$package/wc3.recomp.Wc3GameActivity"
    fi
fi
echo "[apk] built $artifact_variant"

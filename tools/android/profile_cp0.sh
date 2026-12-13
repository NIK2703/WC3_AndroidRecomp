#!/usr/bin/env bash
# CP-0 measurement driver (Termux/Linux/macOS).
#
# This is the non-Windows counterpart of tools/android/profile_app.ps1 and it
# follows the runbook of docs/plans/2026-12-12-hle-cpu-fps-plan.md, section
# "CP-0: runbook": simpleperf (not Perfetto) attached to a running match,
# symbolized with the unstripped libwc3gameactivity.so from the build tree,
# plus a record of the exact artifacts the numbers belong to.
#
# Usage:
#   tools/android/profile_cp0.sh --check
#   tools/android/profile_cp0.sh --variant debug --seconds 10 --run
#   tools/android/profile_cp0.sh --variant perf --seconds 30 --run
#   tools/android/profile_cp0.sh --run --dry-run
#
# The capture path mirrors profile_app.ps1: the NDK simpleperf binary is
# pushed to the device, copied into the app's own files/ directory and run
# under run-as, because /data/local/tmp/perf.data is not writable once
# simpleperf switches to the app uid.  run-as requires the package to be
# debuggable or profileable; --check reports that before anything is captured.

set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
variant="debug"
package=""
seconds=20
out_dir=""
do_run=0
dry_run=0

die() { printf 'cp0: %s\n' "$*" >&2; exit 1; }
note() { printf 'cp0: %s\n' "$*"; }
warn() { printf 'cp0: warning: %s\n' "$*" >&2; }

usage() {
    sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --variant)  variant="${2:?}"; shift 2 ;;
        --package)  package="${2:?}"; shift 2 ;;
        --seconds)  seconds="${2:?}"; shift 2 ;;
        --out)      out_dir="${2:?}"; shift 2 ;;
        --run)      do_run=1; shift ;;
        --check)    do_run=0; shift ;;
        --dry-run)  dry_run=1; shift ;;
        -h|--help)  usage; exit 0 ;;
        *)          die "unknown argument: $1" ;;
    esac
done

case "$variant" in
    debug)   [ -n "$package" ] || package="wc3.recomp.debug" ;;
    release) [ -n "$package" ] || package="wc3.recomp" ;;
    # BV-15/ADR-040: the perf profile keeps the product package id.
    perf)    [ -n "$package" ] || package="wc3.recomp" ;;
    *)       die "--variant must be debug, release or perf" ;;
esac

case "$seconds" in
    ''|*[!0-9]*) die "--seconds must be a positive integer" ;;
esac

build_dir="$root/build/android_app/$variant"
lib_dir="$build_dir/cmake"
lib_so="$lib_dir/libwc3gameactivity.so"

find_ndk() {
    local candidate
    for candidate in "${ANDROID_NDK_ROOT:-}" "${ANDROID_NDK_HOME:-}" \
                     "$HOME/tools/android-ndk-r29" "$HOME/android-ndk-r29" \
                     "$HOME/Android/Sdk/ndk/29.0.14206865"; do
        [ -n "$candidate" ] || continue
        if [ -f "$candidate/simpleperf/report.py" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

adb_cmd=(adb)
[ -n "${ANDROID_SERIAL:-}" ] && adb_cmd+=( -s "$ANDROID_SERIAL" )

have_device() {
    [ "$("${adb_cmd[@]}" get-state 2>/dev/null | tr -d '\r')" = device ]
}

pid_of() {
    "${adb_cmd[@]}" shell pidof "$package" 2>/dev/null | tr -d '\r' | awk '{print $1}'
}

check() {
    local failures=0 ndk="" simpleperf="" debuggable=no
    command -v adb >/dev/null 2>&1 || { warn "adb not found in PATH"; failures=$((failures + 1)); }
    command -v python3 >/dev/null 2>&1 || { warn "python3 not found (simpleperf report needs it)"; failures=$((failures + 1)); }

    if ! have_device; then
        warn "no adb device (state != device); set ANDROID_SERIAL or connect first"
        failures=$((failures + 1))
    else
        note "device: $("${adb_cmd[@]}" shell getprop ro.product.model 2>/dev/null | tr -d '\r') api $("${adb_cmd[@]}" shell getprop ro.build.version.sdk 2>/dev/null | tr -d '\r')"
        note "device perf_harden=$("${adb_cmd[@]}" shell getprop security.perf_harden 2>/dev/null | tr -d '\r') perf_event_paranoid=$("${adb_cmd[@]}" shell cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null | tr -d '\r')"
        if "${adb_cmd[@]}" shell pm list packages 2>/dev/null | tr -d '\r' | grep -x "package:$package" >/dev/null; then
            note "package $package installed"
        else
            warn "package $package is not installed"
            failures=$((failures + 1))
        fi
        if "${adb_cmd[@]}" shell run-as "$package" true >/dev/null 2>&1; then
            debuggable=yes
            note "run-as $package: ok (debuggable)"
        else
            note "run-as $package: denied (not debuggable)"
        fi
    fi

    if [ -f "$lib_so" ]; then
        note "unstripped lib: $lib_so ($(stat -c %y "$lib_so" 2>/dev/null | cut -d. -f1))"
        if readelf -S "$lib_so" 2>/dev/null | grep -q '\.symtab'; then
            note "symbols: .symtab present"
        else
            warn "symbols: .symtab MISSING - the profile would not be symbolizable"
            failures=$((failures + 1))
        fi
    else
        warn "unstripped lib missing: $lib_so"
        failures=$((failures + 1))
    fi

    if ndk="$(find_ndk)"; then
        simpleperf="$ndk/simpleperf/bin/android/arm64/simpleperf"
        [ -f "$simpleperf" ] || { warn "simpleperf binary missing: $simpleperf"; failures=$((failures + 1)); }
        note "ndk: $ndk"
    else
        warn "Android NDK with simpleperf/report.py not found (set ANDROID_NDK_ROOT)"
        failures=$((failures + 1))
    fi

    local pid
    pid="$(pid_of || true)"
    if [ -n "$pid" ]; then
        note "running pid: $pid"
    else
        note "running pid: none (start the app in a match before --run)"
    fi

    echo
    if [ "$failures" -ne 0 ]; then
        note "CAPTURE BLOCKED ($failures problem(s) above)"
        return 1
    fi
    if [ "$debuggable" != yes ]; then
        warn "$package is not debuggable and declares no <profileable> for release"
        warn "simpleperf cannot attach from a shell uid without root; see BV-13.4"
        note "CAPTURE BLOCKED (app not profileable)"
        return 1
    fi
    note "CAPTURE READY (path=run-as, variant=$variant)"
}

capture() {
    local ndk simpleperf pid stamp out perf_data device_tool app_tool device_data
    ndk="$(find_ndk)" || die "Android NDK with simpleperf/report.py not found"
    simpleperf="$ndk/simpleperf/bin/android/arm64/simpleperf"
    [ -f "$simpleperf" ] || die "simpleperf binary missing: $simpleperf"
    [ -f "$lib_so" ] || die "unstripped lib missing: $lib_so"
    readelf -S "$lib_so" 2>/dev/null | grep -q '\.symtab' \
        || die "no .symtab in $lib_so: the capture would not be symbolizable"

    if [ "$dry_run" -eq 1 ]; then
        pid="<pid>"
    else
        pid="$(pid_of || true)"
        [ -n "$pid" ] || die "package $package is not running; start a match first"
    fi

    stamp="$(date -u +%Y%m%d-%H%M%S)"
    out="${out_dir:-$root/build/profiles/cp0-$variant-$stamp}"
    perf_data="$out/simpleperf.data"
    device_tool="/data/local/tmp/wc3-simpleperf"
    app_tool="files/wc3-simpleperf"
    device_data="files/perf.data"

    if [ "$dry_run" -eq 1 ]; then
        cat <<EOF
cp0: dry run, nothing is executed
  mkdir -p $out
  adb push $simpleperf $device_tool
  adb shell run-as $package mkdir -p files
  adb shell run-as $package cp $device_tool $app_tool
  adb shell run-as $package chmod 700 $app_tool
  adb shell setprop security.perf_harden 0
  adb shell run-as $package $app_tool record --in-app -o $device_data \\
      -e task-clock:u -f 1000 --duration $seconds -g -p $pid
  adb exec-out run-as $package cat $device_data > $perf_data
  python3 $ndk/simpleperf/binary_cache_builder.py -i $perf_data -lib $lib_dir \\
      --ndk_path $ndk --disable_adb_root
  python3 $ndk/simpleperf/report.py -i $perf_data -g --percent-limit 0.5 \\
      -o $out/simpleperf-report.txt
  python3 $ndk/simpleperf/report.py -i $perf_data --sort dso,symbol \\
      --percent-limit 0.01 -o $out/simpleperf-flat.txt
  python3 $ndk/simpleperf/report.py -i $perf_data --sort comm,tid \\
      --percent-limit 0.01 -o $out/simpleperf-threads.txt
EOF
        return 0
    fi

    mkdir -p "$out"
    note "capture $package pid=$pid ${seconds}s -> $out"

    {
        printf 'when_utc=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
        printf 'git_head=%s\n' "$(git -C "$root" rev-parse HEAD 2>/dev/null || echo unknown)"
        printf 'git_dirty=%s\n' "$(git -C "$root" status --porcelain 2>/dev/null | wc -l)"
        printf 'variant=%s\n' "$variant"
        printf 'package=%s\n' "$package"
        printf 'pid=%s\n' "$pid"
        printf 'seconds=%s\n' "$seconds"
        printf 'device_model=%s\n' "$("${adb_cmd[@]}" shell getprop ro.product.model | tr -d '\r')"
        printf 'device_api=%s\n' "$("${adb_cmd[@]}" shell getprop ro.build.version.sdk | tr -d '\r')"
        printf 'perf_harden=%s\n' "$("${adb_cmd[@]}" shell getprop security.perf_harden | tr -d '\r')"
        printf 'lib_sha256=%s\n' "$(sha256sum "$lib_so" | cut -d' ' -f1)"
        printf 'lib_mtime=%s\n' "$(stat -c %y "$lib_so" | cut -d. -f1)"
        local apk_path
        apk_path="$("${adb_cmd[@]}" shell pm path "$package" | tr -d '\r' | head -1 | sed 's/^package://')"
        printf 'apk_path=%s\n' "$apk_path"
        printf 'apk_sha256=%s\n' "$("${adb_cmd[@]}" shell sha256sum "$apk_path" | awk '{print $1}' | tr -d '\r')"
    } > "$out/capture.txt"

    "${adb_cmd[@]}" push "$simpleperf" "$device_tool" >/dev/null
    "${adb_cmd[@]}" shell chmod 755 "$device_tool"
    "${adb_cmd[@]}" shell run-as "$package" mkdir -p files >/dev/null
    "${adb_cmd[@]}" shell run-as "$package" cp "$device_tool" "$app_tool"
    "${adb_cmd[@]}" shell run-as "$package" chmod 700 "$app_tool"
    "${adb_cmd[@]}" shell run-as "$package" rm -f "$device_data" >/dev/null 2>&1 || true
    "${adb_cmd[@]}" shell setprop security.perf_harden 0 >/dev/null 2>&1 || true

    local rc=0
    "${adb_cmd[@]}" shell run-as "$package" "$app_tool" record --in-app \
        -o "$device_data" -e task-clock:u -f 1000 --duration "$seconds" \
        -g -p "$pid" || rc=$?
    "${adb_cmd[@]}" exec-out run-as "$package" cat "$device_data" > "$perf_data" || rc=$?
    "${adb_cmd[@]}" shell run-as "$package" rm -f "$device_data" "$app_tool" >/dev/null 2>&1 || true
    "${adb_cmd[@]}" shell rm -f "$device_tool" >/dev/null 2>&1 || true

    [ "$rc" -eq 0 ] || die "simpleperf record failed (rc=$rc)"
    [ -s "$perf_data" ] || die "simpleperf produced no data: $perf_data"

    python3 "$ndk/simpleperf/binary_cache_builder.py" -i "$perf_data" \
        -lib "$lib_dir" --ndk_path "$ndk" --disable_adb_root || \
        warn "binary cache is incomplete; symbols may fall back to addresses"
    python3 "$ndk/simpleperf/report.py" -i "$perf_data" -g \
        --percent-limit 0.5 -o "$out/simpleperf-report.txt"
    python3 "$ndk/simpleperf/report.py" -i "$perf_data" --sort dso,symbol \
        --percent-limit 0.01 -o "$out/simpleperf-flat.txt"
    python3 "$ndk/simpleperf/report.py" -i "$perf_data" --sort comm,tid \
        --percent-limit 0.01 -o "$out/simpleperf-threads.txt"

    printf '\ncp0: section 2 hotspots (self time, flat report)\n'
    grep -E 'thin_wrap|dispatch_common|guest_range_add|hle_call|wc3_guest_' \
        "$out/simpleperf-flat.txt" || true
    printf '\ncp0: artifacts\n  %s\n  %s\n  %s\n  %s\n' \
        "$out/capture.txt" "$perf_data" "$out/simpleperf-report.txt" \
        "$out/simpleperf-flat.txt"
}

if [ "$do_run" -eq 1 ]; then
    capture
else
    check
fi

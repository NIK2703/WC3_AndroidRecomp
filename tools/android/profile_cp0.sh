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
#   tools/android/profile_cp0.sh --variant debug --seconds 30 --logcat --run
#   tools/android/profile_cp0.sh --run --dry-run
#
# Captures are compared pairwise by symbol with
#   python3 tools/analysis/compare_simpleperf.py <A>/full-self.txt <B>/full-self.txt
# and the W0 counter lines of a debug run are summarised with
#   adb logcat -d --pid="$(adb shell pidof wc3.recomp.debug | tr -d '\r')" > run.log
#   python3 tools/analysis/summarize_perf_log.py run.log
#
# --logcat clears logcat before the record, dumps the lines of the recorded pid
# next to the capture (`logcat -d --pid`: ADR-030 installs debug and release
# side by side, and a global dump would mix two processes' cumulative counters)
# and runs the summariser into counters.txt.  The default debug tag set already
# carries GRAPHICS and AUDIO (setstream, wc3audio); the [perf] groups need PERF
# in -DWC3_DEBUG_TAGS when the app is built, otherwise the summary says so.
#
# Which variant answers which question: --variant perf is release code
# generation (O3/ThinLTO/PGO, WC3_DEBUG=OFF) and is the only side of a PM-19
# timing A/B; --variant debug (O2, probes) is where the W0 counters exist, so
# the counters describe the debug build and never replace a timing A/B.
# --check prints the actual codegen from CMakeCache.txt and warns when a native
# input is newer than the built library: a capture of a stale build describes
# older code and would be read as a null result.  It also compares the hash of
# the installed APK with build/android_app/wc3-<variant>.apk, because the tag
# list and the symbol table both describe the tree while the process runs the
# install: a stale install prints no [perf] lines and symbolises against a
# different lib, and both failures look like "the counters never fired".
#
# Exit codes: 0 capture ok (or --check ready), 1 capture/check failed,
# 2 simpleperf data written but no [perf] counter line was captured (the
# summary says which of the two causes applies).
#
# The capture path mirrors profile_app.ps1: the NDK simpleperf binary is
# pushed to the device, copied into the app's own files/ directory and run
# under run-as, because /data/local/tmp/perf.data is not writable once
# simpleperf switches to the app uid.  run-as requires the package to be
# debuggable or profileable; --check reports that before anything is captured.
# The perf build ships under the product package id with a debuggable manifest
# (BV-15/ADR-040), so a perf capture needs that APK installed: a release APK
# installed over it makes the check block and names the APK to install.

set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
variant="debug"
package=""
seconds=20
out_dir=""
do_run=0
dry_run=0
want_logcat=0

die() { printf 'cp0: %s\n' "$*" >&2; exit 1; }
note() { printf 'cp0: %s\n' "$*"; }
warn() { printf 'cp0: warning: %s\n' "$*" >&2; }

usage() {
    # The leading comment block, without the shebang and without line numbers
    # to keep in sync when the header grows.
    awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' \
        "${BASH_SOURCE[0]}"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --variant)  variant="${2:?}"; shift 2 ;;
        --package)  package="${2:?}"; shift 2 ;;
        --seconds)  seconds="${2:?}"; shift 2 ;;
        --out)      out_dir="${2:?}"; shift 2 ;;
        --logcat)   want_logcat=1; shift ;;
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

# The counters are debug-only: the perf and release variants are built with
# -DWC3_DEBUG=OFF (BV-15/ADR-040), so a logcat dump of them has no [perf],
# setstream or [wc3audio] lines.  Saying so here beats an empty counters.txt.
if [ "$want_logcat" -eq 1 ] && [ "$variant" != debug ]; then
    warn "--variant $variant is built with WC3_DEBUG=OFF: no [perf]/setstream/[wc3audio] lines will be logged; take the counters from --variant debug"
fi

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

# `readelf -S | grep -q` is wrong here: with `set -o pipefail`, grep -q exits as
# soon as it matches, readelf then dies of SIGPIPE, and the pipeline reports
# 141 even though the section is present.  The output is taken whole instead.
has_symtab() {
    local sections
    sections="$(readelf -S "$1" 2>/dev/null || true)"
    case "$sections" in
        *'.symtab'*) return 0 ;;
        *)           return 1 ;;
    esac
}

# The debug tag set the build was configured with.  A [perf]/setstream/[wc3audio]
# line only exists if the matching tag was on when the library was compiled, so
# this is checked before a run rather than discovered in an empty summary.
debug_tags_of() {
    local cache="$build_dir/cmake/CMakeCache.txt"
    [ -f "$cache" ] || return 1
    awk -F= '/^WC3_DEBUG_TAGS:[A-Z]+=/{print substr($0, index($0, "=") + 1); exit}' \
        "$cache"
}

# The code-generation shape of the build the capture belongs to.  PM-19 needs
# both sides of an A/B to share it: a PGO profile, an LTO mode or an
# optimization-level change moves symbol shares by more than the change under
# test, so the same numbers would answer the wrong question.  `--variant perf`
# is documented as release code generation; this is where that is checked
# instead of assumed.
codegen_of() {
    local cache="$build_dir/cmake/CMakeCache.txt"
    [ -f "$cache" ] || return 1
    awk -F= '
        /^WC3_OPT_LEVEL:[A-Z]+=/  { opt = substr($0, index($0, "=") + 1) }
        /^WC3_LTO:[A-Z]+=/        { lto = substr($0, index($0, "=") + 1) }
        /^WC3_PGO_MODE:[A-Z]+=/   { pgo = substr($0, index($0, "=") + 1) }
        /^WC3_DEBUG:[A-Z]+=/      { dbg = substr($0, index($0, "=") + 1) }
        /^WC3_PERF:[A-Z]+=/       { prf = substr($0, index($0, "=") + 1) }
        END {
            if (opt == "" && lto == "" && pgo == "") exit 1
            printf "opt=%s,lto=%s,pgo=%s,debug=%s,perf=%s\n",
                   opt ? opt : "?", lto ? lto : "?", pgo ? pgo : "?",
                   dbg ? dbg : "?", prf ? prf : "?"
        }' "$cache"
}

# Native inputs newer than the built library mean the capture would describe
# older code than the tree: an A/B taken after an edit without a rebuild shows
# nothing and looks like a null result.  Counting instead of listing keeps it
# cheap and avoids a SIGPIPE pipeline under `pipefail`.
stale_build() {
    local lib="$1" count=0 newest=""
    [ -f "$lib" ] || return 1
    count="$(find "$root/runtime" "$root/cmake" "$root/CMakeLists.txt" \
                  -type f -newer "$lib" 2>/dev/null | wc -l)"
    count="${count//[!0-9]/}"
    [ -n "$count" ] && [ "$count" -gt 0 ] || return 1
    newest="$(find "$root/runtime" "$root/cmake" "$root/CMakeLists.txt" \
                   -type f -newer "$lib" -printf '%T@ %p\n' 2>/dev/null \
              | sort -nr | awk 'NR == 1 { keep = $0 } END { print keep }')"
    printf '%s %s\n' "$count" "${newest#* }"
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
        if has_symtab "$lib_so"; then
            note "symbols: .symtab present"
        else
            warn "symbols: .symtab MISSING - the profile would not be symbolizable"
            failures=$((failures + 1))
        fi
        local stale="" stale_count="" stale_file=""
        if stale="$(stale_build "$lib_so" || true)" && [ -n "$stale" ]; then
            stale_count="${stale%% *}"
            stale_file="${stale#* }"
            [ "$stale_file" = "$stale" ] && stale_file="(name unavailable)"
            warn "build is older than the tree: $stale_count native file(s) newer, e.g. $stale_file"
            warn "  rebuild before capturing, otherwise the capture describes older code than the tree"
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

    # Counter lines are compile-time: a tag missing here cannot show up in the
    # capture, and an empty summary after a 30 s run is a wasted run.
    if [ "$variant" = debug ]; then
        local tags tag
        tags="$(debug_tags_of || true)"
        if [ -z "$tags" ]; then
            note "debug tags: unknown (no $build_dir/cmake/CMakeCache.txt)"
        else
            note "debug tags: $tags"
            for tag in PERF GRAPHICS AUDIO; do
                case ";$tags;" in
                    *";$tag;"*) ;;
                    *) warn "debug tag $tag is off: its lines will be missing from the capture"
                       [ "$tag" = PERF ] && note "  (PERF carries [perf] disp/guest_ok/qsort/frames; rebuild with -DWC3_DEBUG_TAGS=PERF;...)" ;;
                esac
            done
        fi
    fi

    # A perf capture is only "release code generation" if the tree really was
    # configured that way; report it next to the device facts so the capture is
    # self-describing.
    local codegen=""
    codegen="$(codegen_of || true)"
    if [ -n "$codegen" ]; then
        note "codegen: $codegen"
        case "$variant" in
            perf)
                case "$codegen" in
                    *",debug=OFF"*) ;;
                    *) warn "perf build has WC3_DEBUG=ON: this is not release code generation"
                       failures=$((failures + 1)) ;;
                esac
                case "$codegen" in
                    *"opt=O3"*) ;;
                    *) warn "perf build is not -O3: PM-19 timing would measure the wrong codegen" ;;
                esac
                case "$codegen" in
                    *",pgo=off"*)
                        note "  (no PGO profile in this build; the A/B must also run without one)" ;;
                esac
                ;;
        esac
    else
        note "codegen: unknown (no $build_dir/cmake/CMakeCache.txt)"
    fi

    # The tag list above comes from the tree's CMakeCache and describes the
    # library that was built, not the APK that is installed.  A stale install
    # answers the compile-time question differently: the tags promise [perf]
    # lines the process cannot print, and the symboliser would attribute
    # samples with a lib other than the one running.  One hash per side turns
    # that into a named problem instead of an empty summary.
    local built_apk="$root/build/android_app/wc3-$variant.apk"
    if [ -f "$built_apk" ] && have_device; then
        local inst_path inst_sha built_sha
        inst_path="$("${adb_cmd[@]}" shell pm path "$package" 2>/dev/null \
            | tr -d '\r' | awk 'NR == 1 { sub(/^package:/, ""); print }')"
        if [ -n "$inst_path" ]; then
            inst_sha="$("${adb_cmd[@]}" shell sha256sum "$inst_path" 2>/dev/null \
                | tr -d '\r' | awk 'NR == 1 { print $1 }')"
            built_sha="$(sha256sum "$built_apk" | awk '{print $1}')"
            if [ -n "$inst_sha" ] && [ "$inst_sha" = "$built_sha" ]; then
                note "installed APK: matches $built_apk"
            elif [ -n "$inst_sha" ]; then
                warn "installed APK is not $built_apk (sha256 differs)"
                warn "  the capture would symbolise with a different lib than the one running"
                warn "  reinstall: adb install -r \"$built_apk\""
                failures=$((failures + 1))
            else
                note "installed APK: hash unavailable (shell cannot read $inst_path)"
            fi
        fi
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
        # The perf build ships under the product package id with a debuggable
        # manifest (BV-15/ADR-040), so a release APK installed over it is the
        # usual reason run-as is denied.  Say which APK is installed instead of
        # guessing at manifest flags.
        warn "$package is not debuggable: the installed APK is not a profiling build"
        local perf_apk="$root/build/android_app/wc3-perf.apk" installed=""
        installed="$("${adb_cmd[@]}" shell pm path "$package" 2>/dev/null \
            | tr -d '\r' | awk 'NR == 1 { sub(/^package:/, ""); print }')"
        if [ -n "$installed" ]; then
            note "  installed: $installed ($("${adb_cmd[@]}" shell stat -c %s "$installed" 2>/dev/null | tr -d '\r') B)"
        fi
        if [ -f "$perf_apk" ]; then
            note "  perf APK:  $perf_apk ($(stat -c %s "$perf_apk" 2>/dev/null) B)"
            note "  install it with: adb install -r \"$perf_apk\" (same package id replaces this one)"
        else
            note "  build it with: tools/android/build_apk.sh --variant perf"
        fi
        warn "simpleperf cannot attach from a shell uid without root; see BV-13.4"
        note "CAPTURE BLOCKED (app not profileable)"
        return 1
    fi
    note "CAPTURE READY (path=run-as, variant=$variant)"
}

capture() {
    local ndk simpleperf pid stamp out perf_data device_tool app_tool device_data
    local counters_missing=0
    ndk="$(find_ndk)" || die "Android NDK with simpleperf/report.py not found"
    simpleperf="$ndk/simpleperf/bin/android/arm64/simpleperf"
    [ -f "$simpleperf" ] || die "simpleperf binary missing: $simpleperf"
    [ -f "$lib_so" ] || die "unstripped lib missing: $lib_so"
    has_symtab "$lib_so" \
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
EOF
        if [ "$want_logcat" -eq 1 ]; then
            printf '  adb logcat -c\n'
        fi
        cat <<EOF
  adb shell run-as $package mkdir -p files
  adb shell run-as $package cp $device_tool $app_tool
  adb shell run-as $package chmod 700 $app_tool
  adb shell setprop security.perf_harden 0
  adb shell run-as $package $app_tool record --in-app -o $device_data \\
      -e task-clock:u -f 1000 --duration $seconds -g -p $pid
  adb exec-out run-as $package cat $device_data > $perf_data
EOF
        if [ "$want_logcat" -eq 1 ]; then
            printf '  adb logcat -d --pid=%s > %s/logcat.txt\n' "$pid" "$out"
            printf '  python3 %s/tools/analysis/summarize_perf_log.py ' "$root"
            printf '%s/logcat.txt > %s/counters.txt\n' "$out" "$out"
        fi
        cat <<EOF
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
        printf 'codegen=%s\n' "$(codegen_of || echo unknown)"
        printf 'pid=%s\n' "$pid"
        printf 'seconds=%s\n' "$seconds"
        printf 'device_model=%s\n' "$("${adb_cmd[@]}" shell getprop ro.product.model | tr -d '\r')"
        printf 'device_api=%s\n' "$("${adb_cmd[@]}" shell getprop ro.build.version.sdk | tr -d '\r')"
        printf 'perf_harden=%s\n' "$("${adb_cmd[@]}" shell getprop security.perf_harden | tr -d '\r')"
        printf 'lib_sha256=%s\n' "$(sha256sum "$lib_so" | cut -d' ' -f1)"
        printf 'lib_mtime=%s\n' "$(stat -c %y "$lib_so" | cut -d. -f1)"
        local apk_path
        # `head -1 | sed` would let head close the pipe early and `tr` die of
        # SIGPIPE under `pipefail`; awk reads the whole stream.
        apk_path="$("${adb_cmd[@]}" shell pm path "$package" | tr -d '\r' \
            | awk 'NR == 1 { sub(/^package:/, ""); print }')"
        printf 'apk_path=%s\n' "$apk_path"
        printf 'apk_sha256=%s\n' "$("${adb_cmd[@]}" shell sha256sum "$apk_path" | awk '{print $1}' | tr -d '\r')"
        printf 'logcat=%s\n' "$([ "$want_logcat" -eq 1 ] && echo on || echo off)"
    } > "$out/capture.txt"

    "${adb_cmd[@]}" push "$simpleperf" "$device_tool" >/dev/null
    "${adb_cmd[@]}" shell chmod 755 "$device_tool"
    "${adb_cmd[@]}" shell run-as "$package" mkdir -p files >/dev/null
    "${adb_cmd[@]}" shell run-as "$package" cp "$device_tool" "$app_tool"
    "${adb_cmd[@]}" shell run-as "$package" chmod 700 "$app_tool"
    "${adb_cmd[@]}" shell run-as "$package" rm -f "$device_data" >/dev/null 2>&1 || true
    "${adb_cmd[@]}" shell setprop security.perf_harden 0 >/dev/null 2>&1 || true

    if [ "$want_logcat" -eq 1 ]; then
        "${adb_cmd[@]}" logcat -c >/dev/null 2>&1 || \
            warn "logcat -c failed; the dump will also carry earlier lines"
    fi

    local rc=0
    "${adb_cmd[@]}" shell run-as "$package" "$app_tool" record --in-app \
        -o "$device_data" -e task-clock:u -f 1000 --duration "$seconds" \
        -g -p "$pid" || rc=$?
    "${adb_cmd[@]}" exec-out run-as "$package" cat "$device_data" > "$perf_data" || rc=$?
    if [ "$want_logcat" -eq 1 ]; then
        # Only the recorded process: ADR-030 installs the debug and the release
        # variant side by side, and a global dump would mix their counters.
        if ! "${adb_cmd[@]}" logcat -d --pid="$pid" > "$out/logcat.txt" 2>/dev/null; then
            warn "logcat --pid=$pid failed (needs API 24+ and a shell-visible pid); dumping everything, another variant may interleave"
            "${adb_cmd[@]}" logcat -d > "$out/logcat.txt" 2>/dev/null || \
                warn "logcat -d failed; no counter lines captured"
        fi
    fi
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

    if [ "$want_logcat" -eq 1 ] && [ -s "$out/logcat.txt" ]; then
        python3 "$root/tools/analysis/summarize_perf_log.py" \
            "$out/logcat.txt" > "$out/counters.txt" 2>&1 || \
            warn "counter summary failed; see $out/counters.txt"
        printf '\ncp0: W0 counter summary (tools/analysis/summarize_perf_log.py)\n'
        sed -n '1,80p' "$out/counters.txt" || true

        # The tags are compile-time, so "no [perf] line" is not a quiet window
        # that a longer run would fix: either the installed APK predates the
        # PERF tag or the process never reached 2^26 bumps.  Either way the
        # run has no counters, and a zero exit would call it a success.
        local perf_lines
        perf_lines="$(grep -c '\[perf\]' "$out/logcat.txt" 2>/dev/null || true)"
        perf_lines="${perf_lines//[!0-9]/}"
        if [ -z "$perf_lines" ] || [ "$perf_lines" -eq 0 ]; then
            counters_missing=1
            case ";$(debug_tags_of || true);" in
                *";PERF;"*)
                    warn "no [perf] line in the log although the tree was built with PERF"
                    warn "  the installed APK is probably older than the build, or the run made fewer than 2^26 bumps"
                    ;;
                *)
                    warn "PERF is off in this build: the [perf] counters were not compiled in"
                    ;;
            esac
            warn "  counters.txt explains what the summary could and could not read"
        fi
    fi

    printf '\ncp0: artifacts\n  %s\n  %s\n  %s\n  %s\n' \
        "$out/capture.txt" "$perf_data" "$out/simpleperf-report.txt" \
        "$out/simpleperf-flat.txt"
    if [ "$want_logcat" -eq 1 ]; then
        printf '  %s\n  %s\n' "$out/logcat.txt" "$out/counters.txt"
    fi
    # Exit 2 keeps "the profiler ran but the counters were absent" out of the
    # same bucket as a clean run: the simpleperf reports are still valid, so
    # the artifacts stay, but a scripted A/B must not read it as success.
    if [ "$counters_missing" -eq 1 ]; then
        note "CAPTURE INCOMPLETE: simpleperf data is valid, counter lines are missing (see above)"
        exit 2
    fi
}

if [ "$do_run" -eq 1 ]; then
    capture
else
    check
fi

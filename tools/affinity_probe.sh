#!/system/bin/sh
# affinity_probe.sh - M1 thread placement sampler (P0.2) and its validator
# (P0.3).
#
# Run on the device through run-as, from the app-private directory:
#
#   adb shell run-as wc3.recomp.debug sh files/affinity_probe.sh <pid> 300
#   adb shell run-as wc3.recomp.debug sh files/affinity_probe.sh --selftest 5 100
#
# The normal mode writes samples.txt (tid, last CPU, runtime delta ns),
# threads.txt (tid, comm, Cpus_allowed_list) and meta.txt into files/wc3_aff.
# The self-test starts a busy thread pinned to the given CPU, samples it and
# fails unless 100% of its runtime is attributed to that CPU.  Pull the files
# with:
#
#   adb exec-out run-as wc3.recomp.debug tar -cf - -C files wc3_aff > aff.tar
#   tar -xf aff.tar
#   python3 tools/affinity_report.py wc3_aff --main-tid <tid>
#
# One awk process per 100 ms sample: a shell loop with one awk per thread
# would put more load on the scheduler than the game.
set -u

PID=${1:-}
N=${2:-300}
D=${3:-./files/wc3_aff}
SELFTEST=0

if [ "$PID" = "--selftest" ]; then
    SELFTEST=1
    SELFTEST_CPU=${2:-5}
    N=${3:-100}
    D=${4:-./files/wc3_aff_selftest}
    case "$SELFTEST_CPU" in
        ''|*[!0-9]*) echo "invalid selftest cpu: $SELFTEST_CPU" >&2; exit 2 ;;
    esac
    command -v taskset >/dev/null 2>&1 || {
        echo "selftest unavailable: taskset not found" >&2
        exit 3
    }
    taskset -c "$SELFTEST_CPU" sh -c 'while :; do :; done' &
    PID=$!
    trap 'kill "$PID" 2>/dev/null' EXIT INT TERM
    sleep 0.2
    if ! kill -0 "$PID" 2>/dev/null; then
        echo "selftest unavailable: taskset failed for cpu $SELFTEST_CPU" >&2
        exit 3
    fi
else
    case "$PID" in
        ''|*[!0-9]*) echo "usage: $0 <pid> [samples] [outdir]" >&2; exit 2 ;;
    esac
fi

case "$N" in
    ''|*[!0-9]*) echo "invalid sample count: $N" >&2; exit 2 ;;
esac
[ "$N" -gt 0 ] || { echo "sample count must be positive" >&2; exit 2; }
[ -d "/proc/$PID/task" ] || { echo "no such process: $PID" >&2; exit 2; }

mkdir -p "$D" || exit 1
: > "$D/samples.txt"
: > "$D/threads.txt"
: > "$D/prev"
: > "$D/next"

capture_threads() {
    # comm can contain spaces and ')': match the last ")" on the line, which
    # is the one the kernel appends after comm (field 2).
    awk '
        {
            path = FILENAME
            n = split(path, p, "/")
            tid = p[n - 1]
            status = path
            sub(/\/stat$/, "/status", status)
            allowed = ""
            while ((getline line < status) > 0) {
                if (line ~ /^Cpus_allowed_list:/) {
                    sub(/^Cpus_allowed_list:[ \t]*/, "", line)
                    allowed = line
                    break
                }
            }
            close(status)
            comm = ""
            if (match($0, /\(.*\)/))
                comm = substr($0, RSTART + 1, RLENGTH - 2)
            print tid "\t" comm "\t" allowed
        }
    ' /proc/"$PID"/task/*/stat 2>/dev/null >> "$D/threads.txt" || true
}

capture_threads

{
    echo "pid $PID"
    echo "interval_ns 100000000"
    echo "samples $N"
    echo "start $(date +%s)"
    echo "uname $(uname -r)"
} > "$D/meta.txt"

i=0
while [ "$i" -lt "$N" ]; do
    : > "$D/next"
    # runtime = schedstat field 1 (ns on CPU).  CPU = /proc/.../stat field 39:
    # strip through "comm) ", then the processor is field 37 of the remainder.
    awk -v prev="$D/prev" -v outfile="$D/next" -v samples="$D/samples.txt" '
        BEGIN {
            while ((getline line < prev) > 0) {
                if (split(line, a, " ") >= 2) last[a[1]] = a[2]
            }
            close(prev)
        }
        {
            path = FILENAME
            n = split(path, p, "/")
            tid = p[n - 1]
            sched = path
            sub(/\/stat$/, "/schedstat", sched)
            rt = ""
            if ((getline sline < sched) > 0) {
                split(sline, s, " ")
                rt = s[1]
            }
            close(sched)
            if (rt !~ /^[0-9]+$/) next
            body = $0
            sub(/^.*\) /, "", body)
            split(body, f, " ")
            cpu = f[37]
            if (cpu !~ /^[0-9]+$/) next
            old = (tid in last) ? last[tid] : ""
            print tid, rt > outfile
            if (old != "" && rt + 0 >= old + 0) {
                d = rt - old
                if (d > 0) print tid "\t" cpu "\t" d >> samples
            }
        }
        END { close(outfile); close(samples) }
    ' /proc/"$PID"/task/*/stat 2>/dev/null || true
    mv "$D/next" "$D/prev"
    i=$((i + 1))
    [ "$i" -lt "$N" ] && sleep 0.1
done

capture_threads

{
    echo "end $(date +%s)"
} >> "$D/meta.txt"

echo "affinity probe: pid=$PID samples=$N dir=$D"
echo "affinity probe: $(wc -l < "$D/samples.txt") deltas, $(wc -l < "$D/threads.txt") thread lines"

if [ "$SELFTEST" -eq 1 ]; then
    kill "$PID" 2>/dev/null
    trap - EXIT INT TERM
    awk -v cpu="$SELFTEST_CPU" '
        { total[$1] += $3; if ($2 + 0 == cpu + 0) on[$1] += $3 }
        END {
            n = 0
            ok = 1
            for (tid in total) {
                n++
                if (!(tid in on) || on[tid] + 0 != total[tid] + 0) ok = 0
            }
            if (!n || !ok) {
                print "affinity probe: selftest FAIL"
                exit 1
            }
            print "affinity probe: selftest ok (100% on cpu " cpu ")"
        }
    ' "$D/samples.txt" || exit 1
fi

#!/usr/bin/env python3
"""Aggregate the M1 thread-placement probe (P0.2).

The on-device half is tools/affinity_probe.sh.  It writes three files into an
app-private directory:

    samples.txt   tid <TAB> last_cpu <TAB> runtime_delta_ns
    threads.txt   tid <TAB> comm <TAB> Cpus_allowed_list
    meta.txt      key value

`steal_share` is the share of the main core's observed runtime that belongs to
threads other than the guest main thread (docs/research/
THREAD_CORE_PARTITION_2026-12-12.md section 7, P0.2).  A sleeping thread does
not count: only positive schedstat deltas are attributed, to the last CPU the
thread ran on.

Exit codes: 0 = report produced, 1 = input is missing/unusable, 2 = usage.
"""
from __future__ import annotations

import argparse
import json
import sys
import tempfile
from pathlib import Path

AUDIO_PREFIXES = ("AudioTrack", "AAudio")


def parse_threads(path: Path) -> dict[int, tuple[str, str]]:
    threads: dict[int, tuple[str, str]] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if not line or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 2:
            parts = line.split(None, 2)
        try:
            tid = int(parts[0])
        except (ValueError, IndexError):
            continue
        comm = parts[1] if len(parts) > 1 else ""
        allowed = parts[2] if len(parts) > 2 else ""
        threads[tid] = (comm, allowed)
    return threads


def parse_samples(path: Path) -> list[tuple[int, int, int]]:
    samples: list[tuple[int, int, int]] = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split()
        if len(parts) != 3:
            continue
        try:
            tid, cpu, ns = (int(part) for part in parts)
        except ValueError:
            continue
        if tid <= 0 or cpu < 0 or cpu >= 64 or ns <= 0:
            continue
        samples.append((tid, cpu, ns))
    return samples


def mask_cpus(mask: str) -> list[int]:
    cpus: list[int] = []
    for part in (mask or "").split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            left, right = part.split("-", 1)
            try:
                first, last = int(left), int(right)
            except ValueError:
                continue
            cpus.extend(range(first, last + 1))
        else:
            try:
                cpus.append(int(part))
            except ValueError:
                continue
    return cpus


def mask_has(mask: str, cpu: int) -> bool:
    return cpu in mask_cpus(mask)


def single_cpu(mask: str) -> int | None:
    cpus = mask_cpus(mask)
    return cpus[0] if len(cpus) == 1 else None


def analyze(
    threads: dict[int, tuple[str, str]],
    samples: list[tuple[int, int, int]],
    main_tid: int | None,
    main_cpu: int | None,
) -> dict:
    if not samples:
        raise ValueError(
            "no runtime deltas: the probe was too short or /proc was unreadable"
        )

    if main_tid is None:
        candidates = [
            tid for tid, (comm, _allowed) in threads.items() if comm == "wc3-boot"
        ]
        if len(candidates) == 1:
            main_tid = candidates[0]
        elif not candidates:
            raise ValueError(
                "main thread not found (debug name 'wc3-boot' missing); "
                "pass --main-tid"
            )
        else:
            raise ValueError(
                f"multiple wc3-boot threads {candidates}; pass --main-tid"
            )
    if main_tid not in threads:
        raise ValueError(f"main tid {main_tid} is not in threads.txt")

    if main_cpu is None:
        main_cpu = single_cpu(threads[main_tid][1])
        if main_cpu is None:
            raise ValueError(
                "main thread mask is not a single CPU; pass --main-cpu "
                f"(Cpus_allowed_list={threads[main_tid][1]!r})"
            )
    if main_cpu < 0 or main_cpu >= 64:
        raise ValueError(f"main cpu {main_cpu} is outside 0..63")

    runtime: dict[int, dict[int, int]] = {}
    for tid, cpu, ns in samples:
        runtime.setdefault(tid, {})
        runtime[tid][cpu] = runtime[tid].get(cpu, 0) + ns

    main_runtime = sum(runtime.get(main_tid, {}).values())
    main_off = sum(
        ns for cpu, ns in runtime.get(main_tid, {}).items() if cpu != main_cpu
    )
    foreign_main = sum(
        runtime[tid].get(main_cpu, 0)
        for tid in runtime
        if tid != main_tid
    )
    total_main_core = main_runtime + foreign_main
    steal_share = foreign_main / total_main_core if total_main_core else 0.0

    rows = []
    for tid, cpus in runtime.items():
        comm, allowed = threads.get(tid, ("?", "?"))
        total = sum(cpus.values())
        on_main = cpus.get(main_cpu, 0)
        top_cpu = max(cpus, key=cpus.get) if cpus else -1
        rows.append(
            {
                "tid": tid,
                "comm": comm,
                "allowed": allowed,
                "total_ns": total,
                "on_main_ns": on_main,
                "top_cpu": top_cpu,
            }
        )
    rows.sort(key=lambda row: (-row["on_main_ns"], -row["total_ns"], row["tid"]))

    audio = [
        {"tid": tid, "comm": comm, "allowed": allowed,
         "on_main": mask_has(allowed, main_cpu)}
        for tid, (comm, allowed) in threads.items()
        if comm.startswith(AUDIO_PREFIXES)
    ]
    audio_on_main = any(item["on_main"] for item in audio)
    audio_known = bool(audio) and all(mask_cpus(item["allowed"]) for item in audio)

    # G0 closes the work as a no-op only when both facts are measured:
    # no measurable foreign runtime on the main core (< 1% of it) and every
    # observed AudioTrack/AAudio thread has a readable mask outside the main
    # core.  An unreadable mask is not evidence of "off main".
    g0_noop = (
        total_main_core > 0
        and steal_share < 0.01
        and audio_known
        and not audio_on_main
    )
    if not audio:
        g0_verdict = "undecided: no AudioTrack/AAudio thread observed"
    elif not audio_known:
        g0_verdict = "undecided: audio Cpus_allowed_list is empty/unreadable"
    elif g0_noop:
        g0_verdict = "no-op candidate: steal_share < 1% and audio is off main"
    else:
        g0_verdict = "proceed to P1: foreign runtime or audio on the main core"

    return {
        "main_tid": main_tid,
        "main_cpu": main_cpu,
        "main_runtime_ns": main_runtime,
        "main_off_main_ns": main_off,
        "foreign_main_ns": foreign_main,
        "steal_share": steal_share,
        "audio": audio,
        "audio_on_main": audio_on_main,
        "g0": g0_verdict,
        "g0_noop": g0_noop,
        "rows": rows,
    }


def _read_meta(path: Path) -> dict[str, str]:
    meta: dict[str, str] = {}
    if not path.is_file():
        return meta
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split(None, 1)
        if len(parts) == 2:
            meta[parts[0]] = parts[1]
    return meta


def print_report(result: dict, meta: dict[str, str]) -> None:
    if meta:
        print(
            "probe: pid={pid} samples={samples} interval_ns={interval_ns} "
            "start={start} end={end}".format(
                pid=meta.get("pid", "?"),
                samples=meta.get("samples", "?"),
                interval_ns=meta.get("interval_ns", "?"),
                start=meta.get("start", "?"),
                end=meta.get("end", "?"),
            )
        )
        try:
            start = int(meta.get("start", ""))
            end = int(meta.get("end", ""))
            samples_n = int(meta.get("samples", ""))
            duration = end - start
            if duration > 0:
                print(
                    f"probe duration: {duration}s "
                    f"({samples_n / duration:.1f} samples/s)"
                )
        except ValueError:
            pass
    print(
        f"main: tid={result['main_tid']} cpu={result['main_cpu']} "
        f"runtime={result['main_runtime_ns'] / 1e6:.1f} ms"
    )
    if result["main_runtime_ns"] == 0:
        print("warning: the main thread had no runtime; sample an active frame loop")
    if result["main_off_main_ns"]:
        print(
            f"warning: main thread ran {result['main_off_main_ns'] / 1e6:.1f} ms "
            f"off cpu {result['main_cpu']}"
        )
    print(
        f"foreign on main: {result['foreign_main_ns'] / 1e6:.1f} ms  "
        f"steal_share={result['steal_share'] * 100.0:.3f}%"
    )
    print("tid      comm                 allowed        total_ms   on_main_ms")
    for row in result["rows"]:
        print(
            f"{row['tid']:<8} {row['comm'][:20]:<20} {row['allowed'][:14]:<14} "
            f"{row['total_ns'] / 1e6:>10.1f} {row['on_main_ns'] / 1e6:>10.1f}"
        )
    if result["audio"]:
        for item in result["audio"]:
            state = "on main" if item["on_main"] else "off main"
            print(
                f"audio: tid={item['tid']} comm={item['comm']} "
                f"allowed={item['allowed']} ({state})"
            )
    else:
        print("audio: no AudioTrack/AAudio thread observed")
    print(f"G0: {result['g0']}")


def _selftest_dir(root: Path, threads: list[str], samples: list[str]) -> None:
    root.mkdir(parents=True, exist_ok=True)
    (root / "threads.txt").write_text("\n".join(threads) + "\n", encoding="utf-8")
    (root / "samples.txt").write_text("\n".join(samples) + "\n", encoding="utf-8")
    (root / "meta.txt").write_text(
        "pid 1\ninterval_ns 100000000\nsamples 10\nstart 1\nend 2\n",
        encoding="utf-8",
    )


def selftest() -> int:
    with tempfile.TemporaryDirectory(prefix="affinity_report_") as tmp:
        root = Path(tmp)

        # P0.3: a thread pinned to CPU5 must show 100% of its runtime on CPU5.
        pinned = root / "pinned"
        _selftest_dir(
            pinned,
            ["100\twc3-boot\t7", "200\tspin\t5"],
            ["100\t7\t1000000", "200\t5\t500000"],
        )
        threads = parse_threads(pinned / "threads.txt")
        samples = parse_samples(pinned / "samples.txt")
        result = analyze(threads, samples, None, None)
        spin = next(row for row in result["rows"] if row["tid"] == 200)
        if spin["on_main_ns"] != 0 or spin["total_ns"] != 500_000:
            print("selftest: pinned-thread attribution failed", file=sys.stderr)
            return 1
        if result["steal_share"] != 0.0:
            print("selftest: pinned-thread steal_share is not zero", file=sys.stderr)
            return 1

        # Foreign runtime on the main core: 250k / (1000k + 250k) = 20%.
        mixed = root / "mixed"
        _selftest_dir(
            mixed,
            ["100\twc3-boot\t7", "300\tdxvk-cs\t0-7"],
            ["100\t7\t1000000", "300\t7\t250000", "300\t4\t750000"],
        )
        result = analyze(
            parse_threads(mixed / "threads.txt"),
            parse_samples(mixed / "samples.txt"),
            None,
            None,
        )
        if abs(result["steal_share"] - 0.2) > 1e-9:
            print(
                f"selftest: steal_share {result['steal_share']} != 0.2",
                file=sys.stderr,
            )
            return 1

        # Audio on the main core must keep G0 open even with a low share.
        audio = root / "audio"
        _selftest_dir(
            audio,
            ["100\twc3-boot\t7", "400\tAudioTrack\t0-7"],
            ["100\t7\t1000000", "400\t7\t100000", "400\t4\t100000"],
        )
        result = analyze(
            parse_threads(audio / "threads.txt"),
            parse_samples(audio / "samples.txt"),
            None,
            None,
        )
        if not result["audio_on_main"] or result["g0_noop"]:
            print("selftest: audio-on-main G0 failed", file=sys.stderr)
            return 1

        if not mask_has("0-3,7", 7) or mask_has("0-3", 7):
            print("selftest: Cpus_allowed_list parser failed", file=sys.stderr)
            return 1

        try:
            analyze({100: ("other", "7")}, [(100, 7, 1)], None, None)
        except ValueError:
            pass
        else:
            print("selftest: missing main thread was not rejected", file=sys.stderr)
            return 1

    print("affinity_report: selftest ok")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dir", nargs="?", help="probe output directory")
    parser.add_argument("--main-tid", type=int)
    parser.add_argument("--main-cpu", type=int)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args(argv)

    if args.selftest:
        return selftest()
    if not args.dir:
        parser.error("dir is required unless --selftest is used")

    root = Path(args.dir)
    samples_path = root / "samples.txt"
    threads_path = root / "threads.txt"
    if not samples_path.is_file() or not threads_path.is_file():
        print(
            f"affinity_report: {root} has no samples.txt/threads.txt",
            file=sys.stderr,
        )
        return 1

    try:
        result = analyze(
            parse_threads(threads_path),
            parse_samples(samples_path),
            args.main_tid,
            args.main_cpu,
        )
    except ValueError as exc:
        print(f"affinity_report: {exc}", file=sys.stderr)
        return 1

    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print_report(result, _read_meta(root / "meta.txt"))
    return 0


if __name__ == "__main__":
    sys.exit(main())

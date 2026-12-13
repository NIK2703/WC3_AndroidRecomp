#!/usr/bin/env python3
"""Per-symbol diff of simpleperf flat reports (PM-19 helper).

PM-19 requires a series of alternating captures on one artifact identity and a
per-symbol comparison, not a single aggregate number.  Until now that diff was
made by hand from `simpleperf report --sort dso,symbol` output.  This tool does
the mechanical part and prints evidence:

  * the capture identity (cmdline, sample count, event count) of every input;
  * how much of each capture was actually parsed, so a truncated or
    differently formatted report cannot pass as a clean comparison;
  * per-symbol baseline/variant percentages and their delta, sorted by the
    absolute sample delta;
  * symbols that appeared or disappeared (a symbolization or ICF change, not a
    speedup);
  * in `--series` mode, the median of each group across several captures,
    next to each symbol's run-to-run spread inside its group: a median move
    that is smaller than the spread is marked `~` (not evidence) instead of
    being read as a gain, and below three captures per group the spread is
    withheld rather than faked from two numbers.

It never prints a speedup and never decides that a gain was achieved: the
threshold check is reported next to the medians for the operator, and the
non-overlapping-interval rule of docs/research/CP0_PROFILE_PERF_2026-12-13.md
§11.6 stays a human decision.

Usage:
  python tools/analysis/compare_simpleperf.py A.txt B.txt [--top 30]
  python tools/analysis/compare_simpleperf.py --baseline A1.txt A2.txt A3.txt \\
      --variant B1.txt B2.txt B3.txt [--threshold 3.0]
  python tools/analysis/compare_simpleperf.py --self-test
"""
from __future__ import annotations

import argparse
import contextlib
import io
import json
import re
import statistics
import sys
import tempfile
from pathlib import Path

HEADER_KEYS = ("Cmdline:", "Arch:", "Event:", "Samples:", "Event count:")

# simpleperf pads its columns with runs of spaces, but some report versions
# separate the DSO and the symbol with a single space.  The first token is
# always the percentage; the DSO is the next token when it looks like a path
# or a pseudo-DSO, and everything after it is the symbol (which may contain
# single spaces).
DSO_PREFIXES = ("/", "[vdso]", "[linker]", "[kernel.kallsyms]")

# `5.12%` or `<0.01%` (simpleperf clamps small shares).  The clamped form has
# no exact value, so it becomes half of the printed bound and is marked.
PERCENT = re.compile(r"^(<)?([0-9]+(?:\.[0-9]+)?)%$")


class ReportError(Exception):
    pass


def parse_percent(text: str) -> tuple[float, bool] | None:
    m = PERCENT.match(text.strip())
    if not m:
        return None
    value = float(m.group(2))
    if m.group(1):
        value /= 2.0
    return value, m.group(1) is not None


def parse_report(text: str) -> tuple[dict[str, str], dict[str, float], dict]:
    """Return (meta, symbol -> percent, stats).

    Rows are merged by symbol.  A symbol that the report attributes to two
    different shared objects is kept once and recorded in `multi_dso`, because
    the question this tool answers is "did this function get cheaper", not
    "which DSO owns it".
    """
    meta: dict[str, str] = {}
    symbols: dict[str, float] = {}
    counts: dict[str, int] = {}
    dso_of: dict[str, set[str]] = {}
    rows = 0
    clamped = 0
    headers = 0
    unknown_rows = 0

    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        handled = False
        for key in HEADER_KEYS:
            if s.startswith(key):
                meta[key[:-1]] = s[len(key):].strip()
                handled = True
                break
        if handled:
            continue

        parts = s.split(None, 1)
        parsed = parse_percent(parts[0]) if parts else None
        if len(parts) < 2 or parsed is None:
            # Column header, `Total`, section titles and similar.  A report
            # that actually lost rows shows up as unknown_rows, not as a
            # smaller percentage: simpleperf simply does not list the
            # unsymbolized remainder.
            if parts and parts[0] == "Overhead":
                headers += 1
            else:
                unknown_rows += 1
            continue
        pct, was_clamped = parsed
        rest = parts[1].strip()
        row_count: int | None = None
        head = rest.split(None, 1)
        if len(head) > 1 and head[0].isdigit():
            # Older reports print the sample count between the overhead and
            # the shared object.  It is authoritative when present.
            row_count = int(head[0])
            rest = head[1].strip()
            head = rest.split(None, 1)
        if head[0].startswith(DSO_PREFIXES):
            dso = head[0]
            symbol = head[1].strip() if len(head) > 1 else dso
        else:
            dso = ""
            symbol = rest
        if not symbol:
            symbol = dso
        if was_clamped:
            clamped += 1
        if row_count is not None:
            counts[symbol] = counts.get(symbol, 0) + row_count
        rows += 1
        symbols[symbol] = symbols.get(symbol, 0.0) + pct
        dso_of.setdefault(symbol, set()).add(dso)

    if rows == 0:
        raise ReportError("no symbol rows parsed")

    stats = {
        "rows": rows,
        "headers": headers,
        "unknown_rows": unknown_rows,
        "clamped_rows": clamped,
        "counts": counts,
        "parsed_percent": sum(symbols.values()),
        "multi_dso": sorted(k for k, v in dso_of.items() if len(v) > 1),
    }
    return meta, symbols, stats


def load(path: Path) -> tuple[dict[str, str], dict[str, float], dict]:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise ReportError(f"{path}: {exc}") from exc
    meta, symbols, stats = parse_report(text)
    stats["path"] = str(path)
    return meta, symbols, stats


def samples_of(meta: dict[str, str]) -> float | None:
    raw = meta.get("Samples")
    if not raw:
        return None
    try:
        return float(raw)
    except ValueError:
        return None


def delta_table(base: dict[str, float], var: dict[str, float],
                base_samples: float | None, var_samples: float | None,
                base_counts: dict[str, int] | None = None,
                var_counts: dict[str, int] | None = None):
    """Rows of (symbol, base%, var%, delta%, delta_samples|None).

    ``delta_samples`` uses the report's own sample counts when both sides print
    them (older simpleperf layouts); otherwise it is estimated from the
    percentage and the capture's sample total.
    """
    base_counts = base_counts or {}
    var_counts = var_counts or {}
    exact = bool(base_counts) and bool(var_counts)
    rows = []
    for symbol in set(base) | set(var):
        a = base.get(symbol, 0.0)
        b = var.get(symbol, 0.0)
        d_samples = None
        if exact:
            d_samples = float(var_counts.get(symbol, 0) -
                              base_counts.get(symbol, 0))
        elif base_samples is not None and var_samples is not None:
            d_samples = (b - a) / 100.0 * (base_samples + var_samples) / 2.0
        rows.append((symbol, a, b, b - a, d_samples))
    rows.sort(key=lambda r: (-abs(r[4]) if r[4] is not None else -abs(r[3]),
                             r[0]))
    return rows


def describe(tag: str, path: str, meta: dict[str, str], stats: dict) -> str:
    samples = meta.get("Samples", "?")
    event = meta.get("Event count", "?")
    cmd = meta.get("Cmdline", "?")
    parsed = stats["parsed_percent"]
    unlisted = 100.0 - parsed
    clamp = f" clamped={stats['clamped_rows']}" if stats["clamped_rows"] else ""
    note = ""
    if stats["unknown_rows"]:
        note = (f"  [warn] {stats['unknown_rows']} row(s) of an unknown shape "
                f"were skipped")
    return (f"{tag}: {path}\n"
            f"    samples={samples} event_count={event} "
            f"rows={stats['rows']} listed={parsed:.2f}% "
            f"unlisted={unlisted:.2f}%{clamp}{note}\n"
            f"    cmdline: {cmd}")


IDENTITY_KEYS = ("lib_sha256", "apk_sha256", "variant", "package", "codegen",
                 "seconds", "device_model", "device_api", "perf_harden",
                 "git_head", "logcat")


def load_capture(report: Path) -> dict[str, str] | None:
    """The capture identity next to a report, when the capture dir has one."""
    path = report.parent / "capture.txt"
    if not path.is_file():
        return None
    cap: dict[str, str] = {}
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    for line in text.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            cap[key.strip()] = value.strip()
    return cap


def identity_lines(cap_a: dict[str, str] | None,
                   cap_b: dict[str, str] | None) -> list[str]:
    """PM-19 artifact identity: different lib_sha256 captures are not an A/B."""
    if not cap_a and not cap_b:
        return []
    lines = []
    if not cap_a or not cap_b:
        lines.append("    capture.txt: only one side has one; artifact "
                     "identity is unverified")
        cap_a = cap_a or {}
        cap_b = cap_b or {}
        for key in IDENTITY_KEYS:
            value = cap_a.get(key) or cap_b.get(key)
            if value:
                lines.append(f"    {key}: {value}")
        return lines
    for key in IDENTITY_KEYS:
        a, b = cap_a.get(key), cap_b.get(key)
        if not a and not b:
            continue
        mark = "" if a == b else "   <-- differs"
        lines.append(f"    {key}: A={a or '?'} B={b or '?'}{mark}")
    if (cap_a.get("lib_sha256") and cap_b.get("lib_sha256")
            and cap_a["lib_sha256"] != cap_b["lib_sha256"]):
        lines.append("    [warn] different lib_sha256: PM-19 does not compare "
                     "captures from different artifacts, so this diff is not "
                     "an A/B result")
    if (cap_a.get("seconds") and cap_b.get("seconds")
            and cap_a["seconds"] != cap_b["seconds"]):
        lines.append("    [warn] the capture windows differ in length; "
                     "the percentages stay comparable, the sample totals "
                     "do not")
    # The axes that make a comparison meaningless rather than merely noisy.
    if (cap_a.get("variant") and cap_b.get("variant")
            and cap_a["variant"] != cap_b["variant"]):
        lines.append("    [warn] different variant: release code generation "
                     "and the debug build are not the same instruction mix, "
                     "so this delta is codegen, not the change under test")
    if (cap_a.get("device_model") and cap_b.get("device_model")
            and cap_a["device_model"] != cap_b["device_model"]):
        lines.append("    [warn] different device: symbol shares from two "
                     "SoCs/cores are not an A/B result")
    if (cap_a.get("perf_harden") and cap_b.get("perf_harden")
            and cap_a["perf_harden"] != cap_b["perf_harden"]):
        lines.append("    [warn] perf_harden differs between the captures: "
                     "the kernel may have sampled at a different rate or "
                     "refused events on one side")
    # PGO/LTO/optimization are part of the artifact, and `lib_sha256` differs
    # between an A and a B by construction, so it cannot catch a build-config
    # change.  "unknown" means no CMakeCache and is not a mismatch.
    a_code, b_code = cap_a.get("codegen", ""), cap_b.get("codegen", "")
    if a_code and b_code and a_code != "unknown" and b_code != "unknown" \
            and a_code != b_code:
        lines.append("    [warn] different codegen: the delta includes the "
                     "build configuration (PGO/LTO/optimization), not just "
                     "the change under test")
    return lines


def print_pair(pa: Path, pb: Path, top: int) -> int:
    meta_a, sym_a, stats_a = load(pa)
    meta_b, sym_b, stats_b = load(pb)
    print(describe("A (baseline)", str(pa), meta_a, stats_a))
    print(describe("B (variant)", str(pb), meta_b, stats_b))
    for line in identity_lines(load_capture(pa), load_capture(pb)):
        print(line)
    if abs(stats_a["parsed_percent"] - stats_b["parsed_percent"]) > 1.0:
        print("    [warn] the unlisted (unsymbolized) share differs by "
              f"{stats_b['parsed_percent'] - stats_a['parsed_percent']:+.2f} "
              "points; every percentage uses a different denominator")
    for stats in (stats_a, stats_b):
        if stats["multi_dso"]:
            print(f"    note: {len(stats['multi_dso'])} symbol(s) merged from "
                  f"several DSOs, e.g. {stats['multi_dso'][0]}")

    rows = delta_table(sym_a, sym_b, samples_of(meta_a), samples_of(meta_b),
                       stats_a["counts"], stats_b["counts"])
    print()
    print(f"{'delta':>10}  {'A %':>7}  {'B %':>7}  {'d samples':>10}  symbol")
    shown = 0
    for symbol, a, b, d, d_samples in rows:
        if shown >= top:
            break
        if a == 0.0 or b == 0.0:
            continue  # reported in the appeared/disappeared sections
        ds = f"{d_samples:+.1f}" if d_samples is not None else "-"
        print(f"{d:+10.2f}  {a:7.2f}  {b:7.2f}  {ds:>10}  {symbol}")
        shown += 1

    only_b = sorted(((s, sym_b[s]) for s in set(sym_b) - set(sym_a)),
                    key=lambda r: -r[1])
    only_a = sorted(((s, sym_a[s]) for s in set(sym_a) - set(sym_b)),
                    key=lambda r: -r[1])
    if only_b:
        print(f"\nnew in B ({len(only_b)}): "
              + ", ".join(f"{s} {p:.2f}%" for s, p in only_b[:10]))
    if only_a:
        print(f"gone from B ({len(only_a)}): "
              + ", ".join(f"{s} {p:.2f}%" for s, p in only_a[:10]))
    return 0


def median_symbols(reports) -> dict[str, float]:
    per_symbol: dict[str, list[float]] = {}
    for _, symbols, _ in reports:
        for symbol, pct in symbols.items():
            per_symbol.setdefault(symbol, []).append(pct)
    # A symbol missing from one capture of the group is a real 0 there.
    n = len(reports)
    return {s: statistics.median(v + [0.0] * (n - len(v)))
            for s, v in per_symbol.items()}


MIN_RUNS_FOR_NOISE = 3


def symbol_range(reports) -> dict[str, tuple[float, float]]:
    """min/max of each symbol inside one group; a missing capture counts as 0."""
    symbols = {s for _, syms, _ in reports for s in syms}
    per_symbol = {s: [] for s in symbols}
    for _, syms, _ in reports:
        for symbol in symbols:
            per_symbol[symbol].append(syms.get(symbol, 0.0))
    return {s: (min(v), max(v)) for s, v in per_symbol.items()}


def print_series(baseline, variant, top: int, threshold: float) -> int:
    libs: dict[str, set[str]] = {"A": set(), "B": set()}
    # Run-to-run identity: the same axes that make a single pair meaningless
    # make a median meaningless too, so they are collected per group.
    axes = ("variant", "package", "codegen", "device_model", "device_api",
            "perf_harden", "seconds")
    seen: dict[str, dict[str, set[str]]] = {"A": {}, "B": {}}
    for tag, reports in (("A (baseline)", baseline), ("B (variant)", variant)):
        print(f"{tag}: {len(reports)} capture(s)")
        for meta, _, stats in reports:
            cap = load_capture(Path(stats["path"])) or {}
            lib = cap.get("lib_sha256", "")
            if lib:
                libs[tag[0]].add(lib)
            for axis in axes:
                if cap.get(axis):
                    seen[tag[0]].setdefault(axis, set()).add(cap[axis])
            print(f"    {stats['path']}: samples={meta.get('Samples', '?')} "
                  f"listed={stats['parsed_percent']:.2f}%"
                  f" lib={(lib[:12] or 'no capture.txt')}"
                  + (f" unknown_rows={stats['unknown_rows']}"
                     if stats["unknown_rows"] else ""))
    for tag in ("A", "B"):
        if len(libs[tag]) > 1:
            print(f"    [warn] group {tag} mixes {len(libs[tag])} artifacts "
                  "(lib_sha256); PM-19 needs one artifact per group")
        for axis in axes:
            vals = seen[tag].get(axis, set())
            if len(vals) > 1:
                print(f"    [warn] group {tag} mixes {axis} values "
                      f"{sorted(vals)}; PM-19 needs one state per group")
    for axis in axes:
        a, b = seen["A"].get(axis, set()), seen["B"].get(axis, set())
        if a and b and a != b:
            print(f"    [warn] {axis} differs between the groups "
                  f"(A={sorted(a)} B={sorted(b)}): the medians below are not "
                  "an A/B result")
    if libs["A"] and libs["B"] and libs["A"] == libs["B"]:
        print("    note: both groups ran the same lib_sha256; this is a "
              "repeatability run, not an A/B")

    med_a = median_symbols(baseline)
    med_b = median_symbols(variant)
    samples_a = samples_of(baseline[0][0])
    samples_b = samples_of(variant[0][0])
    rows = delta_table(med_a, med_b, samples_a, samples_b)

    # A median delta is only interesting next to the run-to-run spread of the
    # same symbol: a 3% median move between groups that each vary by 3% is
    # sampling, not a gain.  With fewer than MIN_RUNS_FOR_NOISE captures per
    # group the spread is not an estimate, so it is not printed as one.
    have_noise = min(len(baseline), len(variant)) >= MIN_RUNS_FOR_NOISE
    rng_a = symbol_range(baseline) if have_noise else {}
    rng_b = symbol_range(variant) if have_noise else {}

    def spread(rng: dict[str, tuple[float, float]], symbol: str) -> float:
        lo, hi = rng.get(symbol, (0.0, 0.0))
        return hi - lo

    def noise(symbol: str) -> float:
        return max(spread(rng_a, symbol), spread(rng_b, symbol))

    print()
    print(f"medians from {len(baseline)}x A / {len(variant)}x B; acceptance "
          f"threshold {threshold:+.1f}% (report-only)")
    if have_noise:
        print("spread = max-min inside a group; '*' = |delta| > spread "
              "(outside run-to-run noise), '~' = delta inside the spread")
        print(f"{'delta':>10}  {'A med %':>8}  {'B med %':>8}  "
              f"{'A spread':>8}  {'B spread':>8}  m  symbol")
    else:
        print(f"spread needs >= {MIN_RUNS_FOR_NOISE} captures per group "
              "(docs/research/CP0_PROFILE_PERF_2026-12-13.md §11.6 asks for "
              ">= 5): with this many runs only medians are shown, and no "
              "delta may be called larger than noise")
        print(f"{'delta':>10}  {'A med %':>8}  {'B med %':>8}  symbol")
    shown = 0
    for symbol, a, b, d, _ in rows:
        if shown >= top:
            break
        if a == 0.0 or b == 0.0:
            continue
        if have_noise:
            mark = "*" if abs(d) > noise(symbol) else "~"
            print(f"{d:+10.2f}  {a:8.2f}  {b:8.2f}  "
                  f"{spread(rng_a, symbol):8.2f}  {spread(rng_b, symbol):8.2f}  "
                  f"{mark}  {symbol}")
        else:
            print(f"{d:+10.2f}  {a:8.2f}  {b:8.2f}  {symbol}")
        shown += 1

    # The rule needs a human: this only reports which symbols crossed it.
    crossed = [(s, a, b, d) for s, a, b, d, _ in rows
               if a > 0.0 and b > 0.0 and d <= -threshold]
    if crossed and have_noise:
        above = [c for c in crossed if abs(c[3]) > noise(c[0])]
        inside = [c for c in crossed if abs(c[3]) <= noise(c[0])]
        if above:
            print(f"\nreached -{threshold:.1f}% and larger than spread: "
                  + ", ".join(f"{s} {d:+.2f}% (spread {noise(s):.2f})"
                              for s, _, _, d in above[:10]))
        if inside:
            print(f"reached -{threshold:.1f}% but inside run-to-run spread "
                  "(not evidence): "
                  + ", ".join(f"{s} {d:+.2f}% (spread {noise(s):.2f})"
                              for s, _, _, d in inside[:10]))
        if not above and not inside:
            print(f"\nno symbol reached -{threshold:.1f}% on medians")
    elif crossed:
        print(f"\nreached -{threshold:.1f}% on medians, spread unavailable: "
              + ", ".join(f"{s} {d:+.2f}%" for s, _, _, d in crossed[:10]))
    else:
        print(f"\nno symbol reached -{threshold:.1f}% on medians")
    return 0


def parse_json(path: Path) -> int:
    """Write the pair diff as JSON so a later run can be compared mechanically."""
    raise SystemExit("--json requires exactly two positional files")


def self_test() -> int:
    failures = 0

    def check(name: str, ok: bool, detail: str = "") -> None:
        nonlocal failures
        if ok:
            print(f"  ok   {name}")
        else:
            failures += 1
            print(f"  FAIL {name} {detail}")

    sample = (
        "Cmdline: simpleperf record\nArch: arm64\nEvent: task-clock:u\n"
        "Samples: 1000\nEvent count: 1000000000\n\n"
        "Overhead  Shared Object  Symbol\n"
        "10.00%    /x/libwc3gameactivity.so  L_6F125AA0\n"
        " 2.50%    /x/libwc3gameactivity.so  dispatch\n"
        "<0.01%    /x/libc.so  memcpy\n"
        " 0.50%    /x/libdxvk.so  dxvk::tryInverse(dxvk::Matrix4 const&)\n"
        "Total\n"
    )
    meta, symbols, stats = parse_report(sample)
    check("header samples", meta.get("Samples") == "1000", str(meta))
    check("rows parsed", stats["rows"] == 4, str(stats))
    check("value parsed", abs(symbols["L_6F125AA0"] - 10.0) < 1e-9)
    check("clamped row", abs(symbols["memcpy"] - 0.005) < 1e-9,
          str(symbols.get("memcpy")))
    check("c++ symbol kept whole",
          "dxvk::tryInverse(dxvk::Matrix4 const&)" in symbols)
    check("column header counted", stats["headers"] == 1, str(stats))
    check("total line is an unknown row", stats["unknown_rows"] == 1,
          str(stats))

    # Report versions that separate the DSO and the symbol with one space, and
    # symbols that contain a single space, must parse the same way.
    legacy = ("Samples: 10\n"
              "0.94% /apex/x/linker64 [linker]tlsdesc_resolver_dynamic\n"
              "1.00% @plt\n"
              "2.00% /x/lib.so  operator new(unsigned long)\n")
    _, legacy_symbols, legacy_stats = parse_report(legacy)
    check("single-space dso/symbol",
          "[linker]tlsdesc_resolver_dynamic" in legacy_symbols,
          str(legacy_symbols))
    check("bare symbol row", "@plt" in legacy_symbols, str(legacy_symbols))
    check("symbol with space",
          "operator new(unsigned long)" in legacy_symbols, str(legacy_symbols))
    check("legacy rows all parsed", legacy_stats["unknown_rows"] == 0,
          str(legacy_stats))

    # A report that prints the sample count column: the delta must use it, not
    # the percentage estimate (both sides are 10.00% here, so an estimate
    # would print 0 while the real move is -20 samples).
    _, counted_a, stats_ca = parse_report(
        "Samples: 1440\n10.00%   144  /x/lib.so  fn_a\n")
    _, counted_b, stats_cb = parse_report(
        "Samples: 1240\n10.00%   124  /x/lib.so  fn_a\n")
    check("count column parsed", stats_ca["counts"].get("fn_a") == 144,
          str(stats_ca["counts"]))
    rows = delta_table(counted_a, counted_b, 1440.0, 1240.0,
                       stats_ca["counts"], stats_cb["counts"])
    check("exact sample delta", rows[0][4] == -20.0, str(rows[0]))

    # Same report twice: every delta must be exactly zero.
    rows = delta_table(symbols, symbols, 1000.0, 1000.0)
    check("self-compare zero", all(r[3] == 0.0 for r in rows))

    # Known shift: 10.00 -> 8.00 is -2.00 points, -20 samples of 1000.
    shifted_text = sample.replace("10.00%", " 8.00%")
    _, symbols_b, _ = parse_report(shifted_text)
    rows = delta_table(symbols, symbols_b, 1000.0, 1000.0)
    row = next(r for r in rows if r[0] == "L_6F125AA0")
    check("known delta", abs(row[3] + 2.0) < 1e-9, str(row))
    check("sample delta", abs((row[4] or 0.0) + 20.0) < 1e-9, str(row))

    # Missing symbol in B is a real zero, not a parse error.
    _, smaller, _ = parse_report(
        sample.replace(" 2.50%    /x/libwc3gameactivity.so  dispatch\n", ""))
    rows = delta_table(symbols, smaller, None, None)
    row = next(r for r in rows if r[0] == "dispatch")
    check("missing symbol", row[2] == 0.0 and abs(row[3] + 2.5) < 1e-9,
          str(row))

    # Series mode: median of [10, 12, 11] is 11; [8, 9, 7] is 8.
    def report(pcts: list[float], name: str = "fn"):
        lines = ["Samples: 100", "", "Overhead  Shared Object  Symbol"]
        lines += [f"{p:.2f}%    /x/lib.so  {name}" for p in pcts]
        return parse_report("\n".join(lines))

    base = [report([10.0]), report([12.0]), report([11.0])]
    var = [report([8.0]), report([9.0]), report([7.0])]
    med_a = median_symbols(base)
    med_b = median_symbols(var)
    check("median baseline", abs(med_a["fn"] - 11.0) < 1e-9, str(med_a))
    check("median variant", abs(med_b["fn"] - 8.0) < 1e-9, str(med_b))

    # A symbol absent from a capture of the group counts as 0 there.
    base2 = [report([10.0]), report([2.0], name="other")]
    check("absent capture is zero",
          abs(median_symbols(base2).get("fn", 0.0) - 5.0) < 1e-9,
          str(median_symbols(base2)))

    # Run-to-run spread: min/max inside a group, zeros for missing captures.
    rng = symbol_range(base)
    check("range baseline", rng["fn"] == (10.0, 12.0), str(rng.get("fn")))
    rng2 = symbol_range(base2)
    check("range counts a missing capture as 0",
          rng2["fn"] == (0.0, 10.0), str(rng2.get("fn")))

    # The spread decides whether a median move is evidence.  Both series move
    # by the same -3.0 points; only the first is larger than the noise.
    def run_series(vals_a: list[float], vals_b: list[float]) -> str:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)

            def side(tag: str, values: list[float]):
                out = []
                for i, value in enumerate(values):
                    p = root / f"{tag}{i}.txt"
                    p.write_text(
                        "Samples: 100\n\nOverhead  Shared Object  Symbol\n"
                        f"{value:.2f}%    /x/lib.so  fn\n")
                    out.append(load(p))
                return out

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                print_series(side("a", vals_a), side("b", vals_b), 10, 3.0)
            return buf.getvalue()

    tight = run_series([10.0, 10.0, 10.0], [7.0, 7.0, 7.0])
    check("delta above spread is called evidence",
          "larger than spread" in tight and "inside run-to-run spread" not in tight,
          tight)
    noisy = run_series([10.0, 15.0, 5.0], [7.0, 12.0, 2.0])
    check("delta inside spread is not evidence",
          "inside run-to-run spread" in noisy and "larger than spread" not in noisy,
          noisy)
    short = run_series([10.0, 10.0], [6.0, 6.0])
    check("spread withheld under three runs",
          "spread unavailable" in short and "2x A / 2x B" in short, short)

    # A median is only an A/B if both groups share the same state, and each
    # group is internally consistent: the series must say so.
    def run_series_caps(caps_a: list[dict], caps_b: list[dict]) -> str:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)

            def side(tag: str, caps: list[dict]):
                out = []
                for i, fields in enumerate(caps):
                    d = root / f"{tag}{i}"
                    d.mkdir()
                    p = d / "full-self.txt"
                    p.write_text(
                        "Samples: 100\n\nOverhead  Shared Object  Symbol\n"
                        "10.00%    /x/lib.so  fn\n")
                    (d / "capture.txt").write_text(
                        "".join(f"{k}={v}\n" for k, v in fields.items()),
                        encoding="utf-8")
                    out.append(load(p))
                return out

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                print_series(side("a", caps_a), side("b", caps_b), 10, 3.0)
            return buf.getvalue()

    phone = {"lib_sha256": "aaa", "variant": "debug", "seconds": "30",
             "device_model": "23049PCD8G", "perf_harden": "0"}
    other = dict(phone, device_model="Pixel 7")
    cross = run_series_caps([phone, phone, phone], [other, other, other])
    check("series device mismatch warned",
          "device_model differs between the groups" in cross, cross[:400])
    mixed_group = run_series_caps([phone, other, phone], [phone, phone, phone])
    check("series group mixing warned",
          "group A mixes device_model values" in mixed_group, mixed_group[:400])
    same = run_series_caps([phone, phone, phone], [phone, phone, phone])
    check("series same state stays quiet",
          "[warn]" not in same and "repeatability run" in same, same[:400])
    pgo = dict(phone, codegen="opt=O3,lto=THIN,pgo=use,debug=OFF,perf=ON")
    plain = dict(phone, codegen="opt=O3,lto=THIN,pgo=off,debug=OFF,perf=ON")
    cfg = run_series_caps([pgo, pgo, pgo], [plain, plain, plain])
    check("series codegen mismatch warned",
          "codegen differs between the groups" in cfg, cfg[:400])
    mixed_cfg = run_series_caps([pgo, plain, pgo], [pgo, pgo, pgo])
    check("series codegen mixing warned",
          "group A mixes codegen values" in mixed_cfg, mixed_cfg[:400])

    # Artifact identity: PM-19 forbids comparing different lib_sha256.
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        for name, lib, secs in (("a", "aaa", "30"), ("b", "bbb", "30"),
                                ("c", "aaa", "10")):
            d = root / name
            d.mkdir()
            (d / "capture.txt").write_text(
                f"lib_sha256={lib}\nseconds={secs}\n", encoding="utf-8")
        report = "full-self.txt"
        same = identity_lines(load_capture(root / "a" / report),
                              load_capture(root / "a" / report))
        check("same artifact is quiet",
              not any("[warn]" in line for line in same), str(same))
        diff = identity_lines(load_capture(root / "a" / report),
                              load_capture(root / "b" / report))
        check("different lib warned",
              any("different lib_sha256" in line for line in diff), str(diff))
        half = identity_lines(load_capture(root / "a" / report), None)
        check("missing capture noted",
              any("unverified" in line for line in half), str(half))
        window = identity_lines(load_capture(root / "a" / report),
                                load_capture(root / "c" / report))
        check("window length warned",
              any("windows differ" in line for line in window), str(window))
        # logcat on for one side only adds counter printing to that side, so it
        # has to be visible in the identity block.
        (root / "d").mkdir()
        (root / "d" / "capture.txt").write_text(
            "lib_sha256=aaa\nseconds=30\nlogcat=on\n", encoding="utf-8")
        (root / "e").mkdir()
        (root / "e" / "capture.txt").write_text(
            "lib_sha256=aaa\nseconds=30\nlogcat=off\n", encoding="utf-8")
        log = identity_lines(load_capture(root / "d" / report),
                             load_capture(root / "e" / report))
        check("logcat condition shown",
              any("logcat: A=on B=off" in line for line in log), str(log))
        check("no capture at all is silent",
              identity_lines(None, None) == [])

        # Axes that invalidate the comparison, not just add noise.
        def cap(name: str, **fields: str) -> "Path":
            d = root / name
            d.mkdir()
            d.joinpath("capture.txt").write_text(
                "lib_sha256=aaa\nseconds=30\n"
                + "".join(f"{k}={v}\n" for k, v in fields.items()),
                encoding="utf-8")
            return d / report

        phone1 = cap("phone1", variant="debug", device_model="23049PCD8G",
                     device_api="37", perf_harden="0", package="wc3.recomp.debug")
        phone1b = cap("phone1b", variant="debug", device_model="23049PCD8G",
                      device_api="37", perf_harden="0",
                      package="wc3.recomp.debug")
        quiet = identity_lines(load_capture(phone1), load_capture(phone1b))
        check("same device and variant is quiet",
              not any("[warn]" in line for line in quiet), str(quiet))
        other_phone = cap("phone2", variant="debug", device_model="Pixel 7",
                          device_api="34", perf_harden="0",
                          package="wc3.recomp.debug")
        cross = identity_lines(load_capture(phone1), load_capture(other_phone))
        check("different device warned",
              any("different device" in line for line in cross), str(cross))
        perf_side = cap("perfside", variant="perf",
                        device_model="23049PCD8G", device_api="37",
                        perf_harden="0", package="wc3.recomp")
        mixed = identity_lines(load_capture(phone1), load_capture(perf_side))
        check("different variant warned",
              any("different variant" in line for line in mixed), str(mixed))
        harden = cap("harden", variant="debug", device_model="23049PCD8G",
                     device_api="37", perf_harden="1",
                     package="wc3.recomp.debug")
        hard = identity_lines(load_capture(phone1), load_capture(harden))
        check("perf_harden difference warned",
              any("perf_harden differs" in line for line in hard), str(hard))

        # Build configuration: a library hash always differs across an A/B, so
        # only capture.txt can say that PGO/LTO/optimization moved too.
        pgo_side = cap("pgo", variant="perf", device_model="23049PCD8G",
                       device_api="37", perf_harden="0",
                       package="wc3.recomp",
                       codegen="opt=O3,lto=THIN,pgo=use,debug=OFF,perf=ON")
        no_pgo = cap("nopgo", variant="perf", device_model="23049PCD8G",
                     device_api="37", perf_harden="0",
                     package="wc3.recomp",
                     codegen="opt=O3,lto=THIN,pgo=off,debug=OFF,perf=ON")
        cfg = identity_lines(load_capture(pgo_side), load_capture(no_pgo))
        check("different codegen warned",
              any("different codegen" in line for line in cfg), str(cfg))
        shared = identity_lines(load_capture(pgo_side), load_capture(pgo_side))
        check("same codegen is quiet",
              not any("[warn]" in line for line in shared), str(shared))
        unknown_cfg = cap("unknown", variant="perf",
                          device_model="23049PCD8G", device_api="37",
                          perf_harden="0", package="wc3.recomp",
                          codegen="unknown")
        quiet_cfg = identity_lines(load_capture(unknown_cfg),
                                   load_capture(pgo_side))
        check("unknown codegen is not a mismatch",
              not any("different codegen" in line for line in quiet_cfg),
              str(quiet_cfg))

    # An empty report is a hard error, not a 100% delta.
    try:
        parse_report("Samples: 10\n")
    except ReportError:
        print("  ok   empty report rejected")
    else:
        failures += 1
        print("  FAIL empty report accepted")

    print("compare_simpleperf self-test: "
          + ("OK" if failures == 0 else f"{failures} failure(s)"))
    return 0 if failures == 0 else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reports", nargs="*", type=Path,
                        help="baseline and variant flat reports")
    parser.add_argument("--baseline", nargs="+", type=Path, default=[])
    parser.add_argument("--variant", nargs="+", type=Path, default=[])
    parser.add_argument("--top", type=int, default=30)
    parser.add_argument("--threshold", type=float, default=3.0,
                        help="PM-19 median threshold, report-only")
    parser.add_argument("--json", type=Path)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    try:
        if args.baseline or args.variant:
            if args.reports:
                parser.error("use either positional files or --baseline/--variant")
            if not args.baseline or not args.variant:
                parser.error("--series needs both --baseline and --variant")
            base = [load(p) for p in args.baseline]
            var = [load(p) for p in args.variant]
            return print_series(base, var, args.top, args.threshold)
        if len(args.reports) != 2:
            parser.error("give exactly two reports, or --baseline/--variant")
        if args.json:
            raise ReportError("--json needs the series form; not implemented "
                              "for a single pair")
        return print_pair(args.reports[0], args.reports[1], args.top)
    except ReportError as exc:
        print(f"compare_simpleperf: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

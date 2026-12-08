#!/usr/bin/env python3
"""Refresh state/flags maps against the current generated corpus.

This is analysis-only: it never builds, relifts or edits generated C.  It is
meant to be run after an explicit build/relift has finished and the
`game_closed_*.c` files exist again, because the maps are only meaningful for
one exact corpus.

Usage:
    python tools/analysis/refresh_effects.py --version v12
    python tools/analysis/refresh_effects.py --version v12 --baseline v11
    python tools/analysis/refresh_effects.py --version v12 \
        --corpus build/android_app/debug/cmake/patch-overlay/.work/game
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GAME = ROOT / "build/android_app/debug/cmake/patch-overlay/game"
TOOLS = ROOT / "tools/analysis"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def corpus_identity(corpus: Path) -> dict:
    paths = sorted(corpus.glob("game_closed_*.c"))
    if not paths:
        raise SystemExit(
            f"no generated corpus at {corpus}; build/relift is not finished"
        )
    h = hashlib.sha256()
    total = 0
    files = []
    for path in paths:
        data = path.read_bytes()
        rel = path.relative_to(corpus).as_posix()
        digest = hashlib.sha256(data).hexdigest()
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(digest.encode("ascii"))
        h.update(b"\n")
        total += len(data)
        files.append({"file": rel, "bytes": len(data), "sha256": digest})
    return {
        "corpus_sha256": h.hexdigest(),
        "files": len(files),
        "bytes": total,
        "file_hashes": files,
    }


def run(args: list[str]) -> None:
    print("+", " ".join(args), flush=True)
    subprocess.run(args, cwd=ROOT, check=True)


def load_map(path: Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def compare_entry(baseline: Path, current: Path) -> dict:
    a = load_map(baseline)["entry_reads"]
    b = load_map(current)["entry_reads"]
    changed = [(k, a[k], b[k]) for k in a if a.get(k) != b[k]]
    lost_zero = [k for k, x, y in changed if x == 0 and y != 0]
    new_zero = [k for k, x, y in changed if x != 0 and y == 0]
    return {
        "baseline": str(baseline),
        "changed": len(changed),
        "lost_zero": len(lost_zero),
        "new_zero": len(new_zero),
        "lost_zero_sample": lost_zero[:20],
        "new_zero_sample": new_zero[:20],
    }


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True,
                    help="map version suffix, e.g. v12")
    ap.add_argument("--baseline",
                    help="previous version, e.g. v11; compares entry_reads")
    ap.add_argument("--corpus", default=str(GAME),
                    help="directory with game_closed_*.c (default: live corpus)")
    ap.add_argument("--entry-overrides",
                    help="C scanner TSV: proven first cmp/test -> entry_reads=0")
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args(argv)
    if not re.fullmatch(r"v[0-9]+", args.version):
        ap.error("--version must look like v12")

    corpus = Path(args.corpus)
    if not corpus.is_absolute():
        corpus = ROOT / corpus
    files = sorted(corpus.glob("game_closed_*.c"))
    if not files:
        ap.error(f"no game_closed_*.c in {corpus}")
    file_args = [str(p) for p in files]

    identity = corpus_identity(corpus)
    print("corpus:", identity["files"], "files,",
          identity["bytes"], "bytes, sha256", identity["corpus_sha256"])

    map_path = ROOT / f"build/tmp_call_exit_flags_all_{args.version}_exact.json"
    census_unversioned = ROOT / "build/tmp_state_boundary_flags_all_exit_entry.json"
    census_path = ROOT / (
        f"build/tmp_state_boundary_flags_all_{args.version}_exit_entry.json"
    )
    hot_path = ROOT / (
        f"build/tmp_state_boundary_hot_rank_{args.version}_helpers.json"
    )
    manifest_path = ROOT / f"build/tmp_call_effects_{args.version}_manifest.json"

    call_files: list[str] = []
    for p in files:
        call_files.extend(["--file", str(p)])
    override_args: list[str] = []
    if args.entry_overrides:
        override_args = ["--entry-overrides", str(Path(args.entry_overrides))]
    run([sys.executable, str(TOOLS / "call_exit_flags.py"),
         *call_files, *override_args,
         "--report", str(map_path), "--top", "0"])
    run([sys.executable, str(ROOT / "build/state_boundary_census.py"),
         "--corpus", str(corpus), "--call-effects", str(map_path)])
    census_unversioned.replace(census_path)
    run([sys.executable, str(TOOLS / "state_boundary_hot_rank.py"),
         *call_files, "--call-effects", str(map_path), "--report", str(hot_path),
         "--top", str(args.top)])

    manifest = {
        "tool": "refresh_effects",
        "mode": "analysis-only",
        "version": args.version,
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "corpus_dir": str(corpus),
        "entry_overrides": args.entry_overrides,
        "corpus": identity,
        "tool_sha256": {
            "call_exit_flags.py": sha256_file(TOOLS / "call_exit_flags.py"),
            "state_boundary_flags.py": sha256_file(
                TOOLS / "state_boundary_flags.py"
            ),
            "refresh_effects.py": sha256_file(Path(__file__)),
        },
        "maps": {
            "call_effects": str(map_path),
            "census": str(census_path),
            "hot_rank": str(hot_path),
        },
    }
    if args.baseline:
        baseline = ROOT / (
            f"build/tmp_call_exit_flags_all_{args.baseline}_exact.json"
        )
        if baseline.exists():
            manifest["entry_reads_diff"] = compare_entry(baseline, map_path)
        else:
            manifest["entry_reads_diff"] = {"error": f"missing {baseline}"}
    manifest_path.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    print("manifest:", manifest_path)
    if "entry_reads_diff" in manifest:
        print("entry diff:", manifest["entry_reads_diff"])
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

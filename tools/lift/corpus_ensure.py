#!/usr/bin/env python3
"""Reuse a current relifted corpus, or rebuild it without leaving stale copies.

The sealed corpus identity (`corpus_sha256`, `lift_rev`) covers the pinned PE
inputs, the guest layout and the declared lift revision.  It does not cover the
lifter sources, so this helper also keeps a local stamp over the generator
inputs.  A build can then reuse `build/corpus-full` until either identity
changes, and a stale corpus is removed before a clean relift.

Usage:
  tools/lift/corpus_ensure.py [--check | --ensure | --relift | --no-relift]
      [--adopt] [--root DIR] [--corpus DIR]
      [--keep-work] [--keep-old]

Modes:
  --check      report the state; exit 1 when stale, never modify anything
  --ensure     reuse when current, otherwise delete and relift (default)
  --relift     always delete and relift
  --no-relift  fail when stale instead of relifting
  --adopt      add the lifter stamp to an already current corpus, then exit

Exit codes: 0 current/rebuilt, 1 stale or failure, 2 unavailable input/tool.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path


DEFAULT_CORPUS = Path("build") / "corpus-full"
STAMP_NAME = ".corpus_stamp.json"


def eprint(*args: object) -> None:
    print(*args, file=sys.stderr, flush=True)


def fail(message: str, code: int = 1) -> "NoReturn":
    eprint(f"corpus_ensure: {message}")
    raise SystemExit(code)


def read_json(path: Path) -> dict | None:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def rel(root: Path, path: Path) -> str:
    try:
        return path.resolve().relative_to(root.resolve()).as_posix()
    except ValueError:
        return path.as_posix()


def generator_files(root: Path) -> list[Path]:
    """Files that can change the generated corpus outside its sealed hash."""
    files: list[Path] = []
    # Two local tools are DXVK-only build helpers: they consume the corpus
    # archives, never produce them.  Hashing them would relift the whole
    # corpus (tens of minutes and gigabytes) on every DXVK codegen change.
    dxvk_only = {
        root / "tools" / "lift" / "csrc_local" / "dxvk_android_probe.c",
        root / "tools" / "lift" / "csrc_local" / "dxvk_isolate_archive_elf.c",
    }
    for name in ("csrc", "csrc_local", "patches", "posix_shim"):
        base = root / "tools" / "lift" / name
        if base.is_dir():
            files.extend(p for p in base.rglob("*")
                         if p.is_file() and p not in dxvk_only)
    for name in (
        "build_tools.sh",
        "build_tools.ps1",
        "gen_state_hooks.py",
        "patch_pipeline.py",
        "state_hooks.py",
        "upstream_splits.json",
    ):
        path = root / "tools" / "lift" / name
        if path.is_file():
            files.append(path)
    for name in (
        "runtime/guest/guest_layout.h",
        "config/corpus.1.27b.json",
        "config/layout.1.27b.json",
    ):
        path = root / name
        if path.is_file():
            files.append(path)
    return files


def lifter_sha256(root: Path) -> str:
    """Content hash of the lifter sources and generator configs."""
    entries: list[tuple[str, Path]] = []
    seen: set[str] = set()
    for path in generator_files(root):
        key = rel(root, path)
        if key in seen:
            continue
        seen.add(key)
        entries.append((key, path))
    if not entries:
        fail("no lifter inputs found; run from the repository root", 2)

    h = hashlib.sha256()
    for key, path in sorted(entries):
        try:
            digest = sha256_file(path)
        except OSError as exc:
            fail(f"cannot hash lifter input {key}: {exc}", 2)
        h.update(key.encode("utf-8"))
        h.update(b"\0")
        h.update(digest.encode("ascii"))
        h.update(b"\n")
    return h.hexdigest()


def tool(tools_dir: Path, name: str) -> Path | None:
    candidates = [tools_dir / name, tools_dir / f"{name}.exe"]
    for path in candidates:
        if path.is_file():
            return path
    return None


def expected_identity(root: Path) -> tuple[str, int]:
    layout = read_json(root / "config" / "layout.1.27b.json")
    if not layout:
        fail("cannot read config/layout.1.27b.json", 2)
    manifest = layout.get("corpus_manifest")
    if not isinstance(manifest, dict):
        fail("layout has no corpus_manifest", 2)
    digest = manifest.get("sha256")
    rev = manifest.get("lift_rev")
    if not isinstance(digest, str) or len(digest) != 64:
        fail("layout corpus_manifest.sha256 is not a sha256", 2)
    if not isinstance(rev, int):
        fail("layout corpus_manifest.lift_rev is not an integer", 2)
    return digest, rev


def ensure_hash_file(root: Path, expected: str, rev: int) -> Path:
    """Check the input identity file, recomputing it when it is missing."""
    path = root / "reports" / "generated" / "corpus.sha256"
    current = path.read_text(encoding="utf-8").strip() if path.is_file() else ""
    if current == expected:
        return path

    corpus_tool = tool(root / "build" / "lift-tools", "corpus")
    inputs = root / "build" / "corpus-inputs" / "inputs.txt"
    if not corpus_tool:
        fail("corpus tool is missing; run tools/lift/build_tools.sh", 2)
    if not inputs.is_file():
        fail("build/corpus-inputs/inputs.txt is missing; run corpusinput prepare", 2)

    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    cmd = [
        corpus_tool,
        "hash",
        "--inputs", inputs,
        "--root", root,
        "--generator", "wc3lift",
        "--lift-rev", str(rev),
        "--layout-file", root / "runtime" / "guest" / "guest_layout.h",
        "--out", tmp,
    ]
    eprint("[corpus] refreshing the input identity file")
    rc = subprocess.run([str(x) for x in cmd], cwd=root).returncode
    if rc != 0:
        tmp.unlink(missing_ok=True)
        fail("corpus hash failed", 2)
    got = tmp.read_text(encoding="utf-8").strip()
    if got != expected:
        tmp.unlink(missing_ok=True)
        fail(
            "sealed corpus identity does not match the current inputs/layout "
            f"(layout {expected}, computed {got}); reseal it with corpus.exe hash "
            "and corpusinput seal instead of relifting",
            2,
        )
    os.replace(tmp, path)
    return path


def state(root: Path, corpus: Path, expected: str, rev: int,
          require_stamp: bool = True) -> str | None:
    """Return the reason the corpus is stale, or None when it can be reused."""
    manifest = read_json(corpus / "corpus_manifest.json")
    if not manifest:
        return "corpus_manifest.json is missing or invalid"
    if str(manifest.get("corpus_sha256", "")) != expected:
        return "corpus_sha256 does not match the sealed identity"
    if int(manifest.get("lift_rev", -1)) != rev:
        return f"lift_rev {manifest.get('lift_rev')} does not match {rev}"
    if manifest.get("verdict") not in (None, "pass"):
        return f"corpus verdict is {manifest.get('verdict')}"
    if not (corpus / "wc3_all_list.h").is_file():
        return "wc3_all_list.h is missing"
    if not require_stamp:
        return None

    stamp = read_json(corpus / STAMP_NAME)
    if not stamp:
        return f"{STAMP_NAME} is missing"
    if stamp.get("corpus_sha256") != expected:
        return f"{STAMP_NAME} has a different corpus_sha256"
    if int(stamp.get("lift_rev", -1)) != rev:
        return f"{STAMP_NAME} has a different lift_rev"
    want = lifter_sha256(root)
    if str(stamp.get("lifter_sha256", "")) != want:
        return "lifter sources/tools changed"
    return None


def write_stamp(root: Path, corpus: Path, expected: str, rev: int) -> None:
    corpus.mkdir(parents=True, exist_ok=True)
    data = {
        "schema": 1,
        "corpus_sha256": expected,
        "lift_rev": rev,
        "lifter_sha256": lifter_sha256(root),
    }
    tmp = corpus / f"{STAMP_NAME}.tmp"
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n",
                   encoding="utf-8")
    os.replace(tmp, corpus / STAMP_NAME)


def remove_tree(root: Path, path: Path) -> None:
    if not path.exists() and not path.is_symlink():
        return
    eprint(f"[corpus] remove {rel(root, path)}")
    if path.is_symlink() or path.is_file():
        path.unlink()
    else:
        shutil.rmtree(path)


def clean_build_copies(root: Path) -> None:
    """Drop per-variant copies of the old generated C."""
    app = root / "build" / "android_app"
    if not app.is_dir():
        return
    for variant in app.iterdir():
        cmake = variant / "cmake"
        for name in ("patch-overlay", "save_list_display", "relifted"):
            remove_tree(root, cmake / name)
        for name in ("patch-index.tsv", "libwc3_corpus_relifted.a"):
            path = cmake / name
            if path.is_file():
                remove_tree(root, path)


def clean_stale_patch_work(root: Path, keep_work: bool) -> None:
    """Drop patch-pipeline scratch left by an interrupted build.

    A successful patch run retires its .work directory itself.  A failed run
    leaves several gigabytes of stage copies behind; the next build starts
    from the corpus again, so they are not needed.
    """
    if keep_work:
        return
    app = root / "build" / "android_app"
    if not app.is_dir():
        return
    for variant in app.iterdir():
        work = variant / "cmake" / "patch-overlay" / ".work"
        if work.exists():
            remove_tree(root, work)


def clean_old_corpora(root: Path, corpus: Path) -> None:
    """Remove only the generated corpus work/old-revision directories."""
    build = root / "build"
    if corpus.resolve() != (build / "corpus-full").resolve():
        return
    for pattern in ("corpus-full-work", "corpus-full-work.*",
                    "corpus-full-rev*"):
        for path in sorted(build.glob(pattern)):
            if path.resolve() != corpus.resolve():
                remove_tree(root, path)


def relift(root: Path, corpus: Path, work: Path, hash_path: Path,
           keep_work: bool, keep_old: bool) -> None:
    closure = tool(root / "build" / "lift-tools", "corpusclosure")
    if not closure:
        fail("corpusclosure is missing; run tools/lift/build_tools.sh", 2)

    remove_tree(root, corpus)
    remove_tree(root, work)
    clean_build_copies(root)

    report = root / "reports" / "generated" / "corpus_closure.json"
    cmd = [
        closure,
        "--input-list", root / "build" / "corpus-inputs" / "inputs.txt",
        "--out-root", corpus,
        "--work-root", work,
        "--corpus-hash", hash_path,
        "--layout-file", root / "runtime" / "guest" / "guest_layout.h",
        "--report", report,
        "--tools", root / "build" / "lift-tools",
    ]
    eprint("[corpus] relifting from the pinned inputs")
    rc = subprocess.run([str(x) for x in cmd], cwd=root).returncode
    if rc != 0:
        if not keep_work:
            remove_tree(root, work)
        fail("corpusclosure failed", rc)

    expected, rev = expected_identity(root)
    reason = state(root, corpus, expected, rev, require_stamp=False)
    if reason:
        fail(f"relifted corpus is still stale: {reason}")

    write_stamp(root, corpus, expected, rev)
    if not keep_work:
        remove_tree(root, work)
    if not keep_old:
        clean_old_corpora(root, corpus)
    eprint(f"[corpus] ready: {rel(root, corpus)}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_const", const="check",
                      dest="mode", help="report state only")
    mode.add_argument("--ensure", action="store_const", const="ensure",
                      dest="mode", help="reuse or relift (default)")
    mode.add_argument("--relift", action="store_const", const="relift",
                      dest="mode", help="always relift")
    mode.add_argument("--no-relift", action="store_const", const="no-relift",
                      dest="mode", help="fail instead of relifting")
    parser.set_defaults(mode="ensure")
    parser.add_argument("--adopt", action="store_true",
                        help="stamp an already current corpus and exit")
    parser.add_argument("--root", type=Path,
                        default=Path(__file__).resolve().parents[2])
    parser.add_argument("--corpus", type=Path, default=None)
    parser.add_argument("--keep-work", action="store_true",
                        help="keep corpus and patch-pipeline work directories")
    parser.add_argument("--keep-old", action="store_true",
                        help="keep old corpus work/revision directories")
    args = parser.parse_args()

    root = args.root.resolve()
    corpus = (args.corpus if args.corpus is not None
              else root / DEFAULT_CORPUS)
    if not corpus.is_absolute():
        corpus = root / corpus
    corpus = corpus.resolve()
    work = (root / "build" / "corpus-full-work" if corpus ==
            (root / DEFAULT_CORPUS).resolve() else
            corpus.with_name(corpus.name + "-work"))

    expected, rev = expected_identity(root)
    # --check must stay read-only; it reports the corpus state without
    # refreshing the input identity file or removing patch scratch.
    hash_path = (ensure_hash_file(root, expected, rev)
                 if args.mode in ("ensure", "relift")
                 else root / "reports" / "generated" / "corpus.sha256")
    if not args.adopt and args.mode != "check":
        clean_stale_patch_work(root, args.keep_work)
    reason = state(root, corpus, expected, rev)
    if reason is None and args.mode != "check" and not args.keep_work:
        # A successful relift retires its work tree.  If an interrupted or
        # manual run left one beside a current corpus, drop it before reuse.
        clean_old_corpora(root, corpus)

    if args.adopt:
        adopt_reason = state(root, corpus, expected, rev, require_stamp=False)
        if adopt_reason:
            fail(f"cannot adopt a stale corpus: {adopt_reason}")
        write_stamp(root, corpus, expected, rev)
        if not args.keep_work:
            clean_old_corpora(root, corpus)
        print(f"corpus_ensure: adopted {rel(root, corpus)}")
        return 0

    if args.mode == "check":
        if reason:
            print(f"corpus_ensure: stale: {reason}")
            return 1
        print(f"corpus_ensure: current: {rel(root, corpus)}")
        return 0

    if args.mode == "no-relift":
        if reason:
            fail(f"corpus is stale: {reason} (run with --relift to rebuild)")
        print(f"corpus_ensure: reuse {rel(root, corpus)}")
        return 0

    if args.mode == "ensure" and reason is None:
        print(f"corpus_ensure: reuse {rel(root, corpus)}")
        return 0

    if reason:
        print(f"corpus_ensure: stale: {reason}")
    else:
        print("[corpus] relift requested")
    relift(root, corpus, work, hash_path, args.keep_work, args.keep_old)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

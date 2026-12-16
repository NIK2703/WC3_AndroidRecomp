#!/usr/bin/env python3
"""Content-addressed cache for the BOLT post-link pass.

BOLT rewrites the linked ``libwc3gameactivity.so`` and, on this image, needs
~6-10 minutes per configuration.  Its output is a pure function of the image
fed into it (already patched by ``patch_eh_frame``), the aggregated profile
(``*.bolt-profile.pa``), the BOLT binary, the copied ``patch_relocs`` source and
the argument list; two runs on the same input were measured to produce a
byte-identical image (sha256 ``6da11fcc...`` twice, link product ``2e8f583d...``
twice).  Repeating that work for an input hash that is already in the cache
therefore cannot change the product, and every hit is verified by hashing the
stored file, never by size or timestamp.

The cache is not an escape hatch from the release rule "an APK is built from a
BOLT image": the product handed to packaging is that BOLT image, and the
``.bolt-output`` marker records the input/output pair that proves it.  A miss,
a corrupted entry or ``WC3_BOLT_CACHE=verify`` all fall back to running BOLT.

Layout under ``--dir``::

    index.json          {schema, entries: {key: {...}}}
    <key>.so            final image: BOLT output with patch_relocs applied
    <key>.link          exact BOLT input (post patch_eh_frame link product)

Only ``.so`` is needed to serve a hit; ``.link`` keeps the pair intact so a
later "skip the link as well" step can restore the recorded input.
"""
from __future__ import annotations

import argparse
import shutil
import hashlib
import json
import os
import sys
from pathlib import Path

SCHEMA = "bolt-cache-v1"
CHUNK = 1 << 20


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(CHUNK), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def index_path(cache: Path) -> Path:
    return cache / "index.json"


def load_index(cache: Path) -> dict:
    try:
        data = json.loads(index_path(cache).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"schema": SCHEMA, "entries": {}}
    if not isinstance(data, dict) or data.get("schema") != SCHEMA:
        return {"schema": SCHEMA, "entries": {}}
    if not isinstance(data.get("entries"), dict):
        data["entries"] = {}
    return data


def save_index(cache: Path, data: dict) -> None:
    cache.mkdir(parents=True, exist_ok=True)
    tmp = index_path(cache).with_suffix(".json.tmp")
    tmp.write_text(json.dumps(data, indent=1, sort_keys=True), encoding="utf-8")
    os.replace(tmp, index_path(cache))


def entry_bytes(entry: dict) -> int:
    return int(entry.get("bytes", 0)) + int(entry.get("link_bytes", 0))


def cmd_key(args: argparse.Namespace) -> int:
    fields = [
        ("input", args.input_sha),
        ("profile", args.profile_sha),
        ("tool", args.tool_id),
        ("relocs", args.relocs_id),
        ("args", args.args_id),
        ("mode", args.mode),
        ("variant", args.variant),
        ("name", args.name),
    ]
    # A canonical, path-free payload: absolute paths must not enter the key or
    # the same build in another check-out would miss.
    text = SCHEMA + "\n" + "\n".join(f"{k}={v}" for k, v in fields)
    print(sha256_text(text))
    return 0


def cmd_lookup(args: argparse.Namespace) -> int:
    cache = Path(args.dir)
    image = cache / f"{args.key}.so"
    data = load_index(cache)
    entry = data["entries"].get(args.key)
    if not entry or not image.is_file():
        return 1
    if args.input_sha and entry.get("input") != args.input_sha:
        return 1
    if sha256_file(image) != entry.get("output"):
        # Corrupted or truncated entry: drop it instead of serving bytes whose
        # provenance no longer holds.
        print(f"bolt_cache: dropping corrupt entry {args.key[:12]}", file=sys.stderr)
        return 1
    entry["last_used"] = int(entry.get("last_used", 0)) + 1
    entry["touched"] = _now()
    save_index(cache, data)
    print(entry["output"])
    return 0


def cmd_store(args: argparse.Namespace) -> int:
    cache = Path(args.dir)
    cache.mkdir(parents=True, exist_ok=True)
    image_src = Path(args.image)
    if not image_src.is_file():
        print(f"bolt_cache: no image to store: {image_src}", file=sys.stderr)
        return 2
    output_sha = sha256_file(image_src)
    if args.output_sha and args.output_sha != output_sha:
        print(
            f"bolt_cache: image {output_sha[:12]} != recorded {args.output_sha[:12]}",
            file=sys.stderr,
        )
        return 2
    data = load_index(cache)
    _install(cache / f"{args.key}.so", image_src)
    link_bytes = 0
    if args.link:
        link_src = Path(args.link)
        if link_src.is_file():
            _install(cache / f"{args.key}.link", link_src)
            link_bytes = link_src.stat().st_size
    prev = data["entries"].get(args.key, {})
    data["entries"][args.key] = {
        "input": args.input_sha,
        "output": output_sha,
        "profile": args.profile_sha,
        "tool": args.tool_id,
        "relocs": args.relocs_id,
        "args": args.args_id,
        "mode": args.mode,
        "variant": args.variant,
        "name": args.name,
        "bytes": image_src.stat().st_size,
        "link_bytes": link_bytes,
        "created": prev.get("created", _now()),
        "touched": _now(),
        "last_used": int(prev.get("last_used", 0)) + 1,
    }
    save_index(cache, data)
    _prune(cache, args.budget_mb, keep=args.key)
    print(output_sha)
    return 0


def _install(dst: Path, src: Path) -> None:
    # Copy to a temporary name and rename: a build killed mid-copy must never
    # leave a file that the index would later serve as a verified entry.
    tmp = dst.with_suffix(dst.suffix + ".tmp")
    if tmp.exists():
        tmp.unlink()
    shutil.copyfile(src, tmp)
    os.replace(tmp, dst)


def _now() -> int:
    import time

    return int(time.time())


def _prune(cache: Path, budget_mb: int, keep: str = "") -> None:
    if budget_mb <= 0:
        return
    data = load_index(cache)
    entries = data["entries"]
    total = sum(entry_bytes(e) for e in entries.values())
    if total <= budget_mb * 1024 * 1024:
        return
    order = sorted(entries, key=lambda k: entries[k].get("last_used", 0))
    for key in order:
        if key == keep:
            continue
        if total <= budget_mb * 1024 * 1024:
            break
        total -= entry_bytes(entries[key])
        for suffix in (".so", ".link"):
            (cache / f"{key}{suffix}").unlink(missing_ok=True)
        entries.pop(key, None)
        print(f"bolt_cache: pruned {key[:12]}", file=sys.stderr)
    save_index(cache, data)


def cmd_prune(args: argparse.Namespace) -> int:
    _prune(Path(args.dir), args.budget_mb, keep="")
    return 0


def cmd_drop(args: argparse.Namespace) -> int:
    cache = Path(args.dir)
    data = load_index(cache)
    entry = data["entries"].pop(args.key, None)
    for suffix in (".so", ".link"):
        (cache / f"{args.key}{suffix}").unlink(missing_ok=True)
    if entry is not None:
        save_index(cache, data)
    return 0


def cmd_show(args: argparse.Namespace) -> int:
    cache = Path(args.dir)
    data = load_index(cache)
    total = sum(entry_bytes(e) for e in data["entries"].values())
    print(f"dir    {cache}")
    print(f"budget {args.budget_mb} MiB  used {total / (1 << 20):.1f} MiB  entries {len(data['entries'])}")
    for key in sorted(data["entries"], key=lambda k: data["entries"][k].get("touched", 0)):
        e = data["entries"][key]
        print(
            f"  {key[:12]} {e.get('name','?'):<8} {e.get('mode','?'):<4} "
            f"in={str(e.get('input',''))[:12]} out={str(e.get('output',''))[:12]} "
            f"{entry_bytes(e) / (1 << 20):7.1f} MiB"
        )
    return 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("key", help="print the cache key for one BOLT input")
    p.add_argument("--input-sha", required=True)
    p.add_argument("--profile-sha", required=True)
    p.add_argument("--tool-id", required=True)
    p.add_argument("--relocs-id", required=True)
    p.add_argument("--args-id", required=True)
    p.add_argument("--mode", required=True)
    p.add_argument("--variant", required=True)
    p.add_argument("--name", required=True)
    p.set_defaults(func=cmd_key)

    p = sub.add_parser("lookup", help="exit 0 and print the output sha on a verified hit")
    p.add_argument("--dir", required=True)
    p.add_argument("--key", required=True)
    p.add_argument("--input-sha", default="")
    p.set_defaults(func=cmd_lookup)

    p = sub.add_parser("store", help="store a verified BOLT image")
    p.add_argument("--dir", required=True)
    p.add_argument("--key", required=True)
    p.add_argument("--input-sha", required=True)
    p.add_argument("--output-sha", default="")
    p.add_argument("--profile-sha", required=True)
    p.add_argument("--tool-id", required=True)
    p.add_argument("--relocs-id", required=True)
    p.add_argument("--args-id", required=True)
    p.add_argument("--mode", required=True)
    p.add_argument("--variant", required=True)
    p.add_argument("--name", required=True)
    p.add_argument("--image", required=True)
    p.add_argument("--link", default="")
    p.add_argument("--budget-mb", type=int, default=1024)
    p.set_defaults(func=cmd_store)

    p = sub.add_parser("prune", help="enforce the disk budget")
    p.add_argument("--dir", required=True)
    p.add_argument("--budget-mb", type=int, default=1024)
    p.set_defaults(func=cmd_prune)

    p = sub.add_parser("drop", help="forget one entry")
    p.add_argument("--dir", required=True)
    p.add_argument("--key", required=True)
    p.set_defaults(func=cmd_drop)

    p = sub.add_parser("show", help="list entries")
    p.add_argument("--dir", required=True)
    p.add_argument("--budget-mb", type=int, default=1024)
    p.set_defaults(func=cmd_show)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

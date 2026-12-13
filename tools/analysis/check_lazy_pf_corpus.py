#!/usr/bin/env python3
"""P-23/W9 gate: the relifted corpus must read PF only through WC3_PF(c).

With `-DWC3_LAZY_PF=1` the stored `CPU.pf` field is the low byte of the last
flag-producing result and every reader converts it with `parity8()`
(`runtime/cpu/cpu.h`).  A generated function that still reads the field
directly - `c->pf` - would then compare a byte against a bit: a set PF (stored
as 0x00..0xFE with odd/even parity) no longer looks like `1`, and a clear PF
stored as 0x01 does.  The failure is silent and guest-visible (jp/jnp, lahf,
pushf), which is why `cpu.h` states the precondition as
`grep -c 'c->pf' <generated>.c == 0`.

This script is the machine check behind that sentence.  It is cheap enough to
run at configure time (one byte scan of the corpus, ~1-2 s for the full
417 MiB tree here) and exists so a corpus produced by an older emitter cannot
be built in the lazy mode by accident.

The check is deliberately textual: it looks for `->pf` anywhere in the corpus
sources, because the only legitimate access in generated C goes through
`WC3_PF(c)` / `WC3_SET_PF(c, v)` / `WC3_PF_STORE_BIT(c, b)`, none of which
contains `->pf`.  It also requires at least one `WC3_PF(` so an old corpus
that simply never touches PF still fails the gate instead of passing by
vacuity.

Exit codes follow the T0 convention:
  0  pass, or `unavailable` when the corpus directory is absent (V1.2)
  1  fail: a raw field access (or no WC3_PF reader) in the corpus
  2  bad usage

Usage:
    python3 tools/analysis/check_lazy_pf_corpus.py [--corpus DIR] [--quiet]
    python3 tools/analysis/check_lazy_pf_corpus.py --self-test
"""

import argparse
import pathlib
import shutil
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_CORPUS = ROOT / "build" / "corpus-full"

RAW = b"->pf"
READER = b"WC3_PF("


def scan(corpus: pathlib.Path) -> tuple[int, int, list[str], int]:
    """Return (files, reader_count, hits, bytes_scanned) for the corpus."""
    files = 0
    readers = 0
    scanned = 0
    hits: list[str] = []
    for path in sorted(corpus.rglob("*.c")):
        data = path.read_bytes()
        files += 1
        scanned += len(data)
        readers += data.count(READER)
        start = 0
        while True:
            at = data.find(RAW, start)
            if at < 0:
                break
            line = data.count(b"\n", 0, at) + 1
            head = data.rfind(b"\n", 0, at) + 1
            tail = data.find(b"\n", at)
            if tail < 0:
                tail = len(data)
            text = data[head:tail].decode("utf-8", "replace").strip()
            hits.append(f"{path}:{line}: {text[:120]}")
            if len(hits) >= 40:
                return files, readers, hits, scanned
            start = at + len(RAW)
    return files, readers, hits, scanned


def check(corpus: pathlib.Path, quiet: bool = False) -> int:
    if not corpus.is_dir():
        if not quiet:
            print(f"lazy PF corpus: unavailable (no {corpus})")
        return 0
    files, readers, hits, scanned = scan(corpus)
    if not files:
        if not quiet:
            print(f"lazy PF corpus: unavailable (no *.c under {corpus})")
        return 0
    if hits:
        print(f"lazy PF corpus: FAILED ({len(hits)}+ raw CPU.pf access(es); "
              f"WC3_LAZY_PF=1 needs WC3_PF(c) readers)", file=sys.stderr)
        for h in hits:
            print(f"  {h}", file=sys.stderr)
        return 1
    if readers == 0:
        print("lazy PF corpus: FAILED (no WC3_PF( reader; the corpus was not "
              "lifted with the WC3_PF(c) emitter)", file=sys.stderr)
        return 1
    if not quiet:
        print(f"lazy PF corpus: OK ({files} file(s), {scanned / 1048576:.0f} MiB, "
              f"{readers} WC3_PF( reader(s), 0 raw CPU.pf access(es))")
    return 0


GOOD = """\
void L_1(CPU *c)
{
    WC3_SET_PF(c, r);
    if (WC3_PF(c)) goto L_2;
    WC3_PF_STORE_BIT(c, 1);
}
"""

BAD_READ = """\
void L_1(CPU *c)
{
    if (c->pf) goto L_2;
}
"""

BAD_WRITE = """\
void L_1(CPU *c)
{
    c->pf = parity8((uint8_t)r);
    WC3_PF(c);
}
"""

NO_READER = """\
void L_1(CPU *c)
{
    c->cf = 1u;
}
"""


def self_test() -> int:
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="lazy_pf_corpus_"))
    try:
        cases = [
            ("good", {"game/seed.c": GOOD}, 0),
            ("bad_read", {"game/seed.c": BAD_READ}, 1),
            ("bad_write", {"game/seed.c": BAD_WRITE}, 1),
            ("no_reader", {"game/seed.c": NO_READER}, 1),
            ("mixed", {"game/seed.c": GOOD, "storm/closed.c": BAD_READ}, 1),
        ]
        failures = 0
        for name, files, want in cases:
            base = tmp / name
            for rel, text in files.items():
                path = base / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            got = check(base, quiet=True)
            if got != want:
                print(f"self-test: {name}: expected {want}, got {got}",
                      file=sys.stderr)
                failures += 1
        # An absent corpus is `unavailable`, never a failure (V1.2).
        got = check(tmp / "absent", quiet=True)
        if got != 0:
            print(f"self-test: absent corpus: expected 0, got {got}",
                  file=sys.stderr)
            failures += 1
        # Non-.c files must not be scanned: a header keeps its own contract.
        base = tmp / "header"
        (base / "game").mkdir(parents=True)
        (base / "game" / "seed.c").write_text(GOOD, encoding="utf-8")
        (base / "game" / "extra.h").write_text(BAD_READ, encoding="utf-8")
        got = check(base, quiet=True)
        if got != 0:
            print(f"self-test: header: expected 0, got {got}", file=sys.stderr)
            failures += 1
        if failures:
            print(f"lazy_pf_corpus self-test: {failures} FAILURE(S)",
                  file=sys.stderr)
            return 1
        print("lazy_pf_corpus self-test: OK (6 cases)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--corpus", type=pathlib.Path, default=DEFAULT_CORPUS)
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    return check(args.corpus, args.quiet)


if __name__ == "__main__":
    sys.exit(main())

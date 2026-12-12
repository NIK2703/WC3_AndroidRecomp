#!/usr/bin/env python3
"""T0: every log text the P7 gate greps for must really exist in the sources.

tools/analysis/analyze_gfx_layers.py decides whether the layer mask worked by
matching sentences in a captured log.  A needle that no source line can ever
produce is worse than a missing check: the gate still prints a verdict, the
criterion silently degrades to "note", and the failure it was written for
never fires.  One did - the carrier line was built as "mask carrier %s" with
"on"/"off" as arguments, so the exact text the gate wanted could not be found
in the tree, and the R-2 note searched for a sentence no code emitted at all.

This check keeps the two sides together: each needle below is the text the
analyzer matches, and each has to appear literally in a runtime source file.
It is a source check, so it needs no compiler and no device.

Usage:
    python3 tools/analysis/check_aa_log_strings.py [--self-test]
"""

import argparse
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCAN_DIR = ROOT / "runtime"
SUFFIXES = {".c", ".h", ".cpp", ".cc", ".frag", ".vert"}

# The texts analyze_gfx_layers.py matches on, grouped by the criterion they
# serve.  Format strings are listed by their literal part ("AA layer: f=" and
# " markers=" belong to one AA_LOG call), because that is what the source
# contains; everything the gate needs has to be literal, not an argument.
NEEDLES = [
    # carrier: the whole point of the layer mode
    "AA layer: mask carrier on",
    "AA layer: mask carrier off",
    "the present filter is switched off",
    "has no alpha channel",
    # the bridge-to-present mask handshake: the filter only tests the alpha
    # mask while the bridge says it is writing one
    "layer mask armed",
    "layer mask disarmed",
    # present pass actually prepared
    "prepare mode=",
    "fmt=%d ready",
    "prepare failed at ",
    # counters, one AA_LOG call
    "AA layer: f=",
    " markers=",
    " surfw=",
    # guards that change how a run is read
    "state block applied",
    "the guest created an additional swap chain",
    "the mask cannot be zeroed",
    "a copy took the back buffer",
    "the guest read the front buffer",
    "reads back render state",
    "SRCALPHASAT",
    "slots live",
    "copy-back stays",
    "scale blit stays",
    # probe lines the P7 report decodes
    "GFXDESC f=",
    "GFXPROJ f=",
    "GFXRECT f=",
    # present-pass mode line and prepare failure detail
    "mode env=",
]


def corpus(root):
    out = []
    for p in root.rglob("*"):
        if p.is_file() and p.suffix in SUFFIXES:
            try:
                out.append((p, p.read_text(errors="ignore")))
            except OSError:
                pass
    return out


def check(files):
    """Return (code, lines).  0 = every needle is in the sources."""
    lines = []
    missing = []
    for needle in NEEDLES:
        own = [str(p) for p, text in files if needle in text]
        if not own:
            missing.append(needle)
            lines.append("FAIL  not in any source: %r" % needle)
        else:
            lines.append("ok    %-36r %s" % (needle, own[0]))
    if missing:
        lines.append("%d hint(s) the P7 gate can never see in a log; make the "
                     "source emit the literal or drop the criterion"
                     % len(missing))
    return (1 if missing else 0), lines


def selftest():
    import tempfile
    import os

    cases = []
    with tempfile.TemporaryDirectory() as td:
        good = pathlib.Path(td, "good")
        good.mkdir()
        (good / "a.c").write_text("\n".join(NEEDLES) + "\n")
        cases.append(("every needle present", good, 0))

        bad = pathlib.Path(td, "bad")
        bad.mkdir()
        (bad / "a.c").write_text("\n".join(NEEDLES[:-1]) + "\n")
        cases.append(("one needle missing", bad, 1))

        # The failure this check exists for: the text is assembled from an
        # argument, so the literal never reaches the file.
        fmt = pathlib.Path(td, "fmt")
        fmt.mkdir()
        (fmt / "a.c").write_text("\n".join(NEEDLES).replace(
            "AA layer: mask carrier on",
            'AA layer: mask carrier %s", on ? "on" : "off'))
        cases.append(("needle built from an argument", fmt, 1))

        bad = 0
        for name, root, want in cases:
            got, _lines = check(corpus(root))
            mark = "ok  " if got == want else "FAIL"
            if got != want:
                bad += 1
            print("  %s %-34s exit=%d want=%d" % (mark, name, got, want))
    print("self-test: %s (%d/%d)" % ("FAILED" if bad else "passed",
                                     len(cases) - bad, len(cases)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return selftest()
    code, lines = check(corpus(SCAN_DIR))
    verbose = code != 0
    for line in lines:
        if verbose or line.startswith("FAIL") or line.startswith("ok"):
            print(line)
    return code


if __name__ == "__main__":
    sys.exit(main())

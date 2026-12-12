#!/usr/bin/env python3
"""T0: the layer-AA fast path and the handler must list the same device keys.

thin_entry() calls layer_aa_call() only when layer_aa_interesting(key) is
true, so the two lists have to agree:

  * a key handled by layer_aa_call() but missing from the fast path is a
    silent no-op - the protocol never sees that call, and for Clear or a draw
    that means the mask stops tracking the frame with no error anywhere;
  * a key in the fast path with no case in the handler costs a call on every
    frame and does nothing, which hides the first case.

Both directions are checked here by reading the two sources, so the lists
cannot drift apart without T0 failing.  No C++ compiler is involved.

Usage:
    python3 tools/analysis/check_layer_aa_keys.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HEADER = ROOT / "runtime" / "hle" / "d3d9" / "layer_aa.h"
SOURCE = ROOT / "runtime" / "hle" / "d3d9" / "layer_aa.cpp"

FAST_START = "static inline int layer_aa_interesting"
HANDLER = 'extern "C" int layer_aa_call'


def _cut(text, start, end="\n}"):
    i = text.find(start)
    if i < 0:
        raise SystemExit("check_layer_aa_keys: %r not found" % start)
    j = text.find(end, i)
    if j < 0:
        raise SystemExit("check_layer_aa_keys: end of %r not found" % start)
    return text[i:j]


def check(header_text, source_text):
    """Return (code, lines).  0 = the lists agree, 1 = they do not."""
    fast_body = _cut(header_text, FAST_START)
    handler_body = _cut(source_text, HANDLER)
    fast = set(re.findall(r"0x([0-9a-fA-F]{4})", fast_body))
    handled = set(re.findall(r"case 0x([0-9a-fA-F]{4})", handler_body))

    out = []
    if not fast:
        return 1, ["FAIL  fast path lists no keys (parsed %r as empty)"
                   % FAST_START]
    if not handled:
        return 1, ["FAIL  handler lists no cases (parsed %r as empty)"
                   % HANDLER]
    missing = sorted(handled - fast)
    extra = sorted(fast - handled)
    if missing:
        out.append("FAIL  handled but not in the fast path, so these calls "
                   "never reach the protocol: %s" % " ".join(missing))
    if extra:
        out.append("FAIL  in the fast path with no handler case, so every "
                   "such call is a silent no-op: %s" % " ".join(extra))
    if not missing and not extra:
        out.append("ok    %d keys in both lists: %s"
                   % (len(fast), " ".join(sorted(fast))))
    return (1 if (missing or extra) else 0), out


def selftest():
    good = ("static inline int layer_aa_interesting(unsigned key)\n{\n"
            "    switch (key) {\n    case 0x0111:\n    case 0x012b:\n"
            "        return 1;\n    default:\n        return 0;\n    }\n}\n",
            'extern "C" int layer_aa_call(CPU *c, unsigned key)\n{\n'
            "    switch (key) {\n    case 0x0111:\n        break;\n"
            "    case 0x012b:\n        break;\n    }\n    return 0;\n}\n")
    dropped = (good[0], good[1].replace("    case 0x012b:\n        break;\n", ""))
    stray = (good[0].replace("    case 0x012b:\n", ""), good[1])

    cases = [("both lists agree", good, 0),
             ("handler key missing from the fast path", dropped, 1),
             ("fast-path key with no handler case", stray, 1)]
    bad = 0
    for name, (hdr, src), want in cases:
        got, lines = check(hdr, src)
        mark = "ok  " if got == want else "FAIL"
        if got != want:
            bad += 1
        print("  %s %-40s exit=%d want=%d" % (mark, name, got, want))
    print("self-test: %s (%d/%d)" % ("FAILED" if bad else "passed",
                                    len(cases) - bad, len(cases)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return selftest()
    code, lines = check(HEADER.read_text(errors="ignore"),
                        SOURCE.read_text(errors="ignore"))
    for line in lines:
        print(line)
    return code


if __name__ == "__main__":
    sys.exit(main())

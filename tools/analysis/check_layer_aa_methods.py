#!/usr/bin/env python3
"""T0: the numeric method keys in layer_aa.cpp must name the methods they mean.

layer_aa.cpp talks to 19 methods of the guest's D3D9 interfaces by number:

    case 0x012b: /* Clear */   ... thin_arg(c, 3) /* the Flags argument */

A key is not an ABI constant; it is `interface * 256 + method index` over the
guest vtable tables in runtime/hle/android/d3d9_tables.h (that is how
thin_build_vtables() assigns it).  Nothing checks the comment against the
table, so a single wrong index would make the mask protocol answer, or fail to
answer, the wrong method: Clear would not re-seed, SetRenderState would not be
shadowed, Apply would not disarm the session - all silently, and the mask would
be built from a stream the module no longer understands.  The same applies one
level down: `thin_arg(c, n)` reads the guest stack, so a method that takes
fewer arguments than the module reads would feed it whatever was on the stack.

This check resolves every key the sources use against the real tables and
compares both the method name and the argument count.  It runs in T0: no
compiler, no device, no build.

Usage:
    python3 tools/analysis/check_layer_aa_methods.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
TABLES = ROOT / "runtime/hle/android/d3d9_tables.h"

# key -> (method the C++ comment names, highest guest argument the module
# reads).  Every key the sources use has to appear here, and every key here has
# to be used, so the contract cannot drift in either direction.
CONTRACT = {
    0x010d: ("IDirect3DDevice9::CreateAdditionalSwapChain", 0),
    0x0111: ("IDirect3DDevice9::Present", 0),
    0x011e: ("IDirect3DDevice9::UpdateSurface", 3),   # surface_write(c, 3)
    0x0120: ("IDirect3DDevice9::GetRenderTargetData", 1),  # surface_read(c, 1)
    0x0121: ("IDirect3DDevice9::GetFrontBufferData", 0),   # whole call
    0x0122: ("IDirect3DDevice9::StretchRect", 3),     # surface_write(c, 3)
    0x0123: ("IDirect3DDevice9::ColorFill", 1),       # surface_write(c, 1)
    0x0125: ("IDirect3DDevice9::SetRenderTarget", 2),
    0x012b: ("IDirect3DDevice9::Clear", 4),           # Count, pRects, Flags,
                                                      # and the colour slot the
                                                      # seed rewrites
    0x012c: ("IDirect3DDevice9::SetTransform", 2),
    0x012f: ("IDirect3DDevice9::SetViewport", 1),     # clear coverage
    0x0139: ("IDirect3DDevice9::SetRenderState", 2),
    0x013a: ("IDirect3DDevice9::GetRenderState", 2),
    0x014b: ("IDirect3DDevice9::SetScissorRect", 1),  # clear coverage
    0x0151: ("IDirect3DDevice9::DrawPrimitive", 0),
    0x0152: ("IDirect3DDevice9::DrawIndexedPrimitive", 0),
    0x0153: ("IDirect3DDevice9::DrawPrimitiveUP", 0),
    0x0154: ("IDirect3DDevice9::DrawIndexedPrimitiveUP", 0),
    0x0205: ("IDirect3DStateBlock9::Apply", 0),
    0x0303: ("IDirect3DSwapChain9::Present", 0),
}

# Where the sources use a key.  `case 0x....` is the protocol switch in
# layer_aa.cpp; `s->key == 0x....` would be a bridge-side probe.  Both are
# exactly four hex digits, which keeps the scan away from constants such as
# 0x38u (the D3DMATRIX m[3][2] offset).
SOURCES = {
    "runtime/hle/d3d9/layer_aa.cpp": r"case\s+(0x[0-9a-fA-F]{4})\s*:",
    "runtime/hle/d3d9/d3d9_thin.cpp": r"s->key\s*==\s*(0x[0-9a-fA-F]{4})",
}


def parse_tables(text):
    """Return {interface index: (name, [(method name, argc)])}."""
    tables = {}
    for m in re.finditer(r"static const D3D9Method\s+(\w+)\[\]\s*=\s*\{(.*?)\n\};",
                         text, re.S):
        tables[m.group(1)] = [(n, int(a)) for n, a in re.findall(
            r'\{\s*"([^"]+)"\s*,\s*(\d+)\s*\}', m.group(2))]
    # The enum fixes each interface's number; the array binds the name to its
    # method table.  Reading the number from the enum (not from the array's
    # position) means a reordered initialiser is caught rather than followed.
    index = {}
    for m in re.finditer(r"D3D9_IFACE_(\w+)\s*=\s*(\d+)", text):
        index[m.group(1)] = int(m.group(2))
    out = {}
    for m in re.finditer(r'\{\s*"(IDirect3D\w+)"\s*,\s*(\w+)\s*,', text):
        name, table = m.group(1), m.group(2)
        num = index.get(name)
        if num is not None and table in tables:
            out[num] = (name, tables[table])
    return out


def resolve(ifaces, key):
    f, i = key >> 8, key & 0xFF
    if f not in ifaces:
        return None, 0, "no interface %d" % f
    name, methods = ifaces[f]
    if i >= len(methods):
        return None, 0, "%s has %d methods" % (name, len(methods))
    meth, argc = methods[i]
    return "%s::%s" % (name, meth), argc, None


def check(header_text, used, contract, out=lambda s: None):
    """Return 0 when every key names the method and arity the contract says."""
    ifaces = parse_tables(header_text)
    bad = 0
    for key in sorted(contract):
        want, want_arg = contract[key]
        got, argc, err = resolve(ifaces, key)
        if err:
            bad += 1
            out("FAIL  0x%04x  %s" % (key, err))
        elif got != want:
            bad += 1
            out("FAIL  0x%04x  resolves to %s, sources say %s"
                % (key, got, want))
        elif argc < want_arg:
            bad += 1
            out("FAIL  0x%04x  %s takes %d args, the module reads arg %d"
                % (key, got, argc, want_arg))
        else:
            out("ok    0x%04x  %-42s %d args" % (key, got, argc))
    for key in sorted(set(used) - set(contract)):
        bad += 1
        out("FAIL  0x%04x  used by the sources but absent from the contract"
            % key)
    for key in sorted(set(contract) - set(used)):
        bad += 1
        out("FAIL  0x%04x  %s is in the contract but no source uses it"
            % (key, contract[key][0]))
    return 1 if bad else 0


SYNTHETIC = """
static const D3D9Method g_d3d9_IDirect3D9[] = {
    { "QueryInterface", 2 },
};
static const D3D9Method g_d3d9_IDirect3DDevice9[] = {
    { "QueryInterface", 2 },
    { "AddRef", 0 },
    { "Present", 4 },
    { "Clear", 6 },
    { "SetTransform", 2 },
};
static const D3D9Method g_d3d9_IDirect3DStateBlock9[] = {
    { "QueryInterface", 2 },
    { "AddRef", 0 },
    { "Apply", 0 },
};
enum {
    D3D9_IFACE_IDirect3D9 = 0,
    D3D9_IFACE_IDirect3DDevice9 = 1,
    D3D9_IFACE_IDirect3DStateBlock9 = 2,
    D3D9_IFACE_COUNT = 3
};
static const D3D9Iface g_d3d9_ifaces[D3D9_IFACE_COUNT] = {
    { "IDirect3D9", g_d3d9_IDirect3D9, 1 },
    { "IDirect3DDevice9", g_d3d9_IDirect3DDevice9, 5 },
    { "IDirect3DStateBlock9", g_d3d9_IDirect3DStateBlock9, 3 },
};
"""

SYN_CONTRACT = {
    0x0102: ("IDirect3DDevice9::Present", 0),
    0x0103: ("IDirect3DDevice9::Clear", 3),
    0x0104: ("IDirect3DDevice9::SetTransform", 2),
    0x0202: ("IDirect3DStateBlock9::Apply", 0),
}
SYN_USED = set(SYN_CONTRACT)


def selftest():
    cases = []

    def add(name, header, used, contract, want):
        cases.append((name, header, used, contract, want))

    add("all keys resolve", SYNTHETIC, SYN_USED, SYN_CONTRACT, 0)

    # The failure this check exists for: an index is off, so Clear's key is
    # SetTransform's slot.  The key still resolves - to the wrong method.
    swapped = SYNTHETIC.replace(
        '    { "Clear", 6 },\n    { "SetTransform", 2 },',
        '    { "SetTransform", 2 },\n    { "Clear", 6 },')
    add("method order swapped", swapped, SYN_USED, SYN_CONTRACT, 1)

    add("source uses a key the contract lacks",
        SYNTHETIC, SYN_USED | {0x0119}, SYN_CONTRACT, 1)

    add("contract has a key no source uses",
        SYNTHETIC, SYN_USED - {0x0202}, SYN_CONTRACT, 1)

    add("key outside the interface's method count",
        SYNTHETIC, SYN_USED | {0x01ff}, dict(SYN_CONTRACT), 1)

    # The second way to be wrong: the name matches but the module reads an
    # argument the method does not have.
    deep = dict(SYN_CONTRACT)
    deep[0x0103] = ("IDirect3DDevice9::Clear", 7)
    add("module reads an argument Clear lacks", SYNTHETIC, SYN_USED, deep, 1)

    bad = 0
    for name, header, used, contract, want in cases:
        printed = []
        got = check(header, used, contract, out=printed.append)
        good = got == want
        if not good:
            bad += 1
        print("  %s %-40s exit=%d want=%d" % ("ok  " if good else "FAIL",
                                              name, got, want))
    print("self-test: %s (%d/%d)" % ("FAILED" if bad else "passed",
                                     len(cases) - bad, len(cases)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return selftest()

    if not TABLES.exists():
        print("missing %s" % TABLES)
        return 2
    header = TABLES.read_text()
    used = set()
    missing = []
    for rel, pattern in SOURCES.items():
        p = ROOT / rel
        if not p.exists():
            missing.append(rel)
            continue
        used |= {int(k, 16) for k in re.findall(pattern, p.read_text())}
    if missing:
        print("missing source(s): %s" % ", ".join(missing))
        return 2
    return check(header, used, CONTRACT, out=print)


if __name__ == "__main__":
    sys.exit(main())

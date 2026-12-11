#!/usr/bin/env python3
"""Count host-base candidates in the generated C and project a gpr_host pass.

`ebp_host` rewrote direct `(ebp + disp)` accesses to a host pointer.  The same
transform applies to the other guest GPRs that are stable inside a function:

    rd32((esi + 0x8b8))  ->  rd32_h(h_esi, 0x8b8)

The pass is exact while the guest window is 4 GiB aligned, the same condition
`ebp_host` already documents.  This tool does not transform anything; it counts
the eligible sites per hot function, counts the assignments that would need a
pointer refresh, and projects the A64 delta using the measured `ebp_host`
yield (0.59 A64 per site).
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
from pathlib import Path

DEFAULT_NDK = Path(r"E:\Android\Sdk\ndk\29.0.14206865\toolchains\llvm\prebuilt\windows-x86_64\bin")
REGS = ("eax", "ebx", "ecx", "edx", "esi", "edi")
FUNC_RE = re.compile(
    r"^(?:static )?void (L_[0-9A-F]{8})\(CPU \*[^)]*\)[ \t]*\r?\n\{", re.M)
SITE_RE = {
    r: re.compile(r"\(" + r + r"(?: \+ 0x[0-9A-Fa-f]+u?)?\)") for r in REGS
}
ASSIGN_RE = {
    # Exclude field writes such as `c->esi = esi`: those are CPU writebacks,
    # not assignments to the function-local guest register.  The lookbehind
    # also keeps `h_esi = ...` out because `_` is a word character.
    r: re.compile(r"(?<![-.>])\b" + r + r"\s*=(?!=)") for r in REGS
}
X87_LD_RE = re.compile(
    r"x87_ld_f32\(\((" + "|".join(REGS) + r") \+ 0x[0-9A-Fa-f]+u?\)\)")
X87_ST_RE = re.compile(
    r"x87_st_f32\(c, \((" + "|".join(REGS) + r") \+ 0x[0-9A-Fa-f]+u?\)")


def nm_sizes(so: Path, ndk: Path) -> dict[str, int]:
    out = subprocess.run([str(ndk / "llvm-nm.exe"), "-S", "--defined-only",
                          "--format=posix", str(so)],
                         capture_output=True, text=True, errors="replace")
    if out.returncode != 0:
        raise SystemExit(f"nm failed: {out.stderr}")
    sizes = {}
    for line in out.stdout.splitlines():
        p = line.split()
        if len(p) >= 4 and p[1] in ("T", "t"):
            try:
                sizes[p[0]] = int(p[3], 16) // 4
            except ValueError:
                pass
    return sizes


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--corpus", type=Path, required=True)
    ap.add_argument("--so", type=Path, required=True)
    ap.add_argument("--hot", type=Path, required=True)
    ap.add_argument("--ndk", type=Path, default=DEFAULT_NDK)
    ap.add_argument("--json", type=Path)
    args = ap.parse_args(argv)

    hot = {f["function"]: f for f in json.loads(
        args.hot.read_text(encoding="utf-8"))["hot"]}
    sizes = nm_sizes(args.so, args.ndk)
    rows = []
    found = set()
    for path in sorted(args.corpus.glob("*/*.c")):
        text = path.read_text(encoding="utf-8", errors="replace")
        for m in FUNC_RE.finditer(text):
            name = m.group(1)
            if name not in hot or name in found:
                continue
            start = m.end() - 1
            end = text.find("\n}\n", start)
            if end < 0:
                continue
            body = text[start:end + 2]
            found.add(name)
            sites = {r: len(SITE_RE[r].findall(body)) for r in REGS}
            assigns = {r: len(ASSIGN_RE[r].findall(body)) for r in REGS}
            x87_ld = len(X87_LD_RE.findall(body))
            x87_st = len(X87_ST_RE.findall(body))
            h = hot[name]
            rows.append({
                "function": name,
                "module": path.parent.name,
                "self_percent": h["self"],
                "x86": h["x86"],
                "a64": sizes.get(name, 0),
                "sites": sites,
                "sites_total": sum(sites.values()),
                "assignments": assigns,
                "assignments_total": sum(assigns.values()),
                "x87_ld_sites": x87_ld,
                "x87_st_sites": x87_st,
            })

    weight = sum(r["self_percent"] for r in rows)
    wa = sum(r["self_percent"] * r["a64"] for r in rows)
    wx = sum(r["self_percent"] * r["x86"] for r in rows)
    sites = sum(r["sites_total"] for r in rows)
    wsites = sum(r["self_percent"] * r["sites_total"] for r in rows)
    raw_a64 = sum(r["a64"] for r in rows)
    raw_x86 = sum(r["x86"] for r in rows)

    # A register is worth a host pointer only when it has at least three direct
    # accesses and more accesses than assignments; otherwise the refresh add
    # costs as much as the folded address.  The measured ebp_host yield
    # (-291 A64 / 497 sites = 0.586) is a *gross* site yield; the realization
    # factors below (0.55..0.85) apply to the net site count after refresh.
    eligible_gross = 0
    eligible_refresh = 0
    eligible_net = 0
    weighted_eligible_net = 0.0
    for r in rows:
        gross = 0
        refresh = 0
        regs = []
        for reg in REGS:
            s = r["sites"][reg]
            a = r["assignments"][reg]
            if s >= 3 and s > a:
                gross += s
                refresh += a
                regs.append(reg)
        net = max(0, gross - refresh)
        r["eligible_regs"] = regs
        r["eligible_sites"] = gross
        r["eligible_refresh"] = refresh
        r["eligible_net"] = net
        r["projected_save_low"] = round(net * 0.55, 1)
        r["projected_save_mid"] = round(net * 0.70, 1)
        r["projected_save_high"] = round(net * 0.85, 1)
        eligible_gross += gross
        eligible_refresh += refresh
        eligible_net += net
        weighted_eligible_net += r["self_percent"] * net
    rows.sort(key=lambda r: (r["self_percent"] * r["eligible_net"],
                             r["eligible_net"]), reverse=True)

    doc = {
        "schema": 1,
        "tool": "pointer_sites",
        "report_only": True,
        "method": "textual site count in the generated C; no transform, no build",
        "inputs": {"corpus": str(args.corpus), "so": str(args.so), "hot": str(args.hot)},
        "totals": {
            "functions": len(rows),
            "weight_percent": weight,
            "raw_a64": raw_a64,
            "raw_x86": raw_x86,
            "static_ratio_percent": raw_a64 / raw_x86 * 100 if raw_x86 else 0,
            "weighted_ratio_percent": wa / wx * 100 if wx else 0,
            "sites": sites,
            "weighted_sites": wsites,
            "eligible_sites": eligible_gross,
            "eligible_refresh": eligible_refresh,
            "eligible_net": eligible_net,
            "weighted_eligible_net": weighted_eligible_net,
        },
        "projection": {
            "realization_low": 0.55,
            "realization_mid": 0.70,
            "realization_high": 0.85,
            "save_low": eligible_net * 0.55,
            "save_mid": eligible_net * 0.70,
            "save_high": eligible_net * 0.85,
            "static_ratio_low": (raw_a64 - eligible_net * 0.55) / raw_x86 * 100,
            "static_ratio_mid": (raw_a64 - eligible_net * 0.70) / raw_x86 * 100,
            "static_ratio_high": (raw_a64 - eligible_net * 0.85) / raw_x86 * 100,
            "weighted_ratio_low": (wa - weighted_eligible_net * 0.55) / wx * 100,
            "weighted_ratio_mid": (wa - weighted_eligible_net * 0.70) / wx * 100,
            "weighted_ratio_high": (wa - weighted_eligible_net * 0.85) / wx * 100,
        },
        "rows": rows,
        "caveats": [
            "Site count is textual; a non-memory use of the register is not a site.",
            "Eligibility requires >=3 direct accesses and sites > assignments per register.",
            "The 0.55..0.85 realization factors are calibrated on ebp_host, not a gpr_host build.",
            "Host-pointer folding is exact only while guest_host_base is 4 GiB aligned.",
            "No T1 difftest, no PM-19 A/B, no device run.",
        ],
    }
    if args.json:
        args.json.write_text(json.dumps(doc, indent=2, ensure_ascii=False), encoding="utf-8")

    t = doc["totals"]
    p = doc["projection"]
    print(f"hot functions={t['functions']} weight={t['weight_percent']:.2f}% "
          f"a64={t['raw_a64']} x86={t['raw_x86']} static={t['static_ratio_percent']:.2f}% "
          f"weighted={t['weighted_ratio_percent']:.2f}%")
    print(f"sites={t['sites']} weighted_sites={t['weighted_sites']:.1f}")
    print(f"eligible: gross={t['eligible_sites']} refresh={t['eligible_refresh']} "
          f"net={t['eligible_net']} weighted_net={t['weighted_eligible_net']:.1f}")
    print(f"projected static ratio: {p['static_ratio_low']:.1f}%..{p['static_ratio_high']:.1f}% "
          f"(mid {p['static_ratio_mid']:.1f}%)")
    print(f"projected weighted ratio: {p['weighted_ratio_low']:.1f}%..{p['weighted_ratio_high']:.1f}% "
          f"(mid {p['weighted_ratio_mid']:.1f}%)")
    print("top by weighted net sites:")
    for r in rows[:15]:
        print(f"  {r['function']:16s} self={r['self_percent']:4.2f}% a64={r['a64']:4d} "
              f"net={r['eligible_net']:4d} regs={','.join(r['eligible_regs']):16s} "
              f"x87ld={r['x87_ld_sites']:3d} x87st={r['x87_st_sites']:3d}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

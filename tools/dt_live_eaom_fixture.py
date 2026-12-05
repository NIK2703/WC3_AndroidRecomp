#!/usr/bin/env python3
"""Generate the live Tree-of-War tap regression fixture.

The 2026-12-01 post-install trace at t=115885535 contains a controlled
selection of four wisps and a tap on an `eaom` Tree of War.  The target's
smart query returns the unit-target marker 0xDC/1, its generic unit and
descriptor validators both answer 0, and the installed build observed
HIGH/ORDER/SELECT.

The cargo line in the trace identifies the ability that produced the false
order:

    cargo ability=6486D354 vt=6FADB5A4 validator=6F4965D0 known=1

`6FADB5A4` is the CAbilityAttack vtable, not CAbilityCargoHold.  The cargo
walker only checked the +0x2FC validator address, so it treated an Attack
ability as a Cargo Hold, asked its capacity helper, and lifted the tap to an
order.

This regression is deliberately separate from the action-contract generator:
it is a live user-visible failure, not a certified generic cargo row.  The
fixture generator verifies the excerpt, the source trace hash, every parsed
device fact and the observed action before emitting the one-row fixture.
"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import dt_action_fixture as base  # noqa: E402

REGRESSION = (ROOT / "tests" / "device_gestures" / "regressions" /
              "eaom_wisps_undamaged_live_20261201.json")
OUT = ROOT / "build" / "host" / "dt_live_eaom_fixture.h"


def build() -> str:
    manifest = base._load_manifest(REGRESSION)
    prov = manifest["provenance"]
    if prov.get("kind") != "device" or not prov.get("complete"):
        raise base.FixtureError(
            "live Tree-of-War regression must be complete device evidence")
    base._check_trace(manifest)
    base._check_trace_facts(manifest)
    # The expected action is the safe LOW/SELECT/ORDER refusal.  The trace
    # records cargo_class=OTHER from the Attack ability; the class gate makes
    # the policy ignore that non-Cargo answer.  This fixture failed before the
    # gate and now guards the refusal.
    return base._render([manifest])


def main() -> int:
    try:
        rendered = build()
    except base.FixtureError as exc:
        print(f"dt_live_eaom_fixture: {exc}", file=sys.stderr)
        return 1
    OUT.parent.mkdir(parents=True, exist_ok=True)
    if OUT.is_file() and OUT.read_text(encoding="utf-8") == rendered:
        print(f"dt_live_eaom_fixture: unchanged {OUT}")
        return 0
    OUT.write_text(rendered, encoding="utf-8")
    print(f"dt_live_eaom_fixture: wrote {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

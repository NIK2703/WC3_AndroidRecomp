#!/usr/bin/env python3
"""Generate the live empty-Burrow regression fixture.

This is deliberately separate from ``dt_action_fixture.py``.  That generator
rejects a complete raw-zero cargo scenario whose expected action is not the
safe LOW/SELECT/ORDER layout because the unchecked 0/0 evidence cannot prove
that a Burrow is roomy.  That guard is still correct for the action-contract
gate.

The live 2026-12-01 trace shows the user-visible failure we need to keep
visible: an empty Burrow with workers selected reaches raw=0/slot_out=0 and
the installed build selected the Burrow instead of ordering it.  This fixture
checks the captured evidence and emits the desired contract.  The policy now
accepts the queried raw-zero fast path because the user retired separate
fullness accounting; the checked full results still refuse.  This does not
count as a passing device scenario and must not be moved into ``scenarios/``.
"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import dt_action_fixture as base  # noqa: E402

REGRESSION = (ROOT / "tests" / "device_gestures" / "regressions" /
              "burrow_peon_empty_live_20261201.json")
OUT = ROOT / "build" / "host" / "dt_live_empty_burrow_fixture.h"


def build() -> str:
    manifest = base._load_manifest(REGRESSION)
    prov = manifest["provenance"]
    if prov.get("kind") != "device" or not prov.get("complete"):
        raise base.FixtureError(
            "live empty-Burrow regression must be complete device evidence")
    base._check_trace(manifest)
    base._check_trace_facts(manifest)
    # Deliberately do not call _check_required(): this regression exists to
    # expose the raw-zero ambiguity, not to certify the raw-zero evidence as a
    # passing action-contract row.
    return base._render([manifest])


def main() -> int:
    try:
        rendered = build()
    except base.FixtureError as exc:
        print(f"dt_live_empty_fixture: {exc}", file=sys.stderr)
        return 1
    OUT.parent.mkdir(parents=True, exist_ok=True)
    if OUT.is_file() and OUT.read_text(encoding="utf-8") == rendered:
        print(f"dt_live_empty_fixture: unchanged {OUT}")
        return 0
    OUT.write_text(rendered, encoding="utf-8")
    print(f"dt_live_empty_fixture: wrote {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

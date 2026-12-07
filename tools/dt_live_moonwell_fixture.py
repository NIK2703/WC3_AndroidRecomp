#!/usr/bin/env python3
"""Generate the live Moon Well healing-order regression fixture.

The user selected a damaged archer and tapped an allied Moon Well.  The
installed build selected the Moon Well instead of ordering the archer to it.
The trace excerpt keeps the exact device evidence:

  * one controlled selection, LOW selection verdict, result 0xDC;
  * target kind UNIT with rawcode 656D6F77 (``emow``, Moon Well);
  * target unit answer 0 and descriptor answer 0, with no Cargo query;
  * the named Replenish wrapper validator=6F6261F0 on its +0x2FC slot;
  * the installed build's observed action LOW/SELECT/ORDER.

The required user-visible contract is HIGH/ORDER/SELECT: a short tap sends the
selected archer to the Moon Well, a long tap selects the well.

The trace does not record unit HP, so the damaged state is the user's report,
not a trace fact.  The excerpt proves the selected unit, the Moon Well target,
the native answers, the named Replenish validator, and the observed selection.

The Moon Well's third ability has the named Replenish wrapper
``validator=6F6261F0`` on its ``+0x2FC`` slot.  The target's generic +0x260
query already ran that wrapper, so its captured ``unit_answer=0`` is the
specific execution accept.  The 0xDC unit target with unit answer 0 and
descriptor answer 0 is otherwise the same generic shape already covered by the
action-contract policy rows.  The policy now honors the named Replenish
evidence and the regression passes.  It stays under ``regressions/`` because
it is a live user failure and the generic shape alone must remain a refusal;
it is not a passing action-contract device scenario and must not be moved into
``scenarios/``.
"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import dt_action_fixture as base  # noqa: E402

REGRESSION = (ROOT / "tests" / "device_gestures" / "regressions" /
              "moonwell_archer_heal_live_20261201.json")
OUT = ROOT / "build" / "host" / "dt_live_moonwell_fixture.h"
MOONWELL_TYPE = "656D6F77"


def _check_moonwell_shape(manifest: dict) -> None:
    """Keep the fixture tied to the captured Moon Well event, not any unit."""
    prov = manifest["provenance"]
    text = (base.TRACE_DIR / prov["trace_excerpt"]).read_text(
        encoding="utf-8")
    lines = text.splitlines()

    target_lines = [line for line in lines if "tap target object=" in line]
    if not any("is_unit=1" in line and f"target_type={MOONWELL_TYPE}" in line
               for line in target_lines):
        raise base.FixtureError(
            f"{manifest['id']}: excerpt has no unit target with Moon Well "
            f"rawcode {MOONWELL_TYPE}")

    decision = next((line for line in lines if "smart decision" in line), None)
    if decision is None:
        raise base.FixtureError(
            f"{manifest['id']}: excerpt has no smart decision")
    fields = base._kv(decision)
    primary = fields.get("primary")
    target = fields.get("target")
    if not primary or not target or primary == target:
        raise base.FixtureError(
            f"{manifest['id']}: selected source and Moon Well target are "
            f"not distinct (primary={primary!r}, target={target!r})")
    if fields.get("selection_verdict") != "0":
        raise base.FixtureError(
            f"{manifest['id']}: selected-side verdict is not LOW")
    if fields.get("result") != "000000DC":
        raise base.FixtureError(
            f"{manifest['id']}: selection result is not the 0xDC unit marker")
    if (fields.get("priority") != "low" or fields.get("tap") != "1"
            or fields.get("long") != "3"):
        raise base.FixtureError(
            f"{manifest['id']}: observed action is not LOW/SELECT/ORDER")

    if not any("controlled selection" in line and "count=1" in line
               and f"primary={primary}" in line for line in lines):
        raise base.FixtureError(
            f"{manifest['id']}: excerpt has no controlled single selection "
            f"for primary {primary}")

    if not any("target-native" in line
               and "unit_answer=00000000" in line
               and "descriptor_answer=00000000" in line
               and "cargo_slot_queried=0" in line
               for line in lines):
        raise base.FixtureError(
            f"{manifest['id']}: excerpt is not the generic 0/0 target "
            "shape with an unqueried Cargo path")

    if not any("cargo ability=" in line
               and "validator=6F6261F0" in line
               for line in lines):
        raise base.FixtureError(
            f"{manifest['id']}: excerpt has no named Replenish validator "
            "(6F6261F0) on the Moon Well ability list")

    # Prove the excerpt is a verbatim subset of the checked source trace at
    # the line numbers the manifest claims.  Skip only when the build artifact
    # is not present; the excerpt SHA-256 still pins the checked-in bytes.
    source_path = base.ROOT / prov["source_trace"]
    if source_path.is_file():
        source = source_path.read_text(encoding="utf-8",
                                       errors="replace").splitlines()
        listed = prov.get("source_lines", [])
        if len(listed) != len(lines):
            raise base.FixtureError(
                f"{manifest['id']}: source_lines has {len(listed)} entries "
                f"for a {len(lines)}-line excerpt")
        for offset, (excerpt_line, number) in enumerate(zip(lines, listed), 1):
            if (not isinstance(number, int) or number < 1
                    or number > len(source)):
                raise base.FixtureError(
                    f"{manifest['id']}: excerpt line {offset} has invalid "
                    f"source line {number!r}")
            if source[number - 1] != excerpt_line:
                raise base.FixtureError(
                    f"{manifest['id']}: excerpt line {offset} is not "
                    f"source line {number}")

    evidence = manifest["evidence"]
    if (evidence.get("replenish_status") != "OK"
            or evidence.get("replenish_answer") != 0):
        raise base.FixtureError(
            f"{manifest['id']}: Moon Well Replenish evidence is not "
            "OK/0 (the captured +0x260 accept)")


def build() -> str:
    manifest = base._load_manifest(REGRESSION)
    prov = manifest["provenance"]
    if prov.get("kind") != "device" or not prov.get("complete"):
        raise base.FixtureError(
            "live Moon Well regression must be complete device evidence")
    base._check_trace(manifest)
    base._check_trace_facts(manifest)
    base._check_required(manifest)
    _check_moonwell_shape(manifest)
    return base._render([manifest])


def main() -> int:
    try:
        rendered = build()
    except base.FixtureError as exc:
        print(f"dt_live_moonwell_fixture: {exc}", file=sys.stderr)
        return 1
    OUT.parent.mkdir(parents=True, exist_ok=True)
    if OUT.is_file() and OUT.read_text(encoding="utf-8") == rendered:
        print(f"dt_live_moonwell_fixture: unchanged {OUT}")
        return 0
    OUT.write_text(rendered, encoding="utf-8")
    print(f"dt_live_moonwell_fixture: wrote {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Generate the live airship boarding regression fixture.

The 2026-12-01 over-permissive trace at
``build/device_dt_trace_airship_invalid_20261201.txt`` contains four
controlled taps on the same ``nzep`` airship.  The airship target and its
Cargo Hold validator are identical in every row; the selected sources are
not.  The trace records that native unit query answer as ``unit_answer`` and
the selected unit flags as ``sel[tap-pre] ... flags=``.

Two rows are valid boarding sources: ``unit_answer=0`` with ``unit_flag=0``.
Two rows are invalid sources: ``unit_answer=0xDC`` with ``unit_flag=1``.
The installed build accepted the zero-gated empty Cargo hold for all four and
observed HIGH/ORDER/SELECT, so the invalid sources also ordered boarding.

The required contract is per row:

* valid A/C: HIGH/ORDER/SELECT (tap orders boarding, long tap selects);
* invalid B/D: LOW/SELECT/ORDER (tap selects, long tap orders).

The fixture pins the captured over-permissive action as ``observed`` and
requires the per-row ``expected`` action.  It also pins each source rawcode,
unit class, unit flags and Cargo source mask so a later edit cannot silently
replace an invalid source with a valid one.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import dt_action_fixture as base  # noqa: E402

REG_DIR = ROOT / "tests" / "device_gestures" / "regressions"
REGRESSION_GLOB = "airship_nzep_boarding_source_*_20261201.json"
OUT = ROOT / "build" / "host" / "dt_live_airship_fixture.h"

AIRSHIP_TYPE = "6E7A6570"
CARGO_VALIDATOR = "6F5823F0"
VALID_EXPECTED = {"priority": "HIGH", "tap": "ORDER", "long": "SELECT"}
INVALID_EXPECTED = {"priority": "LOW", "tap": "SELECT", "long": "ORDER"}
OBSERVED = {"priority": "HIGH", "tap": "ORDER", "long": "SELECT"}
VALID_ROWS = {"A", "C"}
INVALID_ROWS = {"B", "D"}

# Captured source identity from sel[tap-pre], not from the unit class.  The
# class field is a per-object identifier and cannot stand in for the rawcode.
CAPTURED = {
    "A": {
        "source": "64DC3394",
        "cls": "0000A0EF",
        "flags": "00001240",
        "mask": "00000646",
        "unit_answer": 0x00,
        "unit_flag": 0,
        "selection_result": 0xDC,
    },
    "B": {
        "source": "64DC1804",
        "cls": "00009FE7",
        "flags": "00001001",
        "mask": "00000646",
        "unit_answer": 0xDC,
        "unit_flag": 1,
        "selection_result": 0xDC,
    },
    "C": {
        "source": "64DC70D4",
        "cls": "0000A417",
        "flags": "00000201",
        "mask": "00149646",
        "unit_answer": 0x00,
        "unit_flag": 0,
        "selection_result": 0xDC,
    },
    "D": {
        "source": "64DB6354",
        "cls": "00009802",
        "flags": "00011201",
        "mask": "00200606",
        "unit_answer": 0xDC,
        "unit_flag": 1,
        "selection_result": 0x00,
    },
}


def _load_manifests() -> list[dict]:
    paths = sorted(REG_DIR.glob(REGRESSION_GLOB))
    if len(paths) != 4:
        raise base.FixtureError(
            f"expected four captured airship boarding rows, found "
            f"{len(paths)} under {REG_DIR}")
    manifests = [base._load_manifest(path) for path in paths]
    ids = [item["id"] for item in manifests]
    if len(ids) != len(set(ids)):
        raise base.FixtureError("duplicate airship regression id")
    rows = [item["provenance"].get("row") for item in manifests]
    if sorted(rows) != ["A", "B", "C", "D"]:
        raise base.FixtureError(
            f"airship regression rows are {rows}, want exactly A, B, C, D")
    return manifests


def _check_source_lines(manifest: dict, lines: list[str]) -> None:
    """Require the excerpt to be the exact claimed source-trace block."""
    prov = manifest["provenance"]
    listed = prov.get("source_lines", [])
    if len(listed) != len(lines):
        raise base.FixtureError(
            f"{manifest['id']}: source_lines has {len(listed)} entries "
            f"for a {len(lines)}-line excerpt")
    source_path = base.ROOT / prov["source_trace"]
    if not source_path.is_file():
        return
    source = source_path.read_text(encoding="utf-8",
                                   errors="replace").splitlines()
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


def _one(lines: list[str], needle: str, manifest: dict) -> str:
    matches = [line for line in lines if needle in line]
    if len(matches) != 1:
        raise base.FixtureError(
            f"{manifest['id']}: excerpt must contain exactly one "
            f"{needle!r} line, got {len(matches)}")
    return matches[0]


def _check_selection_line(manifest: dict, row: dict, lines: list[str]) -> None:
    """Pin the selected source rawcode, class and unit flags."""
    primary = base._kv(_one(lines, "sel[tap-pre] primary_unit=", manifest))
    active = base._kv(_one(lines, "sel[tap-pre] active=", manifest))
    if (primary.get("primary_unit") != row["source"]
            or primary.get("primary_selected") != row["source"]
            or active.get("count") != "1"
            or active.get("first") != row["source"]):
        raise base.FixtureError(
            f"{manifest['id']}: selected source is not the captured "
            f"{row['source']}")

    unit_line = _one(lines, "sel[tap-pre] unit[", manifest)
    match = re.search(
        r"unit\[0\]=([0-9A-F]+) node=([0-9A-F]+) cls=([0-9A-F]+) "
        r"owner=([0-9]+) flags=([0-9A-F]+) can=([0-9]+)", unit_line)
    if not match:
        raise base.FixtureError(
            f"{manifest['id']}: selected unit line is not parseable: "
            + unit_line)
    source, _node, cls, owner, flags, can = match.groups()
    if (source != row["source"] or cls != row["cls"]
            or flags != row["flags"] or owner != "0" or can != "1"):
        raise base.FixtureError(
            f"{manifest['id']}: selected unit facts changed "
            f"(source={source}, cls={cls}, flags={flags}, owner={owner}, "
            f"can={can})")


def _check_capacity_line(manifest: dict, row: dict, lines: list[str]) -> str:
    fields = base._kv(_one(lines, "capacity answer", manifest))
    if fields.get("validator") != CARGO_VALIDATOR:
        raise base.FixtureError(
            f"{manifest['id']}: capacity line is not the named Cargo Hold "
            f"validator {CARGO_VALIDATOR}")
    if fields.get("source") != row["source"] or not fields.get("target"):
        raise base.FixtureError(
            f"{manifest['id']}: capacity line has the wrong source/target")
    if (fields.get("raw") != "000000DD"
            or fields.get("slot_ret") != "000000DD"
            or fields.get("slot_out") != "FFFFFFFF"
            or fields.get("slot_queried") != "1"
            or fields.get("source_gate") != "1/00000000"
            or fields.get("source_flags") != "00000000/00000000"
            or fields.get("source_mask") != row["mask"]):
        raise base.FixtureError(
            f"{manifest['id']}: capacity facts are not the captured "
            f"empty hold for source {row['source']}: " + fields.__repr__())
    return fields.get("answer", "")


def _check_target_native(manifest: dict, row: dict, lines: list[str],
                         capacity_answer: str) -> None:
    fields = base._kv(_one(lines, "target-native", manifest))
    expect = {
        "selection_result": f"{row['selection_result']:08X}",
        "unit_status": "1",
        "unit_answer": f"{row['unit_answer']:08X}",
        "unit_flag": str(row["unit_flag"]),
        "descriptor_status": "1",
        "descriptor_answer": "000000DC",
        "cargo_status": "1",
        "cargo_answer": "00000000",
        "cargo_raw": "000000DD",
        "cargo_slot_ret": "000000DD",
        "cargo_slot_out": "FFFFFFFF",
        "cargo_slot_queried": "1",
        "cargo_source_gate": "1/00000000",
    }
    for key, want in expect.items():
        if fields.get(key) != want:
            raise base.FixtureError(
                f"{manifest['id']}: target-native {key}={fields.get(key)!r}, "
                f"want {want!r}")
    if capacity_answer != "00000000":
        raise base.FixtureError(
            f"{manifest['id']}: capacity answer is {capacity_answer!r}, "
            "want the captured mapped accept 00000000")


def _check_decision(manifest: dict, row: dict, lines: list[str]) -> None:
    fields = base._kv(_one(lines, "smart decision", manifest))
    expect = {
        "selection_verdict": "0",
        "result": f"{row['selection_result']:08X}",
        "unit_status": "1",
        "unit_answer": f"{row['unit_answer']:08X}",
        "descriptor_status": "1",
        "descriptor_answer": "000000DC",
        "cargo_status": "1",
        "cargo_answer": "00000000",
        "cargo_raw": "000000DD",
        "cargo_slot_ret": "000000DD",
        "cargo_slot_out": "FFFFFFFF",
        "cargo_slot_queried": "1",
        "cargo_source_gate": "1/00000000",
        "target_verdict": "2",
        "priority": "high",
        "reason": "target-action",
        "tap": "3",
        "long": "1",
    }
    for key, want in expect.items():
        if fields.get(key) != want:
            raise base.FixtureError(
                f"{manifest['id']}: smart decision {key}={fields.get(key)!r}, "
                f"want the captured over-permissive {want!r}")


def _check_target_line(manifest: dict, lines: list[str]) -> None:
    fields = base._kv(_one(lines, "tap target object=", manifest))
    if (fields.get("is_unit") != "1"
            or fields.get("target_type") != AIRSHIP_TYPE
            or fields.get("target_controlled") != "1"
            or fields.get("controlled") != "1"
            or fields.get("field_target") != "3"
            or fields.get("priority") != "high"
            or fields.get("action") != "3"):
        raise base.FixtureError(
            f"{manifest['id']}: tap target is not the captured controlled "
            f"airship ordering event: " + fields.__repr__())


def _check_excerpt(manifest: dict) -> None:
    prov = manifest["provenance"]
    evidence = manifest["evidence"]
    row_letter = prov.get("row")
    if row_letter not in CAPTURED:
        raise base.FixtureError(
            f"{manifest['id']}: provenance row {row_letter!r} is not A-D")
    row = CAPTURED[row_letter]
    expected = VALID_EXPECTED if row_letter in VALID_ROWS else INVALID_EXPECTED
    if prov.get("kind") != "device" or not prov.get("complete"):
        raise base.FixtureError(
            f"{manifest['id']}: airship regression must be complete device "
            "evidence")
    if manifest["expected"] != expected or manifest.get("observed") != OBSERVED:
        raise base.FixtureError(
            f"{manifest['id']}: expected/observed contract is not "
            f"{expected} with the captured {OBSERVED}")

    text = (base.TRACE_DIR / prov["trace_excerpt"]).read_text(
        encoding="utf-8")
    lines = text.splitlines()
    _check_source_lines(manifest, lines)

    if prov.get("selected_source") != row["source"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_source "
            f"{prov.get('selected_source')!r} is not {row['source']!r}")
    if prov.get("selected_unit_cls") != row["cls"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_unit_cls "
            f"{prov.get('selected_unit_cls')!r} is not {row['cls']!r}")
    if prov.get("selected_unit_flags") != row["flags"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_unit_flags "
            f"{prov.get('selected_unit_flags')!r} is not {row['flags']!r}")
    if prov.get("source_mask") != row["mask"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance source_mask "
            f"{prov.get('source_mask')!r} is not {row['mask']!r}")

    _check_selection_line(manifest, row, lines)
    capacity_answer = _check_capacity_line(manifest, row, lines)
    _check_target_native(manifest, row, lines, capacity_answer)

    ability_id = base._kv(_one(lines, "capacity answer", manifest)).get(
        "ability")
    ability = [line for line in lines if "cargo ability=" in line
               and f"ability={ability_id}" in line]
    if (len(ability) != 1 or f"validator={CARGO_VALIDATOR}" not in ability[0]
            or "known=1" not in ability[0]):
        raise base.FixtureError(
            f"{manifest['id']}: excerpt has no known Cargo Hold ability "
            f"{ability_id} with validator {CARGO_VALIDATOR}")

    _check_decision(manifest, row, lines)
    _check_target_line(manifest, lines)

    if (evidence.get("target_type") != int(AIRSHIP_TYPE, 16)
            or evidence.get("target_kind") != "UNIT"
            or evidence.get("cargo_class") != "HOLD"
            or evidence.get("cargo_answer") != 0
            or evidence.get("cargo_raw") != 0xDD
            or evidence.get("cargo_slot_ret") != 0xDD
            or evidence.get("cargo_slot_out") != 0xFFFFFFFF
            or evidence.get("cargo_slot_queried") != 1
            or evidence.get("cargo_source_gate_known") != 1
            or evidence.get("cargo_source_gate_answer") != 0
            or evidence.get("unit_answer") != row["unit_answer"]
            or evidence.get("unit_flag") != row["unit_flag"]
            or evidence.get("selection_result") != row["selection_result"]):
        raise base.FixtureError(
            f"{manifest['id']}: evidence is not the captured empty-hold "
            "Cargo shape for this selected source")


def build() -> str:
    manifests = _load_manifests()
    sources = set()
    answers = set()
    valid = 0
    invalid = 0
    for manifest in manifests:
        prov = manifest["provenance"]
        row = CAPTURED[prov["row"]]
        base._check_trace(manifest)
        base._check_trace_facts(manifest)
        base._check_required(manifest)
        _check_excerpt(manifest)
        sources.add(prov["selected_source"])
        answers.add(manifest["evidence"]["unit_answer"])
        if prov["row"] in VALID_ROWS:
            valid += 1
        else:
            invalid += 1
    if sources != {row["source"] for row in CAPTURED.values()}:
        raise base.FixtureError(
            f"airship boarding rows cover sources {sorted(sources)}, want "
            f"{sorted(row['source'] for row in CAPTURED.values())}")
    if answers != {0xDC, 0}:
        raise base.FixtureError(
            f"airship boarding rows cover unit answers {sorted(answers)}, "
            "want both 0xDC and 0")
    if valid != 2 or invalid != 2:
        raise base.FixtureError(
            f"airship boarding rows cover {valid} valid and {invalid} "
            "invalid sources, want two of each")
    return base._render(manifests)


def main() -> int:
    try:
        rendered = build()
    except base.FixtureError as exc:
        print(f"dt_live_airship_fixture: {exc}", file=sys.stderr)
        return 1
    OUT.parent.mkdir(parents=True, exist_ok=True)
    if OUT.is_file() and OUT.read_text(encoding="utf-8") == rendered:
        print(f"dt_live_airship_fixture: unchanged {OUT}")
        return 0
    OUT.write_text(rendered, encoding="utf-8")
    print(f"dt_live_airship_fixture: wrote {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

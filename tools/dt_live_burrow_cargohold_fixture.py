#!/usr/bin/env python3
"""Generate the live Cargo-Hold Orc-Burrow regression fixture.

The 2026-12-02 debug trace at
``build/device_dt_trace_burrow_20261202.txt`` contains two taps on the same
Orc Burrow (``otrb``) while five and then four peons are selected.  The
Burrow's real Cargo Hold validator ``6F5823F0`` returns the empty-hold shape
``raw=0xDD``, ``slot_ret=0xDD``, ``slot_out=-1`` with a queried zero source
gate.  The target's ``+0x260`` unit query answers 0xDD for this source.

The installed airship-source gate treated any nonzero ``unit_answer`` as a
refused source and therefore turned these valid Burrow loads into
LOW/SELECT/ORDER.  The required contract is HIGH/ORDER/SELECT: a short tap
loads the selected peons, a long tap selects the Burrow.

The fixture pins both taps independently: selected unit identities, classes,
flags and nodes, the Cargo Hold ability and source mask, the exact target
type, the captured native answers, and the installed build's observed
LOW/SELECT/ORDER decision.  The test keeps that observation as evidence and
requires the corrected HIGH/ORDER/SELECT contract.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import dt_action_fixture as base  # noqa: E402

REG_DIR = ROOT / "tests" / "device_gestures" / "regressions"
REGRESSION_GLOB = "burrow_peon_cargohold_tap*_20261202.json"
OUT = ROOT / "build" / "host" / "dt_live_burrow_cargohold_fixture.h"

BURROW_TYPE = "6F747262"
CARGO_VALIDATOR = "6F5823F0"
TARGET = "4032D4A4"
EXPECTED = {"priority": "HIGH", "tap": "ORDER", "long": "SELECT"}
OBSERVED = {"priority": "LOW", "tap": "SELECT", "long": "ORDER"}

# Captured selection identity for each tap.  The two taps deliberately use
# different selection counts; both must produce the same load contract.
CAPTURED = {
    "tap5": {
        "source": "40333CC4",
        "count": 5,
        "flags": "00000201",
        "sources": ["40333CC4", "40333FD4", "403342E4", "403345F4", "40334904"],
        "classes": ["0000A418", "0000A42E", "0000A444", "0000A45A", "0000A470"],
        "nodes": ["425102B8", "42510288", "42510168", "42510138", "42510108"],
        "excerpt": "traces/burrow_peon_cargohold_tap5_20261202.txt",
        "source_lines": [2581, 2582, 2583, 2584, 2585, 2586, 2587,
                         2589, 2620, 2621, 2624, 2625, 2626, 2627],
        "ability": "63B00094",
        "mask": "00149646",
    },
    "tap4": {
        "source": "40333CC4",
        "count": 4,
        "flags": "00000201",
        "sources": ["40333CC4", "40333FD4", "403342E4", "40334904"],
        "classes": ["0000A418", "0000A42E", "0000A444", "0000A470"],
        "nodes": ["42510150", "425100D8", "425100C0", "425100A8"],
        "excerpt": "traces/burrow_peon_cargohold_tap4_20261202.txt",
        "source_lines": [3251, 3252, 3253, 3254, 3255, 3256, 3258,
                         3288, 3289, 3292, 3293, 3294, 3295],
        "ability": "63B00094",
        "mask": "00149646",
    },
}


def _load_manifests() -> list[dict]:
    paths = sorted(REG_DIR.glob(REGRESSION_GLOB))
    if len(paths) != len(CAPTURED):
        raise base.FixtureError(
            f"expected {len(CAPTURED)} captured Burrow taps, found "
            f"{len(paths)} under {REG_DIR}")
    manifests = [base._load_manifest(path) for path in paths]
    rows = [item["provenance"].get("row") for item in manifests]
    if sorted(rows) != sorted(CAPTURED):
        raise base.FixtureError(
            f"Burrow regression rows are {rows}, want exactly "
            f"{sorted(CAPTURED)}")
    return manifests


def _one(lines: list[str], needle: str, manifest: dict) -> str:
    matches = [line for line in lines if needle in line]
    if len(matches) != 1:
        raise base.FixtureError(
            f"{manifest['id']}: excerpt must contain exactly one "
            f"{needle!r} line, got {len(matches)}")
    return matches[0]


def _check_source_lines(manifest: dict, lines: list[str]) -> None:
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


def _check_selection(manifest: dict, row: dict, lines: list[str]) -> None:
    primary = base._kv(_one(lines, "sel[tap-pre] primary_unit=", manifest))
    if (primary.get("primary_unit") != row["source"]
            or primary.get("primary_selected") != row["source"]):
        raise base.FixtureError(
            f"{manifest['id']}: primary unit is not {row['source']}")

    active = base._kv(_one(lines, "sel[tap-pre] active=", manifest))
    if (active.get("count") != str(row["count"])
            or active.get("first") != row["source"]):
        raise base.FixtureError(
            f"{manifest['id']}: selected count/first is not "
            f"{row['count']}/{row['source']}")

    units = []
    for line in lines:
        if "sel[tap-pre] unit[" not in line:
            continue
        match = re.search(
            r"unit\[(\d+)\]=([0-9A-F]+) node=([0-9A-F]+) "
            r"cls=([0-9A-F]+) owner=([0-9]+) flags=([0-9A-F]+) "
            r"can=([0-9]+)", line)
        if not match:
            raise base.FixtureError(
                f"{manifest['id']}: selected unit line is not parseable: "
                + line)
        units.append(match.groups())

    if len(units) != row["count"]:
        raise base.FixtureError(
            f"{manifest['id']}: excerpt has {len(units)} unit lines, want "
            f"{row['count']}")
    for index, (got_index, source, node, cls, owner, flags, can) in enumerate(
            units):
        if (int(got_index) != index
                or source != row["sources"][index]
                or node != row["nodes"][index]
                or cls != row["classes"][index]
                or owner != "0"
                or flags != row["flags"]
                or can != "1"):
            raise base.FixtureError(
                f"{manifest['id']}: selected unit[{index}] changed "
                f"(source={source}, node={node}, cls={cls}, owner={owner}, "
                f"flags={flags}, can={can})")

    controlled = base._kv(_one(lines, "controlled selection=", manifest))
    if (controlled.get("primary") != row["source"]
            or controlled.get("owner") != "0"
            or controlled.get("native_controllable") != "1"
            or controlled.get("can_order") != "1"
            or controlled.get("count") != str(row["count"])):
        raise base.FixtureError(
            f"{manifest['id']}: controlled selection is not the captured "
            f"{row['count']}-peon selection")


def _check_capacity(manifest: dict, row: dict, lines: list[str]) -> None:
    fields = base._kv(_one(lines, "capacity answer", manifest))
    expect = {
        "ability": row["ability"],
        "validator": CARGO_VALIDATOR,
        "source": row["source"],
        "target": TARGET,
        "answer": "00000000",
        "raw": "000000DD",
        "slot_ret": "000000DD",
        "slot_out": "FFFFFFFF",
        "slot_queried": "1",
        "source_gate": "1/00000000",
        "source_flags": "00000000/00000000",
        "source_mask": row["mask"],
    }
    for key, want in expect.items():
        if fields.get(key) != want:
            raise base.FixtureError(
                f"{manifest['id']}: capacity {key}={fields.get(key)!r}, "
                f"want {want!r}")
    ability_line = _one(
        lines, f"cargo ability={row['ability']}", manifest)
    if (f"validator={CARGO_VALIDATOR}" not in ability_line
            or "known=1" not in ability_line):
        raise base.FixtureError(
            f"{manifest['id']}: ability {row['ability']} is not the known "
            f"Cargo Hold validator")


def _check_target_native(manifest: dict, lines: list[str]) -> None:
    fields = base._kv(_one(lines, "target-native", manifest))
    expect = {
        "target": TARGET,
        "source": "40333CC4",
        "selection_result": "000000DC",
        "unit_status": "1",
        "unit_answer": "000000DD",
        "unit_flag": "0",
        "descriptor_status": "1",
        "descriptor_answer": "000000DD",
        "cargo_status": "1",
        "cargo_answer": "00000000",
        "cargo_raw": "000000DD",
        "cargo_slot_ret": "000000DD",
        "cargo_slot_out": "FFFFFFFF",
        "cargo_slot_queried": "1",
        "cargo_source_gate": "1/00000000",
        "replenish_status": "0",
        "replenish_answer": "FFFFFFFF",
    }
    for key, want in expect.items():
        if fields.get(key) != want:
            raise base.FixtureError(
                f"{manifest['id']}: target-native {key}={fields.get(key)!r}, "
                f"want {want!r}")


def _check_decision(manifest: dict, lines: list[str]) -> None:
    fields = base._kv(_one(lines, "smart decision", manifest))
    expect = {
        "primary": "40333CC4",
        "target": TARGET,
        "selection_verdict": "0",
        "result": "000000DC",
        # The 2026-12-02 trace predates removal of the health demotion
        # fields.  They are intentionally not required: current builds omit
        # target_repairable/target_damage_known/target_damaged.
        "unit_status": "1",
        "unit_answer": "000000DD",
        "descriptor_status": "1",
        "descriptor_answer": "000000DD",
        "cargo_status": "1",
        "cargo_answer": "00000000",
        "cargo_raw": "000000DD",
        "cargo_slot_ret": "000000DD",
        "cargo_slot_out": "FFFFFFFF",
        "cargo_slot_queried": "1",
        "cargo_source_gate": "1/00000000",
        "target_verdict": "0",
        "priority": "low",
        "reason": "low-order",
        "tap": "1",
        "long": "3",
    }
    for key, want in expect.items():
        if fields.get(key) != want:
            raise base.FixtureError(
                f"{manifest['id']}: smart decision {key}={fields.get(key)!r}, "
                f"want the captured {want!r}")


def _check_target(manifest: dict, lines: list[str]) -> None:
    fields = base._kv(_one(lines, "tap target object=", manifest))
    expect = {
        "object": TARGET,
        "unit": TARGET,
        "is_unit": "1",
        "target_type": BURROW_TYPE,
        "target_controlled": "1",
        "controlled": "1",
        "field_target": "3",
        "priority": "low",
        "reason": "low-order",
        "action": "1",
    }
    for key, want in expect.items():
        if fields.get(key) != want:
            raise base.FixtureError(
                f"{manifest['id']}: tap target {key}={fields.get(key)!r}, "
                f"want {want!r}")

    map_tap = base._kv(_one(lines, "map-tap", manifest))
    if (map_tap.get("object") != TARGET
            or map_tap.get("type") != BURROW_TYPE
            or map_tap.get("action") != "1"
            or map_tap.get("priority") != "low"):
        raise base.FixtureError(
            f"{manifest['id']}: map-tap is not the captured Burrow select "
            f"event")


def _check_excerpt(manifest: dict) -> None:
    prov = manifest["provenance"]
    row_id = prov.get("row")
    if row_id not in CAPTURED:
        raise base.FixtureError(
            f"{manifest['id']}: provenance row {row_id!r} is not tap4/tap5")
    row = CAPTURED[row_id]
    if prov.get("kind") != "device" or not prov.get("complete"):
        raise base.FixtureError(
            f"{manifest['id']}: Burrow regression must be complete device "
            "evidence")
    if manifest["expected"] != EXPECTED or manifest.get("observed") != OBSERVED:
        raise base.FixtureError(
            f"{manifest['id']}: expected/observed contract is not "
            f"{EXPECTED} with the captured {OBSERVED}")

    text = (base.TRACE_DIR / prov["trace_excerpt"]).read_text(
        encoding="utf-8")
    lines = text.splitlines()
    _check_source_lines(manifest, lines)

    if prov.get("selected_source") != row["source"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_source "
            f"{prov.get('selected_source')!r} is not {row['source']!r}")
    if prov.get("selected_count") != row["count"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_count "
            f"{prov.get('selected_count')!r} is not {row['count']!r}")
    if prov.get("selected_unit_flags") != row["flags"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_unit_flags "
            f"{prov.get('selected_unit_flags')!r} is not {row['flags']!r}")
    if prov.get("selected_unit_sources") != row["sources"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_unit_sources changed")
    if prov.get("selected_unit_classes") != row["classes"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_unit_classes changed")
    if prov.get("selected_unit_nodes") != row["nodes"]:
        raise base.FixtureError(
            f"{manifest['id']}: provenance selected_unit_nodes changed")
    if prov.get("target_rawcode") != BURROW_TYPE:
        raise base.FixtureError(
            f"{manifest['id']}: target rawcode is not {BURROW_TYPE}")
    if prov.get("cargo_ability") != row["ability"]:
        raise base.FixtureError(
            f"{manifest['id']}: cargo ability is not {row['ability']}")
    if prov.get("source_mask") != row["mask"]:
        raise base.FixtureError(
            f"{manifest['id']}: source mask is not {row['mask']}")

    _check_selection(manifest, row, lines)
    _check_capacity(manifest, row, lines)
    _check_target_native(manifest, lines)
    _check_decision(manifest, lines)
    _check_target(manifest, lines)

    evidence = manifest["evidence"]
    if (evidence.get("target_type") != int(BURROW_TYPE, 16)
            or evidence.get("target_kind") != "UNIT"
            or evidence.get("cargo_class") != "HOLD"
            or evidence.get("cargo_answer") != 0
            or evidence.get("cargo_raw") != 0xDD
            or evidence.get("cargo_slot_ret") != 0xDD
            or evidence.get("cargo_slot_out") != 0xFFFFFFFF
            or evidence.get("cargo_slot_queried") != 1
            or evidence.get("cargo_source_gate_known") != 1
            or evidence.get("cargo_source_gate_answer") != 0
            or evidence.get("unit_answer") != 0xDD
            or evidence.get("unit_flag") != 0
            or evidence.get("selection_result") != 0xDC):
        raise base.FixtureError(
            f"{manifest['id']}: evidence is not the captured empty Cargo "
            "Hold Burrow shape")


def build() -> str:
    manifests = _load_manifests()
    for manifest in manifests:
        base._check_trace(manifest)
        base._check_trace_facts(manifest)
        base._check_required(manifest)
        _check_excerpt(manifest)
    return base._render(manifests)


def main() -> int:
    try:
        rendered = build()
    except base.FixtureError as exc:
        print(f"dt_live_burrow_cargohold_fixture: {exc}", file=sys.stderr)
        return 1
    OUT.parent.mkdir(parents=True, exist_ok=True)
    if OUT.is_file() and OUT.read_text(encoding="utf-8") == rendered:
        print(f"dt_live_burrow_cargohold_fixture: unchanged {OUT}")
        return 0
    OUT.write_text(rendered, encoding="utf-8")
    print(f"dt_live_burrow_cargohold_fixture: wrote {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

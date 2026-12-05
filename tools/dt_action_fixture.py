#!/usr/bin/env python3
"""Build the tap/long-tap action-contract fixture from scenario manifests.

A scenario is either:

  * ``device`` - evidence copied from a captured ``dt_trace.txt`` excerpt;
  * ``policy`` - a pure table case with no device claim.

The generated C header is the only input to the action-contract test.  A
device scenario must carry a trace-excerpt hash and a source-trace hash.  The
scenario is not allowed to invent a native answer: every non-null evidence
field comes from the manifest and the manifest is checked against the trace
excerpt hash.

Identifiability is checked before the fixture is written.  Two complete
scenarios with different expected tap/long actions may not have the same
semantic evidence vector.  If they do, the correct outcome is a red test, not
a new hand-written fact.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCENARIO_DIR = ROOT / "tests" / "device_gestures" / "scenarios"
TRACE_DIR = ROOT / "tests" / "device_gestures"
OUT = ROOT / "build" / "host" / "dt_action_fixture.h"

PRIORITY = {
    "NONE": "WC3_DT_PRIORITY_NONE",
    "LOW": "WC3_DT_PRIORITY_LOW",
    "HIGH": "WC3_DT_PRIORITY_HIGH",
    "FALLBACK": "WC3_DT_PRIORITY_FALLBACK",
}
ACTION = {
    "NONE": "WC3_DT_ACTION_NONE",
    "SELECT": "WC3_DT_ACTION_NATIVE_LEFT",
    "RIGHT": "WC3_DT_ACTION_NATIVE_RIGHT",
    "ORDER": "WC3_DT_ACTION_SMART_ORDER",
    "GROUND": "WC3_DT_ACTION_ATTACK_MOVE",
}
SELECTION = {
    "LOW": "WC3_DT_SELECTION_LOW",
    "HIGH": "WC3_DT_SELECTION_HIGH",
    "FALLBACK": "WC3_DT_SELECTION_FALLBACK",
}
TARGET = {
    "NONE": "WC3_DT_FIELD_TARGET_NONE",
    "TERRAIN": "WC3_DT_FIELD_TARGET_TERRAIN",
    "OBJECT_INVALID": "WC3_DT_FIELD_TARGET_OBJECT_INVALID",
    "UNIT": "WC3_DT_FIELD_TARGET_UNIT",
}
STATUS = {
    "NOT_APPLICABLE": "WC3_DT_ADAPTER_NOT_APPLICABLE",
    "OK": "WC3_DT_ADAPTER_OK",
    "FAILED": "WC3_DT_ADAPTER_FAILED",
}
STATUS_FROM_TRACE = {str(i): name for i, name in enumerate(STATUS)}
CARGO_CLASS = {
    "UNKNOWN": "WC3_DT_CARGO_CLASS_UNKNOWN",
    "HOLD": "WC3_DT_CARGO_CLASS_HOLD",
    "OTHER": "WC3_DT_CARGO_CLASS_OTHER",
}
# The real Cargo Hold validator is 0x6F5823F0.  The 0x6F4965D0 address is
# CAbilityAttack's +0x2FC body; it is validation-only but is not Cargo
# evidence.  The class is derived from the captured ability line, not from the
# policy's old answer mapping.
CARGO_HOLD_VALIDATOR = "6F5823F0"
ATTACK_VALIDATOR = "6F4965D0"
SELECTION_FROM_TRACE = {
    "0": "LOW",
    "1": "HIGH",
    "2": "FALLBACK",
}
ACTION_FROM_TRACE = {
    "0": "NONE",
    "1": "SELECT",
    "2": "RIGHT",
    "3": "ORDER",
    "4": "GROUND",
}
TARGET_FROM_TRACE = {
    "none": "NONE",
    "terrain": "TERRAIN",
    "object_invalid": "OBJECT_INVALID",
    "unit": "UNIT",
}
TRACE_EVIDENCE_KEYS = (
    "controlled", "selection", "selection_result", "target_kind",
    "target_type", "unit_status", "unit_answer", "unit_flag",
    "descriptor_status", "descriptor_answer", "cargo_status",
    "cargo_answer", "cargo_class", "cargo_raw", "cargo_slot_ret",
    "cargo_slot_out", "cargo_slot_queried", "cargo_source_gate_known",
    "cargo_source_gate_answer", "replenish_status", "replenish_answer",
)
BASE_REQUIRED_TRACE_FACTS = (
    "controlled", "selection", "selection_result", "target_kind",
    "unit_status", "unit_answer", "descriptor_status", "descriptor_answer",
    "cargo_status", "cargo_answer",
)
# cargo_answer is the policy's mapped output, not a device fact.  Including
# it would let the same raw/slot evidence look different merely because an
# older policy mapped it differently, which hides real identifiability
# collisions.  Compare only the facts the device reported.
SEMANTIC_FACTS = (
    "controlled", "selection", "selection_result", "target_kind",
    "target_type", "unit_status", "unit_answer", "unit_flag",
    "descriptor_status", "descriptor_answer", "cargo_status",
    "cargo_class", "cargo_raw", "cargo_slot_ret", "cargo_slot_out",
    "cargo_slot_queried", "cargo_source_gate_known",
    "cargo_source_gate_answer", "replenish_status", "replenish_answer",
)


class FixtureError(RuntimeError):
    pass


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _c_string(value: str) -> str:
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def _u32(value: object, field: str) -> str:
    if value is None:
        return "UINT32_MAX"
    if not isinstance(value, int) or value < 0 or value > 0xFFFFFFFF:
        raise FixtureError(f"{field}: expected uint32 or null, got {value!r}")
    return f"0x{value:08X}u"


def _enum(value: object, table: dict[str, str], field: str) -> str:
    if not isinstance(value, str) or value not in table:
        raise FixtureError(f"{field}: expected one of {sorted(table)}, got {value!r}")
    return table[value]


def _load_manifest(path: Path) -> dict:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise FixtureError(f"{path}: {exc}") from exc
    if data.get("schema") != "wc3.dt.action_scenario.v1":
        raise FixtureError(f"{path}: unsupported schema {data.get('schema')!r}")
    for key in ("id", "expected", "provenance", "evidence"):
        if key not in data:
            raise FixtureError(f"{path}: missing {key}")
    return data


def _check_trace(manifest: dict) -> None:
    prov = manifest["provenance"]
    if prov.get("complete"):
        for key in ("source_trace", "source_sha256", "app_sha256"):
            if not prov.get(key):
                raise FixtureError(
                    f"{manifest['id']}: complete device scenario has no {key}")
        if not re.fullmatch(r"[0-9a-f]{64}", str(prov["app_sha256"])):
            raise FixtureError(
                f"{manifest['id']}: app_sha256 is not a lowercase SHA-256")
    excerpt = prov.get("trace_excerpt")
    if not excerpt:
        raise FixtureError(f"{manifest['id']}: device scenario has no trace excerpt")
    trace = TRACE_DIR / excerpt
    if not trace.is_file():
        raise FixtureError(f"{manifest['id']}: missing trace excerpt {trace}")
    expected = prov.get("trace_excerpt_sha256")
    actual = _sha256(trace)
    if expected != actual:
        raise FixtureError(
            f"{manifest['id']}: trace excerpt hash mismatch\n"
            f"  manifest {expected}\n  actual   {actual}")

    source_name = prov.get("source_trace")
    source_sha = prov.get("source_sha256")
    if source_name and source_sha:
        source = ROOT / source_name
        if source.is_file() and _sha256(source) != source_sha:
            raise FixtureError(
                f"{manifest['id']}: source trace hash mismatch for {source_name}")


def _kv(line: str) -> dict[str, str]:
    return dict(re.findall(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s]+)", line))


def _int(value: str, field: str) -> int:
    try:
        return int(value, 16)
    except ValueError as exc:
        raise FixtureError(f"trace field {field}: invalid integer {value!r}") from exc


def _parse_source_gate(value: str, facts: dict[str, object]) -> None:
    """Parse the ``known/answer`` source-gate field from the device log."""
    try:
        known_text, answer_text = value.split("/", 1)
        known = int(known_text, 10)
        answer = int(answer_text, 16)
    except ValueError as exc:
        raise FixtureError(
            f"trace field source_gate: invalid known/answer {value!r}") from exc
    if known not in (0, 1):
        raise FixtureError(
            f"trace field source_gate: known must be 0 or 1, got {known}")
    facts["cargo_source_gate_known"] = known
    facts["cargo_source_gate_answer"] = answer


def _parse_trace(manifest: dict) -> dict[str, object]:
    prov = manifest["provenance"]
    trace = TRACE_DIR / prov["trace_excerpt"]
    facts: dict[str, object] = {}
    for line in trace.read_text(encoding="utf-8").splitlines():
        if line.startswith("#"):
            continue
        fields = _kv(line)

        if "capacity answer" in line:
            if "answer" in fields:
                facts["capacity_answer"] = _int(fields["answer"], "answer")
            if "raw" in fields:
                facts["cargo_raw"] = _int(fields["raw"], "raw")
            if "slot_out" in fields:
                facts["cargo_slot_out"] = _int(fields["slot_out"], "slot_out")
                facts["cargo_slot_queried"] = 1
            elif "slot" in fields:
                # Older trace format logged the slot out-argument alone.
                facts["cargo_slot_out"] = _int(fields["slot"], "slot")
                facts["cargo_slot_queried"] = 1
            if "slot_ret" in fields:
                facts["cargo_slot_ret"] = _int(fields["slot_ret"], "slot_ret")
            if "slot_queried" in fields:
                facts["cargo_slot_queried"] = _int(fields["slot_queried"],
                                                   "slot_queried")
            if "source_gate" in fields:
                _parse_source_gate(fields["source_gate"], facts)

        # The smart-decision line repeats the target answers but not the
        # selected unit flag.  The target-native line is the only captured
        # place that records it, so keep that fact for the source-validity
        # checks that distinguish a real boarding source from a refusal.
        # It also carries the named Replenish status when that adapter ran;
        # keep those facts available to live regressions that need them.
        if "target-native" in line:
            if "unit_flag" in fields:
                facts["unit_flag"] = _int(fields["unit_flag"], "unit_flag")
            for key in ("replenish_status", "replenish_answer"):
                if key not in fields:
                    continue
                if key == "replenish_status":
                    value = str(_int(fields[key], key))
                    if value not in STATUS_FROM_TRACE:
                        raise FixtureError(f"unknown {key} {value}")
                    facts[key] = STATUS_FROM_TRACE[value]
                else:
                    facts[key] = _int(fields[key], key)

        if "cargo ability=" in line:
            validator = fields.get("validator", "").upper()
            # The Moon Well's named Replenish wrapper.  The adapter only uses
            # its presence; the +0x260 answer below is the actual decision.
            if validator == "6F6261F0":
                facts["replenish_status"] = "OK"
            # Ability class, not the old policy's cargo answer.  Cargo Hold
            # wins if both classes appear in one excerpt; an Attack line on
            # its own is a negative class fact.
            if validator == CARGO_HOLD_VALIDATOR:
                facts["cargo_class"] = "HOLD"
            elif (validator == ATTACK_VALIDATOR and
                  facts.get("cargo_class") != "HOLD"):
                facts["cargo_class"] = "OTHER"

        if "smart decision" in line:
            if "result" in fields:
                facts["selection_result"] = _int(fields["result"], "result")
            if "selection_verdict" in fields:
                key = str(_int(fields["selection_verdict"], "selection_verdict"))
                if key not in SELECTION_FROM_TRACE:
                    raise FixtureError(f"unknown selection_verdict {key}")
                facts["selection"] = SELECTION_FROM_TRACE[key]
            for key in ("unit_status", "descriptor_status", "cargo_status",
                        "replenish_status"):
                if key in fields:
                    value = str(_int(fields[key], key))
                    if value not in STATUS_FROM_TRACE:
                        raise FixtureError(f"unknown {key} {value}")
                    facts[key] = STATUS_FROM_TRACE[value]
            for key in ("unit_answer", "unit_flag", "descriptor_answer",
                        "cargo_answer", "replenish_answer"):
                if key in fields:
                    facts[key] = _int(fields[key], key)
            if "cargo_source_gate" in fields:
                _parse_source_gate(fields["cargo_source_gate"], facts)
            if "priority" in fields:
                facts["observed_priority"] = fields["priority"].upper()
            for trace_key, action_key in (("tap", "observed_tap"),
                                          ("long", "observed_long")):
                if trace_key in fields:
                    value = str(_int(fields[trace_key], trace_key))
                    if value not in ACTION_FROM_TRACE:
                        raise FixtureError(f"unknown {trace_key} action {value}")
                    facts[action_key] = ACTION_FROM_TRACE[value]

        if "tap target kind=" in line or "long-tap-ready target kind=" in line:
            match = re.search(r"kind=([A-Za-z_]+)", line)
            if match:
                raw_kind = match.group(1).lower()
                if raw_kind not in TARGET_FROM_TRACE:
                    raise FixtureError(f"unknown target kind {raw_kind!r}")
                facts["target_kind"] = TARGET_FROM_TRACE[raw_kind]
            if "type" in fields:
                facts["target_type"] = _int(fields["type"], "type")
            if "controlled" in fields:
                facts["controlled"] = _int(fields["controlled"], "controlled")

        if "tap target object=" in line:
            if fields.get("is_unit") == "1":
                facts["target_kind"] = "UNIT"
            if "target_type" in fields:
                facts["target_type"] = _int(fields["target_type"], "target_type")
            if "controlled" in fields:
                facts["controlled"] = _int(fields["controlled"], "controlled")

        if "controlled selection" in line:
            facts["controlled"] = 1

    # The named Replenish adapter does not issue a second query: the target's
    # +0x260 query already ran the same ability wrapper, so its captured unit
    # answer is the adapter answer.  Derive it only when the trace proves the
    # named validator is present.  A new trace may carry an explicit
    # replenish_answer field; that always wins.
    if (facts.get("replenish_status") == "OK"
            and "replenish_answer" not in facts
            and "unit_answer" in facts):
        facts["replenish_answer"] = facts["unit_answer"]
    return facts


def _check_trace_facts(manifest: dict) -> None:
    facts = _parse_trace(manifest)
    evidence = manifest["evidence"]
    prov = manifest["provenance"]
    if prov.get("complete"):
        required = list(BASE_REQUIRED_TRACE_FACTS)
        required.extend(prov.get("required_facts", []))
        missing = [key for key in required if key not in facts]
        if missing:
            raise FixtureError(
                f"{manifest['id']}: complete scenario lacks trace facts: "
                + ", ".join(missing))
    for key in TRACE_EVIDENCE_KEYS:
        if key not in facts:
            continue
        manifest_value = evidence.get(key)
        if manifest_value is None:
            continue
        if facts[key] != manifest_value:
            raise FixtureError(
                f"{manifest['id']}: {key} disagrees with trace: "
                f"manifest={manifest_value!r} trace={facts[key]!r}")
    if ("capacity_answer" in facts and evidence.get("cargo_answer") is not None
            and facts["capacity_answer"] != evidence["cargo_answer"]):
        raise FixtureError(
            f"{manifest['id']}: capacity answer disagrees with cargo_answer: "
            f"capacity={facts['capacity_answer']!r} "
            f"cargo={evidence['cargo_answer']!r}")
    observed = manifest.get("observed")
    if observed:
        for key in ("priority", "tap", "long"):
            trace_value = facts.get("observed_" + key)
            if trace_value != observed.get(key):
                raise FixtureError(
                    f"{manifest['id']}: observed {key} disagrees with trace: "
                    f"manifest={observed.get(key)!r} trace={trace_value!r}")


def _check_required(manifest: dict) -> None:
    prov = manifest["provenance"]
    evidence = manifest["evidence"]
    if not prov.get("complete"):
        return
    missing = [key for key in prov.get("required_facts", [])
               if evidence.get(key) is None]
    if missing:
        raise FixtureError(
            f"{manifest['id']}: complete scenario is missing required facts: "
            + ", ".join(missing))
    # L_6F496B80 has two accept shapes.  A real selected slot returns raw=0,
    # slot_ret=0 and writes 0 or 1 through the out pointer.  An empty cargo
    # list returns raw=0xDD with the out pointer untouched at -1; the same
    # 0xDD/-1 shape is also produced by L_6F4968E0's source-gate early
    # refusal, so the empty-list accept is provable only when the source gate
    # was queried and answered zero.  Full transports return 0x36/-1 or
    # 0xBC/-1 and are refusals.
    if evidence.get("cargo_raw") == 0:
        ret = evidence.get("cargo_slot_ret")
        out = evidence.get("cargo_slot_out")
        checked_accept = (
            bool(evidence.get("cargo_slot_queried"))
            and ret == 0
            and out in (0, 1)
        )
        if not checked_accept:
            expected = manifest["expected"]
            if (expected.get("priority") != "LOW"
                    or expected.get("tap") != "SELECT"
                    or expected.get("long") != "ORDER"):
                raise FixtureError(
                    f"{manifest['id']}: complete raw-zero cargo scenario has "
                    f"no queried selected-slot accept "
                    f"(queried={evidence.get('cargo_slot_queried')!r}, "
                    f"ret={ret!r}, out={out!r}); only raw=0, slot_ret=0, "
                    "slot_out=0-or-1 is accepted, so this evidence can only "
                    "support LOW/SELECT/ORDER, not "
                    f"{expected.get('priority')}/{expected.get('tap')}/"
                    f"{expected.get('long')}; capture a live selected-slot "
                    "result or mark the row lifted/synthetic/blocked")

    if evidence.get("cargo_raw") == 0xDD:
        ret = evidence.get("cargo_slot_ret")
        out = evidence.get("cargo_slot_out")
        empty_accept = (
            bool(evidence.get("cargo_slot_queried"))
            and ret == 0xDD
            and out == 0xFFFFFFFF
            and evidence.get("cargo_source_gate_known") == 1
            and evidence.get("cargo_source_gate_answer") == 0
        )
        if not empty_accept:
            expected = manifest["expected"]
            if (expected.get("priority") != "LOW"
                    or expected.get("tap") != "SELECT"
                    or expected.get("long") != "ORDER"):
                raise FixtureError(
                    f"{manifest['id']}: complete 0xDD/-1 cargo scenario has "
                    f"no queried zero source gate "
                    f"(queried={evidence.get('cargo_slot_queried')!r}, "
                    f"ret={ret!r}, out={out!r}, "
                    f"gate={evidence.get('cargo_source_gate_known')!r}/"
                    f"{evidence.get('cargo_source_gate_answer')!r}); the "
                    "empty-hold accept is provable only with a zero source "
                    "gate, so this evidence can only support "
                    "LOW/SELECT/ORDER, not "
                    f"{expected.get('priority')}/{expected.get('tap')}/"
                    f"{expected.get('long')}")


def _vector(manifest: dict) -> tuple:
    evidence = manifest["evidence"]
    return tuple(evidence.get(key) for key in SEMANTIC_FACTS)


def _identifiability(manifests: list[dict]) -> list[str]:
    messages: list[str] = []
    for i, left in enumerate(manifests):
        for right in manifests[i + 1:]:
            lprov = left["provenance"]
            rprov = right["provenance"]
            if lprov.get("kind") != "device" or rprov.get("kind") != "device":
                continue
            lexp = tuple(left["expected"].get(k) for k in ("priority", "tap", "long"))
            rexp = tuple(right["expected"].get(k) for k in ("priority", "tap", "long"))
            if lexp == rexp:
                continue
            if not lprov.get("complete") or not rprov.get("complete"):
                messages.append(
                    f"BLOCKED: {left['id']} vs {right['id']}: "
                    "incomplete device evidence; cannot prove identifiability")
                continue
            if _vector(left) == _vector(right):
                raise FixtureError(
                    f"{left['id']} and {right['id']} have different expected "
                    "actions but identical semantic evidence; the scenarios "
                    "are not distinguishable")
    return messages


def _render(manifests: list[dict]) -> str:
    lines = [
        "/* AUTO-GENERATED by tools/dt_action_fixture.py; do not edit. */\n",
        "#ifndef WC3_DT_ACTION_FIXTURE_H\n",
        "#define WC3_DT_ACTION_FIXTURE_H\n\n",
        '#include "direct_touch/hle_direct_touch_smart_order.h"\n\n',
        "typedef struct {\n",
        "    const char *id;\n",
        "    const char *provenance;\n",
        "    int complete;\n",
        "    const char *blocked_reason;\n",
        "    const char *trace_excerpt;\n",
        "    const char *source_trace;\n",
        "    const char *source_sha256;\n",
        "    uint32_t source_line;\n",
        "    int controlled;\n",
        "    Wc3DtSelectionVerdict selection;\n",
        "    uint32_t selection_result;\n",
        "    Wc3DtFieldTarget target_kind;\n",
        "    uint32_t target_type;\n",
        "    Wc3DtNativeTargetSnapshot target;\n",
        "    Wc3DtPriority expected_priority;\n",
        "    Wc3DtGestureAction expected_tap;\n",
        "    Wc3DtGestureAction expected_long;\n",
        "    int observed_valid;\n",
        "    Wc3DtPriority observed_priority;\n",
        "    Wc3DtGestureAction observed_tap;\n",
        "    Wc3DtGestureAction observed_long;\n",
        "} DtActionScenario;\n\n",
        "static const DtActionScenario kDtActionScenarios[] = {\n",
    ]

    for item in manifests:
        prov = item["provenance"]
        evidence = item["evidence"]
        expected = item["expected"]
        observed = item.get("observed")
        lines.append("    {\n")
        lines.append(f"        .id = {_c_string(item['id'])},\n")
        lines.append(f"        .provenance = {_c_string(prov.get('kind', 'unknown'))},\n")
        lines.append(f"        .complete = {1 if prov.get('complete') else 0},\n")
        lines.append(
            f"        .blocked_reason = {_c_string(prov.get('blocked_reason', ''))},\n")
        lines.append(
            f"        .trace_excerpt = {_c_string(prov.get('trace_excerpt', ''))},\n")
        lines.append(
            f"        .source_trace = {_c_string(prov.get('source_trace', ''))},\n")
        lines.append(
            f"        .source_sha256 = {_c_string(prov.get('source_sha256', ''))},\n")
        source_lines = prov.get("source_lines") or [0]
        lines.append(f"        .source_line = {int(source_lines[0])}u,\n")
        lines.append(f"        .controlled = {1 if evidence.get('controlled') else 0},\n")
        lines.append(
            f"        .selection = {_enum(evidence.get('selection'), SELECTION, 'selection')},\n")
        lines.append(
            f"        .selection_result = {_u32(evidence.get('selection_result'), 'selection_result')},\n")
        lines.append(
            f"        .target_kind = {_enum(evidence.get('target_kind'), TARGET, 'target_kind')},\n")
        lines.append(
            f"        .target_type = {_u32(evidence.get('target_type'), 'target_type')},\n")
        attempted = 1 if evidence.get("selection") == "LOW" else 0
        lines.append("        .target = {\n")
        lines.append(f"            .attempted = {attempted},\n")
        lines.append(
            f"            .unit_status = {_enum(evidence.get('unit_status'), STATUS, 'unit_status')},\n")
        lines.append(
            f"            .unit_answer = {_u32(evidence.get('unit_answer'), 'unit_answer')},\n")
        lines.append(
            f"            .unit_flag = {_u32(evidence.get('unit_flag', 0), 'unit_flag')},\n")
        lines.append(
            f"            .descriptor_status = {_enum(evidence.get('descriptor_status'), STATUS, 'descriptor_status')},\n")
        lines.append(
            f"            .descriptor_answer = {_u32(evidence.get('descriptor_answer'), 'descriptor_answer')},\n")
        lines.append(
            f"            .cargo_status = {_enum(evidence.get('cargo_status'), STATUS, 'cargo_status')},\n")
        lines.append(
            f"            .cargo_answer = {_u32(evidence.get('cargo_answer'), 'cargo_answer')},\n")
        lines.append(
            f"            .cargo_class = {_enum(evidence.get('cargo_class', 'UNKNOWN'), CARGO_CLASS, 'cargo_class')},\n")
        lines.append(
            f"            .replenish_status = {_enum(evidence.get('replenish_status', 'NOT_APPLICABLE'), STATUS, 'replenish_status')},\n")
        lines.append(
            f"            .replenish_answer = {_u32(evidence.get('replenish_answer'), 'replenish_answer')},\n")
        cargo_present = any(evidence.get(key) is not None for key in
                            ("cargo_raw", "cargo_slot_ret", "cargo_slot_out"))
        lines.append(f"            .cargo_facts_present = {1 if cargo_present else 0},\n")
        lines.append("            .cargo_facts = {\n")
        lines.append(
            f"                .queried = {1 if evidence.get('cargo_slot_queried') else 0},\n")
        lines.append(
            f"                .raw = {_u32(evidence.get('cargo_raw'), 'cargo_raw')},\n")
        lines.append(
            f"                .slot_ret = {_u32(evidence.get('cargo_slot_ret'), 'cargo_slot_ret')},\n")
        lines.append(
            f"                .slot_out = {_u32(evidence.get('cargo_slot_out'), 'cargo_slot_out')},\n")
        lines.append(
            f"                .source_gate_known = {1 if evidence.get('cargo_source_gate_known') else 0},\n")
        lines.append(
            f"                .source_gate_answer = {_u32(evidence.get('cargo_source_gate_answer'), 'cargo_source_gate_answer')},\n")
        lines.append("            },\n")
        lines.append("        },\n")
        lines.append(
            f"        .expected_priority = {_enum(expected.get('priority'), PRIORITY, 'expected.priority')},\n")
        lines.append(
            f"        .expected_tap = {_enum(expected.get('tap'), ACTION, 'expected.tap')},\n")
        lines.append(
            f"        .expected_long = {_enum(expected.get('long'), ACTION, 'expected.long')},\n")
        if observed:
            lines.append("        .observed_valid = 1,\n")
            lines.append(
                f"        .observed_priority = {_enum(observed.get('priority'), PRIORITY, 'observed.priority')},\n")
            lines.append(
                f"        .observed_tap = {_enum(observed.get('tap'), ACTION, 'observed.tap')},\n")
            lines.append(
                f"        .observed_long = {_enum(observed.get('long'), ACTION, 'observed.long')},\n")
        else:
            lines.append("        .observed_valid = 0,\n")
            lines.append("        .observed_priority = WC3_DT_PRIORITY_NONE,\n")
            lines.append("        .observed_tap = WC3_DT_ACTION_NONE,\n")
            lines.append("        .observed_long = WC3_DT_ACTION_NONE,\n")
        lines.append("    },\n")

    lines.append("};\n\n")
    lines.append(
        "static const unsigned kDtActionScenarioCount =\n"
        "    (unsigned)(sizeof kDtActionScenarios / sizeof kDtActionScenarios[0]);\n\n")
    lines.append("#endif /* WC3_DT_ACTION_FIXTURE_H */\n")
    return "".join(lines)


def build() -> tuple[str, list[dict], list[str]]:
    paths = sorted(SCENARIO_DIR.glob("*.json"))
    if not paths:
        raise FixtureError(f"no scenarios under {SCENARIO_DIR}")
    manifests = [_load_manifest(path) for path in paths]
    ids = [item["id"] for item in manifests]
    if len(ids) != len(set(ids)):
        raise FixtureError("duplicate scenario id")
    for item in manifests:
        prov = item["provenance"]
        if prov.get("kind") == "device":
            _check_trace(item)
            _check_trace_facts(item)
    # The identifiability gate is authoritative: when two complete device
    # scenarios have different expected actions but the same device facts,
    # that collision must be reported even if a per-scenario shape guard
    # would also reject one of them.
    warnings = _identifiability(manifests)
    for item in manifests:
        _check_required(item)
    return _render(manifests), manifests, warnings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true",
                        help="fail when the generated fixture differs")
    args = parser.parse_args(argv)

    try:
        text, manifests, warnings = build()
    except FixtureError as exc:
        print(f"dt_action_fixture: {exc}", file=sys.stderr)
        return 1

    for warning in warnings:
        print(f"dt_action_fixture: {warning}", file=sys.stderr)

    print(f"dt_action_fixture: {len(manifests)} scenarios")
    for item in manifests:
        prov = item["provenance"]
        print(f"  {item['id']:<28} {prov.get('kind', '?'):<6} "
              f"complete={1 if prov.get('complete') else 0} "
              f"expected={item['expected']['priority']}/"
              f"{item['expected']['tap']}/{item['expected']['long']}")

    if args.check:
        if not OUT.is_file() or OUT.read_text(encoding="utf-8") != text:
            print(f"dt_action_fixture: stale fixture {OUT}", file=sys.stderr)
            return 1
        return 0

    OUT.parent.mkdir(parents=True, exist_ok=True)
    if not OUT.is_file() or OUT.read_text(encoding="utf-8") != text:
        OUT.write_text(text, encoding="utf-8")
        print(f"dt_action_fixture: wrote {OUT}")
    else:
        print(f"dt_action_fixture: unchanged {OUT}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

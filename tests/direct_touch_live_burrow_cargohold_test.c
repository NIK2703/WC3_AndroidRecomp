/*
 * LEGACY-FACT REGRESSION, NOT A DEVICE PROOF.
 *
 * This test feeds the captured 0xDD/-1 facts through the old ability-only
 * mapping; its snapshot deliberately has no target_cargo_mask.  Production
 * now queries [target+8], so this row staying green does not mean the live
 * empty Burrow is accepted.  The device regression is
 * scenario_burrow_peon_empty_device_shape() in
 * tests/direct_touch_production_test.c, which uses the live +0x10400 mask
 * and currently fails with LOW/SELECT/ORDER.
 *
 * Live Cargo-Hold Orc-Burrow regression.
 *
 * The 2026-12-02 debug trace at
 * build/device_dt_trace_burrow_20261202.txt contains two controlled taps on
 * the same Orc Burrow (target_type=6F747262, rawcode "otrb") while five and
 * then four peons are selected.  The Burrow's real Cargo Hold validator
 * 6F5823F0 returns the empty-hold shape:
 *
 *   raw=0xDD, slot_ret=0xDD, slot_out=-1, queried=1,
 *   source_gate=1/0, source_mask=00149646
 *
 * The target's +0x260 unit query answers 0xDD for this source
 * (unit_flag=0), and the installed airship-source gate treated that
 * nonzero answer as a refused source.  The captured decision is therefore
 * LOW/SELECT/ORDER, so a short tap selects the Burrow instead of loading
 * the peons.
 *
 * The required user-visible contract is HIGH/ORDER/SELECT.  This test is
 * deliberately separate from the historical raw-zero empty-Burrow row: the
 * current Cargo Hold path returns 0xDD/-1, not 0/0/0.  The policy must
 * distinguish 0xDD, the native ground/building branch, from 0xDC, the
 * airship invalid-source marker.  Both rows below pin that distinction.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "dt_live_burrow_cargohold_fixture.h"

static int g_failures;

static void failf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("FAIL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    g_failures++;
}

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond))                                                         \
            failf(__VA_ARGS__);                                              \
    } while (0)

static const char *priority_name(Wc3DtPriority priority)
{
    switch (priority) {
    case WC3_DT_PRIORITY_NONE: return "NONE";
    case WC3_DT_PRIORITY_LOW: return "LOW";
    case WC3_DT_PRIORITY_HIGH: return "HIGH";
    case WC3_DT_PRIORITY_FALLBACK: return "FALLBACK";
    }
    return "?";
}

static const char *action_name(Wc3DtGestureAction action)
{
    switch (action) {
    case WC3_DT_ACTION_NONE: return "NONE";
    case WC3_DT_ACTION_NATIVE_LEFT: return "SELECT";
    case WC3_DT_ACTION_NATIVE_RIGHT: return "RIGHT";
    case WC3_DT_ACTION_SMART_ORDER: return "ORDER";
    case WC3_DT_ACTION_ATTACK_MOVE: return "GROUND";
    }
    return "?";
}

static const char *target_name(Wc3DtTargetVerdict verdict)
{
    switch (verdict) {
    case WC3_DT_TARGET_UNKNOWN: return "UNKNOWN";
    case WC3_DT_TARGET_REFUSE: return "REFUSE";
    case WC3_DT_TARGET_ACCEPT_CAPABILITY: return "ACCEPT_CAPABILITY";
    case WC3_DT_TARGET_ACCEPT_EXECUTION: return "ACCEPT_EXECUTION";
    }
    return "?";
}

static void check_row(const DtActionScenario *scenario)
{
    const Wc3DtNativeTargetSnapshot *snapshot = &scenario->target;

    CHECK(scenario->controlled == 1,
          "%s: captured selection is not controlled", scenario->id);
    CHECK(scenario->selection == WC3_DT_SELECTION_LOW,
          "%s: captured selection verdict is not LOW", scenario->id);
    CHECK(scenario->target_kind == WC3_DT_FIELD_TARGET_UNIT,
          "%s: captured target kind is not UNIT", scenario->id);
    CHECK(scenario->target_type == 0x6F747262u,
          "%s: target type=%08X, want the captured Orc Burrow 6F747262",
          scenario->id, scenario->target_type);

    CHECK(snapshot->cargo_facts_present,
          "%s: Cargo Hold facts are missing", scenario->id);
    CHECK(snapshot->unit_status == WC3_DT_ADAPTER_OK,
          "%s: native unit query status=%d, want OK",
          scenario->id, (int)snapshot->unit_status);
    CHECK(snapshot->cargo_status == WC3_DT_ADAPTER_OK,
          "%s: Cargo adapter status=%d, want OK",
          scenario->id, (int)snapshot->cargo_status);

    CHECK(snapshot->cargo_facts.queried,
          "%s: Cargo capacity query was not recorded", scenario->id);
    CHECK(snapshot->cargo_facts.raw == 0xDDu &&
              snapshot->cargo_facts.slot_ret == 0xDDu &&
              snapshot->cargo_facts.slot_out == UINT32_MAX,
          "%s: facts are not the captured empty-hold 0xDD/0xDD/-1 shape "
          "(raw=%08X ret=%08X out=%08X)",
          scenario->id, snapshot->cargo_facts.raw,
          snapshot->cargo_facts.slot_ret, snapshot->cargo_facts.slot_out);
    CHECK(snapshot->cargo_facts.source_gate_known &&
              snapshot->cargo_facts.source_gate_answer == 0u,
          "%s: source gate is not the captured queried 1/0 result",
          scenario->id);
    CHECK(snapshot->unit_answer == 0xDDu,
          "%s: unit_answer=%08X, want the captured Burrow answer 0xDD",
          scenario->id, snapshot->unit_answer);
    CHECK(snapshot->unit_flag == 0u,
          "%s: unit_flag=%u, want the captured Burrow flag 0",
          scenario->id, snapshot->unit_flag);
    CHECK(snapshot->cargo_answer == 0u,
          "%s: Cargo answer=%08X, want the captured mapped accept 0",
          scenario->id, snapshot->cargo_answer);

    CHECK(scenario->expected_priority == WC3_DT_PRIORITY_HIGH &&
              scenario->expected_tap == WC3_DT_ACTION_SMART_ORDER &&
              scenario->expected_long == WC3_DT_ACTION_NATIVE_LEFT,
          "%s: fixture contract is not HIGH/ORDER/SELECT", scenario->id);
    CHECK(scenario->observed_valid &&
              scenario->observed_priority == WC3_DT_PRIORITY_LOW &&
              scenario->observed_tap == WC3_DT_ACTION_NATIVE_LEFT &&
              scenario->observed_long == WC3_DT_ACTION_SMART_ORDER,
          "%s: fixture observed decision is not the captured "
          "LOW/SELECT/ORDER", scenario->id);

    const Wc3DtTargetVerdict target =
        wc3_dt_target_verdict(scenario->selection_result, snapshot);
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        scenario->controlled, scenario->selection, target,
        scenario->target_kind);

    printf("%s: target=%s actual=%s/%s/%s expected=%s/%s/%s "
           "observed=%s/%s/%s\n",
           scenario->id, target_name(target),
           priority_name(decision.priority), action_name(decision.tap_action),
           action_name(decision.long_action),
           priority_name(scenario->expected_priority),
           action_name(scenario->expected_tap),
           action_name(scenario->expected_long),
           priority_name(scenario->observed_priority),
           action_name(scenario->observed_tap),
           action_name(scenario->observed_long));

    CHECK(target == WC3_DT_TARGET_ACCEPT_EXECUTION,
          "%s: empty Cargo Hold Burrow target verdict=%s, want "
          "ACCEPT_EXECUTION (unit_answer=%08X, cargo raw=%08X ret=%08X "
          "out=%08X)",
          scenario->id, target_name(target), snapshot->unit_answer,
          snapshot->cargo_facts.raw, snapshot->cargo_facts.slot_ret,
          snapshot->cargo_facts.slot_out);
    CHECK(decision.priority == WC3_DT_PRIORITY_HIGH,
          "%s: tap priority=%s, want HIGH so the tap loads the peons",
          scenario->id, priority_name(decision.priority));
    CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER,
          "%s: tap action=%s, want ORDER",
          scenario->id, action_name(decision.tap_action));
    CHECK(decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
          "%s: long action=%s, want SELECT",
          scenario->id, action_name(decision.long_action));
}

int main(void)
{
    CHECK(kDtActionScenarioCount == 2,
          "expected exactly two captured Burrow taps, got %u",
          kDtActionScenarioCount);
    if (g_failures)
        return 1;

    for (unsigned i = 0; i < kDtActionScenarioCount; i++)
        check_row(&kDtActionScenarios[i]);

    if (g_failures) {
        fprintf(stderr,
                "live Cargo Hold Burrow: %d failure(s); a valid peon tap "
                "still selects the Burrow instead of loading the peons\n",
                g_failures);
        return 1;
    }
    printf("legacy unmasked Cargo Hold Burrow: PASS "
           "(not a device proof; see direct_touch_production)\n");
    return 0;
}

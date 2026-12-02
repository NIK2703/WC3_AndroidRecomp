/*
 * LEGACY RAW-ZERO REGRESSION, NOT A DEVICE PROOF.
 *
 * This fixture predates the production [target+8] query and feeds the old
 * raw=0 fast path.  It cannot represent the live empty-Burrow shape, which
 * returns 0xDD/-1 with target-cargo mask 0x00010400.  The device regression
 * is scenario_burrow_peon_empty_device_shape() in
 * tests/direct_touch_production_test.c; that test currently fails.
 *
 * Live empty-Burrow regression for the selected-workers tap.
 *
 * The trace captured after the 2026-12-01 debug install is
 * tests/device_gestures/traces/burrow_peon_empty_live_20261201.txt.  It came
 * from build/device_dt_trace_live_empty_20261201.txt (SHA-256
 * c469355d...a34f49) and shows this exact evidence:
 *
 *   - controlled selection, LOW selection verdict, selection result 0xDC;
 *   - target kind UNIT, generic unit and descriptor answers 0xDD;
 *   - Cargo status OK with the one-call facts raw=0, slot_ret=0,
 *     slot_out=0, queried=1;
 *   - the installed build's observed action LOW/SELECT/ORDER.
 *
 * The user-visible contract for an empty Burrow with workers selected is
 * HIGH/ORDER/SELECT: tap orders the load, long tap selects the Burrow.  The
 * user retired separate fullness accounting, so the queried raw-zero fast
 * path is accepted even though the trace alone cannot certify that the
 * Burrow is empty.
 *
 * This is not an action-contract device row: the contract generator correctly
 * refuses to certify raw-zero evidence as roomy.  The fixture generator
 * (tools/dt_live_empty_burrow_fixture.py) verifies the trace excerpt, evidence
 * and observed action, then emits this single regression scenario.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "dt_live_empty_burrow_fixture.h"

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

int main(void)
{
    CHECK(kDtActionScenarioCount == 1,
          "expected exactly one live empty-Burrow scenario, got %u",
          kDtActionScenarioCount);
    if (kDtActionScenarioCount != 1 || g_failures)
        return 1;

    const DtActionScenario *scenario = &kDtActionScenarios[0];
    const Wc3DtNativeTargetSnapshot *snapshot = &scenario->target;

    CHECK(snapshot->cargo_facts_present,
          "%s: live cargo facts are missing", scenario->id);
    CHECK(snapshot->cargo_facts.queried,
          "%s: live capacity query was not recorded", scenario->id);
    CHECK(snapshot->cargo_facts.raw == 0u &&
              snapshot->cargo_facts.slot_ret == 0u &&
              snapshot->cargo_facts.slot_out == 0u,
          "%s: fixture facts are not the captured raw=0/0/0 shape "
          "(raw=%08X ret=%08X out=%08X)",
          scenario->id, snapshot->cargo_facts.raw,
          snapshot->cargo_facts.slot_ret, snapshot->cargo_facts.slot_out);

    const Wc3DtTargetVerdict target =
        wc3_dt_target_verdict(scenario->selection_result, snapshot);
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        scenario->controlled, scenario->selection, target,
        scenario->target_kind);

    printf("%s: capacity raw=%08X ret=%08X out=%08X queried=%d\n",
           scenario->id, snapshot->cargo_facts.raw,
           snapshot->cargo_facts.slot_ret, snapshot->cargo_facts.slot_out,
           snapshot->cargo_facts.queried);
    printf("%s: actual=%s/%s/%s expected=%s/%s/%s\n",
           scenario->id,
           priority_name(decision.priority), action_name(decision.tap_action),
           action_name(decision.long_action),
           priority_name(scenario->expected_priority),
           action_name(scenario->expected_tap),
           action_name(scenario->expected_long));

    CHECK(target == WC3_DT_TARGET_ACCEPT_EXECUTION,
          "%s: empty Burrow target verdict=%s, want ACCEPT_EXECUTION "
          "(capacity raw=%08X ret=%08X out=%08X queried=%d)",
          scenario->id, target_name(target), snapshot->cargo_facts.raw,
          snapshot->cargo_facts.slot_ret, snapshot->cargo_facts.slot_out,
          snapshot->cargo_facts.queried);
    CHECK(decision.priority == scenario->expected_priority,
          "%s: tap priority=%s, want %s",
          scenario->id, priority_name(decision.priority),
          priority_name(scenario->expected_priority));
    CHECK(decision.tap_action == scenario->expected_tap,
          "%s: tap action=%s, want %s",
          scenario->id, action_name(decision.tap_action),
          action_name(scenario->expected_tap));
    CHECK(decision.long_action == scenario->expected_long,
          "%s: long action=%s, want %s",
          scenario->id, action_name(decision.long_action),
          action_name(scenario->expected_long));

    if (g_failures) {
        fprintf(stderr,
                "live empty Burrow: %d failure(s); the installed behavior "
                "still selects the Burrow instead of ordering the load\n",
                g_failures);
        return 1;
    }
    printf("live empty Burrow: PASS\n");
    return 0;
}

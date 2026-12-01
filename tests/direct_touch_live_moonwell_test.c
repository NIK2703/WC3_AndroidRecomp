/*
 * Live Moon Well regression for a selected archer tap.
 *
 * The user selected a damaged archer and tapped an allied Moon Well.  The
 * installed build selected the well instead of ordering the archer to it.
 * The trace excerpt is
 * tests/device_gestures/traces/moonwell_archer_heal_live_20261201.txt, copied
 * from build/device_dt_trace_moonwell_20261201.txt (SHA-256 c8f3a5ec...de3f).
 * It shows:
 *
 *   - one controlled selection, LOW selection verdict, result 0xDC;
 *   - target kind UNIT with rawcode 656D6F77 (``emow``, Moon Well);
 *   - target unit answer 0 and descriptor answer 0;
 *   - Cargo is not applicable and was not queried;
 *   - the named Replenish wrapper 0x6F6261F0 on the ability's +0x2FC slot;
 *   - the installed build's observed action LOW/SELECT/ORDER.
 *
 * The trace does not record unit HP, so the damaged state is the user's
 * report, not a trace fact.  The excerpt proves the selected unit, the Moon
 * Well target, the native answers, and the observed selection.
 *
 * The required contract is HIGH/ORDER/SELECT: tap orders the selected archer
 * to the Moon Well, long tap selects the well.  The Moon Well's ability list
 * carries the named Replenish wrapper 0x6F6261F0 on its +0x2FC slot.  The
 * target's generic +0x260 query already ran that wrapper, so the captured
 * unit answer 0 is the specific execution accept.  The policy honors that
 * named evidence; the generic 0/0 shape alone stays a refusal.
 *
 * The fixture generator (tools/dt_live_moonwell_fixture.py) verifies the
 * trace hash, evidence, Moon Well rawcode, named Replenish validator and
 * observed action before emitting this single regression scenario.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dt_live_moonwell_fixture.h"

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
          "expected exactly one live Moon Well scenario, got %u",
          kDtActionScenarioCount);
    if (kDtActionScenarioCount != 1 || g_failures)
        return 1;

    const DtActionScenario *scenario = &kDtActionScenarios[0];
    const Wc3DtNativeTargetSnapshot *snapshot = &scenario->target;

    CHECK(strcmp(scenario->provenance, "device") == 0,
          "%s: provenance=%s, want device",
          scenario->id, scenario->provenance);
    CHECK(scenario->complete,
          "%s: device evidence is not marked complete", scenario->id);
    CHECK(scenario->controlled,
          "%s: captured selection is not controlled", scenario->id);
    CHECK(scenario->selection == WC3_DT_SELECTION_LOW,
          "%s: selection verdict=%d, want LOW",
          scenario->id, (int)scenario->selection);
    CHECK(scenario->selection_result == 0xDCu,
          "%s: selection result=%08X, want 000000DC",
          scenario->id, scenario->selection_result);
    CHECK(scenario->target_kind == WC3_DT_FIELD_TARGET_UNIT,
          "%s: target kind=%d, want UNIT",
          scenario->id, (int)scenario->target_kind);

    CHECK(snapshot->attempted,
          "%s: target snapshot was not attempted", scenario->id);
    CHECK(snapshot->unit_status == WC3_DT_ADAPTER_OK,
          "%s: unit status=%d, want OK",
          scenario->id, (int)snapshot->unit_status);
    CHECK(snapshot->unit_answer == 0u,
          "%s: unit answer=%08X, want the captured 0",
          scenario->id, snapshot->unit_answer);
    CHECK(snapshot->unit_flag == 0u,
          "%s: unit flag=%u, want the captured 0",
          scenario->id, snapshot->unit_flag);
    CHECK(snapshot->descriptor_status == WC3_DT_ADAPTER_OK,
          "%s: descriptor status=%d, want OK",
          scenario->id, (int)snapshot->descriptor_status);
    CHECK(snapshot->descriptor_answer == 0u,
          "%s: descriptor answer=%08X, want the captured 0",
          scenario->id, snapshot->descriptor_answer);
    CHECK(snapshot->cargo_status == WC3_DT_ADAPTER_NOT_APPLICABLE,
          "%s: Cargo status=%d, want NOT_APPLICABLE",
          scenario->id, (int)snapshot->cargo_status);
    CHECK(!snapshot->cargo_facts_present,
          "%s: Cargo facts unexpectedly present", scenario->id);
    CHECK(!snapshot->cargo_facts.queried,
          "%s: Cargo was unexpectedly queried", scenario->id);

    CHECK(snapshot->replenish_status == WC3_DT_ADAPTER_OK,
          "%s: Replenish status=%d, want OK (named validator present)",
          scenario->id, (int)snapshot->replenish_status);
    CHECK(snapshot->replenish_answer == 0u,
          "%s: Replenish answer=%08X, want the captured +0x260 accept 0",
          scenario->id, snapshot->replenish_answer);

    CHECK(scenario->observed_valid,
          "%s: observed action is missing", scenario->id);
    CHECK(scenario->observed_priority == WC3_DT_PRIORITY_LOW,
          "%s: observed priority=%s, want LOW",
          scenario->id, priority_name(scenario->observed_priority));
    CHECK(scenario->observed_tap == WC3_DT_ACTION_NATIVE_LEFT,
          "%s: observed tap=%s, want SELECT",
          scenario->id, action_name(scenario->observed_tap));
    CHECK(scenario->observed_long == WC3_DT_ACTION_SMART_ORDER,
          "%s: observed long=%s, want ORDER",
          scenario->id, action_name(scenario->observed_long));

    const Wc3DtTargetVerdict target =
        wc3_dt_target_verdict(scenario->selection_result, snapshot);
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        scenario->controlled, scenario->selection, target,
        scenario->target_kind);

    printf("%s: unit=%08X descriptor=%08X replenish=%s/%08X cargo=%s\n",
           scenario->id, snapshot->unit_answer, snapshot->descriptor_answer,
           "OK", snapshot->replenish_answer, "not-applicable");
    printf("%s: target=%s actual=%s/%s/%s expected=%s/%s/%s\n",
           scenario->id, target_name(target),
           priority_name(decision.priority), action_name(decision.tap_action),
           action_name(decision.long_action),
           priority_name(scenario->expected_priority),
           action_name(scenario->expected_tap),
           action_name(scenario->expected_long));

    CHECK(target == WC3_DT_TARGET_ACCEPT_EXECUTION,
          "%s: Moon Well target verdict=%s, want ACCEPT_EXECUTION "
          "(unit=%08X descriptor=%08X replenish=%s/%08X)",
          scenario->id, target_name(target), snapshot->unit_answer,
          snapshot->descriptor_answer,
          snapshot->replenish_status == WC3_DT_ADAPTER_OK ? "OK" : "?",
          snapshot->replenish_answer);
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
                "live Moon Well: %d failure(s); the installed behavior "
                "still selects the well instead of ordering the selected "
                "archer to it\n", g_failures);
        return 1;
    }
    printf("live Moon Well: PASS\n");
    return 0;
}

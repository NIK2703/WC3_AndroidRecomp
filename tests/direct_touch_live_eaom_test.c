/*
 * Live Tree-of-War regression for a wisp tap.
 *
 * The excerpt in
 * tests/device_gestures/traces/eaom_wisps_undamaged_live_20261201.txt
 * comes from the post-install 2026-12-01 trace and records this event:
 *
 *   t=115885535  target 63A2E8D4  rawcode 65616F6D (eaom)
 *   selection result 0xDC/1, unit answer 0, descriptor answer 0
 *   cargo ability 6486D354 vt=6FADB5A4 validator=6F4965D0 known=1
 *   capacity answer 0, raw 0, slot_ret 0, slot_out 0, queried 1
 *   observed target verdict 2 (ACCEPT_EXECUTION), HIGH/ORDER/SELECT
 *
 * The user reports the target is an undamaged Tree of War.  The excerpt does
 * not record HP, so this test does not claim a health fact.  It pins the
 * device-proven part of the failure: the installed policy accepted the tap
 * because it mistook the target's CAbilityAttack validator for a Cargo Hold
 * validator.  `6FADB5A4` is the CAbilityAttack vtable; the real Cargo Hold
 * vtable is `6FAE2D68`.  A tap on the Tree of War must select on a short tap
 * and issue the ordinary move on a long tap.
 *
 * This test failed before the Cargo class gate: the cargo answer 0 was
 * mapped to an execution accept even though the validator belonged to
 * CAbilityAttack.  It now guards the class-aware refusal.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "dt_live_eaom_fixture.h"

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
          "expected exactly one live Tree-of-War scenario, got %u",
          kDtActionScenarioCount);
    if (kDtActionScenarioCount != 1 || g_failures)
        return 1;

    const DtActionScenario *scenario = &kDtActionScenarios[0];
    const Wc3DtNativeTargetSnapshot *snapshot = &scenario->target;

    CHECK(snapshot->cargo_class == WC3_DT_CARGO_CLASS_OTHER,
          "%s: cargo class=%d, want OTHER (CAbilityAttack, not Cargo Hold)",
          scenario->id, (int)snapshot->cargo_class);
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
    CHECK(snapshot->unit_answer == 0u && snapshot->descriptor_answer == 0u,
          "%s: generic unit/descriptor answers are not the captured 0/0 "
          "shape (unit=%08X descriptor=%08X)",
          scenario->id, snapshot->unit_answer, snapshot->descriptor_answer);

    const Wc3DtTargetVerdict target =
        wc3_dt_target_verdict(scenario->selection_result, snapshot);
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        scenario->controlled, scenario->selection, target,
        scenario->target_kind);

    printf("%s: target verdict=%s (cargo answer=%08X raw=%08X ret=%08X "
           "out=%08X queried=%d)\n",
           scenario->id, target_name(target), snapshot->cargo_answer,
           snapshot->cargo_facts.raw, snapshot->cargo_facts.slot_ret,
           snapshot->cargo_facts.slot_out, snapshot->cargo_facts.queried);
    printf("%s: actual=%s/%s/%s expected=%s/%s/%s\n",
           scenario->id,
           priority_name(decision.priority), action_name(decision.tap_action),
           action_name(decision.long_action),
           priority_name(scenario->expected_priority),
           action_name(scenario->expected_tap),
           action_name(scenario->expected_long));

    CHECK(target == WC3_DT_TARGET_REFUSE,
          "%s: target verdict=%s, want REFUSE; cargo answer 0 came from "
          "the Attack ability validator, not Cargo Hold",
          scenario->id, target_name(target));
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

    if (scenario->observed_valid) {
        CHECK(scenario->observed_priority == WC3_DT_PRIORITY_HIGH &&
                  scenario->observed_tap == WC3_DT_ACTION_SMART_ORDER &&
                  scenario->observed_long == WC3_DT_ACTION_NATIVE_LEFT,
              "%s: fixture observed action is not the captured "
              "HIGH/ORDER/SELECT", scenario->id);
    }

    if (g_failures) {
        fprintf(stderr,
                "live Tree of War: %d failure(s); the current policy still "
                "orders the wisps because an Attack ability is treated as "
                "Cargo Hold\n", g_failures);
        return 1;
    }
    printf("live Tree of War: PASS\n");
    return 0;
}

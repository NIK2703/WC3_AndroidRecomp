/*
 * Action-contract test for tap/long-tap switching.
 *
 * This test has three layers:
 *
 *   1. pure cargo-fact mapping and target-verdict override;
 *   2. the complete tap/long-tap action table;
 *   3. scenarios loaded from generated device/policy manifests.
 *
 * Device scenarios are evidence, not fixtures invented to make the test pass.
 * A complete device scenario whose expected action differs from the pure
 * policy is a real failure.  An incomplete device scenario is reported as
 * BLOCKED and cannot be counted as a pass.
 *
 * The generated header is produced by tools/dt_action_fixture.py.  That tool
 * verifies the trace-excerpt hashes and the identifiability rule before any C
 * code sees the facts.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dt_action_fixture.h"

static int g_failures;
static int g_blocked;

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

static void test_cargo_fact_mapping(void)
{
    Wc3DtCargoFacts facts = {1, 0u, 0u, 0u};
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0u,
          "raw 0 with slot 0 must remain raw 0");
    facts.slot_out = 0xFFFFFFFFu;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "raw 0 with explicit no-slot must map to 0xDD");
    /* The provenance flag does not change the legacy fallback; it only says
     * whether the slot helper actually ran. */
    facts.queried = 0;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "legacy unqueried fallback must remain 0xDD for raw 0");
    facts.queried = 1;
    facts.raw = 0x52u;
    facts.slot_out = 0u;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0x52u,
          "explicit accept must pass through");

    /* A mapped cargo_answer is trace output, not policy input, when raw
     * facts are present.  Raw 0/slot 0 must override a stale 0xDD answer. */
    Wc3DtNativeTargetSnapshot snapshot;
    memset(&snapshot, 0, sizeof snapshot);
    snapshot.attempted = 1;
    snapshot.cargo_status = WC3_DT_ADAPTER_OK;
    snapshot.cargo_answer = 0xDDu;
    snapshot.cargo_facts_present = 1;
    snapshot.cargo_facts.queried = 1;
    snapshot.cargo_facts.raw = 0u;
    snapshot.cargo_facts.slot_out = 0u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_ACCEPT_EXECUTION,
          "raw cargo facts must override a stale mapped cargo_answer");
}

typedef struct {
    Wc3DtGesture gesture;
    Wc3DtFieldTarget target;
    int controlled;
    Wc3DtPriority priority;
    Wc3DtGestureAction want;
} ActionCase;

static void test_action_table(void)
{
    static const ActionCase cases[] = {
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
         WC3_DT_PRIORITY_LOW, WC3_DT_ACTION_NATIVE_LEFT},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
         WC3_DT_PRIORITY_LOW, WC3_DT_ACTION_SMART_ORDER},
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
         WC3_DT_PRIORITY_HIGH, WC3_DT_ACTION_SMART_ORDER},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
         WC3_DT_PRIORITY_HIGH, WC3_DT_ACTION_NATIVE_LEFT},
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
         WC3_DT_PRIORITY_FALLBACK, WC3_DT_ACTION_NATIVE_LEFT},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
         WC3_DT_PRIORITY_FALLBACK, WC3_DT_ACTION_SMART_ORDER},
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_TERRAIN, 1,
         WC3_DT_PRIORITY_LOW, WC3_DT_ACTION_SMART_ORDER},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_TERRAIN, 1,
         WC3_DT_PRIORITY_LOW, WC3_DT_ACTION_ATTACK_MOVE},
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_OBJECT_INVALID, 1,
         WC3_DT_PRIORITY_HIGH, WC3_DT_ACTION_SMART_ORDER},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_OBJECT_INVALID, 1,
         WC3_DT_PRIORITY_HIGH, WC3_DT_ACTION_SMART_ORDER},
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_NONE, 1,
         WC3_DT_PRIORITY_LOW, WC3_DT_ACTION_NATIVE_RIGHT},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_NONE, 1,
         WC3_DT_PRIORITY_LOW, WC3_DT_ACTION_ATTACK_MOVE},
        {WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 0,
         WC3_DT_PRIORITY_HIGH, WC3_DT_ACTION_NATIVE_LEFT},
        {WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 0,
         WC3_DT_PRIORITY_HIGH, WC3_DT_ACTION_NATIVE_LEFT},
    };

    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const ActionCase *c = &cases[i];
        const Wc3DtGestureAction got = wc3_dt_action_for_gesture(
            c->gesture, c->target, c->controlled, c->priority);
        CHECK(got == c->want,
              "action table[%u]: gesture=%d target=%d controlled=%d "
              "priority=%s got=%s want=%s",
              i, (int)c->gesture, (int)c->target, c->controlled,
              priority_name(c->priority), action_name(got),
              action_name(c->want));
    }
}

static Wc3DtDecision decision_for(const DtActionScenario *scenario)
{
    const Wc3DtTargetVerdict target =
        scenario->target.attempted
            ? wc3_dt_target_verdict(scenario->selection_result,
                                    &scenario->target)
            : WC3_DT_TARGET_UNKNOWN;
    return wc3_dt_gesture_decision(scenario->controlled, scenario->selection,
                                   target, scenario->target_kind);
}

static int same_expected(const Wc3DtDecision *decision,
                         const DtActionScenario *scenario)
{
    return decision->priority == scenario->expected_priority &&
           decision->tap_action == scenario->expected_tap &&
           decision->long_action == scenario->expected_long;
}

static int same_observed(const Wc3DtDecision *decision,
                         const DtActionScenario *scenario)
{
    if (!scenario->observed_valid) return 1;
    return decision->priority == scenario->observed_priority &&
           decision->tap_action == scenario->observed_tap &&
           decision->long_action == scenario->observed_long;
}

static void run_scenario(const DtActionScenario *scenario)
{
    if (!scenario->complete) {
        printf("BLOCKED %-28s %s: %s\n", scenario->id, scenario->provenance,
               scenario->blocked_reason[0] ? scenario->blocked_reason
                                           : "incomplete evidence");
        g_blocked++;
        return;
    }

    const Wc3DtDecision decision = decision_for(scenario);
    const int contract_ok = same_expected(&decision, scenario);
    const int trace_ok = same_observed(&decision, scenario);

    printf("%-7s %-28s actual=%s/%s/%s expected=%s/%s/%s",
           contract_ok ? "PASS" : "FAIL", scenario->id,
           priority_name(decision.priority), action_name(decision.tap_action),
           action_name(decision.long_action),
           priority_name(scenario->expected_priority),
           action_name(scenario->expected_tap),
           action_name(scenario->expected_long));
    if (scenario->observed_valid) {
        printf(" observed=%s/%s/%s%s",
               priority_name(scenario->observed_priority),
               action_name(scenario->observed_tap),
               action_name(scenario->observed_long),
               trace_ok ? "" : " (policy does not reproduce trace)");
    }
    printf("\n");

    CHECK(contract_ok,
          "%s: tap/long contract mismatch for %s evidence",
          scenario->id, scenario->provenance);
    CHECK(trace_ok,
          "%s: pure policy does not reproduce the captured device decision",
          scenario->id);
}

/*
 * A second, C-side identifiability check.  The Python generator rejects
 * complete collisions before writing the fixture; this check makes the rule
 * visible at run time as well.
 */
static int same_evidence(const DtActionScenario *a,
                         const DtActionScenario *b)
{
    return a->controlled == b->controlled &&
           a->selection == b->selection &&
           a->selection_result == b->selection_result &&
           a->target_kind == b->target_kind &&
           a->target.attempted == b->target.attempted &&
           a->target.unit_status == b->target.unit_status &&
           a->target.unit_answer == b->target.unit_answer &&
           a->target.unit_flag == b->target.unit_flag &&
           a->target.descriptor_status == b->target.descriptor_status &&
           a->target.descriptor_answer == b->target.descriptor_answer &&
           a->target.cargo_status == b->target.cargo_status &&
           a->target.cargo_answer == b->target.cargo_answer &&
           a->target.cargo_facts_present == b->target.cargo_facts_present &&
           a->target.cargo_facts.queried == b->target.cargo_facts.queried &&
           a->target.cargo_facts.raw == b->target.cargo_facts.raw &&
           a->target.cargo_facts.slot_out ==
               b->target.cargo_facts.slot_out;
}

static void test_identifiability(void)
{
    for (unsigned i = 0; i < kDtActionScenarioCount; i++) {
        for (unsigned j = i + 1; j < kDtActionScenarioCount; j++) {
            const DtActionScenario *a = &kDtActionScenarios[i];
            const DtActionScenario *b = &kDtActionScenarios[j];
            if (!a->complete || !b->complete)
                continue;
            if (!same_evidence(a, b))
                continue;
            const int same_expected_actions =
                a->expected_priority == b->expected_priority &&
                a->expected_tap == b->expected_tap &&
                a->expected_long == b->expected_long;
            CHECK(same_expected_actions,
                  "%s and %s have identical semantic evidence but different "
                  "expected actions",
                  a->id, b->id);
        }
    }
}

int main(void)
{
    test_cargo_fact_mapping();
    test_action_table();
    test_identifiability();

    for (unsigned i = 0; i < kDtActionScenarioCount; i++)
        run_scenario(&kDtActionScenarios[i]);

    if (g_blocked) {
        printf("action contract: %d blocked scenario(s)\n", g_blocked);
        fprintf(stderr,
                "action contract: blocked device evidence is not a pass\n");
        return 1;
    }
    if (g_failures) {
        fprintf(stderr, "action contract: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("action contract: PASS\n");
    return 0;
}

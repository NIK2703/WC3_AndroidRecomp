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
    CHECK(wc3_dt_cargo_capacity_state(NULL) ==
              WC3_DT_CARGO_CAPACITY_UNKNOWN,
          "missing cargo facts must be trace-unknown");
    Wc3DtCargoFacts facts = {
        .queried = 1,
        .raw = 0u,
        .slot_ret = 0u,
        .slot_out = 0u,
    };
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0u,
          "the queried raw-zero fast path must accept without a fullness "
          "discriminator");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_ROOMY,
          "the queried raw-zero selected-slot result is trace-roomy");
    facts.slot_out = 0xFFFFFFFFu;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "raw 0 with the checked 0/-1 result is not a real B80 shape "
          "and must refuse");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_UNKNOWN,
          "raw 0 with out -1 is not a traceable roomy or full shape");
    facts.raw = 0u;
    facts.slot_ret = 0xDDu;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "raw and slot_ret must be the same one-call return; a checked "
          "0xDD out cannot excuse a raw 0");
    facts.raw = 0xDDu;
    facts.slot_ret = 0xDDu;
    facts.slot_out = 0xFFFFFFFFu;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "an empty 0xDD/-1 hold without a captured source gate must refuse");
    facts.source_gate_known = 1;
    facts.source_gate_answer = 1u;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "a nonzero source gate must refuse even with 0xDD/-1");
    facts.source_gate_answer = 0u;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0u,
          "a queried zero source gate must accept the empty 0xDD/-1 hold");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_ROOMY,
          "the zero-gated empty 0xDD/-1 hold is trace-roomy");
    facts.source_gate_known = 0;
    facts.raw = 0x36u;
    facts.slot_ret = 0x36u;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "the checked 0x36/-1 full result must refuse");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_FULL,
          "the checked 0x36/-1 result must be trace-full");
    facts.raw = 0xBCu;
    facts.slot_ret = 0xBCu;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "the checked 0xBC/-1 full result must refuse");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_FULL,
          "the checked 0xBC/-1 result must be trace-full");
    facts.raw = 0x36u;
    facts.slot_ret = 0xDDu;
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_UNKNOWN,
          "a mismatched raw/slot_ret pair is not a traceable full shape");
    facts.raw = 1u;
    facts.slot_ret = 1u;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "an unexpected checked result must refuse");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_UNKNOWN,
          "an unexpected checked result must not be trace-full");
    facts.raw = 0u;
    facts.slot_ret = 0u;
    facts.queried = 0;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "unqueried raw 0 cannot prove a checked slot");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_UNKNOWN,
          "an unqueried capacity fact must be trace-unknown");
    facts.queried = 1;
    facts.raw = 0x52u;
    facts.slot_ret = 0x52u;
    facts.slot_out = 0u;
    CHECK(wc3_dt_cargo_answer_from_facts(&facts) == 0xDDu,
          "a nonzero L_6F4968E0 return must refuse; 0x52 is validator "
          "output, not a raw capacity result");
    CHECK(wc3_dt_cargo_capacity_state(&facts) ==
              WC3_DT_CARGO_CAPACITY_UNKNOWN,
          "the validator 0x52 answer is not a raw capacity result");

    /* A mapped cargo_answer is trace output, not policy input, when raw
     * facts are present.  The queried raw-zero selected-slot result and the
     * queried zero-gated empty 0xDD/-1 hold are accepted; unknown/nonzero
     * gates and the checked full results must refuse. */
    Wc3DtNativeTargetSnapshot snapshot;
    memset(&snapshot, 0, sizeof snapshot);
    snapshot.attempted = 1;
    snapshot.cargo_status = WC3_DT_ADAPTER_OK;
    snapshot.cargo_answer = 0xDDu;
    snapshot.cargo_facts_present = 1;
    snapshot.cargo_facts.queried = 1;
    snapshot.cargo_facts.raw = 0u;
    snapshot.cargo_facts.slot_ret = 0u;
    snapshot.cargo_facts.slot_out = 0u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_ACCEPT_EXECUTION,
          "queried raw-zero cargo facts must be accepted and ignore the "
          "stale mapped answer");
    snapshot.cargo_facts.raw = 0xDDu;
    snapshot.cargo_facts.slot_ret = 0xDDu;
    snapshot.cargo_facts.slot_out = 0xFFFFFFFFu;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "checked 0xDD/-1 cargo facts without a captured source gate must "
          "refuse");
    snapshot.cargo_facts.source_gate_known = 1;
    snapshot.cargo_facts.source_gate_answer = 1u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "a rejected source must refuse");
    snapshot.cargo_facts.source_gate_answer = 0u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_ACCEPT_EXECUTION,
          "a queried zero source gate must accept the empty 0xDD/-1 hold");

    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_ACCEPT_EXECUTION,
          "the airship empty hold must accept a source whose native unit "
          "query answered 0");
    snapshot.unit_answer = 0xDCu;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "the airship empty hold must refuse a source whose native unit "
          "query answered the 0xDC marker");
    snapshot.unit_answer = 0xDDu;
    snapshot.unit_flag = 0u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_ACCEPT_EXECUTION,
          "the captured Orc Burrow empty hold must accept the native "
          "0xDD ground/building answer instead of treating it as an "
          "airship source refusal");
    snapshot.unit_flag = 1u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "a 0xDD answer with the native unit flag set must stay a "
          "refusal");
    snapshot.unit_flag = 0u;
    snapshot.unit_answer = 0x52u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "any other nonzero source answer must still refuse the empty "
          "hold");
    snapshot.unit_answer = 0u;
    snapshot.unit_status = WC3_DT_ADAPTER_FAILED;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "a failed native unit query must refuse the airship empty hold "
          "even when the raw result was left at 0");
    snapshot.unit_status = WC3_DT_ADAPTER_OK;

    snapshot.cargo_facts.source_gate_known = 0;
    snapshot.cargo_facts.raw = 0x36u;
    snapshot.cargo_facts.slot_ret = 0x36u;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "checked 0x36/-1 full cargo facts must refuse");
    snapshot.cargo_facts.raw = 0xBCu;
    snapshot.cargo_facts.slot_ret = 0xBCu;
    CHECK(wc3_dt_target_verdict(0xDCu, &snapshot) ==
              WC3_DT_TARGET_REFUSE,
          "checked 0xBC/-1 full cargo facts must refuse");

    Wc3DtNativeTargetSnapshot failed;
    memset(&failed, 0, sizeof failed);
    failed.attempted = 1;
    failed.cargo_status = WC3_DT_ADAPTER_FAILED;
    failed.cargo_answer = UINT32_MAX;
    CHECK(wc3_dt_target_verdict(0xDCu, &failed) ==
              WC3_DT_TARGET_UNKNOWN,
          "a failed cargo query must stay UNKNOWN, not accept or refuse");
    const Wc3DtDecision failed_decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT);
    CHECK(failed_decision.priority == WC3_DT_PRIORITY_LOW,
          "a failed cargo query must leave the selection LOW");
    CHECK(failed_decision.tap_action == WC3_DT_ACTION_NATIVE_LEFT &&
              failed_decision.long_action == WC3_DT_ACTION_SMART_ORDER,
          "a failed cargo query must keep select/order");
}

typedef struct {
    Wc3DtGesture gesture;
    Wc3DtFieldTarget target;
    int controlled;
    Wc3DtPriority priority;
    Wc3DtGestureAction want;
} ActionCase;

/*
 * Compile-time owner-free contract.  Tap/long-tap selection may depend on
 * the gesture, target kind, source controllability and priority, but there
 * is no target-owner parameter to pass.  Growing the signature fails here
 * before a runtime test can silently ignore the new input.
 */
typedef Wc3DtGestureAction (*DtGestureActionFn)(
    Wc3DtGesture, Wc3DtFieldTarget, int, Wc3DtPriority);

static void test_action_table(void)
{
    static DtGestureActionFn const action_fn = wc3_dt_action_for_gesture;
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
        const Wc3DtGestureAction got = action_fn(
            c->gesture, c->target, c->controlled, c->priority);
        CHECK(got == c->want,
              "action table[%u]: gesture=%d target=%d controlled=%d "
              "priority=%s got=%s want=%s",
              i, (int)c->gesture, (int)c->target, c->controlled,
              priority_name(c->priority), action_name(got),
              action_name(c->want));
    }
}

/*
 * The rally-to-gold-mine intent is a source/target fact, not a priority.  It
 * must be impossible to trigger it without all of: one controlled Town Hall
 * selection, the native concrete rally answer 0, move/patrol refusals, and a
 * target gold-mine ability class.  The pure source gate is tested here; the
 * production fake-guest tests prove the two native object probes.
 */
static void test_rally_to_gold_mine_policy(void)
{
    typedef Wc3DtGestureAction (*DtGestureIntentActionFn)(
        Wc3DtGesture, Wc3DtFieldTarget, int, Wc3DtPriority,
        Wc3DtGestureIntent);
    typedef Wc3DtDecision (*DtGestureIntentDecisionFn)(
        int, Wc3DtSelectionVerdict, Wc3DtTargetVerdict,
        Wc3DtFieldTarget, Wc3DtGestureIntent);
    static DtGestureIntentActionFn const intent_action_fn =
        wc3_dt_action_for_gesture_intent;
    static DtGestureIntentDecisionFn const intent_decision_fn =
        wc3_dt_gesture_decision_intent;
    (void)intent_action_fn;
    (void)intent_decision_fn;

    const uint32_t refused = 0xDDu;
    const uint32_t accepted = 0u;
    CHECK(wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_LOW, 1, 1, refused, accepted, refused),
          "the live Town Hall/mine shape must pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              0, 1u, WC3_DT_SELECTION_LOW, 1, 1, refused, accepted, refused),
          "an uncontrolled selection must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 2u, WC3_DT_SELECTION_LOW, 1, 1, refused, accepted, refused),
          "a grouped selection must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_HIGH, 1, 1, refused, accepted, refused),
          "HIGH selection must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_FALLBACK, 1, 1, refused, accepted,
              refused),
          "FALLBACK selection must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_LOW, 0, 1, refused, accepted, refused),
          "unqueried concrete orders must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_LOW, 1, 0, refused, accepted, refused),
          "failed concrete orders must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_LOW, 1, 1, accepted, accepted, refused),
          "an accepted move must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_LOW, 1, 1, refused, refused, refused),
          "a refused rally must not pass the source gate");
    CHECK(!wc3_dt_rally_to_gold_mine_source_ok(
              1, 1u, WC3_DT_SELECTION_LOW, 1, 1, refused, accepted, accepted),
          "an accepted patrol must not pass the source gate");

    CHECK(wc3_dt_rally_to_gold_mine_intent(1, 1, 1) ==
              WC3_DT_INTENT_RALLY_TO_GOLD_MINE,
          "all three native facts must produce the rally intent");
    CHECK(wc3_dt_rally_to_gold_mine_intent(0, 1, 1) ==
              WC3_DT_INTENT_NONE,
          "a failed source gate must not produce the rally intent");
    CHECK(wc3_dt_rally_to_gold_mine_intent(1, 0, 1) ==
              WC3_DT_INTENT_NONE,
          "a non-Town-Hall source must not produce the rally intent");
    CHECK(wc3_dt_rally_to_gold_mine_intent(1, 1, 0) ==
              WC3_DT_INTENT_NONE,
          "a non-mine target must not produce the rally intent");

    const Wc3DtGestureAction tap = wc3_dt_action_for_gesture_intent(
        WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
        WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    const Wc3DtGestureAction long_tap = wc3_dt_action_for_gesture_intent(
        WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
        WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    CHECK(tap == WC3_DT_ACTION_SMART_ORDER,
          "rally intent tap=%s, want SMART_ORDER", action_name(tap));
    CHECK(long_tap == WC3_DT_ACTION_NATIVE_LEFT,
          "rally intent long=%s, want NATIVE_LEFT", action_name(long_tap));
    CHECK(wc3_dt_action_for_gesture_intent(
              WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
              WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_NONE) ==
              WC3_DT_ACTION_NATIVE_LEFT,
          "no intent must keep the LOW tap selection");
    CHECK(wc3_dt_action_for_gesture_intent(
              WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
              WC3_DT_PRIORITY_FALLBACK, WC3_DT_INTENT_RALLY_TO_GOLD_MINE) ==
              WC3_DT_ACTION_NATIVE_LEFT,
          "FALLBACK must keep its safe tap selection");
    CHECK(wc3_dt_action_for_gesture_intent(
              WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_TERRAIN, 1,
              WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_RALLY_TO_GOLD_MINE) ==
              WC3_DT_ACTION_ATTACK_MOVE,
          "terrain must keep its attack-move long tap");
    CHECK(wc3_dt_action_for_gesture_intent(
              WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 0,
              WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_RALLY_TO_GOLD_MINE) ==
              WC3_DT_ACTION_NATIVE_LEFT,
          "an uncontrolled selection must keep its selection tap");

    Wc3DtDecision decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_REFUSE,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    CHECK(decision.priority == WC3_DT_PRIORITY_LOW,
          "rally intent changed priority=%d", (int)decision.priority);
    CHECK(decision.reason == WC3_DT_REASON_RALLY_TO_GOLD_MINE,
          "rally intent reason=%d, want RALLY_TO_GOLD_MINE",
          (int)decision.reason);
    CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER,
          "rally intent decision tap=%s, want SMART_ORDER",
          action_name(decision.tap_action));
    CHECK(decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
          "rally intent decision long=%s, want NATIVE_LEFT",
          action_name(decision.long_action));

    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    CHECK(decision.priority == WC3_DT_PRIORITY_FALLBACK,
          "FALLBACK plus intent changed priority=%d",
          (int)decision.priority);
    CHECK(decision.reason == WC3_DT_REASON_FALLBACK,
          "FALLBACK plus intent reason=%d, want FALLBACK",
          (int)decision.reason);
    CHECK(decision.tap_action == WC3_DT_ACTION_NATIVE_LEFT &&
              decision.long_action == WC3_DT_ACTION_SMART_ORDER,
          "FALLBACK plus intent must keep select/order");

    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_ACCEPT_CAPABILITY,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    CHECK(decision.priority == WC3_DT_PRIORITY_LOW &&
              decision.reason == WC3_DT_REASON_TARGET_CANDIDATE,
          "capability accept must keep its candidate reason and priority");
    CHECK(decision.tap_action == WC3_DT_ACTION_NATIVE_LEFT &&
              decision.long_action == WC3_DT_ACTION_SMART_ORDER,
          "capability accept must keep select/order");

    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_ACCEPT_EXECUTION,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    CHECK(decision.priority == WC3_DT_PRIORITY_HIGH &&
              decision.reason == WC3_DT_REASON_TARGET_ACTION,
          "execution accept must remain HIGH target-action");
    CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER &&
              decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
          "execution accept must keep the HIGH layout");

    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_REFUSE,
        WC3_DT_FIELD_TARGET_TERRAIN, WC3_DT_INTENT_RALLY_TO_GOLD_MINE);
    CHECK(decision.reason == WC3_DT_REASON_LOW_ORDER,
          "terrain plus intent must keep the LOW_ORDER reason");
    CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER &&
              decision.long_action == WC3_DT_ACTION_ATTACK_MOVE,
          "terrain plus intent must keep smart-order/attack-move");
}

/*
 * Neutral invulnerable empty-panel policy.  The source/target facts are
 * composed into a separate intent; it never changes the selection verdict,
 * target verdict or priority, and it applies only to the exact controlled
 * LOW controlled-UNIT LOW_ORDER layout.
 */
static void test_neutral_empty_panel_policy(void)
{
    for (uint32_t owner = 0u; owner < 20u; owner++) {
        const int want = owner >= 12u && owner < 16u;
        CHECK(wc3_dt_neutral_owner_slot(owner) == want,
              "neutral owner slot %u=%d, want %d", owner,
              wc3_dt_neutral_owner_slot(owner), want);
    }
    CHECK(wc3_dt_neutral_empty_panel_source_ok(
              1, WC3_DT_SELECTION_LOW, 1),
          "controlled LOW movable selection must pass the source gate");
    CHECK(!wc3_dt_neutral_empty_panel_source_ok(
              0, WC3_DT_SELECTION_LOW, 1),
          "uncontrolled selection must not pass the source gate");
    CHECK(!wc3_dt_neutral_empty_panel_source_ok(
              1, WC3_DT_SELECTION_HIGH, 1),
          "HIGH selection must not pass the source gate");
    CHECK(!wc3_dt_neutral_empty_panel_source_ok(
              1, WC3_DT_SELECTION_FALLBACK, 1),
          "FALLBACK selection must not pass the source gate");
    CHECK(!wc3_dt_neutral_empty_panel_source_ok(
              1, WC3_DT_SELECTION_LOW, 0),
          "non-movable selection must not pass the source gate");

    CHECK(wc3_dt_neutral_empty_panel_intent(1, 12u, 1, 0, 0) ==
              WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL,
          "all native facts must produce the neutral empty-panel intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(1, 15u, 1, 0, 0) ==
              WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL,
          "owner slot 15 must produce the neutral empty-panel intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(0, 12u, 1, 0, 0) ==
              WC3_DT_INTENT_NONE,
          "failed source gate must not produce the intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(1, 11u, 1, 0, 0) ==
              WC3_DT_INTENT_NONE,
          "non-neutral owner must not produce the intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(1, 16u, 1, 0, 0) ==
              WC3_DT_INTENT_NONE,
          "out-of-range owner must not produce the intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(1, 12u, 0, 0, 0) ==
              WC3_DT_INTENT_NONE,
          "non-invulnerable target must not produce the intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(1, 12u, 1, 1, 0) ==
              WC3_DT_INTENT_NONE,
          "selling-capable target must not produce the intent");
    CHECK(wc3_dt_neutral_empty_panel_intent(1, 12u, 1, 0, 1) ==
              WC3_DT_INTENT_NONE,
          "gold-mine target must not produce the neutral empty-panel intent");

    const Wc3DtGestureAction tap = wc3_dt_action_for_gesture_intent(
        WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
        WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    const Wc3DtGestureAction long_tap = wc3_dt_action_for_gesture_intent(
        WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
        WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    CHECK(tap == WC3_DT_ACTION_SMART_ORDER,
          "neutral intent tap=%s, want SMART_ORDER", action_name(tap));
    CHECK(long_tap == WC3_DT_ACTION_NATIVE_LEFT,
          "neutral intent long=%s, want NATIVE_LEFT",
          action_name(long_tap));
    CHECK(wc3_dt_action_for_gesture_intent(
              WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1,
              WC3_DT_PRIORITY_FALLBACK,
              WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL) ==
              WC3_DT_ACTION_NATIVE_LEFT,
          "FALLBACK must keep its safe tap selection");
    CHECK(wc3_dt_action_for_gesture_intent(
              WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 0,
              WC3_DT_PRIORITY_LOW, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL) ==
              WC3_DT_ACTION_NATIVE_LEFT,
          "uncontrolled selection must keep its selection tap");

    Wc3DtDecision decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_REFUSE,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    CHECK(decision.priority == WC3_DT_PRIORITY_LOW,
          "neutral intent changed priority=%d", (int)decision.priority);
    CHECK(decision.target_verdict == WC3_DT_TARGET_REFUSE,
          "neutral intent changed target verdict=%d",
          (int)decision.target_verdict);
    CHECK(decision.reason == WC3_DT_REASON_NEUTRAL_EMPTY_PANEL,
          "neutral intent reason=%d, want NEUTRAL_EMPTY_PANEL",
          (int)decision.reason);
    CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER &&
              decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
          "neutral intent must swap to smart-order/native-left");

    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_HIGH, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    CHECK(decision.priority == WC3_DT_PRIORITY_HIGH &&
              decision.reason == WC3_DT_REASON_SELECTION_HIGH,
          "HIGH plus neutral intent must keep selection-high");
    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    CHECK(decision.priority == WC3_DT_PRIORITY_FALLBACK &&
              decision.reason == WC3_DT_REASON_FALLBACK,
          "FALLBACK plus neutral intent must keep fallback");
    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_ACCEPT_CAPABILITY,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    CHECK(decision.reason == WC3_DT_REASON_TARGET_CANDIDATE &&
              decision.tap_action == WC3_DT_ACTION_NATIVE_LEFT,
          "capability accept must keep its candidate reason and select tap");
    decision = wc3_dt_gesture_decision_intent(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_ACCEPT_EXECUTION,
        WC3_DT_FIELD_TARGET_UNIT, WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL);
    CHECK(decision.priority == WC3_DT_PRIORITY_HIGH &&
              decision.reason == WC3_DT_REASON_TARGET_ACTION,
          "execution accept must remain HIGH target-action");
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
           a->target.gold_mine == b->target.gold_mine &&
           a->target.unit_status == b->target.unit_status &&
           a->target.unit_answer == b->target.unit_answer &&
           a->target.unit_flag == b->target.unit_flag &&
           a->target.descriptor_status == b->target.descriptor_status &&
           a->target.descriptor_answer == b->target.descriptor_answer &&
           a->target.cargo_status == b->target.cargo_status &&
           /* cargo_answer is derived policy output, not device evidence;
            * comparing it would hide collisions in the raw/slot facts. */
           a->target.cargo_facts_present == b->target.cargo_facts_present &&
           a->target.cargo_facts.queried == b->target.cargo_facts.queried &&
           a->target.cargo_facts.raw == b->target.cargo_facts.raw &&
           a->target.cargo_facts.slot_ret ==
               b->target.cargo_facts.slot_ret &&
           a->target.cargo_facts.slot_out ==
               b->target.cargo_facts.slot_out &&
           a->target.cargo_facts.source_gate_known ==
               b->target.cargo_facts.source_gate_known &&
           a->target.cargo_facts.source_gate_answer ==
               b->target.cargo_facts.source_gate_answer;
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
    test_rally_to_gold_mine_policy();
    test_neutral_empty_panel_policy();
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

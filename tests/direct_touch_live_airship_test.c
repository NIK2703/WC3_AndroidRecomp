/*
 * Live airship boarding regression.
 *
 * The 2026-12-01 over-permissive trace at
 * build/device_dt_trace_airship_invalid_20261201.txt contains four
 * controlled taps on the same `nzep` airship.  Every row has the same
 * target and the same named Cargo Hold validator 6F5823F0, which returns
 * the empty-hold shape raw=0xDD, slot_ret=0xDD, slot_out=-1 with
 * source_gate=1/0.  The selected sources are not equivalent:
 *
 *   A/C: unit_answer=0, unit_flag=0  -> a valid boarding source;
 *   B/D: unit_answer=0xDC, unit_flag=1 -> a native refusal.
 *
 * The installed build accepted the zero-gated empty hold for all four
 * sources and observed HIGH/ORDER/SELECT.  That is correct only for A/C.
 * B/D must stay LOW/SELECT/ORDER; tapping an invalid selected source must
 * not dispatch a boarding order.
 *
 * This test therefore pins the captured over-permissive observation and
 * requires the per-row contract.  It fails while the Cargo accept ignores
 * the selected source's unit answer, and it keeps the valid A/C boarding
 * rows green so a blanket refusal cannot pass as a fix.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dt_live_airship_fixture.h"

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
    CHECK(kDtActionScenarioCount == 4,
          "expected four captured airship rows, got %u",
          kDtActionScenarioCount);
    if (kDtActionScenarioCount != 4 || g_failures)
        return 1;

    int saw_valid = 0;
    int saw_invalid = 0;
    int saw_dc = 0;
    int saw_zero = 0;
    int saw_selection_zero = 0;

    for (unsigned i = 0; i < kDtActionScenarioCount; i++) {
        const DtActionScenario *scenario = &kDtActionScenarios[i];
        const Wc3DtNativeTargetSnapshot *snapshot = &scenario->target;
        const int source_valid = snapshot->unit_answer == 0u;
        const int source_refused = snapshot->unit_answer == 0xDCu;
        const int selection_zero =
            strstr(scenario->id, "_selection_zero_") != NULL;

        CHECK(strcmp(scenario->provenance, "device") == 0 && scenario->complete,
              "%s: row is not complete device evidence", scenario->id);
        CHECK(scenario->controlled == 1,
              "%s: selection was not controlled", scenario->id);
        CHECK(scenario->selection == WC3_DT_SELECTION_LOW,
              "%s: selection verdict is not LOW", scenario->id);
        CHECK(scenario->target_kind == WC3_DT_FIELD_TARGET_UNIT,
              "%s: target kind=%d, want UNIT",
              scenario->id, (int)scenario->target_kind);
        CHECK(scenario->target_type == 0x6E7A6570u,
              "%s: target type=%08X, want nzep 6E7A6570",
              scenario->id, scenario->target_type);

        if (source_valid) {
            saw_valid++;
            saw_zero = 1;
            CHECK(snapshot->unit_flag == 0u,
                  "%s: a valid source must answer unit_flag=0, got %u",
                  scenario->id, snapshot->unit_flag);
            CHECK(scenario->selection_result == 0xDCu,
                  "%s: valid row selection result=%08X, want 0xDC",
                  scenario->id, scenario->selection_result);
            CHECK(scenario->expected_priority == WC3_DT_PRIORITY_HIGH &&
                      scenario->expected_tap == WC3_DT_ACTION_SMART_ORDER &&
                      scenario->expected_long == WC3_DT_ACTION_NATIVE_LEFT,
                  "%s: valid row contract is not HIGH/ORDER/SELECT",
                  scenario->id);
        } else if (source_refused) {
            saw_invalid++;
            saw_dc = 1;
            CHECK(snapshot->unit_flag == 1u,
                  "%s: a refused source must answer unit_flag=1, got %u",
                  scenario->id, snapshot->unit_flag);
            if (selection_zero) {
                saw_selection_zero = 1;
                CHECK(scenario->selection_result == 0u,
                      "%s: selection result=%08X, want the captured 0",
                      scenario->id, scenario->selection_result);
            } else {
                CHECK(scenario->selection_result == 0xDCu,
                      "%s: selection result=%08X, want the 0xDC marker",
                      scenario->id, scenario->selection_result);
            }
            CHECK(scenario->expected_priority == WC3_DT_PRIORITY_LOW &&
                      scenario->expected_tap == WC3_DT_ACTION_NATIVE_LEFT &&
                      scenario->expected_long == WC3_DT_ACTION_SMART_ORDER,
                  "%s: refused row contract is not LOW/SELECT/ORDER",
                  scenario->id);
        } else {
            failf("%s: unexpected unit answer %08X",
                  scenario->id, snapshot->unit_answer);
            continue;
        }

        CHECK(snapshot->unit_status == WC3_DT_ADAPTER_OK,
              "%s: native unit query status=%d, want OK",
              scenario->id, (int)snapshot->unit_status);
        CHECK(snapshot->cargo_status == WC3_DT_ADAPTER_OK,
              "%s: Cargo adapter status=%d, want OK",
              scenario->id, (int)snapshot->cargo_status);
        CHECK(snapshot->cargo_class == WC3_DT_CARGO_CLASS_HOLD,
              "%s: Cargo class=%d, want HOLD",
              scenario->id, (int)snapshot->cargo_class);
        CHECK(snapshot->cargo_answer == 0u,
              "%s: captured capacity answer=%08X, want the mapped accept 0",
              scenario->id, snapshot->cargo_answer);
        CHECK(snapshot->cargo_facts_present,
              "%s: live Cargo facts are missing", scenario->id);
        CHECK(snapshot->cargo_facts.queried,
              "%s: live capacity query was not recorded", scenario->id);
        CHECK(snapshot->cargo_facts.raw == 0xDDu &&
                  snapshot->cargo_facts.slot_ret == 0xDDu &&
                  snapshot->cargo_facts.slot_out == 0xFFFFFFFFu,
              "%s: fixture facts are not the captured empty-hold shape "
              "(raw=%08X ret=%08X out=%08X)",
              scenario->id, snapshot->cargo_facts.raw,
              snapshot->cargo_facts.slot_ret,
              snapshot->cargo_facts.slot_out);
        CHECK(snapshot->cargo_facts.source_gate_known == 1 &&
                  snapshot->cargo_facts.source_gate_answer == 0,
              "%s: source gate is not the captured known zero "
              "(known=%d answer=%08X)",
              scenario->id, snapshot->cargo_facts.source_gate_known,
              snapshot->cargo_facts.source_gate_answer);

        CHECK(scenario->observed_valid,
              "%s: captured observed action is missing", scenario->id);
        CHECK(scenario->observed_priority == WC3_DT_PRIORITY_HIGH &&
                  scenario->observed_tap == WC3_DT_ACTION_SMART_ORDER &&
                  scenario->observed_long == WC3_DT_ACTION_NATIVE_LEFT,
              "%s: fixture lost the captured over-permissive action "
              "(observed=%s/%s/%s, want HIGH/ORDER/SELECT)",
              scenario->id,
              priority_name(scenario->observed_priority),
              action_name(scenario->observed_tap),
              action_name(scenario->observed_long));

        const Wc3DtTargetVerdict target =
            wc3_dt_target_verdict(scenario->selection_result, snapshot);
        const Wc3DtDecision decision = wc3_dt_gesture_decision(
            scenario->controlled, scenario->selection, target,
            scenario->target_kind);

        printf("%s: source=%s unit=%08X flag=%u selection=%08X\n",
               scenario->id, source_valid ? "VALID" : "INVALID",
               snapshot->unit_answer, snapshot->unit_flag,
               scenario->selection_result);
        printf("%s: target=%s actual=%s/%s/%s expected=%s/%s/%s "
               "observed=%s/%s/%s\n",
               scenario->id, target_name(target),
               priority_name(decision.priority),
               action_name(decision.tap_action),
               action_name(decision.long_action),
               priority_name(scenario->expected_priority),
               action_name(scenario->expected_tap),
               action_name(scenario->expected_long),
               priority_name(scenario->observed_priority),
               action_name(scenario->observed_tap),
               action_name(scenario->observed_long));

        if (source_valid) {
            CHECK(target == WC3_DT_TARGET_ACCEPT_EXECUTION,
                  "%s: a valid boarding source must be an execution accept, "
                  "got %s (capacity raw=%08X ret=%08X out=%08X gate=%d/%08X)",
                  scenario->id, target_name(target),
                  snapshot->cargo_facts.raw, snapshot->cargo_facts.slot_ret,
                  snapshot->cargo_facts.slot_out,
                  snapshot->cargo_facts.source_gate_known,
                  snapshot->cargo_facts.source_gate_answer);
            CHECK(decision.priority == WC3_DT_PRIORITY_HIGH,
                  "%s: valid tap priority=%s, want HIGH",
                  scenario->id, priority_name(decision.priority));
            CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER,
                  "%s: valid tap action=%s, want ORDER",
                  scenario->id, action_name(decision.tap_action));
            CHECK(decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
                  "%s: valid long action=%s, want SELECT",
                  scenario->id, action_name(decision.long_action));
        } else {
            CHECK(target == WC3_DT_TARGET_REFUSE,
                  "%s: an invalid selected source must be refused, got %s "
                  "(capacity raw=%08X ret=%08X out=%08X gate=%d/%08X)",
                  scenario->id, target_name(target),
                  snapshot->cargo_facts.raw, snapshot->cargo_facts.slot_ret,
                  snapshot->cargo_facts.slot_out,
                  snapshot->cargo_facts.source_gate_known,
                  snapshot->cargo_facts.source_gate_answer);
            CHECK(decision.priority == WC3_DT_PRIORITY_LOW,
                  "%s: invalid tap priority=%s, want LOW",
                  scenario->id, priority_name(decision.priority));
            CHECK(decision.tap_action == WC3_DT_ACTION_NATIVE_LEFT,
                  "%s: invalid tap action=%s, want SELECT",
                  scenario->id, action_name(decision.tap_action));
            CHECK(decision.long_action == WC3_DT_ACTION_SMART_ORDER,
                  "%s: invalid long action=%s, want ORDER",
                  scenario->id, action_name(decision.long_action));
        }

        CHECK(decision.priority == scenario->expected_priority &&
                  decision.tap_action == scenario->expected_tap &&
                  decision.long_action == scenario->expected_long,
              "%s: policy does not match the fixture contract", scenario->id);
    }

    CHECK(saw_valid == 2,
          "airship rows must cover two valid boarding sources, got %d",
          saw_valid);
    CHECK(saw_invalid == 2,
          "airship rows must cover two refused sources, got %d", saw_invalid);
    CHECK(saw_dc && saw_zero,
          "airship rows must cover both captured unit answers 0xDC and 0");
    CHECK(saw_selection_zero,
          "airship rows must cover the captured selection result 0");

    if (g_failures) {
        fprintf(stderr,
                "live airship: %d failure(s); an invalid selected source "
                "still orders boarding, or a valid source no longer does\n",
                g_failures);
        return 1;
    }
    printf("live airship: PASS\n");
    return 0;
}

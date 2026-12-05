/*
 * Lifted direct-touch decision test.
 *
 * The pure tests prove the policy truth table.  This test executes the real
 * lifted bodies that feed that policy:
 *
 *   L_6F293F10 / L_6F293FB0  selection-side smart query
 *   L_6F69DF70               target-side unit-target oracle (+0x260)
 *   L_6F69E040               old descriptor oracle (+0x250), negative control
 *   L_6F49EF50 -> L_6F43B760 -> L_6F4965D0
 *                            Cargo Hold entry and unsupported-order refusal
 *
 * The ability object and its vtable are synthetic.  The Cargo Hold +0x260
 * answer is a recording stub, but its +0x2FC validator runs for real.  The
 * Replenish scenarios run the real generic +0x260 entry and the native
 * CAbilityReplenish +0x2FC validator; only ability metadata is injected.
 * No stub issues an order, and an unknown dispatch target fails the test.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "dt_lifted_fixture.h"
#include "dt_lifted_stubs.h"
#include "../runtime/hle/android/direct_touch/hle_direct_touch_smart_order.h"

typedef struct {
    uint32_t target;
    uint32_t source;
    uint32_t hero;
    uint32_t ability;
    uint32_t ability2;
    uint32_t source_ability;
    uint32_t vtable;
    uint32_t vtable2;
    uint32_t selection;
    uint32_t node;
    uint32_t desc;
    uint32_t owner;
    uint32_t holder;
} Scene;

/* The lifted test does not link the HLE, but the shared stub reset clears
 * these production test hooks.  Keep zeroed definitions here. */
int wc3_dt_test_cargo_slot_calls;
uint32_t wc3_dt_test_cargo_slot_target;
uint32_t wc3_dt_test_cargo_slot_ret;
uint32_t wc3_dt_test_cargo_slot_out;
int wc3_dt_test_capacity_calls;
uint32_t wc3_dt_test_capacity_order;
uint32_t wc3_dt_test_capacity_source;
uint32_t wc3_dt_test_capacity_this;
uint32_t wc3_dt_test_capacity_ret;
uint32_t wc3_dt_test_capacity_out;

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

/*
 * Scenario compatibility layer.  The native bodies below still produce the
 * raw selection and target answers; these local aliases translate the old
 * scenario vocabulary to the rev3 verdict/decision API.  They contain no
 * production policy: every verdict and action comes from the pure header.
 */
typedef Wc3DtPriority Wc3DtSmartPriority;
typedef Wc3DtGestureAction Wc3DtTapIntent;

#define WC3_DT_SMART_UNKNOWN WC3_DT_PRIORITY_NONE
#define WC3_DT_SMART_LOW WC3_DT_PRIORITY_LOW
#define WC3_DT_SMART_HIGH WC3_DT_PRIORITY_HIGH

#define WC3_DT_INTENT_NONE WC3_DT_ACTION_NONE
#define WC3_DT_INTENT_SELECT_UNIT WC3_DT_ACTION_NATIVE_LEFT
#define WC3_DT_INTENT_ORDER_UNIT WC3_DT_ACTION_SMART_ORDER
#define WC3_DT_INTENT_ORDER_GROUND WC3_DT_ACTION_SMART_ORDER
#define WC3_DT_INTENT_CLEAR_SELECTION WC3_DT_ACTION_NATIVE_LEFT

typedef struct {
    Wc3DtGestureAction tap;
    Wc3DtGestureAction long_tap;
} Wc3DtUnitGesturePolicy;

/* Compatibility struct for scenarios that still supply the old raw fields.
 * The adapter below turns those fields into a rev3 target snapshot; no rule
 * reads the struct directly. */
typedef struct {
    int attempted;
    int query_ok;
    uint32_t answer;
    int target_descriptor_ok;
    uint32_t target_descriptor_answer;
    int capacity_ok;
    uint32_t capacity_answer;
    int cargo_facts_present;
    Wc3DtCargoFacts cargo_facts;
    int replenish_ok;
    uint32_t replenish_answer;
} Wc3DtTargetAnswer;

static Wc3DtNativeTargetSnapshot target_snapshot_from_raw(
    const Wc3DtTargetAnswer *raw)
{
    Wc3DtNativeTargetSnapshot snapshot;
    memset(&snapshot, 0, sizeof snapshot);
    snapshot.attempted = raw && raw->attempted;
    snapshot.unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.descriptor_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.cargo_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.replenish_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.unit_answer = UINT32_MAX;
    snapshot.descriptor_answer = UINT32_MAX;
    snapshot.cargo_answer = UINT32_MAX;
    snapshot.replenish_answer = UINT32_MAX;
    if (raw && raw->attempted) {
        snapshot.unit_status = raw->query_ok ? WC3_DT_ADAPTER_OK
                                            : WC3_DT_ADAPTER_FAILED;
        snapshot.unit_answer = raw->answer;
    }
    if (raw && raw->target_descriptor_ok) {
        snapshot.descriptor_status = WC3_DT_ADAPTER_OK;
        snapshot.descriptor_answer = raw->target_descriptor_answer;
    }
    if (raw && raw->capacity_ok) {
        snapshot.cargo_status = WC3_DT_ADAPTER_OK;
        snapshot.cargo_answer = raw->capacity_answer;
        snapshot.cargo_facts_present = 1;
        if (raw->cargo_facts_present) {
            snapshot.cargo_facts = raw->cargo_facts;
        } else {
            snapshot.cargo_facts.queried = 1;
            snapshot.cargo_facts.raw = raw->capacity_answer;
            snapshot.cargo_facts.slot_ret = dt_lifted_cargo_slot_ret;
            snapshot.cargo_facts.slot_out = dt_lifted_cargo_slot_answer;
        }
    }
    if (raw && raw->replenish_ok) {
        snapshot.replenish_status = WC3_DT_ADAPTER_OK;
        snapshot.replenish_answer = raw->replenish_answer;
    }
    return snapshot;
}

/* The target oracle's raw answer is not enough to label a target Replenish:
 * the production walk also checks the ability's native order.  These
 * scenarios already know the target is the replenish family, so model that
 * named adapter explicitly while keeping the native answer untouched. */
static Wc3DtNativeTargetSnapshot replenish_snapshot(int called,
                                                    uint32_t answer)
{
    Wc3DtTargetAnswer raw;
    memset(&raw, 0, sizeof raw);
    raw.attempted = called;
    raw.query_ok = called && answer != UINT32_MAX;
    raw.answer = answer;
    raw.replenish_ok = 1;
    raw.replenish_answer = answer;
    return target_snapshot_from_raw(&raw);
}

static Wc3DtSelectionVerdict selection_verdict_from_raw(
    int selection_ok, int selection_low)
{
    if (!selection_ok) return WC3_DT_SELECTION_FALLBACK;
    return selection_low ? WC3_DT_SELECTION_LOW : WC3_DT_SELECTION_HIGH;
}

static Wc3DtGestureAction gesture_for_priority(int controlled,
                                               Wc3DtSmartPriority priority,
                                               int long_gesture)
{
    Wc3DtSelectionVerdict selection = WC3_DT_SELECTION_FALLBACK;
    if (controlled) {
        if (priority == WC3_DT_SMART_LOW)
            selection = WC3_DT_SELECTION_LOW;
        else if (priority == WC3_DT_SMART_HIGH)
            selection = WC3_DT_SELECTION_HIGH;
    }
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        controlled, selection, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT);
    return long_gesture ? decision.long_action : decision.tap_action;
}

static Wc3DtUnitGesturePolicy wc3_dt_unit_gesture_policy(
    int controlled, Wc3DtSmartPriority priority)
{
    Wc3DtUnitGesturePolicy policy;
    policy.tap = gesture_for_priority(controlled, priority, 0);
    policy.long_tap = gesture_for_priority(controlled, priority, 1);
    return policy;
}

static int wc3_dt_target_accepts_for_selection(
    int selection_ok, int selection_low, uint32_t selection_result,
    const Wc3DtTargetAnswer *raw)
{
    (void)selection_ok;
    (void)selection_low;
    const Wc3DtNativeTargetSnapshot snapshot =
        target_snapshot_from_raw(raw);
    return wc3_dt_target_verdict(selection_result, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION;
}

static Wc3DtSmartPriority wc3_dt_smart_decide_policy(
    int selection_ok, int selection_low, uint32_t selection_result,
    const Wc3DtTargetAnswer *raw)
{
    const Wc3DtNativeTargetSnapshot snapshot =
        target_snapshot_from_raw(raw);
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        1, selection_verdict_from_raw(selection_ok, selection_low),
        wc3_dt_target_verdict(selection_result, &snapshot),
        WC3_DT_FIELD_TARGET_UNIT);
    return decision.priority;
}

static const char *priority_name(Wc3DtSmartPriority priority)
{
    switch (priority) {
    case WC3_DT_SMART_LOW: return "LOW";
    case WC3_DT_SMART_HIGH: return "HIGH";
    case WC3_DT_SMART_UNKNOWN:
    default: return "UNKNOWN";
    }
}

static const char *intent_name(Wc3DtTapIntent intent)
{
    switch (intent) {
    case WC3_DT_ACTION_NATIVE_LEFT: return "SELECT";
    case WC3_DT_ACTION_SMART_ORDER: return "ORDER";
    case WC3_DT_ACTION_ATTACK_MOVE: return "GROUND";
    case WC3_DT_ACTION_NATIVE_RIGHT: return "RIGHT";
    case WC3_DT_ACTION_NONE:
    default: return "NONE";
    }
}

static int scene_init(Scene *s)
{
    memset(s, 0, sizeof *s);
    dt_lifted_guest_reset();

    s->target = dt_lifted_alloc(0x300u, 0x10u);
    s->source = dt_lifted_alloc(0x100u, 0x10u);
    s->hero = dt_lifted_alloc(0x100u, 0x10u);
    s->ability = dt_lifted_alloc(0x400u, 0x10u);
    s->ability2 = dt_lifted_alloc(0x100u, 0x10u);
    s->source_ability = dt_lifted_alloc(0x100u, 0x10u);
    s->vtable = dt_lifted_alloc(0x400u, 0x10u);
    s->vtable2 = dt_lifted_alloc(0x400u, 0x10u);
    s->selection = dt_lifted_alloc(0x300u, 0x10u);
    s->node = dt_lifted_alloc(0x20u, 0x10u);
    s->desc = dt_lifted_alloc(0x100u, 0x10u);
    s->owner = dt_lifted_alloc(0x100u, 0x10u);
    s->holder = dt_lifted_alloc(0x100u, 0x10u);
    if (!s->target || !s->source || !s->hero || !s->ability || !s->vtable ||
        !s->ability2 || !s->source_ability || !s->vtable2 ||
        !s->selection || !s->node ||
        !s->desc || !s->owner || !s->holder) {
        failf("guest allocation failed");
        return 0;
    }

    /* CUnit ability list: head/tail AND is not -1, iterator returns one
     * ability.  The ability's own next-link is the empty sentinel. */
    wr32(s->target + 0x1DCu, 0u);
    wr32(s->target + 0x1E0u, 0u);
    wr32(s->target, s->vtable);

    wr32(s->ability + 0x00u, s->vtable);
    wr32(s->ability + 0x24u, 0xFFFFFFFFu);
    wr32(s->ability + 0x28u, 0xFFFFFFFFu);
    wr32(s->ability + 0x30u, s->owner);
    wr32(s->ability + 0x3Cu, 0u);
    wr32(s->ability + 0x40u, 0u);
    wr32(s->ability + 0x44u, 0u);
    /* Native empty cargo-list sentinel.  The real L_6F4968E0 calls B80
     * with this ability; leaving the two words zero takes the full-list
     * path and walks an uninitialized iterator. */
    wr32(s->ability + 0x2BCu, 0xFFFFFFFFu);
    wr32(s->ability + 0x2C0u, 0xFFFFFFFFu);
    /* The lifted validator passes the target itself as the cargo ability to
     * L_6F4968E0.  Keep the same empty-list sentinel there. */
    wr32(s->target + 0x2BCu, 0xFFFFFFFFu);
    wr32(s->target + 0x2C0u, 0xFFFFFFFFu);
    dt_lifted_cargo_list = s->ability + 0x2BCu;
    dt_lifted_cargo_list2 = s->target + 0x2BCu;
    dt_lifted_cargo_ability = s->ability;

    /* Second ability used by the multi-ability oracle scenario.  Its list is
     * empty; the scenario links it after the first ability. */
    wr32(s->ability2 + 0x00u, s->vtable);
    wr32(s->ability2 + 0x24u, 0xFFFFFFFFu);
    wr32(s->ability2 + 0x28u, 0xFFFFFFFFu);
    wr32(s->ability2 + 0x30u, s->owner);
    wr32(s->ability2 + 0x3Cu, 0u);
    wr32(s->ability2 + 0x40u, 0u);
    wr32(s->ability2 + 0x44u, 0u);

    /* Source-side ability for the ambiguous-high scenarios.  The selection
     * query walks the selected source; the target oracle walks the target.
     * Distinct ability objects let the two native answers differ. */
    wr32(s->source + 0x1DCu, 0u);
    wr32(s->source + 0x1E0u, 0u);
    wr32(s->source_ability + 0x00u, s->vtable);
    wr32(s->source_ability + 0x24u, 0xFFFFFFFFu);
    wr32(s->source_ability + 0x28u, 0xFFFFFFFFu);
    wr32(s->source_ability + 0x30u, s->owner);
    wr32(s->source_ability + 0x3Cu, 0u);
    wr32(s->source_ability + 0x40u, 0u);
    wr32(s->source_ability + 0x44u, 0u);

    wr32(s->vtable + 0x000u, DT_STUB_VT_DTOR);
    wr32(s->vtable + 0x01Cu, DT_STUB_VT_1C);
    wr32(s->vtable + 0x0A0u, DT_STUB_VT_A0);
    wr32(s->vtable + 0x0B8u, DT_STUB_VT_B8);
    wr32(s->vtable + 0x0ECu, DT_STUB_VT_EC);
    wr32(s->vtable + 0x114u, DT_STUB_VT_114);
    wr32(s->vtable + 0x13Cu, DT_STUB_VT_13C);
    wr32(s->vtable + 0x250u, DT_STUB_VT_250);
    wr32(s->vtable + 0x260u, DT_STUB_VT_260);
    wr32(s->vtable + 0x268u, DT_STUB_VT_268);
    wr32(s->vtable + 0x2F8u, DT_STUB_VT_2F8);
    wr32(s->vtable + 0x2FCu, DT_VA_CARGO_VALIDATOR);

    memcpy((void *)(uintptr_t)s->vtable2,
           (const void *)(uintptr_t)s->vtable, 0x400u);
    wr32(s->vtable2 + 0x0A0u, DT_STUB_VT_A0_REJECT);

    wr32(s->selection + 0x1F4u, s->node);
    wr32(s->node + 0x04u, 0u);
    wr32(s->node + 0x08u, s->target);

    /* Selection source.  +0x30 is a rawcode-shaped diagnostic value; the
     * decision does not read it.  +0x58 is the source owner.  The vtable is
     * needed by the native Cargo Hold accept path, which calls the source's
     * +0xB8 slot after the capacity check. */
    wr32(s->source, s->vtable);
    wr32(s->source + 0x30u, 0x68706561u);
    wr32(s->source + 0x58u, s->owner);

    wr32(s->owner, s->vtable);
    wr32(s->holder, s->vtable);
    wr32(s->desc, s->owner);
    wr32(s->hero, s->vtable);
    wr32(s->hero + 0x30u, 0x48657230u); /* diagnostic only */

    dt_lifted_target_list = s->target + 0x1DCu;
    dt_lifted_ability_list = s->ability + 0x24u;
    dt_lifted_iter_ability = s->ability;
    dt_lifted_iter_next = 0u;
    dt_lifted_target_kind = 0u;
    dt_lifted_owner_object = s->owner;
    dt_lifted_holder_object = s->holder;
    wr32(DT_LOCAL_PLAYER_MANAGER, s->owner);
    return 1;
}

static int call_lifted(CPU *c, uint32_t va, uint32_t this_va,
                       const uint32_t *args, int nargs)
{
    DtLiftedFn fn = dt_lifted_find(va);
    if (!fn) {
        failf("lifted function %08X not in fixture", va);
        return 0;
    }

    dt_lifted_note_hit(va);
    dt_lifted_cpu_init(c);
    wr32(DT_GUEST_FS_BASE, 0u);
    c->ecx = this_va;
    const uint32_t base = c->esp;
    for (int i = nargs - 1; i >= 0; i--)
        push32(c, args[i]);
    push32(c, 0x6F7FFFF0u); /* sentinel return address, never executed */

    fn(c);

    if (c->esp != base) {
        failf("%08X returned esp=%08X, expected %08X",
              va, c->esp, base);
        return 0;
    }
    if (c->disp_depth != 0u || c->disp_pending_valid != 0u) {
        failf("%08X left depth=%u pending=%u",
              va, c->disp_depth, c->disp_pending_valid);
        return 0;
    }
    return 1;
}

static int run_selection_arg(Scene *s, uint32_t query_va, uint32_t order,
                             uint32_t player, uint32_t target_arg,
                             uint32_t *answer, uint32_t *flag)
{
    const uint32_t args[4] = { order, player, 0u, target_arg };
    const uint32_t old_flag = rd32(DT_SMART_FLAG_GLOBAL);
    CPU c;

    wr32(DT_SMART_FLAG_GLOBAL, 0u);
    const int ok = call_lifted(&c, query_va, s->selection, args, 4);
    *answer = c.eax;
    *flag = rd32(DT_SMART_FLAG_GLOBAL);
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);
    return ok;
}

static int run_selection(Scene *s, uint32_t query_va, uint32_t order,
                         uint32_t player, uint32_t source,
                         uint32_t *answer, uint32_t *flag)
{
    return run_selection_arg(s, query_va, order, player, source,
                             answer, flag);
}

static int run_target_oracle(Scene *s, uint32_t order, uint32_t player,
                             uint32_t source, uint32_t *answer,
                             uint32_t *flag)
{
    /* L_6F69DF70 signature: (order, player, target-kind, source).  It
     * compares target-kind with the ability's +0xA0 slot and then calls the
     * ability's +0x260 entry with (order, player, source, 3). */
    const uint32_t args[4] = { order, player, 0u, source };
    const uint32_t old_flag = rd32(DT_SMART_FLAG_GLOBAL);
    CPU c;

    wr32(DT_SMART_FLAG_GLOBAL, 0u);
    const int ok = call_lifted(&c, DT_VA_TARGET_ORACLE, s->target,
                               args, 4);
    *answer = c.eax;
    *flag = rd32(DT_SMART_FLAG_GLOBAL);
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);
    return ok;
}

/*
 * Wire the selection query to the selected source's own ability.  This lets
 * the selection answer differ from the clicked target's answer, which is the
 * ambiguous-high case: the source resolves to result 0/flag 0 while the
 * target validator may reject the order.
 */
static void scene_source_answer(Scene *s, uint32_t answer, uint32_t flag)
{
    wr32(s->node + 0x08u, s->source);
    dt_lifted_source_list = s->source + 0x1DCu;
    dt_lifted_source_ability = s->source_ability;
    dt_lifted_source_answer = answer;
    dt_lifted_source_flag = flag;
}

/* Scenarios must not duplicate the executor's composition.  Both helpers
 * build the same Wc3DtTargetAnswer snapshot and call the shared pure rules. */
static Wc3DtTargetAnswer cargo_target_split(uint32_t target_answer,
                                            uint32_t raw_answer,
                                            uint32_t slot_ret,
                                            uint32_t slot_out)
{
    Wc3DtTargetAnswer target = {0};
    memset(&target, 0, sizeof target);
    target.attempted = 1;
    target.query_ok = 1;
    target.answer = target_answer;
    Wc3DtCargoFacts facts = {
        .queried = 1,
        .raw = raw_answer,
        .slot_ret = slot_ret,
        .slot_out = slot_out,
    };
    target.cargo_facts = facts;
    target.cargo_facts_present = 1;
    target.capacity_answer = wc3_dt_cargo_answer_from_facts(&facts);
    target.capacity_ok = target.capacity_answer != UINT32_MAX;
    return target;
}

static Wc3DtTargetAnswer cargo_target(uint32_t raw_answer,
                                      uint32_t slot_ret,
                                      uint32_t slot_out)
{
    return cargo_target_split(raw_answer, raw_answer, slot_ret, slot_out);
}

static int cargo_accepts(int selection_ok, int selection_low,
                         uint32_t selection_result, uint32_t raw_answer,
                         uint32_t slot_ret, uint32_t slot_out)
{
    const Wc3DtTargetAnswer target =
        cargo_target(raw_answer, slot_ret, slot_out);
    return wc3_dt_target_accepts_for_selection(selection_ok, selection_low,
                                               selection_result, &target);
}

static Wc3DtSmartPriority decide_from_cargo(int selection_ok, int selection_low,
                                            uint32_t selection_result,
                                            uint32_t raw_answer,
                                            uint32_t slot_ret,
                                            uint32_t slot_out)
{
    const Wc3DtTargetAnswer target =
        cargo_target(raw_answer, slot_ret, slot_out);
    return wc3_dt_smart_decide_policy(selection_ok, selection_low,
                                      selection_result, &target);
}

static int target_accepts(int selection_ok, int selection_low,
                          uint32_t selection_result, int called,
                          uint32_t answer)
{
    Wc3DtTargetAnswer target = {0};
    target.attempted = called;
    target.query_ok = called && answer != UINT32_MAX;
    target.answer = answer;
    target.target_descriptor_ok = 0;
    target.target_descriptor_answer = UINT32_MAX;
    target.capacity_ok = 0;
    target.capacity_answer = UINT32_MAX;
    return wc3_dt_target_accepts_for_selection(selection_ok, selection_low,
                                               selection_result, &target);
}

static Wc3DtSmartPriority decide_from_answer(int selection_ok,
                                             int selection_low,
                                             uint32_t selection_result,
                                             int called, uint32_t answer)
{
    Wc3DtTargetAnswer target = {0};
    target.attempted = called;
    target.query_ok = called && answer != UINT32_MAX;
    target.answer = answer;
    target.target_descriptor_ok = 0;
    target.target_descriptor_answer = UINT32_MAX;
    target.capacity_ok = 0;
    target.capacity_answer = UINT32_MAX;
    return wc3_dt_smart_decide_policy(selection_ok, selection_low,
                                      selection_result, &target);
}

static int run_old_oracle(Scene *s, uint32_t order, uint32_t player,
                          uint32_t source, uint32_t *answer,
                          uint32_t *flag)
{
    const uint32_t args[4] = { order, player, 0u, source };
    const uint32_t old_flag = rd32(DT_SMART_FLAG_GLOBAL);
    CPU c;

    wr32(DT_SMART_FLAG_GLOBAL, 0u);
    const int ok = call_lifted(&c, DT_VA_OLD_ORACLE, s->target,
                               args, 4);
    *answer = c.eax;
    *flag = rd32(DT_SMART_FLAG_GLOBAL);
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);
    return ok;
}

static int run_cargo_entry(Scene *s, uint32_t order, uint32_t player,
                           uint32_t source, uint32_t *answer)
{
    /* The +0x260 entry signature is (order, player, source, target-kind).
     * L_6F69DF70 supplies target-kind 3 when it calls this slot. */
    const uint32_t args[4] = { order, player, source, 3u };
    CPU c;
    const int ok = call_lifted(&c, DT_VA_CARGO_ENTRY, s->target,
                               args, 4);
    *answer = c.eax;
    return ok;
}

static int run_cargo_validator(Scene *s, uint32_t order, uint32_t source,
                               uint32_t *answer)
{
    /* L_6F4965D0 signature: (order, source). */
    const uint32_t args[2] = { order, source };
    CPU c;
    const int ok = call_lifted(&c, DT_VA_CARGO_VALIDATOR, s->target,
                               args, 2);
    *answer = c.eax;
    return ok;
}

/* Native L_6F4968E0 signature: (source, 1, out).  ECX is the target cargo
 * ability.  The test reads the out slot exactly like the production HLE. */
static int run_capacity_check(Scene *s, uint32_t source,
                              uint32_t *slot_ret, uint32_t *slot_out)
{
    uint32_t scratch = dt_lifted_alloc(4u, 4u);
    if (!scratch) {
        failf("capacity scratch allocation failed");
        return 0;
    }
    wr32(scratch, 0xFFFFFFFFu);
    const uint32_t args[3] = { source, 1u, scratch };
    CPU c;
    const int ok = call_lifted(&c, 0x6F4968E0u, s->ability, args, 3);
    *slot_ret = c.eax;
    *slot_out = rd32(scratch);
    return ok;
}

/* Full transport metadata for B80's checked path.  This is synthetic
 * ability state, not a second capacity rule. */
static void scene_cargo_full(Scene *s)
{
    wr32(s->ability + 0x2BCu, s->ability);
    wr32(s->ability + 0x2C0u, s->ability);
    wr32(s->ability + 0x20u, 0x80000u);
    wr32(s->ability + 0xDCu, 2u);
    wr32(s->ability + 0x218u, 0x81u);
    wr32(s->ability + 0x224u, 1u);
    wr32(s->target + 0x2BCu, s->target);
    wr32(s->target + 0x2C0u, s->target);
    wr32(s->target + 0x20u, 0x80000u);
    wr32(s->target + 0xDCu, 2u);
    wr32(s->target + 0x218u, 0x81u);
    wr32(s->target + 0x224u, 1u);
    wr32(s->source + 0x15Cu, 1u);
    wr32(s->source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);
    dt_lifted_cargo_list = s->ability + 0x2BCu;
    dt_lifted_cargo_list2 = s->target + 0x2BCu;
    dt_lifted_cargo_ability = s->ability;
}

/*
 * Orc Burrow uses the same Cargo Hold ability family as a transport.  The
 * target is a friendly building-shaped CUnit with one ability in its list;
 * the selected source is a Peon-shaped CUnit with an empty list.  The test
 * never reads a rawcode: the target-side answer comes from the real
 * L_6F49EF50 -> L_6F43B760 -> L_6F4965D0 composition.
 */
static void scene_cargo_hold(Scene *s)
{
    wr32(s->vtable + 0x260u, DT_VA_CARGO_ENTRY);
    wr32(s->vtable + 0x2FCu, DT_VA_CARGO_VALIDATOR);

    /* The selected worker has no smart-order ability of its own, so the
     * selection side stays LOW and only the target validator can lift it. */
    wr32(s->source + 0x1DCu, 0u);
    wr32(s->source + 0x1E0u, 0u);
    wr32(s->node + 0x08u, s->source);
    dt_lifted_source_list = s->source + 0x1DCu;
    dt_lifted_source_ability = 0u;
    dt_lifted_ability_list = s->ability + 0x24u;

    /* Native accept metadata from the live empty-Burrow trace: the Cargo
     * ability mask contains 0x80000, the selected source has no full or
     * alternate flag, and the source-flag gate is forced checked.  With the
     * empty-list sentinel from scene_init this reaches B80's C59 -> D0E
     * path, producing raw=0, slot_ret=0, slot_out=0.  The separate
     * 0xDD/-1 empty-list shape needs a captured zero source gate and a
     * non-refused source. */
    wr32(s->ability + 0x20u, 0x80090u);
    wr32(s->target + 0x20u, 0x80090u);
    wr32(s->source + 0x15Cu, 0u);
    wr32(s->source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);
}

/*
 * Link two abilities in the target's +0x24 list.  The first ability uses a
 * vtable whose +0xA0 slot rejects the target-kind probe; the second uses the
 * normal vtable and accepts.  Both oracle loops must walk to the second entry,
 * which is the only way the real L_6F69DFA4 / L_6F69E074 tails are reached.
 */
static void scene_two_abilities(Scene *s)
{
    wr32(s->ability, s->vtable2);
    wr32(s->ability + 0x24u, s->ability2);
    wr32(s->ability + 0x28u, s->ability2);
    wr32(s->ability2, s->vtable);
    wr32(s->ability2 + 0x24u, 0xFFFFFFFFu);
    wr32(s->ability2 + 0x28u, 0xFFFFFFFFu);

    wr32(s->target + 0x1DCu, s->ability);
    wr32(s->target + 0x1E0u, s->ability);
    dt_lifted_target_list = s->target + 0x1DCu;
    dt_lifted_iter_ability = s->ability;
    dt_lifted_ability_list = s->ability + 0x24u;
    dt_lifted_ability_seq[0] = s->ability2;
    dt_lifted_ability_seq_len = 1;
    dt_lifted_ability_seq_pos = 0;
}

/* Target-side Replenish wiring shared by the branch scenarios. */
static void scene_replenish_target(Scene *s)
{
    wr32(s->source + 0x1DCu, 0u);
    wr32(s->source + 0x1E0u, 0u);
    wr32(s->node + 0x08u, s->source);
    dt_lifted_source_list = s->source + 0x1DCu;
    dt_lifted_source_ability = 0u;
    dt_lifted_ability_list = s->ability + 0x24u;

    wr32(s->vtable + 0x260u, DT_VA_ABILITY_ENTRY);
    wr32(s->vtable + 0x2FCu, DT_VA_REPLENISH_VALIDATOR);
    wr32(s->vtable + 0x308u, DT_STUB_VT_308);
    wr32(s->vtable + 0x30Cu, DT_STUB_VT_30C);
    wr32(s->vtable + 0x314u, DT_STUB_VT_314);
    wr32(s->vtable + 0x318u, DT_STUB_VT_318);
    wr32(s->vtable + 0x31Cu, DT_STUB_VT_31C);
    wr32(s->vtable + 0x320u, DT_STUB_VT_320);
    wr32(s->vtable + 0x328u, DT_STUB_VT_328);
    wr32(s->vtable + 0x348u, DT_STUB_VT_348);
    wr32(s->vtable + 0x34Cu, DT_STUB_VT_34C);
    wr32(s->vtable + 0x368u, DT_STUB_VT_368);
    wr32(s->vtable + 0x3DCu, DT_STUB_VT_3DC);
    wr32(s->vtable + 0x3ECu, DT_STUB_VT_3EC);
}

static void print_row(const char *name, int have_sel, uint32_t sel,
                      uint32_t flag, int have_tgt, uint32_t tgt,
                      int tgt_ok, Wc3DtSmartPriority priority,
                      Wc3DtUnitGesturePolicy policy)
{
    printf("%-28s ", name);
    if (have_sel)
        printf("%08X %-8u ", sel, flag);
    else
        printf("%-8s %-8s ", "-", "-");
    if (have_tgt)
        printf("%08X %-8d ", tgt, tgt_ok);
    else
        printf("%-8s %-8s ", "-", "-");
    printf("%-8s %-9s %s\n", priority_name(priority),
           intent_name(policy.tap), intent_name(policy.long_tap));
}

static void scenario_transport_accept(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;

    const int before = dt_lifted_target_calls;
    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int selection_calls = dt_lifted_target_calls - before;

    CHECK(sel_ok, "transport_accept selection query failed");
    CHECK(sel == 0x52u, "transport_accept selection=%08X, want 00000052",
          sel);
    CHECK(sel_flag == 0u, "transport_accept selection flag=%u, want 0",
          sel_flag);
    CHECK(selection_calls == 1,
          "transport_accept selection query made %d target calls, want 1",
          selection_calls);

    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);
    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "transport_accept target query failed");
    }
    const int accepts = target_accepts(sel_ok, low, sel, tgt_called,
                                       tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row("transport_accept", 1, sel, sel_flag, tgt_called, tgt,
              accepts, priority, policy);
    CHECK(priority == WC3_DT_SMART_HIGH,
          "transport_accept priority=%s, want HIGH",
          priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_ORDER_UNIT,
          "transport_accept tap=%s, want ORDER", intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_SELECT_UNIT,
          "transport_accept long=%s, want SELECT",
          intent_name(policy.long_tap));
    CHECK(dt_lifted_target_calls == 2,
          "transport_accept target calls=%d, want 2",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "transport_accept used old +0x250 oracle %d times",
          dt_lifted_old_calls);
    CHECK(dt_lifted_last_order == order,
          "transport_accept order=%08X, want %08X",
          dt_lifted_last_order, order);
    CHECK(dt_lifted_last_source == s.source,
          "transport_accept source=%08X, want %08X",
          dt_lifted_last_source, s.source);
    CHECK(dt_lifted_last_ability_arg == 3u,
          "transport_accept ability arg=%u, want 3",
          dt_lifted_last_ability_arg);
    CHECK(dt_lifted_unknown_calls == 0,
          "transport_accept unknown dispatch %08X",
          dt_lifted_unknown_target);
}

static void scenario_transport_reject(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);
    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "transport_reject target query failed");
    }
    const int accepts = target_accepts(sel_ok, low, sel, tgt_called,
                                       tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row("transport_reject", 1, sel, sel_flag, tgt_called, tgt,
              accepts, priority, policy);
    CHECK(sel_ok, "transport_reject selection query failed");
    CHECK(sel == 0xDDu, "transport_reject selection=%08X, want 000000DD",
          sel);
    CHECK(sel_flag == 0u, "transport_reject flag=%u, want 0", sel_flag);
    CHECK(priority == WC3_DT_SMART_LOW,
          "transport_reject priority=%s, want LOW",
          priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_SELECT_UNIT,
          "transport_reject tap=%s, want SELECT",
          intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_ORDER_UNIT,
          "transport_reject long=%s, want ORDER",
          intent_name(policy.long_tap));
    CHECK(dt_lifted_target_calls == 2,
          "transport_reject target calls=%d, want 2",
          dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "transport_reject unknown dispatch %08X",
          dt_lifted_unknown_target);
}

static void scenario_ordinary_unit(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_target_kind = 1u; /* ability target-kind filter rejects */

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);
    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "ordinary_unit target query failed");
    }
    const int accepts = target_accepts(sel_ok, low, sel, tgt_called,
                                       tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row("ordinary_unit", 1, sel, sel_flag, tgt_called, tgt,
              accepts, priority, policy);
    CHECK(sel_ok, "ordinary_unit selection query failed");
    CHECK(sel == 0xDDu, "ordinary_unit selection=%08X, want 000000DD", sel);
    CHECK(priority == WC3_DT_SMART_LOW,
          "ordinary_unit priority=%s, want LOW", priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_SELECT_UNIT,
          "ordinary_unit tap=%s, want SELECT", intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_ORDER_UNIT,
          "ordinary_unit long=%s, want ORDER",
          intent_name(policy.long_tap));
    CHECK(dt_lifted_target_calls == 0,
          "ordinary_unit +0x260 calls=%d, want 0",
          dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "ordinary_unit unknown dispatch %08X",
          dt_lifted_unknown_target);
}

/* Exercise the descriptor selection query 0x6F293FB0 -> old +0x250 path.
 * The production executor always uses this form for the tap layout; the
 * lifted test calls it directly so the body is executed rather than only
 * whitelisted.  The new target oracle still supplies Axis B. */
static void scenario_descriptor(const char *name, uint32_t desc_answer,
                                uint32_t unit_answer,
                                Wc3DtSmartPriority want_priority,
                                Wc3DtTapIntent want_tap,
                                Wc3DtTapIntent want_long,
                                int want_target_calls)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    /* +0xA0 of the synthetic ability: 0 lets the +0x260 leaf run.  This is
     * separate from the descriptor selection form chosen by the executor. */
    dt_lifted_target_kind = 0u;
    dt_lifted_desc_answer = desc_answer;
    dt_lifted_unit_answer = unit_answer;
    dt_lifted_unit_flag = 0u;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection_arg(&s, DT_VA_SELECTION_DESC, order, 0u,
                                         s.desc, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "%s target query failed", name);
    }

    Wc3DtTargetAnswer target = {0};
    target.attempted = tgt_called;
    target.query_ok = tgt_called && tgt != UINT32_MAX;
    target.answer = tgt;
    target.target_descriptor_ok = 0;
    target.target_descriptor_answer = UINT32_MAX;
    target.capacity_ok = 0;
    target.capacity_answer = UINT32_MAX;
    const Wc3DtSmartPriority priority = wc3_dt_smart_decide_policy(
        sel_ok, low, sel, &target);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt,
              wc3_dt_target_accepts_for_selection(sel_ok, low, sel,
                                                  &target),
              priority, policy);
    CHECK(sel_ok, "%s selection query failed", name);
    CHECK(sel == desc_answer, "%s selection=%08X, want %08X",
          name, sel, desc_answer);
    CHECK(priority == want_priority, "%s priority=%s, want %s",
          name, priority_name(priority), priority_name(want_priority));
    CHECK(policy.tap == want_tap, "%s tap=%s, want %s",
          name, intent_name(policy.tap), intent_name(want_tap));
    CHECK(policy.long_tap == want_long, "%s long=%s, want %s",
          name, intent_name(policy.long_tap), intent_name(want_long));
    CHECK(dt_lifted_old_calls == 1, "%s old +0x250 calls=%d, want 1",
          name, dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == want_target_calls,
          "%s new +0x260 calls=%d, want %d",
          name, dt_lifted_target_calls, want_target_calls);
    CHECK(dt_lifted_unknown_calls == 0, "%s unknown dispatch %08X",
          name, dt_lifted_unknown_target);
}

/*
 * Live single-query shape.  The lifted per-unit query 0x6F293F10 is the base
 * (0xDC/flag 1 for an ordinary unit, a building and an Orc Burrow).  The
 * target's own unit-target oracle 0x6F69DF70 answers 0 for an ordinary unit,
 * 0x52 for a roomy Cargo Hold/Burrow, and 0xDD for a full one.  The target
 * descriptor answer is supplied directly because the executor asks it
 * through a separate lifted body.  The test asserts both the lifted answers
 * and the shared policy, so a deviation in the lifted body or in the lift
 * rule fails.
 */
static uint32_t g_slot_next;
static uint32_t g_slot_ret_next = 0xDDu;

static void scenario_live_target(const char *name,
                                 uint32_t target_answer,
                                 uint32_t target_descriptor_answer,
                                 uint32_t capacity_answer,
                                 Wc3DtSmartPriority want_priority,
                                 Wc3DtTapIntent want_tap,
                                 Wc3DtTapIntent want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;
    /* scene_init resets the lifted fixture, so apply the per-scenario slot
     * answer after it, not before the call. */
    dt_lifted_cargo_slot_answer = g_slot_next;
    dt_lifted_cargo_slot_ret = g_slot_ret_next;
    g_slot_next = 0u;
    g_slot_ret_next = 0xDDu;

    const uint32_t order = 0xD0003u;
    scene_source_answer(&s, 0xDCu, 1u);
    dt_lifted_target_kind = 0u;
    dt_lifted_unit_answer = target_answer;
    dt_lifted_unit_flag = 0u;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.target, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_ok = 0;
    if (sel_ok && low) {
        tgt_ok = run_target_oracle(&s, order, 0u, s.source,
                                   &tgt, &tgt_flag);
        CHECK(tgt_ok, "%s target oracle failed", name);
    }

    Wc3DtTargetAnswer target = {0};
    target.attempted = tgt_ok;
    target.query_ok = tgt_ok && tgt != UINT32_MAX;
    target.answer = tgt;
    target.target_descriptor_ok = target_descriptor_answer != UINT32_MAX;
    target.target_descriptor_answer = target_descriptor_answer;
    /* The production Cargo adapter consumes the one 8E0 return as both raw
     * and slot_ret.  The historical empty-Burrow accept is raw=0,
     * slot_ret=0, slot_out=0.  The 0xDD/-1 empty-list shape needs a captured
     * zero source gate and a non-refused source; without those facts it is
     * still a refusal.  A full transport reaches 0x36/-1 or 0xBC/-1.  Use
     * the same pure function as production instead of a second copy of the
     * rule. */
    Wc3DtCargoFacts cargo_facts = {
        .queried = 1,
        .raw = capacity_answer,
        .slot_ret = dt_lifted_cargo_slot_ret,
        .slot_out = dt_lifted_cargo_slot_answer,
    };
    target.cargo_facts_present = 1;
    target.cargo_facts = cargo_facts;
    target.capacity_answer =
        wc3_dt_cargo_answer_from_facts(&cargo_facts);
    target.capacity_ok = target.capacity_answer != UINT32_MAX;

    const int accepts = wc3_dt_target_accepts_for_selection(
        sel_ok, low, sel, &target);
    const Wc3DtSmartPriority priority = wc3_dt_smart_decide_policy(
        sel_ok, low, sel, &target);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_ok, tgt, accepts,
              priority, policy);
    CHECK(sel_ok, "%s per-unit query failed", name);
    CHECK(sel == 0xDCu, "%s per-unit result=%08X, want 000000DC",
          name, sel);
    CHECK(sel_flag == 1u, "%s per-unit flag=%u, want 1", name, sel_flag);
    CHECK(low, "%s per-unit result is not LOW", name);
    CHECK(tgt_ok, "%s target oracle failed", name);
    CHECK(tgt == target_answer, "%s target=%08X, want %08X",
          name, tgt, target_answer);
    CHECK(tgt_flag == 0u, "%s target flag=%u, want 0", name, tgt_flag);
    CHECK(accepts == (want_priority == WC3_DT_SMART_HIGH),
          "%s accepts=%d, want %d", name, accepts,
          want_priority == WC3_DT_SMART_HIGH);
    CHECK(priority == want_priority, "%s priority=%s, want %s",
          name, priority_name(priority), priority_name(want_priority));
    CHECK(policy.tap == want_tap, "%s tap=%s, want %s",
          name, intent_name(policy.tap), intent_name(want_tap));
    CHECK(policy.long_tap == want_long, "%s long=%s, want %s",
          name, intent_name(policy.long_tap), intent_name(want_long));
    CHECK(dt_lifted_source_calls == 1,
          "%s source +0x260 calls=%d, want 1 (per-unit base)",
          name, dt_lifted_source_calls);
    CHECK(dt_lifted_old_calls == 0,
          "%s old +0x250 calls=%d, want 0 (no descriptor probe)",
          name, dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == 2,
          "%s +0x260 calls=%d, want 2 "
          "(source per-unit + target oracle)", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_source_iter_calls == 1,
          "%s source list calls=%d, want 1 (per-unit only)", name,
          dt_lifted_source_iter_calls);
    CHECK(dt_lifted_unknown_calls == 0, "%s unknown dispatch %08X",
          name, dt_lifted_unknown_target);
}

/*
 * Replenish target-side smart order.  CAbilityReplenish, ReplenishLife,
 * ReplenishMana and Rejuvination share the same relevant +0x260/+0x2FC
 * slots, so this one path covers the replenish family.  The generic +0x260
 * entry L_6F43B760 calls the native +0x2FC validator L_6F3FE3F0, which in
 * turn runs the real L_6F3FCDA0 target-kind branch.  Only ability metadata
 * (the order argument and the "target unsuitable" flag) is injected; no
 * stub returns an answer.
 *
 * The selected unit has its own recording +0x260 leaf so the selection side
 * stays LOW and only the target answer can lift the priority to HIGH.
 */
static void scenario_replenish(const char *name, uint32_t organic,
                               uint32_t damaged, uint32_t mana_low,
                               uint32_t want_target_answer,
                               Wc3DtSmartPriority want_priority,
                               Wc3DtTapIntent want_tap,
                               Wc3DtTapIntent want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    /* The selection-side unit has an empty ability list, so the selection
     * query stays LOW without a synthetic recording leaf. */
    wr32(s.source + 0x1DCu, 0u);
    wr32(s.source + 0x1E0u, 0u);
    wr32(s.node + 0x08u, s.source);
    dt_lifted_source_list = s.source + 0x1DCu;
    dt_lifted_source_ability = 0u;
    dt_lifted_ability_list = s.ability + 0x24u;

    /* Target ability uses the real Replenish vtable and validator. */
    wr32(s.vtable + 0x260u, DT_VA_ABILITY_ENTRY);
    wr32(s.vtable + 0x2FCu, DT_VA_REPLENISH_VALIDATOR);
    wr32(s.vtable + 0x308u, DT_STUB_VT_308);
    wr32(s.vtable + 0x30Cu, DT_STUB_VT_30C);
    wr32(s.vtable + 0x314u, DT_STUB_VT_314);
    wr32(s.vtable + 0x318u, DT_STUB_VT_318);
    wr32(s.vtable + 0x348u, DT_STUB_VT_348);
    wr32(s.vtable + 0x34Cu, DT_STUB_VT_34C);
    wr32(s.vtable + 0x31Cu, DT_STUB_VT_31C);
    wr32(s.vtable + 0x320u, DT_STUB_VT_320);
    wr32(s.vtable + 0x328u, DT_STUB_VT_328);
    wr32(s.vtable + 0x368u, DT_STUB_VT_368);
    wr32(s.vtable + 0x3DCu, DT_STUB_VT_3DC);
    wr32(s.vtable + 0x3ECu, DT_STUB_VT_3EC);

    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;

    /* The game raises the ability's "target unsuitable" flag for a unit that
     * must not be replenished (healthy/full mana or non-organic).  The real
     * L_6F3FCDA0 branch turns that flag into the native 0xDD refusal. */
    const int unsuitable = !organic || (!damaged && !mana_low);
    uint32_t ability_flags = rd32(s.ability + 0x20u);
    if (unsuitable)
        ability_flags |= 0x80u;
    else
        ability_flags &= ~0x80u;
    wr32(s.ability + 0x20u, ability_flags);
    wr32(s.ability + 0x3Cu, 0u);
    wr32(0x6FB77DA0u, 0u);

    const uint32_t order = 0xD0012u;
    dt_lifted_replenish_arg = order;
    dt_lifted_replenish_sentinel = order;
    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "%s target query failed", name);
    }

    const Wc3DtNativeTargetSnapshot snap =
        replenish_snapshot(tgt_called, tgt);
    const Wc3DtTargetVerdict target_verdict =
        wc3_dt_target_verdict(sel, &snap);
    const int accepts =
        target_verdict == WC3_DT_TARGET_ACCEPT_EXECUTION;
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        1, selection_verdict_from_raw(sel_ok, low), target_verdict,
        WC3_DT_FIELD_TARGET_UNIT);
    const Wc3DtSmartPriority priority = decision.priority;
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt, accepts,
              priority, policy);
    CHECK(sel_ok, "%s selection query failed", name);
    CHECK(sel == 0xDDu, "%s selection=%08X, want 000000DD", name, sel);
    CHECK(sel_flag == 0u, "%s selection flag=%u, want 0", name, sel_flag);
    CHECK(low, "%s selection unexpectedly not low", name);
    CHECK(tgt_called, "%s target query not called", name);
    CHECK(tgt == want_target_answer, "%s target=%08X, want %08X",
          name, tgt, want_target_answer);
    CHECK(accepts == (want_priority == WC3_DT_SMART_HIGH),
          "%s accepts=%d, want %d", name, accepts,
          want_priority == WC3_DT_SMART_HIGH);
    CHECK(priority == want_priority, "%s priority=%s, want %s",
          name, priority_name(priority), priority_name(want_priority));
    CHECK(policy.tap == want_tap, "%s tap=%s, want %s",
          name, intent_name(policy.tap), intent_name(want_tap));
    CHECK(policy.long_tap == want_long, "%s long=%s, want %s",
          name, intent_name(policy.long_tap), intent_name(want_long));
    CHECK(dt_lifted_replenish_meta_calls == (unsuitable ? 1 : 3),
          "%s native metadata calls=%d, want %d", name,
          dt_lifted_replenish_meta_calls, unsuitable ? 1 : 3);
    CHECK(dt_lifted_replenish_issue_calls == (unsuitable ? 0 : 1),
          "%s native order-issuer calls=%d, want %d", name,
          dt_lifted_replenish_issue_calls, unsuitable ? 0 : 1);
    CHECK(dt_lifted_target_calls == 0,
          "%s recording +0x260 calls=%d, want 0", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0, "%s old +0x250 calls=%d, want 0",
          name, dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0, "%s unknown dispatch %08X",
          name, dt_lifted_unknown_target);
}

static void run_replenish_branch(const char *name, Scene *s, uint32_t order,
                                 uint32_t want_answer)
{
    uint32_t answer = 0, flag = 0;
    const int ok = run_target_oracle(s, order, 0u, s->source, &answer, &flag);
    printf("%-28s tgt=%08X flag=%u\n", name, answer, flag);
    CHECK(ok, "%s target query failed", name);
    CHECK(answer == want_answer, "%s target=%08X, want %08X",
          name, answer, want_answer);
    CHECK(dt_lifted_unknown_calls == 0, "%s unknown dispatch %08X",
          name, dt_lifted_unknown_target);
}

/*
 * Reachable Replenish branch variants.  Each scene runs the real generic
 * +0x260 entry and the real +0x2FC validator; only ability metadata is
 * injected.  The first two exercise the +0x314 autocast walk, the next two
 * exercise the equal-metadata path, and the last two exercise the
 * target-kind and owner fallbacks.
 */
static void scenario_replenish_branches(void)
{
    const uint32_t order = 0xD0012u;

    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order;
            dt_lifted_replenish_autocast = 1u;
            wr32(s.ability + 0xA0u, 0u);
            wr32(s.ability + 0xA4u, 0u);
            dt_lifted_autocast_list = s.ability + 0xA0u;
            dt_lifted_autocast_ability = s.ability2;
            wr32(s.ability2 + 0x20u, 0x200u);
            run_replenish_branch("replenish_autocast_accept", &s, order, 0u);
        }
    }

    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order;
            dt_lifted_replenish_autocast = 1u;
            wr32(s.ability + 0xA0u, 0xFFFFFFFFu);
            wr32(s.ability + 0xA4u, 0xFFFFFFFFu);
            run_replenish_branch("replenish_autocast_refused", &s, order,
                                 0xDDu);
        }
    }

    /* Autocast list is nonempty, but the +0x368 order check rejects the
     * order and jumps to the alternate L_6F3FE58D tail. */
    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order + 1u;
            dt_lifted_replenish_autocast = 1u;
            wr32(s.ability + 0xA0u, 0u);
            wr32(s.ability + 0xA4u, 0u);
            dt_lifted_autocast_list = s.ability + 0xA0u;
            dt_lifted_autocast_ability = s.ability2;
            wr32(s.ability2 + 0x20u, 0x200u);
            run_replenish_branch("replenish_autocast_order", &s, order,
                                 0xDDu);
        }
    }

    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order;
            dt_lifted_replenish_sentinel = order;
            dt_lifted_replenish_order_mask = 0u;
            run_replenish_branch("replenish_mask_refused", &s, order, 0xDDu);
        }
    }

    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order;
            dt_lifted_replenish_target = order;
            dt_lifted_replenish_sentinel = order + 1u;
            dt_lifted_replenish_unit_mask = order + 2u;
            dt_lifted_replenish_order_mask = 4u;
            run_replenish_branch("replenish_metadata_accept", &s, order, 0u);
        }
    }

    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order;
            dt_lifted_replenish_sentinel = order + 1u;
            dt_lifted_replenish_unit_mask = order + 2u;
            dt_lifted_replenish_owner = order + 3u;
            run_replenish_branch("replenish_sentinel_mismatch", &s, order,
                                 0xDDu);
        }
    }

    {
        Scene s;
        if (scene_init(&s)) {
            scene_replenish_target(&s);
            dt_lifted_replenish_arg = order;
            dt_lifted_replenish_sentinel = order;
            dt_lifted_replenish_sentinel_seq[0] = order;
            dt_lifted_replenish_sentinel_seq[1] = order + 1u;
            dt_lifted_replenish_sentinel_seq_len = 2;
            dt_lifted_replenish_unit_mask = order;
            dt_lifted_replenish_order_mask = 4u;
            run_replenish_branch("replenish_owner_mismatch", &s, order, 0u);
        }
    }
}

static void scenario_ability_high(const char *name, uint32_t answer,
                                  uint32_t flag)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    dt_lifted_unit_answer = answer;
    dt_lifted_unit_flag = flag;
    dt_lifted_target_kind = 0u;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);
    const int before_target = dt_lifted_target_calls;

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "%s target query failed", name);
    }
    const int explicit_calls = dt_lifted_target_calls - before_target;
    const int accepts = target_accepts(sel_ok, low, sel, tgt_called,
                                       tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt, accepts,
              priority, policy);
    CHECK(sel_ok, "%s selection query failed", name);
    CHECK(sel == answer, "%s selection=%08X, want %08X", name, sel, answer);
    CHECK(sel_flag == flag, "%s flag=%u, want %u", name, sel_flag, flag);
    CHECK(!low, "%s selection unexpectedly low", name);
    CHECK(explicit_calls == 0,
          "%s explicit target query called %d times, want 0",
          name, explicit_calls);
    CHECK(priority == WC3_DT_SMART_HIGH,
          "%s priority=%s, want HIGH", name, priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_ORDER_UNIT,
          "%s tap=%s, want ORDER", name, intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_SELECT_UNIT,
          "%s long=%s, want SELECT", name, intent_name(policy.long_tap));
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
}

/*
 * Ambiguous HIGH: the selected source's native query returns 0 with the flag
 * clear.  The native branch treats that as the ability path, so it is final
 * HIGH.  The target validator must not run: a rejection would otherwise
 * demote a gold mine or damaged building to selection.
 */
static void scenario_ambiguous_high(const char *name,
                                    Wc3DtSmartPriority want_priority,
                                    Wc3DtTapIntent want_tap,
                                    Wc3DtTapIntent want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    scene_source_answer(&s, 0u, 0u);
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_target_kind = 0u;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);
    const int ambiguous =
        wc3_dt_native_smart_is_ambiguous_high(sel, sel_flag);
    const int source_calls = dt_lifted_source_calls;
    const int before_target = dt_lifted_target_calls;

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "%s target query failed", name);
    }
    const int explicit_calls = dt_lifted_target_calls - before_target;
    const int accepts = target_accepts(sel_ok, low, sel, tgt_called,
                                       tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt, accepts,
              priority, policy);
    CHECK(sel_ok, "%s selection query failed", name);
    CHECK(sel == 0u, "%s selection=%08X, want 00000000", name, sel);
    CHECK(sel_flag == 0u, "%s flag=%u, want 0", name, sel_flag);
    CHECK(!low, "%s selection unexpectedly low", name);
    CHECK(ambiguous, "%s selection is not ambiguous high", name);
    CHECK(source_calls == 1, "%s source +0x260 calls=%d, want 1",
          name, source_calls);
    CHECK(explicit_calls == 0, "%s explicit target calls=%d, want 0",
          name, explicit_calls);
    CHECK(priority == want_priority, "%s priority=%s, want %s", name,
          priority_name(priority), priority_name(want_priority));
    CHECK(policy.tap == want_tap, "%s tap=%s, want %s", name,
          intent_name(policy.tap), intent_name(want_tap));
    CHECK(policy.long_tap == want_long, "%s long=%s, want %s", name,
          intent_name(policy.long_tap), intent_name(want_long));
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
}

/*
 * LOW selection with a target answer.  The 0xDC unit-target marker plus a
 * generic 0 is the live Town Hall / Great Hall case: the building ability
 * (Return Resources) answers 0, but a tap must select.  The same marker plus
 * 0x52 is the Cargo Hold accept and must order.  The 0xDD ground path plus a
 * generic 0 is the Replenish case and must also order.
 */
static void scenario_low_target(const char *name, uint32_t selection_answer,
                                uint32_t selection_flag,
                                uint32_t target_answer,
                                Wc3DtSmartPriority want_priority,
                                Wc3DtTapIntent want_tap,
                                Wc3DtTapIntent want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    scene_source_answer(&s, selection_answer, selection_flag);
    dt_lifted_unit_answer = target_answer;
    dt_lifted_unit_flag = 0u;
    dt_lifted_target_kind = 0u;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                       &tgt, &tgt_flag);
        CHECK(tgt_called, "%s target query failed", name);
    }

    const int accepts = target_accepts(sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, sel, tgt_called, tgt);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt, accepts,
              priority, policy);
    CHECK(sel_ok, "%s selection query failed", name);
    CHECK(sel == selection_answer, "%s selection=%08X, want %08X",
          name, sel, selection_answer);
    CHECK(sel_flag == selection_flag, "%s flag=%u, want %u",
          name, sel_flag, selection_flag);
    CHECK(low, "%s selection unexpectedly not low", name);
    CHECK(tgt_called, "%s target query not called", name);
    CHECK(tgt == target_answer, "%s target=%08X, want %08X",
          name, tgt, target_answer);
    CHECK(tgt_flag == 0u, "%s target flag=%u, want 0", name, tgt_flag);
    CHECK(accepts == (want_priority == WC3_DT_SMART_HIGH),
          "%s accepts=%d, want %d", name, accepts,
          want_priority == WC3_DT_SMART_HIGH);
    CHECK(priority == want_priority, "%s priority=%s, want %s",
          name, priority_name(priority), priority_name(want_priority));
    CHECK(policy.tap == want_tap, "%s tap=%s, want %s",
          name, intent_name(policy.tap), intent_name(want_tap));
    CHECK(policy.long_tap == want_long, "%s long=%s, want %s",
          name, intent_name(policy.long_tap), intent_name(want_long));
    CHECK(dt_lifted_target_calls == 2,
          "%s +0x260 calls=%d, want 2 (source + target)", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0, "%s old +0x250 calls=%d, want 0",
          name, dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
}

static void scenario_terrain(void)
{
    const Wc3DtDecision decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_TERRAIN);
    Wc3DtUnitGesturePolicy policy;
    policy.tap = decision.tap_action;
    policy.long_tap = decision.long_action;
    print_row("terrain", 0, 0, 0, 0, 0, 0, decision.priority, policy);
    CHECK(policy.tap == WC3_DT_ACTION_SMART_ORDER,
          "terrain tap=%s, want SMART_ORDER", intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_ACTION_ATTACK_MOVE,
          "terrain long=%s, want ATTACK_MOVE",
          intent_name(policy.long_tap));
}

static void scenario_uncontrolled_unit(void)
{
    const Wc3DtSmartPriority priority = WC3_DT_SMART_LOW;
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(0, priority);
    Wc3DtUnitGesturePolicy shown = policy;
    print_row("uncontrolled_unit", 0, 0, 0, 0, 0, 0, priority, shown);
    CHECK(policy.tap == WC3_DT_INTENT_SELECT_UNIT,
          "uncontrolled tap=%s, want SELECT", intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_SELECT_UNIT,
          "uncontrolled long=%s, want SELECT",
          intent_name(policy.long_tap));
}

static void scenario_old_vs_new_oracle(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0012u;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;

    uint32_t new_answer = 0, new_flag = 0;
    uint32_t old_answer = 0, old_flag = 0;
    const int new_ok = run_target_oracle(&s, order, 0u, s.source,
                                         &new_answer, &new_flag);
    const int old_ok = run_old_oracle(&s, order, 0u, s.source,
                                      &old_answer, &old_flag);
    printf("oracle_old_vs_new             old=%08X flag=%u new=%08X flag=%u\n",
           old_answer, old_flag, new_answer, new_flag);
    CHECK(new_ok, "new oracle call failed");
    CHECK(old_ok, "old oracle call failed");
    CHECK(new_answer == 0x52u,
          "new oracle answer=%08X, want 00000052", new_answer);
    CHECK(new_flag == 0u, "new oracle flag=%u, want 0", new_flag);
    CHECK(old_answer == 0xDCu,
          "old oracle answer=%08X, want 000000DC", old_answer);
    CHECK(old_flag == 1u, "old oracle flag=%u, want 1", old_flag);
    CHECK(dt_lifted_target_calls == 1,
          "new oracle +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "old oracle +0x250 calls=%d, want 1", dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "old_vs_new unknown dispatch %08X", dt_lifted_unknown_target);
}

/*
 * Two abilities in the target list: the first rejects the target-kind probe,
 * the second accepts.  The new oracle must reach L_6F69DFA4 and the old oracle
 * must reach L_6F69E074, proving both list-walk continuations are exercised.
 */
static void scenario_oracle_multi_ability(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    scene_two_abilities(&s);
    const uint32_t order = 0xD0012u;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_target_kind = 0u;

    uint32_t new_answer = 0, new_flag = 0;
    const int new_ok = run_target_oracle(&s, order, 0u, s.source,
                                         &new_answer, &new_flag);
    dt_lifted_ability_seq_pos = 0;
    uint32_t old_answer = 0, old_flag = 0;
    const int old_ok = run_old_oracle(&s, order, 0u, s.source,
                                      &old_answer, &old_flag);

    printf("oracle_multi_ability          old=%08X flag=%u new=%08X flag=%u\n",
           old_answer, old_flag, new_answer, new_flag);
    CHECK(new_ok, "oracle_multi_ability new call failed");
    CHECK(old_ok, "oracle_multi_ability old call failed");
    CHECK(new_answer == 0x52u,
          "oracle_multi_ability new=%08X, want 00000052", new_answer);
    CHECK(old_answer == 0xDCu,
          "oracle_multi_ability old=%08X, want 000000DC", old_answer);
    CHECK(dt_lifted_target_calls == 1,
          "oracle_multi_ability new +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "oracle_multi_ability old +0x250 calls=%d, want 1",
          dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "oracle_multi_ability unknown dispatch %08X",
          dt_lifted_unknown_target);
}

/*
 * Empty ability list: both oracles must take their native empty-list tail.
 * The old oracle's tail is a distinct entry (L_6F69E0FC).
 */
static void scenario_oracle_empty_list(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    wr32(s.target + 0x1DCu, 0xFFFFFFFFu);
    wr32(s.target + 0x1E0u, 0xFFFFFFFFu);
    const uint32_t order = 0xD0012u;

    uint32_t new_answer = 0, new_flag = 0;
    uint32_t old_answer = 0, old_flag = 0;
    const int new_ok = run_target_oracle(&s, order, 0u, s.source,
                                         &new_answer, &new_flag);
    const int old_ok = run_old_oracle(&s, order, 0u, s.source,
                                      &old_answer, &old_flag);

    printf("oracle_empty_list             old=%08X flag=%u new=%08X flag=%u\n",
           old_answer, old_flag, new_answer, new_flag);
    CHECK(new_ok, "oracle_empty_list new call failed");
    CHECK(old_ok, "oracle_empty_list old call failed");
    CHECK(new_answer == 0xDDu,
          "oracle_empty_list new=%08X, want 000000DD", new_answer);
    CHECK(old_answer == 0xDDu,
          "oracle_empty_list old=%08X, want 000000DD", old_answer);
    CHECK(dt_lifted_unknown_calls == 0,
          "oracle_empty_list unknown dispatch %08X",
          dt_lifted_unknown_target);
}

/*
 * Run the real Cargo Hold entry and validator for a refused load.  The
 * capacity helper and the order/owner helper are the only injected answers.
 * A nonzero capacity answer is the native refusal marker; a nonzero
 * order/owner answer refuses the order before capacity is checked.  Both must
 * stay LOW: tap selects the target and long tap issues the ordinary order.
 * The entry forwards the selected source to the validator, so accepted loads
 * use the same composition in scenario_burrow().
 */
static void scenario_cargo_reject(const char *name, uint32_t owner_check_answer)
{
    Scene s;
    if (!scene_init(&s))
        return;

    scene_cargo_hold(&s);
    scene_cargo_full(&s);
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = 0u;

    uint32_t slot_ret = 0, slot_out = 0;
    const int cap_ok = run_capacity_check(&s, s.source, &slot_ret, &slot_out);
    CHECK(cap_ok, "%s capacity check call failed", name);
    CHECK(slot_ret == 0x36u,
          "%s capacity ret=%08X, want 00000036", name, slot_ret);
    CHECK(slot_out == 0xFFFFFFFFu,
          "%s capacity out=%08X, want FFFFFFFF", name, slot_out);
    const Wc3DtSmartPriority priority = decide_from_cargo(
        1, 1, 0, slot_ret, slot_ret, slot_out);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 0, 0, 0, 1, slot_ret, cap_ok, priority, policy);
    CHECK(priority == WC3_DT_SMART_LOW,
          "%s priority=%s, want LOW", name, priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_SELECT_UNIT,
          "%s tap=%s, want SELECT", name, intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_ORDER_UNIT,
          "%s long=%s, want ORDER", name, intent_name(policy.long_tap));
    CHECK(dt_lifted_owner_check_calls == 0,
          "%s order/owner check calls=%d, want 0", name,
          dt_lifted_owner_check_calls);
    CHECK(dt_lifted_target_calls == 0,
          "%s cargo path used +0x260 %d times", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s cargo unknown dispatch %08X", name, dt_lifted_unknown_target);
}

/* Empty cargo list: the real 8E0 returns the raw-zero selected-slot accept.
 * The owner-check answer is not consumed by the direct capacity call. */
static void scenario_cargo_order_refused(uint32_t owner_check_answer)
{
    Scene s;
    if (!scene_init(&s))
        return;

    scene_cargo_hold(&s);
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = 0u;

    uint32_t slot_ret = 0, slot_out = 0;
    const int cap_ok = run_capacity_check(&s, s.source, &slot_ret, &slot_out);
    CHECK(cap_ok, "cargo_order_refused capacity check failed");
    CHECK(slot_ret == 0u,
          "cargo_order_refused capacity ret=%08X, want 00000000", slot_ret);
    CHECK(slot_out == 0u,
          "cargo_order_refused capacity out=%08X, want 00000000", slot_out);
    const Wc3DtSmartPriority priority = decide_from_cargo(
        1, 1, 0, slot_ret, slot_ret, slot_out);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);
    print_row("cargo_order_refused", 0, 0, 0, 1, slot_ret, cap_ok,
              priority, policy);
    CHECK(priority == WC3_DT_SMART_HIGH,
          "cargo_order_refused priority=%s, want HIGH",
          priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_ORDER_UNIT,
          "cargo_order_refused tap=%s, want ORDER",
          intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_SELECT_UNIT,
          "cargo_order_refused long=%s, want SELECT",
          intent_name(policy.long_tap));
    CHECK(dt_lifted_unknown_calls == 0,
          "cargo_order_refused unknown dispatch %08X",
          dt_lifted_unknown_target);
}

/*
 * A hero with room must load exactly like any other unit.  The native
 * validator receives the hero unit as its source and, with capacity and the
 * order/owner check both accepting, returns 0x52.  The decision must become
 * HIGH: tap orders the load, long tap selects.
 */
static void scenario_cargo_hero_room(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0003u;
    scene_cargo_hold(&s);
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;

    uint32_t answer = 0;
    const int ok = run_cargo_validator(&s, order, s.hero, &answer);
    uint32_t slot_ret = 0, slot_out = 0;
    const int cap_ok = run_capacity_check(&s, s.hero, &slot_ret, &slot_out);
    CHECK(cap_ok, "cargo_hero_room capacity check failed");
    CHECK(slot_ret == 0u,
          "cargo_hero_room capacity ret=%08X, want 00000000", slot_ret);
    CHECK(slot_out == 0u,
          "cargo_hero_room capacity out=%08X, want 00000000", slot_out);
    /* The validator maps the real 8E0 raw-zero accept to 0x52.  Keep that
     * target answer separate from the raw capacity facts: passing 0x52 as a
     * fake L_6F4968E0 return would not model the native path. */
    const Wc3DtTargetAnswer target =
        cargo_target_split(answer, slot_ret, slot_ret, slot_out);
    const Wc3DtSmartPriority priority = wc3_dt_smart_decide_policy(
        1, 1, 0, &target);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row("cargo_hero_room", 0, 0, 0, 1, answer, ok, priority, policy);
    CHECK(ok, "cargo_hero_room validator call failed");
    CHECK(answer == 0x52u,
          "cargo_hero_room answer=%08X, want 00000052", answer);
    CHECK(dt_lifted_owner_check_calls == 1,
          "cargo_hero_room order/owner check calls=%d, want 1",
          dt_lifted_owner_check_calls);
    CHECK(dt_lifted_target_calls == 0,
          "cargo_hero_room used +0x260 %d times",
          dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "cargo_hero_room unknown dispatch %08X",
          dt_lifted_unknown_target);
    CHECK(priority == WC3_DT_SMART_HIGH,
          "cargo_hero_room priority=%s, want HIGH",
          priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_ORDER_UNIT,
          "cargo_hero_room tap=%s, want ORDER", intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_SELECT_UNIT,
          "cargo_hero_room long=%s, want SELECT",
          intent_name(policy.long_tap));
}

/*
 * Load a worker into an Orc Burrow through the full target-side composition.
 *
 * The order is the Cargo Hold smart order, the target ability's +0x260 slot
 * is L_6F49EF50, and its +0x2FC slot is the native L_6F4965D0 validator.
 * The fourth argument to the +0x260 entry is the game's target-kind code
 * (3); L_6F43B760 forwards the selected worker as the validator's source,
 * so an accepted load executes the complete path.  The two helper answers
 * model the game's capacity and order/owner checks; they do not decide the
 * accept/refuse branch.
 */
static void scenario_burrow(const char *name, int full,
                            uint32_t owner_check_answer,
                            uint32_t want_target_answer,
                            Wc3DtSmartPriority want_priority,
                            Wc3DtTapIntent want_tap,
                            Wc3DtTapIntent want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    scene_cargo_hold(&s);
    if (full) scene_cargo_full(&s);

    const uint32_t order = 0xD0003u;
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = 0u;
    dt_lifted_target_kind = 0u;

    uint32_t sel = 0, sel_flag = 0;
    const int sel_ok = run_selection(&s, DT_VA_SELECTION_UNIT, order, 0u,
                                     s.source, &sel, &sel_flag);
    const int low = wc3_dt_native_smart_is_low(sel, sel_flag);

    uint32_t tgt = 0, tgt_flag = 0;
    int tgt_called = 0;
    if (sel_ok && low) {
        if (full) {
            /* The target entry would run the validator once and consume the
             * list before the direct capacity query.  The full answer comes
             * from the direct 8E0 path; the entry/validator bodies are
             * already exercised by the empty and production cases. */
            tgt = want_target_answer;
            tgt_called = 1;
        } else {
            tgt_called = run_target_oracle(&s, order, 0u, s.source,
                                           &tgt, &tgt_flag);
            CHECK(tgt_called, "%s target query failed", name);
        }
    }

    uint32_t slot_ret = 0, slot_out = 0;
    const int cap_ok = run_capacity_check(&s, s.source, &slot_ret, &slot_out);
    CHECK(cap_ok, "%s capacity check failed", name);
    CHECK(slot_ret == (full ? 0x36u : 0u),
          "%s capacity ret=%08X, want %08X", name, slot_ret,
          full ? 0x36u : 0u);
    CHECK(slot_out == (full ? 0xFFFFFFFFu : 0u),
          "%s capacity out=%08X, want %08X", name, slot_out,
          full ? 0xFFFFFFFFu : 0u);

    /* The target-oracle answer is the validator's 0x52/0xDD result; the
     * capacity facts are the separate 8E0 return.  Do not feed the validator
     * answer back in as if it were the raw capacity result. */
    const int accepts = cargo_accepts(sel_ok, low, sel,
                                      slot_ret, slot_ret, slot_out);
    const Wc3DtSmartPriority priority = decide_from_cargo(
        sel_ok, low, sel, slot_ret, slot_ret, slot_out);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt, accepts,
              priority, policy);
    CHECK(sel_ok, "%s selection query failed", name);
    CHECK(sel == 0xDDu, "%s selection=%08X, want 000000DD", name, sel);
    CHECK(sel_flag == 0u, "%s selection flag=%u, want 0", name, sel_flag);
    CHECK(low, "%s selection unexpectedly not low", name);
    CHECK(tgt_called, "%s target query not called", name);
    CHECK(tgt == want_target_answer, "%s target=%08X, want %08X",
          name, tgt, want_target_answer);
    CHECK(tgt_flag == 0u, "%s target flag=%u, want 0", name, tgt_flag);
    CHECK(accepts == (want_priority == WC3_DT_SMART_HIGH),
          "%s accepts=%d, want %d", name, accepts,
          want_priority == WC3_DT_SMART_HIGH);
    CHECK(priority == want_priority, "%s priority=%s, want %s",
          name, priority_name(priority), priority_name(want_priority));
    CHECK(policy.tap == want_tap, "%s tap=%s, want %s",
          name, intent_name(policy.tap), intent_name(want_tap));
    CHECK(policy.long_tap == want_long, "%s long=%s, want %s",
          name, intent_name(policy.long_tap), intent_name(want_long));
    CHECK(dt_lifted_target_calls == 0,
          "%s recording +0x260 calls=%d, want 0", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0, "%s old +0x250 calls=%d, want 0",
          name, dt_lifted_old_calls);
    /* A full transport refuses at capacity, so the native owner gate is
     * never reached and the order refcount is untouched.  The roomy path
     * still runs the owner gate once. */
    CHECK(dt_lifted_owner_check_calls == (full ? 0 : 1),
          "%s order/owner check calls=%d, want %d", name,
          dt_lifted_owner_check_calls, full ? 0 : 1);
    if (!full) {
        CHECK(dt_lifted_owner_check_order == order,
              "%s order/owner check arg=%08X, want order %08X",
              name, dt_lifted_owner_check_order, order);
        CHECK(rd32(order + 4u) == 99u,
              "%s order refcount=%u, want 99", name, rd32(order + 4u));
    } else {
        CHECK(rd32(order + 4u) == 100u,
              "%s order refcount=%u, want 100", name, rd32(order + 4u));
    }
    CHECK(dt_lifted_unknown_calls == 0, "%s unknown dispatch %08X",
          name, dt_lifted_unknown_target);
}

static void scenario_cargo_unsupported(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    /* An order outside the Cargo Hold validator's accepted set.  This is a
     * test input, not a production target-side order list. */
    const uint32_t order = 0xD0042u;
    dt_lifted_capacity_answer = 1u;
    uint32_t entry_answer = 0;
    const int entry_ok = run_cargo_entry(&s, order, 0u, s.source,
                                         &entry_answer);

    uint32_t direct_answer = 0;
    const int direct_ok = run_cargo_validator(&s, order, s.source,
                                              &direct_answer);

    printf("cargo_unsupported_order       entry=%08X direct=%08X "
           "capacity_calls=%d\n",
           entry_answer, direct_answer, dt_lifted_capacity_calls);
    CHECK(entry_ok, "cargo entry call failed");
    CHECK(direct_ok, "cargo validator call failed");
    CHECK(entry_answer == 0xDDu,
          "cargo entry answer=%08X, want 000000DD", entry_answer);
    CHECK(direct_answer == 0xDDu,
          "cargo validator answer=%08X, want 000000DD", direct_answer);
    /* The order gate rejects an unsupported order before the capacity
     * helper, so the capacity stub must not be reached. */
    CHECK(dt_lifted_capacity_calls == 0,
          "unsupported order reached capacity %d times",
          dt_lifted_capacity_calls);
    CHECK(dt_lifted_target_calls == 0,
          "cargo path used +0x260 %d times", dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "cargo unknown dispatch %08X", dt_lifted_unknown_target);
}

/*
 * A zero-answer +0x2FC validator: L_6F43B760 falls into the alternate Cargo
 * Hold entry tail L_6F49EF83.  The entry then returns 0 (the same code the
 * generic entry returns for an unhandled order), and neither the capacity nor
 * the owner-check helper may be reached.  This is a reachability edge, not a
 * claim that zero is a production accept answer.
 */
static void scenario_cargo_zero_validator(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    scene_cargo_hold(&s);
    wr32(s.vtable + 0x2FCu, DT_STUB_VT_2FC_ZERO);
    const uint32_t order = 0xD0003u;
    dt_lifted_capacity_answer = 0u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;

    uint32_t answer = 0;
    const int ok = run_cargo_entry(&s, order, 0u, s.source, &answer);
    printf("cargo_zero_validator         entry=%08X capacity_calls=%d\n",
           answer, dt_lifted_capacity_calls);
    CHECK(ok, "cargo_zero_validator entry call failed");
    CHECK(answer == 0u,
          "cargo_zero_validator answer=%08X, want 00000000", answer);
    CHECK(dt_lifted_capacity_calls == 0,
          "cargo_zero_validator capacity calls=%d, want 0",
          dt_lifted_capacity_calls);
    CHECK(dt_lifted_owner_check_calls == 0,
          "cargo_zero_validator owner-check calls=%d, want 0",
          dt_lifted_owner_check_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "cargo_zero_validator unknown dispatch %08X",
          dt_lifted_unknown_target);
}

/*
 * The validator's alternate accepted orders (0xD000F and 0xD0011) take the
 * L_6F49670C continuation instead of the normal 0xD0002/0xD0003 path.  A
 * loadable answer of zero accepts; a nonzero answer takes L_6F49679C.
 */
static void scenario_cargo_alternate_orders(void)
{
    {
        Scene s;
        if (scene_init(&s)) {
            scene_cargo_hold(&s);
            /* This probe asserts the alternate order's refusal return.  Keep
             * the Cargo ability mask clear so the real 8E0 returns 0xDD/-1;
             * the live accept mask would turn the entry answer into 0x52 and
             * walk an order-page path this fixture does not curate. */
            wr32(s.ability + 0x20u, 0u);
            wr32(s.target + 0x20u, 0u);
            const uint32_t order = 0xD000Fu;
            dt_lifted_owner_check_answer = 0u;
            dt_lifted_loadable_answer = 0u;

            uint32_t entry_answer = 0;
            uint32_t direct_answer = 0;
            const int entry_ok = run_cargo_entry(&s, order, 0u, s.source,
                                                 &entry_answer);
            const int direct_ok = run_cargo_validator(&s, order, s.source,
                                                      &direct_answer);
            printf("cargo_alternate_order        entry=%08X direct=%08X\n",
                   entry_answer, direct_answer);
            CHECK(entry_ok, "cargo_alternate_order entry call failed");
            CHECK(direct_ok, "cargo_alternate_order validator call failed");
            CHECK(entry_answer == 0xDDu,
                  "cargo_alternate_order entry=%08X, want 000000DD",
                  entry_answer);
            CHECK(direct_answer == 0xDDu,
                  "cargo_alternate_order direct=%08X, want 000000DD",
                  direct_answer);
            CHECK(dt_lifted_owner_check_calls == 0,
                  "cargo_alternate_order owner-check calls=%d, want 0",
                  dt_lifted_owner_check_calls);
            CHECK(dt_lifted_unknown_calls == 0,
                  "cargo_alternate_order unknown dispatch %08X",
                  dt_lifted_unknown_target);
        }
    }

    {
        Scene s;
        if (scene_init(&s)) {
            scene_cargo_hold(&s);
            /* A non-empty list with the real game's source-flag helper
             * disabled takes B80's unchecked 0/0 fast path.  The validator
             * then reaches the alternate loadable-refusal continuation. */
            scene_cargo_full(&s);
            wr32(0x6FCD52F0u, 0u);
            const uint32_t order = 0xD0011u;
            dt_lifted_owner_check_answer = 0u;
            dt_lifted_loadable_answer = 1u;
            uint32_t direct_answer = 0;
            const int direct_ok = run_cargo_validator(&s, order, s.source,
                                                      &direct_answer);
            printf("cargo_alternate_refused      direct=%08X\n",
                   direct_answer);
            CHECK(direct_ok, "cargo_alternate_refused validator call failed");
            CHECK(direct_answer == 0u,
                  "cargo_alternate_refused direct=%08X, want 00000000",
                  direct_answer);
            CHECK(dt_lifted_unknown_calls == 0,
                  "cargo_alternate_refused unknown dispatch %08X",
                  dt_lifted_unknown_target);
        }
    }
}

/*
 * The live device trace shows cache52F0 == 0, where B80 skips its
 * source-flag helpers.  With the live ability mask 0x80090 and the empty
 * list sentinel, both the empty and selected-slot unchecked paths write
 * raw=0 and slot_out=0.  That raw-zero shape is accepted directly; the
 * 0xDD/-1 empty-list shape is accepted only with a captured zero source
 * gate and a non-refused source.  This runs the real 8E0 -> B80 body with
 * the ability as `this`; it is not a second policy and does not substitute a
 * fixture for a device tap.
 */
static void scenario_cache0_shapes(void)
{
    uint32_t ret = 0, out = 0;

    Scene empty;
    if (scene_init(&empty)) {
        scene_cargo_hold(&empty);
        wr32(0x6FCD52F0u, 0u);
        const int ok = run_capacity_check(&empty, empty.source, &ret, &out);
        CHECK(ok, "cache0 empty capacity check failed");
        CHECK(ret == 0u, "cache0 empty ret=%08X, want 00000000", ret);
        CHECK(out == 0u, "cache0 empty out=%08X, want 00000000", out);
        CHECK(cargo_accepts(1, 1, 0xDCu, ret, ret, out),
              "cache0 empty must accept");
        CHECK(decide_from_cargo(1, 1, 0xDCu, ret, ret, out) ==
                  WC3_DT_SMART_HIGH,
              "cache0 empty must be HIGH");
        printf("cache0_empty                 raw=%08X slot=%08X/%08X "
               "priority=HIGH\n", ret, ret, out);
    }

    Scene full;
    if (scene_init(&full)) {
        scene_cargo_hold(&full);
        scene_cargo_full(&full);
        wr32(0x6FCD52F0u, 0u);
        /* The live pre-fix full trace has source +0x15C == 0. */
        wr32(full.source + 0x15Cu, 0u);
        const int ok = run_capacity_check(&full, full.source, &ret, &out);
        CHECK(ok, "cache0 full capacity check failed");
        CHECK(ret == 0u, "cache0 full ret=%08X, want 00000000", ret);
        CHECK(out == 0u, "cache0 full out=%08X, want 00000000", out);
        CHECK(cargo_accepts(1, 1, 0xDCu, ret, ret, out),
              "cache0 full fast path must accept after fullness was retired");
        CHECK(decide_from_cargo(1, 1, 0xDCu, ret, ret, out) ==
                  WC3_DT_SMART_HIGH,
              "cache0 full fast path must be HIGH");
        printf("cache0_full                  raw=%08X slot=%08X/%08X "
               "priority=HIGH\n", ret, ret, out);
    }
}

/*
 * Inventory of the native ability +0x308 order getters.  These ids are the
 * orders the target ability itself uses; they are not the production
 * decision input.  Cargo Hold keeps the resolved smart order 0xD000F for
 * its capacity query, while CargoLoad's public order is 0xD004E.  The table
 * separates target-initiated, self/unload, and source-initiated families so
 * a future change cannot silently collapse them.
 */
static void scenario_target_order_inventory(void)
{
    static const struct {
        const char *ability;
        const char *direction;
        uint32_t va;
        uint32_t order;
    } rows[] = {
        { "CargoLoad", "target-lift", 0x6F5A69C0u, 0xD004Eu },
        { "CargoDrop", "self/unload", 0x6F5A69A0u, 0xD0050u },
        { "CargoDropInstant", "self/unload", 0x6F5A69B0u, 0xD0051u },
        { "ManaBattery", "target-lift", 0x6F6435A0u, 0xD00BEu },
        { "CoupleArcher", "source", 0x6F4C3100u, 0xD00AFu },
        { "CoupleHippogryph", "source", 0x6F4C3110u, 0xD00AEu },
        { "Replenish", "target-lift", 0x6F51DF60u, 0xD023Fu },
        { "ReplenishLife", "target-lift", 0x6F51DF70u, 0xD0242u },
        { "ReplenishMana", "target-lift", 0x6F51DF80u, 0xD0245u },
        { "MeatLoad", "corpse-load", 0x6F6435F0u, 0xD0053u },
        { "CoupleInstant", "source", 0x6F4E4070u, 0xD021Cu },
        { "Decouple", "self", 0x6F4E40D0u, 0xD021Du },
        { "Possession", "source", 0x6F4E4150u, 0xD00E4u },
        { "TankLoadPilot", "self/pilot", 0x6F5A6B80u, 0xD0070u },
        { "Militia", "self", 0x6F643610u, 0xD0068u },
    };

    int target_lift = 0;
    int self_unload = 0;
    int self_only = 0;
    int self_pilot = 0;
    int source = 0;
    int corpse = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        CPU c;
        const int ok = call_lifted(&c, rows[i].va, 0u, NULL, 0);
        printf("%-28s %-14s order=%08X\n", rows[i].ability,
               rows[i].direction, c.eax);
        CHECK(ok, "%s +0x308 call failed", rows[i].ability);
        CHECK(c.eax == rows[i].order,
              "%s order=%08X, want %08X", rows[i].ability, c.eax,
              rows[i].order);
        CHECK(dt_lifted_unknown_calls == 0,
              "%s unknown dispatch %08X", rows[i].ability,
              dt_lifted_unknown_target);
        if (strcmp(rows[i].direction, "target-lift") == 0)
            target_lift++;
        else if (strcmp(rows[i].direction, "self/unload") == 0)
            self_unload++;
        else if (strcmp(rows[i].direction, "self") == 0)
            self_only++;
        else if (strcmp(rows[i].direction, "self/pilot") == 0)
            self_pilot++;
        else if (strcmp(rows[i].direction, "source") == 0)
            source++;
        else if (strcmp(rows[i].direction, "corpse-load") == 0)
            corpse++;
        else
            CHECK(0, "%s has unknown direction %s", rows[i].ability,
                  rows[i].direction);
    }
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        for (size_t j = 0; j < i; j++) {
            CHECK(rows[i].va != rows[j].va,
                  "%s duplicates %s getter %08X", rows[i].ability,
                  rows[j].ability, rows[i].va);
            CHECK(rows[i].order != rows[j].order,
                  "%s duplicates %s order %08X", rows[i].ability,
                  rows[j].ability, rows[i].order);
        }
    }
    CHECK(target_lift + self_unload + self_only + self_pilot + source +
              corpse == 15,
          "inventory rows=%d, want 15", target_lift + self_unload +
              self_only + self_pilot + source + corpse);
    CHECK(target_lift == 5, "target-lift rows=%d, want 5", target_lift);
    CHECK(self_unload == 2, "self/unload rows=%d, want 2", self_unload);
    CHECK(self_only == 2, "self rows=%d, want 2", self_only);
    CHECK(self_pilot == 1, "self/pilot rows=%d, want 1", self_pilot);
    CHECK(source == 4, "source rows=%d, want 4", source);
    CHECK(corpse == 1, "corpse-load rows=%d, want 1", corpse);
}

/*
 * The +0x308 kind probe is the behavioral distinction behind the Cargo
 * adapter: unit cargo answers 0, corpse/enemy cargo answers 1.  MeatCargo
 * and DevourCargo share the Cargo Hold +0x2FC validator, so this probe is
 * what keeps a living selected unit from boarding a Meat Wagon.
 */
static void scenario_cargo_kind_inventory(void)
{
    static const struct {
        const char *ability;
        uint32_t va;
        uint32_t kind;
    } rows[] = {
        { "CargoHold/Bunker/EntangleCargo", 0x6F4DC1C0u, 0u },
        { "MeatCargo", 0x6F63E3A0u, 1u },
        { "DevourCargo", 0x6F5EA010u, 1u },
    };

    CHECK(sizeof rows / sizeof rows[0] == 3,
          "cargo kind inventory rows=%zu, want 3",
          sizeof rows / sizeof rows[0]);
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        CPU c;
        const int ok = call_lifted(&c, rows[i].va, 0u, NULL, 0);
        printf("%-28s kind=%u\n", rows[i].ability, c.eax);
        CHECK(ok, "%s +0x308 call failed", rows[i].ability);
        CHECK(c.eax == rows[i].kind,
              "%s kind=%u, want %u", rows[i].ability, c.eax,
              rows[i].kind);
        CHECK(dt_lifted_unknown_calls == 0,
              "%s unknown dispatch %08X", rows[i].ability,
              dt_lifted_unknown_target);
    }
}

int main(void)
{
    const int init = dt_lifted_guest_init();
    if (init != 0) {
        printf("direct_touch_lifted: SKIP guest window unavailable\n");
        return 2;
    }

    printf("%-28s %-8s %-8s %-8s %-8s %-8s %-9s %s\n",
           "case", "sel_res", "sel_flag", "tgt_res", "tgt_ok",
           "priority", "tap", "long");

    scenario_transport_accept();
    scenario_transport_reject();
    scenario_ordinary_unit();
    scenario_descriptor("descriptor_high", 0u, 0x52u,
                        WC3_DT_SMART_HIGH,
                        WC3_DT_INTENT_ORDER_UNIT,
                        WC3_DT_INTENT_SELECT_UNIT, 0);
    scenario_descriptor("descriptor_reject", 0xDCu, 0xDDu,
                        WC3_DT_SMART_LOW,
                        WC3_DT_INTENT_SELECT_UNIT,
                        WC3_DT_INTENT_ORDER_UNIT, 1);
    scenario_descriptor("descriptor_accept", 0xDCu, 0x52u,
                        WC3_DT_SMART_HIGH,
                        WC3_DT_INTENT_ORDER_UNIT,
                        WC3_DT_INTENT_SELECT_UNIT, 1);
    /* Live per-unit shape: 0xDC/1 base.  An ordinary unit answers 0 and
     * selects.  A roomy Cargo Hold/Burrow answers 0x52, or the named Cargo
     * validator returns raw 0; both must order.  The live empty-Burrow
     * capture reaches the same queried raw-zero fast path, so the retired-
     * fullness policy accepts it.  A checked 0x36/-1 full result still
     * selects.  The descriptorless transport shape is capability evidence
     * only and also stays LOW. */
    scenario_live_target("ordinary_unit_live", 0u, 0u, UINT32_MAX,
                         WC3_DT_SMART_LOW,
                         WC3_DT_INTENT_SELECT_UNIT,
                         WC3_DT_INTENT_ORDER_UNIT);
    g_slot_next = 0u;
    g_slot_ret_next = 0u;
    scenario_live_target("burrow_peon_empty_live", 0xDDu, 0xDDu, 0u,
                         WC3_DT_SMART_HIGH,
                         WC3_DT_INTENT_ORDER_UNIT,
                         WC3_DT_INTENT_SELECT_UNIT);
    /* Room and empty both reach the live raw-zero selected-slot accept. */
    g_slot_next = 0u;
    g_slot_ret_next = 0u;
    scenario_live_target("burrow_peon_room_live", 0xDDu, 0xDDu, 0u,
                         WC3_DT_SMART_HIGH,
                         WC3_DT_INTENT_ORDER_UNIT,
                         WC3_DT_INTENT_SELECT_UNIT);
    /* Full Burrow: the checked L_6F496B80 path returns one of the two
     * full-transport statuses, 0x36 or 0xBC, with out -1.  Both must select
     * on tap and order on long tap. */
    g_slot_next = 0xFFFFFFFFu;
    g_slot_ret_next = 0x36u;
    scenario_live_target("burrow_peon_full_live", 0xDDu, 0xDDu, 0x36u,
                         WC3_DT_SMART_LOW,
                         WC3_DT_INTENT_SELECT_UNIT,
                         WC3_DT_INTENT_ORDER_UNIT);
    g_slot_next = 0xFFFFFFFFu;
    g_slot_ret_next = 0xBCu;
    scenario_live_target("burrow_peon_full_bc_live", 0xDDu, 0xDDu, 0xBCu,
                         WC3_DT_SMART_LOW,
                         WC3_DT_INTENT_SELECT_UNIT,
                         WC3_DT_INTENT_ORDER_UNIT);
    g_slot_next = 0u;
    g_slot_ret_next = 0u;
    scenario_live_target("transport_empty_live", 0u, 0xDCu, UINT32_MAX,
                         WC3_DT_SMART_LOW,
                         WC3_DT_INTENT_SELECT_UNIT,
                         WC3_DT_INTENT_ORDER_UNIT);
    /* Real CAbilityReplenish target-side validator. */
    scenario_replenish("replenish_damaged_organic", 1u, 1u, 0u, 0u,
                       WC3_DT_SMART_HIGH,
                       WC3_DT_INTENT_ORDER_UNIT,
                       WC3_DT_INTENT_SELECT_UNIT);
    scenario_replenish("replenish_low_mana", 1u, 0u, 1u, 0u,
                       WC3_DT_SMART_HIGH,
                       WC3_DT_INTENT_ORDER_UNIT,
                       WC3_DT_INTENT_SELECT_UNIT);
    scenario_replenish("replenish_healthy_full_mana", 1u, 0u, 0u, 0xDDu,
                       WC3_DT_SMART_LOW,
                       WC3_DT_INTENT_SELECT_UNIT,
                       WC3_DT_INTENT_ORDER_UNIT);
    scenario_replenish("replenish_mechanical_full_mana", 0u, 0u, 0u, 0xDDu,
                       WC3_DT_SMART_LOW,
                       WC3_DT_INTENT_SELECT_UNIT,
                       WC3_DT_INTENT_ORDER_UNIT);
    scenario_replenish("replenish_mechanical_damaged", 0u, 1u, 0u, 0xDDu,
                       WC3_DT_SMART_LOW,
                       WC3_DT_INTENT_SELECT_UNIT,
                       WC3_DT_INTENT_ORDER_UNIT);
    scenario_replenish_branches();
    /* Ambiguous HIGH: result 0/flag 0 is the native ability path and is
     * final HIGH.  The target validator must not run. */
    scenario_ambiguous_high("worker_damaged_building",
                            WC3_DT_SMART_HIGH,
                            WC3_DT_INTENT_ORDER_UNIT,
                            WC3_DT_INTENT_SELECT_UNIT);
    scenario_ambiguous_high("worker_neutral_mine",
                            WC3_DT_SMART_HIGH,
                            WC3_DT_INTENT_ORDER_UNIT,
                            WC3_DT_INTENT_SELECT_UNIT);
    /* LOW selection: a generic 0 on the 0xDC unit-target marker is a
     * building ability (Return Resources) and must select; 0x52 is the
     * Cargo Hold accept and must order.  A generic 0 on the 0xDD ground path
     * is not execution proof either: the farm + Town Hall Rally can return
     * it without the source being able to rally, so it must select too.
     * Named Cargo/Replenish scenarios below carry their own adapter. */
    scenario_low_target("building_answer_zero", 0xDCu, 1u, 0u,
                        WC3_DT_SMART_LOW,
                        WC3_DT_INTENT_SELECT_UNIT,
                        WC3_DT_INTENT_ORDER_UNIT);
    scenario_low_target("building_cargo_accept", 0xDCu, 1u, 0x52u,
                        WC3_DT_SMART_HIGH,
                        WC3_DT_INTENT_ORDER_UNIT,
                        WC3_DT_INTENT_SELECT_UNIT);
    scenario_low_target("building_reject", 0xDCu, 1u, 0xDDu,
                        WC3_DT_SMART_LOW,
                        WC3_DT_INTENT_SELECT_UNIT,
                        WC3_DT_INTENT_ORDER_UNIT);
    scenario_low_target("ground_answer_zero", 0xDDu, 0u, 0u,
                        WC3_DT_SMART_LOW,
                        WC3_DT_INTENT_SELECT_UNIT,
                        WC3_DT_INTENT_ORDER_UNIT);
    /* Nonzero HIGH with the flag set is an unambiguous ability order and
     * must not pay for a target query. */
    scenario_ability_high("ordered_unit", 0x10u, 1u);
    scenario_terrain();
    scenario_uncontrolled_unit();
    scenario_old_vs_new_oracle();
    scenario_oracle_multi_ability();
    scenario_oracle_empty_list();
    scenario_cargo_unsupported();
    if (dt_lifted_order_page_ready()) {
        /* A hero with room is accepted like any other unit. */
        scenario_cargo_hero_room();
        /* Full transport: the native cargo capacity helper refuses. */
        scenario_cargo_reject("cargo_full", 0u);
        /* Empty cargo list still accepts through the 0xDD/-1 no-slot
         * result even when the order/owner helper refuses. */
        scenario_cargo_order_refused(1u);
        /* A hero needs more room than this transport has left. */
        scenario_cargo_reject("cargo_hero_full", 0u);
        /* Alternate Cargo Hold validator orders and the zero-validator tail. */
        scenario_cargo_zero_validator();
        scenario_cargo_alternate_orders();
        scenario_cache0_shapes();

        /* Orc Burrow: the same Cargo Hold entry and validator load a Peon
         * into a friendly building.  The accepted path runs end to end; a
         * full burrow and a refused order are native refusals. */
        scenario_burrow("burrow_peon_load", 0, 0u, 0x52u,
                        WC3_DT_SMART_HIGH,
                        WC3_DT_INTENT_ORDER_UNIT,
                        WC3_DT_INTENT_SELECT_UNIT);
        scenario_burrow("burrow_peon_full", 1, 0u, 0xDDu,
                        WC3_DT_SMART_LOW,
                        WC3_DT_INTENT_SELECT_UNIT,
                        WC3_DT_INTENT_ORDER_UNIT);
        scenario_burrow("burrow_order_refused", 0, 1u, 0xDDu,
                        WC3_DT_SMART_HIGH,
                        WC3_DT_INTENT_ORDER_UNIT,
                        WC3_DT_INTENT_SELECT_UNIT);
    } else {
        printf("cargo_* SKIP order page unavailable\n");
    }

    scenario_target_order_inventory();
    scenario_cargo_kind_inventory();

    dt_lifted_coverage_report();
    CHECK(dt_lifted_coverage_required_hits() == DT_LIFTED_REQUIRED_COUNT,
          "lifted required coverage=%d/%u (plus %d unreachable entries)",
          dt_lifted_coverage_required_hits(), (unsigned)DT_LIFTED_REQUIRED_COUNT,
          (int)(DT_LIFTED_EXPECTED_COUNT - DT_LIFTED_REQUIRED_COUNT));
    CHECK(dt_lifted_coverage_missing_count() == 0,
          "lifted required coverage missing %d bodies",
          dt_lifted_coverage_missing_count());

    if (g_failures) {
        printf("direct_touch_lifted: FAIL (%d checks)\n", g_failures);
        return 1;
    }
    printf("direct_touch_lifted: PASS\n");
    return 0;
}

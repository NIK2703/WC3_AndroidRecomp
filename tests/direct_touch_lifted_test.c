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
#include "../runtime/hle/android/hle_direct_touch_smart_order.h"

typedef struct {
    uint32_t target;
    uint32_t source;
    uint32_t hero;
    uint32_t ability;
    uint32_t vtable;
    uint32_t selection;
    uint32_t node;
    uint32_t desc;
    uint32_t owner;
    uint32_t holder;
} Scene;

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
    case WC3_DT_INTENT_SELECT_UNIT: return "SELECT";
    case WC3_DT_INTENT_ORDER_UNIT: return "ORDER";
    case WC3_DT_INTENT_ORDER_GROUND: return "GROUND";
    case WC3_DT_INTENT_CLEAR_SELECTION: return "CLEAR";
    case WC3_DT_INTENT_NONE:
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
    s->ability = dt_lifted_alloc(0x100u, 0x10u);
    s->vtable = dt_lifted_alloc(0x400u, 0x10u);
    s->selection = dt_lifted_alloc(0x300u, 0x10u);
    s->node = dt_lifted_alloc(0x20u, 0x10u);
    s->desc = dt_lifted_alloc(0x100u, 0x10u);
    s->owner = dt_lifted_alloc(0x100u, 0x10u);
    s->holder = dt_lifted_alloc(0x100u, 0x10u);
    if (!s->target || !s->source || !s->hero || !s->ability || !s->vtable ||
        !s->selection || !s->node || !s->desc || !s->owner || !s->holder) {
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

    wr32(s->vtable + 0x000u, DT_STUB_VT_DTOR);
    wr32(s->vtable + 0x0A0u, DT_STUB_VT_A0);
    wr32(s->vtable + 0x0B8u, DT_STUB_VT_B8);
    wr32(s->vtable + 0x0ECu, DT_STUB_VT_EC);
    wr32(s->vtable + 0x114u, DT_STUB_VT_114);
    wr32(s->vtable + 0x250u, DT_STUB_VT_250);
    wr32(s->vtable + 0x260u, DT_STUB_VT_260);
    wr32(s->vtable + 0x268u, DT_STUB_VT_268);
    wr32(s->vtable + 0x2F8u, DT_STUB_VT_2F8);
    wr32(s->vtable + 0x2FCu, DT_VA_CARGO_VALIDATOR);

    wr32(s->selection + 0x1F4u, s->node);
    wr32(s->node + 0x04u, 0u);
    wr32(s->node + 0x08u, s->target);

    /* Selection source.  +0x30 is a rawcode-shaped diagnostic value; the
     * decision does not read it.  +0x58 is the source owner. */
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

/* Scenarios must not duplicate the executor's composition.  Both helpers
 * build the same Wc3DtTargetAnswer snapshot and call the shared pure rules. */
static int target_accepts(int selection_ok, int selection_low,
                          int called, uint32_t answer)
{
    Wc3DtTargetAnswer target;
    target.attempted = called;
    target.query_ok = called && answer != UINT32_MAX;
    target.answer = answer;
    return wc3_dt_target_accepts_for_selection(selection_ok, selection_low,
                                               &target);
}

static Wc3DtSmartPriority decide_from_answer(int selection_ok,
                                             int selection_low,
                                             int called, uint32_t answer,
                                             int controllable)
{
    Wc3DtTargetAnswer target;
    target.attempted = called;
    target.query_ok = called && answer != UINT32_MAX;
    target.answer = answer;
    return wc3_dt_smart_decide_policy(selection_ok, selection_low, &target,
                                      controllable);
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
    const uint32_t args[4] = { order, player, 0u, source };
    CPU c;
    const int ok = call_lifted(&c, DT_VA_CARGO_ENTRY, s->target,
                               args, 4);
    *answer = c.eax;
    return ok;
}

static int run_cargo_validator(Scene *s, uint32_t order, uint32_t arg2,
                               uint32_t *answer)
{
    const uint32_t args[2] = { order, arg2 };
    CPU c;
    const int ok = call_lifted(&c, DT_VA_CARGO_VALIDATOR, s->target,
                               args, 2);
    *answer = c.eax;
    return ok;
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
    const int accepts = target_accepts(sel_ok, low, tgt_called, tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, tgt_called, tgt, 0);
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
    const int accepts = target_accepts(sel_ok, low, tgt_called, tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, tgt_called, tgt, 0);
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
    const int accepts = target_accepts(sel_ok, low, tgt_called, tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, tgt_called, tgt, 0);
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
 * The production executor chooses this form from the game's target-kind
 * answer; the lifted test calls it directly so the body is executed rather
 * than only whitelisted.  The new target oracle still supplies Axis B. */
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

    Wc3DtTargetAnswer target;
    target.attempted = tgt_called;
    target.query_ok = tgt_called && tgt != UINT32_MAX;
    target.answer = tgt;
    const Wc3DtSmartPriority priority = wc3_dt_smart_decide_policy(
        sel_ok, low, &target, 0);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 1, sel, sel_flag, tgt_called, tgt,
              wc3_dt_target_accepts_for_selection(sel_ok, low, &target),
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
    wr32(s.vtable + 0x320u, DT_STUB_VT_368);
    wr32(s.vtable + 0x328u, DT_STUB_VT_368);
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

    const int accepts = target_accepts(sel_ok, low, tgt_called, tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, tgt_called, tgt, 0);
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

static void scenario_ability_high(const char *name, uint32_t answer,
                                  uint32_t flag, int target_controllable)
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
    const int accepts = target_accepts(sel_ok, low, tgt_called, tgt);
    const Wc3DtSmartPriority priority = decide_from_answer(
        sel_ok, low, tgt_called, tgt, target_controllable);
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

static void scenario_terrain(void)
{
    const Wc3DtSmartPriority priority = WC3_DT_SMART_LOW;
    const Wc3DtTapIntent tap = wc3_dt_field_tap_intent(
        WC3_DT_FIELD_TARGET_TERRAIN, 1, priority);
    const Wc3DtTapIntent long_tap = wc3_dt_field_long_tap_intent(
        WC3_DT_FIELD_TARGET_TERRAIN, 1, priority);
    const Wc3DtGestureAction tap_action = wc3_dt_gesture_action(
        WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_TERRAIN, 1, priority);
    const Wc3DtGestureAction long_action = wc3_dt_gesture_action(
        WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_TERRAIN, 1, priority);

    Wc3DtUnitGesturePolicy unused;
    unused.tap = tap;
    unused.long_tap = long_tap;
    print_row("terrain", 0, 0, 0, 0, 0, 0, priority, unused);
    CHECK(tap == WC3_DT_INTENT_ORDER_GROUND,
          "terrain tap=%s, want GROUND", intent_name(tap));
    CHECK(long_tap == WC3_DT_INTENT_ORDER_UNIT,
          "terrain long=%s, want ORDER", intent_name(long_tap));
    CHECK(tap_action == WC3_DT_ACTION_SMART_ORDER,
          "terrain tap action=%d, want SMART_ORDER", (int)tap_action);
    CHECK(long_action == WC3_DT_ACTION_ATTACK_MOVE,
          "terrain long action=%d, want ATTACK_MOVE", (int)long_action);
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
 * Run the real Cargo Hold entry and validator for a refused load.  The
 * capacity/loadability helper and the target-side unit check are the only
 * injected answers.  A nonzero capacity answer is the native refusal marker;
 * a nonzero unit-check answer is the target's unit refusal.  Both must stay
 * LOW: tap selects the target and long tap issues the ordinary order.  Only
 * refusal paths are used because the native entry puts a target-kind code in
 * the validator's source slot; accepted loads are covered by
 * scenario_transport_accept() through the recording +0x260 stub.
 */
static void scenario_cargo_reject(const char *name, uint32_t capacity_answer,
                                  uint32_t owner_check_answer)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0003u;
    dt_lifted_capacity_answer = capacity_answer;
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = 0u;

    uint32_t entry_answer = 0;
    const int entry_ok = run_cargo_entry(&s, order, 0u, s.source,
                                         &entry_answer);
    uint32_t direct_answer = 0;
    const int direct_ok = run_cargo_validator(&s, order, 0u,
                                              &direct_answer);

    const Wc3DtSmartPriority priority = decide_from_answer(
        1, 1, 1, entry_answer, 0);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, 0, 0, 0, 1, entry_answer, entry_ok, priority, policy);
    CHECK(entry_ok, "%s cargo entry call failed", name);
    CHECK(direct_ok, "%s cargo validator call failed", name);
    CHECK(entry_answer == 0xDDu,
          "%s cargo entry answer=%08X, want 000000DD", name, entry_answer);
    CHECK(direct_answer == 0xDDu,
          "%s cargo validator answer=%08X, want 000000DD", name,
          direct_answer);
    CHECK(dt_lifted_capacity_calls == (owner_check_answer ? 0 : 2),
          "%s capacity calls=%d, want %d", name,
          dt_lifted_capacity_calls, owner_check_answer ? 0 : 2);
    CHECK(dt_lifted_owner_check_calls == 2,
          "%s unit-check calls=%d, want 2", name,
          dt_lifted_owner_check_calls);
    CHECK(dt_lifted_target_calls == 0,
          "%s cargo path used +0x260 %d times", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s cargo unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(priority == WC3_DT_SMART_LOW,
          "%s priority=%s, want LOW", name, priority_name(priority));
    CHECK(policy.tap == WC3_DT_INTENT_SELECT_UNIT,
          "%s tap=%s, want SELECT", name, intent_name(policy.tap));
    CHECK(policy.long_tap == WC3_DT_INTENT_ORDER_UNIT,
          "%s long=%s, want ORDER", name, intent_name(policy.long_tap));
}

/*
 * A hero with room must load exactly like any other unit.  The native
 * validator receives the hero unit as its source and, with capacity and the
 * target-side unit check both accepting, returns 0x52.  The decision must
 * become HIGH: tap orders the load, long tap selects.
 */
static void scenario_cargo_hero_room(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0003u;
    dt_lifted_capacity_answer = 0u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;

    uint32_t answer = 0;
    const int ok = run_cargo_validator(&s, order, s.hero, &answer);
    const Wc3DtSmartPriority priority = decide_from_answer(
        1, 1, 1, answer, 0);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row("cargo_hero_room", 0, 0, 0, 1, answer, ok, priority, policy);
    CHECK(ok, "cargo_hero_room validator call failed");
    CHECK(answer == 0x52u,
          "cargo_hero_room answer=%08X, want 00000052", answer);
    CHECK(dt_lifted_capacity_calls == 1,
          "cargo_hero_room capacity calls=%d, want 1",
          dt_lifted_capacity_calls);
    CHECK(dt_lifted_owner_check_calls == 1,
          "cargo_hero_room unit-check calls=%d, want 1",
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
    const int direct_ok = run_cargo_validator(&s, order, 0u,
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
    scenario_ability_high("worker_damaged_building", 0u, 0u, 0);
    scenario_ability_high("worker_neutral_mine", 0u, 0u, 0);
    scenario_ability_high("ordered_unit", 0x10u, 1u, 0);
    scenario_terrain();
    scenario_uncontrolled_unit();
    scenario_old_vs_new_oracle();
    scenario_cargo_unsupported();
    if (dt_lifted_order_page_ready()) {
        /* A hero with room is accepted like any other unit. */
        scenario_cargo_hero_room();
        /* Full transport: the native cargo capacity helper refuses. */
        scenario_cargo_reject("cargo_full", 0xDDu, 0u);
        /* A sapper cannot be loaded: the target-side unit check refuses. */
        scenario_cargo_reject("cargo_sapper", 0u, 1u);
        /* A hero needs more room than this transport has left. */
        scenario_cargo_reject("cargo_hero_full", 0xDDu, 0u);
    } else {
        printf("cargo_* SKIP order page unavailable\n");
    }

    if (g_failures) {
        printf("direct_touch_lifted: FAIL (%d checks)\n", g_failures);
        return 1;
    }
    printf("direct_touch_lifted: PASS\n");
    return 0;
}

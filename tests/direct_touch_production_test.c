/*
 * Production-path test for a selected unit ordering a transport by tap.
 *
 * The lifted fixture supplies the real native bodies:
 *   L_6F293F10 / L_6F293FB0  selection-side smart query
 *   L_6F69DF70               target-side unit-target oracle (+0x260)
 *   L_6F69E040               descriptor oracle (+0x250), descriptor branch
 *
 * This test calls the production dt_smart_decide() through a test hook, so the
 * probe builder, flag save/restore, exact four-argument composition and the
 * shared decision core all execute.  The selected source is an ordinary unit
 * with an empty ability list; the target is a transport-shaped CUnit whose
 * +0x260 leaf answers 0x52.  That is the real tap case: the selection query is
 * low (0xDD), the target query accepts (0x52), and tap orders / long tap
 * selects.
 *
 * The ability objects and their vtables are synthetic.  The +0x260/+0x250
 * leaves are recording stubs because those are game vtable slots, not curated
 * lifted functions.  No new addresses are lifted.
 *
 * The Replenish scenarios run the real CAbilityReplenish target-side
 * validator: the generic +0x260 entry and the native +0x2FC body execute from
 * the curated lifted fixture.  Only ability metadata is injected; the
 * accept/refuse branch is native code.  The production gesture decision is
 * therefore checked end to end against real validator output.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"
#include "guest_host.h"
#include "guest_memory.h"
#include "dt_lifted_stubs.h"
#include "../runtime/hle/android/hle_direct_touch_smart_order.h"

/* Test hook compiled into hle_direct_touch.c with WC3_DT_TEST_HOOKS. */
Wc3DtSmartPriority wc3_dt_test_smart_decide(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t target_unit,
    int target_controllable);

/* Production dependencies that the host test replaces. */
uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args);
int hle_android_guest_ok(uint32_t addr, uint32_t size);
int hle_android_guest_committed(uint32_t addr, uint32_t size);
uint32_t hle_guest_alloc(uint32_t size);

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

static int guest_range(uint32_t addr, uint32_t size)
{
    if (addr < DT_GUEST_BASE)
        return 0;
    const uint32_t off = addr - DT_GUEST_BASE;
    return size <= DT_GUEST_SIZE && off <= DT_GUEST_SIZE - size;
}

int hle_android_guest_ok(uint32_t addr, uint32_t size)
{
    return guest_range(addr, size);
}

int hle_android_guest_committed(uint32_t addr, uint32_t size)
{
    return guest_range(addr, size);
}

uint32_t hle_guest_alloc(uint32_t size)
{
    return dt_lifted_alloc(size, 16u);
}

uint8_t wc3_rd8g(uint32_t addr)
{
    return *(volatile uint8_t *)guest_host_ptr(addr);
}

uint16_t wc3_rd16g(uint32_t addr)
{
    return *(volatile uint16_t *)guest_host_ptr(addr);
}

uint32_t wc3_rd32g(uint32_t addr)
{
    return *(volatile uint32_t *)guest_host_ptr(addr);
}

void wc3_wr8g(uint32_t addr, uint8_t value)
{
    *(volatile uint8_t *)guest_host_ptr(addr) = value;
}

void wc3_wr16g(uint32_t addr, uint16_t value)
{
    *(volatile uint16_t *)guest_host_ptr(addr) = value;
}

void wc3_wr32g(uint32_t addr, uint32_t value)
{
    *(volatile uint32_t *)guest_host_ptr(addr) = value;
}

uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args)
{
    const uint32_t sbx = c->ebx, ssi = c->esi;
    const uint32_t sdi = c->edi, sbp = c->ebp;
    const uint32_t sesp = c->esp;

    for (int i = argc - 1; i >= 0; i--)
        push32(c, args[i]);
    push32(c, 0x7EFFFFF6u);
    dispatch(c, fn);

    const uint32_t result = c->eax;
    c->ebx = sbx;
    c->esi = ssi;
    c->edi = sdi;
    c->ebp = sbp;
    c->esp = sesp;
    return result;
}

typedef struct {
    uint32_t target;
    uint32_t source;
    uint32_t target_ability;
    uint32_t source_ability;
    uint32_t vtable;
    uint32_t selection;
    uint32_t node;
    uint32_t desc;
    uint32_t owner;
    uint32_t holder;
    uint32_t manager;
} Scene;

static void init_ability(uint32_t ability, uint32_t vtable, uint32_t owner)
{
    wr32(ability + 0x00u, vtable);
    wr32(ability + 0x24u, 0xFFFFFFFFu);
    wr32(ability + 0x28u, 0xFFFFFFFFu);
    wr32(ability + 0x30u, owner);
    wr32(ability + 0x3Cu, 0u);
    wr32(ability + 0x40u, 0u);
    wr32(ability + 0x44u, 0u);
}

static int scene_init(Scene *s)
{
    memset(s, 0, sizeof *s);
    dt_lifted_guest_reset();

    s->target = dt_lifted_alloc(0x300u, 0x10u);
    s->source = dt_lifted_alloc(0x300u, 0x10u);
    s->target_ability = dt_lifted_alloc(0x100u, 0x10u);
    s->source_ability = dt_lifted_alloc(0x100u, 0x10u);
    s->vtable = dt_lifted_alloc(0x400u, 0x10u);
    s->selection = dt_lifted_alloc(0x300u, 0x10u);
    s->node = dt_lifted_alloc(0x20u, 0x10u);
    s->desc = dt_lifted_alloc(0x100u, 0x10u);
    s->owner = dt_lifted_alloc(0x100u, 0x10u);
    s->holder = dt_lifted_alloc(0x100u, 0x10u);
    s->manager = dt_lifted_alloc(0x100u, 0x10u);
    if (!s->target || !s->source || !s->target_ability ||
        !s->source_ability || !s->vtable || !s->selection || !s->node ||
        !s->desc || !s->owner || !s->holder || !s->manager) {
        failf("guest allocation failed");
        return 0;
    }

    /* Empty ability lists for both units.  The iterator stubs decide which
     * one returns an ability; the source stays empty in the tap scenario. */
    wr32(s->target + 0x1DCu, 0u);
    wr32(s->target + 0x1E0u, 0u);
    wr32(s->target, s->vtable);
    wr32(s->source + 0x1DCu, 0u);
    wr32(s->source + 0x1E0u, 0u);
    wr32(s->source, s->vtable);

    init_ability(s->target_ability, s->vtable, s->owner);
    init_ability(s->source_ability, s->vtable, s->owner);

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

    /* The selection contains the ordinary selected source, not the clicked
     * transport.  This is the distinction the old synthetic scene missed. */
    wr32(s->selection + 0x1F4u, s->node);
    wr32(s->node + 0x04u, 0u);
    wr32(s->node + 0x08u, s->source);

    wr32(s->source + 0x30u, 0x68706561u);
    wr32(s->source + 0x58u, s->owner);

    wr32(s->owner, s->vtable);
    wr32(s->holder, s->vtable);
    wr32(s->desc, s->owner);
    wr32(s->manager + 0x28u, 0u);

    dt_lifted_target_list = s->target + 0x1DCu;
    dt_lifted_iter_ability = s->target_ability;
    dt_lifted_source_list = s->source + 0x1DCu;
    dt_lifted_source_ability = 0u;
    dt_lifted_ability_list = s->target_ability + 0x24u;
    dt_lifted_iter_next = 0u;
    dt_lifted_target_kind = 0u;
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_owner_object = s->owner;
    dt_lifted_holder_object = s->holder;

    wr32(DT_LOCAL_PLAYER_MANAGER, s->manager);
    wr32(DT_SMART_ORDER_GLOBAL, 0xD0012u);
    return 1;
}

static void print_row(const char *name, Wc3DtSmartPriority priority,
                      Wc3DtGestureAction tap, Wc3DtGestureAction long_tap,
                      int target_calls, int old_calls)
{
    printf("%-30s priority=%-7s tap=%-12s long=%-12s "
           "target_calls=%d old_calls=%d\n",
           name,
           priority == WC3_DT_SMART_HIGH ? "HIGH" :
           priority == WC3_DT_SMART_LOW ? "LOW" : "UNKNOWN",
           tap == WC3_DT_ACTION_SMART_ORDER ? "SMART_ORDER" :
           tap == WC3_DT_ACTION_NATIVE_LEFT ? "NATIVE_LEFT" :
           tap == WC3_DT_ACTION_ATTACK_MOVE ? "ATTACK_MOVE" : "OTHER",
           long_tap == WC3_DT_ACTION_SMART_ORDER ? "SMART_ORDER" :
           long_tap == WC3_DT_ACTION_NATIVE_LEFT ? "NATIVE_LEFT" :
           long_tap == WC3_DT_ACTION_ATTACK_MOVE ? "ATTACK_MOVE" : "OTHER",
           target_calls, old_calls);
}

static void check_gestures(const char *name, Wc3DtSmartPriority priority,
                           Wc3DtGestureAction want_tap,
                           Wc3DtGestureAction want_long)
{
    const Wc3DtGestureAction tap = wc3_dt_gesture_action(
        WC3_DT_GESTURE_TAP, WC3_DT_FIELD_TARGET_UNIT, 1, priority);
    const Wc3DtGestureAction long_tap = wc3_dt_gesture_action(
        WC3_DT_GESTURE_LONG_TAP, WC3_DT_FIELD_TARGET_UNIT, 1, priority);
    const Wc3DtUnitGesturePolicy policy =
        wc3_dt_unit_gesture_policy(1, priority);

    print_row(name, priority, tap, long_tap,
              dt_lifted_target_calls, dt_lifted_old_calls);
    CHECK(tap == want_tap, "%s tap action=%d, want %d", name, (int)tap,
          (int)want_tap);
    CHECK(long_tap == want_long, "%s long action=%d, want %d", name,
          (int)long_tap, (int)want_long);
    if (want_tap == WC3_DT_ACTION_SMART_ORDER) {
        CHECK(policy.tap == WC3_DT_INTENT_ORDER_UNIT,
              "%s tap intent=%d, want ORDER", name, (int)policy.tap);
        CHECK(policy.long_tap == WC3_DT_INTENT_SELECT_UNIT,
              "%s long intent=%d, want SELECT", name,
              (int)policy.long_tap);
    } else {
        CHECK(policy.tap == WC3_DT_INTENT_SELECT_UNIT,
              "%s tap intent=%d, want SELECT", name, (int)policy.tap);
        CHECK(policy.long_tap == WC3_DT_INTENT_ORDER_UNIT,
              "%s long intent=%d, want ORDER", name,
              (int)policy.long_tap);
    }
}

static void check_common(const char *name, const Scene *s,
                         Wc3DtSmartPriority priority,
                         Wc3DtGestureAction want_tap,
                         Wc3DtGestureAction want_long,
                         int recording_260)
{
    check_gestures(name, priority, want_tap, want_long);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    if (recording_260) {
        CHECK(dt_lifted_last_order == 0xD0012u,
              "%s last order=%08X, want 000D0012", name,
              dt_lifted_last_order);
        CHECK(dt_lifted_last_source == s->source,
              "%s last source=%08X, want %08X", name,
              dt_lifted_last_source, s->source);
        CHECK(dt_lifted_last_ability_arg == 3u,
              "%s last ability arg=%u, want 3", name,
              dt_lifted_last_ability_arg);
    }
}

static void scenario_transport_tap(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t old_flag = 0x77u;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target, 0);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "transport_tap priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_target_calls == 1,
          "transport_tap +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "transport_tap old +0x250 calls=%d, want 0",
          dt_lifted_old_calls);
    CHECK(dt_lifted_source_iter_calls == 1,
          "transport_tap source list calls=%d, want 1",
          dt_lifted_source_iter_calls);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "transport_tap flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common("transport_tap", &s, priority,
                 WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT, 1);
}

static void scenario_transport_reject(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target, 0);

    CHECK(priority == WC3_DT_SMART_LOW,
          "transport_reject priority=%d, want LOW", (int)priority);
    CHECK(dt_lifted_target_calls == 1,
          "transport_reject +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "transport_reject old +0x250 calls=%d, want 0",
          dt_lifted_old_calls);
    check_common("transport_reject", &s, priority,
                 WC3_DT_ACTION_NATIVE_LEFT, WC3_DT_ACTION_ATTACK_MOVE, 1);
}

static void scenario_descriptor_accept(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    /* Descriptor branch: the probe builder chooses L_6F293FB0, the selected
     * source's +0x250 leaf answers 0xDC, and the target's +0x260 leaf still
     * answers 0x52.  The target ability keeps +0xA0 = 0 so the unit-target
     * oracle reaches +0x260. */
    dt_lifted_probe_target_kind = 1u;
    dt_lifted_target_kind = 0u;
    dt_lifted_source_ability = s.source_ability;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target, 0);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "descriptor_tap priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_old_calls == 1,
          "descriptor_tap old +0x250 calls=%d, want 1",
          dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == 1,
          "descriptor_tap +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    check_common("descriptor_tap", &s, priority,
                 WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT, 1);
}

/*
 * Replenish target-side smart order through the production decision core.
 * CAbilityReplenish, ReplenishLife, ReplenishMana and Rejuvination share the
 * same relevant +0x260/+0x2FC slots, so this path covers the replenish
 * family.  The target ability uses the real generic +0x260 entry and the
 * native +0x2FC validator.  Only ability metadata is injected; no stub
 * produces the accept/refuse answer.
 */
static void scenario_replenish(const char *name, uint32_t organic,
                               uint32_t damaged, uint32_t mana_low,
                               Wc3DtSmartPriority want_priority,
                               Wc3DtGestureAction want_tap,
                               Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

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

    dt_lifted_replenish_arg = rd32(DT_SMART_ORDER_GLOBAL);

    /* The game raises the ability's "target unsuitable" flag for a unit that
     * must not be replenished (healthy/full mana or non-organic).  The real
     * L_6F3FCDA0 branch turns that flag into the native 0xDD refusal. */
    const int unsuitable = !organic || (!damaged && !mana_low);
    uint32_t ability_flags = rd32(s.target_ability + 0x20u);
    if (unsuitable)
        ability_flags |= 0x80u;
    else
        ability_flags &= ~0x80u;
    wr32(s.target_ability + 0x20u, ability_flags);
    wr32(0x6FB77DA0u, 0u);

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target, 0);

    CHECK(priority == want_priority, "%s priority=%d, want %d", name,
          (int)priority, (int)want_priority);
    CHECK(dt_lifted_replenish_meta_calls == (unsuitable ? 1 : 3),
          "%s native metadata calls=%d, want %d", name,
          dt_lifted_replenish_meta_calls, unsuitable ? 1 : 3);
    CHECK(dt_lifted_replenish_issue_calls == (unsuitable ? 0 : 1),
          "%s native order-issuer calls=%d, want %d", name,
          dt_lifted_replenish_issue_calls, unsuitable ? 0 : 1);
    CHECK(dt_lifted_target_calls == 0,
          "%s recording +0x260 calls=%d, want 0", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "%s old +0x250 calls=%d, want 0", name, dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common(name, &s, priority, want_tap, want_long, 0);
}

/*
 * A hero with room is accepted by the real Cargo Hold validator in
 * direct_touch_lifted.  Here the production decision sees the same 0x52 answer
 * through the recording +0x260 leaf, so the gesture policy is checked end to
 * end.
 */
static void scenario_cargo_hero_room(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target, 0);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "cargo_hero_room priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_target_calls == 1,
          "cargo_hero_room +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "cargo_hero_room old +0x250 calls=%d, want 0",
          dt_lifted_old_calls);
    check_gestures("cargo_hero_room", priority,
                   WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT);
}

/*
 * Exercise the production decision with the real lifted Cargo Hold entry and
 * validator.  The target ability's +0x260 and +0x2FC slots point at the native
 * bodies; only the game helpers they call are stubbed.  Each scenario changes
 * the native answer that models one load-rejection case.  Only refusal paths
 * are used here: the native target query puts a target-kind code in the
 * validator's source slot, so an accepted load would dereference it.  Accepted
 * loads stay covered by the recording +0x260 scenarios above.
 */
static void scenario_cargo_reject(const char *name, uint32_t capacity_answer,
                                  uint32_t owner_check_answer)
{
    Scene s;
    if (!scene_init(&s))
        return;

    wr32(s.vtable + 0x260u, DT_VA_CARGO_ENTRY);
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_VALIDATOR);
    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_capacity_answer = capacity_answer;
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target, 0);

    CHECK(priority == WC3_DT_SMART_LOW,
          "%s priority=%d, want LOW", name, (int)priority);
    CHECK(dt_lifted_capacity_calls == (owner_check_answer ? 0 : 1),
          "%s capacity calls=%d, want %d", name,
          dt_lifted_capacity_calls, owner_check_answer ? 0 : 1);
    CHECK(dt_lifted_owner_check_calls == 1,
          "%s unit-check calls=%d, want 1", name,
          dt_lifted_owner_check_calls);
    CHECK(dt_lifted_target_calls == 0,
          "%s real +0x260 must not use the recording stub (%d calls)",
          name, dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "%s old +0x250 calls=%d, want 0", name, dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_gestures(name, priority, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_ATTACK_MOVE);
}

int main(void)
{
    const int init = dt_lifted_guest_init();
    if (init != 0) {
        printf("direct_touch_production: SKIP guest window unavailable\n");
        return 2;
    }

    scenario_transport_tap();
    scenario_transport_reject();
    scenario_descriptor_accept();

    /* Real CAbilityReplenish validator: damaged/organic or low mana accepts,
     * healthy/full-mana and mechanical units are refused by native code. */
    scenario_replenish("replenish_damaged_organic", 1u, 1u, 0u,
                       WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
                       WC3_DT_ACTION_NATIVE_LEFT);
    scenario_replenish("replenish_low_mana", 1u, 0u, 1u,
                       WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
                       WC3_DT_ACTION_NATIVE_LEFT);
    scenario_replenish("replenish_healthy_full_mana", 1u, 0u, 0u,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_ATTACK_MOVE);
    scenario_replenish("replenish_mechanical_full_mana", 0u, 0u, 0u,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_ATTACK_MOVE);
    scenario_replenish("replenish_mechanical_damaged", 0u, 1u, 0u,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_ATTACK_MOVE);

    /* A hero with room is accepted like any other unit. */
    scenario_cargo_hero_room();

    if (dt_lifted_order_page_ready()) {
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
        printf("direct_touch_production: FAIL (%d checks)\n", g_failures);
        return 1;
    }
    printf("direct_touch_production: PASS\n");
    return 0;
}

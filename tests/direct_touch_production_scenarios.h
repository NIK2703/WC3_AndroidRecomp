/*
 * Direct-touch production scenarios moved out of
 * direct_touch_production_test.c to keep the test source under R4.
 * Included exactly once, after the shared scene/check helpers; the static
 * scenarios see the same translation-unit state.
 */
#ifndef WC3_TESTS_DIRECT_TOUCH_PRODUCTION_SCENARIOS_H
#define WC3_TESTS_DIRECT_TOUCH_PRODUCTION_SCENARIOS_H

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
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "transport_tap priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_target_calls == 1,
          "transport_tap +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "transport_tap old +0x250 calls=%d, want 1 "
          "(empty source ability list)", dt_lifted_old_calls);
    CHECK(dt_lifted_source_iter_calls == 1,
          "transport_tap source list calls=%d, want 1 "
          "(per-unit only)", dt_lifted_source_iter_calls);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "transport_tap flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common("transport_tap", &s, priority,
                 WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT, 1,
                 0xD0012u);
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
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "transport_reject priority=%d, want LOW", (int)priority);
    CHECK(dt_lifted_target_calls == 1,
          "transport_reject +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "transport_reject old +0x250 calls=%d, want 1 "
          "(empty source ability list)", dt_lifted_old_calls);
    check_common("transport_reject", &s, priority,
                 WC3_DT_ACTION_NATIVE_LEFT, WC3_DT_ACTION_SMART_ORDER, 1,
                 0xD0012u);
}

static void scenario_descriptor_accept(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    /* Target descriptor accept: the per-unit base is 0xDC/1, the target
     * descriptor answers 0xDC, and the target's +0x260 leaf answers 0x52.
     * The target ability keeps +0xA0 = 0 so the unit-target oracle reaches
     * +0x260. */
    dt_lifted_probe_target_kind = 1u;
    dt_lifted_target_kind = 0u;
    dt_lifted_source_ability = s.source_ability;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "descriptor_tap priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_old_calls == 1,
          "descriptor_tap old +0x250 calls=%d, want 1 "
          "(target descriptor only)", dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == 2,
          "descriptor_tap +0x260 calls=%d, want 2 "
          "(source per-unit + target unit)", dt_lifted_target_calls);
    check_common("descriptor_tap", &s, priority,
                 WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT, 1,
                 0xD0012u);
}

/*
 * Replenish target-side smart order through the production decision core.
 * CAbilityReplenish, ReplenishLife, ReplenishMana and Rejuvination share the
 * same relevant +0x260/+0x2FC slots, so this path covers the replenish
 * family.  The target ability uses the real generic +0x260 entry and the
 * native +0x2FC validator.  Only ability metadata is injected; no stub
 * produces the accept/refuse answer.
 */
static void scenario_replenish(const char *name, uint32_t validator,
                               uint32_t organic, uint32_t damaged,
                               uint32_t mana_low, uint32_t target_order,
                               Wc3DtSmartPriority want_priority,
                               Wc3DtGestureAction want_tap,
                               Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    wr32(s.vtable + 0x260u, DT_VA_ABILITY_ENTRY);
    wr32(s.vtable + 0x2FCu, validator);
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

    dt_lifted_replenish_arg = rd32(DT_SMART_ORDER_GLOBAL);
    dt_lifted_replenish_sentinel = dt_lifted_replenish_arg;
    /* Core Replenish is identified by its target order, not by the shared
     * 0x6F3FE3F0 validator.  The HLE probe sees this order; native calls on
     * the same +0x308 slot keep the sentinel that drives the real branch. */
    dt_lifted_replenish_order_answer =
        validator == DT_VA_REPLENISH_VALIDATOR ? target_order : 0u;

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
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == want_priority, "%s priority=%d, want %d", name,
          (int)priority, (int)want_priority);
    const int probe_calls =
        validator == DT_VA_REPLENISH_VALIDATOR && !unsuitable ? 1 : 0;
    const int want_meta_calls = (unsuitable ? 1 : 3) + probe_calls;
    CHECK(dt_lifted_replenish_meta_calls == want_meta_calls,
          "%s native metadata calls=%d, want %d", name,
          dt_lifted_replenish_meta_calls, want_meta_calls);
    CHECK(dt_lifted_replenish_issue_calls == (unsuitable ? 0 : 1),
          "%s native order-issuer calls=%d, want %d", name,
          dt_lifted_replenish_issue_calls, unsuitable ? 0 : 1);
    CHECK(dt_lifted_target_calls == 0,
          "%s recording +0x260 calls=%d, want 0", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "%s descriptor +0x250 calls=%d, want 1 "
          "(empty source ability list)", name, dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common(name, &s, priority, want_tap, want_long, 0, 0u);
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
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "cargo_hero_room priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_target_calls == 1,
          "cargo_hero_room +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "cargo_hero_room descriptor +0x250 calls=%d, want 1 "
          "(empty source ability list)", dt_lifted_old_calls);
    check_gestures("cargo_hero_room", priority,
                   WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT);
}

/*
 * Exercise the production Cargo adapter with the real Cargo Hold validator
 * marker and the lifted validation-only capacity helper.  The target's
 * +0x260 slot stays on the recording stub so the test never calls the
 * validator's execution wrapper (which can issue an order and whose body is
 * not in the curated fixture).  The production adapter reads the real
 * +0x2FC marker, walks the target's +0x2BC cargo list, and calls B80; the
 * helper answers model only the game's capacity check.  The adapter does not
 * call the validator's order/owner execution wrapper.
 *
 * Orc Burrow scenarios model this same Cargo Hold composition.  The curated
 * fixture has no separate Burrow ability path, so the accepted Peon load, a
 * full burrow and a refused order exercise the same three native branches as
 * the transport cases below.
 */
static void scenario_cargo_native_owned_impl(const char *name,
                                             uint32_t target_owner,
                                             uint32_t target_type,
                                             uint32_t source_type,
                                             uint32_t validator,
                                        uint32_t capacity_answer,
                                        uint32_t owner_check_answer,
                                        int full,
                                        Wc3DtSmartPriority want_priority,
                                        Wc3DtGestureAction want_tap,
                                        Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t order = 0xD0003u;
    wr32(s.vtable + 0x260u, DT_STUB_VT_260);
    wr32(s.vtable + 0x2FCu, validator);
    wr32(s.vtable + 0x308u, DT_VA_CARGO_KIND_HOLD);
    wr16(s.target + 0x58u, (uint16_t)target_owner);
    wr32(s.source + 0x30u, source_type);
    if (target_type)
        wr32(s.target + 0x30u, target_type);
    wr32(DT_SMART_ORDER_GLOBAL, order);
    if (full) {
        /* Same synthetic cargo-slot metadata as the live full-Burrow
         * scenario.  The native B80 body needs a non-empty list, a selected
         * slot and the source's full-transport flag. */
        wr32(s.target_ability + 0x2BCu, s.target_ability);
        wr32(s.target_ability + 0x2C0u, s.target_ability);
        wr32(s.target_ability + 0x20u, 0x80000u);
        wr32(s.target_ability + 0xDCu, 2u);
        wr32(s.target_ability + 0x218u, 0x81u);
        wr32(s.target_ability + 0x224u, 1u);
        wr32(s.target + 0x2BCu, s.target);
        wr32(s.target + 0x2C0u, s.target);
        wr32(s.target + 0x20u, 0x80000u);
        wr32(s.target + 0xDCu, 2u);
        wr32(s.target + 0x218u, 0x81u);
        wr32(s.target + 0x224u, 1u);
        /* 0x36 and 0xBC are the two checked full answers.  B80 picks 0x36
         * from source+0x15C and 0xBC from source+0x158; both are synthetic
         * native facts, not rawcode or owner classifiers. */
        const int alternate_full = capacity_answer == 0xBCu;
        wr32(s.source + 0x15Cu, alternate_full ? 0u : 1u);
        wr32(s.source + 0x158u, alternate_full ? 1u : 0u);
        wr32(0x6FCD52F0u, 1u);
        dt_lifted_cargo_list = s.target_ability + 0x2BCu;
        dt_lifted_cargo_list2 = s.target + 0x2BCu;
        dt_lifted_cargo_ability = s.target_ability;
    } else {
        /* Live empty-Burrow accept metadata: the Cargo ability mask holds
         * 0x80000, the source has no full/alternate flag, and the checked
         * branch is forced.  With the empty-list sentinel B80 returns
         * raw=0/slot_out=0, which is the only accepted 8E0 shape. */
        wr32(s.target_ability + 0x2BCu, 0xFFFFFFFFu);
        wr32(s.target_ability + 0x2C0u, 0xFFFFFFFFu);
        wr32(s.target_ability + 0x20u, 0x80090u);
        wr32(s.source + 0x15Cu, 0u);
        wr32(s.source + 0x158u, 0u);
        wr32(0x6FCD52F0u, 1u);
        dt_lifted_cargo_list = 0;
        dt_lifted_cargo_list2 = 0;
        dt_lifted_cargo_ability = 0;
    }
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_capacity_answer = capacity_answer;
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == want_priority,
          "%s priority=%d, want %d", name, (int)priority,
          (int)want_priority);
    /* The production adapter asks the real L_6F4968E0 capacity check
     * exactly once with the selected source.  The old validator stub
     * counter is intentionally gone; this hook records the real call. */
    CHECK(wc3_dt_test_capacity_calls == 1,
          "%s capacity calls=%d, want 1", name,
          wc3_dt_test_capacity_calls);
    if (full) {
        const uint32_t want_ret = capacity_answer == 0xBCu ? 0xBCu : 0x36u;
        CHECK(wc3_dt_test_capacity_ret == want_ret,
              "%s capacity ret=%08X, want checked full %08X",
              name, wc3_dt_test_capacity_ret, want_ret);
        CHECK(wc3_dt_test_capacity_out == 0xFFFFFFFFu,
              "%s capacity out=%08X, want full out FFFFFFFF",
              name, wc3_dt_test_capacity_out);
    }
    CHECK(dt_lifted_cargo_kind_real_calls == 1,
          "%s real cargo kind calls=%d, want 1", name,
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_cargo_kind_this == s.target_ability,
          "%s cargo kind this=%08X, want target ability %08X", name,
          dt_lifted_cargo_kind_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_order == 0xD000Fu,
          "%s capacity order=%08X, want resolved load 000D000F", name,
          wc3_dt_test_capacity_order);
    CHECK(wc3_dt_test_capacity_source == s.source,
          "%s capacity source=%08X, want selected source %08X",
          name, wc3_dt_test_capacity_source, s.source);
    CHECK(wc3_dt_test_capacity_this == s.target_ability,
          "%s capacity this=%08X, want target ability %08X", name,
          wc3_dt_test_capacity_this, s.target_ability);
    CHECK(dt_lifted_target_calls == 1,
          "%s target +0x260 calls=%d, want 1 (recording stub)",
          name, dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "%s descriptor +0x250 calls=%d, want 1 "
          "(empty source ability list)", name, dt_lifted_old_calls);
    CHECK(dt_lifted_unit_state_calls == 0,
          "%s state calls=%d, want 0 (target health is not read)", name,
          dt_lifted_unit_state_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_gestures(name, priority, want_tap, want_long);
}

static void scenario_cargo_native_owned(const char *name,
                                        uint32_t target_owner,
                                        uint32_t target_type,
                                        uint32_t validator,
                                        uint32_t capacity_answer,
                                        uint32_t owner_check_answer,
                                        int full,
                                        Wc3DtSmartPriority want_priority,
                                        Wc3DtGestureAction want_tap,
                                        Wc3DtGestureAction want_long)
{
    scenario_cargo_native_owned_impl(
        name, target_owner, target_type, 0x68706561u, validator,
        capacity_answer, owner_check_answer, full, want_priority, want_tap,
        want_long);
}

static void scenario_cargo_native(const char *name, uint32_t capacity_answer,
                                  uint32_t owner_check_answer, int full,
                                  Wc3DtSmartPriority want_priority,
                                  Wc3DtGestureAction want_tap,
                                  Wc3DtGestureAction want_long)
{
    scenario_cargo_native_owned(name, 0u, 0u,
                                DT_VA_CARGO_HOLD_VALIDATOR,
                                capacity_answer, owner_check_answer, full,
                                want_priority, want_tap, want_long);
}

static void scenario_cargo_reject(const char *name, uint32_t capacity_answer,
                                  uint32_t owner_check_answer)
{
    scenario_cargo_native(name, capacity_answer, owner_check_answer, 1,
                          WC3_DT_SMART_LOW,
                          WC3_DT_ACTION_NATIVE_LEFT,
                          WC3_DT_ACTION_SMART_ORDER);
}

/*
 * MeatCargo and DevourCargo share the Cargo Hold +0x2FC validator but their
 * native +0x308 slot answers 1 (corpse/enemy cargo), not 0 (unit cargo).  A
 * living selected unit must not be lifted by that shared validator.  The
 * capacity answer is deliberately roomy: if the kind gate disappears, the
 * adapter accepts and this case turns HIGH.
 */
static void scenario_cargo_kind_reject(const char *name, uint32_t kind_va)
{
    Scene s;
    if (!scene_init(&s))
        return;

    wr32(s.vtable + 0x260u, DT_STUB_VT_260);
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
    wr32(s.vtable + 0x308u, kind_va);
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_capacity_answer = 0u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;
    wr32(s.target_ability + 0x20u, 0x80090u);
    wr32(s.source + 0x15Cu, 0u);
    wr32(s.source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "%s priority=%d, want LOW (kind=1 is not unit cargo)", name,
          (int)priority);
    CHECK(wc3_dt_test_capacity_calls == 0,
          "%s capacity calls=%d, want 0", name,
          wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_cargo_kind_real_calls == 1,
          "%s real cargo kind calls=%d, want 1", name,
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_cargo_kind_this == s.target_ability,
          "%s cargo kind this=%08X, want target ability %08X", name,
          dt_lifted_cargo_kind_this, s.target_ability);
    CHECK(dt_lifted_target_calls == 1,
          "%s target +0x260 calls=%d, want 1", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "%s descriptor +0x250 calls=%d, want 1", name,
          dt_lifted_old_calls);
    CHECK(dt_lifted_unit_state_calls == 0,
          "%s state calls=%d, want 0", name,
          dt_lifted_unit_state_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    check_gestures(name, priority, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);
}

/*
 * A missing +0x308 probe is not unit cargo.  The safety rule is explicit:
 * a shared-validator ability with no readable kind getter must not fall back
 * to the capacity helper.  This is the conservative counterpart to the real
 * CargoHold getter test.
 */
static void scenario_cargo_kind_missing_va(const char *name,
                                           uint32_t kind_va)
{
    Scene s;
    if (!scene_init(&s))
        return;

    wr32(s.vtable + 0x260u, DT_STUB_VT_260);
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
    wr32(s.vtable + 0x308u, kind_va);
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_capacity_answer = 0u;
    wr32(s.target_ability + 0x20u, 0x80090u);
    wr32(s.source + 0x15Cu, 0u);
    wr32(s.source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "%s priority=%d, want LOW", name, (int)priority);
    CHECK(wc3_dt_test_capacity_calls == 0,
          "%s capacity calls=%d, want 0", name,
          wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_cargo_kind_real_calls == 0,
          "%s real cargo kind calls=%d, want 0", name,
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    check_gestures(name, priority, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);
}

static void scenario_cargo_kind_missing(void)
{
    scenario_cargo_kind_missing_va("cargo_kind_missing", 0u);
}

static void scenario_cargo_kind_unreadable(void)
{
    scenario_cargo_kind_missing_va("cargo_kind_unreadable", 0xFFFFFFFFu);
}

/*
 * Real Burrow/Entangle targets have several abilities and the Cargo Hold is
 * in the middle, not first or last.  This scene chains CargoLoad -> CargoHold
 * -> Couple through separate +0x24 list objects.  The adapter must skip both
 * non-cargo entries and still ask the real Cargo Hold kind getter on the
 * middle ability and the capacity helper.  A one-ability test would not catch
 * a walk that stops after the first or simply takes the last entry.
 */
static void scenario_cargo_middle_ability(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    const uint32_t ability2 = dt_lifted_alloc(0x100u, 0x10u);
    const uint32_t vtable2 = dt_lifted_alloc(0x400u, 0x10u);
    const uint32_t ability3 = dt_lifted_alloc(0x100u, 0x10u);
    const uint32_t vtable3 = dt_lifted_alloc(0x400u, 0x10u);
    CHECK(ability2 != 0u && vtable2 != 0u && ability3 != 0u &&
              vtable3 != 0u,
          "cargo_middle_ability allocation failed");
    if (!ability2 || !vtable2 || !ability3 || !vtable3)
        return;
    for (uint32_t off = 0u; off < 0x400u; off += 4u) {
        wr32(vtable2 + off, rd32(s.vtable + off));
        wr32(vtable3 + off, rd32(s.vtable + off));
    }

    /* First ability: a real non-cargo validator (CargoLoad) that the
     * adapter must skip.  Second ability: the Cargo Hold that accepts.
     * Third ability: another non-cargo validator (Couple), so a "last
     * ability wins" regression also fails. */
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_LOAD_VALIDATOR);
    wr32(s.vtable + 0x308u, 0u);
    wr32(vtable2 + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
    wr32(vtable2 + 0x308u, DT_VA_CARGO_KIND_HOLD);
    wr32(vtable3 + 0x2FCu, DT_VA_COUPLE_VALIDATOR);
    wr32(vtable3 + 0x308u, 0u);
    init_ability(ability2, vtable2, s.owner);
    init_ability(ability3, vtable3, s.owner);

    /* Each ability owns its own +0x24 list object.  The chain is
     * CargoLoad -> CargoHold -> Couple -> native empty terminator. */
    dt_lifted_ability_list = s.target_ability + 0x24u;
    dt_lifted_ability_seq[0] = ability2;
    dt_lifted_ability_seq_len = 1;
    dt_lifted_ability_seq_pos = 0;
    dt_lifted_ability_list2 = ability2 + 0x24u;
    dt_lifted_ability_seq2[0] = ability3;
    dt_lifted_ability_seq2_len = 1;
    dt_lifted_ability_seq2_pos = 0;
    dt_lifted_ability_list3 = ability3 + 0x24u;
    dt_lifted_ability_seq3_len = 0;
    dt_lifted_ability_seq3_pos = 0;
    dt_lifted_iter_next3 = 0u;

    wr32(s.vtable + 0x260u, DT_STUB_VT_260);
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_capacity_answer = 0u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;
    wr32(s.target_ability + 0x20u, 0x80090u);
    wr32(s.source + 0x15Cu, 0u);
    wr32(s.source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "cargo_middle_ability priority=%d, want HIGH", (int)priority);
    CHECK(wc3_dt_test_capacity_calls == 1,
          "cargo_middle_ability capacity calls=%d, want 1",
          wc3_dt_test_capacity_calls);
    CHECK(wc3_dt_test_capacity_this == ability2,
          "cargo_middle_ability capacity this=%08X, want CargoHold ability %08X",
          wc3_dt_test_capacity_this, ability2);
    CHECK(dt_lifted_cargo_kind_real_calls == 1,
          "cargo_middle_ability real cargo kind calls=%d, want 1",
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_cargo_kind_this == ability2,
          "cargo_middle_ability cargo kind this=%08X, want second ability %08X",
          dt_lifted_cargo_kind_this, ability2);
    CHECK(dt_lifted_target_calls == 1,
          "cargo_middle_ability target +0x260 calls=%d, want 1",
          dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "cargo_middle_ability unknown dispatch %08X",
          dt_lifted_unknown_target);
    check_gestures("cargo_middle_ability", priority,
                   WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT);
}

/*
 * These abilities have their own +0x2FC validators but are not Cargo Hold.
 * CAbilityCargo (Tank), CAbilityCargoLoad (Load), CAbilityCouple and
 * CAbilitySacrifice must not be mistaken for the unit-cargo adapter.  The
 * +0x308 slot deliberately holds the real CargoHold kind getter, which
 * answers 0 (unit cargo).  That makes the negative adversarial: if the
 * adapter ever accepts one of these foreign validators, the kind gate passes
 * and the capacity helper turns the row HIGH.  The real foreign getters are
 * inventory-tested separately; their order-id answers would hide that bug.
 */
static void scenario_cargo_foreign_validator(const char *name,
                                             uint32_t validator)
{
    Scene s;
    if (!scene_init(&s))
        return;

    wr32(s.vtable + 0x260u, DT_STUB_VT_260);
    wr32(s.vtable + 0x2FCu, validator);
    wr32(s.vtable + 0x308u, DT_VA_CARGO_KIND_HOLD);
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_capacity_answer = 0u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;
    /* Make the capacity helper roomy too.  If a foreign validator were
     * accepted, the unit-cargo getter above would pass and this metadata
     * would turn the row HIGH, so the negative cannot pass by accident. */
    wr32(s.target_ability + 0x20u, 0x80090u);
    wr32(s.source + 0x15Cu, 0u);
    wr32(s.source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "%s validator=%08X priority=%d, want LOW", name, validator,
          (int)priority);
    CHECK(wc3_dt_test_capacity_calls == 0,
          "%s capacity calls=%d, want 0", name,
          wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_cargo_kind_real_calls == 0,
          "%s real cargo kind calls=%d, want 0 (unrecognized validator)",
          name, dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_target_calls == 1,
          "%s target +0x260 calls=%d, want 1", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_unit_state_calls == 0,
          "%s state calls=%d, want 0", name,
          dt_lifted_unit_state_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    check_gestures(name, priority, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);
}

/*
 * EntangleCargo and Bunker are the remaining target-initiated unit-cargo
 * families.  They share the Cargo Hold validator with the transport, so the
 * owner matrix proves the target owner is not a decision input.  The target
 * rawcode is trace-only; production never reads it.
 */
static void scenario_cargo_shared_validator_matrix(void)
{
    for (uint32_t owner = 0u; owner < 16u; owner++) {
        char name[64];
        snprintf(name, sizeof name, "entangle_cargo_owner_%u", owner);
        scenario_cargo_native_owned(
            name, owner, 0x65676F6Cu, DT_VA_CARGO_HOLD_VALIDATOR, 0u,
            0u, 0,
            WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
            WC3_DT_ACTION_NATIVE_LEFT);

        snprintf(name, sizeof name, "bunker_owner_%u", owner);
        scenario_cargo_native_owned(
            name, owner, 0x6F747262u, DT_VA_CARGO_HOLD_VALIDATOR, 0u,
            0u, 0,
            WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
            WC3_DT_ACTION_NATIVE_LEFT);
    }

    scenario_cargo_native_owned(
        "chaos_burrow_peon_load", 0u, 0x6F636277u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0u, 0u, 0,
        WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
        WC3_DT_ACTION_NATIVE_LEFT);
    scenario_cargo_native_owned(
        "airship_roomy", 0u, 0x6E7A6570u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0u, 0u, 0,
        WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
        WC3_DT_ACTION_NATIVE_LEFT);
}

/*
 * Full coverage for every target-initiated unit-cargo family that uses the
 * shared Cargo Hold validator.  Rawcodes are trace-only here: production
 * never reads them, and the same checked full result (0x36 or 0xBC) must
 * select on tap and order on long tap for a transport, Burrow, Bunker,
 * EntangleCargo and an airship.  The roomy side of these families is covered
 * by the matrix above and by the accepted transport/Burrow cases.
 */
static void scenario_cargo_full_families(void)
{
    scenario_cargo_native("transport_full_36", 0x36u, 0u, 1,
                          WC3_DT_SMART_LOW,
                          WC3_DT_ACTION_NATIVE_LEFT,
                          WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native("transport_full_bc", 0xBCu, 0u, 1,
                          WC3_DT_SMART_LOW,
                          WC3_DT_ACTION_NATIVE_LEFT,
                          WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "entangle_cargo_full_36", 0u, 0x65676F6Cu,
        DT_VA_CARGO_HOLD_VALIDATOR, 0x36u, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "entangle_cargo_full_bc", 0u, 0x65676F6Cu,
        DT_VA_CARGO_HOLD_VALIDATOR, 0xBCu, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "bunker_full_36", 0u, 0x6F747262u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0x36u, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "bunker_full_bc", 0u, 0x6F747262u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0xBCu, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "chaos_burrow_full_36", 0u, 0x6F636277u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0x36u, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "chaos_burrow_full_bc", 0u, 0x6F636277u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0xBCu, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "airship_full_36", 0u, 0x6E7A6570u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0x36u, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
    scenario_cargo_native_owned(
        "airship_full_bc", 0u, 0x6E7A6570u,
        DT_VA_CARGO_HOLD_VALIDATOR, 0xBCu, 0u, 1,
        WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
        WC3_DT_ACTION_SMART_ORDER);
}

/*
 * Ambiguous HIGH: the selected source's native query returns 0 with the flag
 * clear.  The native branch treats that as the ability path, so it is final
 * HIGH.  The target validator and target health must not run: either would
 * demote a gold mine or a damaged building to selection.  The concrete
 * move/patrol/rally queries still run to compute the selection-side low
 * answer, but none of them accepts.
 */
static void scenario_ambiguous_high(const char *name, int full_cargo,
                                    Wc3DtSmartPriority want_priority,
                                    Wc3DtGestureAction want_tap,
                                    Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_source_answer = 0u;
    dt_lifted_source_flag = 0u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_source_move_answer = 0u;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;
    /* Real selection shape: result 0/0, move 0, rally/patrol 0xDD.  These
     * target health fields are deliberately present but must never be read:
     * the same shape is a damaged building, a full Cargo Hold, or a
     * full-health neutral gold mine. */
    wr32(s.target + 0x5Cu, 0x00010000u);
    dt_lifted_unit_life_bits = 0x42480000u;     /* 50.0f */
    dt_lifted_unit_max_life_bits = 0x42C80000u; /* 100.0f */
    if (full_cargo) {
        /* The same target can be a damaged building and a full Cargo Hold.
         * Repair resolves on the selection side as HIGH; the target Cargo
         * validator must not be consulted and cannot demote it to select. */
        wr32(s.vtable + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
        dt_lifted_capacity_answer = 0u;
        dt_lifted_owner_check_answer = 0u;
        dt_lifted_loadable_answer = 0u;
        dt_lifted_result_predicate_answer = 1u;
    }

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == want_priority,
          "%s priority=%d, want %d", name, (int)priority,
          (int)want_priority);
    CHECK(dt_lifted_source_calls == 1,
          "%s source +0x260 calls=%d, want 1 (per-unit base)", name,
          dt_lifted_source_calls);
    CHECK(dt_lifted_target_calls == 1,
          "%s +0x260 calls=%d, want 1 (source per-unit only)", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 3,
          "%s selection-wide +0x250 calls=%d, want 3 "
          "(concrete low orders)", name, dt_lifted_old_calls);
    CHECK(dt_lifted_unit_state_calls == 0,
          "%s state calls=%d, want 0 (target health is not an input)",
          name, dt_lifted_unit_state_calls);
    CHECK(dt_lifted_capacity_calls == 0,
          "%s capacity calls=%d, want 0 (HIGH suppresses target)",
          name, dt_lifted_capacity_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common(name, &s, priority, want_tap, want_long, 0, 0u);
}

/*
 * Live 2026-12-02 neutral gold mine trace, t=149938230:
 *
 *   target type=6E676F6C (ngol), target_controlled=0
 *   smart native branch result=00000000 flag=0 move=00000000
 *   rally=000000DD patrol=000000DD low=0
 *   target health repairable=1 damage_known=1 damaged=0 (life=max_life)
 *   target unit/descriptor answer=000000DD
 *   observed decision: selection_verdict=0 (LOW), priority=low, action=1
 *
 * The pre-fix health heuristic demoted the native ability path 0/0 to LOW,
 * so a tap selected the mine instead of sending the worker.  The target
 * owner is deliberately varied across all 16 slots: target ownership is not
 * a decision input, and the target query/health must not run on HIGH.
 *
 * Full source trace: build/device_dt_trace_mine_20261202.txt
 *   sha256 9144dab0a99ffaccdd6e3a9a4207e69334b340e03b433a4f01b1cf64b4e388c9
 * Excerpt: tests/device_gestures/traces/neutral_mine_worker_tap_20261202.txt
 *   sha256 151b2b7b6184d899b566338f130f3a11a534095ba6a78e5ffc3a1a9db3b32d84
 */
static void scenario_ambiguous_undamaged_target(const char *name,
                                                uint32_t target_owner)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_source_answer = 0u;
    dt_lifted_source_flag = 0u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_source_move_answer = 0u;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;
    wr32(s.target + 0x30u, 0x6E676F6Cu); /* ngol, trace target type */
    wr16(s.target + 0x58u, (uint16_t)target_owner);
    wr32(s.target + 0x5Cu, 0x00010000u);
    dt_lifted_unit_life_bits = 0x48127C00u;     /* trace life */
    dt_lifted_unit_max_life_bits = 0x48127C00u; /* full health */

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision decision = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    const Wc3DtSmartPriority priority = decision.priority;
    const Wc3DtGestureAction tap = decision.tap_action;
    const Wc3DtGestureAction long_tap = decision.long_action;

    print_row(name, priority, tap, long_tap, dt_lifted_target_calls,
              dt_lifted_old_calls);
    CHECK(priority == WC3_DT_SMART_HIGH,
          "%s owner=%u priority=%d, want HIGH", name, target_owner,
          (int)priority);
    CHECK(tap == WC3_DT_ACTION_SMART_ORDER,
          "%s owner=%u tap=%d, want SMART_ORDER", name, target_owner,
          (int)tap);
    CHECK(long_tap == WC3_DT_ACTION_NATIVE_LEFT,
          "%s owner=%u long=%d, want NATIVE_LEFT", name, target_owner,
          (int)long_tap);
    CHECK(dt_lifted_source_calls == 1,
          "%s owner=%u source +0x260 calls=%d, want 1 (per-unit base)",
          name, target_owner, dt_lifted_source_calls);
    CHECK(dt_lifted_target_calls == 1,
          "%s owner=%u +0x260 calls=%d, want 1 (HIGH suppresses target)",
          name, target_owner, dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 3,
          "%s owner=%u +0x250 calls=%d, want 3 (concrete low orders)",
          name, target_owner, dt_lifted_old_calls);
    CHECK(dt_lifted_unit_state_calls == 0,
          "%s owner=%u state calls=%d, want 0 (target health is not read)",
          name, target_owner, dt_lifted_unit_state_calls);
    CHECK(dt_lifted_capacity_calls == 0,
          "%s owner=%u capacity calls=%d, want 0 (HIGH suppresses target)",
          name, target_owner, dt_lifted_capacity_calls);
    /* Worker-vs-mine harvest resolves to HIGH here.  The neutral-panel
     * probes and the gold-mine class exclusion must not run on HIGH. */
    CHECK(dt_lifted_movable_calls == 0 &&
              dt_lifted_invulnerable_calls == 0 &&
              dt_lifted_sell_calls == 0 &&
              dt_lifted_gold_mine_calls == 0,
          "%s owner=%u neutral probes=%d/%d/%d/%d, want 0/0/0/0",
          name, target_owner, dt_lifted_movable_calls,
          dt_lifted_invulnerable_calls, dt_lifted_sell_calls,
          dt_lifted_gold_mine_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s owner=%u unknown dispatch %08X", name, target_owner,
          dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s owner=%u flag=%08X, want %08X", name, target_owner,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
}

static void scenario_ambiguous_target_owner_matrix(void)
{
    for (uint32_t owner = 0u; owner < 16u; owner++) {
        char name[64];
        snprintf(name, sizeof name, "undamaged_target_owner_%u", owner);
        scenario_ambiguous_undamaged_target(name, owner);
    }
}

/*
 * Town Hall + gold mine.  This is the exact selection shape from the live
 * Town Hall trace: result 0/flag 0, concrete move 0xDD, rally 0, patrol 0xDD.
 * The source has the native TOWNHALL bit (0x40) and the target carries a
 * native gold-mine ability vtable.  The fixture keeps all five concrete
 * classes to prove the production path does not match them: it must ask the
 * game for the shared CAbilityGoldMineBase class id.  The exception must keep
 * priority LOW and the target verdict REFUSE, but swap the tap/long-tap
 * layout.
 */
static const uint32_t kGoldMineAbilityClasses[] = {
    0x6FB5F84Cu, /* CAbilityGoldMine */
    0x6FAF06B8u, /* CAbilityGoldMineBase */
    0x6FAF0D4Cu, /* CAbilityBlightedGoldMine */
    0x6FB25350u, /* CAbilityEntangledGoldMine */
    0x6FAF0A38u, /* CAbilityPossessedGoldMine */
};

static int rally_mine_scene(Scene *s, uint32_t source_flags,
                            uint32_t target_ability_class, uint32_t target_owner,
                            uint32_t move, uint32_t rally, uint32_t patrol,
                            int has_gold_mine)
{
    if (!scene_init(s))
        return 0;
    if (!scene_source_vtable(s))
        return 0;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    /* Source selection: native ability branch 0/0. */
    dt_lifted_source_answer = 0u;
    dt_lifted_source_flag = 0u;
    dt_lifted_source_move_answer = move;
    dt_lifted_source_rally_answer = rally;
    dt_lifted_source_patrol_answer = patrol;
    /* Target snapshot: generic unit/descriptor refusals, as on the live mine. */
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;

    wr32(s->source + 0x248u, source_flags);
    wr16(s->target + 0x58u, (uint16_t)target_owner);
    wr32(s->target_ability, target_ability_class);
    /* A real ability's first dword points at a native vtable.  The host maps
     * the whole arena, so give the named class address a small safe vtable
     * too; otherwise the lifted target query would dispatch slot zero. */
    wr32(target_ability_class + 0xA0u, DT_STUB_VT_A0);
    wr32(target_ability_class + 0x250u, DT_STUB_VT_250);
    wr32(target_ability_class + 0x260u, DT_STUB_VT_260);
    wr32(target_ability_class + 0x2FCu, 0u);
    wr32(target_ability_class + 0x308u, 0u);
    /* The native classifier is stubbed for the production path.  A positive
     * scene returns the target ability for the CAbilityGoldMineBase query;
     * the negative ordinary-target scene returns zero. */
    dt_lifted_gold_mine_result = has_gold_mine ? s->target_ability : 0u;
    /* Health is deliberately populated but must never be read by the rule. */
    dt_lifted_unit_life_bits = 0x42480000u;     /* 50.0f */
    dt_lifted_unit_max_life_bits = 0x42C80000u; /* 100.0f */
    return 1;
}

/* The production path must ask the game for the CAbilityGoldMineBase class,
 * not for any of the five concrete vtables.  These checks make the old
 * per-class allowlist fail even though the decision would otherwise match. */
static void check_gold_mine_query(const char *name, const Scene *s)
{
    CHECK(dt_lifted_gold_mine_calls == 1,
          "%s gold-mine queries=%d, want 1", name,
          dt_lifted_gold_mine_calls);
    CHECK(dt_lifted_gold_mine_this == s->target,
          "%s gold-mine query this=%08X, want target %08X", name,
          dt_lifted_gold_mine_this, s->target);
    CHECK(dt_lifted_gold_mine_args[0] == 0x41676D62u,
          "%s gold-mine class=%08X, want CAbilityGoldMineBase 41676D62", name,
          dt_lifted_gold_mine_args[0]);
    CHECK(dt_lifted_gold_mine_args[1] == 1u,
          "%s gold-mine subclass flag=%u, want 1", name,
          dt_lifted_gold_mine_args[1]);
    CHECK(dt_lifted_gold_mine_args[2] == 0u,
          "%s gold-mine stored-class flag=%u, want 0", name,
          dt_lifted_gold_mine_args[2]);
    CHECK(dt_lifted_gold_mine_args[3] == 1u,
          "%s gold-mine include flag=%u, want 1", name,
          dt_lifted_gold_mine_args[3]);
    CHECK(dt_lifted_gold_mine_args[4] == 1u,
          "%s gold-mine include flag=%u, want 1", name,
          dt_lifted_gold_mine_args[4]);
}

static void check_no_gold_mine_query(const char *name)
{
    CHECK(dt_lifted_gold_mine_calls == 0,
          "%s gold-mine queries=%d, want 0", name,
          dt_lifted_gold_mine_calls);
}

static void check_rally_mine_decision(const char *name,
                                      const Wc3DtDecision *decision,
                                      int want_intent)
{
    CHECK(dt_lifted_movable_calls == 0 &&
              dt_lifted_invulnerable_calls == 0 &&
              dt_lifted_sell_calls == 0,
          "%s neutral-panel probes=%d/%d/%d, want 0/0/0",
          name, dt_lifted_movable_calls, dt_lifted_invulnerable_calls,
          dt_lifted_sell_calls);
    CHECK(decision->priority == WC3_DT_SMART_LOW,
          "%s priority=%d, want LOW", name, (int)decision->priority);
    CHECK(decision->target_verdict == WC3_DT_TARGET_REFUSE,
          "%s target_verdict=%d, want REFUSE", name,
          (int)decision->target_verdict);
    if (want_intent) {
        CHECK(decision->reason == WC3_DT_REASON_RALLY_TO_GOLD_MINE,
              "%s reason=%d, want rally-to-gold-mine", name,
              (int)decision->reason);
        CHECK(decision->tap_action == WC3_DT_ACTION_SMART_ORDER,
              "%s tap=%d, want SMART_ORDER", name,
              (int)decision->tap_action);
        CHECK(decision->long_action == WC3_DT_ACTION_NATIVE_LEFT,
              "%s long=%d, want NATIVE_LEFT", name,
              (int)decision->long_action);
    } else {
        CHECK(decision->reason != WC3_DT_REASON_RALLY_TO_GOLD_MINE,
              "%s reason=%d, unexpected rally-to-gold-mine", name,
              (int)decision->reason);
        CHECK(decision->tap_action == WC3_DT_ACTION_NATIVE_LEFT,
              "%s tap=%d, want NATIVE_LEFT", name,
              (int)decision->tap_action);
        CHECK(decision->long_action == WC3_DT_ACTION_SMART_ORDER,
              "%s long=%d, want SMART_ORDER", name,
              (int)decision->long_action);
    }
}

static void scenario_rally_mine_all_classes(void)
{
    for (size_t i = 0;
         i < sizeof kGoldMineAbilityClasses /
                 sizeof kGoldMineAbilityClasses[0]; i++) {
        Scene s;
        /* 0x48 is the live htow mask: TOWNHALL (0x40) plus MECHANICAL
         * (0x08).  Extra classification bits must not change the decision. */
        if (!rally_mine_scene(&s, 0x48u, kGoldMineAbilityClasses[i], 0u,
                              0xDDu, 0u, 0xDDu, 1))
            return;
        CPU c;
        dt_lifted_cpu_init(&c);
        const Wc3DtDecision decision = wc3_dt_test_smart_decide(
            &c, s.selection, s.source, 1, 1, s.target);
        char name[64];
        snprintf(name, sizeof name, "rally_mine_class_%zu", i);
        print_row(name, decision.priority, decision.tap_action,
                  decision.long_action, dt_lifted_target_calls,
                  dt_lifted_old_calls);
        check_rally_mine_decision(name, &decision, 1);
        check_gold_mine_query(name, &s);
        CHECK(dt_lifted_unit_state_calls == 0,
              "%s state calls=%d, want 0 (health is not an input)", name,
              dt_lifted_unit_state_calls);
        CHECK(dt_lifted_unknown_calls == 0,
              "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    }
}

static void scenario_rally_mine_owner_matrix(void)
{
    for (uint32_t owner = 0u; owner < 16u; owner++) {
        Scene s;
        if (!rally_mine_scene(&s, 0x40u, 0x6FB5F84Cu, owner, 0xDDu, 0u,
                              0xDDu, 1))
            return;
        CPU c;
        dt_lifted_cpu_init(&c);
        const Wc3DtDecision decision = wc3_dt_test_smart_decide(
            &c, s.selection, s.source, 1, 1, s.target);
        char name[64];
        snprintf(name, sizeof name, "rally_mine_owner_%u", owner);
        CHECK(decision.reason == WC3_DT_REASON_RALLY_TO_GOLD_MINE,
              "%s owner=%u reason=%d, want rally-to-gold-mine", name, owner,
              (int)decision.reason);
        CHECK(decision.priority == WC3_DT_SMART_LOW,
              "%s owner=%u priority=%d, want LOW", name, owner,
              (int)decision.priority);
        CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER,
              "%s owner=%u tap=%d, want SMART_ORDER", name, owner,
              (int)decision.tap_action);
        CHECK(decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
              "%s owner=%u long=%d, want NATIVE_LEFT", name, owner,
              (int)decision.long_action);
        check_gold_mine_query(name, &s);
    }
}

static void scenario_rally_mine_negatives(void)
{
    Scene s;
    if (!rally_mine_scene(&s, 0u, 0x6FB5F84Cu, 0u, 0xDDu, 0u, 0xDDu, 1))
        return;
    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision barracks = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    check_rally_mine_decision("rally_mine_barracks_source", &barracks, 0);
    check_no_gold_mine_query("rally_mine_barracks_source");

    /* 0x80 is ANCIENT, not TOWNHALL.  An Ancient of War beside a gold mine
     * must keep the normal tap/long-tap layout. */
    if (!rally_mine_scene(&s, 0x80u, 0x6FB5F84Cu, 0u, 0xDDu, 0u, 0xDDu, 1))
        return;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision ancient = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    check_rally_mine_decision("rally_mine_ancient_source", &ancient, 0);
    check_no_gold_mine_query("rally_mine_ancient_source");

    if (!rally_mine_scene(&s, 0x40u, 0x6FAD71CCu, 0u, 0xDDu, 0u, 0xDDu, 0))
        return;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision ordinary = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    check_rally_mine_decision("rally_mine_ordinary_target", &ordinary, 0);
    /* The source is a Town Hall and the native gate passes, so the generic
     * query runs; its zero answer is what keeps the ordinary target out. */
    check_gold_mine_query("rally_mine_ordinary_target", &s);

    if (!rally_mine_scene(&s, 0x40u, 0x6FB5F84Cu, 0u, 0u, 0u, 0xDDu, 1))
        return;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision move_accepted = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    CHECK(move_accepted.reason != WC3_DT_REASON_RALLY_TO_GOLD_MINE,
          "rally_mine_move_accepted reason=%d, want no rally intent",
          (int)move_accepted.reason);
    check_no_gold_mine_query("rally_mine_move_accepted");

    if (!rally_mine_scene(&s, 0x40u, 0x6FB5F84Cu, 0u, 0xDDu, 0u, 0u, 1))
        return;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision patrol_accepted = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    CHECK(patrol_accepted.reason != WC3_DT_REASON_RALLY_TO_GOLD_MINE,
          "rally_mine_patrol_accepted reason=%d, want no rally intent",
          (int)patrol_accepted.reason);
    check_no_gold_mine_query("rally_mine_patrol_accepted");

    if (!rally_mine_scene(&s, 0x40u, 0x6FB5F84Cu, 0u, 0xDDu, 0xDDu, 0xDDu, 1))
        return;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision rally_refused = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    CHECK(rally_refused.reason != WC3_DT_REASON_RALLY_TO_GOLD_MINE,
          "rally_mine_rally_refused reason=%d, want no rally intent",
          (int)rally_refused.reason);
    check_no_gold_mine_query("rally_mine_rally_refused");

    if (!rally_mine_scene(&s, 0x40u, 0x6FB5F84Cu, 0u, 0xDDu, 0u, 0xDDu, 1))
        return;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision grouped = wc3_dt_test_smart_decide_count(
        &c, s.selection, s.source, 1, 1, 2u, s.target);
    check_rally_mine_decision("rally_mine_group_count_2", &grouped, 0);
    check_no_gold_mine_query("rally_mine_group_count_2");
}

/*
 * LOW selection with a target answer.  The 0xDC unit-target marker plus a
 * generic 0 is ambiguous: a building ability (Return Resources) answers 0
 * with a descriptor accept, while an empty transport answers 0 with a
 * descriptorless target.  The target descriptor answer separates them.  The
 * same marker plus 0x52 is the Cargo Hold accept and must order.  The 0xDD
 * ground path plus a generic 0 is the Replenish case and must also order.
 */
static void scenario_low_target_owned(const char *name,
                                      uint32_t target_owner,
                                      uint32_t selection_answer,
                                      uint32_t selection_flag,
                                      uint32_t target_answer,
                                      uint32_t target_desc_answer,
                                      Wc3DtSmartPriority want_priority,
                                      Wc3DtGestureAction want_tap,
                                      Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_source_answer = selection_answer;
    dt_lifted_source_flag = selection_flag;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = target_answer;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = target_desc_answer;
    wr16(s.target + 0x58u, (uint16_t)target_owner);

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == want_priority,
          "%s owner=%u priority=%d, want %d", name, target_owner,
          (int)priority, (int)want_priority);
    CHECK(dt_lifted_source_calls == 1,
          "%s owner=%u source +0x260 calls=%d, want 1 (per-unit base)",
          name, target_owner, dt_lifted_source_calls);
    CHECK(dt_lifted_target_calls == 2,
          "%s owner=%u +0x260 calls=%d, want 2 (source + target)", name,
          target_owner, dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "%s owner=%u descriptor +0x250 calls=%d, want 1 (target only)",
          name, target_owner, dt_lifted_old_calls);
    CHECK(dt_lifted_unit_state_calls == 0,
          "%s owner=%u state calls=%d, want 0 (target health is not read)",
          name, target_owner, dt_lifted_unit_state_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s owner=%u unknown dispatch %08X", name, target_owner,
          dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s owner=%u flag=%08X, want %08X", name, target_owner,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common(name, &s, priority, want_tap, want_long, 1, 0xD0003u);
}

static void scenario_low_target(const char *name, uint32_t selection_answer,
                                uint32_t selection_flag,
                                uint32_t target_answer,
                                uint32_t target_desc_answer,
                                Wc3DtSmartPriority want_priority,
                                Wc3DtGestureAction want_tap,
                                Wc3DtGestureAction want_long)
{
    scenario_low_target_owned(name, 0u, selection_answer, selection_flag,
                              target_answer, target_desc_answer,
                              want_priority, want_tap, want_long);
}

/*
 * The LOW axis must be equally owner-invariant.  A neutral gold mine whose
 * selection query returns the 0xDC/1 unit marker stays LOW for every target
 * owner; the target 0xDD evidence refuses and tap selects.  This is the
 * counterpart to the undamaged 0/0 HIGH matrix.
 */
static void scenario_low_target_owner_matrix(void)
{
    for (uint32_t owner = 0u; owner < 16u; owner++) {
        char name[64];
        snprintf(name, sizeof name, "low_target_owner_%u", owner);
        scenario_low_target_owned(
            name, owner, 0xDCu, 1u, 0xDDu, 0xDDu,
            WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
            WC3_DT_ACTION_SMART_ORDER);
    }
}

/*
 * Exhaust the production integration over the low selection markers and the
 * target answer pair.  The expected lift is written out literally, not taken
 * from the policy helper, so an over-broad or disabled rule fails here even
 * when the pure helper and the executor agree with each other.
 *
 *   any LOW + target answer 0x52                     -> execution accept
 *   everything else, including generic raw 0         -> select
 *
 * A generic 0 only means that some target ability accepted; a Town Hall
 * Rally can return it for a farm without the source being able to rally.
 * Named Cargo/Replenish adapters are the only raw-zero execution lifts and
 * are covered by their own scenarios.  A target descriptor answer is
 * capability evidence only.  In particular a descriptor 0x52 or a
 * descriptorless transport pair does not lift LOW.
 */
static void scenario_low_target_matrix(void)
{
    static const uint32_t selection_answers[] = { 0xDCu, 0xDDu };
    static const uint32_t selection_flags[] = { 1u, 0u };
    static const uint32_t target_answers[] = { 0u, 0x52u, 0xDCu, 0xDDu };
    static const uint32_t target_desc_answers[] = { 0u, 0x52u, 0xDCu, 0xDDu };

    for (size_t s = 0;
         s < sizeof(selection_answers) / sizeof(selection_answers[0]); s++) {
        for (size_t a = 0;
             a < sizeof(target_answers) / sizeof(target_answers[0]); a++) {
            for (size_t d = 0;
                 d < sizeof(target_desc_answers) /
                         sizeof(target_desc_answers[0]); d++) {
                const uint32_t selection = selection_answers[s];
                const uint32_t answer = target_answers[a];
                const uint32_t target_desc = target_desc_answers[d];
                const int lifts = answer == 0x52u;
                char name[96];
                snprintf(name, sizeof name,
                         "low_matrix_sel_%02X_ans_%02X_desc_%02X",
                         selection, answer, target_desc);
                scenario_low_target(
                    name, selection, selection_flags[s], answer, target_desc,
                    lifts ? WC3_DT_SMART_HIGH : WC3_DT_SMART_LOW,
                    lifts ? WC3_DT_ACTION_SMART_ORDER
                          : WC3_DT_ACTION_NATIVE_LEFT,
                    lifts ? WC3_DT_ACTION_NATIVE_LEFT
                          : WC3_DT_ACTION_SMART_ORDER);
            }
        }
    }
}

/*
 * Orc Burrow descriptor shape.  The unit-target base returns 0xDC/flag 1.
 * The target's descriptor +0x250 path returns the Cargo Hold accept code
 * 0x52 when there is room, which lifts LOW to HIGH; 0xDD and a generic 0
 * stay LOW so a full Cargo Hold is still refused.  The source +0x260 call
 * is the base; the only +0x250 call is the target descriptor query.
 */
static void scenario_burrow_descriptor(const char *name,
                                       uint32_t desc_answer,
                                       Wc3DtSmartPriority want_priority,
                                       Wc3DtGestureAction want_tap,
                                       Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = desc_answer;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == want_priority,
          "%s priority=%d, want %d", name, (int)priority,
          (int)want_priority);
    CHECK(dt_lifted_source_calls == 1,
          "%s source +0x260 calls=%d, want 1 (per-unit base)", name,
          dt_lifted_source_calls);
    CHECK(dt_lifted_target_calls == 2,
          "%s +0x260 calls=%d, want 2 (source + target)", name,
          dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 1,
          "%s descriptor +0x250 calls=%d, want 1 (target only)", name,
          dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    if (want_tap == WC3_DT_ACTION_SMART_ORDER) {
        check_common(name, &s, priority, want_tap, want_long, 1, 0xD0003u);
    } else {
        check_common(name, &s, priority, want_tap, want_long, 0, 0u);
    }
}

/*
 * Live Peon + Burrow capacity case.  The device trace has target_kind=0, the
 * per-unit +0x260 source answer 0xDC/flag 1, and both generic target
 * validators 0xDD.  The target's own Cargo validator is asked with the
 * resolved load order.  The 2026-11-30 full-Burrow trace shows that this
 * validator also returns raw 0 when the Burrow is full, exactly like the
 * roomy trace.  Raw 0 therefore is not a roomy/full discriminator by itself.
 * The helper/owner/loadable parameters only steer the lifted validator's
 * internal branches to produce the raw answer; the decision consumes that
 * answer and never re-checks the branches.  This is an order-answer rule,
 * not an owner or building classification.
 */
static void scenario_burrow_capacity_live(const char *name,
                                          uint32_t helper_answer,
                                          uint32_t cargo_gate_answer,
                                          uint32_t owner_check_answer,
                                          uint32_t loadable_answer,
                                          uint32_t result_predicate_answer,
                                          uint32_t cargo_slot_answer,
                                          uint32_t cargo_slot_ret,
                                          Wc3DtSmartPriority want_priority,
                                          Wc3DtGestureAction want_tap,
                                          Wc3DtGestureAction want_long)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    /* This scenario is specifically about the named Cargo validator.  The
     * ordinary target snapshots install no validator, so their decision is
     * based on generic unit evidence only. */
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
    wr32(s.vtable + 0x308u, DT_VA_CARGO_KIND_HOLD);
    /* The real L_6F496B80 walks the cargo ability's own list before it
     * inspects the target unit.  The empty shape has the native empty-list
     * sentinel and reaches the 0xDD no-slot result.  The full shape has a
     * non-empty list, a selected slot, and the source's full-transport
     * status; the checked B80 path then returns 0x36 with out -1. */
    const int full_slot = (cargo_slot_ret == 0x36u ||
                           cargo_slot_ret == 0xBCu);
    if (!full_slot) {
        wr32(s.target_ability + 0x2BCu, 0xFFFFFFFFu);
        wr32(s.target_ability + 0x2C0u, 0xFFFFFFFFu);
        /* Historical empty-Burrow accept metadata.  This row keeps the
         * checked raw-zero selected-slot result; the 2026-12-02 Burrow
         * capture uses the 0xDD/-1 empty-list shape and is covered by the
         * zero-gated Cargo policy. */
        wr32(s.target_ability + 0x20u, 0x80090u);
        wr32(s.source + 0x15Cu, 0u);
        wr32(s.source + 0x158u, 0u);
        wr32(0x6FCD52F0u, 1u);
        dt_lifted_cargo_list = 0;
        dt_lifted_cargo_list2 = 0;
        dt_lifted_cargo_ability = 0;
    } else {
        wr32(s.target_ability + 0x2BCu, s.target_ability);
        wr32(s.target_ability + 0x2C0u, s.target_ability);
        wr32(s.target_ability + 0x20u, 0x80000u);
        wr32(s.target_ability + 0xDCu, 2u);
        wr32(s.target_ability + 0x218u, 0x81u);
        wr32(s.target_ability + 0x224u, 1u);
        wr32(s.target + 0x2BCu, s.target);
        wr32(s.target + 0x2C0u, s.target);
        wr32(s.target + 0x20u, 0x80000u);
        wr32(s.target + 0xDCu, 2u);
        wr32(s.target + 0x218u, 0x81u);
        wr32(s.target + 0x224u, 1u);
        wr32(s.source + 0x15Cu, 1u);
        wr32(s.source + 0x158u, 0u);
        /* The installed trace had this source-flag gate clear, which makes
         * B80 skip the checked branch and return the ambiguous 0/0 fast
         * path.  Production must force the checked branch for this one
         * query and restore the game's zero afterwards. */
        wr32(0x6FCD52F0u, 0u);
        dt_lifted_cargo_list = s.target_ability + 0x2BCu;
        dt_lifted_cargo_list2 = s.target + 0x2BCu;
        dt_lifted_cargo_ability = s.target_ability;
    }
    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;
    dt_lifted_capacity_answer = helper_answer;
    dt_lifted_cargo_gate_answer = cargo_gate_answer;
    dt_lifted_owner_check_answer = owner_check_answer;
    dt_lifted_loadable_answer = loadable_answer;
    dt_lifted_result_predicate_answer = result_predicate_answer;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == want_priority,
          "%s priority=%d, want %d", name, (int)priority,
          (int)want_priority);
    CHECK(dt_lifted_source_iter_calls == 1,
          "%s source list calls=%d, want 1 (per-unit only)", name,
          dt_lifted_source_iter_calls);
    CHECK(dt_lifted_source_calls == 1,
          "%s source +0x260 calls=%d, want 1 (per-unit base)", name,
          dt_lifted_source_calls);
    CHECK(dt_lifted_old_calls == 1,
          "%s +0x250 calls=%d, want 1 (target descriptor only)", name,
          dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == 2,
          "%s +0x260 calls=%d, want 2 "
          "(source per-unit + target unit)", name,
          dt_lifted_target_calls);
    /* The Cargo validator must be asked the resolved load order 0xD000F,
     * which skips its smart-order owner gate.  If the control regresses to
     * passing 0xD0003, the gate runs and this count becomes 1.  The gate is
     * not a capacity answer: it refuses an empty and a full Burrow alike. */
    CHECK(dt_lifted_owner_check_calls == 0,
          "%s smart-order owner gate calls=%d, want 0 "
          "(Cargo validator must be asked the resolved load order)",
          name, dt_lifted_owner_check_calls);
    CHECK(wc3_dt_test_capacity_calls == 1,
          "%s capacity check calls=%d, want 1", name,
          wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_cargo_kind_real_calls == 1,
          "%s real cargo kind calls=%d, want 1", name,
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_cargo_kind_this == s.target_ability,
          "%s cargo kind this=%08X, want target ability %08X", name,
          dt_lifted_cargo_kind_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_order == 0xD000Fu,
          "%s capacity order=%08X, want resolved load 000D000F", name,
          wc3_dt_test_capacity_order);
    CHECK(wc3_dt_test_capacity_source == s.source,
          "%s capacity source=%08X, want selected source %08X "
          "(the real 8E0 call passes the source, not target %08X)",
          name, wc3_dt_test_capacity_source, s.source, s.target);
    CHECK(wc3_dt_test_capacity_source != s.target,
          "%s capacity source=%08X must not be the target %08X",
          name, wc3_dt_test_capacity_source, s.target);
    CHECK(wc3_dt_test_capacity_this == s.target_ability,
          "%s capacity this=%08X, want cargo ability %08X "
          "(native L_6F4965D0 uses its own ecx)",
          name, wc3_dt_test_capacity_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_this != s.target,
          "%s capacity this=%08X must not be the target unit %08X",
          name, wc3_dt_test_capacity_this, s.target);
    CHECK(wc3_dt_test_capacity_ret == cargo_slot_ret,
          "%s capacity ret=%08X, want %08X", name,
          wc3_dt_test_capacity_ret, cargo_slot_ret);
    CHECK(wc3_dt_test_capacity_out == cargo_slot_answer,
          "%s capacity out=%08X, want %08X", name,
          wc3_dt_test_capacity_out, cargo_slot_answer);
    CHECK(dt_lifted_cargo_gate_calls == 0,
          "%s cargo entry +0x268 calls=%d, want 0 "
          "(production must call the named validator directly)", name,
          dt_lifted_cargo_gate_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    CHECK(rd32(0x6FCD52F0u) == (full_slot ? 0u : 1u),
          "%s source-flag gate=%08X, want %u after the query",
          name, rd32(0x6FCD52F0u), full_slot ? 0u : 1u);
    if (want_tap == WC3_DT_ACTION_SMART_ORDER) {
        check_common(name, &s, priority, want_tap, want_long, 1, 0xD0003u);
    } else {
        check_common(name, &s, priority, want_tap, want_long, 0, 0u);
    }
}

/*
 * Source-gate regression for the airship report.
 *
 * The real capacity entry L_6F4968E0 rejects a source before it calls B80
 * when source->vtable+0x13C answers nonzero, and returns 0xDD with the
 * scratch value still -1.  That is the same Cargo fact shape as the roomy
 * empty-Burrow path.  Before the source-gate fact the policy mapped every
 * checked 0xDD/-1 to an execution accept, so a selected source the native
 * wrapper rejects still got HIGH/ORDER/SELECT.
 *
 * The scene mirrors `burrow_peon_empty_live` except for the source gate.  It
 * is a host regression over the lifted 8E0 body, not a device capture: no
 * airship trace or rawcode is claimed here.  Required behavior is
 * LOW/SELECT/ORDER.  The existing empty-Burrow scenario is the positive
 * control with the same Cargo return and a zero source gate.
 */
static void scenario_cargo_source_gate_reject_owned(const char *name,
                                                    uint32_t target_owner,
                                                    uint32_t target_type)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr16(s.target + 0x58u, (uint16_t)target_owner);
    if (target_type)
        wr32(s.target + 0x30u, target_type);
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
    wr32(s.vtable + 0x308u, DT_VA_CARGO_KIND_HOLD);
    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    wr32(s.target_ability + 0x2BCu, 0xFFFFFFFFu);
    wr32(s.target_ability + 0x2C0u, 0xFFFFFFFFu);
    wr32(s.source + 0x15Cu, 0u);
    wr32(s.source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 0u);
    dt_lifted_cargo_list = 0;
    dt_lifted_cargo_list2 = 0;
    dt_lifted_cargo_ability = 0;

    dt_lifted_source_gate_answer = 1u;
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;
    dt_lifted_capacity_answer = 0u;
    dt_lifted_cargo_gate_answer = 1u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;
    dt_lifted_result_predicate_answer = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "%s priority=%d, want LOW", name, (int)priority);
    CHECK(wc3_dt_test_capacity_calls == 1,
          "%s capacity calls=%d, want 1", name,
          wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_cargo_kind_real_calls == 1,
          "%s real cargo kind calls=%d, want 1", name,
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_cargo_kind_this == s.target_ability,
          "%s cargo kind this=%08X, want target ability %08X", name,
          dt_lifted_cargo_kind_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_order == 0xD000Fu,
          "%s capacity order=%08X, want resolved load 000D000F", name,
          wc3_dt_test_capacity_order);
    CHECK(wc3_dt_test_capacity_source == s.source,
          "%s capacity source=%08X, want %08X", name,
          wc3_dt_test_capacity_source, s.source);
    CHECK(wc3_dt_test_capacity_this == s.target_ability,
          "%s capacity this=%08X, want %08X", name,
          wc3_dt_test_capacity_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_ret == 0xDDu,
          "%s capacity ret=%08X, want 000000DD", name,
          wc3_dt_test_capacity_ret);
    CHECK(wc3_dt_test_capacity_out == 0xFFFFFFFFu,
          "%s capacity out=%08X, want FFFFFFFF", name,
          wc3_dt_test_capacity_out);
    CHECK(dt_lifted_cargo_gate_calls == 0,
          "%s cargo entry +0x268 calls=%d, want 0", name,
          dt_lifted_cargo_gate_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    CHECK(rd32(0x6FCD52F0u) == 0u,
          "%s source-flag gate=%08X, want 0", name,
          rd32(0x6FCD52F0u));
    check_gestures(name, priority, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);
}


/*
 * Neutral invulnerable empty-panel rule.  The target is a LOW unit refusal
 * (generic unit/descriptor 0xDD) in neutral owner slot 12..15.  The source's
 * native Amov query gates the target probes; the target must carry Avul and
 * must not carry any ability in the ASbs selling family.  The intent only
 * swaps tap/long-tap and keeps LOW priority and the REFUSE target verdict.
 * A native gold-mine target is excluded from the intent (tap selects the
 * mine, long tap orders); its CAbilityGoldMineBase query runs only for an
 * otherwise-applicable intent.  The ability classifier is a per-class
 * recording stub in this host fixture.
 */
static int neutral_empty_panel_scene(Scene *s, uint32_t target_owner,
                                     uint32_t movable,
                                     uint32_t invulnerable,
                                     uint32_t selling,
                                     uint32_t gold_mine)
{
    if (!scene_init(s))
        return 0;
    if (!scene_source_vtable(s))
        return 0;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;
    wr16(s->target + 0x58u, (uint16_t)target_owner);
    dt_lifted_movable_result = movable;
    dt_lifted_invulnerable_result = invulnerable;
    dt_lifted_sell_result = selling;
    dt_lifted_gold_mine_result = gold_mine ? s->target_ability : 0u;
    return 1;
}

static void scenario_neutral_empty_panel_case(const char *name,
                                              uint32_t target_owner,
                                              uint32_t movable,
                                              uint32_t invulnerable,
                                              uint32_t selling,
                                              uint32_t gold_mine,
                                              uint32_t count,
                                              int want_intent)
{
    Scene s;
    if (!neutral_empty_panel_scene(&s, target_owner, movable,
                                   invulnerable, selling, gold_mine))
        return;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision decision = wc3_dt_test_smart_decide_count(
        &c, s.selection, s.source, 1, 1, count, s.target);

    const int neutral = target_owner >= 12u && target_owner < 16u;
    const int want_movable_calls = neutral ? 1 : 0;
    const int want_invulnerable_calls =
        neutral && movable != 0u ? 1 : 0;
    const int want_sell_calls =
        neutral && movable != 0u && invulnerable != 0u ? 1 : 0;
    const int want_gold_mine_calls =
        neutral && movable != 0u && invulnerable != 0u && selling == 0u
            ? 1
            : 0;

    CHECK(decision.priority == WC3_DT_SMART_LOW,
          "%s priority=%d, want LOW", name, (int)decision.priority);
    CHECK(decision.target_verdict == WC3_DT_TARGET_REFUSE,
          "%s target_verdict=%d, want REFUSE", name,
          (int)decision.target_verdict);
    CHECK(dt_lifted_movable_calls == want_movable_calls,
          "%s movable queries=%d, want %d", name,
          dt_lifted_movable_calls, want_movable_calls);
    CHECK(dt_lifted_invulnerable_calls == want_invulnerable_calls,
          "%s invulnerable queries=%d, want %d", name,
          dt_lifted_invulnerable_calls, want_invulnerable_calls);
    CHECK(dt_lifted_sell_calls == want_sell_calls,
          "%s selling queries=%d, want %d", name, dt_lifted_sell_calls,
          want_sell_calls);
    CHECK(dt_lifted_gold_mine_calls == want_gold_mine_calls,
          "%s gold-mine queries=%d, want %d", name,
          dt_lifted_gold_mine_calls, want_gold_mine_calls);
    if (want_gold_mine_calls)
        check_gold_mine_query(name, &s);

    if (want_movable_calls) {
        CHECK(dt_lifted_movable_this == s.source,
              "%s movable query this=%08X, want source %08X", name,
              dt_lifted_movable_this, s.source);
        CHECK(dt_lifted_movable_args[0] == 0x416D6F76u,
              "%s movable class=%08X, want Amov 416D6F76", name,
              dt_lifted_movable_args[0]);
        CHECK(dt_lifted_movable_args[1] == 0u,
              "%s movable subclass flag=%u, want 0", name,
              dt_lifted_movable_args[1]);
        CHECK(dt_lifted_movable_args[2] == 0u &&
                  dt_lifted_movable_args[3] == 1u &&
                  dt_lifted_movable_args[4] == 1u,
              "%s movable flags=%u/%u/%u, want 0/1/1", name,
              dt_lifted_movable_args[2], dt_lifted_movable_args[3],
              dt_lifted_movable_args[4]);
    }
    if (want_invulnerable_calls) {
        CHECK(dt_lifted_invulnerable_this == s.target,
              "%s invulnerable query this=%08X, want target %08X", name,
              dt_lifted_invulnerable_this, s.target);
        CHECK(dt_lifted_invulnerable_args[0] == 0x4176756Cu,
              "%s invulnerable class=%08X, want Avul 4176756C", name,
              dt_lifted_invulnerable_args[0]);
        CHECK(dt_lifted_invulnerable_args[1] == 0u,
              "%s invulnerable subclass flag=%u, want 0", name,
              dt_lifted_invulnerable_args[1]);
        CHECK(dt_lifted_invulnerable_args[2] == 0u &&
                  dt_lifted_invulnerable_args[3] == 1u &&
                  dt_lifted_invulnerable_args[4] == 1u,
              "%s invulnerable flags=%u/%u/%u, want 0/1/1", name,
              dt_lifted_invulnerable_args[2],
              dt_lifted_invulnerable_args[3],
              dt_lifted_invulnerable_args[4]);
    }
    if (want_sell_calls) {
        CHECK(dt_lifted_sell_this == s.target,
              "%s selling query this=%08X, want target %08X", name,
              dt_lifted_sell_this, s.target);
        CHECK(dt_lifted_sell_args[0] == 0x41536273u,
              "%s selling class=%08X, want ASbs 41536273", name,
              dt_lifted_sell_args[0]);
        CHECK(dt_lifted_sell_args[1] == 1u,
              "%s selling subclass flag=%u, want 1", name,
              dt_lifted_sell_args[1]);
        CHECK(dt_lifted_sell_args[2] == 0u &&
                  dt_lifted_sell_args[3] == 1u &&
                  dt_lifted_sell_args[4] == 1u,
              "%s selling flags=%u/%u/%u, want 0/1/1", name,
              dt_lifted_sell_args[2], dt_lifted_sell_args[3],
              dt_lifted_sell_args[4]);
    }

    if (want_intent) {
        CHECK(decision.reason == WC3_DT_REASON_NEUTRAL_EMPTY_PANEL,
              "%s reason=%d, want neutral-empty-panel", name,
              (int)decision.reason);
        CHECK(decision.tap_action == WC3_DT_ACTION_SMART_ORDER &&
                  decision.long_action == WC3_DT_ACTION_NATIVE_LEFT,
              "%s actions=%d/%d, want SMART_ORDER/NATIVE_LEFT", name,
              (int)decision.tap_action, (int)decision.long_action);
    } else {
        CHECK(decision.reason == WC3_DT_REASON_LOW_ORDER,
              "%s reason=%d, want low-order", name,
              (int)decision.reason);
        CHECK(decision.tap_action == WC3_DT_ACTION_NATIVE_LEFT &&
                  decision.long_action == WC3_DT_ACTION_SMART_ORDER,
              "%s actions=%d/%d, want NATIVE_LEFT/SMART_ORDER", name,
              (int)decision.tap_action, (int)decision.long_action);
    }
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "%s flag=%08X, want %08X", name,
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
}

static void scenario_neutral_empty_panel_matrix(void)
{
    for (uint32_t owner = 12u; owner < 16u; owner++) {
        char name[64];
        snprintf(name, sizeof name, "neutral_empty_owner_%u", owner);
        scenario_neutral_empty_panel_case(name, owner, 0x1111u, 0x1111u,
                                          0u, 0u, 1u, 1);
    }
    for (uint32_t owner = 0u; owner < 12u; owner++) {
        char name[64];
        snprintf(name, sizeof name, "neutral_empty_non_neutral_%u", owner);
        scenario_neutral_empty_panel_case(name, owner, 0x1111u, 0x1111u,
                                          0u, 0u, 1u, 0);
    }
    scenario_neutral_empty_panel_case("neutral_empty_not_movable", 12u,
                                      0u, 0x1111u, 0u, 0u, 1u, 0);
    scenario_neutral_empty_panel_case("neutral_empty_not_invulnerable",
                                      12u, 0x1111u, 0u, 0u, 0u, 1u, 0);
    scenario_neutral_empty_panel_case("neutral_empty_selling_present",
                                      12u, 0x1111u, 0x1111u, 0x2222u, 0u,
                                      1u, 0);
    scenario_neutral_empty_panel_case("neutral_empty_group_two", 15u,
                                      0x1111u, 0x1111u, 0u, 0u, 2u, 1);
    for (uint32_t owner = 12u; owner < 16u; owner++) {
        char name[64];
        snprintf(name, sizeof name,
                 "neutral_empty_gold_mine_non_worker_%u", owner);
        scenario_neutral_empty_panel_case(name, owner, 0x1111u, 0x1111u,
                                          0u, 0x1111u, 1u, 0);
    }

    /* HIGH selection is final: even with neutral/invulnerable/selling=false
     * fixtures configured, the neutral-panel probes must not run. */
    Scene s;
    if (!neutral_empty_panel_scene(&s, 12u, 0x1111u, 0x1111u, 0u, 0u))
        return;
    dt_lifted_source_answer = 0x10u;
    dt_lifted_source_flag = 1u;
    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision high = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 1, s.target);
    CHECK(high.priority == WC3_DT_SMART_HIGH &&
              high.reason == WC3_DT_REASON_SELECTION_HIGH,
          "neutral_empty_high priority/reason=%d/%d, want HIGH/selection-high",
          (int)high.priority, (int)high.reason);
    CHECK(high.tap_action == WC3_DT_ACTION_SMART_ORDER &&
              high.long_action == WC3_DT_ACTION_NATIVE_LEFT,
          "neutral_empty_high actions=%d/%d, want SMART_ORDER/NATIVE_LEFT",
          (int)high.tap_action, (int)high.long_action);
    CHECK(dt_lifted_movable_calls == 0 &&
              dt_lifted_invulnerable_calls == 0 &&
              dt_lifted_sell_calls == 0 &&
              dt_lifted_gold_mine_calls == 0,
          "neutral_empty_high probes=%d/%d/%d/%d, want 0/0/0/0",
          dt_lifted_movable_calls, dt_lifted_invulnerable_calls,
          dt_lifted_sell_calls, dt_lifted_gold_mine_calls);

    /* An accepted target order is already HIGH; the neutral-panel exception
     * only targets REFUSE/UNKNOWN verdicts and must not probe in this case. */
    Scene accept;
    if (!neutral_empty_panel_scene(&accept, 12u, 0x1111u, 0x1111u, 0u,
                                   0u))
        return;
    dt_lifted_probe_target_kind = 1u;
    dt_lifted_target_kind = 0u;
    dt_lifted_source_ability = accept.source_ability;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_unit_answer = 0x52u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision accepted = wc3_dt_test_smart_decide(
        &c, accept.selection, accept.source, 1, 1, accept.target);
    CHECK(accepted.priority == WC3_DT_SMART_HIGH,
          "neutral_empty_accept priority=%d, want HIGH",
          (int)accepted.priority);
    CHECK(accepted.reason != WC3_DT_REASON_NEUTRAL_EMPTY_PANEL,
          "neutral_empty_accept reason=%d, must not be neutral-empty-panel",
          (int)accepted.reason);
    CHECK(dt_lifted_movable_calls == 0 &&
              dt_lifted_invulnerable_calls == 0 &&
              dt_lifted_sell_calls == 0 &&
              dt_lifted_gold_mine_calls == 0,
          "neutral_empty_accept probes=%d/%d/%d/%d, want 0/0/0/0",
          dt_lifted_movable_calls, dt_lifted_invulnerable_calls,
          dt_lifted_sell_calls, dt_lifted_gold_mine_calls);
}

#endif /* WC3_TESTS_DIRECT_TOUCH_PRODUCTION_SCENARIOS_H */

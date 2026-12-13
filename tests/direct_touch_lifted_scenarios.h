/*
 * Lifted direct-touch scenarios moved out of direct_touch_lifted_test.c
 * to keep the test source under R4.  Included exactly once, after the
 * shared helpers; the static functions see the same translation-unit state.
 */
#ifndef WC3_TESTS_DIRECT_TOUCH_LIFTED_SCENARIOS_H
#define WC3_TESTS_DIRECT_TOUCH_LIFTED_SCENARIOS_H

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


#endif /* WC3_TESTS_DIRECT_TOUCH_LIFTED_SCENARIOS_H */

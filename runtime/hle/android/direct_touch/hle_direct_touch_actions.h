/* Target resolution, order planning and pointer helpers for hle_direct_touch.c.
 * Moved verbatim out of hle_direct_touch.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_DIRECT_TOUCH_ACTIONS_H
#define WC3_HLE_ANDROID_DIRECT_TOUCH_ACTIONS_H

typedef struct {
    uint32_t desc;
    uint32_t order;
    uint32_t player_id;
    uint32_t target_unit;
    uint32_t target_kind;
} DtSmartProbe;

/* Smart descriptors come from the game's own builders.  A left pick on a
 * controllable target returns a CUnit, and the native left-click path builds
 * its descriptor with 0x6F6A2CA0 (L_6F3948B7) before querying the selection.
 * The right-click ghost builder 0x6F6A2C50 needs a CGhostImage, but a right
 * pick on a friendly CUnit returns that same CUnit and 0x6F21B730 rejects it.
 * There is no ghost to build from for these targets, so the CUnit descriptor
 * is the only usable one.
 *
 * The opaque pick wrapper at CUnit+0x28 / pick+0x08 is not a ghost and must
 * never be probed: rev 11 validated an arbitrary wrapper field, passed it to
 * 0x6F21B730, and called through a non-code vtable.
 */

/* Build the target descriptor with the game's own CUnit builder.  The native
 * left-click path calls 0x6F6528C0(target) to choose the query form, then
 * 0x6F6A2CA0 to build the descriptor.  The query's third argument is always
 * zero in that path: it is not the target holder and not a handle pair.
 * Passing the target holder (rev 13) made every selected unit's order owner
 * mismatch and the game returned 0xDD for every target. */
static int dt_smart_probe_begin(CPU *c, uint32_t target_unit,
                                DtSmartProbe *probe)
{
    if (probe) memset(probe, 0, sizeof *probe);
    if (!c || !target_unit || !probe) return 0;
    if (!dt_guest_readable(target_unit, 0x250u)) return 0;
    if (!dt_guest_readable(DT_SMART_ORDER_GLOBAL, 4u) ||
        !dt_guest_readable(DT_PLAYER_MANAGER, 4u)) return 0;
    const uint32_t manager = wc3_rd32g(DT_PLAYER_MANAGER);
    if (!manager || !dt_guest_readable(manager + 0x28u, 2u)) return 0;
    probe->player_id = wc3_rd16g(manager + 0x28u);
    probe->order = wc3_rd32g(DT_SMART_ORDER_GLOBAL);
    probe->target_unit = target_unit;

    /* L_6F3948B7 asks the game which query form applies before it builds
     * the descriptor.  The answer is a game-native 0/1, not a rawcode or
     * ability-class classification. */
    probe->target_kind = dt_call_thiscall(
        c, target_unit, DT_FN_SMART_TARGET_KIND, 0, NULL);

    probe->desc = dt_scratch_alloc();
    if (!probe->desc) return 0;
    /* L_6F393058 runs 0x6F0731A0 before the descriptor builder.  The branch
     * flag is cleared by dt_smart_query_run() immediately before the query,
     * so this probe leaves the game's flag untouched on every failure path. */
    const uint32_t prep = dt_call_thiscall(c, 0u, DT_FN_SMART_PREP, 0, NULL);

    (void)dt_call_thiscall(c, probe->desc, DT_FN_SMART_DESC_BUILD_UNIT, 1,
                           &target_unit);

    dt_log("smart probe prep=%08X target=%08X desc=%08X order=%08X "
           "player=%u kind=%u "
           "fields=%08X,%08X,%08X,%08X,%08X,%08X",
           prep, target_unit, probe->desc, probe->order, probe->player_id,
           probe->target_kind,
           wc3_rd32g(probe->desc + 0x00u), wc3_rd32g(probe->desc + 0x04u),
           wc3_rd32g(probe->desc + 0x08u), wc3_rd32g(probe->desc + 0x0Cu),
           wc3_rd32g(probe->desc + 0x10u), wc3_rd32g(probe->desc + 0x14u));
    if (!dt_guest_readable(probe->desc, DT_SMART_DESC_SIZE)) {
        dt_log("smart probe desc unreadable desc=%08X", probe->desc);
        dt_scratch_free(probe->desc);
        probe->desc = 0;
        return 0;
    }
    return 1;
}

static void dt_smart_probe_end(DtSmartProbe *probe)
{
    if (!probe) return;
    if (probe->desc) dt_scratch_free(probe->desc);
    probe->desc = 0;
}

/*
 * One native query answer.  `result` and `flag` are kept for the trace; `low`
 * is the combined answer after the branch predicate and concrete low orders.
 */
typedef struct {
    uint32_t result;
    uint32_t flag;
    int low;
    int concrete_queried;
    int concrete_ok;
    uint32_t move;
    uint32_t rally;
    uint32_t patrol;
} DtSmartAnswer;

/*
 * Run one native query with the lock/flag pair.  The flag is cleared before
 * the query and restored afterwards, so a read-only probe does not leave game
 * state behind on success or failure.  The lock helpers ignore `this`, so a
 * CUnit target can use the same guard as a selection.
 */
static int dt_smart_query_run_raw(CPU *c, uint32_t this_va, uint32_t query_fn,
                                  const uint32_t args[4],
                                  uint32_t *result_out, uint32_t *flag_out)
{
    if (result_out) *result_out = 0;
    if (flag_out) *flag_out = 0;
    if (!c || !this_va || !args) return 0;
    if (!dt_guest_readable(DT_SMART_FLAG_GLOBAL, 4u)) return 0;

    const uint32_t old_flag = wc3_rd32g(DT_SMART_FLAG_GLOBAL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, 0u);
    (void)dt_call_thiscall(c, this_va, DT_FN_SMART_LOCK, 0, NULL);
    const uint32_t result = dt_call_thiscall(c, this_va, query_fn, 4, args);
    (void)dt_call_thiscall(c, this_va, DT_FN_SMART_UNLOCK, 0, NULL);
    const uint32_t flag = wc3_rd32g(DT_SMART_FLAG_GLOBAL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, old_flag);

    if (result_out) *result_out = result;
    if (flag_out) *flag_out = flag;
    return 1;
}

/* Selection-wide query: +0x1F4 is defined only for a non-empty selection. */
static int dt_smart_query_run(CPU *c, uint32_t selection, uint32_t query_fn,
                              const uint32_t args[4],
                              uint32_t *result_out, uint32_t *flag_out)
{
    if (!c || !selection || !args) return 0;
    if (!dt_guest_readable(selection + DT_SELECTION_HEAD, 4u)) return 0;
    return dt_smart_query_run_raw(c, selection, query_fn, args, result_out,
                                  flag_out);
}

/* Target-side query: the object is a CUnit, not a selection. */
static int dt_smart_query_run_object(CPU *c, uint32_t object,
                                     uint32_t query_fn,
                                     const uint32_t args[4],
                                     uint32_t *result_out,
                                     uint32_t *flag_out)
{
    if (!c || !object || !args) return 0;
    if (!dt_guest_readable(object, 0x250u)) return 0;
    return dt_smart_query_run_raw(c, object, query_fn, args, result_out,
                                  flag_out);
}

/*
 * Ask the game to validate one concrete low-list order against this
 * selection.  The smart query result alone cannot separate a low order from
 * attack/repair: every accepted unit-target ability returns 0.  Re-asking
 * with the concrete order id lets the game decide; result 0 means the
 * selection resolves the smart order to that low order.
 *
 * Control supplies only the low-list order id.  It does not classify the
 * target, its abilities, its vtables or its rawcode.
 */
static int dt_native_low_order_query(CPU *c, uint32_t selection,
                                     uint32_t order,
                                     const DtSmartProbe *probe,
                                     uint32_t *result_out)
{
    if (result_out) *result_out = 0;
    if (!c || !selection || !probe || !probe->desc) return 0;

    const uint32_t args[4] = { order, probe->player_id, 0u, probe->desc };
    uint32_t result = 0;
    if (!dt_smart_query_run(c, selection, DT_FN_SMART_QUERY_DESC, args,
                            &result, NULL))
        return 0;
    dt_log("low-order native branch order=%08X query=%08X arg=%08X "
           "result=%08X", order, DT_FN_SMART_QUERY_DESC, probe->desc, result);
    if (result_out) *result_out = result;
    return 1;
}

/* Native smart-order base query.  The per-unit branch 0x6F293F10
 * (0x6F69DF70, ability +0x260) is the stable base for every target kind.
 * It returns the unit-target marker 0xDC/flag 1 for an ordinary unit, a
 * building and an Orc Burrow.  The right-click descriptor branch
 * 0x6F293FB0 is not used as the base: it accepts ordinary units and
 * buildings alike, so using it alone made every tap on another unit an
 * order.  The target's own descriptor and unit-target answers are asked
 * separately by dt_native_target_accepts() only for a LOW base; they decide
 * whether the target accepts the order (Cargo Hold 0x52, descriptorless
 * empty transport 0, or a 0xDD refusal).  The game's target-kind answer is
 * kept for the trace, not used to choose a query. */
static int dt_native_smart_is_low(CPU *c, uint32_t selection,
                                  const DtSmartProbe *probe,
                                  DtSmartAnswer *answer)
{
    if (answer) memset(answer, 0, sizeof *answer);
    if (!c || !selection || !probe || !probe->desc ||
        !probe->target_unit || !answer)
        return 0;

    /* Base: the native unit-target branch (0x6F293F10 -> 0x6F69DF70,
     * ability +0x260).  It returns the unit-target marker 0xDC/flag 1 for
     * both an ordinary unit and an Orc Burrow, so it is the stable LOW/HIGH
     * answer for ordinary units and keeps the old selection behavior.  It
     * cannot see a target that executes the order over the selected unit. */
    const uint32_t unit_args[4] = { probe->order, probe->player_id,
                                    0u, probe->target_unit };
    if (!dt_smart_query_run(c, selection, DT_FN_SMART_QUERY_UNIT, unit_args,
                            &answer->result, &answer->flag))
        return 0;

    answer->low = wc3_dt_native_smart_is_low(answer->result, answer->flag);
    const int branch_low = answer->low;

    /* Only branch result 0 is ambiguous: the native branch shares that code
     * between low move/rally/patrol and high unit-target abilities.  Every
     * nonzero result is already classified by wc3_dt_native_smart_is_low():
     * <3, flag==0 and >=0xDC are low; 3..0xDB with the flag set is a high
     * ability.  Ask all three concrete low-list orders only for the
     * ambiguous code; each is a question to the game, not an issued order.
     * The move answer is consumed only on the unit path (result != 0 or
     * flag != 0).  Result 0 with the flag clear is the ability path, where
     * a ground-move answer 0 must not demote repair. */
    answer->move = UINT32_MAX;
    answer->rally = UINT32_MAX;
    answer->patrol = UINT32_MAX;
    answer->concrete_ok = 1;
    answer->concrete_queried =
        wc3_dt_smart_needs_concrete(answer->result);
    const int move_authoritative =
        wc3_dt_concrete_move_authoritative(answer->result, answer->flag);
    if (answer->concrete_queried) {
        answer->concrete_ok = 0;
        int all_ok = 1;
        for (uint32_t i = 0; i < DT_LOW_ORDER_COUNT; i++) {
            uint32_t result = UINT32_MAX;
            if (!dt_native_low_order_query(c, selection,
                                           kDtConcreteLowOrders[i], probe,
                                           &result))
                all_ok = 0;
            if (i == DT_LOW_ORDER_MOVE) answer->move = result;
            if (i == DT_LOW_ORDER_RALLY) answer->rally = result;
            if (i == DT_LOW_ORDER_PATROL) answer->patrol = result;
        }
        answer->concrete_ok = all_ok;
        if (all_ok)
            answer->low = wc3_dt_concrete_low(
                answer->result, answer->flag,
                answer->move, answer->rally, answer->patrol);
    }
    dt_log("smart native branch kind=%u query=%08X arg=%08X "
           "result=%08X flag=%u branch_low=%d concrete=%s "
           "concrete_ok=%d move_auth=%d move=%08X rally=%08X "
           "patrol=%08X low=%d",
           probe->target_kind, DT_FN_SMART_QUERY_UNIT, probe->target_unit,
           answer->result, answer->flag, branch_low,
           answer->concrete_queried ? "queried" : "skipped",
           answer->concrete_ok, move_authoritative,
           answer->move, answer->rally, answer->patrol, answer->low);
    /* A failed concrete query is not a "rejected order" answer.  The
     * selection verdict becomes FALLBACK in the pure adapter. */
    if (answer->concrete_queried && !answer->concrete_ok)
        return 0;
    return 1;
}

/* Safety allowlist for the +0x2FC callee.  This is a class check, not a
 * target classification: 0x6F5823F0 belongs to CAbilityCargoHold, while
 * 0x6F4965D0 belongs to CAbilityAttack.  The Attack body is validation-only
 * too, but its capacity answer is not Cargo evidence.  The decision still
 * comes from the answer after this class gate. */
static int dt_cargo_validator_known(uint32_t validator)
{
    return validator == DT_FN_CAPACITY_CARGO;
}

/*
 * Cargo Hold, Bunker and EntangleCargo return 0 from the native +0x308
 * slot.  MeatCargo and DevourCargo share the same +0x2FC validator but
 * return 1: they carry corpses or devoured enemies, not the selected unit.
 * Ask the ability itself instead of classifying by rawcode, vtable or
 * ability-list order.  A missing or failed probe is not unit cargo.
 */
static int dt_cargo_is_unit_cargo(CPU *c, uint32_t ability, uint32_t vt)
{
    if (!c || !ability || !vt) return 0;
    if (!dt_guest_readable(vt, 0x30Cu)) return 0;
    const uint32_t fn = wc3_rd32g(vt + 0x308u);
    if (!fn || !wc3_guest_ok_fast(fn, 4u)) return 0;
    return dt_call_thiscall(c, ability, fn, 0, NULL) == 0u;
}

/* Safety allowlist for the Replenish ability's +0x2FC slot.  The Moon Well
 * trace exposes 0x6F6261F0, a thin wrapper that resolves the smart order and
 * calls the lifted C0/C1 Replenish validator.  The adapter does not call the
 * wrapper a second time: the target's +0x260 query already ran it, and its
 * answer is the generic unit answer.  This check only proves that the target
 * really has the named Replenish adapter instead of an arbitrary ability. */
static int dt_replenish_validator_known(uint32_t validator)
{
    return validator == DT_FN_REPLENISH_WRAPPER;
}

/* The core validator is shared by the generic target-unit ability family, so
 * it is not a Replenish identity.  The target order id is.  This check is
 * only reached when the generic unit answer is 0 and no wrapper was found;
 * the order getter is never called on the ordinary 0x52/0xDD paths. */
static int dt_replenish_target_order_known(uint32_t order)
{
    return order == DT_ORDER_REPLENISH ||
           order == DT_ORDER_REPLENISH_LIFE ||
           order == DT_ORDER_REPLENISH_MANA ||
           order == DT_ORDER_MANA_BATTERY;
}

/*
 * Run one Cargo Hold capacity query through the validation-only cargo-list
 * helper L_6F4968E0, guarded by the named +0x2FC Cargo Hold validator, with
 * the same lock/flag guard as the other native probes.  The validator itself
 * is not called: it is the class proof, and its execution wrapper can issue
 * an order.  We call the list helper directly with the Cargo Hold ability as
 * `this` and a scratch third argument so the real B80 out value is
 * observable.  One call is enough; a second call would consume the cargo list
 * and can change order refcounts.
 *
 * The returned value is the real 8E0 status.  An empty cargo list reaches
 * 0xDD with out -1 (roomy); a full/refused source reaches 0x36 or 0xBC
 * with out -1, and the unchecked fast path returns 0 with the selected slot
 * value.  The validator's own 0x52/0xDD mapping is not used here because it
 * collapses every nonzero capacity return to 0xDD.  The separate +0x268
 * order gate belongs to the execution wrapper and is not a roomy/full
 * signal: the device trace shows it blocking on a roomy Burrow.
 *
 * The validator entry is the allowlist for the ability slot.  No order is
 * issued by this query; the resolved order is only diagnostic here.
 */
#ifdef WC3_DT_TEST_HOOKS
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
#endif

/*
 * Read the source-side gate L_6F4968E0 calls before B80.  The real CUnit
 * implementation is the vtable +0x13C getter (game VA 0x6F68F6F0), which
 * returns bit 8 of CUnit+0x5C.  Query the virtual slot rather than that
 * field so subclass behavior stays native.  The wrapper still makes the
 * actual call; this read is only the fact that separates its early 0xDD
 * refusal from the checked 0xDD/-1 no-slot result.
 */
static int dt_source_cargo_gate(CPU *c, uint32_t source, uint32_t *answer)
{
    if (!c || !source || !answer) return 0;
    if (!dt_guest_readable(source, 4u)) return 0;
    const uint32_t vt = wc3_rd32g(source);
    if (!dt_guest_readable(vt, 0x140u)) return 0;
    const uint32_t fn = wc3_rd32g(vt + 0x13Cu);
    if (!fn || !wc3_guest_ok_fast(fn, 4u)) return 0;
    *answer = dt_call_thiscall(c, source, fn, 0, NULL);
    return 1;
}

static int dt_capacity_query_run(CPU *c, uint32_t ability,
                                 uint32_t validator, uint32_t order,
                                 uint32_t source, uint32_t target,
                                 uint32_t *result_out,
                                 Wc3DtCargoFacts *facts_out)
{
    if (result_out) *result_out = UINT32_MAX;
    if (facts_out) memset(facts_out, 0, sizeof *facts_out);
    if (!c || !ability || !validator || !result_out) return 0;
    /* Only the known validation-only Cargo body is safe to call. */
    if (validator != DT_FN_CAPACITY_CARGO) return 0;
    if (!dt_guest_readable(DT_SMART_FLAG_GLOBAL, 4u)) return 0;

    const uint32_t query_order = DT_SMART_ORDER_CARGO_LOAD;
    const uint32_t old_flag = wc3_rd32g(DT_SMART_FLAG_GLOBAL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, 0u);
    (void)dt_call_thiscall(c, ability, DT_FN_SMART_LOCK, 0, NULL);
    /* Run the validation-only cargo-list helper once.  The Cargo Hold
     * ability is the query object; B80 walks its +0x2BC list.  Pass a
     * scratch out pointer so the real slot result is observable without a
     * second call.  Repeated calls would consume the cargo list and can
     * change the order refcounts.
     *
     * B80 has an unchecked 0/0 fast path when the game's source-flag gate
     * 0x6FCD52F0 is clear.  That path is not a capacity answer: both a
     * roomy and a full non-empty cargo list can reach it.  The native order
     * path runs the checked branch, so force the same branch for this one
     * read-only query and restore the game's value immediately.  This is a
     * guard around the single call, not a second query or a fallback. */
    uint32_t slot_ret = UINT32_MAX;
    uint32_t slot_out = UINT32_MAX;
    int slot_queried = 0;
    const int cache_readable = dt_guest_readable(0x6FCD52F0u, 4u);
    const uint32_t pre_cache = cache_readable ? wc3_rd32g(0x6FCD52F0u)
                                              : 0xFFFFFFFFu;
    const uint32_t pre_ability_lo =
        dt_guest_readable(ability + 0x2BCu, 8u) ? wc3_rd32g(ability + 0x2BCu)
                                                : 0xFFFFFFFFu;
    const uint32_t pre_ability_hi =
        dt_guest_readable(ability + 0x2BCu, 8u) ? wc3_rd32g(ability + 0x2C0u)
                                                : 0xFFFFFFFFu;
    const uint32_t pre_ability_mask =
        dt_guest_readable(ability + 0x20u, 4u) ? wc3_rd32g(ability + 0x20u)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_target_lo =
        dt_guest_readable(target + 0x2BCu, 8u) ? wc3_rd32g(target + 0x2BCu)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_target_hi =
        dt_guest_readable(target + 0x2BCu, 8u) ? wc3_rd32g(target + 0x2C0u)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_source_15c =
        dt_guest_readable(source + 0x15Cu, 4u) ? wc3_rd32g(source + 0x15Cu)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_source_158 =
        dt_guest_readable(source + 0x158u, 4u) ? wc3_rd32g(source + 0x158u)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_source_mask =
        dt_guest_readable(source + 0x20u, 4u) ? wc3_rd32g(source + 0x20u)
                                              : 0xFFFFFFFFu;
    /* Capture the source gate before B80.  The wrapper calls the same slot
     * again and collapses this refusal into 0xDD, so the extra read is the
     * only way to keep it distinct from the checked no-slot result. */
    uint32_t source_gate_answer = 0u;
    const int source_gate_known =
        dt_source_cargo_gate(c, source, &source_gate_answer);
    if (cache_readable) wc3_wr32g(0x6FCD52F0u, 1u);
    uint32_t scratch = dt_scratch_alloc();
    if (scratch && wc3_guest_ok_fast(DT_FN_CAPACITY_CHECK, 4u)) {
        wc3_wr32g(scratch, 0xFFFFFFFFu);
        uint32_t slot_args[3] = { source, 1u, scratch };
        /* The Cargo Hold ability is the query object; the target unit is
         * never the query object.  The ability's +0x2BC list is the cargo
         * list B80 walks. */
        slot_ret = dt_call_thiscall(c, ability, DT_FN_CAPACITY_CHECK, 3,
                                    slot_args);
        slot_out = wc3_rd32g(scratch);
        slot_queried = 1;
        dt_scratch_free(scratch);
    }
    if (cache_readable) wc3_wr32g(0x6FCD52F0u, pre_cache);
#ifdef WC3_DT_TEST_HOOKS
    if (slot_queried) {
        wc3_dt_test_cargo_slot_calls++;
        wc3_dt_test_cargo_slot_target = source;
        wc3_dt_test_cargo_slot_ret = slot_ret;
        wc3_dt_test_cargo_slot_out = slot_out;
        wc3_dt_test_capacity_calls++;
        wc3_dt_test_capacity_order = query_order;
        wc3_dt_test_capacity_source = source;
        wc3_dt_test_capacity_this = ability;
        wc3_dt_test_capacity_ret = slot_ret;
        wc3_dt_test_capacity_out = slot_out;
    }
#endif

    /* This is the actual L_6F4968E0 return.  Keep the real return instead of
     * the validator's 0x52/0xDD mapping; that preserves the checked 0xDD/-1
     * roomy shape and the full 0x36 or 0xBC shapes without inventing a
     * second policy input. */
    const uint32_t raw_result = slot_queried ? slot_ret : 0xDDu;
    uint32_t result = raw_result;

    Wc3DtCargoFacts facts;
    memset(&facts, 0, sizeof facts);
    facts.queried = slot_queried;
    facts.raw = raw_result;
    facts.slot_ret = slot_ret;
    facts.slot_out = slot_out;
    facts.source_gate_known = source_gate_known;
    facts.source_gate_answer = source_gate_answer;
    result = wc3_dt_cargo_answer_from_facts(&facts);
    if (facts_out) *facts_out = facts;

    dt_log("capacity answer ability=%08X validator=%08X "
           "order=%08X smart=%08X source=%08X target=%08X answer=%08X "
           "raw=%08X slot_ret=%08X slot_out=%08X slot_queried=%d "
           "cache52F0=%08X cache_forced=%d ability_list=%08X/%08X "
           "ability_mask=%08X target_list=%08X/%08X source_flags=%08X/%08X "
           "source_mask=%08X source_gate=%d/%08X",
           ability, validator, query_order, order, source, target, result,
           raw_result, slot_ret, slot_out, slot_queried,
           pre_cache, cache_readable ? 1 : 0,
           pre_ability_lo, pre_ability_hi, pre_ability_mask,
           pre_target_lo, pre_target_hi, pre_source_15c, pre_source_158,
           pre_source_mask, source_gate_known, source_gate_answer);

    (void)dt_call_thiscall(c, ability, DT_FN_SMART_UNLOCK, 0, NULL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, old_flag);
    *result_out = result;
    return 1;
}

/*
 * Walk the target's ability list once for both named execution adapters.
 *
 * Cargo: the generic +0x250/+0x260 validators answer 0xDD for a
 * target-initiated transport (an Orc Burrow) whether or not it has room; the
 * Cargo answer lives on ability vtable +0x2FC.  The adapter accepts only the
 * real CAbilityCargoHold validator 0x6F5823F0 and asks the validation-only
 * capacity helper.  CAbilityAttack's 0x6F4965D0 is not Cargo evidence.
 * Cargo Hold, Bunker and EntangleCargo answer 0 from +0x308 (unit cargo);
 * MeatCargo and DevourCargo share the validator but answer 1 (corpse/enemy
 * cargo), so the native +0x308 answer gates the capacity query.
 *
 * Replenish: the Moon Well exposes the named wrapper 0x6F6261F0 on its
 * Replenish ability's +0x2FC slot.  The generic +0x260 query already ran that
 * wrapper, so its answer is the target's unit answer.  This walk only proves
 * that the target actually has the named adapter; it does not issue a second
 * query and cannot change the unit answer.
 *
 * The ability list also contains unrelated +0x2FC slots; calling those
 * aborts.  Adapter selection is not made by rawcode, class, vtable id or
 * building-vs-other: the allowlists are callee safety checks, and only the
 * native answer codes decide.  The gold-mine family is classified separately
 * by the game's own CAbilityGoldMineBase query, only after the narrow source
 * gate; this walk no longer records it.
 *
 * The core 0x6F3FE3F0 validator is the generic target-unit body, not a
 * Replenish identity (Purge exposes it too).  When the unit answer is raw 0
 * and no named wrapper was found, the walk may ask the ability's +0x308
 * order getter and accept only the native replenish/recharge order ids.
 * That probe is deliberately limited to the ambiguous raw-zero case; the
 * ordinary 0x52/0xDD paths do not pay for it.
 *
 * The status is part of the contract:
 *   NOT_APPLICABLE - no named validator on this target;
 *   OK             - validator found and its answer is available;
 *   FAILED         - validator found, but the query could not run.
 */
static int dt_native_target_specific_answers(
    CPU *c, uint32_t target_unit, uint32_t source_unit, uint32_t order,
    int probe_replenish_order, Wc3DtNativeTargetSnapshot *out)
{
    if (!c || !target_unit || !source_unit || !out) return 0;
    if (!dt_guest_readable(target_unit + 0x1DCu, 8u)) return 0;

    /* Same empty-list guard as the native target oracle: the two list words
     * AND to -1 when there is nothing to walk. */
    if ((wc3_rd32g(target_unit + 0x1DCu) &
         wc3_rd32g(target_unit + 0x1E0u)) == 0xFFFFFFFFu)
        return 0;

    int found = 0;
    uint32_t ability = dt_call_thiscall(c, target_unit + 0x1DCu,
                                        DT_FN_ABILITY_ITER, 0, NULL);
    for (int guard = 0; ability && guard < 64; guard++) {
        if (!dt_guest_readable(ability, 0x60u)) break;
        const uint32_t vt = wc3_rd32g(ability);
        if (dt_guest_readable(vt, 0x300u)) {
            const uint32_t target_type_fn = wc3_rd32g(vt + 0xA0u);
            const uint32_t validator = wc3_rd32g(vt + 0x2FCu);
            const int cargo_known = dt_cargo_validator_known(validator);
            const int replenish_known = dt_replenish_validator_known(validator);
            const int replenish_core =
                validator == DT_FN_CAPACITY_REPLENISH;
            uint32_t target_type = UINT32_MAX;
            if (target_type_fn && wc3_guest_ok_fast(target_type_fn, 4u))
                target_type = dt_call_thiscall(c, ability, target_type_fn,
                                               0, NULL);
            if (target_type == 0u && validator) {
                dt_log("cargo ability=%08X vt=%08X validator=%08X "
                       "known=%d replenish=%d replenish_core=%d "
                       "order_probe=%d smart=%08X source=%08X",
                       ability, vt, validator, cargo_known, replenish_known,
                       replenish_core, probe_replenish_order, order,
                       source_unit);
                if (!cargo_known && validator == DT_FN_CAPACITY_ATTACK &&
                    out->cargo_class == WC3_DT_CARGO_CLASS_UNKNOWN) {
                    /* Trace the negative class; the policy never sees a
                     * Cargo answer because cargo_status stays NOT_APPLICABLE. */
                    out->cargo_class = WC3_DT_CARGO_CLASS_OTHER;
                }
                if (cargo_known &&
                    out->cargo_status == WC3_DT_ADAPTER_NOT_APPLICABLE) {
                    if (!wc3_guest_ok_fast(validator, 4u)) {
                        out->cargo_status = WC3_DT_ADAPTER_FAILED;
                        return 1;
                    }
                    if (!dt_cargo_is_unit_cargo(c, ability, vt)) {
                        /* Same validator, but this is corpse/enemy cargo.
                         * It cannot load the selected living unit. */
                        dt_log("cargo kind ability=%08X validator=%08X "
                               "unit_cargo=0 source=%08X",
                               ability, validator, source_unit);
                    } else {
                        uint32_t answer = UINT32_MAX;
                        Wc3DtCargoFacts facts;
                        if (!dt_capacity_query_run(c, ability, validator,
                                                   order, source_unit,
                                                   target_unit, &answer,
                                                   &facts)) {
                            out->cargo_status = WC3_DT_ADAPTER_FAILED;
                            return 1;
                        }
                        out->cargo_answer = answer;
                        out->cargo_facts = facts;
                        if (facts.queried) out->cargo_facts_present = 1;
                        out->cargo_status = WC3_DT_ADAPTER_OK;
                        out->cargo_class = WC3_DT_CARGO_CLASS_HOLD;
                        found = 1;
                    }
                } else if (replenish_known &&
                           out->replenish_status ==
                               WC3_DT_ADAPTER_NOT_APPLICABLE) {
                    /* The target's +0x260 query already ran this ability's
                     * +0x2FC wrapper.  Use that answer; do not call the
                     * wrapper again.  A failed unit query stays UNKNOWN. */
                    out->replenish_answer = out->unit_answer;
                    out->replenish_status =
                        out->unit_status == WC3_DT_ADAPTER_OK
                            ? WC3_DT_ADAPTER_OK
                            : WC3_DT_ADAPTER_FAILED;
                    dt_log("replenish adapter ability=%08X validator=%08X "
                           "unit_answer=%08X status=%d",
                           ability, validator, out->unit_answer,
                           (int)out->replenish_status);
                    found = 1;
                } else if (replenish_core && probe_replenish_order &&
                           out->replenish_status ==
                               WC3_DT_ADAPTER_NOT_APPLICABLE) {
                    /* The core validator is shared with Purge and the rest
                     * of the generic target-unit family.  Ask the ability's
                     * own target order before treating the raw-zero unit
                     * answer as a replenish execution.  The order getter is
                     * a pure id accessor; the validator/order issuer is not
                     * called again. */
                    uint32_t target_order = 0;
                    if (dt_guest_readable(vt, 0x30Cu)) {
                        const uint32_t order_fn = wc3_rd32g(vt + 0x308u);
                        if (order_fn &&
                            wc3_guest_ok_fast(order_fn, 4u))
                            target_order = dt_call_thiscall(
                                c, ability, order_fn, 0, NULL);
                    }
                    if (dt_replenish_target_order_known(target_order)) {
                        out->replenish_answer = out->unit_answer;
                        out->replenish_status =
                            out->unit_status == WC3_DT_ADAPTER_OK
                                ? WC3_DT_ADAPTER_OK
                                : WC3_DT_ADAPTER_FAILED;
                        dt_log("replenish order adapter ability=%08X "
                               "validator=%08X target_order=%08X "
                               "unit_answer=%08X status=%d",
                               ability, validator, target_order,
                               out->unit_answer,
                               (int)out->replenish_status);
                        found = 1;
                    } else {
                        dt_log("replenish order probe ability=%08X "
                               "validator=%08X target_order=%08X "
                               "accepted=0",
                               ability, validator, target_order);
                    }
                }
            }
        }
        ability = dt_call_thiscall(c, ability + 0x24u,
                                   DT_FN_ABILITY_ITER, 0, NULL);
    }
    return found;
}

/*
 * Fill one raw target snapshot.  Unit, descriptor, Cargo and Replenish answers
 * are kept in separate fields.  The function never merges an accepted
 * descriptor into the unit answer: descriptor is capability evidence, Cargo
 * and Replenish are named specific execution adapters, and only their
 * execution answers can lift LOW.  A generic unit 0 is never execution
 * proof; it only triggers the narrow core-Replenish order probe when the
 * named wrapper is absent.
 */
static int dt_native_target_snapshot(
    CPU *c, uint32_t target_unit, uint32_t source_unit, uint32_t player_id,
    uint32_t order, uint32_t selection_result,
    Wc3DtNativeTargetSnapshot *out)
{
    if (out) {
        memset(out, 0, sizeof *out);
        out->unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->descriptor_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->cargo_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->replenish_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->unit_answer = UINT32_MAX;
        out->descriptor_answer = UINT32_MAX;
        out->cargo_answer = UINT32_MAX;
        out->replenish_answer = UINT32_MAX;
    }
    if (!c || !target_unit || !source_unit || !out) return 0;
    if (!dt_guest_readable(source_unit, 0x60u)) return 0;
    out->attempted = 1;

    /* Descriptor (+0x250): always capability evidence. */
    uint32_t source_desc = dt_scratch_alloc();
    if (!source_desc) {
        out->descriptor_status = WC3_DT_ADAPTER_FAILED;
    } else {
        (void)dt_call_thiscall(c, source_desc, DT_FN_SMART_DESC_BUILD_UNIT, 1,
                               &source_unit);
        const uint32_t desc_args[4] = { order, player_id, 0u, source_desc };
        uint32_t desc_answer = UINT32_MAX;
        uint32_t desc_flag = 0;
        const int desc_ok = dt_smart_query_run_object(
            c, target_unit, DT_FN_SMART_TARGET_DESC, desc_args, &desc_answer,
            &desc_flag);
        out->descriptor_status =
            desc_ok ? WC3_DT_ADAPTER_OK : WC3_DT_ADAPTER_FAILED;
        out->descriptor_answer = desc_answer;
        dt_log("target-descriptor query=%08X target=%08X source=%08X "
               "source_desc=%08X order=%08X player=%u selection_result=%08X "
               "answer=%08X flag=%u ok=%d",
               DT_FN_SMART_TARGET_DESC, target_unit, source_unit, source_desc,
               order, player_id, selection_result, desc_answer, desc_flag,
               desc_ok);
        dt_scratch_free(source_desc);
    }

    /* Unit-target (+0x260): generic execution evidence. */
    const uint32_t args[4] = { order, player_id, 0u, source_unit };
    uint32_t unit_answer = UINT32_MAX;
    uint32_t unit_flag = 0;
    const int unit_ok = dt_smart_query_run_object(
        c, target_unit, DT_FN_SMART_TARGET_UNIT, args, &unit_answer,
        &unit_flag);
    out->unit_status = unit_ok ? WC3_DT_ADAPTER_OK : WC3_DT_ADAPTER_FAILED;
    out->unit_answer = unit_answer;
    out->unit_flag = unit_flag;

    /* Cargo and Replenish (+0x2FC): specific execution evidence.
     * Applicability is the presence of the named validator, not a pair of
     * generic answers and not capacity_ok.  The optional core-Replenish
     * order probe runs only for the ambiguous raw-zero unit answer; the
     * wrapper path never needs it. */
    const int probe_replenish_order =
        out->unit_status == WC3_DT_ADAPTER_OK && out->unit_answer == 0u;
    (void)dt_native_target_specific_answers(
        c, target_unit, source_unit, order, probe_replenish_order, out);

    const Wc3DtCargoCapacityState cargo_capacity =
        wc3_dt_cargo_capacity_state(&out->cargo_facts);
    dt_log("target-native target=%08X source=%08X order=%08X player=%u "
           "selection_result=%08X unit_status=%d unit_answer=%08X "
           "unit_flag=%u descriptor_status=%d descriptor_answer=%08X "
           "cargo_status=%d cargo_answer=%08X cargo_raw=%08X "
           "cargo_slot_ret=%08X cargo_slot_out=%08X cargo_slot_queried=%d "
           "cargo_source_gate=%d/%08X cargo_capacity=%s "
           "replenish_probe=%d replenish_status=%d replenish_answer=%08X",
           target_unit, source_unit, order, player_id, selection_result,
           (int)out->unit_status, out->unit_answer, out->unit_flag,
           (int)out->descriptor_status, out->descriptor_answer,
           (int)out->cargo_status, out->cargo_answer,
           out->cargo_facts.raw, out->cargo_facts.slot_ret,
           out->cargo_facts.slot_out, out->cargo_facts.queried,
           out->cargo_facts.source_gate_known,
           out->cargo_facts.source_gate_answer,
           dt_cargo_capacity_name(cargo_capacity),
           probe_replenish_order, (int)out->replenish_status,
           out->replenish_answer);
    return 1;
}

/* Resolve one unit target into the single gesture decision.  The selection
 * side is authoritative for LOW/HIGH/FALLBACK; the target snapshot is asked
 * only for LOW.  The normal target verdict is owner-invariant and is not
 * selected by rawcode, class, vtable, ability list or owner.  The decision
 * records native ability-class facts for two narrow intents below:
 * RALLY_TO_GOLD_MINE (Town Hall + gold mine) and NEUTRAL_EMPTY_PANEL
 * (movable controlled selection + neutral invulnerable target without the
 * selling family).  Both intents change only the tap/long-tap layout, never
 * priority or target verdicts.  The snapshot owns the selection and
 * primary, so this function never re-reads the live selection. */
static Wc3DtDecision dt_smart_decide(
    CPU *c, const DtSelectionSnapshot *selection, uint32_t target_unit)
{
    const uint32_t selection_id = selection ? selection->selection : 0;
    if (!selection || !selection->nonempty || !selection->controlled ||
        !selection_id || !target_unit) {
        return wc3_dt_gesture_decision(
            0, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
            WC3_DT_FIELD_TARGET_UNIT);
    }

    DtSmartProbe probe;
    if (!dt_smart_probe_begin(c, target_unit, &probe)) {
        return wc3_dt_gesture_decision(
            1, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
            WC3_DT_FIELD_TARGET_UNIT);
    }

    DtSmartAnswer answer;
    const int ok = dt_native_smart_is_low(c, selection_id, &probe, &answer);

    Wc3DtNativeSelectionSnapshot selection_snapshot;
    memset(&selection_snapshot, 0, sizeof selection_snapshot);
    selection_snapshot.query_ok = ok;
    selection_snapshot.result = answer.result;
    selection_snapshot.flag = answer.flag;
    selection_snapshot.concrete_queried = answer.concrete_queried;
    selection_snapshot.concrete_ok = answer.concrete_ok;
    selection_snapshot.move = answer.move;
    selection_snapshot.rally = answer.rally;
    selection_snapshot.patrol = answer.patrol;

    /* The selection answer is final.  Target ownership, target health and
     * target class are not inputs to the HIGH/LOW verdict: a full-health
     * neutral gold mine and a damaged building can both resolve to the
     * native ability path 0/0.  The target snapshot is asked only for LOW. */
    const Wc3DtSelectionVerdict selection_verdict =
        wc3_dt_selection_verdict(&selection_snapshot);

    const int ambiguous_high =
        ok && wc3_dt_native_smart_is_ambiguous_high(answer.result,
                                                    answer.flag);

    Wc3DtNativeTargetSnapshot target;
    memset(&target, 0, sizeof target);
    target.unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    target.descriptor_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    target.cargo_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    target.unit_answer = UINT32_MAX;
    target.descriptor_answer = UINT32_MAX;
    target.cargo_answer = UINT32_MAX;

    /* The target query is asked only for LOW.  HIGH and FALLBACK are final
     * selection verdicts; a target rejection cannot demote an ability path
     * or a failed selection query. */
    if (selection_verdict == WC3_DT_SELECTION_LOW) {
        (void)dt_native_target_snapshot(
            c, target_unit, selection->primary, probe.player_id, probe.order,
            answer.result, &target);
    }
    const Wc3DtTargetVerdict target_verdict =
        target.attempted
            ? wc3_dt_target_verdict(answer.result, &target)
            : WC3_DT_TARGET_UNKNOWN;

    /* Native-fact exception: one controlled Town Hall plus a target in the
     * native CAbilityGoldMineBase family.  The source gate is checked first,
     * so ordinary selections and accepted target orders never pay either
     * object read.  Only the narrow rally shape reads the source TOWNHALL
     * bit, and only a Town Hall asks the game's ability classifier for the
     * gold-mine base class.  That query covers all five native mine variants
     * through the class registry; there is no per-vtable allowlist.  The
     * native rally answer must be the only accepted low order; move and
     * patrol are refused. */
    const int intent_target_fits =
        target_verdict == WC3_DT_TARGET_REFUSE ||
        target_verdict == WC3_DT_TARGET_UNKNOWN;
    const int rally_source_ok =
        intent_target_fits &&
        wc3_dt_rally_to_gold_mine_source_ok(
            selection->controlled, selection->count, selection_verdict,
            answer.concrete_queried, answer.concrete_ok, answer.move,
            answer.rally, answer.patrol);
    int source_townhall = 0;
    int target_gold_mine = 0;
    if (rally_source_ok) {
        source_townhall = dt_unit_is_townhall(selection->primary);
        if (source_townhall) {
            target_gold_mine = dt_unit_has_gold_mine(c, target_unit);
            dt_log("smart mine-class target=%08X base=%08X answer=%d",
                   target_unit, DT_CLASS_ABILITY_GOLD_MINE_BASE,
                   target_gold_mine);
        }
    }
    Wc3DtGestureIntent intent = wc3_dt_rally_to_gold_mine_intent(
        rally_source_ok, source_townhall, target_gold_mine);

    /* Native-fact exception: a controlled movable LOW selection taps a
     * neutral owner-slot 12..15 target that is invulnerable and has no
     * ability in the native selling family.  Such a target would otherwise
     * resolve to a plain hero/unit selection with no useful command panel.
     * The rule leaves selection/target verdicts and priority LOW unchanged
     * and only swaps tap/long-tap.  Probes run in the cheapest order: owner
     * slot, source Amov, target Avul, the selling-family walk, and finally
     * the gold-mine class only for a would-be intent.  A gold-mine target is
     * excluded so a non-worker tap selects the mine; workers already resolve
     * the mine to HIGH and keep tap-order/long-select.  Any failed/unreadable
     * query keeps the normal select/order layout. */
    int target_owner = 0;
    int target_owner_known = 0;
    int source_movable = 0;
    int target_invulnerable = 0;
    int target_can_sell = 0;
    if (intent == WC3_DT_INTENT_NONE &&
        intent_target_fits &&
        selection->controlled &&
        selection_verdict == WC3_DT_SELECTION_LOW) {
        uint32_t owner = 0u;
        if (dt_unit_owner_slot(target_unit, &owner)) {
            target_owner = (int)owner;
            target_owner_known = 1;
            if (wc3_dt_neutral_owner_slot(owner)) {
                int present = 0;
                int sell_known = 0;
                if (dt_unit_ability_class_query(
                        c, selection->primary, DT_CLASS_ABILITY_MOVE,
                        0u, &present)) {
                    source_movable = present;
                    if (source_movable &&
                        dt_unit_ability_class_query(
                            c, target_unit,
                            DT_CLASS_ABILITY_INVULNERABLE, 0u, &present)) {
                        target_invulnerable = present;
                        if (target_invulnerable &&
                            dt_unit_ability_class_query(
                                c, target_unit,
                                DT_CLASS_ABILITY_SELL_BASE, 1u,
                                &present)) {
                            target_can_sell = present;
                            sell_known = 1;
                        }
                    }
                }
                if (sell_known) {
                    intent = wc3_dt_neutral_empty_panel_intent(
                        wc3_dt_neutral_empty_panel_source_ok(
                            selection->controlled, selection_verdict,
                            source_movable),
                        owner, target_invulnerable, target_can_sell, 0);
                    if (intent == WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL) {
                        /* Gold mine is a selectable interaction target for a
                         * non-worker; asking the game's gold-mine class only
                         * for the otherwise-applicable intent keeps every
                         * other neutral target free of this walk.  An
                         * unreadable/unknown class answer keeps the ordinary
                         * LOW layout, because the target might be a mine. */
                        int present = 0;
                        if (dt_unit_ability_class_query(
                                c, target_unit,
                                DT_CLASS_ABILITY_GOLD_MINE_BASE, 1u,
                                &present)) {
                            target_gold_mine = present;
                            if (target_gold_mine) {
                                intent = wc3_dt_neutral_empty_panel_intent(
                                    wc3_dt_neutral_empty_panel_source_ok(
                                        selection->controlled,
                                        selection_verdict, source_movable),
                                    owner, target_invulnerable,
                                    target_can_sell, 1);
                                dt_log("smart neutral-panel mine target=%08X "
                                       "base=%08X answer=%d",
                                       target_unit,
                                       DT_CLASS_ABILITY_GOLD_MINE_BASE,
                                       target_gold_mine);
                            }
                        } else {
                            intent = WC3_DT_INTENT_NONE;
                        }
                    }
                }
                dt_log("smart neutral-panel target=%08X owner=%u "
                       "source=%08X movable=%d invulnerable=%d selling=%d "
                       "sell_known=%d gold_mine=%d intent=%s",
                       target_unit, owner, selection->primary,
                       source_movable, target_invulnerable, target_can_sell,
                       sell_known, target_gold_mine,
                       dt_intent_name(intent));
            }
        }
    }
    target.gold_mine = target_gold_mine;
    target.neutral_owner_known = target_owner_known;
    target.owner = (uint32_t)target_owner;
    target.source_movable = source_movable;
    target.invulnerable = target_invulnerable;
    target.selling_capable = target_can_sell;
    const Wc3DtDecision decision = wc3_dt_gesture_decision_intent(
        1, selection_verdict, target_verdict, WC3_DT_FIELD_TARGET_UNIT,
        intent);
    const Wc3DtCargoCapacityState cargo_capacity =
        wc3_dt_cargo_capacity_state(&target.cargo_facts);

    if (target_gold_mine && source_townhall) {
        dt_log("smart rally-mine source=%08X townhall=%d target=%08X "
               "gold_mine=%d count=%u concrete=%d/%d move=%08X rally=%08X "
               "patrol=%08X intent=%s",
               selection->primary, source_townhall, target_unit,
               target_gold_mine, selection->count, answer.concrete_queried,
               answer.concrete_ok, answer.move, answer.rally, answer.patrol,
               dt_intent_name(intent));
    }
    dt_log("smart decision selection=%08X primary=%08X target=%08X "
           "query_ok=%d result=%08X flag=%u concrete_ok=%d low=%d "
           "ambiguous=%d selection_verdict=%d target_attempted=%d "
           "unit_status=%d unit_answer=%08X descriptor_status=%d "
           "descriptor_answer=%08X cargo_status=%d cargo_answer=%08X "
           "cargo_raw=%08X cargo_slot_ret=%08X cargo_slot_out=%08X "
           "cargo_slot_queried=%d cargo_source_gate=%d/%08X "
           "cargo_capacity=%s target_verdict=%d priority=%s reason=%s "
           "intent=%s tap=%d long=%d",
           selection_id, selection->primary, target_unit, ok, answer.result,
           answer.flag, answer.concrete_ok, answer.low, ambiguous_high,
           (int)selection_verdict, target.attempted,
           (int)target.unit_status, target.unit_answer,
           (int)target.descriptor_status, target.descriptor_answer,
           (int)target.cargo_status, target.cargo_answer,
           target.cargo_facts.raw, target.cargo_facts.slot_ret,
           target.cargo_facts.slot_out, target.cargo_facts.queried,
           target.cargo_facts.source_gate_known,
           target.cargo_facts.source_gate_answer,
           dt_cargo_capacity_name(cargo_capacity),
           (int)target_verdict, dt_priority_name(decision.priority),
           dt_reason_name(decision.reason), dt_intent_name(intent),
           (int)decision.tap_action, (int)decision.long_action);
    dt_smart_probe_end(&probe);
    return decision;
}

/* One left-pick target resolution for tap and both long-tap paths.  The
 * resolver owns the pick scratch and returns a reference-counted CItem in
 * `item` when the object passes the item validator, otherwise a
 * reference-counted CUnit in `unit`; the caller releases the retained
 * reference after the action.  Terrain, non-item objects and no-hit are
 * distinct only for the pure gesture policy. */
DtPickAtStatus dt_resolve_target_at(
    CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
    uint32_t width, uint32_t height, const char *label,
    DtTargetResolution *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!c || !ctx || !ev || !out) return DT_PICK_AT_NO_POINT;
    const char *tag = label ? label : "target";

    DtPickAt at;
    const DtPickAtStatus status =
        dt_pick_at_prepare(c, ev, width, height, &at);
    if (status != DT_PICK_AT_OK) {
        dt_log("%s %s", tag,
               status == DT_PICK_AT_NO_SCRATCH ? "no-scratch" : "no-point");
        return status;
    }
    dt_log("%s point=%08X,%08X", tag, wc3_rd32g(at.point),
           wc3_rd32g(at.point + 4u));

    /* Always left pick.  Only a left-button pick returns a CUnit; a right
     * pick returns a CGhostImage and cannot feed the selection/order policy. */
    const int r = dt_pick_at_execute(c, ctx, &at, 1u);
    out->object = at.object;
    out->wx = at.wx;
    out->wy = at.wy;
    out->wz = at.wz;
    out->pick_result = r;
    dt_log("%s pickctx +00=%08X +04=%08X +08=%08X +0C=%08X +10=%08X "
           "+14=%08X +18=%08X +1C=%08X +20=%08X +24=%08X +28=%08X "
           "+2C=%08X",
           tag, wc3_rd32g(at.pick), wc3_rd32g(at.pick + 4u),
           wc3_rd32g(at.pick + 8u), wc3_rd32g(at.pick + 0x0Cu),
           wc3_rd32g(at.pick + 0x10u), wc3_rd32g(at.pick + 0x14u),
           wc3_rd32g(at.pick + 0x18u), wc3_rd32g(at.pick + 0x1Cu),
           wc3_rd32g(at.pick + 0x20u), wc3_rd32g(at.pick + 0x24u),
           wc3_rd32g(at.pick + 0x28u), wc3_rd32g(at.pick + 0x2Cu));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Do not probe pick+0x08: it is opaque to the handler and must never be
     * dereferenced through its vtable.  The 20:31 crash was a candidate
     * probe calling 0x6F1A2640 on an arbitrary pointer. */
    dt_probe_object(c, tag, out->object, at.scratch + DT_PROBE_OFFSET);
#endif
    dt_log("%s pick r=%d object=%08X world=%08X,%08X,%08X", tag, r,
           out->object, out->wx, out->wy, out->wz);

    if (r == WC3_DT_PICK_OBJECT) {
        const uint32_t unit = dt_validate_unit(c, out->object, at.unit_out);
        if (unit) {
            out->kind = DT_TARGET_UNIT;
            out->unit = unit;
            out->type = dt_unit_type_id(unit);
        } else {
            /* A decoration/tree/destructible is not a selectable CUnit.  Only
             * a validated CItem keeps a reference; every other non-unit
             * remains a point-only target. */
            out->kind = DT_TARGET_NON_UNIT;
            out->item = dt_validate_item(c, out->object,
                                         at.scratch + DT_ITEM_OFFSET);
        }
    } else if (r == WC3_DT_PICK_TERRAIN) {
        out->kind = DT_TARGET_TERRAIN;
    }

    dt_log("%s target kind=%s object=%08X unit=%08X item=%08X type=%08X r=%d",
           tag, dt_target_kind_name(out->kind), out->object, out->unit,
           out->item, out->type, r);
    dt_pick_at_free(&at);
    return DT_PICK_AT_OK;
}

/* One mapping from the resolver's target kind to the pure field-target enum.
 * The tap and long-tap executors must not grow their own copy of this switch. */
static Wc3DtFieldTarget dt_field_target_from_kind(DtTargetKind kind)
{
    switch (kind) {
    case DT_TARGET_UNIT:
        return WC3_DT_FIELD_TARGET_UNIT;
    case DT_TARGET_TERRAIN:
        return WC3_DT_FIELD_TARGET_TERRAIN;
    case DT_TARGET_NON_UNIT:
        return WC3_DT_FIELD_TARGET_OBJECT_INVALID;
    case DT_TARGET_NONE:
    default:
        return WC3_DT_FIELD_TARGET_NONE;
    }
}

/* The long-tap cache stores the resolver target in a release-safe form.  Keep
 * this mapping next to the resolver contract instead of repeating the switch
 * in the cache construction. */
static Wc3DtCachedTargetKind dt_cached_target_from_kind(DtTargetKind kind)
{
    switch (kind) {
    case DT_TARGET_UNIT:
        return WC3_DT_CACHED_UNIT;
    case DT_TARGET_TERRAIN:
        return WC3_DT_CACHED_TERRAIN;
    case DT_TARGET_NON_UNIT:
        return WC3_DT_CACHED_NONUNIT_POINT;
    case DT_TARGET_NONE:
    default:
        return WC3_DT_CACHED_NO_HIT;
    }
}

/* The resolver target is the only target source for both gestures.  The
 * plan/context owns the CUnit/CItem reference supplied here; the cached target
 * never takes a second reference. */
static void dt_cached_target_from_resolution(
    Wc3DtCachedTarget *out, const DtTargetResolution *target)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!target) {
        out->kind = WC3_DT_CACHED_NO_HIT;
        return;
    }
    out->kind = dt_cached_target_from_kind(target->kind);
    out->wx = target->wx;
    out->wy = target->wy;
    out->wz = target->wz;
    if (target->kind == DT_TARGET_UNIT) out->unit = target->unit;
    if (target->kind == DT_TARGET_NON_UNIT) out->item = target->item;
}

/* Build the one executable plan.  The caller keeps ownership of a UNIT or
 * ITEM reference and releases it after dt_execute_plan(). */
void dt_action_plan_from_resolution(
    Wc3DtActionPlan *plan, Wc3DtGestureAction action,
    const DtTargetResolution *target, float x, float y)
{
    if (!plan) return;
    memset(plan, 0, sizeof *plan);
    plan->action = action;
    plan->x = x;
    plan->y = y;
    dt_cached_target_from_resolution(&plan->target, target);
}

/* The resolver is the only place that validates a target.  This decision is
 * the only place that starts a selection-side smart query for a unit target;
 * terrain, non-unit objects and no-hit do not ask Axis B. */
Wc3DtDecision dt_decide_target(
    CPU *c, const DtSelectionSnapshot *selection,
    const DtTargetResolution *target)
{
    const Wc3DtFieldTarget kind =
        target ? dt_field_target_from_kind(target->kind)
               : WC3_DT_FIELD_TARGET_NONE;
    const int controlled =
        selection && selection->nonempty && selection->controlled;
    if (!target || target->kind != DT_TARGET_UNIT || !controlled) {
        return wc3_dt_gesture_decision(
            controlled, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
            kind);
    }
    return dt_smart_decide(c, selection, target->unit);
}

/*
 * Resolve the live in-game UI for HUD hit tests without a guest call.  A
 * modal menu clears [ui+0x1AC]; in that state the grid, inventory and hero
 * bar are not valid recipients even if their frames are still visible
 * underneath.  Hit-testing a cell only needs this half of the context, so it
 * must not wait on player/selection resolution.
 */
static int dt_live_ui_fields_live(uint32_t ui)
{
    if (!wc3_rd32g(ui + DT_UI_WORLD_FRAME)) return 0;
    if (!wc3_rd32g(ui + DT_UI_CLICK_GATE)) return 0;
    if (!wc3_rd32g(ui + DT_UI_SELECT_MODE)) return 0;
    return 1;
}

int dt_live_ui_ready(uint32_t *ui_out)
{
    if (!ui_out) return 0;
    *ui_out = 0;

    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_INFO_BAR + 4u)) return 0;
    if (!dt_live_ui_fields_live(ui)) return 0;

    *ui_out = ui;
    return 1;
}

/* Same live-UI predicate plus one additional UI field at field_offset.  The
 * wide range check replaces the separate field query when the whole span is
 * committed; the partial-object path keeps the original two-step guards. */
int dt_live_ui_ready_field(uint32_t *ui_out, uint32_t field_offset)
{
    if (!ui_out) return 0;
    *ui_out = 0;

    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui) return 0;

    const uint32_t live_end = DT_UI_INFO_BAR + 4u;
    const uint32_t field_end = field_offset + 4u;
    const uint32_t wide_end = field_end > live_end ? field_end : live_end;
    if (dt_guest_readable(ui, wide_end)) {
        if (!dt_live_ui_fields_live(ui)) return 0;
        *ui_out = ui;
        return 1;
    }

    uint32_t ready_ui = 0;
    if (!dt_live_ui_ready(&ready_ui)) return 0;
    if (!dt_guest_readable(ready_ui + field_offset, 4u)) return 0;
    *ui_out = ready_ui;
    return 1;
}

/* A caller that already proved [ui, end) committed can skip this nested
 * target-mode range check; otherwise keep the original guard. */
uint32_t dt_grid_target_mode_window(uint32_t ui, int ui_window_ok)
{
    if (!ui || (!ui_window_ok &&
                !dt_guest_readable(ui, DT_UI_TARGET_MODE + 4u))) return 0;
    const uint32_t target = wc3_rd32g(ui + DT_UI_TARGET_MODE);
    if (!target) return 0;
    return wc3_rd32g(ui + DT_UI_ACTIVE_MODE) == target ? target : 0;
}

uint32_t dt_grid_target_mode(uint32_t ui)
{
    return dt_grid_target_mode_window(ui, 0);
}

int dt_grid_targeting(uint32_t ui)
{
    return dt_grid_target_mode(ui) != 0;
}

/* Apply a unit target to the live target mode.
 *
 * The native 0x50065 target handler (0x6F3BF055) reaches 0x6F3C39B0 with
 * (holder, [event+0x10], 0) after deriving the holder from the event frame.
 * Two independent reasons made the old synthetic-event path ineffective:
 *   - it put the CUnit at event+0xC, so the handler dereferenced
 *     [[unit+0x6C]+0x124]; a grid icon can have [unit+0x6C] == 8 and fault;
 *   - it left event+0x10 zero, which is the no-op mode of 0x6F3C39B0.
 * The grid button, portrait and inventory-derived holders are already live,
 * so pass the holder straight to the application function with mode 1.  The
 * 0x6F0549F0 check preserves the native holder validation that the old guard
 * provided. */
void dt_grid_target(CPU *c, uint32_t target_mode, uint32_t holder,
                    uint32_t unit)
{
    if (!c || !target_mode || !holder) return;
    if (!dt_guest_readable(holder, 0x60u)) return;
    if (!dt_call_thiscall(c, holder, DT_FN_HOLDER_ALIVE, 0, NULL)) {
        dt_trace("grid-target-skip", unit, holder);
        return;
    }

    const uint32_t args[3] = { holder, DT_TARGET_MODE_UNIT, 0u };
    (void)dt_call_thiscall(c, target_mode, DT_FN_APPLY_TARGET, 3, args);
    dt_trace("grid-target", unit, target_mode);
}

/* Returns the native 0x6F394680 result: 1 when an order was issued, 0 when
 * the native path rejected the selection or the point. */
static uint32_t dt_order_ground(CPU *c, const DtContext *ctx,
                                uint32_t wx_bits, uint32_t wy_bits)
{
    const uint32_t args[2] = { wx_bits, wy_bits };
    return dt_call_thiscall(c, ctx->mode, DT_FN_GROUND_ORDER, 2, args);
}

/*
 * The release already proved that the selection identity is unchanged.  The
 * point-order wrapper has no validation of its own, so re-check the live
 * primary immediately before issuing attack: a selection can become empty or
 * uncontrollable between the deadline and the release.  The owner rule is
 * the same playable-slot rule used by the gesture snapshot; target ownership
 * is not involved.
 */
static int dt_attack_selection_allowed(CPU *c, const DtContext *ctx,
                                       uint32_t *primary_out)
{
    if (!c || !ctx || !ctx->manager) return 0;
    const uint32_t selection = dt_selection(c, ctx);
    if (!selection || !dt_selection_nonempty(c, selection)) return 0;
    const uint32_t primary = dt_call_thiscall(
        c, selection, DT_FN_SELECTION_PRIMARY_UNIT, 0, NULL);
    DtUnitAuthority authority;
    if (!dt_unit_authority(c, primary, &authority)) return 0;
    if (!authority.can_order) return 0;
    if (primary_out) *primary_out = primary;
    return 1;
}

/*
 * Rebuild the native point-order flag word for the live selection.
 *
 * The call order mirrors L_6F39469B exactly: selection count, primary,
 * 0x6F0731A0(0), then the group predicates and 0x6F3B03C0(mode).  Flags are
 * behaviour modifiers, not a validity gate: a zero word still issues the
 * order, but a group point order without bit 3/bit 4 no longer behaves as one
 * group order.  The direct attack path must therefore carry the same word the
 * native ground path would compute for the same selection.
 */
static uint32_t dt_point_order_flags(CPU *c, const DtContext *ctx)
{
    uint32_t flags = 0u;
    uint32_t count = 0u;
    uint32_t primary = 0u;

    if (ctx->manager) {
        const uint32_t selection = dt_selection(c, ctx);
        if (selection && dt_selection_nonempty(c, selection)) {
            count = dt_call_thiscall(c, selection, DT_FN_SELECTION_COUNT, 0,
                                     NULL);
            primary = dt_call_thiscall(c, selection,
                                       DT_FN_SELECTION_PRIMARY_UNIT, 0, NULL);
        }
    }

    if (dt_call_thiscall(c, 0u, DT_FN_SMART_PREP, 0, NULL) != 0u) {
        flags |= 0x1u;
    }

    if (primary && count > 1u) {
        const uint32_t one = 1u;
        const uint32_t special = dt_call_thiscall(
            c, primary, DT_FN_ORDER_PRIMARY_SPECIAL, 1, &one);
        if (special == 0u) {
            flags |= 0x8u;
            if (dt_call_thiscall(c, ctx->mode, DT_FN_ORDER_GROUP_MODE, 0,
                                 NULL) != 0u) {
                flags |= 0x10u;
            }
        }
    }

    if (dt_call_thiscall(c, ctx->mode, DT_FN_ORDER_MODE_FLAG, 0,
                         NULL) != 0u) {
        flags |= 0x4u;
    }

    dt_log("order attack flags=%08X count=%u primary=%08X mode=%08X",
           flags, count, primary, ctx->mode);
    return flags;
}

/*
 * Issue an attack order directly to the selected units at a world point.
 * This is the native point-order call used by the ground path and by the
 * target-mode point branch.  The wrapper does not return a meaningful
 * success flag; after the guards, dispatch is the result.
 */
static void dt_order_attack_point(CPU *c, const DtContext *ctx,
                                  uint32_t wx_bits, uint32_t wy_bits)
{
    const uint32_t flags = dt_point_order_flags(c, ctx);
    const uint32_t args[7] = {
        DT_ORDER_ATTACK, 0u, wx_bits, wy_bits, 0u, DT_POINT_TARGET, flags
    };
    (void)dt_call_thiscall(c, ctx->mode, DT_FN_POINT_ORDER, 7, args);
}

/* The point-order wrapper issues the order but does not draw the target-mode
 * marker.  The native point branch calls 0x6F380FD0 afterwards with the same
 * world point and order id.  Keep that feedback separate from the order so a
 * missing scratch allocation cannot suppress the attack itself. */
static void dt_order_attack_marker(CPU *c, const DtContext *ctx,
                                   uint32_t wx_bits, uint32_t wy_bits)
{
    if (!c || !ctx || !ctx->world) return;
    const uint32_t point = dt_scratch_alloc();
    if (!point) return;

    wc3_wr32g(point + 0u, wx_bits);
    wc3_wr32g(point + 4u, wy_bits);
    wc3_wr32g(point + 8u, 0u);

    const uint32_t args[2] = { point, DT_ORDER_ATTACK };
    (void)dt_call_thiscall(c, ctx->world, DT_FN_ORDER_MARKER, 2, args);
    dt_log("order-attack-marker world=%08X point=%08X order=%08X",
           ctx->world, point, DT_ORDER_ATTACK);
    dt_scratch_free(point);
}

/* The native target-mode point branch calls 0x6F690D70 on the primary CUnit
 * after the marker.  That is the units' acknowledgement response; without it
 * the attack order executes silently.  The caller passes the primary it just
 * validated, so feedback cannot drift to a different unit. */
static void dt_order_attack_feedback(CPU *c, uint32_t primary)
{
    if (!c || !primary) return;
    (void)dt_call_thiscall(c, primary, DT_FN_ORDER_FEEDBACK, 0, NULL);
    dt_log("order-attack-feedback primary=%08X", primary);
}


/*
 * Build the same click event OnSelect builds for a picked unit, then let the
 * native target handler validate the target and issue the smart order.  The
 * event lives only on our guest scratch and is never posted to a queue.
 *
 * A ghost target uses 0x1A0065 and 0x6F392FA0 (event+0x38 = raw ghost).  A
 * controllable target is a CUnit and uses 0x1A0064 and 0x6F394B90 (event+
 * 0x30 = raw CUnit); 0x6F394B90 dispatches by button and +0x28 == 4 is the
 * smart order.  Both handlers validate the raw pick object again and take
 * their own reference, exactly as the native click path does.  Our
 * reference, when the caller holds one for target inspection, only keeps
 * the raw object alive.
 *
 * Returns the native handler result.  This is not a selection verdict:
 * 0x6F394B90 can dispatch the load and still leave eax at 0.  The executor
 * treats the dispatched native event as the execution attempt.  A zero drops
 * the order and must not replay a native right-click, because that replay
 * would select the target instead.
 */
static uint32_t dt_order_unit(CPU *c, const DtContext *ctx, uint32_t scratch,
                              uint32_t object, uint32_t ghost,
                              uint32_t candidate,
                              uint32_t wx_bits, uint32_t wy_bits,
                              uint32_t wz_bits)
{
    const uint32_t event = scratch + DT_EVENT_OFFSET;
    memset(guest_host_ptr(event), 0, DT_EVENT_SIZE);

    if (ghost) {
        const uint32_t event_id = DT_EVENT_ID_GHOST;
        (void)dt_call_thiscall(c, event, DT_FN_GHOST_INIT, 1, &event_id);

        wc3_wr32g(event + 0x1Cu, wx_bits);
        wc3_wr32g(event + 0x20u, wy_bits);
        wc3_wr32g(event + 0x24u, wz_bits);
        wc3_wr32g(event + 0x28u, 4u);          /* right button: smart order */
        wc3_wr32g(event + 0x34u, candidate);
        wc3_wr32g(event + 0x38u, object);

        return dt_call_thiscall(c, ctx->mode, DT_FN_CLICK_DISPATCH, 1,
                                &event);
    }

    if (!object) return 0;

    /* Native sprite click layout for 0x1A0064: position at +0x1C..+0x24,
     * button at +0x28, candidate at +0x2C, picked CUnit at +0x30. */
    const uint32_t event_id = DT_EVENT_ID_UNIT;
    (void)dt_call_thiscall(c, event, DT_FN_UNIT_EVENT_INIT, 1, &event_id);

    wc3_wr32g(event + 0x1Cu, wx_bits);
    wc3_wr32g(event + 0x20u, wy_bits);
    wc3_wr32g(event + 0x24u, wz_bits);
    wc3_wr32g(event + 0x28u, 4u);              /* right button: smart order */
    wc3_wr32g(event + 0x2Cu, candidate);
    wc3_wr32g(event + 0x30u, object);

    return dt_call_thiscall(c, ctx->mode, DT_FN_UNIT_ORDER, 1, &event);
}

/*
 * Direct native item order.  0x6F394840 takes ecx = CSelectMode*, stack
 * arguments (item, event) and only reads the world point at
 * event+0x1C/+0x20/+0x24.  The scratch event is otherwise zero: no
 * CSpriteClickEvent is constructed, no button is synthesized and no mouse
 * state, queue or hot-control is touched.  Returns the handler's result.
 */
static uint32_t dt_order_item(CPU *c, const DtContext *ctx, uint32_t scratch,
                              uint32_t item, uint32_t wx_bits,
                              uint32_t wy_bits, uint32_t wz_bits)
{
    if (!c || !ctx || !scratch || !item) return 0;
    const uint32_t event = scratch + DT_EVENT_OFFSET;
    memset(guest_host_ptr(event), 0, DT_EVENT_SIZE);
    wc3_wr32g(event + 0x1Cu, wx_bits);
    wc3_wr32g(event + 0x20u, wy_bits);
    wc3_wr32g(event + 0x24u, wz_bits);
    const uint32_t args[2] = { item, event };
    return dt_call_thiscall(c, ctx->mode, DT_FN_OBJECT_ORDER, 2, args);
}

/*
 * A native right-click fallback is safe only while the contact still belongs
 * to the battlefield.  A pick or an order can cross a mode change, so the
 * fallback re-checks the live context instead of leaking a click into a menu,
 * a target/placement mode or a HUD panel.
 */
static int dt_world_point_allowed(CPU *c, const DtContext *ctx,
                                  float x, float y)
{
    if (!c || !ctx || !ctx->ui || !ctx->world) return 0;
    if (dt_paused(c)) return 0;
    if (dt_field_target_active(c, ctx)) return 0;
    if (!dt_field_contains(x, y)) return 0;
    if (dt_field_hud_contains(x, y)) return 0;
    return 1;
}

static int dt_world_click_allowed(CPU *c, const DtContext *ctx,
                                  const Wc3DirectTouchEvent *ev)
{
    return dt_world_point_allowed(c, ctx, ev->x, ev->y);
}

/* The plan executor owns the world-order guard.  Callers may still reject an
 * action early for a cheaper trace, but they must not be the only guard: a
 * mode change between decision and execution can invalidate the point. */
static int dt_plan_allowed(CPU *c, const DtContext *ctx,
                           const Wc3DtActionPlan *plan)
{
    if (!plan) return 0;
    if (plan->action != WC3_DT_ACTION_SMART_ORDER &&
        plan->action != WC3_DT_ACTION_ATTACK_MOVE)
        return 0;
    return dt_world_point_allowed(c, ctx, plan->x, plan->y);
}

/* One guarded native right-click fallback for every executor path.  The
 * live-context check is deliberately repeated after a pick or cache lookup:
 * a mode change can invalidate the click between decision and release. */
static int dt_native_right_fallback(CPU *c, const DtContext *ctx,
                                    const Wc3DirectTouchEvent *ev)
{
    if (!dt_world_click_allowed(c, ctx, ev)) return 0;
    dt_log("order fallback native pending=%d down=%d",
           g_native_release.right, hle_android_mouse_is_down(2));
    dt_native_right_click(ev->x, ev->y);
    return 1;
}

/*
 * A unit target has its own native order event.  The handler's eax is not a
 * selection request and not proof that the event was skipped: 0x6F394B90
 * can dispatch the load and leave eax at zero.  Zero therefore drops the
 * order; replaying a native right-click would turn SMART_ORDER into a
 * selection of the same target (an Orc Burrow).  Only a failed pick, which
 * never built a unit event, keeps the native right-click fallback.
 */
static DtOrderResult dt_unit_order_result(uint32_t accepted)
{
    return accepted ? DT_ORDER_UNIT : DT_ORDER_NONE;
}

/* The left pick decides the action.  For a terrain smart order it cannot see
 * a destructible/tree under the same point, so replay the old execution-time
 * right pick.  An object keeps the native right-click route; real terrain
 * keeps the ground smart order.  The plan's action is never re-decided. */
static DtOrderResult dt_execute_terrain_smart(
    CPU *c, const DtContext *ctx, const Wc3DtActionPlan *plan,
    const Wc3DirectTouchEvent *release, uint32_t width, uint32_t height)
{
    Wc3DirectTouchEvent at = *release;
    at.x = plan->x;
    at.y = plan->y;

    DtPickAt pick;
    const DtPickAtStatus status =
        dt_pick_at_prepare(c, &at, width, height, &pick);
    if (status != DT_PICK_AT_OK) {
        dt_log("order right-pick %s",
               status == DT_PICK_AT_NO_SCRATCH ? "no-scratch" : "no-point");
        return dt_order_ground(c, ctx, plan->target.wx, plan->target.wy)
                   ? DT_ORDER_GROUND
                   : DT_ORDER_NONE;
    }

    const int r = dt_pick_at_execute(c, ctx, &pick, 4u);
    dt_log("order right-pick r=%d object=%08X world=%08X,%08X,%08X", r,
           pick.object, pick.wx, pick.wy, pick.wz);

    DtOrderResult result;
    if (r == WC3_DT_PICK_OBJECT) {
        /* A tree/decoration is a pick object, not a terrain point.  Let the
         * native right click resolve the exact smart order (harvest). */
        result = dt_native_right_fallback(c, ctx, &at) ? DT_ORDER_FALLBACK
                                                       : DT_ORDER_NONE;
    } else if (r == WC3_DT_PICK_TERRAIN) {
        result = dt_order_ground(c, ctx, pick.wx, pick.wy) ? DT_ORDER_GROUND
                                                           : DT_ORDER_NONE;
    } else {
        /* A failed right pick keeps the current move behavior instead of
         * posting an empty native click. */
        result = dt_order_ground(c, ctx, plan->target.wx, plan->target.wy)
                     ? DT_ORDER_GROUND
                     : DT_ORDER_NONE;
    }

    dt_pick_at_free(&pick);
    return result;
}

/* The cached UNIT and GHOST legs share the same scratch/order/free lifecycle;
 * only the raw object and the ghost argument differ.  Keep that lifecycle in
 * one place so a new cached kind cannot forget to release the scratch. */
static DtOrderResult dt_cached_unit_order(
    CPU *c, const DtContext *ctx, const Wc3DtCachedTarget *target,
    uint32_t object, uint32_t ghost)
{
    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) return DT_ORDER_NONE;
    const uint32_t accepted = dt_order_unit(
        c, ctx, scratch, object, ghost, target->candidate,
        target->wx, target->wy, target->wz);
    dt_scratch_free(scratch);
    return dt_unit_order_result(accepted);
}

/*
 * Direct item-order leg for a validated CItem cached in a non-unit plan.
 * The plan guard and the item's liveness are checked before any native call.
 * Both the handler's zero and any guard failure drop the order: this path
 * never replays a native right-click.
 */
static DtOrderResult dt_cached_item_order(
    CPU *c, const DtContext *ctx, const Wc3DtActionPlan *plan,
    const Wc3DtCachedTarget *target)
{
    if (!target || !target->item) return DT_ORDER_NONE;
    if (!ctx->mode || !dt_guest_readable(ctx->mode, 4u) ||
        !dt_plan_allowed(c, ctx, plan)) {
        dt_trace("order-guard-drop", dt_bits(plan->x), dt_bits(plan->y));
        return DT_ORDER_NONE;
    }
    if (!dt_guest_readable(target->item, 8u) ||
        !wc3_rd32g(target->item + 4u)) {
        dt_trace("order-item-gone", target->item, 0);
        return DT_ORDER_NONE;
    }

    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) {
        dt_trace("order-item-no-scratch", target->item, 0);
        return DT_ORDER_NONE;
    }
    const uint32_t accepted = dt_order_item(
        c, ctx, scratch, target->item,
        target->wx, target->wy, target->wz);
    dt_scratch_free(scratch);
    dt_log("object-order item=%08X ret=%u world=%08X,%08X,%08X",
           target->item, accepted, target->wx, target->wy, target->wz);
    if (!accepted) {
        dt_trace("order-item-dropped", target->item, 0);
        return DT_ORDER_NONE;
    }
    dt_trace("order-item", target->item, target->wx);
    return DT_ORDER_OBJECT;
}

/*
 * Execute one resolved plan.  Both tap and long tap reach this function;
 * neither path picks or re-decides here.  The plan's UNIT/GHOST/ITEM handle
 * is borrowed and remains owned by the caller.
 */
DtOrderResult dt_execute_plan(
    CPU *c, const DtContext *ctx, const Wc3DtActionPlan *plan,
    const Wc3DirectTouchEvent *release, uint32_t width, uint32_t height)
{
    if (!c || !ctx || !plan || !release) return DT_ORDER_NONE;

    Wc3DirectTouchEvent at = *release;
    at.x = plan->x;
    at.y = plan->y;
    const Wc3DtCachedTarget *target = &plan->target;

    switch (plan->action) {
    case WC3_DT_ACTION_SMART_ORDER:
        switch (target->kind) {
        case WC3_DT_CACHED_UNIT:
        case WC3_DT_CACHED_GHOST:
        case WC3_DT_CACHED_TERRAIN:
            if (!dt_plan_allowed(c, ctx, plan)) {
                dt_trace("order-guard-drop", dt_bits(plan->x),
                         dt_bits(plan->y));
                return DT_ORDER_NONE;
            }
            if (target->kind == WC3_DT_CACHED_UNIT)
                return dt_cached_unit_order(c, ctx, target, target->unit, 0u);
            if (target->kind == WC3_DT_CACHED_GHOST)
                return dt_cached_unit_order(c, ctx, target, target->ghost,
                                            target->ghost);
            return dt_execute_terrain_smart(c, ctx, plan, release,
                                            width, height);
        case WC3_DT_CACHED_NONUNIT_POINT:
            if (target->item)
                return dt_cached_item_order(c, ctx, plan, target);
            /* A point-only non-unit (tree/decoration) keeps its hold point
             * and the previous native-right route. */
            /* fall through */
        case WC3_DT_CACHED_NO_HIT:
            return dt_native_right_fallback(c, ctx, &at) ? DT_ORDER_FALLBACK
                                                         : DT_ORDER_NONE;
        case WC3_DT_CACHED_NONE:
        default:
            return DT_ORDER_NONE;
        }
    case WC3_DT_ACTION_ATTACK_MOVE:
        if (target->kind != WC3_DT_CACHED_TERRAIN &&
            target->kind != WC3_DT_CACHED_NO_HIT)
            return DT_ORDER_NONE;
        if (!dt_plan_allowed(c, ctx, plan)) {
            dt_trace("order-guard-drop", dt_bits(plan->x),
                     dt_bits(plan->y));
            return DT_ORDER_NONE;
        }
        uint32_t primary = 0;
        if (!dt_attack_selection_allowed(c, ctx, &primary)) {
            dt_trace("order-attack-selection-drop", dt_bits(plan->x),
                     dt_bits(plan->y));
            return DT_ORDER_NONE;
        }
        dt_log("order attack point order=%08X wx=%08X wy=%08X mode=%08X",
               DT_ORDER_ATTACK, target->wx, target->wy, ctx->mode);
        dt_order_attack_point(c, ctx, target->wx, target->wy);
        dt_order_attack_marker(c, ctx, target->wx, target->wy);
        dt_order_attack_feedback(c, primary);
        dt_trace("order-attack-marker", target->wx, target->wy);
        dt_trace("order-attack-feedback", target->wx, target->wy);
        dt_trace("order-attack-point", target->wx, target->wy);
        return DT_ORDER_ATTACK_MOVE;
    case WC3_DT_ACTION_NATIVE_RIGHT:
        return dt_native_right_fallback(c, ctx, &at) ? DT_ORDER_FALLBACK
                                                     : DT_ORDER_NONE;
    case WC3_DT_ACTION_NONE:
    default:
        return DT_ORDER_NONE;
    }
}

/* Tap keeps its native-left contract and rejects attack-move before any
 * execution.  Smart order and native right go through the shared plan
 * executor, which owns the world-order guard. */
static DtOrderResult dt_execute_tap_plan(
    CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
    const Wc3DtActionPlan *plan, uint32_t width, uint32_t height)
{
    if (!plan) return DT_ORDER_NONE;
    switch (plan->action) {
    case WC3_DT_ACTION_NATIVE_LEFT:
        dt_native_press_deferred(ev, 0);
        return DT_ORDER_SELECT;
    case WC3_DT_ACTION_ATTACK_MOVE:
        return DT_ORDER_NONE;
    case WC3_DT_ACTION_SMART_ORDER:
    case WC3_DT_ACTION_NATIVE_RIGHT:
        return dt_execute_plan(c, ctx, plan, ev, width, height);
    case WC3_DT_ACTION_NONE:
    default:
        return DT_ORDER_NONE;
    }
}

static void dt_tap(CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
                   uint32_t width, uint32_t height)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (g_map_contacts > 0 && g_map_contacts <= DT_MAP_AUDIT_CONTACTS) {
        dt_log("map-tap#%u enter ptr=%u n=%.4f,%.4f",
               g_map_contacts, ev->pointer_id, ev->x, ev->y);
    }
#endif
    dt_log("tap enter ptr=%u n=%.4f,%.4f", ev->pointer_id, ev->x, ev->y);
    if (dt_paused(c)) {
        dt_trace("tap-paused", 0, 0);
        dt_log("tap paused");
        return;
    }

    dt_trace_selection(c, ctx, "tap-pre");
    DtSelectionSnapshot selection;
    const int have_selection = dt_selection_snapshot(c, ctx, &selection);
    dt_trace_selection(c, ctx, "tap-post");
    const int controlled = have_selection && selection.controlled;

    DtTargetResolution target;
    const DtPickAtStatus pick_status = dt_resolve_target_at(
        c, ctx, ev, width, height, "tap", &target);
    if (pick_status != DT_PICK_AT_OK) return;
    const int r = target.pick_result;
    const uint32_t object = target.object;
    dt_log("tap pick r=%d object=%08X world=%08X,%08X,%08X controlled=%d",
           r, object, target.wx, target.wy, target.wz, controlled);

    const Wc3DtFieldTarget field_target =
        dt_field_target_from_kind(target.kind);

    const Wc3DtDecision decision = dt_decide_target(
        c, have_selection ? &selection : NULL, &target);
    const Wc3DtGestureAction action = decision.tap_action;
    dt_log("tap target object=%08X unit=%08X is_unit=%d target_type=%08X "
           "controlled=%d field_target=%d priority=%s reason=%s action=%d",
           object, target.unit, target.kind == DT_TARGET_UNIT, target.type,
           controlled, (int)field_target,
           dt_priority_name(decision.priority),
           dt_reason_name(decision.reason), (int)action);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (g_map_contacts > 0 && g_map_contacts <= DT_MAP_AUDIT_CONTACTS) {
        dt_log("map-tap#%u pick object=%08X unit=%08X type=%08X "
               "action=%d controlled=%d priority=%s reason=%s",
               g_map_contacts, object, target.unit, target.type,
               (int)action, controlled, dt_priority_name(decision.priority),
               dt_reason_name(decision.reason));
    }
#endif

    /* The left-pick target is also the execution target.  Build the plan once
     * and let the shared executor issue it; the old path right-picked a second
     * time here, which could resolve a different target after the decision. */
    Wc3DtActionPlan plan;
    dt_action_plan_from_resolution(&plan, action, &target, ev->x, ev->y);
    const DtOrderResult order =
        dt_execute_tap_plan(c, ctx, ev, &plan, width, height);
    dt_log("tap action result=%d", order);

    switch (action) {
    case WC3_DT_ACTION_NATIVE_LEFT:
        /* The game's own left click is the exact select route.  It also
         * selects a controllable target while another controlled selection
         * is live, which is the behavior this path exists for.  A field tap
         * is touch-originated, not a modal placement replay: arm it through
         * the idle gateway so the guest refreshes its hot control after the
         * move before DOWN is hit-tested. */
        dt_trace("tap-select-unit-native", target.unit, 0);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_map_audit_arm(target.unit);
#endif
        break;
    case WC3_DT_ACTION_SMART_ORDER:
        if (field_target == WC3_DT_FIELD_TARGET_TERRAIN) {
            dt_trace(order == DT_ORDER_GROUND ? "tap-order-ground"
                                              : "tap-order-ground-native",
                     target.wx, target.wy);
        } else if (order == DT_ORDER_UNIT) {
            dt_trace("tap-order-unit", target.unit, object);
        } else if (target.item) {
            dt_trace(order == DT_ORDER_OBJECT ? "tap-order-object"
                                              : "tap-order-object-dropped",
                     target.item, object);
        } else if (order == DT_ORDER_NONE) {
            /* The native unit handler ran but left eax at zero.  There is
             * no right-click replay; the order is dropped. */
            dt_trace("tap-order-unit-dropped", target.unit, object);
        } else {
            dt_trace("tap-order-native", target.unit, object);
        }
        break;
    case WC3_DT_ACTION_NATIVE_RIGHT:
        dt_trace(order == DT_ORDER_FALLBACK ? "tap-order-native"
                                            : "tap-order-native-dropped",
                 0, 0);
        break;
    case WC3_DT_ACTION_ATTACK_MOVE:
        /* Tap policy never selects attack-move.  Keep a trace marker rather
         * than silently changing the selection on a contract violation. */
        dt_trace("tap-action-contract", (uint32_t)action, target.unit);
        break;
    case WC3_DT_ACTION_NONE:
    default:
        break;
    }

    if (target.unit) dt_release_object(c, target.unit);
    if (target.item) dt_release_object(c, target.item);
    dt_log("tap done");
}

static int dt_is_native_pointer(uint32_t kind)
{
    return kind == WC3_DIRECT_TOUCH_POINTER_DOWN ||
           kind == WC3_DIRECT_TOUCH_POINTER_MOVE ||
           kind == WC3_DIRECT_TOUCH_POINTER_UP ||
           kind == WC3_DIRECT_TOUCH_POINTER_CANCEL;
}

static void dt_native_release(void)
{
    dt_beacon_cancel();
    /* A context change or surface cancel supersedes a late-resolved click:
     * the armed DOWN is cancelled below, and the matching UP must not be
     * posted into the new UI. */
    g_native_up_pending = 0;
    g_native_up_wait = 0;
    g_native_up_modal = 0;
    /* The minimap follow owns no native button, so only the shared native
     * press below needs a matching release.  Drop the follow state and its
     * pending camera update before the new context can consume either. */
    dt_minimap_native_reset();
    const int pressed = g_native_down;
    const int pending_cancelled = hle_android_mouse_cancel_pending_down();
    if (!pressed) return;
    if (pending_cancelled) {
        /* The press never reached the guest, so a lone UP could click the
         * control under the cancelled gesture.  Drop the direct-touch press
         * state without posting it. */
        dt_native_cancel_done();
        return;
    }
    /* The logical bit may already be clear (overlay release_all, surface
     * stop, duplicate cancel).  The guest may still own a native drag, so
     * post the matching UP unconditionally. */
    dt_native_end();
}

/* A deferred field click is valid only while the UI, world and select-mode
 * words it was queued against still exist.  Returning to the main menu or
 * tearing the map down destroys them; waiting through LEGACY/NATIVE is only
 * for a load/fade-in that keeps the same context.  This is the deterministic
 * replacement for the old 1000 ms timeout. */
static int dt_field_load_context_alive(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) return 0;
    if (!wc3_rd32g(ui + DT_UI_WORLD_FRAME)) return 0;
    if (!wc3_rd32g(ui + DT_UI_SELECT_MODE)) return 0;
    return 1;
}

/*
 * A field press during the map load/fade-in would be posted as a native click
 * before the game is ready; the guest drops it and the user's first tap is
 * lost.  Hold the press and replay a tap when the exact service route becomes
 * FIELD.  The world and select mode must be present and select must be the
 * active mode, so a menu, a field drag or a command target mode is never
 * deferred.  A drag is not a tap: once the finger leaves the slop, the native
 * press starts and follows it.
 */
static int dt_field_click_should_defer(float x, float y)
{
    const int inside_field = dt_field_contains(x, y);
    int ui_present = 0;
    int world_present = 0;
    int select_present = 0;
    int select_active = 0;
    uint32_t click_gate = 0;
    if (dt_guest_readable(DT_UI_GLOBAL, 4u)) {
        const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
        if (ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) {
            ui_present = 1;
            world_present = wc3_rd32g(ui + DT_UI_WORLD_FRAME) != 0;
            const uint32_t select = wc3_rd32g(ui + DT_UI_SELECT_MODE);
            select_present = select != 0;
            select_active =
                select && wc3_rd32g(ui + DT_UI_ACTIVE_MODE) == select;
            click_gate = wc3_rd32g(ui + DT_UI_CLICK_GATE);
        }
    }
    return wc3_dt_field_click_defer(inside_field, ui_present, world_present,
                                    select_present, select_active,
                                    (int)click_gate, g_service_field_ready);
}

/* Any live non-select input mode over the battlefield owns the click as a
 * target/transient resolution.  `CGameUI+0x220` is one observed example; it
 * is not CGameUI+0x210, so the old grid-only predicate missed it.  The caller
 * suppresses the native DOWN, follows the cursor with moves, and posts the
 * native click pair on release.  A fresh tap reads the live active/select
 * words without requiring the click gate; target mode may close it.  The
 * pause predicate keeps a stale target mode under the pause menu out. */
static int dt_field_target_tap_ready(CPU *c, float x, float y,
                                     int pause_menu)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    /* A fresh world tap has a CPU and may use the gate-free target context.
     * The field-drag forwarding path passes NULL; it already owns the native
     * button, so only the strict semantic context applies there. */
    if (!(c ? dt_target_context(&ctx) : dt_context(&ctx))) return 0;
    if (!dt_field_contains(x, y)) return 0;
    /* dt_target_context() just returned a probe with ui_ok, which proves
     * [ui, DT_UI_WORLD_FRAME + 4) is committed and covers the camera-mode
     * word without another host range query. */
    if (!dt_target_mode_live(ctx.ui, 1)) return 0;
    /* An open pause menu leaves a stale target mode.  That click belongs to
     * the menu and must take the gateway.  A paused game is not a reason to
     * drop a native target confirmation: dt_tap() already drops semantic
     * orders while paused, and drag-from-icon does not check dt_paused(). */
    return !pause_menu;
}

/* Returns 1 when the event belongs to the deferred field tap. */
static int dt_native_defer_pointer(CPU *c, const Wc3DirectTouchEvent *ev)
{
    /* The pause menu is a native menu, exactly like the main menu.  The
     * battlefield rectangle is still live underneath it, so without this
     * guard every pause press would be held as a field/target tap.  The
     * pause path in dt_dispatch() resolves pointer phases directly, so a
     * held DOWN would never reach the field resolver and the release would
     * be dropped: no button click at all.  Never enter the field tap
     * deferral while CEscMenu is open; dt_native_pointer() posts the same
     * DOWN/MOVE/UP phases it posts for the main menu. */
    if (!wc3_dt_native_deferral_allowed(g_pause_menu_active)) return 0;
    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
        /* The previous tap's UP may still be queued while the logical button
         * is already released.  It is not a held press and must not mask the
         * first field tap after a command-card or menu click: those clicks
         * set g_native_release.left, and the old check turned the next field tap
         * into a native click that the closed gate dropped. */
        if (g_native_release.left && !hle_android_mouse_is_down(0)) {
            g_native_release.left = 0;
        }
        if (g_field_defer_active) {
            /* A second press while the first is held: drop the held gesture
             * and release any native press it started. */
            if (g_field_defer_down_posted) dt_native_abort();
            dt_field_defer_reset();
        }
        if (g_field_click_pending) {
            /* A new gesture supersedes the load-time replay or a deferred
             * target/placement confirmation. */
            dt_trace("field-click-cancel", dt_bits(ev->x), dt_bits(ev->y));
            g_field_click_pending = 0;
        }
        /* A raw field press on the live FIELD route is a tap candidate.  It
         * is recognized on release, so the native DOWN is not posted until a
         * drag proves it is not a tap.  This is the same immediate tap path
         * used for a semantic FIELD event; it does not depend on a preceding
         * panel gesture. */
        float ml = 0.0f;
        float mt = 0.0f;
        float mr = 0.0f;
        float mb = 0.0f;
        /* The minimap owns the whole visible panel, including the strip that
         * overlaps the bottom of the field rectangle.  Using the +0xB4 map
         * frame here let that strip become a deferred field tap as well as a
         * minimap drag.  The published input rect is the authoritative gate:
         * if it claims the point, no field defer may start. */
        const int on_minimap =
            wc3_hle_direct_touch_minimap_input_rect(&ml, &mt, &mr, &mb) &&
            wc3_dt_minimap_input_contains(ev->x, ev->y, ml, mt, mr, mb);
        /* A published HUD rectangle owns its point even when it lies inside
         * the battlefield rectangle.  The idle-worker icon and, on short
         * surfaces, the lower hero slots are exactly that case.  Command,
         * inventory and grid consume their contact in their guest handlers;
         * the hero handler consumes target-mode presses.  The idle-worker
         * icon has no guest handler, so without this check its NATIVE press
         * is held and replayed as a semantic world tap at the icon. */
        const int on_hud = dt_field_hud_contains(ev->x, ev->y);
        const int inside_field =
            !on_minimap &&
            wc3_dt_field_defer_allowed(dt_field_contains(ev->x, ev->y),
                                       on_hud);
        const int load_defer =
            inside_field && !g_native_release.left &&
            !hle_android_mouse_is_down(0) &&
            dt_field_click_should_defer(ev->x, ev->y);
        const int live_defer =
            !load_defer && g_service_field_ready && inside_field;
        const int target_defer =
            !load_defer && !live_defer && inside_field &&
            dt_field_target_tap_ready(c, ev->x, ev->y,
                                      g_pause_menu_active);
        const int late_defer =
            !load_defer && !live_defer && !target_defer && inside_field &&
            dt_ui_present(NULL);
        if (!g_native_down &&
            (live_defer || target_defer || late_defer || load_defer)) {
            g_field_defer_active = 1;
            g_field_defer_pointer = ev->pointer_id;
            g_field_defer_x = ev->x;
            g_field_defer_y = ev->y;
            g_field_defer_slop_px = wc3_dt_dp_to_px(
                WC3_DT_FIELD_GESTURE_DP, wc3_direct_touch_density_milli());
            g_field_defer_width = g_service_surface_width;
            g_field_defer_height = g_service_surface_height;
            g_field_defer_moved = 0;
            g_field_defer_down_posted = 0;
            g_field_defer_kind =
                load_defer ? WC3_DT_FIELD_DEFER_LOAD :
                live_defer ? WC3_DT_FIELD_DEFER_LIVE :
                target_defer ? WC3_DT_FIELD_DEFER_TARGET :
                late_defer ? WC3_DT_FIELD_DEFER_LATE
                           : WC3_DT_FIELD_DEFER_NONE;
            if (g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET) {
                /* Move the target cursor without pressing the button. */
                hle_android_mouse_move(ev->x, ev->y);
            }
            dt_trace(g_field_defer_defer_trace[g_field_defer_kind],
                     dt_bits(ev->x), dt_bits(ev->y));
            return 1;
        }
        return 0;
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        if (!g_field_defer_active || ev->pointer_id != g_field_defer_pointer)
            return 0;
        if (g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET) {
            /* Follow the target cursor without pressing the button. */
            hle_android_mouse_move(ev->x, ev->y);
        }
        if (!g_field_defer_moved) {
            if (wc3_dt_past_slop_px(g_field_defer_x, g_field_defer_y,
                                    ev->x, ev->y, g_field_defer_width,
                                    g_field_defer_height,
                                    g_field_defer_slop_px)) {
                g_field_defer_moved = 1;
                if (g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET) {
                    /* Target/placement owns the release, not the press.
                     * Follow the cursor and confirm once on UP; a native
                     * DOWN here would turn the gesture into a drag that the
                     * target mode may cancel instead of confirm. */
                    dt_trace("field-target-drag", dt_bits(ev->x),
                             dt_bits(ev->y));
                } else {
                    /* The press is a drag, not a tap: start the native press
                     * at the original point and follow the finger. */
                    dt_native_begin(g_field_defer_x, g_field_defer_y);
                    g_field_defer_down_posted = 1;
                    dt_trace(g_field_defer_drag_trace[g_field_defer_kind],
                             dt_bits(ev->x), dt_bits(ev->y));
                }
            }
        }
        if (g_field_defer_moved &&
            g_field_defer_kind != WC3_DT_FIELD_DEFER_TARGET) {
            hle_android_mouse_move(ev->x, ev->y);
        }
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_UP:
        if (!g_field_defer_active || ev->pointer_id != g_field_defer_pointer)
            return 0;
        if (!g_field_defer_moved) {
            /* The matching UP is resolved by dt_dispatch() before this
             * native path, so a no-move candidate reaching here belongs to
             * another pointer or a superseded gesture.  Drop it; there is no
             * native press to release and it must not be queued for a later
             * world tap. */
            dt_trace(g_field_defer_up_miss_trace[g_field_defer_kind],
                     ev->pointer_id, 0);
        } else if (g_field_defer_down_posted) {
            /* The DOWN may still be armed.  Publish it before the UP,
             * exactly like the normal native release path; otherwise the
             * queue would deliver the UP first and leave the armed DOWN to
             * press a button afterwards.  Flush only our press: a second
             * finger may have replaced it with a camera sequence. */
            hle_android_mouse_move(ev->x, ev->y);
            if (hle_android_mouse_press_pending()) {
                hle_android_mouse_flush_pending_down();
            }
            dt_native_end();
            dt_trace("field-click-drag-up", dt_bits(ev->x), dt_bits(ev->y));
        }
        dt_field_defer_reset();
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_field_defer_active || ev->pointer_id != g_field_defer_pointer)
            return 0;
        if (g_field_defer_down_posted) dt_native_abort();
        dt_trace("field-click-cancel", ev->pointer_id, 0);
        dt_field_defer_reset();
        return 1;
    default:
        return 0;
    }
}

/*
 * Native UI input.  The event coordinates are surface-normalised, exactly
 * what hle_android_mouse_move expects.  Posting WM_MOUSEMOVE/WM_LBUTTONDOWN/
 * WM_LBUTTONUP is the same path a real mouse uses; it does not touch the
 * overlay touch engine.  The guest window procedure then runs the minimap,
 * command card, portrait, resource bar and targeting/placement handlers with
 * their native semantics.
 */
/* Every native pointer phase goes through the same gateway.  There is no
 * menu/HUD-only defer flag: the Native Input Gateway publishes all presses at
 * the idle boundary, so a new gesture cannot introduce a synchronous press
 * path by choosing a different wrapper. */

#endif /* WC3_HLE_ANDROID_DIRECT_TOUCH_ACTIONS_H */

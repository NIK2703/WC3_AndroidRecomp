/*
 * Host harness for the curated lifted direct-touch fixture.
 *
 * The fixed guest window is mapped at its real VA so the lifted bodies can use
 * identity guest pointers.  Stubs model only the helper calls that the
 * decision path needs; every other target is recorded as unknown and fails
 * the test.  The dispatcher follows dispatch_common(): increment the depth,
 * clear the pending slot, call, then drain a tail target in a loop.
 */
#include "dt_lifted_stubs.h"
#include "dt_lifted_fixture.h"

#include <stdio.h>
#include <string.h>

#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static void *g_guest_arena;
static void *g_order_page;
static uint32_t g_guest_bump;

uint32_t dt_lifted_target_list;
uint32_t dt_lifted_cargo_list;
uint32_t dt_lifted_cargo_list2;
uint32_t dt_lifted_cargo_ability;
uint32_t dt_lifted_source_list;
uint32_t dt_lifted_ability_list;
uint32_t dt_lifted_iter_ability;
uint32_t dt_lifted_source_ability;
uint32_t dt_lifted_iter_next;
uint32_t dt_lifted_target_seq[DT_LIFTED_SEQ_MAX];
int dt_lifted_target_seq_len;
int dt_lifted_target_seq_pos;
uint32_t dt_lifted_ability_seq[DT_LIFTED_SEQ_MAX];
int dt_lifted_ability_seq_len;
int dt_lifted_ability_seq_pos;
uint32_t dt_lifted_ability_list2;
uint32_t dt_lifted_ability_seq2[DT_LIFTED_SEQ_MAX];
int dt_lifted_ability_seq2_len;
int dt_lifted_ability_seq2_pos;
uint32_t dt_lifted_iter_next2;
uint32_t dt_lifted_ability_list3;
uint32_t dt_lifted_ability_seq3[DT_LIFTED_SEQ_MAX];
int dt_lifted_ability_seq3_len;
int dt_lifted_ability_seq3_pos;
uint32_t dt_lifted_iter_next3;
uint32_t dt_lifted_autocast_list;
uint32_t dt_lifted_autocast_ability;
uint32_t dt_lifted_target_kind;
uint32_t dt_lifted_probe_target_kind;
uint32_t dt_lifted_unit_answer;
uint32_t dt_lifted_unit_flag;
uint32_t dt_lifted_unit_life_bits;
uint32_t dt_lifted_unit_max_life_bits;
int dt_lifted_unit_state_calls;
uint32_t dt_lifted_source_answer;
uint32_t dt_lifted_source_flag;
uint32_t dt_lifted_source_gate_answer;
uint32_t dt_lifted_source_desc_answer;
uint32_t dt_lifted_source_desc_flag;
uint32_t dt_lifted_source_concrete_answer;
uint32_t dt_lifted_source_move_answer;
uint32_t dt_lifted_source_rally_answer;
uint32_t dt_lifted_source_patrol_answer;
uint32_t dt_lifted_desc_answer;
uint32_t dt_lifted_capacity_answer;
int dt_lifted_cargo_kind_real_calls;
uint32_t dt_lifted_cargo_kind_this;
uint32_t dt_lifted_cargo_slot_answer;
uint32_t dt_lifted_cargo_slot_ret;
uint32_t dt_lifted_cargo_slot_target;
uint32_t dt_lifted_cargo_gate_answer;
uint32_t dt_lifted_loadable_answer;
uint32_t dt_lifted_result_predicate_answer;
uint32_t dt_lifted_owner_check_answer;
uint32_t dt_lifted_capacity_source;
uint32_t dt_lifted_owner_check_order;
uint32_t dt_lifted_owner_object;
uint32_t dt_lifted_holder_object;
uint32_t dt_lifted_holder_flags;
uint32_t dt_lifted_replenish_arg;
uint32_t dt_lifted_replenish_target;
uint32_t dt_lifted_replenish_sentinel;
uint32_t dt_lifted_replenish_order_answer;
uint32_t dt_lifted_replenish_sentinel_seq[DT_LIFTED_SEQ_MAX];
int dt_lifted_replenish_sentinel_seq_len;
int dt_lifted_replenish_sentinel_seq_pos;
uint32_t dt_lifted_replenish_unit_mask;
uint32_t dt_lifted_replenish_order_mask;
uint32_t dt_lifted_replenish_autocast;
uint32_t dt_lifted_replenish_owner;
uint32_t dt_lifted_replenish_issuer;

int dt_lifted_target_calls;
int dt_lifted_source_calls;
int dt_lifted_replenish_meta_calls;
int dt_lifted_replenish_issue_calls;
int dt_lifted_old_calls;
int dt_lifted_source_iter_calls;
int dt_lifted_capacity_calls;
int dt_lifted_cargo_slot_calls;
int dt_lifted_cargo_gate_calls;
int dt_lifted_owner_check_calls;
int dt_lifted_lock_calls;
int dt_lifted_unlock_calls;
int dt_lifted_unknown_calls;
uint32_t dt_lifted_unknown_target;
int dt_lifted_unit_event_calls;
int dt_lifted_unit_order_calls;
uint32_t dt_lifted_unit_order_target;
uint32_t dt_lifted_unit_order_button;
int dt_lifted_point_order_calls;
uint32_t dt_lifted_point_order_this;
uint32_t dt_lifted_point_order_args[7];
int dt_lifted_pick_calls;
uint32_t dt_lifted_pick_result;
uint32_t dt_lifted_pick_object;
uint32_t dt_lifted_pick_wx;
uint32_t dt_lifted_pick_wy;
uint32_t dt_lifted_pick_wz;
uint32_t dt_lifted_pick_flags;
uint32_t dt_lifted_input_x;
uint32_t dt_lifted_input_y;
int dt_lifted_ground_order_calls;
uint32_t dt_lifted_ground_order_this;
uint32_t dt_lifted_ground_order_args[2];
int dt_lifted_marker_calls;
uint32_t dt_lifted_marker_this;
uint32_t dt_lifted_marker_point;
uint32_t dt_lifted_marker_order;
uint32_t dt_lifted_marker_point_xyz[3];
int dt_lifted_feedback_calls;
uint32_t dt_lifted_feedback_this;
int dt_lifted_call_seq;
int dt_lifted_point_order_seq;
int dt_lifted_marker_seq;
int dt_lifted_feedback_seq;
uint32_t dt_lifted_player_object;
uint32_t dt_lifted_selection_count;
uint32_t dt_lifted_selection_primary;
uint32_t dt_lifted_unit_controllable;
uint32_t dt_lifted_primary_special;
uint32_t dt_lifted_group_mode;
uint32_t dt_lifted_order_mode_flag;
uint32_t dt_lifted_last_order;
uint32_t dt_lifted_last_player;
uint32_t dt_lifted_last_source;
uint32_t dt_lifted_last_ability_arg;
int dt_lifted_gold_mine_calls;
uint32_t dt_lifted_gold_mine_this;
uint32_t dt_lifted_gold_mine_args[5];
uint32_t dt_lifted_gold_mine_result;
int dt_lifted_movable_calls;
uint32_t dt_lifted_movable_this;
uint32_t dt_lifted_movable_args[5];
uint32_t dt_lifted_movable_result;
int dt_lifted_invulnerable_calls;
uint32_t dt_lifted_invulnerable_this;
uint32_t dt_lifted_invulnerable_args[5];
uint32_t dt_lifted_invulnerable_result;
int dt_lifted_sell_calls;
uint32_t dt_lifted_sell_this;
uint32_t dt_lifted_sell_args[5];
uint32_t dt_lifted_sell_result;

int dt_lifted_validate_item_calls;
uint32_t dt_lifted_validate_item_object;
uint32_t dt_lifted_validate_item_out;
uint32_t dt_lifted_validate_item_result;
uint32_t dt_lifted_validate_item_refcount;
int dt_lifted_object_order_calls;
uint32_t dt_lifted_object_order_this;
uint32_t dt_lifted_object_order_item;
uint32_t dt_lifted_object_order_event;
uint32_t dt_lifted_object_order_ret;
uint32_t dt_lifted_object_order_wx;
uint32_t dt_lifted_object_order_wy;
uint32_t dt_lifted_object_order_wz;
uint32_t dt_lifted_paused_answer;
uint32_t dt_lifted_in_game_answer;
uint32_t dt_lifted_mode_active_answer;
int dt_lifted_vtable_dtor_calls;
uint32_t dt_lifted_vtable_dtor_this;

/* Unique lifted bodies reached by the current test process.  The hit log
 * is intentionally larger than any current fixture; overflow is a test bug. */
#define DT_LIFTED_MAX_HITS 256
static uint32_t g_lifted_hits[DT_LIFTED_MAX_HITS];
int dt_lifted_unique_hits;

void dt_lifted_note_hit(uint32_t va)
{
    for (int i = 0; i < dt_lifted_unique_hits; i++) {
        if (g_lifted_hits[i] == va)
            return;
    }
    if (dt_lifted_unique_hits < DT_LIFTED_MAX_HITS)
        g_lifted_hits[dt_lifted_unique_hits++] = va;
}

void dt_lifted_coverage_reset(void)
{
    memset(g_lifted_hits, 0, sizeof(g_lifted_hits));
    dt_lifted_unique_hits = 0;
}

/* The curated fixture is intentionally closed: every body emitted by
 * tools/extract_lifted_dt.py is listed here.  This duplicates the extractor's
 * GROUPS on purpose so a stale or incomplete fixture fails the test instead
 * of silently shrinking the exercised contour. */
static const uint32_t kLiftedAll[] = {
    /* target oracle */
    0x6F69DF70u, 0x6F69DFA4u, 0x6F69DFB9u, 0x6F69DFEDu,
    0x6F69DFFAu, 0x6F69E00Bu, 0x6F69E02Cu, 0x6F69E035u,
    /* old descriptor oracle */
    0x6F69E040u, 0x6F69E074u, 0x6F69E089u, 0x6F69E0BDu,
    0x6F69E0CAu, 0x6F69E0DBu, 0x6F69E0FCu, 0x6F69E105u,
    /* selection query */
    0x6F293F10u, 0x6F293F7Eu, 0x6F293F80u,
    0x6F293FB0u, 0x6F29401Eu, 0x6F294020u,
    /* cargo hold entry */
    0x6F49EF50u, 0x6F49EF83u, 0x6F49EFBAu, 0x6F49EFF3u,
    0x6F49F02Au, 0x6F43B760u,
    /* cargo hold validator */
    0x6F4965D0u, 0x6F496674u, 0x6F49667Au, 0x6F4966A9u,
    0x6F4966BDu, 0x6F4966E1u, 0x6F49670Cu, 0x6F49679Cu,
    /* replenish validator */
    0x6F3FE3F0u, 0x6F3FE570u, 0x6F3FE58Du,
    0x6F3FE597u, 0x6F3FE5C8u, 0x6F3FE620u, 0x6F3FE62Cu,
    0x6F3FE66Du, 0x6F3FE69Cu, 0x6F3FE6A0u, 0x6F3FE6B5u,
    0x6F3FE6B7u, 0x6F41DBD0u, 0x6F41DBFBu,
    0x6F3FCDA0u, 0x6F3FCDD6u, 0x6F3FCDEEu, 0x6F3FCE0Au,
    /* target order getters */
    0x6F5A69C0u, 0x6F5A69A0u, 0x6F5A69B0u,
    0x6F6435A0u, 0x6F4C3100u, 0x6F4C3110u,
    0x6F51DF60u, 0x6F51DF70u, 0x6F51DF80u,
    0x6F6435F0u, 0x6F4E4070u, 0x6F4E40D0u,
    0x6F4E4150u, 0x6F5A6B80u, 0x6F643610u,
    /* cargo kind getters */
    0x6F4DC1C0u, 0x6F63E3A0u, 0x6F5EA010u,
};

/* These entries are present in the curated fixture but cannot be reached
 * from its Cargo Hold or Replenish roots:
 *   6F4966BD  is the order == 0 cleanup path, but the order gate rejects 0
 *             before that branch; its only dispatch targets are 6F496674
 *             and 6F49667A.
 *   6F496674  and 6F49667A are tail fragments of 6F4966BD.  The 674 body
 *             is also duplicated inline in the live validator and runs on
 *             the owner-check refusal path.
 *   6F49EFF3  and 6F49F02A are tails of L_6F49EFC0, an alternate entry that
 *             is not part of this fixture; they are duplicated inline in
 *             L_6F49EF83 and L_6F49EFBA.
 * They stay in kLiftedAll so a fixture change still shows up, but they are
 * not part of the required entry-coverage count. */
static const uint32_t kLiftedUnreachable[] = {
    0x6F4966BDu, 0x6F496674u, 0x6F49667Au,
    0x6F49EFF3u, 0x6F49F02Au,
};

static int is_unreachable(uint32_t va)
{
    for (size_t i = 0; i < sizeof(kLiftedUnreachable) /
                           sizeof(kLiftedUnreachable[0]); i++) {
        if (kLiftedUnreachable[i] == va)
            return 1;
    }
    return 0;
}

static int hit_contains(uint32_t va)
{
    for (int i = 0; i < dt_lifted_unique_hits; i++) {
        if (g_lifted_hits[i] == va)
            return 1;
    }
    return 0;
}

int dt_lifted_coverage_missing_count(void)
{
    int missing = 0;
    for (size_t i = 0; i < sizeof(kLiftedAll) / sizeof(kLiftedAll[0]); i++) {
        if (is_unreachable(kLiftedAll[i]))
            continue;
        if (!dt_lifted_find(kLiftedAll[i]) || !hit_contains(kLiftedAll[i]))
            missing++;
    }
    return missing;
}

int dt_lifted_coverage_required_hits(void)
{
    int hits = 0;
    for (size_t i = 0; i < sizeof(kLiftedAll) / sizeof(kLiftedAll[0]); i++) {
        if (!is_unreachable(kLiftedAll[i]) && hit_contains(kLiftedAll[i]))
            hits++;
    }
    return hits;
}

void dt_lifted_coverage_report(void)
{
    int required_hits = 0;
    for (size_t i = 0; i < sizeof(kLiftedAll) / sizeof(kLiftedAll[0]); i++) {
        if (!is_unreachable(kLiftedAll[i]) && hit_contains(kLiftedAll[i]))
            required_hits++;
    }
    printf("lifted coverage: %d/%d required bodies "
           "(%d bodies hit, %u coverage entries, %d unreachable)\n",
           required_hits, DT_LIFTED_REQUIRED_COUNT,
           dt_lifted_unique_hits, (unsigned)DT_LIFTED_EXPECTED_COUNT,
           (int)(sizeof(kLiftedUnreachable) / sizeof(kLiftedUnreachable[0])));
    for (int i = 0; i < dt_lifted_unique_hits; i++)
        printf("  hit: %08X\n", g_lifted_hits[i]);
    for (size_t i = 0; i < sizeof(kLiftedAll) / sizeof(kLiftedAll[0]); i++) {
        if (is_unreachable(kLiftedAll[i]))
            continue;
        if (!dt_lifted_find(kLiftedAll[i]))
            printf("  missing from fixture: %08X\n", kLiftedAll[i]);
        else if (!hit_contains(kLiftedAll[i]))
            printf("  not exercised: %08X\n", kLiftedAll[i]);
    }
    for (size_t i = 0; i < sizeof(kLiftedUnreachable) /
                           sizeof(kLiftedUnreachable[0]); i++) {
        if (!dt_lifted_find(kLiftedUnreachable[i]))
            printf("  missing unreachable entry: %08X\n",
                   kLiftedUnreachable[i]);
        else
            printf("  unreachable: %08X\n", kLiftedUnreachable[i]);
    }
}

typedef struct {
    uint32_t va;
    int nargs;
    const char *name;
} DtStubSpec;

/* The tap unit leg builds the native 0x1A0064 event and calls the unit-order
 * handler.  These are host stubs, not lifted bodies: their job is to return
 * the device's zero eax after the handler dispatches. */
#define DT_STUB_UNIT_EVENT_INIT 0x6F37C5F0u
#define DT_STUB_UNIT_ORDER      0x6F394B90u

static const DtStubSpec kStubs[] = {
    { DT_STUB_UNIT_EVENT_INIT, 1, "native unit event init" },
    { DT_STUB_UNIT_ORDER, 1, "native unit order handler" },
    { 0x6F3CBD70u, 7, "native point-order wrapper" },
    { 0x6F380FD0u, 2, "native order marker" },
    { 0x6F690D70u, 0, "native order feedback" },
    { 0x6F394680u, 2, "native ground order" },
    { 0x6F394840u, 2, "native object order" },
    { 0x6F3840E0u, 5, "native world pick" },
    { 0x6F8B38A0u, 2, "native input coordinates" },
    { 0x6F32C110u, 0, "native paused predicate" },
    { 0x6F36E1F0u, 0, "native in-game predicate" },
    { 0x6F36E330u, 1, "native mode-active predicate" },
    { 0x6F072190u, 1, "native event gate" },
    { 0x6F1E0EA0u, 1, "local player by id" },
    { 0x6F290270u, 0, "selection count" },
    { 0x6F290240u, 0, "selection primary unit" },
    { 0x6F68C190u, 1, "primary special-unit predicate" },
    { 0x6F3DC4E0u, 0, "group formation setting" },
    { 0x6F3B03C0u, 0, "order mode flag" },
    { 0x6F66EC60u, 0, "unit controllable" },
    /* The Replenish wrapper's accept path tail-jumps here with its own frame
     * and two arguments still on the stack.  nargs=-1 tells dispatch() not to
     * add a call adjustment; the stub performs the complete ret 8 epilogue. */
    { 0x6F62622Fu, -1, "replenish wrapper accept epilogue" },
    { 0x6F061320u, 0, "ability-list iterator" },
    { 0x6F48CB80u, 5, "unit get-ability-by-class" },
    { 0x6F3760D0u, 0, "selection unlock" },
    { 0x6F3774E0u, 0, "selection lock" },
    { 0x6F055CC0u, 0, "owner resolver" },
    { 0x6F05B580u, 0, "result predicate" },
    { 0x6F1D73B0u, 1, "source prep" },
    { 0x6F1F1AE0u, 1, "native item validator" },
    { 0x6F1F1040u, 1, "source holder" },
    { 0x6F1EA970u, 1, "owner/result helper" },
    { 0x6F05B440u, 0, "capacity owner gate" },
    { 0x6F6AE980u, 0, "cargo target slot source" },
    { 0x6F684BA0u, 0, "cargo target slot compare" },
    { 0x6F499790u, 1, "cargo ability slot probe" },
    { 0x6F6B29B0u, 0, "cargo full status 0x36" },
    { 0x6F6B29F0u, 0, "cargo full status 0xbc" },
    { 0x6F6A9EF0u, 0, "cargo target flags" },
    { 0x6F6A8170u, 4, "cargo target slot state" },
    { 0x6F6AE510u, 0, "cargo target slot fallback" },
    { 0x6F498460u, 2, "target helper" },
    { 0x6F498520u, 2, "target helper" },
    { 0x6F498570u, 2, "capacity source helper" },
    { 0x6F498790u, 0, "flags helper" },
    { 0x6F66F030u, 2, "loadable check" },
    { 0x6F68BFA0u, 1, "unit-target owner check" },
    { 0x6F6528C0u, 0, "smart target kind" },
    { 0x6F687270u, 2, "unit life/max-life state" },
    { 0x6F0731A0u, 0, "smart prep" },
    { 0x6F6A2CA0u, 1, "smart descriptor build" },
    { DT_STUB_VT_DTOR, 0, "vtable dtor" },
    { DT_STUB_VT_A0, 0, "vtable +0xa0" },
    { DT_STUB_VT_A0_REJECT, 0, "vtable +0xa0 reject" },
    { DT_STUB_VT_B8, 1, "vtable +0xb8" },
    { DT_STUB_VT_EC, 1, "vtable +0xec" },
    { DT_STUB_VT_114, 0, "vtable +0x114" },
    { DT_STUB_VT_1C, 0, "vtable +0x1c" },
    { DT_STUB_VT_13C, 0, "vtable +0x13c" },
    { DT_STUB_VT_13C_TARGET, 0, "vtable +0x13c target unit" },
    { DT_STUB_VT_250, 4, "vtable +0x250 old oracle" },
    { DT_STUB_VT_250_SOURCE, 4, "vtable +0x250 source oracle" },
    { DT_STUB_VT_260, 4, "vtable +0x260 unit oracle" },
    { DT_STUB_VT_268, 1, "vtable +0x268" },
    { DT_STUB_VT_2F8, 2, "vtable +0x2f8 old validator" },
    { DT_STUB_VT_308, 0, "replenish target-sentinel getter" },
    { DT_STUB_VT_30C, 0, "replenish order-mask getter" },
    { DT_STUB_VT_314, 0, "replenish autocast flag" },
    { DT_STUB_VT_318, 0, "replenish unit-mask getter" },
    { DT_STUB_VT_31C, 0, "replenish alternate order-mask getter" },
    { DT_STUB_VT_320, 0, "replenish owner getter" },
    { DT_STUB_VT_328, 0, "replenish owner getter" },
    { DT_STUB_VT_348, 0, "replenish target getter" },
    { DT_STUB_VT_34C, 0, "replenish order-mask getter" },
    { DT_STUB_VT_368, 0, "replenish source getter" },
    { DT_STUB_VT_3DC, 2, "replenish order-id getter" },
    { DT_STUB_VT_3EC, 1, "replenish order issuer" },
    { DT_STUB_VT_2FC_ZERO, 2, "zero-answer validator" },
};

static const DtStubSpec *stub_spec(uint32_t target)
{
    for (size_t i = 0; i < sizeof(kStubs) / sizeof(kStubs[0]); i++) {
        if (kStubs[i].va == target)
            return &kStubs[i];
    }
    return NULL;
}

static void record_ability_args(CPU *c)
{
    dt_lifted_last_order = rd32(c->esp + 4u);
    dt_lifted_last_player = rd32(c->esp + 8u);
    dt_lifted_last_source = rd32(c->esp + 12u);
    dt_lifted_last_ability_arg = rd32(c->esp + 16u);
}

static void stub_call(CPU *c, uint32_t target)
{
    switch (target) {
    case DT_STUB_UNIT_EVENT_INIT:
        dt_lifted_unit_event_calls++;
        break;
    case DT_STUB_UNIT_ORDER: {
        dt_lifted_unit_order_calls++;
        const uint32_t event = rd32(c->esp + 4u);
        if (event) {
            dt_lifted_unit_order_target = rd32(event + 0x30u);
            dt_lifted_unit_order_button = rd32(event + 0x28u);
        }
        /* The native 0x6F394B90 dispatches the order and leaves eax at the
         * inner call's result.  The device trace for Peon -> Orc Burrow has
         * eax == 0 after the load was issued. */
        c->eax = 0u;
        break;
    }
    case 0x6F3CBD70u:
        dt_lifted_point_order_calls++;
        dt_lifted_point_order_this = c->ecx;
        dt_lifted_point_order_seq = ++dt_lifted_call_seq;
        for (int i = 0; i < 7; i++)
            dt_lifted_point_order_args[i] = rd32(c->esp + 4u +
                                                 (uint32_t)i * 4u);
        c->eax = 0u;
        break;
    case 0x6F380FD0u:
        dt_lifted_marker_calls++;
        dt_lifted_marker_this = c->ecx;
        dt_lifted_marker_point = rd32(c->esp + 4u);
        dt_lifted_marker_order = rd32(c->esp + 8u);
        dt_lifted_marker_seq = ++dt_lifted_call_seq;
        if (dt_lifted_marker_point) {
            for (int i = 0; i < 3; i++)
                dt_lifted_marker_point_xyz[i] =
                    rd32(dt_lifted_marker_point + (uint32_t)i * 4u);
        }
        c->eax = 0u;
        break;
    case 0x6F690D70u:
        dt_lifted_feedback_calls++;
        dt_lifted_feedback_this = c->ecx;
        dt_lifted_feedback_seq = ++dt_lifted_call_seq;
        c->eax = 1u;
        break;
    case 0x6F394680u:
        dt_lifted_ground_order_calls++;
        dt_lifted_ground_order_this = c->ecx;
        dt_lifted_ground_order_args[0] = rd32(c->esp + 4u);
        dt_lifted_ground_order_args[1] = rd32(c->esp + 8u);
        c->eax = 1u;
        break;
    case 0x6F394840u:
        dt_lifted_object_order_calls++;
        dt_lifted_object_order_this = c->ecx;
        dt_lifted_object_order_item = rd32(c->esp + 4u);
        dt_lifted_object_order_event = rd32(c->esp + 8u);
        if (dt_lifted_object_order_event) {
            dt_lifted_object_order_wx =
                rd32(dt_lifted_object_order_event + 0x1Cu);
            dt_lifted_object_order_wy =
                rd32(dt_lifted_object_order_event + 0x20u);
            dt_lifted_object_order_wz =
                rd32(dt_lifted_object_order_event + 0x24u);
        }
        c->eax = dt_lifted_object_order_ret;
        break;
    case 0x6F3840E0u: {
        const uint32_t pick = rd32(c->esp + 4u + 2u * 4u);
        dt_lifted_pick_calls++;
        dt_lifted_pick_flags = pick ? rd32(pick + 4u) : 0u;
        if (pick) {
            wr32(pick + 0x0Cu, dt_lifted_pick_object);
            wr32(pick + 0x10u, dt_lifted_pick_wx);
            wr32(pick + 0x14u, dt_lifted_pick_wy);
            wr32(pick + 0x18u, dt_lifted_pick_wz);
        }
        c->eax = dt_lifted_pick_result;
        break;
    }
    case 0x6F8B38A0u:
        wr32(c->ecx, dt_lifted_input_x);
        wr32(c->edx, dt_lifted_input_y);
        c->eax = 0u;
        break;
    case 0x6F32C110u:
        c->eax = dt_lifted_paused_answer;
        break;
    case 0x6F36E1F0u:
        c->eax = dt_lifted_in_game_answer;
        break;
    case 0x6F36E330u:
        c->eax = dt_lifted_mode_active_answer;
        break;
    case 0x6F072190u:
        c->eax = 0u;
        break;
    case 0x6F1E0EA0u:
        c->eax = dt_lifted_player_object;
        break;
    case 0x6F290270u:
        c->eax = dt_lifted_selection_count;
        break;
    case 0x6F290240u:
        c->eax = dt_lifted_selection_primary;
        break;
    case 0x6F68C190u:
        c->eax = dt_lifted_primary_special;
        break;
    case 0x6F3DC4E0u:
        c->eax = dt_lifted_group_mode;
        break;
    case 0x6F3B03C0u:
        c->eax = dt_lifted_order_mode_flag;
        break;
    case 0x6F66EC60u:
        c->eax = dt_lifted_unit_controllable;
        break;
    case 0x6F62622Fu:
        /* Shared accept epilogue at 0x6F62622F:
         *   pop edi; xor eax,eax; pop esi; pop ebp; ret 8
         * The wrapper tail-jumps here, so this stub owns the entire stack
         * cleanup.  dispatch() adds nothing because the spec uses nargs=-1. */
        c->edi = (uint32_t)(pop32(c));
        c->eax = 0u;
        c->esi = (uint32_t)(pop32(c));
        c->ebp = (uint32_t)(pop32(c));
        c->esp += 12u;
        break;
    case 0x6F48CB80u: {
        const uint32_t cls = rd32(c->esp + 4u);
        if (cls == 0x41676D62u) {
            dt_lifted_gold_mine_calls++;
            dt_lifted_gold_mine_this = c->ecx;
            for (int i = 0; i < 5; i++)
                dt_lifted_gold_mine_args[i] =
                    rd32(c->esp + 4u + (uint32_t)i * 4u);
            c->eax = dt_lifted_gold_mine_result;
        } else if (cls == 0x416D6F76u) {
            dt_lifted_movable_calls++;
            dt_lifted_movable_this = c->ecx;
            for (int i = 0; i < 5; i++)
                dt_lifted_movable_args[i] =
                    rd32(c->esp + 4u + (uint32_t)i * 4u);
            c->eax = dt_lifted_movable_result;
        } else if (cls == 0x4176756Cu) {
            dt_lifted_invulnerable_calls++;
            dt_lifted_invulnerable_this = c->ecx;
            for (int i = 0; i < 5; i++)
                dt_lifted_invulnerable_args[i] =
                    rd32(c->esp + 4u + (uint32_t)i * 4u);
            c->eax = dt_lifted_invulnerable_result;
        } else if (cls == 0x41536273u) {
            dt_lifted_sell_calls++;
            dt_lifted_sell_this = c->ecx;
            for (int i = 0; i < 5; i++)
                dt_lifted_sell_args[i] =
                    rd32(c->esp + 4u + (uint32_t)i * 4u);
            c->eax = dt_lifted_sell_result;
        } else {
            c->eax = 0u;
        }
        break;
    }
    case 0x6F061320u:
        if ((dt_lifted_cargo_list && c->ecx == dt_lifted_cargo_list) ||
            (dt_lifted_cargo_list2 && c->ecx == dt_lifted_cargo_list2)) {
            c->eax = dt_lifted_cargo_ability;
        } else if (dt_lifted_target_list && c->ecx == dt_lifted_target_list) {
            if (dt_lifted_target_seq_len > 0) {
                c->eax = dt_lifted_target_seq_pos < dt_lifted_target_seq_len
                    ? dt_lifted_target_seq[dt_lifted_target_seq_pos++] : 0u;
            } else {
                c->eax = dt_lifted_iter_ability;
            }
        } else if (dt_lifted_source_list &&
                   c->ecx == dt_lifted_source_list) {
            dt_lifted_source_iter_calls++;
            c->eax = dt_lifted_source_ability;
        } else if (dt_lifted_ability_list &&
                   c->ecx == dt_lifted_ability_list) {
            if (dt_lifted_ability_seq_len > 0) {
                c->eax = dt_lifted_ability_seq_pos < dt_lifted_ability_seq_len
                    ? dt_lifted_ability_seq[dt_lifted_ability_seq_pos++] : 0u;
            } else {
                c->eax = dt_lifted_iter_next;
            }
        } else if (dt_lifted_ability_list2 &&
                   c->ecx == dt_lifted_ability_list2) {
            if (dt_lifted_ability_seq2_len > 0) {
                c->eax = dt_lifted_ability_seq2_pos < dt_lifted_ability_seq2_len
                    ? dt_lifted_ability_seq2[dt_lifted_ability_seq2_pos++] : 0u;
            } else {
                c->eax = dt_lifted_iter_next2;
            }
        } else if (dt_lifted_ability_list3 &&
                   c->ecx == dt_lifted_ability_list3) {
            if (dt_lifted_ability_seq3_len > 0) {
                c->eax = dt_lifted_ability_seq3_pos < dt_lifted_ability_seq3_len
                    ? dt_lifted_ability_seq3[dt_lifted_ability_seq3_pos++] : 0u;
            } else {
                c->eax = dt_lifted_iter_next3;
            }
        } else if (dt_lifted_autocast_list &&
                   c->ecx == dt_lifted_autocast_list) {
            c->eax = dt_lifted_autocast_ability;
        } else {
            dt_lifted_unknown_calls++;
            dt_lifted_unknown_target = target;
            c->eax = 0;
        }
        break;
    case 0x6F3760D0u:
        dt_lifted_unlock_calls++;
        break;
    case 0x6F3774E0u:
        dt_lifted_lock_calls++;
        break;
    case 0x6F055CC0u:
        c->eax = dt_lifted_owner_object;
        break;
    case 0x6F05B580u:
        c->eax = dt_lifted_result_predicate_answer;
        break;
    case 0x6F1D73B0u:
        break;
    case 0x6F1F1AE0u:
        dt_lifted_validate_item_calls++;
        dt_lifted_validate_item_object = rd32(c->esp + 4u);
        dt_lifted_validate_item_out = c->ecx;
        if (dt_lifted_validate_item_out) {
            wr32(dt_lifted_validate_item_out,
                 dt_lifted_validate_item_result);
        }
        if (dt_lifted_validate_item_result) {
            wr32(dt_lifted_validate_item_result + 4u,
                 dt_lifted_validate_item_refcount);
        }
        c->eax = 0u;
        break;
    case 0x6F1F1040u:
        if (dt_lifted_holder_object && c->ecx)
            wr32(c->ecx, dt_lifted_holder_object);
        break;
    case 0x6F1EA970u:
        c->eax = 1;
        break;
    case 0x6F05B440u:
        c->eax = 0u;
        break;
    case 0x6F498570u:
        c->eax = 0u;
        break;
    case 0x6F499790u: {
        /* First gate of the real L_6F499790: test the ability mask bit
         * selected by the slot index.  The rest of the helper is not in
         * the curated fixture; a set bit is enough to reach the checked
         * B80 path, which is what these scenarios exercise. */
        const uint32_t index = rd32(c->esp + 4u) & 0xFFu;
        const uint32_t mask = 0x80000u << index;
        c->eax = (rd32(c->ecx + 0x20u) & mask) ? 1u : 0u;
        break;
    }
    case 0x6F6B29B0u:
    case 0x6F6B29F0u:
        c->eax = 1u;
        break;
    case 0x6F6AE980u:
    case 0x6F684BA0u:
    case 0x6F6A9EF0u:
    case 0x6F6A8170u:
    case 0x6F6AE510u:
        /* Target-side helpers reached by the real cargo-slot body.  They
         * are not part of the curated lifted fixture; zero is the neutral
         * "no target slot" answer. */
        c->eax = 0u;
        break;
    case 0x6F498460u:
        c->eax = dt_lifted_owner_object;
        break;
    case 0x6F498520u:
        c->eax = 0;
        break;
    case 0x6F498790u:
        c->eax = 0;
        break;
    case 0x6F66F030u:
        c->eax = dt_lifted_loadable_answer;
        break;
    case 0x6F68BFA0u:
        dt_lifted_owner_check_calls++;
        dt_lifted_owner_check_order = rd32(c->esp + 4u);
        c->eax = dt_lifted_owner_check_answer;
        break;
    case 0x6F6528C0u:
        c->eax = dt_lifted_probe_target_kind;
        break;
    case 0x6F0731A0u:
        c->eax = 1;
        break;
    case 0x6F6A2CA0u:
        if (c->ecx)
            wr32(c->ecx, dt_lifted_owner_object);
        break;
    case 0x6F687270u: {
        /* thiscall: ecx = CUnit*, stack = { out_ptr, state }.  The real
         * helper writes state 0 (life) or state 1 (max life) to out_ptr and
         * returns the same pointer. */
        dt_lifted_unit_state_calls++;
        const uint32_t out = rd32(c->esp + 4u);
        const uint32_t state = rd32(c->esp + 8u);
        if (out) {
            wr32(out, state == 0u ? dt_lifted_unit_life_bits
                                  : dt_lifted_unit_max_life_bits);
        }
        c->eax = out;
        break;
    }
    case DT_STUB_VT_DTOR:
        dt_lifted_vtable_dtor_calls++;
        dt_lifted_vtable_dtor_this = c->ecx;
        break;
    case DT_STUB_VT_1C:
        c->eax = 0u;
        break;
    case DT_STUB_VT_A0:
        c->eax = dt_lifted_target_kind;
        break;
    case DT_STUB_VT_A0_REJECT:
        c->eax = 1u;
        break;
    case DT_STUB_VT_B8:
        c->eax = 1;
        break;
    case DT_STUB_VT_EC:
        c->eax = 1;
        break;
    case DT_STUB_VT_114:
        c->eax = dt_lifted_holder_flags;
        break;
    case DT_STUB_VT_13C:
        c->eax = dt_lifted_source_gate_answer;
        break;
    case DT_STUB_VT_13C_TARGET:
        /* A wrong-object source-gate read (target unit instead of selected
         * source) must not see the source's answer.  The selected source's
         * vtable is the only one with DT_STUB_VT_13C. */
        c->eax = 1;
        break;
    case DT_STUB_VT_250:
        dt_lifted_old_calls++;
        record_ability_args(c);
        c->eax = dt_lifted_desc_answer;
        break;
    case DT_STUB_VT_250_UNIT:
        /* Wrong-object descriptor read: only an ability vtable should answer
         * +0x250.  A unit vtable read returns a value no test expects. */
        c->eax = 0xDEADBEEFu;
        break;
    case DT_STUB_VT_250_SOURCE:
        dt_lifted_old_calls++;
        record_ability_args(c);
        if (dt_lifted_last_order == 0xD0003u) {
            c->eax = dt_lifted_source_desc_answer;
            if (dt_lifted_source_desc_flag)
                wr32(DT_SMART_FLAG_GLOBAL, dt_lifted_source_desc_flag);
        } else if (dt_lifted_last_order == 0xD0012u) {
            /* Concrete move answer: the real trace's ambiguous shape is
             * move 0 with rally/patrol 0xDD. */
            c->eax = dt_lifted_source_move_answer;
        } else if (dt_lifted_last_order == 0xD000Cu) {
            /* Concrete rally answer.  UINT32_MAX means "not set by this
             * scenario"; keep the legacy shared concrete answer then. */
            c->eax = dt_lifted_source_rally_answer != UINT32_MAX
                         ? dt_lifted_source_rally_answer
                         : dt_lifted_source_concrete_answer;
        } else if (dt_lifted_last_order == 0xD0016u) {
            c->eax = dt_lifted_source_patrol_answer != UINT32_MAX
                         ? dt_lifted_source_patrol_answer
                         : dt_lifted_source_concrete_answer;
        } else {
            c->eax = dt_lifted_source_concrete_answer;
        }
        break;
    case DT_STUB_VT_260_UNIT:
        c->eax = 0xDEADBEEFu;
        break;
    case DT_STUB_VT_260:
        dt_lifted_target_calls++;
        record_ability_args(c);
        /* The source-side selection query and the target-side oracle use the
         * same vtable slot.  A separate source ability lets a test model a
         * source-side ability answer without making the target accept. */
        if (dt_lifted_source_ability && c->ecx == dt_lifted_source_ability) {
            dt_lifted_source_calls++;
            c->eax = dt_lifted_source_answer;
            if (dt_lifted_source_flag)
                wr32(DT_SMART_FLAG_GLOBAL, dt_lifted_source_flag);
        } else {
            c->eax = dt_lifted_unit_answer;
            /* Some native abilities set the smart-order flag themselves.
             * The fixture models that without inventing an order code. */
            if (dt_lifted_unit_flag)
                wr32(DT_SMART_FLAG_GLOBAL, dt_lifted_unit_flag);
        }
        break;
    case DT_STUB_VT_268:
        /* The Cargo entry treats zero as "gate clear" and nonzero as
         * "gate blocked".  The fixture defaults to blocked so an unset
         * zero-validator scenario stays not-handled.  Production must call
         * the named validator directly and never reach this entry-only slot. */
        dt_lifted_cargo_gate_calls++;
        c->eax = dt_lifted_cargo_gate_answer;
        break;
    case DT_STUB_VT_2F8:
        c->eax = 0xDDu;
        break;
    case DT_STUB_VT_308:
        dt_lifted_replenish_meta_calls++;
        /* The HLE order probe is a nested HLE->guest call and uses the
         * 0x7EFFFFF6 return sentinel.  Native validator calls use their own
         * return addresses and must keep the sentinel value that drives the
         * real accept/refuse branch. */
        if (rd32(c->esp) == 0x7EFFFFF6u &&
            dt_lifted_replenish_order_answer != 0u) {
            c->eax = dt_lifted_replenish_order_answer;
            break;
        }
        if (dt_lifted_replenish_sentinel_seq_len > 0) {
            c->eax = dt_lifted_replenish_sentinel_seq_pos <
                             dt_lifted_replenish_sentinel_seq_len
                ? dt_lifted_replenish_sentinel_seq[
                      dt_lifted_replenish_sentinel_seq_pos++] : 0u;
        } else {
            c->eax = dt_lifted_replenish_sentinel;
        }
        break;
    case DT_STUB_VT_30C:
    case DT_STUB_VT_34C:
        c->eax = dt_lifted_replenish_order_mask;
        break;
    case DT_STUB_VT_314:
        c->eax = dt_lifted_replenish_autocast;
        break;
    case DT_STUB_VT_318:
        c->eax = dt_lifted_replenish_unit_mask;
        break;
    case DT_STUB_VT_31C:
        c->eax = dt_lifted_replenish_order_mask;
        break;
    case DT_STUB_VT_320:
    case DT_STUB_VT_328:
        c->eax = dt_lifted_replenish_owner;
        break;
    case DT_STUB_VT_348:
        c->eax = dt_lifted_replenish_target;
        break;
    case DT_STUB_VT_368:
        c->eax = dt_lifted_replenish_arg;
        break;
    case DT_STUB_VT_3DC:
        c->eax = dt_lifted_replenish_issuer;
        break;
    case DT_STUB_VT_2FC_ZERO:
        c->eax = 0u;
        break;
    case DT_STUB_VT_3EC:
        /* The native validator calls this issuer only after its own
         * accept branch; 0 is the issuer's success return, not the
         * validator's accept/refuse decision. */
        dt_lifted_replenish_issue_calls++;
        c->eax = 0u;
        break;
    default:
        dt_lifted_unknown_calls++;
        dt_lifted_unknown_target = target;
        c->eax = 0;
        break;
    }
}

void dispatch(CPU *c, uint32_t target)
{
    DtLiftedFn fn = dt_lifted_find(target);
    int have_fn = fn != NULL;

    c->disp_depth++;
    for (;;) {
        c->disp_pending_valid = 0u;
        if (have_fn) {
            if (target == DT_VA_CARGO_KIND_HOLD ||
                target == DT_VA_CARGO_KIND_MEAT ||
                target == DT_VA_CARGO_KIND_DEVOUR) {
                dt_lifted_cargo_kind_real_calls++;
                dt_lifted_cargo_kind_this = c->ecx;
            }
            dt_lifted_note_hit(target);
            DtLiftedFn call = fn;
            have_fn = 0;
            fn = NULL;
            call(c);
        } else {
            const DtStubSpec *spec = stub_spec(target);
            if (spec) {
                stub_call(c, target);
                c->esp += 4u + 4u * (uint32_t)spec->nargs;
            } else {
                dt_lifted_unknown_calls++;
                dt_lifted_unknown_target = target;
                /* Consume the return address so a failed call does not
                 * corrupt the guest stack before the test reports it. */
                c->esp += 4u;
            }
        }

        if (!c->disp_pending_valid)
            break;
        if (c->disp_pending_kind == WC3_DISP_PENDING_FN) {
            fn = (DtLiftedFn)c->disp_pending_target;
            have_fn = 1;
        } else {
            target = (uint32_t)c->disp_pending_target;
            fn = dt_lifted_find(target);
            have_fn = fn != NULL;
        }
    }
    c->disp_depth--;
}

void dispatch_jmp(CPU *c, uint32_t target)
{
    if (c->disp_depth > 0u) {
        c->disp_pending_valid = 1u;
        c->disp_pending_kind = WC3_DISP_PENDING_VA;
        c->disp_pending_target = target;
        return;
    }
    dispatch(c, target);
}

static int map_order_page(void)
{
    if (g_order_page)
        return 1;

    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void *p = mmap((void *)(uintptr_t)DT_ORDER_PAGE_BASE,
                   DT_ORDER_PAGE_SIZE, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED)
        return 0;
    if ((uintptr_t)p != (uintptr_t)DT_ORDER_PAGE_BASE) {
        (void)munmap(p, DT_ORDER_PAGE_SIZE);
        return 0;
    }
    g_order_page = p;
    return 1;
}

int dt_lifted_order_page_ready(void)
{
    return g_order_page != NULL;
}

int dt_lifted_guest_init(void)
{
    if (g_guest_arena)
        return 0;

    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void *p = mmap((void *)(uintptr_t)DT_GUEST_BASE, DT_GUEST_SIZE,
                   PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED)
        return 2;
    if ((uintptr_t)p != (uintptr_t)DT_GUEST_BASE) {
        (void)munmap(p, DT_GUEST_SIZE);
        return 2;
    }
    g_guest_arena = p;
    (void)map_order_page();
    dt_lifted_guest_reset();
    dt_lifted_coverage_reset();
    return 0;
}

void dt_lifted_guest_reset(void)
{
    if (!g_guest_arena)
        return;
    memset(g_guest_arena, 0, DT_GUEST_SIZE);
    g_guest_bump = 0x6F100000u;

    dt_lifted_target_list = 0;
    dt_lifted_cargo_list = 0;
    dt_lifted_cargo_list2 = 0;
    dt_lifted_cargo_ability = 0;
    dt_lifted_source_list = 0;
    dt_lifted_ability_list = 0;
    dt_lifted_iter_ability = 0;
    dt_lifted_source_ability = 0;
    dt_lifted_iter_next = 0;
    memset(dt_lifted_target_seq, 0, sizeof(dt_lifted_target_seq));
    dt_lifted_target_seq_len = 0;
    dt_lifted_target_seq_pos = 0;
    memset(dt_lifted_ability_seq, 0, sizeof(dt_lifted_ability_seq));
    dt_lifted_ability_seq_len = 0;
    dt_lifted_ability_seq_pos = 0;
    dt_lifted_ability_list2 = 0;
    memset(dt_lifted_ability_seq2, 0, sizeof(dt_lifted_ability_seq2));
    dt_lifted_ability_seq2_len = 0;
    dt_lifted_ability_seq2_pos = 0;
    dt_lifted_iter_next2 = 0;
    dt_lifted_ability_list3 = 0;
    memset(dt_lifted_ability_seq3, 0, sizeof(dt_lifted_ability_seq3));
    dt_lifted_ability_seq3_len = 0;
    dt_lifted_ability_seq3_pos = 0;
    dt_lifted_iter_next3 = 0;
    dt_lifted_autocast_list = 0;
    dt_lifted_autocast_ability = 0;
    dt_lifted_target_kind = 0;
    dt_lifted_probe_target_kind = 0;
    dt_lifted_unit_answer = 0;
    dt_lifted_unit_flag = 0;
    dt_lifted_unit_life_bits = 0x42C80000u;     /* 100.0f */
    dt_lifted_unit_max_life_bits = 0x42C80000u; /* 100.0f */
    dt_lifted_unit_state_calls = 0;
    dt_lifted_source_answer = 0xDDu;
    dt_lifted_source_flag = 0;
    dt_lifted_source_gate_answer = 0u;
    dt_lifted_source_desc_answer = 0xDCu;
    dt_lifted_source_desc_flag = 0;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_source_move_answer = 0xDDu;
    dt_lifted_source_rally_answer = UINT32_MAX;
    dt_lifted_source_patrol_answer = UINT32_MAX;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_capacity_answer = 1;
    dt_lifted_cargo_kind_real_calls = 0;
    dt_lifted_cargo_kind_this = 0;
    dt_lifted_cargo_slot_answer = 0;
    dt_lifted_cargo_slot_ret = 0xDDu;
    dt_lifted_cargo_slot_target = 0;
    wc3_dt_test_cargo_slot_calls = 0;
    wc3_dt_test_cargo_slot_target = 0;
    wc3_dt_test_cargo_slot_ret = 0;
    wc3_dt_test_cargo_slot_out = 0;
    wc3_dt_test_capacity_calls = 0;
    wc3_dt_test_capacity_order = 0;
    wc3_dt_test_capacity_source = 0;
    wc3_dt_test_capacity_this = 0;
    wc3_dt_test_capacity_ret = 0;
    wc3_dt_test_capacity_out = 0;
    dt_lifted_cargo_gate_answer = 1;
    dt_lifted_loadable_answer = 0;
    dt_lifted_result_predicate_answer = 0;
    dt_lifted_owner_check_answer = 0;
    dt_lifted_capacity_source = 0;
    dt_lifted_owner_check_order = 0;
    dt_lifted_owner_object = 0;
    dt_lifted_holder_object = 0;
    dt_lifted_holder_flags = 0x780u;
    dt_lifted_replenish_arg = 0;
    dt_lifted_replenish_target = 0xD00C0u;
    dt_lifted_replenish_sentinel = 0u;
    dt_lifted_replenish_order_answer = 0u;
    memset(dt_lifted_replenish_sentinel_seq, 0,
           sizeof(dt_lifted_replenish_sentinel_seq));
    dt_lifted_replenish_sentinel_seq_len = 0;
    dt_lifted_replenish_sentinel_seq_pos = 0;
    dt_lifted_replenish_unit_mask = 0xD00C0u;
    dt_lifted_replenish_order_mask = 0x100004u;
    dt_lifted_replenish_autocast = 0u;
    dt_lifted_replenish_owner = 0u;
    dt_lifted_replenish_issuer = 0u;

    if (g_order_page) {
        static const uint32_t orders[] = {
            0xD0002u, 0xD0003u, 0xD000Fu, 0xD0011u
        };
        for (size_t i = 0; i < sizeof(orders) / sizeof(orders[0]); i++) {
            wr32(orders[i], 0u);
            /* The Cargo Hold validator decrements this refcount.  Keep it
             * high enough for both the entry and the direct validator call. */
            wr32(orders[i] + 4u, 100u);
        }
    }

    dt_lifted_target_calls = 0;
    dt_lifted_source_calls = 0;
    dt_lifted_unit_state_calls = 0;
    dt_lifted_replenish_meta_calls = 0;
    dt_lifted_replenish_issue_calls = 0;
    dt_lifted_old_calls = 0;
    dt_lifted_source_iter_calls = 0;
    dt_lifted_capacity_calls = 0;
    dt_lifted_cargo_slot_calls = 0;
    dt_lifted_cargo_gate_calls = 0;
    dt_lifted_owner_check_calls = 0;
    dt_lifted_lock_calls = 0;
    dt_lifted_unlock_calls = 0;
    dt_lifted_unknown_calls = 0;
    dt_lifted_unknown_target = 0;
    dt_lifted_unit_event_calls = 0;
    dt_lifted_unit_order_calls = 0;
    dt_lifted_unit_order_target = 0;
    dt_lifted_unit_order_button = 0;
    dt_lifted_point_order_calls = 0;
    dt_lifted_point_order_this = 0;
    memset(dt_lifted_point_order_args, 0, sizeof(dt_lifted_point_order_args));
    dt_lifted_pick_calls = 0;
    dt_lifted_pick_result = 0;
    dt_lifted_pick_object = 0;
    dt_lifted_pick_wx = 0;
    dt_lifted_pick_wy = 0;
    dt_lifted_pick_wz = 0;
    dt_lifted_pick_flags = 0;
    dt_lifted_input_x = 0;
    dt_lifted_input_y = 0;
    dt_lifted_ground_order_calls = 0;
    dt_lifted_ground_order_this = 0;
    memset(dt_lifted_ground_order_args, 0, sizeof(dt_lifted_ground_order_args));
    dt_lifted_marker_calls = 0;
    dt_lifted_marker_this = 0;
    dt_lifted_marker_point = 0;
    dt_lifted_marker_order = 0;
    memset(dt_lifted_marker_point_xyz, 0, sizeof(dt_lifted_marker_point_xyz));
    dt_lifted_feedback_calls = 0;
    dt_lifted_feedback_this = 0;
    dt_lifted_call_seq = 0;
    dt_lifted_point_order_seq = 0;
    dt_lifted_marker_seq = 0;
    dt_lifted_feedback_seq = 0;
    dt_lifted_player_object = 0;
    dt_lifted_selection_count = 0;
    dt_lifted_selection_primary = 0;
    dt_lifted_unit_controllable = 0;
    dt_lifted_primary_special = 0;
    dt_lifted_group_mode = 0;
    dt_lifted_order_mode_flag = 0;
    dt_lifted_last_order = 0;
    dt_lifted_last_player = 0;
    dt_lifted_last_source = 0;
    dt_lifted_last_ability_arg = 0;
    dt_lifted_gold_mine_calls = 0;
    dt_lifted_gold_mine_this = 0;
    memset(dt_lifted_gold_mine_args, 0, sizeof(dt_lifted_gold_mine_args));
    dt_lifted_gold_mine_result = 0;
    dt_lifted_movable_calls = 0;
    dt_lifted_movable_this = 0;
    memset(dt_lifted_movable_args, 0, sizeof(dt_lifted_movable_args));
    dt_lifted_movable_result = 0;
    dt_lifted_invulnerable_calls = 0;
    dt_lifted_invulnerable_this = 0;
    memset(dt_lifted_invulnerable_args, 0,
           sizeof(dt_lifted_invulnerable_args));
    dt_lifted_invulnerable_result = 0;
    dt_lifted_sell_calls = 0;
    dt_lifted_sell_this = 0;
    memset(dt_lifted_sell_args, 0, sizeof(dt_lifted_sell_args));
    dt_lifted_sell_result = 0;
    dt_lifted_validate_item_calls = 0;
    dt_lifted_validate_item_object = 0;
    dt_lifted_validate_item_out = 0;
    dt_lifted_validate_item_result = 0;
    dt_lifted_validate_item_refcount = 0;
    dt_lifted_object_order_calls = 0;
    dt_lifted_object_order_this = 0;
    dt_lifted_object_order_item = 0;
    dt_lifted_object_order_event = 0;
    dt_lifted_object_order_ret = 0;
    dt_lifted_object_order_wx = 0;
    dt_lifted_object_order_wy = 0;
    dt_lifted_object_order_wz = 0;
    dt_lifted_paused_answer = 0;
    dt_lifted_in_game_answer = 0;
    dt_lifted_mode_active_answer = 0;
    dt_lifted_vtable_dtor_calls = 0;
    dt_lifted_vtable_dtor_this = 0;

    wr32(DT_SEH_COOKIE_GLOBAL, 0u);
    wr32(DT_SMART_FLAG_GLOBAL, 0u);
    wr32(DT_SMART_ORDER_GLOBAL, 0u);
    wr32(DT_LOCAL_PLAYER_MANAGER, 0u);
    wr32(DT_GUEST_FS_BASE, 0u);
}

uint32_t dt_lifted_alloc(uint32_t size, uint32_t align)
{
    if (!g_guest_arena || size == 0u)
        return 0;
    if (align == 0u)
        align = 4u;
    uint32_t p = (g_guest_bump + align - 1u) & ~(align - 1u);
    if (p < g_guest_bump || p + size < p ||
        p + size > DT_GUEST_BASE + DT_GUEST_SIZE)
        return 0;
    g_guest_bump = p + size;
    return p;
}

void dt_lifted_cpu_init(CPU *c)
{
    memset(c, 0, sizeof *c);
    c->esp = DT_GUEST_STACK_TOP;
    c->fs_base = DT_GUEST_FS_BASE;
}

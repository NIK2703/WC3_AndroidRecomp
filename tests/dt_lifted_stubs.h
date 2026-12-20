/*
 * Host harness for the curated lifted direct-touch fixture.
 *
 * The lifted bodies call the production dispatch contract.  This file owns
 * the guest arena, the recording stubs and a dispatcher that mirrors
 * dispatch_common(): depth accounting, tail-jump deferral and a drain loop.
 * No stub issues an order; an unknown target is recorded and fails the test.
 */
#ifndef WC3_DT_LIFTED_STUBS_H
#define WC3_DT_LIFTED_STUBS_H

#include <stdint.h>

#include "cpu.h"

#define DT_GUEST_BASE       0x6F000000u
#define DT_GUEST_SIZE       0x02000000u
#define DT_GUEST_STACK_TOP  0x6F7F0000u
#define DT_GUEST_FS_BASE    0x6F800000u

/*
 * Native order IDs are also static objects in the game image: the Cargo Hold
 * validator decrements the refcount at [order + 4].  The lifted harness maps
 * one low page so those real bodies can run without inventing a bypass.
 */
#define DT_ORDER_PAGE_BASE  0x000D0000u
#define DT_ORDER_PAGE_SIZE  0x00010000u

#define DT_SMART_FLAG_GLOBAL 0x6FD707E8u
#define DT_SMART_ORDER_GLOBAL 0x6FB77DDCu
#define DT_LOCAL_PLAYER_MANAGER 0x6FD687A8u
#define DT_SEH_COOKIE_GLOBAL 0x6FCE689Cu

/* Synthetic stub VAs stored in the fake ability vtable. */
#define DT_STUB_VT_DTOR   0x6F900000u
#define DT_STUB_VT_1C     0x6F90001Cu
#define DT_STUB_VT_A0     0x6F9000A0u
#define DT_STUB_VT_A0_REJECT 0x6F9000A1u
#define DT_STUB_VT_B8     0x6F9000B8u
#define DT_STUB_VT_EC     0x6F9000ECu
#define DT_STUB_VT_114    0x6F900114u
#define DT_STUB_VT_13C    0x6F90013Cu
#define DT_STUB_VT_13C_TARGET 0x6F90053Cu
#define DT_STUB_VT_250    0x6F900250u
#define DT_STUB_VT_250_UNIT 0x6F900550u
#define DT_STUB_VT_250_SOURCE 0x6F900251u
#define DT_STUB_VT_260    0x6F900260u
#define DT_STUB_VT_260_UNIT 0x6F900560u
#define DT_STUB_VT_268    0x6F900268u
#define DT_STUB_VT_2F8    0x6F9002F8u

/* Replenish ability metadata slots.  These supply ability/unit data to the
 * real lifted +0x2FC validator; they do not produce an accept/refuse answer. */
#define DT_STUB_VT_308    0x6F900308u
#define DT_STUB_VT_30C    0x6F90030Cu
#define DT_STUB_VT_314    0x6F900314u
#define DT_STUB_VT_318    0x6F900318u
#define DT_STUB_VT_31C    0x6F90031Cu
#define DT_STUB_VT_320    0x6F900320u
#define DT_STUB_VT_328    0x6F900328u
#define DT_STUB_VT_348    0x6F900348u
#define DT_STUB_VT_34C    0x6F90034Cu
#define DT_STUB_VT_368    0x6F900368u
#define DT_STUB_VT_3DC    0x6F9003DCu
#define DT_STUB_VT_3EC    0x6F9003ECu
#define DT_STUB_VT_2FC_ZERO 0x6F9002FCu

/* Lifted VAs used by the scenarios. */
#define DT_VA_TARGET_ORACLE   0x6F69DF70u
#define DT_VA_OLD_ORACLE      0x6F69E040u
#define DT_VA_SELECTION_UNIT  0x6F293F10u
#define DT_VA_SELECTION_DESC  0x6F293FB0u
/* The curated lifted fixture contains the CAbilityAttack +0x260/+0x2FC
 * bodies, not the real Cargo Hold validator.  Keep those names for the
 * lifted-body test; production Cargo scenarios use the real Cargo Hold
 * marker below. */
#define DT_VA_CARGO_ENTRY     0x6F49EF50u
#define DT_VA_CARGO_VALIDATOR 0x6F4965D0u
#define DT_VA_ATTACK_ENTRY    0x6F49EF50u
#define DT_VA_ATTACK_VALIDATOR 0x6F4965D0u
#define DT_VA_CARGO_HOLD_VALIDATOR 0x6F5823F0u
/* Real +0x308 kind getters: CargoHold/Bunker/EntangleCargo, MeatCargo and
 * DevourCargo.  Unit cargo is 0; corpse/enemy cargo is 1. */
#define DT_VA_CARGO_KIND_HOLD 0x6F4DC1C0u
#define DT_VA_CARGO_KIND_MEAT 0x6F63E3A0u
#define DT_VA_CARGO_KIND_DEVOUR 0x6F5EA010u
#define DT_VA_CARGO_BASE_VALIDATOR 0x6F5892D0u
#define DT_VA_CARGO_LOAD_VALIDATOR 0x6F582560u
#define DT_VA_CARGO_DROP_VALIDATOR 0x6F5822A0u
#define DT_VA_COUPLE_VALIDATOR 0x6F4BE6C0u
#define DT_VA_SACRIFICE_VALIDATOR 0x6F40E670u
#define DT_VA_ABILITY_ENTRY  0x6F43B760u
#define DT_VA_REPLENISH_VALIDATOR 0x6F3FE3F0u
#define DT_VA_REPLENISH_WRAPPER 0x6F6261F0u

/*
 * Guest setup.  Returns 0 on success and 2 when the fixed guest window is not
 * available; 2 is reported as unavailable, never as a pass.
 */
int dt_lifted_guest_init(void);
int dt_lifted_order_page_ready(void);
void dt_lifted_guest_reset(void);
uint32_t dt_lifted_alloc(uint32_t size, uint32_t align);
void dt_lifted_cpu_init(CPU *c);

/* Recording state consumed by the stubs. */
extern uint32_t dt_lifted_target_list;
extern uint32_t dt_lifted_cargo_list;
extern uint32_t dt_lifted_cargo_list2;
extern uint32_t dt_lifted_cargo_ability;
extern uint32_t dt_lifted_source_list;
extern uint32_t dt_lifted_ability_list;
extern uint32_t dt_lifted_iter_ability;
extern uint32_t dt_lifted_source_ability;
extern uint32_t dt_lifted_iter_next;

/* Optional iterator sequences.  When the matching length is nonzero the
 * corresponding list returns seq[0], seq[1], ... and then zero.  This models
 * a real CUnit ability chain with more than one entry. */
#define DT_LIFTED_SEQ_MAX 4
extern uint32_t dt_lifted_target_seq[DT_LIFTED_SEQ_MAX];
extern int dt_lifted_target_seq_len;
extern int dt_lifted_target_seq_pos;
extern uint32_t dt_lifted_ability_seq[DT_LIFTED_SEQ_MAX];
extern int dt_lifted_ability_seq_len;
extern int dt_lifted_ability_seq_pos;
/* Additional ability-list objects for a target with more than one ability.
 * Each CUnit ability owns a distinct +0x24 list; production walks them in
 * order.  The third slot lets a test place CargoHold in the middle. */
extern uint32_t dt_lifted_ability_list2;
extern uint32_t dt_lifted_ability_seq2[DT_LIFTED_SEQ_MAX];
extern int dt_lifted_ability_seq2_len;
extern int dt_lifted_ability_seq2_pos;
extern uint32_t dt_lifted_iter_next2;
extern uint32_t dt_lifted_ability_list3;
extern uint32_t dt_lifted_ability_seq3[DT_LIFTED_SEQ_MAX];
extern int dt_lifted_ability_seq3_len;
extern int dt_lifted_ability_seq3_pos;
extern uint32_t dt_lifted_iter_next3;

/* Autocast-list iterator used by L_6F41DBD0.  The real function walks the
 * ability's +0xA0 list, which is distinct from the +0x24 list. */
extern uint32_t dt_lifted_autocast_list;
extern uint32_t dt_lifted_autocast_ability;
extern uint32_t dt_lifted_target_kind;
extern uint32_t dt_lifted_probe_target_kind;
extern uint32_t dt_lifted_unit_answer;
extern uint32_t dt_lifted_unit_flag;
/* Target life/max-life values returned by the native state helper stub.
 * The production path compares the two floats; bits keep the fixture exact. */
extern uint32_t dt_lifted_unit_life_bits;
extern uint32_t dt_lifted_unit_max_life_bits;
extern int dt_lifted_unit_state_calls;
extern uint32_t dt_lifted_source_answer;
extern uint32_t dt_lifted_source_flag;
/* Answer of the native CUnit source gate at vtable +0x13C.  The real
 * L_6F4968E0 calls it before B80 and returns 0xDD when it is nonzero. */
extern uint32_t dt_lifted_source_gate_answer;
extern uint32_t dt_lifted_source_desc_answer;
extern uint32_t dt_lifted_source_desc_flag;
extern uint32_t dt_lifted_source_concrete_answer;
extern uint32_t dt_lifted_source_move_answer;
/* Concrete low-order answers are separate in the live trace: move and patrol
 * refuse with 0xDD while rally accepts with 0.  UINT32_MAX means "not set";
 * those scenarios keep using dt_lifted_source_concrete_answer. */
extern uint32_t dt_lifted_source_rally_answer;
extern uint32_t dt_lifted_source_patrol_answer;
extern uint32_t dt_lifted_desc_answer;
extern uint32_t dt_lifted_capacity_answer;
/* Incremented when production calls one of the three real CargoHold/Meat/
 * Devour +0x308 getters.  The old synthetic cargo-kind stub is gone. */
extern int dt_lifted_cargo_kind_real_calls;
extern uint32_t dt_lifted_cargo_kind_this;
extern uint32_t dt_lifted_cargo_slot_answer;
extern uint32_t dt_lifted_cargo_slot_ret;
extern uint32_t dt_lifted_cargo_slot_target;
extern int wc3_dt_test_cargo_slot_calls;
extern uint32_t wc3_dt_test_cargo_slot_target;
extern uint32_t wc3_dt_test_cargo_slot_ret;
extern uint32_t wc3_dt_test_cargo_slot_out;
extern int wc3_dt_test_capacity_calls;
extern uint32_t wc3_dt_test_capacity_order;
extern uint32_t wc3_dt_test_capacity_source;
extern uint32_t wc3_dt_test_capacity_this;
extern uint32_t wc3_dt_test_capacity_ret;
extern uint32_t wc3_dt_test_capacity_out;
extern uint32_t dt_lifted_cargo_gate_answer;
extern uint32_t dt_lifted_loadable_answer;
extern uint32_t dt_lifted_result_predicate_answer;
extern uint32_t dt_lifted_owner_check_answer;
extern uint32_t dt_lifted_capacity_source;
extern uint32_t dt_lifted_owner_check_order;
extern uint32_t dt_lifted_owner_object;
extern uint32_t dt_lifted_holder_object;
extern uint32_t dt_lifted_holder_flags;

/*
 * Replenish target-side data supplied to the real lifted +0x2FC validator.
 * DT_STUB_VT_308/+0x368 return this order argument so the native target-kind
 * comparisons take the real accept/refuse branches.  No stub returns an
 * accept/refuse answer.
 */
extern uint32_t dt_lifted_replenish_arg;
extern uint32_t dt_lifted_replenish_target;
extern uint32_t dt_lifted_replenish_sentinel;
/* Non-zero models the native ability's target-order getter when the HLE
 * probes +0x308 through its nested-call sentinel.  Native calls on the same
 * slot still see dt_lifted_replenish_sentinel, so the real validator branch
 * is unchanged. */
extern uint32_t dt_lifted_replenish_order_answer;
/* Optional +0x308 sequence for a branch that reads the same slot twice. */
extern uint32_t dt_lifted_replenish_sentinel_seq[DT_LIFTED_SEQ_MAX];
extern int dt_lifted_replenish_sentinel_seq_len;
extern int dt_lifted_replenish_sentinel_seq_pos;
extern uint32_t dt_lifted_replenish_unit_mask;
extern uint32_t dt_lifted_replenish_order_mask;
extern uint32_t dt_lifted_replenish_autocast;
extern uint32_t dt_lifted_replenish_owner;
extern uint32_t dt_lifted_replenish_issuer;
extern int dt_lifted_replenish_meta_calls;
extern int dt_lifted_replenish_issue_calls;

/* Test-contour coverage: every lifted body reached through dispatch() or a
 * direct call_lifted() is recorded once.  The required table has 72 entries:
 * 67 reachable bodies plus 5 explicitly unreachable entries. */
#define DT_LIFTED_EXPECTED_COUNT 72
#define DT_LIFTED_REQUIRED_COUNT 67
extern int dt_lifted_unique_hits;
void dt_lifted_note_hit(uint32_t va);
void dt_lifted_coverage_reset(void);
int dt_lifted_coverage_missing_count(void);
int dt_lifted_coverage_required_hits(void);
void dt_lifted_coverage_report(void);

extern int dt_lifted_target_calls;
extern int dt_lifted_source_calls;
extern int dt_lifted_old_calls;
extern int dt_lifted_source_iter_calls;
extern int dt_lifted_capacity_calls;
extern int dt_lifted_cargo_slot_calls;
extern int dt_lifted_cargo_gate_calls;
extern int dt_lifted_owner_check_calls;
extern int dt_lifted_lock_calls;
extern int dt_lifted_unlock_calls;
extern int dt_lifted_unknown_calls;
extern uint32_t dt_lifted_unknown_target;
extern int dt_lifted_unit_event_calls;
extern int dt_lifted_unit_order_calls;
/* Native unit-event fields recorded from the tap executor's order call. */
extern uint32_t dt_lifted_unit_order_target;
extern uint32_t dt_lifted_unit_order_button;
/* Direct attack-point wrapper 0x6F3CBD70: exact seven stack arguments. */
extern int dt_lifted_point_order_calls;
extern uint32_t dt_lifted_point_order_this;
extern uint32_t dt_lifted_point_order_args[7];
/* Native pick/order/marker scene for the shared plan executor. */
extern int dt_lifted_pick_calls;
extern uint32_t dt_lifted_pick_result;
extern uint32_t dt_lifted_pick_object;
extern uint32_t dt_lifted_pick_wx;
extern uint32_t dt_lifted_pick_wy;
extern uint32_t dt_lifted_pick_wz;
extern uint32_t dt_lifted_pick_flags;
extern uint32_t dt_lifted_input_x;
extern uint32_t dt_lifted_input_y;
extern int dt_lifted_ground_order_calls;
extern uint32_t dt_lifted_ground_order_this;
extern uint32_t dt_lifted_ground_order_args[2];
extern int dt_lifted_marker_calls;
extern uint32_t dt_lifted_marker_this;
extern uint32_t dt_lifted_marker_point;
extern uint32_t dt_lifted_marker_order;
extern uint32_t dt_lifted_marker_point_xyz[3];
extern int dt_lifted_feedback_calls;
extern uint32_t dt_lifted_feedback_this;
extern int dt_lifted_call_seq;
extern int dt_lifted_point_order_seq;
extern int dt_lifted_marker_seq;
extern int dt_lifted_feedback_seq;
/* Minimal live selection scene for the executor's final order-source guard. */
extern uint32_t dt_lifted_player_object;
extern uint32_t dt_lifted_selection_count;
extern uint32_t dt_lifted_selection_primary;
extern uint32_t dt_lifted_unit_controllable;
/* Point-order flag word inputs: the primary's special-unit predicate, the
 * mode's group-formation setting and the mode's second modifier. */
extern uint32_t dt_lifted_primary_special;
extern uint32_t dt_lifted_group_mode;
extern uint32_t dt_lifted_order_mode_flag;
extern uint32_t dt_lifted_last_order;
extern uint32_t dt_lifted_last_player;
extern uint32_t dt_lifted_last_source;
extern uint32_t dt_lifted_last_ability_arg;
/* Native CUnit::GetAbilityByClass stub.  The production gold-mine path must
 * ask for CAbilityGoldMineBase, not one of the five concrete vtables. */
extern int dt_lifted_gold_mine_calls;
extern uint32_t dt_lifted_gold_mine_this;
extern uint32_t dt_lifted_gold_mine_args[5];
extern uint32_t dt_lifted_gold_mine_result;
/* Native GetAbilityByClass queries for the neutral empty-panel rule:
 * Amov (source movable), Avul (target invulnerable), ASbs (selling family). */
extern int dt_lifted_movable_calls;
extern uint32_t dt_lifted_movable_this;
extern uint32_t dt_lifted_movable_args[5];
extern uint32_t dt_lifted_movable_result;
extern int dt_lifted_invulnerable_calls;
extern uint32_t dt_lifted_invulnerable_this;
extern uint32_t dt_lifted_invulnerable_args[5];
extern uint32_t dt_lifted_invulnerable_result;
extern int dt_lifted_sell_calls;
extern uint32_t dt_lifted_sell_this;
extern uint32_t dt_lifted_sell_args[5];
extern uint32_t dt_lifted_sell_result;

/* Native CItem validator 0x6F1F1AE0.  It is a thiscall with ecx = out slot
 * and one stack argument (object).  The stub writes dt_lifted_validate_item_
 * result to the out slot and, when that result is non-zero, seeds its +4
 * refcount so dt_release_object() can run the real decrement path. */
extern int dt_lifted_validate_item_calls;
extern uint32_t dt_lifted_validate_item_object;
extern uint32_t dt_lifted_validate_item_out;
extern uint32_t dt_lifted_validate_item_result;
extern uint32_t dt_lifted_validate_item_refcount;

/* Native object-order handler 0x6F394840.  thiscall ecx = CSelectMode*,
 * stack arguments (item, event).  The event point is read from
 * +0x1C/+0x20/+0x24, the only fields production fills. */
extern int dt_lifted_object_order_calls;
extern uint32_t dt_lifted_object_order_this;
extern uint32_t dt_lifted_object_order_item;
extern uint32_t dt_lifted_object_order_event;
extern uint32_t dt_lifted_object_order_ret;
extern uint32_t dt_lifted_object_order_wx;
extern uint32_t dt_lifted_object_order_wy;
extern uint32_t dt_lifted_object_order_wz;

/* Guard answers for the item-order executor.  All default to zero so the
 * ordinary field point is accepted and no target mode is active. */
extern uint32_t dt_lifted_paused_answer;
extern uint32_t dt_lifted_in_game_answer;
extern uint32_t dt_lifted_mode_active_answer;

/* DT_STUB_VT_DTOR records the object whose refcount reached zero. */
extern int dt_lifted_vtable_dtor_calls;
extern uint32_t dt_lifted_vtable_dtor_this;

#endif

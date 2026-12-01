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
#define DT_STUB_VT_250    0x6F900250u
#define DT_STUB_VT_250_SOURCE 0x6F900251u
#define DT_STUB_VT_260    0x6F900260u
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
extern uint32_t dt_lifted_desc_answer;
extern uint32_t dt_lifted_capacity_answer;
extern uint32_t dt_lifted_cargo_slot_answer;
extern uint32_t dt_lifted_cargo_slot_ret;
extern uint32_t dt_lifted_cargo_slot_target;
extern int wc3_dt_test_cargo_slot_calls;
extern uint32_t wc3_dt_test_cargo_slot_target;
extern uint32_t wc3_dt_test_cargo_slot_ret;
extern uint32_t wc3_dt_test_cargo_slot_out;
extern int wc3_dt_test_capacity_calls;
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
 * direct call_lifted() is recorded once.  The fixture has 54 bodies. */
#define DT_LIFTED_EXPECTED_COUNT 54
#define DT_LIFTED_REQUIRED_COUNT 49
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
extern uint32_t dt_lifted_last_order;
extern uint32_t dt_lifted_last_player;
extern uint32_t dt_lifted_last_source;
extern uint32_t dt_lifted_last_ability_arg;

#endif

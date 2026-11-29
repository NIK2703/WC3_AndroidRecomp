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
#define DT_STUB_VT_A0     0x6F9000A0u
#define DT_STUB_VT_B8     0x6F9000B8u
#define DT_STUB_VT_EC     0x6F9000ECu
#define DT_STUB_VT_114    0x6F900114u
#define DT_STUB_VT_250    0x6F900250u
#define DT_STUB_VT_260    0x6F900260u
#define DT_STUB_VT_268    0x6F900268u
#define DT_STUB_VT_2F8    0x6F9002F8u

/* Replenish ability metadata slots.  These supply ability/unit data to the
 * real lifted +0x2FC validator; they do not produce an accept/refuse answer. */
#define DT_STUB_VT_308    0x6F900308u
#define DT_STUB_VT_30C    0x6F90030Cu
#define DT_STUB_VT_314    0x6F900314u
#define DT_STUB_VT_318    0x6F900318u
#define DT_STUB_VT_348    0x6F900348u
#define DT_STUB_VT_34C    0x6F90034Cu
#define DT_STUB_VT_368    0x6F900368u
#define DT_STUB_VT_3DC    0x6F9003DCu
#define DT_STUB_VT_3EC    0x6F9003ECu

/* Lifted VAs used by the scenarios. */
#define DT_VA_TARGET_ORACLE   0x6F69DF70u
#define DT_VA_OLD_ORACLE      0x6F69E040u
#define DT_VA_SELECTION_UNIT  0x6F293F10u
#define DT_VA_SELECTION_DESC  0x6F293FB0u
#define DT_VA_CARGO_ENTRY     0x6F49EF50u
#define DT_VA_CARGO_VALIDATOR 0x6F4965D0u
#define DT_VA_ABILITY_ENTRY  0x6F43B760u
#define DT_VA_REPLENISH_VALIDATOR 0x6F3FE3F0u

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
extern uint32_t dt_lifted_source_list;
extern uint32_t dt_lifted_ability_list;
extern uint32_t dt_lifted_iter_ability;
extern uint32_t dt_lifted_source_ability;
extern uint32_t dt_lifted_iter_next;
extern uint32_t dt_lifted_target_kind;
extern uint32_t dt_lifted_probe_target_kind;
extern uint32_t dt_lifted_unit_answer;
extern uint32_t dt_lifted_unit_flag;
extern uint32_t dt_lifted_desc_answer;
extern uint32_t dt_lifted_capacity_answer;
extern uint32_t dt_lifted_loadable_answer;
extern uint32_t dt_lifted_owner_check_answer;
extern uint32_t dt_lifted_owner_object;
extern uint32_t dt_lifted_holder_object;

/*
 * Replenish target-side data supplied to the real lifted +0x2FC validator.
 * DT_STUB_VT_308/+0x368 return this order argument so the native target-kind
 * comparisons take the real accept/refuse branches.  No stub returns an
 * accept/refuse answer.
 */
extern uint32_t dt_lifted_replenish_arg;
extern int dt_lifted_replenish_meta_calls;
extern int dt_lifted_replenish_issue_calls;

extern int dt_lifted_target_calls;
extern int dt_lifted_old_calls;
extern int dt_lifted_source_iter_calls;
extern int dt_lifted_capacity_calls;
extern int dt_lifted_owner_check_calls;
extern int dt_lifted_lock_calls;
extern int dt_lifted_unlock_calls;
extern int dt_lifted_unknown_calls;
extern uint32_t dt_lifted_unknown_target;
extern uint32_t dt_lifted_last_order;
extern uint32_t dt_lifted_last_player;
extern uint32_t dt_lifted_last_source;
extern uint32_t dt_lifted_last_ability_arg;

#endif

/* call_effects.h - frozen v1 summary plus append-only v2 extension at a guest
 * call boundary.
 *
 * This header is the single interface between the transition lowering track
 * (direct_call.h / leaf_call.c / dispatch_boot.c) and the state/flags
 * liveness track.  It is deliberately not part of direct_call.h and is not a
 * guest-ABI structure: it describes a lifted function for the compiler, not
 * the running guest.
 *
 * Field ownership is fixed; additions are append-only.  v1 consumers use the
 * frozen offsets through summary_valid and ignore the v2 extension.
 *
 *   state/flags owner:
 *     entry_reads, exit_may_writes, exit_must_writes, exit_flags_needed,
 *     entry_gpr_reads, exit_gpr_writes, entry_xmm_reads, exit_xmm_writes,
 *     stack_delta, stack_args_bytes, stack_args_known,
 *     state_valid, conservative;
 *     v2: entry_xmm_low/full_reads, exit_xmm_low/full_writes,
 *     writes_memory_ranges, reads/writes_x87_*, caller-stack,
 *     reads_return_address, constant_return, pure_leaf
 *
 *   transition owner:
 *     always_publishes_pending, may_return, tail_free, tail_only,
 *     transition_valid;
 *     v2: publishes_pending, can_tail, clean_required
 *
 * summary_valid is true only when both sides are valid.  A false or
 * conservative summary must be treated as ALL flags live, every guest GPR and
 * XMM readable/writable, all x87 data/CW/environment observable, an unknown
 * stack delta, and no CLEAN_ALWAYS proof.  extension_valid is the only gate
 * for v2 fields; when false they are conservative/unknown.
 *
 * Flag bits intentionally match LF_FLAG_* in csrc/liftflags.h and
 * WC3_FLAG_* in runtime/cpu/cpu.h.  The macros are duplicated here so the
 * summary header stays standalone for small host tools.
 */
#ifndef WC3_CALL_EFFECTS_H
#define WC3_CALL_EFFECTS_H

#include <stdint.h>

#define WC3_CALL_EFFECTS_VERSION 2u

enum {
    WC3_CE_FLAG_CF = 1u << 0,
    WC3_CE_FLAG_ZF = 1u << 1,
    WC3_CE_FLAG_SF = 1u << 2,
    WC3_CE_FLAG_OF = 1u << 3,
    WC3_CE_FLAG_AF = 1u << 4,
    WC3_CE_FLAG_PF = 1u << 5,
    WC3_CE_FLAG_ALL = WC3_CE_FLAG_CF | WC3_CE_FLAG_ZF |
                      WC3_CE_FLAG_SF | WC3_CE_FLAG_OF |
                      WC3_CE_FLAG_AF | WC3_CE_FLAG_PF
};

/* Guest GPR bit positions, in x86 encoding order.  ESP is included because
 * call/return lowering observes it even though it is not a normal argument
 * register. */
enum {
    WC3_CE_GPR_EAX = 1u << 0,
    WC3_CE_GPR_ECX = 1u << 1,
    WC3_CE_GPR_EDX = 1u << 2,
    WC3_CE_GPR_EBX = 1u << 3,
    WC3_CE_GPR_ESP = 1u << 4,
    WC3_CE_GPR_EBP = 1u << 5,
    WC3_CE_GPR_ESI = 1u << 6,
    WC3_CE_GPR_EDI = 1u << 7,
    WC3_CE_GPR_ALL = 0xFFu
};

/* XMM0..XMM15. */
enum {
    WC3_CE_XMM_ALL = 0xFFFFu
};

#define WC3_CALL_EFFECTS_STACK_UNKNOWN ((int32_t)INT32_MIN)

typedef struct Wc3CallEffects {
    /* ---- state/flags owner ------------------------------------------- */
    /* Flags read on entry before the first unconditional write. */
    uint32_t entry_reads;
    /* Flags possibly written on any path and flags written on every path.
     * A caller may elide a producer only when its written mask is covered by
     * one of these and the producer's value is not otherwise observed. */
    uint32_t exit_may_writes;
    uint32_t exit_must_writes;
    /* Flags live at a normal return, computed from callers.  ALL is the
     * conservative value when the caller set is unknown or address-taken. */
    uint32_t exit_flags_needed;

    /* Guest GPR read on entry / written on exit. */
    uint32_t entry_gpr_reads;
    uint32_t exit_gpr_writes;

    /* XMM registers read on entry / written on exit. */
    uint16_t entry_xmm_reads;
    uint16_t exit_xmm_writes;

    /* ESP delta on a normal return, excluding the return address.  Unknown is
     * WC3_CALL_EFFECTS_STACK_UNKNOWN. */
    int32_t stack_delta;
    /* Known argument area at entry.  stack_args_known is false when the callee
     * has a variable/unknown argument shape. */
    uint16_t stack_args_bytes;
    uint8_t stack_args_known;

    /* State-side validity.  state_valid=false means the fields above are
     * conservative, not measured. */
    uint8_t state_valid;
    /* Any unknown fact that must disable an otherwise legal optimization. */
    uint8_t conservative;
    uint8_t _state_pad;

    /* ---- transition owner -------------------------------------------
     * always_publishes_pending: every reachable path publishes a pending
     * target before its return/tail, so WC3_DIRECT_CALL_CLEAN_ALWAYS is legal.
     * may_return: at least one normal return path exists.
     * tail_free: no tail/dispatch_jmp exits at this level.
     * tail_only: every reachable exit is a tail/dispatch_jmp; no normal return.
     */
    uint8_t always_publishes_pending;
    uint8_t may_return;
    uint8_t tail_free;
    uint8_t tail_only;

    /* Transition-side validity.  transition_valid=false means the four bytes
     * above are conservative and CLEAN_ALWAYS must not be selected. */
    uint8_t transition_valid;
    uint8_t _transition_pad[3];

    /* Derived: state_valid && transition_valid.  The v1 field offsets are
     * frozen; v2 appends everything below this byte. */
    uint8_t summary_valid;

    /* ---- v2 extension -------------------------------------------------
     * extension_valid is the only gate: when it is false every field below
     * is conservative/unknown.  v1 consumers must ignore the extension.
     *
     * XMM masks split low 128-bit lane observations from full-register
     * observations (a v4/v5 write, a lane load, or a full xmm_store_full).
     * The existing entry_xmm_reads/exit_xmm_writes stay the union so old
     * callers keep their old meaning. */
    uint16_t entry_xmm_low_reads;
    uint16_t entry_xmm_full_reads;
    uint16_t exit_xmm_low_writes;
    uint16_t exit_xmm_full_writes;

    /* Guest memory written on any path, as WC3_CE_MEM_* bits.  Range-level
     * lists remain outside this fixed header; at minimum the stack bit and
     * the non-stack guest bit must be set or the field marked unknown. */
    uint32_t writes_memory_ranges;

    /* x87 observations.  reads_x87_env covers fsave/fnsave/fstenv/fnstenv
     * and any environment save; reads_x87_cw is a control-word-only read
     * such as fnstcw.  stack means data/tag/top/raw slots, not just CW. */
    uint8_t reads_x87_stack;
    uint8_t writes_x87_stack;
    uint8_t reads_x87_cw;
    uint8_t writes_x87_cw;
    uint8_t reads_x87_env;
    uint8_t writes_x87_env;

    /* Caller-frame and return-address observations.  A callee with
     * reads_caller_stack_above_entry_esp=0 may not look at arguments above
     * its entry ESP; a callee with reads_return_address=0 never consumes
     * the value at [entry esp]. */
    uint8_t reads_caller_stack_above_entry_esp;
    uint8_t reads_return_address;

    /* Transition and helper-summary facts.  publishes_pending means at
     * least one path publishes; can_tail means at least one tail exists;
     * clean_required means a full clean/drain frame is mandatory.
     * constant_return/pure_leaf are helper-only proofs: the former says the
     * return value is a fixed constant, the latter says no guest state
     * outside the ABI return registers is observable. */
    uint8_t publishes_pending;
    uint8_t can_tail;
    uint8_t clean_required;
    uint8_t constant_return;
    uint8_t pure_leaf;

    uint8_t extension_valid;
    uint8_t _extension_pad[3];
} Wc3CallEffects;

/* writes_memory_ranges bits. */
enum {
    WC3_CE_MEM_STACK = 1u << 0,
    WC3_CE_MEM_GUEST_NONSTACK = 1u << 1,
    WC3_CE_MEM_CPU = 1u << 2,
    WC3_CE_MEM_UNKNOWN = 1u << 31
};

#endif /* WC3_CALL_EFFECTS_H */

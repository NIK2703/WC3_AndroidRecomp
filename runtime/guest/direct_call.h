/*
 * direct_call.h - the P0-1 direct-call contract (GUEST_ABI ABI-4/ABI-5).
 *
 * Why this exists
 * ---------------
 * dispatch_common() increments the guest-thread transition depth and drains a
 * pending tail target in a loop.  dispatch_jmp() relies on depth > 0 to defer
 * that target instead of recursing on the host stack.  Replacing
 * `dispatch(c, 0xVA)` with a bare `L_<va>(c)` removes that accounting: guest
 * state stays correct while the host call mechanism breaks.  This header keeps
 * the accounting without a hash lookup:
 *
 *   dispatch(c, 0xVA)              -> WC3_DIRECT_CALL(L_VA, c)
 *   dispatch_jmp(c, 0xVA); return; -> WC3_DIRECT_TAIL(L_VA, c); return;
 *
 * WC3_DIRECT_TAIL publishes a function pointer (not a VA), so the drain loop
 * calls it directly.  The loop, not recursion, bounds host stack growth.
 * Pending targets are drained at every direct-call boundary where the callee
 * can publish one; a callee proven tail-free is entered with the depth-only
 * WC3_DIRECT_CALL_DEPTH/LEAF frame instead.  A tail to a bare `ret` leaf in a
 * one-tail body needs neither the pending slot nor the drain:
 * WC3_DIRECT_TAIL_LEAF is a direct host call followed by the generated
 * `return;`, so the leaf's guest `ret` still consumes the caller's return
 * address and the compiler can emit a sibling call.  A non-ret bare leaf uses
 * WC3_DIRECT_TAIL_BARE, the same direct call through a volatile pointer that
 * keeps a non-trivial leaf body from being inlined into the caller.  A tail to
 * a tail-free non-leaf whose transitive direct-call closure is depth-safe uses
 * WC3_DIRECT_TAIL_DEPTH; the target cannot observe the skipped depth frame and
 * cannot publish a pending target.
 *
 * State is per guest thread and lives in CPU (ABI-4).  Do not add a TLS copy
 * here: the corpus is split into translation units, and one header-level
 * `static` copy per TU would make a tail target from a neighbour invisible.
 * Full and clean calls also keep a saved transition frame on the *host stack*
 * (TA-13): a nested direct call owns its pending slot, drains it before
 * returning, and cannot leak a tail target into the caller's drain loop.
 * The saved frame is a local of the macro, so call depth is limited by the
 * real host stack rather than by an arbitrary fixed array.
 *
 * Include this header after cpu.h.  The CPU must be zero-initialised by its
 * owner before the first dispatch (memset or `CPU c = {0}`).
 */
#ifndef WC3_GUEST_DIRECT_CALL_H
#define WC3_GUEST_DIRECT_CALL_H

#include <stdint.h>
#if WC3_DEBUG
#include <stdlib.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef WC3_CPU_DEFINED
#error "direct_call.h requires cpu.h first (WC3_CPU_DEFINED)"
#endif

typedef void (*wc3_lifted_fn)(CPU *);

/* The dispatcher resolves a legacy VA pending target.  cpu.h declares the
 * same signature; the redeclaration keeps standalone tests and the generated
 * C include order self-contained. */
void dispatch(CPU *c, uint32_t target);

/* O-98: resolve a fixed guest target once, then enter it without repeating
 * the HLE-window check or the lift hash probe.  The helper still owns the
 * CPU.disp_depth/tail-chaining contract: a dispatch_jmp() inside the callback
 * is drained before wc3_dispatch_resolved() returns.  A NULL result means the
 * target is not a lifted guest function (an HLE thunk, an unknown VA, or 0);
 * the caller must keep using dispatch() for that target. */
wc3_lifted_fn wc3_dispatch_resolve(uint32_t target);
void wc3_dispatch_resolved(CPU *c, wc3_lifted_fn fn);

/* Host-stack snapshot of CPU.disp_* (ABI-4).  WC3_DIRECT_CALL uses one local
 * per call; the fields are copied back on leave. */
typedef struct Wc3DispFrame {
    uint32_t depth;
    uint32_t pending_valid;
    uint32_t pending_kind;
    uintptr_t pending_target;
    uint32_t draining;
} Wc3DispFrame;

static inline uint32_t wc3_guest_depth_get(const CPU *c)
{
    return c->disp_depth;
}

static inline void wc3_guest_set_pending_fn(CPU *c, wc3_lifted_fn fn)
{
    c->disp_pending_valid = 1u;
    c->disp_pending_kind = WC3_DISP_PENDING_FN;
    c->disp_pending_target = (uintptr_t)fn;
}

static inline void wc3_guest_drain(CPU *c)
{
    /* Re-entrancy guard for this transition frame.  A nested direct call has
     * its own frame (see WC3_DIRECT_CALL), so it is not blocked here. */
    if (c->disp_draining) return;
    c->disp_draining = 1u;
    while (c->disp_pending_valid) {
        uint32_t kind = c->disp_pending_kind;
        uintptr_t target = c->disp_pending_target;
        c->disp_pending_valid = 0u;
        if (kind == WC3_DISP_PENDING_FN) {
            ((wc3_lifted_fn)(uintptr_t)target)(c);
        } else {
            /* A VA pending target came from a legacy dispatch_jmp.  Resolve it
             * through the one dispatcher, exactly as the indirect path does. */
            dispatch(c, (uint32_t)target);
        }
    }
    c->disp_draining = 0u;
}

/* WC3_OUTLINE_CLEAN_DRAIN: measured in §26.9 of
 * docs/research/CODEGEN_EXPANSION_ANALYSIS_2026-11-20.md.  The inline clean frame
 * spends most of its code on the drain loop; one noinline copy per
 * translation unit cuts the game-chunk instruction count by 14.86% while
 * keeping the direct callee call.  Product builds define it to 1 via
 * -DWC3_OUTLINE_CLEAN_DRAIN=ON (adopted 2026-11-21 by user request; the
 * PM-19 device A/B is still outstanding).  Standalone consumers keep the
 * inline drain unless they define the macro themselves. */
#ifndef WC3_OUTLINE_CLEAN_DRAIN
#define WC3_OUTLINE_CLEAN_DRAIN 0
#endif

#if WC3_OUTLINE_CLEAN_DRAIN
/* WC3_CLEAN_DRAIN_AFTER is entered only with a pending target and outside an
 * active drain.  Every clean/full frame clears disp_draining before entering
 * its callee and drains before restoring the saved value, so the generic
 * guard and the first pending test are redundant here.  The debug check below
 * keeps that contract explicit in tests instead of silently clearing a
 * caller's target. */
static __attribute__((noinline, unused)) void
wc3_guest_drain_outlined(CPU *c)
{
#if WC3_DEBUG
    if (!c->disp_pending_valid || c->disp_draining) abort();
#endif
    c->disp_draining = 1u;
    do {
        uint32_t kind = c->disp_pending_kind;
        uintptr_t target = c->disp_pending_target;
        c->disp_pending_valid = 0u;
        if (kind == WC3_DISP_PENDING_FN) {
            ((wc3_lifted_fn)(uintptr_t)target)(c);
        } else {
            dispatch(c, (uint32_t)target);
        }
    } while (c->disp_pending_valid);
    c->disp_draining = 0u;
}
#define WC3_CLEAN_DRAIN_SLOW(c) wc3_guest_drain_outlined(c)
#else
#define WC3_CLEAN_DRAIN_SLOW(c) wc3_guest_drain(c)
#endif

/* P-1: a pending target is published only by a tail, and every generated tail
 * is followed by its own `return;` (see the D4b note above).  So when a clean
 * frame reaches this point the slot is empty unless the callee really
 * published one.  The boot/menu profile measured 812 155 688 drain entries
 * and only 27 343 905 with work (3.4%): the other 785 M entered the outlined
 * drain to test the same field, set disp_draining, and leave.
 *
 * The guard is a load plus a not-taken branch and removes the call.  Net
 * CPU state is identical in both cases: with an empty slot wc3_guest_drain()
 * only flips disp_draining 0 -> 1 -> 0, and the clean frame stores the saved
 * value right after this line anyway.
 *
 * WC3_CLEAN_DRAIN is also used directly by the parallel phase helpers, which
 * restore a saved disp_draining before calling it.  If that saved value is 1,
 * the old wc3_guest_drain() returned without draining; keep that re-entrancy
 * guard here before entering the preconditioned outlined helper. */
#define WC3_CLEAN_DRAIN(c)                                                   \
    do {                                                                     \
        if ((c)->disp_pending_valid && !(c)->disp_draining)                  \
            WC3_CLEAN_DRAIN_SLOW(c);                                         \
    } while (0)

/* Same guard, but `after` runs only when the drain really ran.  A clean frame
 * uses it to re-assert disp_depth after guest code executed inside the drain.
 * The common path (no pending target) therefore skips that second store: the
 * PGO build showed the frame storing the same value twice around the drain,
 * and the store is only defensive against a callee that ran through the
 * drain.  The predicate itself still has exactly one owner (this macro). */
#define WC3_CLEAN_DRAIN_AFTER(c, after)                                      \
    do {                                                                     \
        if ((c)->disp_pending_valid) {                                       \
            WC3_CLEAN_DRAIN_SLOW(c);                                         \
            after;                                                           \
        }                                                                    \
    } while (0)

static inline void wc3_guest_enter(CPU *c, Wc3DispFrame *saved)
{
    saved->depth = c->disp_depth;
    saved->pending_valid = c->disp_pending_valid;
    saved->pending_kind = c->disp_pending_kind;
    saved->pending_target = c->disp_pending_target;
    saved->draining = c->disp_draining;

    /* Enter the callee at the caller's depth + 1.  The callee gets a fresh
     * pending slot; the caller's slot is restored on leave. */
    c->disp_depth = saved->depth + 1u;
    c->disp_pending_valid = 0u;
    c->disp_pending_kind = WC3_DISP_PENDING_VA;
    c->disp_pending_target = 0u;
    c->disp_draining = 0u;
}

static inline void wc3_guest_leave(CPU *c, const Wc3DispFrame *saved)
{
    /* The callee's host frame is finished.  Drain its tail target at the
     * caller's depth, then restore the caller's transition state. */
    c->disp_depth = saved->depth;
    WC3_CLEAN_DRAIN_AFTER(c, c->disp_depth = saved->depth);
    c->disp_pending_valid = saved->pending_valid;
    c->disp_pending_kind = saved->pending_kind;
    c->disp_pending_target = saved->pending_target;
    c->disp_draining = saved->draining;
}

#define WC3_DIRECT_CALL(fn, c)                                               \
    do {                                                                     \
        Wc3DispFrame wc3_saved_frame_;                                       \
        wc3_guest_enter((c), &wc3_saved_frame_);                             \
        (fn)(c);                                                             \
        wc3_guest_leave((c), &wc3_saved_frame_);                             \
    } while (0)

/* D4/D4b: a tail-free callee cannot publish a pending target at its own
 * level.  Every nested direct call owns and drains its own transition frame,
 * and the callee itself has no tail dispatch or pending write.  The full
 * transition frame and drain are therefore dead; keep the guest return
 * address and the depth counter only.  leaf_call emits this form only for a
 * target proven by the complete-corpus tail-free scan.
 *
 * WC3_DIRECT_CALL_LEAF is the strict subset whose callee contains no guest
 * call at all.  It is kept as a separate name so the two proofs stay
 * distinguishable in the generated C and in the pass report.
 *
 * WC3_DIRECT_CALL_BARE is the stronger leaf subset: the callee cannot read
 * dispatcher state either.  The pass proves that by rejecting every `wc3_`
 * runtime helper call, every debug probe and every dispatcher field in the
 * callee body.  A leaf that passes that proof cannot observe disp_depth, so
 * even the increment/restore pair is dead.  This is deliberately separate
 * from WC3_DIRECT_CALL_LEAF: a future helper call can only downgrade a site
 * to the depth frame, never silently remove accounting. */
#define WC3_DIRECT_CALL_DEPTH(fn, c)                                         \
    do {                                                                     \
        uint32_t wc3_saved_depth_ = (c)->disp_depth;                         \
        (c)->disp_depth = wc3_saved_depth_ + 1u;                             \
        (fn)(c);                                                             \
        (c)->disp_depth = wc3_saved_depth_;                                  \
    } while (0)

#define WC3_DIRECT_CALL_LEAF(fn, c) WC3_DIRECT_CALL_DEPTH(fn, c)

#define WC3_DIRECT_CALL_BARE(fn, c) (fn)((c))

/* D4b: a tailful callee may publish a pending target, so its caller must
 * drain after the call.  The pending slot is empty at every generated direct
 * call site: a generated tail is followed by its own `return;`, and every
 * nested direct call drains its own slot before returning.  Save the two
 * transition fields that the drain still needs; pending kind/target are
 * runtime metadata read only while pending_valid is set.  leaf_call emits
 * this form only after its caller-body check proves the empty slot. */
#define WC3_DIRECT_CALL_CLEAN(fn, c)                                         \
    do {                                                                     \
        uint32_t wc3_saved_depth_ = (c)->disp_depth;                         \
        uint32_t wc3_saved_draining_ = (c)->disp_draining;                   \
        (c)->disp_depth = wc3_saved_depth_ + 1u;                             \
        (c)->disp_draining = 0u;                                             \
        (fn)(c);                                                             \
        (c)->disp_depth = wc3_saved_depth_;                                  \
        WC3_CLEAN_DRAIN_AFTER(c, (c)->disp_depth = wc3_saved_depth_);        \
        (c)->disp_draining = wc3_saved_draining_;                            \
    } while (0)

/* D4f: callee-specialized clean helper.  leaf_call may move the clean frame
 * above into one static noinline function per direct target and translation
 * unit.  The helper keeps the direct `L_<VA>(c)` call, so the target remains
 * visible to the compiler, while every call site pays only the guest
 * return-address push and one host call.
 *
 * The helper definition is emitted immediately before the first generated
 * function in the same TU.  The marker makes the call visible to the corpus
 * analysis as a dispatcher-touching barrier: a function that uses a helper
 * must not be treated as a leaf, depth-safe, or tail-free. */
#define WC3_CLEAN_CALL_HELPER(fn, c) wc3_clean_##fn(c)

/* D4g: one generic clean helper shared by all low-site targets.  leaf_call
 * emits this form only when the target does not justify a per-target helper.
 * The helper body is generated as an external hidden function, so it is not
 * duplicated per translation unit; the site passes the target function pointer
 * instead of a target-specific symbol.
 *
 *    push32(ret); WC3_CLEAN_CALL_GENERIC(L_X, c);
 *
 * The helper owns exactly the same clean frame as WC3_DIRECT_CALL_CLEAN.  It is
 * also a dispatcher-touching barrier for the corpus analysis, like
 * WC3_CLEAN_CALL_HELPER: a function that uses it is not a leaf, depth-safe, or
 * tail-free. */
#if defined(__GNUC__) && !defined(_WIN32)
#define WC3_CLEAN_HIDDEN __attribute__((visibility("hidden")))
#else
#define WC3_CLEAN_HIDDEN
#endif
WC3_CLEAN_HIDDEN void wc3_clean_call(wc3_lifted_fn fn, CPU *c);
#define WC3_CLEAN_CALL_GENERIC(fn, c) \
    wc3_clean_call((wc3_lifted_fn)(fn), (c))

/* Generated C keeps its own `return;` immediately after this macro. */
#define WC3_DIRECT_TAIL(fn, c)                                               \
    do {                                                                     \
        wc3_guest_set_pending_fn((c), (fn));                                 \
    } while (0)

/* D4c: a tail to a bare `ret` leaf in a one-tail body.  The callee cannot
 * enter another guest, publish a pending target, or read dispatcher state; its
 * whole body is the guest return-address pop.  The pending/drain round-trip is
 * therefore dead.  Call it directly and let the generated `return;` finish the
 * caller: the leaf's guest `ret` pops the same guest return address it would
 * have popped after the drain loop, and the host call/return pair remains a
 * legal sibling-call candidate.
 *
 * The one-tail restriction is deliberate.  In a mixed-tail body the direct
 * form changes the compiler's tail/merge and inlining decisions; the release
 * A/B showed that non-trivial leaf bodies could inline into the caller and grow
 * it by hundreds of bytes.  leaf_call emits this form only for a target whose
 * body is exactly `{ c->esp += 4; return; }`, when the caller is the generated
 * `tail; return;` form and has passed the pending-safety check. */
#define WC3_DIRECT_TAIL_LEAF(fn, c) (fn)((c))

/* D4d: a tail to a bare leaf that is not the exact `{ esp += 4; return; }`
 * body.  It is still a legal direct sibling call: the leaf cannot enter
 * another guest or publish a pending target, and its guest `ret` pops the same
 * return address as the drain path.  The call goes through a volatile function
 * pointer on purpose: the release A/B for D4c showed that a non-trivial leaf
 * body can inline into the caller and grow it by hundreds of bytes.  Keeping
 * the call opaque preserves the sibling-call shape without adding a pending
 * slot or a drain. */
#define WC3_DIRECT_TAIL_BARE(fn, c)                                          \
    do {                                                                     \
        wc3_lifted_fn volatile wc3_tail_fn_ = (fn);                          \
        wc3_tail_fn_((c));                                                   \
    } while (0)

/* D4e: a tail to a non-leaf target whose transitive direct-call closure is
 * depth-safe and tail-free.  Depth-safe means neither the target nor any
 * reachable direct callee reads or writes CPU.disp_*; tail-free means it
 * cannot publish a pending target.  The pending/drain round-trip is dead, and
 * the callee cannot observe that the caller skipped the depth frame.  The
 * volatile pointer keeps the target opaque, exactly as in TAIL_BARE. */
#define WC3_DIRECT_TAIL_DEPTH(fn, c)                                         \
    do {                                                                     \
        wc3_lifted_fn volatile wc3_tail_fn_ = (fn);                          \
        wc3_tail_fn_((c));                                                   \
    } while (0)

/* Top-level guest entry must drain any pending target left by an indirect
 * dispatch_jmp before the guest frame is considered finished. */
#define WC3_GUEST_DRAIN(c) wc3_guest_drain(c)

#ifdef __cplusplus
}
#endif

#endif /* WC3_GUEST_DIRECT_CALL_H */

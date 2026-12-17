/*
 * gs_cookie_call_static.h - per-TU specialization for a guard-heavy chunk.
 *
 * A static helper lets the compiler propagate the constant guard operands into
 * the frame.  That is a win only when one translation unit contains enough
 * guard calls to amortize the helper body; leaf_call includes this header only
 * above its measured threshold.  Low-count chunks use the shared runtime helper
 * in gs_cookie_call.h instead.
 *
 * The frame and precondition are identical to gs_cookie_call.h.  Include after
 * cpu.h and direct_call.h.
 */
#ifndef WC3_GUEST_GS_COOKIE_CALL_STATIC_H
#define WC3_GUEST_GS_COOKIE_CALL_STATIC_H

#include <stdint.h>

#include "direct_call.h"

#ifdef __cplusplus
extern "C" {
#endif

static __attribute__((noinline, unused)) void
wc3_guest_cookie_fail(CPU *c, wc3_lifted_fn fail)
{
    uint32_t saved_draining = c->disp_draining;

    c->disp_draining = 0u;
    wc3_guest_set_pending_fn(c, fail);
    WC3_CLEAN_DRAIN_AFTER(c, (void)0);
    c->disp_draining = saved_draining;
}

static __attribute__((noinline, unused)) void
wc3_guest_call_gs_cookie(CPU *c, uint32_t cookie_va, wc3_lifted_fn fail)
{
    /* Same frame elimination as gs_cookie_call.c: the guard body cannot
     * observe disp_depth/disp_draining, so only the mismatch path needs the
     * clean frame's draining save/clear/restore around the drain. */
    flags_sub32(c, c->ecx, rd32((GVA(cookie_va))));
    if (c->zf) {
        c->esp += 4u;
        return;
    }
    wc3_guest_cookie_fail(c, fail);
}

#define WC3_CALL_GS_COOKIE(c, cookie_va, fail_fn) \
    wc3_guest_call_gs_cookie((c), (uint32_t)(cookie_va), (fail_fn))

#ifdef __cplusplus
}
#endif

#endif /* WC3_GUEST_GS_COOKIE_CALL_STATIC_H */

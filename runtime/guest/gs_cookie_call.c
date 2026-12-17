/*
 * gs_cookie_call.c - shared frame for the lifted MSVC /GS cookie guard.
 *
 * See runtime/guest/gs_cookie_call.h.  The helper is deliberately external:
 * one copy in libwc3gameactivity.so replaces the per-call clean frame and
 * avoids a static copy in every corpus translation unit.
 */
#include "cpu.h"
#include "direct_call.h"
#include "gs_cookie_call.h"

/* The mismatch path is rare and owns the only host call in the helper.  Keep
 * it out of line so the matching guard stays a leaf with no stack frame or
 * callee-saved registers; the tail call enters the slow helper with the
 * caller's depth still current, exactly as the original clean frame did. */
static __attribute__((noinline)) void
gs_cookie_fail(CPU *c, wc3_lifted_fn fail)
{
    uint32_t saved_draining = c->disp_draining;

    c->disp_draining = 0u;
    wc3_guest_set_pending_fn(c, fail);
    WC3_CLEAN_DRAIN_AFTER(c, (void)0);
    c->disp_draining = saved_draining;
}

void wc3_guest_call_gs_cookie(CPU *c, uint32_t cookie_va, wc3_lifted_fn fail)
{
    /* The guard compares only: the cookie read and flags_sub32 cannot enter
     * guest code or observe dispatcher state.  The depth increment and the
     * draining clear therefore matter only on the mismatch path, where the
     * pending failure target is drained under the saved frame.  The common
     * matching guard now skips all four saved-frame accesses as well as the
     * generic width helper call. */
    flags_sub32(c, c->ecx, rd32((GVA(cookie_va))));
    if (c->zf) {
        c->esp += 4u;
        return;
    }
    gs_cookie_fail(c, fail);
}

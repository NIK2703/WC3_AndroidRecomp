#ifndef WC3_PRESENT_TARGET_POLICY_H
#define WC3_PRESENT_TARGET_POLICY_H

#include <stdint.h>

#include "display_plan.h"

/*
 * Whether the presentation pass has any work to do.
 *
 * When the guest extent equals the surface extent the plan is a pure 1:1 copy
 * that changes no pixel.  The pass can be skipped entirely and DXVK can present
 * into the real window, which removes a full-frame transfer from the default
 * native path.
 *
 * When the extents differ the pass is required: exact half becomes a 2x
 * nearest blit; every other mode is a 1:1 copy that the direct window does by
 * itself.
 *
 * This is pure arithmetic.  It is compiled into the product (present_target.c)
 * and into the T0 test, so the bypass decision and the pass policy cannot drift
 * apart silently.
 */
static inline int wc3_present_pass_needed(uint32_t guest_w, uint32_t guest_h,
                                          uint32_t surface_w,
                                          uint32_t surface_h)
{
    if (!guest_w || !guest_h || !surface_w || !surface_h) return 0;
    return guest_w != surface_w || guest_h != surface_h;
}

/*
 * Whether a needed frame should bypass the pass and let DXVK present into the
 * real window at the guest extent, leaving the scaling to the compositor.
 *
 * The question is answered by the same plan the pass consumes: only the
 * `NEAREST` branch (exact half of an even surface) needs the pass.  Every other
 * needed frame is a 1:1 copy that the compositor already performs for the real
 * window, without a reader, a second swap chain or a full-frame copy.
 *
 * `force_pass` is the debug A/B lever that reproduces the old always-on pass.
 */
static inline int wc3_present_target_use_direct(
    uint32_t guest_w, uint32_t guest_h, uint32_t surface_w, uint32_t surface_h,
    int half_grid, int force_pass)
{
    if (!wc3_present_pass_needed(guest_w, guest_h, surface_w, surface_h))
        return 0;

    const Wc3DisplayPlan plan = wc3_display_plan_compute(
        guest_w, guest_h, surface_w, surface_h, half_grid);
    return wc3_display_plan_direct(&plan, force_pass);
}

#endif /* WC3_PRESENT_TARGET_POLICY_H */

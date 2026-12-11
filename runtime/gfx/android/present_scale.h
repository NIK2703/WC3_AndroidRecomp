#ifndef WC3_GFX_ANDROID_PRESENT_SCALE_H
#define WC3_GFX_ANDROID_PRESENT_SCALE_H

#include <stdint.h>

#include "display_plan.h"

/*
 * Scaling policy of the presentation pass.
 *
 * The decision itself lives in runtime/platform/android/display_plan.h: the
 * mode layer owns one immutable plan per generation and this header is the
 * graphics-side name for it.  Keeping a single implementation is what stops
 * the pass, `ensure` and the launch setting from disagreeing about whether the
 * frame is the half-resolution grid.
 *
 * Two shapes, decided by the exact-half test and not by the ratio:
 *
 *   half-resolution grid            the game renders at half the surface and
 *   (present_scale = half, and      the pass upscales it 2x with
 *    the guest is exactly half)     VK_FILTER_NEAREST.  This is the only place
 *                                   where the pass filters, and the reason is
 *                                   the grid: the mask is drawn per doubled
 *                                   cell, so every cell must be an exact 2x2
 *                                   block of the guest image.
 *
 *   everything else                 the pass does not scale.  The frame either
 *                                   goes through a 1:1 copy at the guest extent
 *                                   or bypasses the pass and the compositor
 *                                   stretches the window layer.  Modes whose
 *                                   ratio happens to be whole (800x360 on
 *                                   2400x1080) are in this group too.
 */

typedef Wc3DisplayPlan PresentScalePlan;

/* `surface_w`/`surface_h` are the SurfaceView extent, `half_grid` comes from
 * the launch setting.  Kept as an inline so T0 exercises the same arithmetic
 * the product compiles. */
static inline PresentScalePlan present_scale_plan(uint32_t src_w, uint32_t src_h,
                                                 uint32_t surface_w,
                                                 uint32_t surface_h,
                                                 int half_grid)
{
    return wc3_display_plan_compute(src_w, src_h, surface_w, surface_h,
                                    half_grid);
}

#endif /* WC3_GFX_ANDROID_PRESENT_SCALE_H */

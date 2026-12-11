#ifndef WC3_PLATFORM_ANDROID_DISPLAY_PLAN_H
#define WC3_PLATFORM_ANDROID_DISPLAY_PLAN_H

#include <stdint.h>

/*
 * One immutable description of how a guest frame reaches the screen.
 *
 * Before this header the same decision was taken in four places: the mode
 * layer derived the half extent from the launch setting, `ensure` re-derived
 * "is the pass needed" from the two extents, the policy asked whether the copy
 * branch could be skipped, and the present pass recomputed the whole plan from
 * two atomics and a flag.  Every one of them was a chance for the four answers
 * to disagree, and the half-grid path is exactly where a disagreement is
 * visible (a copy instead of a 2x nearest blit, or a stale canvas extent).
 *
 * Now the mode layer owns the plan: it computes one `Wc3DisplayPlan`, publishes
 * it with a generation number, and every reader takes a snapshot.  The
 * arithmetic below is the only implementation; `present_scale.h` is a thin
 * adapter for the graphics side and the T0 test compiles this same header.
 *
 * Everything here is pure: no Vulkan, no Android, no allocation.
 */

typedef enum PresentScaleFilter {
    /* The pass copies the source rectangle, no sampling at all. */
    PRESENT_SCALE_FILTER_NONE = 0,
    /* The pass upscales by 2 with VK_FILTER_NEAREST. */
    PRESENT_SCALE_FILTER_NEAREST = 1
} PresentScaleFilter;

typedef struct Wc3DisplayPlan {
    /* What the game renders and what DXVK's swap chain is created at. */
    uint32_t guest_w;
    uint32_t guest_h;

    /* What the user sees: the SurfaceView extent, not the live window.  After
     * the screen swap chain exists `ANativeWindow_getWidth/Height` can report
     * that chain's extent instead, which would hide the exact-half case. */
    uint32_t surface_w;
    uint32_t surface_h;

    /* Pass canvas.  0 when the plan has no usable extent. */
    uint32_t target_w;
    uint32_t target_h;

    /* Source rectangle inside DXVK's image.  Always the whole guest image at
     * the origin: the pass reads the guest sub-rectangle and never assumes the
     * producer image is exactly guest-sized. */
    uint32_t src_w;
    uint32_t src_h;

    unsigned filter;      /* PresentScaleFilter */
    int system_scale;     /* 1 = the compositor stretches the layer */
    int half_grid;        /* the half-resolution grid contract is active */
    int direct;           /* pass bypassed; DXVK presents into the real window */
    uint32_t generation;  /* bumped on every publication */
} Wc3DisplayPlan;

/* The single implementation of the scaling decision.
 *
 * `half_grid` comes from the launch setting, not from the ratio: a mode whose
 * ratio happens to be whole (800x360 on 2400x1080) is still handed to the
 * compositor.  Only the exact half of an even surface is the grid contract,
 * because that is the only case the grid mask is drawn for. */
static inline Wc3DisplayPlan wc3_display_plan_compute(uint32_t guest_w,
                                                      uint32_t guest_h,
                                                      uint32_t surface_w,
                                                      uint32_t surface_h,
                                                      int half_grid)
{
    Wc3DisplayPlan plan;
    plan.guest_w = guest_w;
    plan.guest_h = guest_h;
    plan.surface_w = surface_w;
    plan.surface_h = surface_h;
    plan.target_w = 0;
    plan.target_h = 0;
    plan.src_w = 0;
    plan.src_h = 0;
    plan.filter = PRESENT_SCALE_FILTER_NONE;
    plan.system_scale = 0;
    plan.half_grid = half_grid ? 1 : 0;
    /* No canvas means no pass: `direct` is the default for every shape that
     * does not filter, and the caller only ever clears it for a forced pass. */
    plan.direct = 1;
    plan.generation = 0;

    if (!guest_w || !guest_h || !surface_w || !surface_h) return plan;

    plan.src_w = guest_w;
    plan.src_h = guest_h;

    /* Half-resolution grid: the guest occupies exactly half of the surface on
     * both axes.  An odd surface cannot have an exact half, so it can never
     * land here and no rounding rule is needed. */
    if (half_grid && (surface_w & 1u) == 0u && (surface_h & 1u) == 0u &&
        guest_w == surface_w / 2u && guest_h == surface_h / 2u) {
        plan.target_w = surface_w;
        plan.target_h = surface_h;
        plan.filter = PRESENT_SCALE_FILTER_NEAREST;
        plan.system_scale = 0;
        plan.direct = 0;
        return plan;
    }

    /* General case: a 1:1 canvas at the game's own resolution.  Whatever the
     * compositor does with it is its business; the pass guarantees only that
     * the pixels it hands over are the guest pixels, unscaled and unfiltered. */
    plan.target_w = guest_w;
    plan.target_h = guest_h;
    plan.filter = PRESENT_SCALE_FILTER_NONE;
    plan.system_scale = (guest_w != surface_w || guest_h != surface_h) ? 1 : 0;
    plan.direct = 1;
    return plan;
}

/* Whether the frame can bypass the pass entirely.
 *
 * A needed pass exists for exactly one of two jobs: the 2x nearest blit of the
 * half-resolution grid, or a 1:1 copy into a guest-sized canvas that the
 * compositor then stretches.  Only the first needs the pass.  The second is
 * what the direct window does by itself, without a reader, a second swap chain
 * or a full-frame copy.  `force_pass` is the debug A/B lever.
 *
 * "Direct" here means "the pass is not involved", which is also true when the
 * two extents are equal.  The platform has a separate question ("should a
 * guest-sized direct producer be started?") that only matters when the pass
 * would otherwise be needed; see wc3_present_target_use_direct(). */
static inline int wc3_display_plan_direct(const Wc3DisplayPlan *plan,
                                          int force_pass)
{
    if (!plan) return 1;
    if (plan->target_w && plan->target_h && force_pass) return 0;
    return plan->filter != PRESENT_SCALE_FILTER_NEAREST;
}

#endif /* WC3_PLATFORM_ANDROID_DISPLAY_PLAN_H */

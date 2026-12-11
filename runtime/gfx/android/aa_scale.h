#ifndef WC3_GFX_ANDROID_AA_SCALE_H
#define WC3_GFX_ANDROID_AA_SCALE_H

#include <stdint.h>

/*
 * Integer ratio between the guest frame and the screen target for the fused AA
 * pass (K-5).
 *
 * The fused pass renders the filter's last pass at the screen target extent
 * and maps each fragment centre to a source texel with this ratio.  It is only
 * defined for whole-number ratios: at 2x it must reproduce the exact nearest
 * blit, and at 1:1 it must reproduce the plain copy bit for bit.  A fractional
 * relation has no such mapping, so it keeps the two-step path.
 *
 * Returns 1 and writes the two ratios on success, 0 when the pair cannot be
 * fused: a zero extent, a non-integer relation, or a ratio above the practical bound
 * (the bound is not a driver limit; it keeps a bogus display plan from asking
 * for an absurd target).  Pure arithmetic, compiled into the product and into
 * the T0 test so both read the same rule.
 */
static inline int wc3_aa_scale_ratio(uint32_t src_w, uint32_t src_h,
                                     uint32_t dst_w, uint32_t dst_h,
                                     uint32_t *sx, uint32_t *sy)
{
    if (!src_w || !src_h || !dst_w || !dst_h) return 0;
    if (dst_w % src_w || dst_h % src_h) return 0;
    const uint32_t x = dst_w / src_w;
    const uint32_t y = dst_h / src_h;
    if (x < 1 || y < 1 || x > 8 || y > 8) return 0;
    if (sx) *sx = x;
    if (sy) *sy = y;
    return 1;
}

#endif /* WC3_GFX_ANDROID_AA_SCALE_H */

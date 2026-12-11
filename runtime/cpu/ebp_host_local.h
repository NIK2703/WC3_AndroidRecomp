/* ebp_host_local.h - host-pointer access helpers for the ebp_host pass.
 *
 * The pass keeps the guest ebp in a local (gpr_local) and additionally keeps
 * one host pointer per function:
 *
 *     uint8_t *h_ebp = (uint8_t *)guest_host_ptr(ebp);
 *
 * Every guest access through ebp is then a single load/store with an
 * immediate offset instead of "form the 32-bit guest address, then index the
 * guest window":
 *
 *     rd32((ebp + 0xFFFFFFF8u))  ->  rd32_h(h_ebp, -8)
 *
 * The helpers are byte-identical to the cpu.h accessors except that the
 * address is (guest_host_base + ebp + off) instead of
 * (guest_host_base + (uint32_t)(ebp + off)).  The two are equal while
 * guest_host_base is 4 GiB aligned (WC3_GUEST_WINDOW default), which the
 * window bootstrap enforces; identity mode (base 0) is also exact.  The
 * arithmetic is done in uintptr_t, so `off` is a signed 32-bit frame
 * displacement.
 *
 * The host-side write hook is preserved for wr8/wr32: it needs the guest VA,
 * so those helpers take an extra argument.  It is a no-op in release, and
 * then the VA argument is dead and folded away.
 */
#ifndef WC3_EBP_HOST_LOCAL_H
#define WC3_EBP_HOST_LOCAL_H

#include <stdint.h>
#include <string.h>

#include "cpu.h"

static inline uint32_t rd8_h(const uint8_t *p, int32_t off)
{
    return *(const uint8_t *)(p + off);
}

static inline uint32_t rd16_h(const uint8_t *p, int32_t off)
{
    return *(const uint16_t *)(p + off);
}

static inline uint32_t rd32_h(const uint8_t *p, int32_t off)
{
    return *(const uint32_t *)(p + off);
}

static inline uint64_t rd64_h(const uint8_t *p, int32_t off)
{
    uint64_t v;
    memcpy(&v, p + off, 8);
    return v;
}

static inline float rdss_h(const uint8_t *p, int32_t off)
{
    float v;
    memcpy(&v, p + off, 4);
    return v;
}

static inline double rdsd_h(const uint8_t *p, int32_t off)
{
    double v;
    memcpy(&v, p + off, 8);
    return v;
}

static inline XMM rdxm_h(const uint8_t *p, int32_t off)
{
    XMM v;
    memcpy(&v, p + off, 16);
    return v;
}

static inline void wr8_h(uint8_t *p, int32_t off, uint32_t va, uint32_t v)
{
    WC3_WR32_HOOK(va, v);
    *(uint8_t *)(p + off) = (uint8_t)v;
}

static inline void wr16_h(uint8_t *p, int32_t off, uint32_t v)
{
    *(uint16_t *)(p + off) = (uint16_t)v;
}

static inline void wr32_h(uint8_t *p, int32_t off, uint32_t va, uint32_t v)
{
    WC3_WR32_HOOK(va, v);
    *(uint32_t *)(p + off) = v;
}

static inline void wr64_h(uint8_t *p, int32_t off, uint64_t v)
{
    memcpy(p + off, &v, 8);
}

static inline void wrss_h(uint8_t *p, int32_t off, float v)
{
    memcpy(p + off, &v, 4);
}

static inline void wrsd_h(uint8_t *p, int32_t off, double v)
{
    memcpy(p + off, &v, 8);
}

static inline void wrxm_h(uint8_t *p, int32_t off, XMM v)
{
    memcpy(p + off, &v, 16);
}

#endif /* WC3_EBP_HOST_LOCAL_H */

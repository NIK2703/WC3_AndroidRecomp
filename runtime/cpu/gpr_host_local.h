/* gpr_host_local.h - host-pointer access helpers for the gpr_host pass.
 *
 * gpr_host extends the ebp_host idea to the other guest GPRs.  gpr_local has
 * already turned eax/ebx/ecx/edx/esi/edi/ebp into uint32_t locals; this pass
 * keeps one host pointer per selected register:
 *
 *     uint8_t *h_eax = (uint8_t *)guest_host_ptr(eax);
 *
 * and rewrites direct constant-displacement accesses:
 *
 *     rd32((eax + 0x1c))            ->  rd32_h(h_eax, 0x1c)
 *     x87_ld_f32((esi + 0x8b8))     ->  x87_ld_f32_h(c, h_esi, 0x8b8)
 *     x87_st_f32(c, (edi + 0x4c), v) -> x87_st_f32_h(c, h_edi, 0x4c, v)
 *
 * The regular read/write helpers come from ebp_host_local.h.  The x87 helpers
 * below are the byte-identical m32/m64 operations with the host pointer
 * substituted for guest_host_ptr(a).  f80 and integer x87 stores stay in the
 * base form: they are rare on the hot path and keep this pass's surface small.
 *
 * Exactness is the same as ebp_host: while guest_host_base is 4 GiB aligned
 * (WC3_GUEST_WINDOW default), guest_host_base + reg + off equals
 * guest_host_base + (uint32_t)(reg + off); identity mode is exact.
 */
#ifndef WC3_GPR_HOST_LOCAL_H
#define WC3_GPR_HOST_LOCAL_H

#include <stdint.h>
#include <string.h>

#include "ebp_host_local.h"

static inline extFloat80_t x87_ld_f32_h(CPU *c, const uint8_t *p, int32_t off)
{
    wc3_f32 f;
    memcpy(&f.v, p + off, 4);
    x87_begin(c);
    extFloat80_t v = X87_F32_TO_EXTF80(c, f);
    x87_end(c);
    return v;
}

static inline extFloat80_t x87_ld_f64_h(CPU *c, const uint8_t *p, int32_t off)
{
    wc3_f64 f;
    memcpy(&f.v, p + off, 8);
    x87_begin(c);
    extFloat80_t v = X87_F64_TO_EXTF80(c, f);
    x87_end(c);
    return v;
}

static inline void x87_st_f32_h(CPU *c, uint8_t *p, int32_t off,
                                extFloat80_t v)
{
    x87_begin(c);
    const wc3_f32 f = X87_EXTF80_TO_F32(c, v);
    memcpy(p + off, &f.v, 4);
    x87_end(c);
}

static inline void x87_st_f64_h(CPU *c, uint8_t *p, int32_t off,
                                extFloat80_t v)
{
    x87_begin(c);
    const wc3_f64 f = X87_EXTF80_TO_F64(c, v);
    memcpy(p + off, &f.v, 8);
    x87_end(c);
}

#endif /* WC3_GPR_HOST_LOCAL_H */

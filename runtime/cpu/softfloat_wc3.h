/*
 * softfloat_wc3.h - SoftFloat scalar types without the NEON name collision.
 *
 * <arm_neon.h> defines float16_t/bfloat16_t/float32_t/float64_t as compiler
 * scalar types, while SoftFloat defines the same names as 16/32/64-bit
 * structs.  Both APIs are needed in TUs that include cpu.h and
 * cpu_mmx_neon.h.  Include NEON first, then rename SoftFloat's typedefs for
 * the duration of its header and expose explicit wc3_f* aliases.  The struct
 * layouts and the SoftFloat ABI are unchanged.
 */
#ifndef WC3_SOFTFLOAT_WC3_H
#define WC3_SOFTFLOAT_WC3_H

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#define float16_t wc3_sf_float16_t
#define bfloat16_t wc3_sf_bfloat16_t
#define float32_t wc3_sf_float32_t
#define float64_t wc3_sf_float64_t
#define float128_t wc3_sf_float128_t
#include "softfloat.h"
#undef float16_t
#undef bfloat16_t
#undef float32_t
#undef float64_t
#undef float128_t

typedef wc3_sf_float16_t   wc3_f16;
typedef wc3_sf_bfloat16_t  wc3_bf16;
typedef wc3_sf_float32_t   wc3_f32;
typedef wc3_sf_float64_t   wc3_f64;
typedef wc3_sf_float128_t  wc3_f128;

#endif

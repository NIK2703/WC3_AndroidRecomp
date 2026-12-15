/*
 * x87.h - exact 80-bit x87 model for the CPU-struct recompiler.
 *
 * This is the replacement for the old `double st[8]` model. The arithmetic
 * core is Berkeley SoftFloat's extF80 implementation; `tests/x87_softfloat_probe.c`
 * checks add/sub/mul/div/sqrt and the status flags against the host x87 over
 * random normal operands.
 *
 * The generated code calls only the helpers below. Keep that boundary: a raw
 * C `double` operation on an x87 register is a silent precision bug.
 *
 * Not yet exact, and deliberately marked here:
 *   - transcendental microcode (fsin/fcos/fpatan/fyl2x/f2xm1) uses the host
 *     `long double`; the x87 microcode is not correctly rounded, so these need
 *     a trace-based replacement before the final gate;
 *   - fprem/fprem1 use IEEE remainder rather than the x87 partial-remainder
 *     algorithm with C2;
 *   - fnstenv/fnsave save zero FIP/FDP unless a guest environment image
 *     supplied them; the lifter does not yet update the instruction pointers.
 * MMX now aliases the low 64 bits of the same physical st[] registers through
 * `mm_get`; there is no separate MMX array.
 */
#ifndef PCRECOMP_X87_H
#define PCRECOMP_X87_H

#ifndef LITTLEENDIAN
#define LITTLEENDIAN 1
#endif
#ifndef SOFTFLOAT_FAST_INT64
#define SOFTFLOAT_FAST_INT64 1
#endif
#ifndef THREAD_LOCAL
#define THREAD_LOCAL _Thread_local
#endif
#include "softfloat_wc3.h"
#include "softfloat_state.h"

/* WC3_SOFTFLOAT_CONTEXT: the x87 hot path passes CPU.sf_state to SoftFloat instead
 * of paying a TLS resolver per state access.  The generated context entry
 * points live in softfloat_ctx.h and are produced by
 * tools/lift/csrc_local/softfloat_context_gen.c.  With the option off this header keeps the
 * original SoftFloat ABI, so the legacy archive still builds. */
#ifndef WC3_SOFTFLOAT_CONTEXT
#define WC3_SOFTFLOAT_CONTEXT 0
#endif
#if WC3_SOFTFLOAT_CONTEXT
#include "softfloat_ctx.h"
#define X87_SF(c) (&(c)->sf_state)
#define X87_EXTF80_TO_F32(c, v) extF80_to_f32_ctx(X87_SF(c), (v))
#define X87_EXTF80_TO_F64(c, v) extF80_to_f64_ctx(X87_SF(c), (v))
#define X87_EXTF80_TO_F128(c, v) extF80_to_f128_ctx(X87_SF(c), (v))
#define X87_F128_TO_EXTF80(c, v) f128_to_extF80_ctx(X87_SF(c), (v))
#define X87_EXTF80_TO_I32(c, v, m, e) extF80_to_i32_ctx(X87_SF(c), (v), (m), (e))
#define X87_EXTF80_TO_I64(c, v, m, e) extF80_to_i64_ctx(X87_SF(c), (v), (m), (e))
#define X87_F32_TO_EXTF80(c, v) f32_to_extF80_ctx(X87_SF(c), (v))
#define X87_F64_TO_EXTF80(c, v) f64_to_extF80_ctx(X87_SF(c), (v))
#define X87_EXTF80_ADD(c, a, b) extF80_add_ctx(X87_SF(c), (a), (b))
#define X87_EXTF80_SUB(c, a, b) extF80_sub_ctx(X87_SF(c), (a), (b))
#define X87_EXTF80_MUL(c, a, b) extF80_mul_ctx(X87_SF(c), (a), (b))
#define X87_EXTF80_DIV(c, a, b) extF80_div_ctx(X87_SF(c), (a), (b))
#define X87_EXTF80_REM(c, a, b) extF80_rem_ctx(X87_SF(c), (a), (b))
#define X87_EXTF80_SQRT(c, v) extF80_sqrt_ctx(X87_SF(c), (v))
#define X87_EXTF80_ROUNDTOINT(c, v, m, e) \
    extF80_roundToInt_ctx(X87_SF(c), (v), (m), (e))
#define X87_SET_INVALID(c) ((c)->sf_state.exceptionFlags |= softfloat_flag_invalid)
#else
#define X87_EXTF80_TO_F32(c, v) extF80_to_f32((v))
#define X87_EXTF80_TO_F64(c, v) extF80_to_f64((v))
#define X87_EXTF80_TO_F128(c, v) extF80_to_f128((v))
#define X87_F128_TO_EXTF80(c, v) f128_to_extF80((v))
#define X87_F32_TO_EXTF80(c, v) f32_to_extF80((v))
#define X87_F64_TO_EXTF80(c, v) f64_to_extF80((v))
#define X87_EXTF80_TO_I32(c, v, m, e) extF80_to_i32((v), (m), (e))
#define X87_EXTF80_TO_I64(c, v, m, e) extF80_to_i64((v), (m), (e))
#define X87_EXTF80_ADD(c, a, b) extF80_add((a), (b))
#define X87_EXTF80_SUB(c, a, b) extF80_sub((a), (b))
#define X87_EXTF80_MUL(c, a, b) extF80_mul((a), (b))
#define X87_EXTF80_DIV(c, a, b) extF80_div((a), (b))
#define X87_EXTF80_REM(c, a, b) extF80_rem((a), (b))
#define X87_EXTF80_SQRT(c, v) extF80_sqrt((v))
#define X87_EXTF80_ROUNDTOINT(c, v, m, e) extF80_roundToInt((v), (m), (e))
#define X87_SET_INVALID(c) (softfloat_exceptionFlags |= softfloat_flag_invalid)
#endif
#include <math.h>

/* ---- constants ---------------------------------------------------------- */

static inline extFloat80_t x87_zero(void) {
    extFloat80_t v = { 0, 0 };
    return v;
}
static inline extFloat80_t x87_one(void) {
    extFloat80_t v = { UINT64_C(0x8000000000000000), 0x3FFF };
    return v;
}
static inline extFloat80_t x87_pi(void) {
    extFloat80_t v = { UINT64_C(0xC90FDAA22168C235), 0x4000 };
    return v;
}
static inline extFloat80_t x87_l2e(void) {
    extFloat80_t v = { UINT64_C(0xB8AA3B295C17F0BC), 0x3FFF };
    return v;
}
static inline extFloat80_t x87_l2t(void) {
    extFloat80_t v = { UINT64_C(0xD49A784BCD1B8AFE), 0x4000 };
    return v;
}
static inline extFloat80_t x87_lg2(void) {
    extFloat80_t v = { UINT64_C(0x9A209A84FBCFF799), 0x3FFD };
    return v;
}
static inline extFloat80_t x87_ln2(void) {
    extFloat80_t v = { UINT64_C(0xB17217F7D1CF79AC), 0x3FFE };
    return v;
}

static inline extFloat80_t x87_from_f64(CPU *c, double d) {
    wc3_f64 f;
    (void)c;
    memcpy(&f.v, &d, 8);
    return X87_F64_TO_EXTF80(c, f);
}
static inline extFloat80_t x87_from_i16(int16_t i) { return i32_to_extF80((int32_t)i); }
static inline extFloat80_t x87_from_i32(int32_t i) { return i32_to_extF80(i); }
static inline extFloat80_t x87_from_i64(int64_t i) { return i64_to_extF80(i); }

/* ---- classification ----------------------------------------------------- */

static inline int x87_is_zero(extFloat80_t v) {
    return ((v.signExp & 0x7FFF) == 0) && (v.signif == 0);
}
static inline int x87_is_denorm(extFloat80_t v) {
    /* Exp 0 with any non-zero significand is a denormal operand for the
     * hardware, including the pseudo-denormal encoding where bit 63 is set. */
    return ((v.signExp & 0x7FFF) == 0) && (v.signif != 0);
}
static inline extFloat80_t x87_canonical(extFloat80_t v) {
    /* SoftFloat rejects a pseudo-denormal (exp 0, integer bit 1).  The as-built
     * x87 model accepts that encoding as a denormal (x87_is_pseudo() returns 0
     * for exp 0), so shift it into the representable denormal form.  The
     * discarded low bit is below the real denormal resolution. */
    if (((v.signExp & 0x7FFF) == 0)
        && (v.signif & UINT64_C(0x8000000000000000)))
        v.signif >>= 1;
    return v;
}
/* Pseudo-denormals, unnormals and pseudo-NaNs are the encodings the x87 tag
 * word calls "special" and FXAM calls unsupported. They are not arithmetic
 * denormals and must not be normalised silently. */
static inline int x87_is_unnormal(extFloat80_t v) {
    uint16_t e = v.signExp & 0x7FFF;
    if (e == 0x7FFF) return 0;
    if (e == 0) return (v.signif != 0)
        && ((v.signif & UINT64_C(0x8000000000000000)) != 0);
    return (v.signif & UINT64_C(0x8000000000000000)) == 0;
}
/* Everything Intel calls an unsupported encoding: pseudo-denormal (exp 0,
 * integer bit 1), unnormal (exp != 0, integer bit 0) and pseudo-NaN/infinity
 * (exp 7FFF, integer bit 0). Arithmetic on these raises IE and DE and returns
 * the indefinite QNaN; loading one into ST only marks it "special". */
static inline int x87_is_pseudo(extFloat80_t v) {
    uint16_t e = v.signExp & 0x7FFF;
    if (e == 0x7FFF)
        return (v.signif & UINT64_C(0x8000000000000000)) == 0;
    if (e == 0)
        return 0;      /* pseudo-denormal: accepted as a denormal by x87 */
    return (v.signif & UINT64_C(0x8000000000000000)) == 0;
}
static inline int x87_is_inf(extFloat80_t v) {
    return ((v.signExp & 0x7FFF) == 0x7FFF)
        && (v.signif == UINT64_C(0x8000000000000000));
}
static inline int x87_is_nan(extFloat80_t v) {
    return ((v.signExp & 0x7FFF) == 0x7FFF)
        && ((v.signif & UINT64_C(0x7FFFFFFFFFFFFFFF)) != 0);
}
static inline int x87_is_snan(extFloat80_t v) {
    return x87_is_nan(v)
        && ((v.signif & UINT64_C(0x4000000000000000)) == 0)
        && ((v.signif & UINT64_C(0x3FFFFFFFFFFFFFFF)) != 0);
}

/* ---- control/status ----------------------------------------------------- */

#define X87_IE  0x0001u
#define X87_DE  0x0002u
#define X87_ZE  0x0004u
#define X87_OE  0x0008u
#define X87_UE  0x0010u
#define X87_PE  0x0020u
#define X87_SF  0x0040u
#define X87_C0  0x0100u
#define X87_C1  0x0200u
#define X87_C2  0x0400u
#define X87_C3  0x4000u

/* x87 control-word fields are two bits wide.  Tables keep the hot path
 * branch-free; the switch forms compiled to a chain or an indirect branch on
 * the ARM64 target. */
static const uint8_t x87_round_mode_table[4] = {
    softfloat_round_near_even,  /* 00 */
    softfloat_round_min,        /* 01 */
    softfloat_round_max,        /* 10 */
    softfloat_round_minMag      /* 11 */
};
static const uint8_t x87_precision_table[4] = {
    32,   /* 00: 24-bit significand (SoftFloat encoding 32) */
    80,   /* 01: reserved encoding, treated as 64-bit significand */
    64,   /* 10: 53-bit significand (SoftFloat encoding 64) */
    80    /* 11: reserved encoding, treated as 64-bit significand */
};
static inline uint8_t x87_round_mode(const CPU *c) {
    return x87_round_mode_table[(c->fpu_cw >> 10) & 3u];
}
static inline uint8_t x87_precision(const CPU *c) {
    return x87_precision_table[(c->fpu_cw >> 8) & 3u];
}
/* x87 status bits raised from the SoftFloat exception flags.  The five flags
 * are bits 0..4, so a 32-entry table replaces five tests and branches with one
 * load and one OR.  x87 has no bit for softfloat_flag_denormal. */
_Static_assert(softfloat_flag_inexact   == 0x01 &&
               softfloat_flag_underflow == 0x02 &&
               softfloat_flag_overflow  == 0x04 &&
               softfloat_flag_infinite  == 0x08 &&
               softfloat_flag_invalid   == 0x10,
               "x87 status table assumes the SoftFloat flag encoding");
static const uint8_t x87_status_from_flags[32] = {
    0x00, 0x20, 0x10, 0x30, 0x08, 0x28, 0x18, 0x38,
    0x04, 0x24, 0x14, 0x34, 0x0C, 0x2C, 0x1C, 0x3C,
    0x01, 0x21, 0x11, 0x31, 0x09, 0x29, 0x19, 0x39,
    0x05, 0x25, 0x15, 0x35, 0x0D, 0x2D, 0x1D, 0x3D
};
static inline void x87_set_top(CPU *c) {
    c->fpu_sw = (c->fpu_sw & ~0x3800u) | ((uint32_t)(c->fpu_top & 7) << 11);
}
static inline void x87_begin(CPU *c) {
    /* O-22 publication guard: the SoftFloat state is thread-local and is
     * usually already at the guest's current CW.  Skip a store only when it
     * would write the same value; this is bit-exact (no native FP replaces
     * SoftFloat) and leaves E4 as the final exactness gate. */
    const uint8_t mode = x87_round_mode(c);
    const uint8_t precision = x87_precision(c);
#if WC3_SOFTFLOAT_CONTEXT
    softfloat_state *sf = &c->sf_state;
    if (sf->roundingMode != mode)
        sf->roundingMode = mode;
    if (sf->extF80RoundingPrecision != precision)
        sf->extF80RoundingPrecision = precision;
    if (sf->exceptionFlags)
        sf->exceptionFlags = 0;
#else
    if (softfloat_roundingMode != mode)
        softfloat_roundingMode = mode;
    if (extF80_roundingPrecision != precision)
        extF80_roundingPrecision = precision;
    if (softfloat_exceptionFlags)
        softfloat_exceptionFlags = 0;
#endif
}
static inline void x87_end(CPU *c) {
#if WC3_SOFTFLOAT_CONTEXT
    uint_fast8_t f = c->sf_state.exceptionFlags & 0x1Fu;
    if (c->sf_state.exceptionFlags)
        c->sf_state.exceptionFlags = 0;
#else
    uint_fast8_t f = softfloat_exceptionFlags & 0x1Fu;
    if (softfloat_exceptionFlags)
        softfloat_exceptionFlags = 0;
#endif
    /* Most operations raise nothing.  Avoid touching the status word in that
     * case; the branch is exact and predictable. */
    if (f)
        c->fpu_sw |= x87_status_from_flags[f];
}
static inline void x87_denorm_check(CPU *c, extFloat80_t a) {
    if (x87_is_denorm(a)) c->fpu_sw |= 0x02;
}
static inline extFloat80_t x87_indefinite(void) {
    extFloat80_t v = { UINT64_C(0xC000000000000000), 0xFFFF };
    return v;
}
/* An unsupported operand poisons the operation before SoftFloat sees it:
 * SoftFloat would silently normalise an unnormal, which the hardware does
 * not do. The hardware raises IE|DE, leaves C1 alone for arithmetic, and
 * returns the indefinite QNaN. */
static inline int x87_unsupported(CPU *c, extFloat80_t v) {
    if (!x87_is_pseudo(v)) return 0;
    c->fpu_sw |= 0x01;      /* IE; the hardware does not also set DE here */
    return 1;
}
static inline void x87_stack_fault(CPU *c) {
    c->fpu_sw |= 0x41;             /* IE | SF */
    c->fpu_sw |= 0x0200;           /* C1 */
}
static inline void x87_raise_invalid(CPU *c) {
    c->fpu_sw |= 0x01;
}
/* True when SoftFloat has raised #IA in the current operation but x87_end()
 * has not published it yet. */
static inline int x87_sf_invalid_pending(const CPU *c) {
#if WC3_SOFTFLOAT_CONTEXT
    return (c->sf_state.exceptionFlags & softfloat_flag_invalid) != 0;
#else
    (void)c;
    return (softfloat_exceptionFlags & softfloat_flag_invalid) != 0;
#endif
}
static inline void x87_set_c(CPU *c, uint32_t c3, uint32_t c2, uint32_t c0) {
    c->fpu_sw = (c->fpu_sw & ~0x4700u)
              | (c3 ? 0x4000u : 0) | (c2 ? 0x0400u : 0) | (c0 ? 0x0100u : 0);
}
static inline void x87_fnclex(CPU *c) {
    c->fpu_sw &= ~0x003Fu;
#if WC3_SOFTFLOAT_CONTEXT
    c->sf_state.exceptionFlags = 0;
#else
    softfloat_exceptionFlags = 0;
#endif
}
/* FLDCW only changes the x87 control word.  The rounding and precision fields
 * are read by x87_begin() before the next arithmetic operation; the host FP
 * environment is not the x87 model and must not be changed here. */
static inline void x87_fldcw(CPU *c, uint32_t a) {
    c->fpu_cw = rd16(a);
}

/* ---- tag word ----------------------------------------------------------- */
/* Two bits per physical register: 0 valid, 1 zero, 2 special, 3 empty. */
static inline uint16_t x87_tag(const CPU *c, int p) {
    return (uint16_t)((c->fpu_tag >> (p * 2)) & 3u);
}
static inline void x87_set_tag(CPU *c, int p, uint16_t t) {
    c->fpu_tag = (uint16_t)((c->fpu_tag & ~(3u << (p * 2)))
                          | ((t & 3u) << (p * 2)));
}
static inline uint16_t x87_tag_for(extFloat80_t v) {
    if (x87_is_zero(v)) return 1;
    /* Denormals are valid, not special. Tag 2 is for NaN, infinity,
     * unnormal and pseudo-NaN/infinity encodings only. */
    if (x87_is_nan(v) || x87_is_inf(v) || x87_is_unnormal(v)
        || x87_is_pseudo(v))
        return 2;
    return 0;
}
/* Arithmetic writes the register value directly, so a cached tag can still say
 * "zero" after a nonzero result.  Tags only gate empty/valid and the saved tag
 * word; refresh them at the environment boundary, not in the hot path. */
static inline void x87_refresh_tags(CPU *c) {
    for (int p = 0; p < 8; p++)
        if (x87_tag(c, p) != 3)
            x87_set_tag(c, p, x87_tag_for(c->st[p]));
}

/* ---- stack -------------------------------------------------------------- */
static inline void fpush(CPU *c, extFloat80_t v) {
    int p = (c->fpu_top - 1) & 7;
    if (x87_tag(c, p) != 3) x87_stack_fault(c);   /* stack overflow */
    c->fpu_top = p;
    c->st[p] = v;
    x87_set_tag(c, p, x87_tag_for(v));
    x87_set_top(c);
}
static inline extFloat80_t fpop(CPU *c) {
    int p = c->fpu_top;
    extFloat80_t v = c->st[p];
    if (x87_tag(c, p) == 3) x87_stack_fault(c);   /* stack underflow */
    x87_set_tag(c, p, 3);
    c->fpu_top = (c->fpu_top + 1) & 7;
    x87_set_top(c);
    return v;
}
static inline extFloat80_t *fst(CPU *c, int i) {
    return &c->st[(c->fpu_top + i) & 7];
}
static inline void x87_fxch(CPU *c, int i) {
    int a = c->fpu_top, b = (c->fpu_top + i) & 7;
    extFloat80_t t = c->st[a];
    uint16_t tt = x87_tag(c, a);
    c->st[a] = c->st[b]; x87_set_tag(c, a, x87_tag(c, b));
    c->st[b] = t;        x87_set_tag(c, b, tt);
}
/* FST ST(i), ST(0): a register copy, unlike a memory store it does not
 * convert or raise, and the destination tag is copied from the source. */
static inline void x87_fst_reg(CPU *c, int i) {
    const int s = c->fpu_top;
    const int d = (c->fpu_top + i) & 7;
    c->st[d] = c->st[s];
    x87_set_tag(c, d, x87_tag(c, s));
}
static inline void x87_ffree(CPU *c, int i) {
    x87_set_tag(c, (c->fpu_top + i) & 7, 3);
}
static inline void x87_fdecstp(CPU *c) {
    c->fpu_top = (c->fpu_top - 1) & 7; x87_set_top(c);
}
static inline void x87_fincstp(CPU *c) {
    c->fpu_top = (c->fpu_top + 1) & 7; x87_set_top(c);
}
static inline void x87_fcmov(CPU *c, int cond, int i) {
    if (!cond) return;
    int s = (c->fpu_top + i) & 7;
    if (x87_tag(c, s) == 3) { x87_stack_fault(c); return; }
    c->st[c->fpu_top] = c->st[s];
    x87_set_tag(c, c->fpu_top, x87_tag(c, s));
}
static inline void x87_fchs(CPU *c) {
    (*fst(c, 0)).signExp ^= 0x8000;
}
static inline void x87_fabs(CPU *c) {
    (*fst(c, 0)).signExp &= 0x7FFF;
}

/* ---- memory loads/stores ------------------------------------------------ */
/* The generated corpus calls x87_ld_f32(a) inside a function that already has
 * `CPU *c`.  The macro supplies the owning context without changing the
 * lifted call site.  f32/f64 -> extF80 is state-free for normal values, but a
 * signaling NaN raises invalid; publishing that flag immediately is what makes
 * the load path exact.  The plain `x87_ld_f32(a)` form is never a function, so
 * a generated TU cannot silently drop the CPU argument. */
static inline extFloat80_t x87_ld_f32_ctx(CPU *c, uint32_t a) {
    wc3_f32 f; memcpy(&f.v, (void *)guest_host_ptr(a), 4);
    x87_begin(c);
    extFloat80_t v = X87_F32_TO_EXTF80(c, f);
    /* FLD of a signaling NaN raises invalid.  Publish it now: a following
     * arithmetic instruction calls x87_begin(), which clears pending flags,
     * and the converted QNaN would no longer raise it itself. */
    x87_end(c);
    return v;
}
static inline extFloat80_t x87_ld_f64_ctx(CPU *c, uint32_t a) {
    wc3_f64 f; memcpy(&f.v, (void *)guest_host_ptr(a), 8);
    x87_begin(c);
    extFloat80_t v = X87_F64_TO_EXTF80(c, f);
    x87_end(c);
    return v;
}
#define x87_ld_f32(a) x87_ld_f32_ctx(c, (a))
#define x87_ld_f64(a) x87_ld_f64_ctx(c, (a))
static inline extFloat80_t x87_ld_f80(uint32_t a) {
    extFloat80_t v;
    memcpy(&v.signif, (void *)guest_host_ptr(a), 8);
    memcpy(&v.signExp, (void *)guest_host_ptr(a + 8), 2);
    return v;
}
static inline extFloat80_t x87_ld_i16(uint32_t a) {
    int16_t i; memcpy(&i, (void *)guest_host_ptr(a), 2); return x87_from_i16(i);
}
static inline extFloat80_t x87_ld_i32(uint32_t a) {
    int32_t i; memcpy(&i, (void *)guest_host_ptr(a), 4); return x87_from_i32(i);
}
static inline extFloat80_t x87_ld_i64(uint32_t a) {
    int64_t i; memcpy(&i, (void *)guest_host_ptr(a), 8); return x87_from_i64(i);
}
static inline void x87_st_f32(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    wc3_f32 f = X87_EXTF80_TO_F32(c, v);
    memcpy((void *)guest_host_ptr(a), &f.v, 4);
    x87_end(c);
}
static inline void x87_st_f64(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    wc3_f64 f = X87_EXTF80_TO_F64(c, v);
    memcpy((void *)guest_host_ptr(a), &f.v, 8);
    x87_end(c);
}
static inline void x87_st_f80(uint32_t a, extFloat80_t v) {
    memcpy((void *)guest_host_ptr(a), &v.signif, 8);
    memcpy((void *)guest_host_ptr(a + 8), &v.signExp, 2);
}
static inline void x87_st_i16(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    int32_t i = X87_EXTF80_TO_I32(c, v, x87_round_mode(c), true);
    if (i < -32768 || i > 32767) { c->fpu_sw |= 0x01; i = (int16_t)0x8000; }
    int16_t o = (int16_t)i;
    memcpy((void *)guest_host_ptr(a), &o, 2);
    x87_end(c);
}
/* FISTTP (SSE3) always truncates toward zero, independent of the control
 * word. It is present in the war3.exe image and is kept out of the "unknown
 * x87" list even though the fixed Pentium 4 CPUID profile does not advertise
 * SSE3; unreachability still has to be proven by the trace harness. */
static inline void x87_st_i16_rz(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    int32_t i = X87_EXTF80_TO_I32(c, v, softfloat_round_minMag, true);
    if (i < -32768 || i > 32767) { c->fpu_sw |= 0x01; i = (int16_t)0x8000; }
    int16_t o = (int16_t)i;
    memcpy((void *)guest_host_ptr(a), &o, 2);
    x87_end(c);
}
static inline void x87_st_i32_rz(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    int32_t i = X87_EXTF80_TO_I32(c, v, softfloat_round_minMag, true);
    memcpy((void *)guest_host_ptr(a), &i, 4);
    x87_end(c);
}
static inline void x87_st_i64_rz(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    int64_t i = X87_EXTF80_TO_I64(c, v, softfloat_round_minMag, true);
    memcpy((void *)guest_host_ptr(a), &i, 8);
    x87_end(c);
}
static inline void x87_st_i32(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    int32_t i = X87_EXTF80_TO_I32(c, v, x87_round_mode(c), true);
    memcpy((void *)guest_host_ptr(a), &i, 4);
    x87_end(c);
}
static inline void x87_st_i64(CPU *c, uint32_t a, extFloat80_t v) {
    x87_begin(c);
    int64_t i = X87_EXTF80_TO_I64(c, v, x87_round_mode(c), true);
    memcpy((void *)guest_host_ptr(a), &i, 8);
    x87_end(c);
}

/* ---- packed BCD --------------------------------------------------------- */

/* 18 packed digits are an exact 60-bit integer, so both directions stay in
 * integer arithmetic and never pass through a host double. */
static inline extFloat80_t x87_ld_bcd(CPU *c, uint32_t a) {
    (void)c;
    uint8_t b[10];
    uint64_t n = 0;
    memcpy(b, (void *)guest_host_ptr(a), sizeof b);
    /* Invalid BCD digits have an undefined result; masking the nibbles is a
     * deterministic integer codec and, unlike IE, matches the no-exception
     * behaviour of the hardware. */
    for (int i = 17; i >= 0; i--) {
        const unsigned digit = (i & 1) ? (b[i >> 1] >> 4) : (b[i >> 1] & 0x0Fu);
        n = n * 10u + digit;
    }
    return x87_from_i64((b[9] & 0x80u) ? -(int64_t)n : (int64_t)n);
}
static inline void x87_bcd_indefinite(uint32_t a) {
    uint8_t b[10];
    memset(b, 0, sizeof b);
    b[7] = 0xC0u;                 /* invalid packed BCD: 00..00 C0 FF FF */
    b[8] = b[9] = 0xFFu;
    memcpy((void *)guest_host_ptr(a), b, sizeof b);
}
static inline void x87_st_bcd(CPU *c, uint32_t a, extFloat80_t v) {
    uint8_t b[10];
    uint64_t n;
    const uint64_t bcd_max = UINT64_C(999999999999999999);

    x87_begin(c);
    const int64_t i = X87_EXTF80_TO_I64(c, v, x87_round_mode(c), true);
    const int invalid = x87_sf_invalid_pending(c);
    x87_end(c);
    if (invalid || i > (int64_t)bcd_max || i < -(int64_t)bcd_max) {
        x87_raise_invalid(c);
        x87_bcd_indefinite(a);
        return;
    }
    n = (uint64_t)(i < 0 ? -i : i);
    for (int j = 0; j < 9; j++) {
        b[j] = (uint8_t)((n % 10u) | (((n / 10u) % 10u) << 4));
        n /= 100u;
    }
    b[9] = (uint8_t)(i < 0 ? 0x80u : 0u);
    memcpy((void *)guest_host_ptr(a), b, sizeof b);
}

/* ---- protected-mode environment (32-bit) --------------------------------
 *
 * FNSAVE/FRSTOR move the complete 108-byte image. FNSTENV/FLDENV move the
 * 28-byte environment only and do not touch the register stack.  The 32-bit
 * protected-mode image has two-byte control/status/tag words and a 32-bit
 * instruction/data pointer:
 *   +0 CW, +2 SW, +4 TAG, +6 FIP, +10 FCS, +12 FOP, +16 FDP, +20 FDS.
 * Register images follow the environment in ST(0)..ST(7) order.  FOP is not
 * tracked by the CPU model and is written as zero.
 */
static inline void x87_fnstenv(CPU *c, uint32_t a) {
    x87_refresh_tags(c);
    x87_set_top(c);
    wr16(a + 0,  c->fpu_cw);
    wr16(a + 2,  (uint16_t)c->fpu_sw);
    wr16(a + 4,  c->fpu_tag);
    wr32(a + 6,  c->fpu_ip);
    wr16(a + 10, c->fpu_cs);
    wr16(a + 12, 0);                 /* FOP */
    wr32(a + 16, c->fpu_dp);
    wr16(a + 20, c->fpu_ds);
}
static inline void x87_fnsave(CPU *c, uint32_t a) {
    x87_fnstenv(c, a);
    for (int i = 0; i < 8; i++)
        x87_st_f80(a + 28 + (uint32_t)i * 10, *fst(c, i));
    /* FNSAVE leaves the FPU in the FNINIT state. */
    cpu_x87_init(c);
}
static inline void x87_fldenv(CPU *c, uint32_t a) {
    c->fpu_cw  = rd16(a + 0);
    c->fpu_sw  = rd16(a + 2);
    c->fpu_top = (int)((c->fpu_sw >> 11) & 7u);
    c->fpu_tag = rd16(a + 4);
    c->fpu_ip  = rd32(a + 6);
    c->fpu_cs  = rd16(a + 10);
    c->fpu_dp  = rd32(a + 16);
    c->fpu_ds  = rd16(a + 20);
#if WC3_SOFTFLOAT_CONTEXT
    c->sf_state.exceptionFlags = 0;
#else
    softfloat_exceptionFlags = 0;
#endif
}
static inline void x87_frstor(CPU *c, uint32_t a) {
    x87_fldenv(c, a);
    for (int i = 0; i < 8; i++)
        *fst(c, i) = x87_ld_f80(a + 28 + (uint32_t)i * 10);
}

/* FXAM: C3 C2 C0 = 000 unsupported, 001 NaN, 010 normal, 011 infinity,
 * 100 zero, 101 empty, 110 denormal. C1 carries the sign. */
static inline void x87_fxam(CPU *c) {
    extFloat80_t v = *fst(c, 0);
    uint32_t sign = (v.signExp >> 15) & 1u;
    uint32_t c3 = 0, c2 = 0, c0 = 0;
    if (x87_tag(c, c->fpu_top) == 3) {
        c3 = 1; c2 = 0; c0 = 1;
        sign = 0;
    } else if (x87_is_zero(v)) {
        c3 = 1; c2 = 0; c0 = 0;
    } else if (x87_is_unnormal(v)) {
        c3 = 0; c2 = 0; c0 = 0;
    } else if (x87_is_nan(v)) {
        c3 = 0; c2 = 0; c0 = 1;
    } else if (x87_is_inf(v)) {
        c3 = 0; c2 = 1; c0 = 1;
    } else if (x87_is_denorm(v)) {
        c3 = 1; c2 = 1; c0 = 0;
    } else {
        c3 = 0; c2 = 1; c0 = 0;
    }
    x87_set_c(c, c3, c2, c0);
    c->fpu_sw = (c->fpu_sw & ~0x0200u) | (sign ? 0x0200u : 0);
}

/* ---- arithmetic --------------------------------------------------------- */
static inline extFloat80_t x87_prepare(CPU *c, extFloat80_t v) {
    if (x87_unsupported(c, v)) return v;
    x87_denorm_check(c, v);
    return x87_canonical(v);
}
/* NaN operands suppress the denormal-operand flag: hardware answers
 * QNaN+denormal with just the QNaN and status 0. */
static inline void x87_prepare_pair(CPU *c, extFloat80_t *a, extFloat80_t *b) {
    if (x87_is_nan(*a) || x87_is_nan(*b)) return;
    *a = x87_prepare(c, *a); *b = x87_prepare(c, *b);
}
static inline extFloat80_t x87_add(CPU *c, extFloat80_t a, extFloat80_t b) {
    if (x87_unsupported(c, a) || x87_unsupported(c, b)) return x87_indefinite();
    x87_prepare_pair(c, &a, &b);
    x87_begin(c); a = X87_EXTF80_ADD(c, a, b); x87_end(c); return a;
}
static inline extFloat80_t x87_sub(CPU *c, extFloat80_t a, extFloat80_t b) {
    if (x87_unsupported(c, a) || x87_unsupported(c, b)) return x87_indefinite();
    x87_prepare_pair(c, &a, &b);
    x87_begin(c); a = X87_EXTF80_SUB(c, a, b); x87_end(c); return a;
}
static inline extFloat80_t x87_mul(CPU *c, extFloat80_t a, extFloat80_t b) {
    if (x87_unsupported(c, a) || x87_unsupported(c, b)) return x87_indefinite();
    x87_prepare_pair(c, &a, &b);
    x87_begin(c); a = X87_EXTF80_MUL(c, a, b); x87_end(c); return a;
}
static inline extFloat80_t x87_div(CPU *c, extFloat80_t a, extFloat80_t b) {
    if (x87_unsupported(c, a) || x87_unsupported(c, b)) return x87_indefinite();
    /* Divide-by-zero takes precedence: hardware reports ZE and does not also
     * report a denormal-operand exception for the numerator. */
    if (!x87_is_nan(a) && !x87_is_nan(b) && !x87_is_zero(b))
        x87_prepare_pair(c, &a, &b);
    x87_begin(c); a = X87_EXTF80_DIV(c, a, b); x87_end(c); return a;
}
static inline extFloat80_t x87_sqrt(CPU *c, extFloat80_t a) {
    if (x87_unsupported(c, a)) return x87_indefinite();
    /* Invalid (negative) sqrt does not also set DE for a negative denormal. */
    if (!x87_is_nan(a) && !(a.signExp & 0x8000))
        a = x87_prepare(c, a);
    x87_begin(c); a = X87_EXTF80_SQRT(c, a); x87_end(c); return a;
}
static inline extFloat80_t x87_roundint(CPU *c, extFloat80_t a) {
    if (x87_unsupported(c, a)) return x87_indefinite();
    if (!x87_is_nan(a)) a = x87_prepare(c, a);
    x87_begin(c); a = X87_EXTF80_ROUNDTOINT(c, a, x87_round_mode(c), true);
    x87_end(c); return a;
}

/* x87 fprem/fprem1. This is the IEEE remainder approximation for now; the
 * x87 C2 quotient-bit semantics are not modelled. No Warcraft III game.dll
 * x87 instruction is in this set; Mss32 has six, tracked for the audio gate. */
static inline extFloat80_t x87_fprem(CPU *c, extFloat80_t a, extFloat80_t b) {
    if (x87_unsupported(c, a) || x87_unsupported(c, b)) return x87_indefinite();
    a = x87_prepare(c, a); b = x87_prepare(c, b);
    c->fpu_sw &= ~X87_C2;
    x87_begin(c); a = X87_EXTF80_REM(c, a, b); x87_end(c); return a;
}
/* FPREM1 is the IEEE remainder form.  The quotient-bit (C2) partial-remainder
 * loop is still the documented gap above; the arithmetic itself is SoftFloat's
 * exact extended-precision remainder, not a host double approximation. */
static inline extFloat80_t x87_fprem1(CPU *c, extFloat80_t a, extFloat80_t b) {
    return x87_fprem(c, a, b);
}

/* ---- comparison --------------------------------------------------------- */
static inline void x87_compare(CPU *c, extFloat80_t a, extFloat80_t b,
                               int signaling) {
    x87_begin(c);
    c->fpu_sw &= ~0x0200u;             /* C1 is cleared by FCOM/FUCOM */
    int an = x87_is_nan(a), bn = x87_is_nan(b);
    if (an || bn) {
        /* fcom raises invalid for any NaN; fucom only for an SNaN. */
        if (signaling || x87_is_snan(a) || x87_is_snan(b))
            X87_SET_INVALID(c);
        x87_set_c(c, 1, 1, 1);
    } else if (extF80_lt(a, b)) {
        x87_set_c(c, 0, 0, 1);
    } else if (extF80_eq(a, b)) {
        x87_set_c(c, 1, 0, 0);
    } else {
        x87_set_c(c, 0, 0, 0);
    }
    x87_end(c);
}
static inline void x87_compare_eflags(CPU *c, extFloat80_t a, extFloat80_t b,
                                      int signaling) {
    x87_begin(c);
    c->fpu_sw &= ~0x0200u;             /* FCOMI clears C1 */
    int an = x87_is_nan(a), bn = x87_is_nan(b);
    if (an || bn) {
        if (signaling || x87_is_snan(a) || x87_is_snan(b))
            X87_SET_INVALID(c);
        c->zf = c->pf = c->cf = 1;
    } else if (extF80_lt(a, b)) {
        c->zf = 0; c->pf = 0; c->cf = 1;
    } else if (extF80_eq(a, b)) {
        c->zf = 1; c->pf = 0; c->cf = 0;
    } else {
        c->zf = 0; c->pf = 0; c->cf = 0;
    }
    c->of = c->sf = c->af = 0;
    x87_end(c);
}

/* ---- integer/exponent helpers ------------------------------------------ */
static inline long double x87_to_ld(CPU *c, extFloat80_t v);
static inline extFloat80_t x87_pow2(int e) {
    extFloat80_t v = { UINT64_C(0x8000000000000000), 0 };
    /* `e` can be INT32_MIN/INT32_MAX for an extreme FSCALE exponent, so widen
     * before adding 16383; the previous int arithmetic overflowed there. */
    const int64_t x = (int64_t)e + 16383;
    if (x <= 0) {
        /* Subnormal power of two; shift the explicit integer bit.  At
         * x == -63 the shift would be 64 (undefined); that value is half the
         * smallest denormal and rounds to zero here. */
        if (x < -62) { v.signif = 0; v.signExp = 0; return v; }
        v.signif = UINT64_C(0x8000000000000000) >> (1 - x);
        v.signExp = 0;
        return v;
    }
    if (x >= 0x7FFF) {
        v.signif = UINT64_C(0x8000000000000000);
        v.signExp = 0x7FFF;
        return v;
    }
    v.signExp = (uint16_t)x;
    return v;
}
static inline void x87_fscale(CPU *c) {
    const extFloat80_t x0 = *fst(c, 0);
    const extFloat80_t y = *fst(c, 1);
    const extFloat80_t pos_inf  = { UINT64_C(0x8000000000000000), 0x7FFF };
    const extFloat80_t neg_inf  = { UINT64_C(0x8000000000000000), 0xFFFF };
    const extFloat80_t neg_zero = { 0, 0x8000 };

    /* Unsupported encodings in either source are #IA and return the
     * indefinite QNaN before any NaN/infinity classification. */
    if (x87_unsupported(c, x0) || x87_unsupported(c, y)) {
        *fst(c, 0) = x87_indefinite();
        c->fpu_sw &= ~X87_C1;
        return;
    }
    /* A NaN exponent is propagated and quieted.  An SNaN in either operand
     * raises invalid; a QNaN exponent leaves the significand's flags alone. */
    if (x87_is_nan(y)) {
        const int x_snan = x87_is_snan(x0);
        extFloat80_t q = x87_mul(c, y, x87_one());
        if (x_snan) x87_raise_invalid(c);
        *fst(c, 0) = q;
        c->fpu_sw &= ~X87_C1;
        return;
    }
    /* A NaN significand passes through (quieted if signaling). */
    if (x87_is_nan(x0)) {
        *fst(c, 0) = x87_mul(c, x0, x87_one());
        c->fpu_sw &= ~X87_C1;
        return;
    }
    /* Infinite exponent: the SDM result table is not the plain 2^e product.
     * -inf gives +-0, except for an infinite significand, which is #IA;
     * +inf gives +-inf, except for a zero significand, which is #IA. */
    if (x87_is_inf(y)) {
        if (y.signExp & 0x8000) {
            if (x87_is_inf(x0)) {
                x87_raise_invalid(c);
                *fst(c, 0) = x87_indefinite();
            } else {
                *fst(c, 0) = (x0.signExp & 0x8000) ? neg_zero : x87_zero();
            }
        } else if (x87_is_zero(x0)) {
            x87_raise_invalid(c);
            *fst(c, 0) = x87_indefinite();
        } else {
            *fst(c, 0) = (x0.signExp & 0x8000) ? neg_inf : pos_inf;
        }
        c->fpu_sw &= ~X87_C1;
        return;
    }
    /* With a finite exponent, a zero or infinity significand is unchanged.
     * This also avoids forming an infinite/zero internal factor for extreme
     * exponents, where inf*0 would wrongly raise invalid. */
    if (x87_is_zero(x0) || x87_is_inf(x0)) {
        *fst(c, 0) = x0;
        c->fpu_sw &= ~X87_C1;
        return;
    }
    /* Truncate the finite exponent toward zero.  The exponent conversion's
     * own inexact/invalid flags belong to the internal integer step, not to
     * the x87 operation, so they are not published. */
    const long double yd = x87_to_ld(c, y);
    int e;
    if (yd >= 2147483647.0L) e = INT32_MAX;
    else if (yd <= -2147483648.0L) e = INT32_MIN;
    else e = (int)yd;
    /* The only denormal classification is the significand.  The exponent is
     * an integer field and a denormal exponent does not raise #D. */
    extFloat80_t x = x87_prepare(c, x0);
    const extFloat80_t p = x87_pow2(e);
    x87_begin(c);
    /* FSCALE changes the exponent only; it must not round the significand to
     * the CW precision.  The x87 sets extended precision for the scaling
     * operation itself (QEMU fscale precision fix). */
#if WC3_SOFTFLOAT_CONTEXT
    c->sf_state.extF80RoundingPrecision = 80;
#else
    extF80_roundingPrecision = 80;
#endif
    x = X87_EXTF80_MUL(c, x, p);
    x87_end(c);
    *fst(c, 0) = x;
    c->fpu_sw &= ~X87_C1;
}
static inline extFloat80_t x87_neg_inf(void) {
    extFloat80_t v = { UINT64_C(0x8000000000000000), 0xFFFF };
    return v;
}
static inline void x87_fxtract(CPU *c) {
    extFloat80_t x = *fst(c, 0);
    int e;
    extFloat80_t m;
    /* FXTRACT raises #IA for an unnormal or pseudo-NaN/infinity encoding and
     * returns the indefinite QNaN.  A pseudo-denormal follows the as-built
     * model and is handled by the denormal branch below. */
    if (x87_unsupported(c, x)) {
        *fst(c, 0) = x87_indefinite();
        fpush(c, x87_indefinite());
        return;
    }
    if (x87_is_zero(x)) {
        /* FXTRACT of +-0 reports divide-by-zero and stores -inf as the
         * exponent; the significand keeps the source sign (Intel SDM Vol. 2A,
         * FXTRACT). */
        c->fpu_sw |= X87_ZE;
        *fst(c, 0) = x87_neg_inf();
        fpush(c, x);
    } else if (x87_is_nan(x)) {
        if (x87_is_snan(x)) x = x87_mul(c, x, x87_one());
        *fst(c, 0) = x;
        fpush(c, x);
    } else if (x87_is_inf(x)) {
        /* Infinity has no #IA: ST(0) keeps the signed infinity, ST(1) is
         * +inf (the extracted exponent). */
        const extFloat80_t inf = { UINT64_C(0x8000000000000000), 0x7FFF };
        *fst(c, 0) = inf;
        fpush(c, x);
    } else if (x87_is_denorm(x)) {
        uint64_t sig = x.signif;
        int sh = 0;
        x87_denorm_check(c, x);
        while (!(sig & UINT64_C(0x8000000000000000))) { sig <<= 1; sh++; }
        e = 1 - 16383 - sh;
        m.signif = sig;
        m.signExp = (uint16_t)((x.signExp & 0x8000) | 0x3FFF);
        *fst(c, 0) = x87_from_i32(e);
        fpush(c, m);
    } else {
        e = (x.signExp & 0x7FFF) - 16383;
        m.signif = x.signif;
        m.signExp = (uint16_t)((x.signExp & 0x8000) | 0x3FFF);
        *fst(c, 0) = x87_from_i32(e);
        fpush(c, m);
    }
}

/* ---- host long double bridge (transcendentals only) --------------------- */
static inline long double x87_to_ld(CPU *c, extFloat80_t v) {
    (void)c;
#if defined(__SIZEOF_LONG_DOUBLE__) && (__SIZEOF_LONG_DOUBLE__ == 16) \
    && defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 113)
    wc3_f128 f = X87_EXTF80_TO_F128(c, v);
    long double d;
    memcpy(&d, f.v, sizeof d);
    return d;
#else
    long double d;
    memcpy(&d, &v, 10);
    return d;
#endif
}
static inline extFloat80_t x87_from_ld(CPU *c, long double d) {
    (void)c;
#if defined(__SIZEOF_LONG_DOUBLE__) && (__SIZEOF_LONG_DOUBLE__ == 16) \
    && defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 113)
    wc3_f128 f;
    memcpy(f.v, &d, sizeof d);
    return X87_F128_TO_EXTF80(c, f);
#else
    extFloat80_t v;
    memcpy(&v, &d, 10);
    return v;
#endif
}

/* Transcendentals: host long-double placeholders.  game.dll and the Miles
 * plug-ins do reach these, so their flags and rounding remain an exactness gap
 * (O-58); the f128 conversion itself uses the owning CPU state.  Each wrapper
 * still opens an x87 instruction boundary so the final f128 -> extF80
 * rounding uses the guest RC and SNaN invalid is published. */
static inline extFloat80_t x87_f2xm1(CPU *c, extFloat80_t x) {
    x87_begin(c);
    const extFloat80_t z =
        x87_from_ld(c, powl(2.0L, x87_to_ld(c, x)) - 1.0L);
    x87_end(c);
    return z;
}
static inline extFloat80_t x87_fsin(CPU *c, extFloat80_t x) {
    x87_begin(c);
    const extFloat80_t z = x87_from_ld(c, sinl(x87_to_ld(c, x)));
    x87_end(c);
    return z;
}
static inline extFloat80_t x87_fcos(CPU *c, extFloat80_t x) {
    x87_begin(c);
    const extFloat80_t z = x87_from_ld(c, cosl(x87_to_ld(c, x)));
    x87_end(c);
    return z;
}
static inline extFloat80_t x87_fptan(CPU *c, extFloat80_t x) {
    x87_begin(c);
    const extFloat80_t z = x87_from_ld(c, tanl(x87_to_ld(c, x)));
    x87_end(c);
    return z;
}
static inline extFloat80_t x87_fpatan(CPU *c, extFloat80_t y, extFloat80_t x) {
    x87_begin(c);
    const extFloat80_t z =
        x87_from_ld(c, atan2l(x87_to_ld(c, y), x87_to_ld(c, x)));
    x87_end(c);
    return z;
}
static inline extFloat80_t x87_fyl2x(CPU *c, extFloat80_t x, extFloat80_t y) {
    x87_begin(c);
    const extFloat80_t z =
        x87_from_ld(c, x87_to_ld(c, y) * log2l(x87_to_ld(c, x)));
    x87_end(c);
    return z;
}
static inline extFloat80_t x87_fyl2xp1(CPU *c, extFloat80_t x, extFloat80_t y) {
    x87_begin(c);
    const extFloat80_t z =
        x87_from_ld(c, x87_to_ld(c, y) * log2l(x87_to_ld(c, x) + 1.0L));
    x87_end(c);
    return z;
}

/* ---- reset -------------------------------------------------------------- */

/* SSE is not controlled by the x87 control word; keep the host FPCR flush
 * modes clear for the guest thread, but do not copy the x87 rounding mode into
 * it.  SoftFloat owns x87 rounding explicitly. */
#if defined(__aarch64__)
static inline void x87_clear_ftz(void) {
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr &= ~((UINT64_C(1) << 24) | (UINT64_C(1) << 25)); /* FZ, DN */
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
}
#else
static inline void x87_clear_ftz(void) { }
#endif

/* Shared FNINIT/FNSAVE reset.  cpu_x87_init() and cpu_x87_init_thread() in
 * cpu.h select the architectural and Windows default control words. */
static inline void x87_init(CPU *c, uint16_t cw) {
    memset(c->st, 0, sizeof c->st);
    c->fpu_top = 0;
    c->fpu_cw = cw;
    c->fpu_tag = 0xFFFFu;
    c->fpu_sw = 0;
    c->fpu_ip = c->fpu_dp = 0;
    c->fpu_cs = c->fpu_ds = 0;
#if WC3_SOFTFLOAT_CONTEXT
    c->sf_state.roundingMode = x87_round_mode(c);
    c->sf_state.detectTininess = softfloat_tininess_afterRounding;
    c->sf_state.extF80RoundingPrecision = x87_precision(c);
    c->sf_state.exceptionFlags = 0;
#else
    softfloat_detectTininess = softfloat_tininess_afterRounding;
    softfloat_roundingMode = x87_round_mode(c);
    extF80_roundingPrecision = x87_precision(c);
    softfloat_exceptionFlags = 0;
#endif
    x87_clear_ftz();
    x87_begin(c);
    x87_end(c);
}

#endif /* PCRECOMP_X87_H */

/* cpu_helpers_test.c - host-runnable checks for the flag-affecting helpers.
 *
 * tests/cpu_selftest.c covers x87 and TIB state as well, but its memory
 * operands assume a 32-bit host pointer.  This file keeps the integer helpers
 * checked in a test that runs unchanged on a 64-bit host.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"

static int fails;

static void eq(const char *what, uint32_t got, uint32_t want)
{
    if (got != want) {
        printf("FAIL %-28s got 0x%08X want 0x%08X\n", what, got, want);
        fails++;
    }
}

static void eq_mem(const char *what, const void *got, const void *want,
                   size_t n)
{
    if (memcmp(got, want, n) != 0) {
        printf("FAIL %-28s byte mismatch\n", what);
        fails++;
    }
}

static void eqf_bits(const char *what, float got, float want)
{
    uint32_t g, w;
    memcpy(&g, &got, sizeof g);
    memcpy(&w, &want, sizeof w);
    if (g != w) {
        printf("FAIL %-28s got 0x%08X want 0x%08X\n", what, g, w);
        fails++;
    }
}

static void check_mask_flags(const char *what, const CPU *init,
                             const CPU *full, const CPU *part, uint32_t mask)
{
    static const uint32_t bits[6] = {
        WC3_FLAG_CF, WC3_FLAG_ZF, WC3_FLAG_SF,
        WC3_FLAG_OF, WC3_FLAG_AF, WC3_FLAG_PF
    };
    static const char *const names[6] = {
        "cf", "zf", "sf", "of", "af", "pf"
    };
    const uint32_t fv[6] = {
        full->cf, full->zf, full->sf, full->of, full->af, full->pf
    };
    const uint32_t iv[6] = {
        init->cf, init->zf, init->sf, init->of, init->af, init->pf
    };
    const uint32_t pv[6] = {
        part->cf, part->zf, part->sf, part->of, part->af, part->pf
    };
    for (int i = 0; i < 6; i++) {
        uint32_t want = (mask & bits[i]) ? fv[i] : iv[i];
        if (pv[i] != want) {
            printf("FAIL %-20s mask 0x%02X flag %s got %u want %u\n",
                   what, mask, names[i], pv[i], want);
            fails++;
        }
    }
}

int main(void)
{
    CPU c = {0};
    cpu_x87_init(&c);

    /* bsf/bsr: the operand width masks the source before the scan. */
    eq("bsf 0x12345678", op_bsf(&c, 0u, 0x12345678u, 4), 3u);
    eq("bsr 0x12345678", op_bsr(&c, 0u, 0x12345678u, 4), 28u);
    eq("bsf top bit", op_bsf(&c, 0u, 1u << 31, 4), 31u);
    eq("bsr top bit", op_bsr(&c, 0u, 1u << 31, 4), 31u);
    eq("bsf 16-bit bit 8", op_bsf(&c, 0u, 0x0100u, 2), 8u);
    eq("bsr 16-bit bit 15", op_bsr(&c, 0u, 0x8000u, 2), 15u);
    eq("bsf sets ZF on zero", (op_bsf(&c, 0xDEADu, 0u, 4), c.zf), 1u);
    eq("bsf leaves dst on zero", op_bsf(&c, 0xDEADu, 0u, 4), 0xDEADu);
    eq("bsr sets ZF on zero", (op_bsr(&c, 0xDEADu, 0u, 4), c.zf), 1u);
    eq("bsr leaves dst on zero", op_bsr(&c, 0xDEADu, 0u, 4), 0xDEADu);
    eq("bsf 8-bit ignores bit 8",
       (op_bsf(&c, 0xDEADu, 0x0100u, 1), c.zf), 1u);

    /* rcl/rcr: 32-bit count masking plus the 8/16-bit width modulo. */
    c.cf = 0; eq("rcl 80000001,1", op_rcl(&c, 0x80000001u, 1, 4), 2u);
    eq("rcl 80000001,1 -> CF", c.cf, 1u);
    c.cf = 0; eq("rcl 80000001,33", op_rcl(&c, 0x80000001u, 33, 4), 2u);
    eq("rcl 80000001,33 -> CF", c.cf, 1u);
    c.cf = 1; eq("rcl by 32 is identity", op_rcl(&c, 0x12345678u, 32, 4),
                 0x12345678u);
    eq("rcl by 32 keeps CF", c.cf, 1u);
    c.cf = 1; (void)op_rcl(&c, 0x12345678u, 0, 4);
    eq("rcl by 0 keeps CF", c.cf, 1u);
    c.cf = 0; eq("rcl al 81,8", op_rcl(&c, 0x81u, 8, 1), 0x40u);
    eq("rcl al 81,8 -> CF", c.cf, 1u);
    c.cf = 0; eq("rcl ax 8001,16", op_rcl(&c, 0x8001u, 16, 2), 0x4000u);
    eq("rcl ax 8001,16 -> CF", c.cf, 1u);
    c.cf = 0; eq("rcl al 81,17", op_rcl(&c, 0x81u, 17, 1), 0x40u);

    c.cf = 1; eq("rcr 80000001,1", op_rcr(&c, 0x80000001u, 1, 4),
                 0xC0000000u);
    eq("rcr 80000001,1 -> CF", c.cf, 1u);
    c.cf = 1; eq("rcr 80000001,33", op_rcr(&c, 0x80000001u, 33, 4),
                 0xC0000000u);
    eq("rcr 80000001,33 -> CF", c.cf, 1u);
    c.cf = 1; eq("rcr by 32 is identity", op_rcr(&c, 0x12345678u, 32, 4),
                 0x12345678u);
    eq("rcr by 32 keeps CF", c.cf, 1u);
    c.cf = 1; (void)op_rcr(&c, 0x12345678u, 0, 4);
    eq("rcr by 0 keeps CF", c.cf, 1u);
    c.cf = 1; eq("rcr al 01,8", op_rcr(&c, 0x01u, 8, 1), 0x03u);
    eq("rcr al 01,8 -> CF", c.cf, 0u);
    c.cf = 0; eq("rcr al 80,8", op_rcr(&c, 0x80u, 8, 1), 0x00u);
    eq("rcr al 80,8 -> CF", c.cf, 1u);

    /* A.24: the flagless forms must produce the same destination value, and
     * must leave the flag fields untouched. */
    {
        static const uint32_t vals[] = {0u, 1u, 0x80000000u, 0x12345678u, 0xFFFFFFFFu};
        static const uint32_t cnts[] = {0u, 1u, 7u, 8u, 9u, 15u, 16u, 17u, 31u, 32u};
        for (int sz = 1; sz <= 4; sz++) {
            for (unsigned vi = 0; vi < sizeof vals / sizeof vals[0]; vi++) {
                for (unsigned ci = 0; ci < sizeof cnts / sizeof cnts[0]; ci++) {
                    uint32_t d = vals[vi], s = vals[(vi + 2) % 5], cnt = cnts[ci];
                    CPU a = c, b = c;
                    a.cf = b.cf = 1; a.zf = b.zf = 1; a.sf = b.sf = 1; a.pf = b.pf = 1;
                    eq("shld_nf result", op_shld_nf(d, s, cnt, sz),
                       op_shld(&a, d, s, cnt, sz));
                    eq("shld_nf leaves flags", (b.zf << 2) | (b.sf << 1) | b.pf, 0x7u);
                    eq("shrd_nf result", op_shrd_nf(d, s, cnt, sz),
                       op_shrd(&a, d, s, cnt, sz));
                    a = c; b = c; a.cf = b.cf = 1;
                    eq("rcl_nf result", op_rcl_nf(&b, d, cnt, sz),
                       op_rcl(&a, d, cnt, sz));
                    eq("rcl_nf keeps CF", b.cf, 1u);
                    a = c; b = c; a.cf = b.cf = 1;
                    eq("rcr_nf result", op_rcr_nf(&b, d, cnt, sz),
                       op_rcr(&a, d, cnt, sz));
                    eq("rcr_nf keeps CF", b.cf, 1u);
                }
                CPU a = c;
                eq("bsf_nf result", op_bsf_nf(vals[vi], vals[vi] | 1u, 4),
                   op_bsf(&a, vals[vi], vals[vi] | 1u, 4));
                eq("bsr_nf result", op_bsr_nf(vals[vi], vals[vi] | 1u, 4),
                   op_bsr(&a, vals[vi], vals[vi] | 1u, 4));
                eq("bittest_nf result", op_bittest_nf(vals[vi], 5, 4, 1),
                   op_bittest(&a, vals[vi], 5, 4, 1));
            }
        }
    }

    /* The CPUID profile is part of the frozen ABI.  The corpus uses exactly
     * one post-SSE2 instruction (PMULLD), and game.dll gates its packed
     * integer paths on the SSE4.2 bit, so that bit and the SSE4.1 bit it
     * implies must be set; everything the lifter cannot lower stays clear. */
    {
        CPU cp;
        memset(&cp, 0, sizeof cp);
        cp.eax = 0; do_cpuid(&cp);
        eq("cpuid max basic leaf", cp.eax, 1u);
        eq("cpuid vendor ebx", cp.ebx, PCRECOMP_CPUID_VENDOR_EBX);
        eq("cpuid vendor edx", cp.edx, PCRECOMP_CPUID_VENDOR_EDX);
        eq("cpuid vendor ecx", cp.ecx, PCRECOMP_CPUID_VENDOR_ECX);

        cp.eax = 1; do_cpuid(&cp);
        eq("cpuid family/model/stepping", cp.eax, 0x00000F27u);
        eq("cpuid leaf1 edx", cp.edx, 0x078BB9FFu);
        eq("cpuid sse4.1", (cp.ecx >> 19) & 1u, 1u);
        eq("cpuid sse4.2", (cp.ecx >> 20) & 1u, 1u);
        eq("cpuid no sse3", cp.ecx & 1u, 0u);
        eq("cpuid no ssse3", (cp.ecx >> 9) & 1u, 0u);
        eq("cpuid no popcnt", (cp.ecx >> 23) & 1u, 0u);
        eq("cpuid no avx", (cp.ecx >> 28) & 1u, 0u);
    }

    /* C.4.2: the packed integer helpers are the same code path the generated
     * corpus now calls.  On this host they exercise the scalar fallback; the
     * NEON implementations are covered by the Android self-test/device run. */
    {
        XMM a, b;

        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        a.u8[0] = 0xFFu; a.u8[1] = 0x01u;
        b.u8[0] = 0x02u; b.u8[1] = 0xFFu;
        sse_paddb(&a, &b);
        eq("paddb wraps", (uint32_t)a.u8[0] | ((uint32_t)a.u8[1] << 8), 0x0001u);

        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        a.i8[0] = 0x7F; a.i8[1] = (int8_t)0x80;
        b.i8[0] = 1; b.i8[1] = -1;
        sse_paddsb(&a, &b);
        eq("paddsb saturates", (uint32_t)(uint8_t)a.i8[0] |
                            ((uint32_t)(uint8_t)a.i8[1] << 8), 0x807Fu);

        for (int i = 0; i < 8; i++) { a.i16[i] = (int16_t)(i + 1); b.i16[i] = (int16_t)(i + 2); }
        sse_pmaddwd(&a, &b);
        eq("pmaddwd lane 0", (uint32_t)a.i32[0], 8u);
        eq("pmaddwd lane 3", (uint32_t)a.i32[3], 128u);

        a.u32[0] = 0x00010000u; a.u32[1] = 0xFFFFFFFFu;
        a.u32[2] = 2u; a.u32[3] = 3u;
        b.u32[0] = 0x00010000u; b.u32[1] = 2u;
        b.u32[2] = 3u; b.u32[3] = 4u;
        sse_pmulld(&a, &b);
        eq("pmulld overflow", a.u32[0], 0u);
        eq("pmulld negative", a.u32[1], 0xFFFFFFFEu);
        eq("pmulld lane 2", a.u32[2], 6u);
        eq("pmulld lane 3", a.u32[3], 12u);

        for (int i = 0; i < 8; i++) { a.i16[i] = (int16_t)(0x7FFF - i * 0x1111); b.i16[i] = (int16_t)(-0x8000 + i); }
        sse_packsswb(&a, &b);
        eq("packsswb low", (uint32_t)a.u8[0] | ((uint32_t)a.u8[1] << 8), 0x7F7Fu);
        eq("packsswb high", (uint32_t)a.u8[8] | ((uint32_t)a.u8[9] << 8), 0x8080u);

        for (int i = 0; i < 16; i++) { a.u8[i] = (uint8_t)i; b.u8[i] = (uint8_t)(16 + i); }
        sse_punpcklbw(&a, &b);
        eq("punpcklbw interleave", (uint32_t)a.u8[0] | ((uint32_t)a.u8[1] << 8), 0x1000u);

        a.u32[0] = 1; a.u32[1] = 2; a.u32[2] = 3; a.u32[3] = 4;
        sse_pshufd(&a, &a, 0x1B);
        eq("pshufd reverse", (uint32_t)a.u32[0] | ((uint32_t)a.u32[3] << 8), 0x0104u);

        for (int i = 0; i < 16; i++) a.u8[i] = (uint8_t)i;
        sse_pslldq(&a, 2);
        eq("pslldq low bytes", (uint32_t)a.u8[0] | ((uint32_t)a.u8[2] << 8), 0x0000u);
        eq("pslldq shifted", (uint32_t)a.u8[2] | ((uint32_t)a.u8[15] << 8), 0x0D00u);
        for (int i = 0; i < 16; i++) a.u8[i] = (uint8_t)i;
        sse_psrldq(&a, 2);
        eq("psrldq shifted", (uint32_t)a.u8[0] | ((uint32_t)a.u8[13] << 8), 0x0F02u);
        eq("psrldq high bytes", (uint32_t)a.u8[14] | ((uint32_t)a.u8[15] << 8), 0x0000u);

        for (int i = 0; i < 16; i++) a.u8[i] = (uint8_t)(i & 1 ? 0x80 : 0);
        eq("pmovmskb", sse_pmovmskb(&a), 0xAAAAu);
        for (int i = 0; i < 16; i++) a.u8[i] = (uint8_t)(i & 2 ? 0x80 : 0x7F);
        eq("pmovmskb mixed", sse_pmovmskb(&a), 0xCCCCu);
        for (int bit = 0; bit < 16; bit++) {
            memset(&a, 0, sizeof a);
            a.u8[bit] = 0x80;
            eq("pmovmskb isolated", sse_pmovmskb(&a), 1u << bit);
        }

        a.u32[0] = 0x80000000u; a.u32[1] = 0x7FFFFFFFu;
        a.u32[2] = 0x00000000u; a.u32[3] = 0xFFFFFFFFu;
        eq("movmskps", sse_movmskps(&a), 9u);
        for (int mask = 0; mask < 16; mask++) {
            for (int lane = 0; lane < 4; lane++)
                a.u32[lane] = (uint32_t)(mask & (1 << lane))
                                  ? 0x80000000u : 0x7FFFFFFFu;
            eq("movmskps all", sse_movmskps(&a), (uint32_t)mask);
        }
        a.u64[0] = 0x8000000000000000ull; a.u64[1] = 0;
        eq("movmskpd low", sse_movmskpd(&a), 1u);
        a.u64[0] = 0; a.u64[1] = 0x8000000000000000ull;
        eq("movmskpd high", sse_movmskpd(&a), 2u);
        for (int mask = 0; mask < 4; mask++) {
            a.u64[0] = (mask & 1) ? 0x8000000000000000ull
                                  : 0x7FFFFFFFFFFFFFFFull;
            a.u64[1] = (mask & 2) ? 0x8000000000000000ull
                                  : 0x7FFFFFFFFFFFFFFFull;
            eq("movmskpd all", sse_movmskpd(&a), (uint32_t)mask);
        }

        a.u32[0] = 10; a.u32[1] = 11; a.u32[2] = 12; a.u32[3] = 13;
        b.u32[0] = 20; b.u32[1] = 21; b.u32[2] = 22; b.u32[3] = 23;
        sse_unpcklps(&a, &b);
        eq("unpcklps lane 0", a.u32[0], 10u);
        eq("unpcklps lane 1", a.u32[1], 20u);
        eq("unpcklps lane 2", a.u32[2], 11u);
        eq("unpcklps lane 3", a.u32[3], 21u);
        a.u32[0] = 10; a.u32[1] = 11; a.u32[2] = 12; a.u32[3] = 13;
        sse_unpckhps(&a, &b);
        eq("unpckhps lane 0", a.u32[0], 12u);
        eq("unpckhps lane 1", a.u32[1], 22u);
        eq("unpckhps lane 2", a.u32[2], 13u);
        eq("unpckhps lane 3", a.u32[3], 23u);

        a.u64[0] = 0x1111u; a.u64[1] = 0x2222u;
        b.u64[0] = 0x3333u; b.u64[1] = 0x4444u;
        sse_unpcklpd(&a, &b);
        eq("unpcklpd low", (uint32_t)a.u64[0], 0x1111u);
        eq("unpcklpd high", (uint32_t)a.u64[1], 0x3333u);
        a.u64[0] = 0x1111u; a.u64[1] = 0x2222u;
        sse_unpckhpd(&a, &b);
        eq("unpckhpd low", (uint32_t)a.u64[0], 0x2222u);
        eq("unpckhpd high", (uint32_t)a.u64[1], 0x4444u);

        a.u64[0] = 0x1111u; a.u64[1] = 0x2222u;
        sse_movlhps(&a, &b);
        eq("movlhps low", (uint32_t)a.u64[0], 0x1111u);
        eq("movlhps high", (uint32_t)a.u64[1], 0x3333u);
        a.u64[0] = 0x1111u; a.u64[1] = 0x2222u;
        sse_movhlps(&a, &b);
        eq("movhlps low", (uint32_t)a.u64[0], 0x4444u);
        eq("movhlps high", (uint32_t)a.u64[1], 0x2222u);

        a.u16[0] = 1; a.u16[1] = 2; a.u16[2] = 3; a.u16[3] = 4;
        sse_pshuflw(&a, &a, 0x1B);
        eq("pshuflw", (uint32_t)a.u16[0], 4u);
    }

    /* PSHUFLW/PSHUFHW: all 256 immediates, including the untouched half and
     * the d == s alias used by the generated corpus. */
    {
        for (unsigned imm = 0; imm < 256; imm++) {
            XMM src, want, got;
            for (int i = 0; i < 16; i++)
                src.u8[i] = (uint8_t)(0x31 + i * 7);

            want = src;
            want.u16[0] = src.u16[(imm >> 0) & 3];
            want.u16[1] = src.u16[(imm >> 2) & 3];
            want.u16[2] = src.u16[(imm >> 4) & 3];
            want.u16[3] = src.u16[(imm >> 6) & 3];
            got = src;
            sse_pshuflw(&got, &src, imm);
            eq_mem("pshuflw all imm", got.u8, want.u8, sizeof got.u8);
            got = src;
            sse_pshuflw(&got, &got, imm);
            eq_mem("pshuflw alias", got.u8, want.u8, sizeof got.u8);

            want = src;
            want.u16[4] = src.u16[4 + ((imm >> 0) & 3)];
            want.u16[5] = src.u16[4 + ((imm >> 2) & 3)];
            want.u16[6] = src.u16[4 + ((imm >> 4) & 3)];
            want.u16[7] = src.u16[4 + ((imm >> 6) & 3)];
            got = src;
            sse_pshufhw(&got, &src, imm);
            eq_mem("pshufhw all imm", got.u8, want.u8, sizeof got.u8);
            got = src;
            sse_pshufhw(&got, &got, imm);
            eq_mem("pshufhw alias", got.u8, want.u8, sizeof got.u8);
        }
    }

    /* A.28: value-only shifts/rotates must match the flag helpers exactly,
     * including count >= width and rotate modulo. */
    {
        static const uint32_t vals[] = {0u, 1u, 0x80000000u,
                                        0x12345678u, 0xFFFFFFFFu};
        static const uint32_t cnts[] = {0u, 1u, 7u, 8u, 9u,
                                        15u, 16u, 17u, 31u, 32u};
        for (int sz = 1; sz <= 4; sz++) {
            for (unsigned vi = 0; vi < sizeof vals / sizeof vals[0]; vi++) {
                for (unsigned ci = 0; ci < sizeof cnts / sizeof cnts[0]; ci++) {
                    uint32_t d = vals[vi];
                    uint32_t cnt = cnts[ci];
                    CPU a = c;
                    eq("shl_nf result",
                       op_shl_nf(d, cnt, sz), op_shl(&a, d, cnt, sz));
                    a = c;
                    eq("shr_nf result",
                       op_shr_nf(d, cnt, sz), op_shr(&a, d, cnt, sz));
                    a = c;
                    eq("sar_nf result",
                       op_sar_nf(d, cnt, sz), op_sar(&a, d, cnt, sz));
                    a = c;
                    eq("rol_nf result",
                       op_rol_nf(d, cnt, sz), op_rol(&a, d, cnt, sz));
                    a = c;
                    eq("ror_nf result",
                       op_ror_nf(d, cnt, sz), op_ror(&a, d, cnt, sz));
                }
            }
        }
        c.cf = c.zf = c.sf = c.of = 1;
        (void)op_shl_nf(0x80000000u, 1, 4);
        (void)op_shr_nf(0x80000000u, 1, 4);
        (void)op_sar_nf(0x80000000u, 1, 4);
        (void)op_rol_nf(0x80000000u, 1, 4);
        (void)op_ror_nf(0x80000000u, 1, 4);
        eq("_nf leaves CF", c.cf, 1u);
        eq("_nf leaves ZF", c.zf, 1u);
        eq("_nf leaves SF", c.sf, 1u);
        eq("_nf leaves OF", c.of, 1u);
    }

    /* Packed SSE FP: on this host the scalar fallback runs; the AArch64
     * NEON path is exercised by the Android self-test/device run. */
    {
        XMM a, b;
        const uint32_t nan_bits = 0x7FC12345u;
        const uint32_t neg_zero = 0x80000000u;

        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        a.f32[0] = 1.5f; a.f32[1] = -2.0f; a.f32[2] = 0.0f; a.f32[3] = 8.0f;
        b.f32[0] = 2.5f; b.f32[1] = 3.0f; b.f32[2] = -0.0f; b.f32[3] = 0.5f;
        sse_addps(&a, &b);
        eqf_bits("addps lane 0", a.f32[0], 4.0f);
        eqf_bits("addps lane 1", a.f32[1], 1.0f);
        eqf_bits("addps lane 2", a.f32[2], 0.0f);
        eqf_bits("addps lane 3", a.f32[3], 8.5f);

        a.f32[0] = 5.0f; a.f32[1] = 5.0f; a.f32[2] = 5.0f; a.f32[3] = 5.0f;
        b.f32[0] = 2.0f; b.f32[1] = 2.0f; b.f32[2] = 2.0f; b.f32[3] = 2.0f;
        sse_subps(&a, &b); eqf_bits("subps", a.f32[3], 3.0f);
        a.f32[0] = 1.5f; a.f32[1] = -2.0f; a.f32[2] = 3.0f; a.f32[3] = 4.0f;
        b.f32[0] = 2.0f; b.f32[1] = 2.0f; b.f32[2] = 2.0f; b.f32[3] = 2.0f;
        sse_mulps(&a, &b); eqf_bits("mulps", a.f32[1], -4.0f);
        a.f32[0] = 9.0f; a.f32[1] = 8.0f; a.f32[2] = 6.0f; a.f32[3] = 4.0f;
        sse_divps(&a, &b); eqf_bits("divps", a.f32[3], 2.0f);
        a.f32[0] = 4.0f; a.f32[1] = 9.0f; a.f32[2] = 16.0f; a.f32[3] = 25.0f;
        sse_sqrtps(&a, &a);
        eqf_bits("sqrtps lane 0", a.f32[0], 2.0f);
        eqf_bits("sqrtps lane 3", a.f32[3], 5.0f);

        /* MINPS/MAXPS select the second operand for NaN and equal +/-0. */
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        a.f32[0] = 3.0f; b.f32[0] = 4.0f;
        sse_minps(&a, &b); eqf_bits("minps", a.f32[0], 3.0f);
        a.f32[0] = 3.0f; b.f32[0] = 4.0f;
        sse_maxps(&a, &b); eqf_bits("maxps", a.f32[0], 4.0f);

        a.f32[0] = 3.0f;
        memcpy(&b.f32[0], &nan_bits, sizeof nan_bits);
        sse_minps(&a, &b); eq("minps NaN source bits", a.u32[0], nan_bits);

        memcpy(&a.f32[0], &nan_bits, sizeof nan_bits);
        b.f32[0] = 3.0f;
        sse_minps(&a, &b); eqf_bits("minps NaN dst", a.f32[0], 3.0f);

        memcpy(&a.f32[0], &neg_zero, sizeof neg_zero);
        b.f32[0] = 0.0f;
        sse_minps(&a, &b);
        eq("minps -0,+0 keeps src +0", a.u32[0], 0u);
        a.f32[0] = 0.0f;
        memcpy(&b.f32[0], &neg_zero, sizeof neg_zero);
        sse_minps(&a, &b);
        eq("minps +0,-0 keeps src -0", a.u32[0], neg_zero);

        /* A NaN result falls back to the scalar lane code; the other lanes
         * still receive the vector result. */
        a.f32[0] = 1.0f; a.f32[1] = 2.0f; a.f32[2] = 3.0f; a.f32[3] = 4.0f;
        b.f32[0] = 1.0f; b.f32[1] = 2.0f; b.f32[2] = 3.0f; b.f32[3] = 4.0f;
        a.f32[0] = 0.0f; b.f32[0] = 0.0f;
        sse_divps(&a, &b);
        eq("divps NaN lane is NaN", (a.u32[0] & 0x7F800000u) == 0x7F800000u, 1u);
        eqf_bits("divps non-NaN lane", a.f32[3], 1.0f);
    }

    /* CGP-5: exact-mask helpers must produce the full helper's result and
     * exactly the selected flag fields.  Unselected fields must retain their
     * incoming values, because the lifter proved them dead. */
    {
        static const uint32_t vals[] = {
            0u, 1u, 0x7Fu, 0x80u, 0xFFu, 0x100u, 0x7FFFu, 0x8000u,
            0xFFFFu, 0x12345678u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu
        };
        const uint32_t all = WC3_FLAG_ALL;
        const uint32_t logic = WC3_FLAG_CF | WC3_FLAG_ZF | WC3_FLAG_SF |
                               WC3_FLAG_OF | WC3_FLAG_PF;
        const uint32_t incdec = WC3_FLAG_ZF | WC3_FLAG_SF | WC3_FLAG_OF |
                                WC3_FLAG_AF | WC3_FLAG_PF;

        eq("WC3_FLAG_CF", WC3_FLAG_CF, 1u);
        eq("WC3_FLAG_ZF", WC3_FLAG_ZF, 2u);
        eq("WC3_FLAG_SF", WC3_FLAG_SF, 4u);
        eq("WC3_FLAG_OF", WC3_FLAG_OF, 8u);
        eq("WC3_FLAG_AF", WC3_FLAG_AF, 16u);
        eq("WC3_FLAG_PF", WC3_FLAG_PF, 32u);

        for (int sz = 1; sz <= 4; sz++) {
            for (unsigned vi = 0; vi < sizeof vals / sizeof vals[0]; vi++) {
                for (unsigned vj = 0; vj < sizeof vals / sizeof vals[0]; vj++) {
                    uint32_t a = vals[vi], b = vals[vj];
                    CPU init = c;
                    init.cf = (uint32_t)(vi & 1u);
                    init.zf = (uint32_t)((vi + vj) & 1u);
                    init.sf = (uint32_t)((vi + 1u) & 1u);
                    init.of = (uint32_t)((vj + 1u) & 1u);
                    init.af = (uint32_t)((vi + vj + 1u) & 1u);
                    init.pf = (uint32_t)((vi + 2u) & 1u);

#define RUN_PRODUCER(NAME, WRITES, FEXPR, MEXPR) do {                         \
                        for (uint32_t mask = 1; mask < 64u; mask++) {         \
                            CPU full, part;                                   \
                            uint32_t rf, rp;                                  \
                            if (mask & ~(uint32_t)(WRITES)) continue;         \
                            full = init; part = init;                         \
                            rf = (FEXPR);                                     \
                            rp = (MEXPR);                                     \
                            if (rf != rp) {                                   \
                                printf("FAIL %-16s mask 0x%02X result "        \
                                       "0x%08X/0x%08X\n", NAME, mask, rp, rf); \
                                fails++;                                      \
                            }                                                 \
                            check_mask_flags(NAME, &init, &full, &part, mask);\
                        }                                                     \
                    } while (0)

                    RUN_PRODUCER("add", all,
                                 flags_add(&full, a, b, sz),
                                 flags_add_mask(&part, a, b, sz, mask));
                    RUN_PRODUCER("sub", all,
                                 flags_sub(&full, a, b, sz),
                                 flags_sub_mask(&part, a, b, sz, mask));
                    RUN_PRODUCER("neg", all,
                                 flags_sub(&full, 0u, a, sz),
                                 flags_sub_mask(&part, 0u, a, sz, mask));
                    RUN_PRODUCER("adc", all,
                                 flags_adc(&full, a, b, sz),
                                 flags_adc_mask(&part, a, b, sz, mask));
                    RUN_PRODUCER("sbb", all,
                                 flags_sbb(&full, a, b, sz),
                                 flags_sbb_mask(&part, a, b, sz, mask));
                    RUN_PRODUCER("inc", incdec,
                                 flags_incs(&full, a, sz),
                                 flags_incs_mask(&part, a, sz, mask));
                    RUN_PRODUCER("dec", incdec,
                                 flags_decs(&full, a, sz),
                                 flags_decs_mask(&part, a, sz, mask));
                    RUN_PRODUCER("logic-and", logic,
                                 flags_logicz(&full, a & b, sz),
                                 flags_logicz_mask(&part, a & b, sz, mask));
                    RUN_PRODUCER("logic-or", logic,
                                 flags_logicz(&full, a | b, sz),
                                 flags_logicz_mask(&part, a | b, sz, mask));
                    RUN_PRODUCER("logic-xor", logic,
                                 flags_logicz(&full, a ^ b, sz),
                                 flags_logicz_mask(&part, a ^ b, sz, mask));

#undef RUN_PRODUCER
                }
            }
        }
    }

    if (fails == 0) printf("cpu helpers OK\n");
    return fails != 0;
}

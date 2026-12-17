/* flags_lazy_pf_test.c - T0: P-23 lazy PF keeps x86 PF observable-identical.
 *
 * tools/run_tests.py builds this file twice, with -DWC3_LAZY_PF=0 (the stored
 * field is the parity bit) and -DWC3_LAZY_PF=1 (the field keeps the low result
 * byte and WC3_PF() converts).  Both builds must pass the same reference, so
 * the check never compares the two modes against each other: a mistake that is
 * symmetric in both modes would still fail here.
 *
 * The PF reference is __builtin_parity() over the low byte of the result,
 * which is independent of cpu.h's parity8().  CF/ZF/SF/OF/AF are checked
 * against the x86 definitions for the same operands.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"

static int fails;

static void bad(const char *what, uint32_t got, uint32_t want, uint32_t a,
                uint32_t b, int sz)
{
    printf("FAIL %-24s sz=%d a=%08X b=%08X got=%u want=%u\n",
           what, sz, a, b, got, want);
    fails++;
}

/* x86 PF is 1 for an EVEN number of set bits; __builtin_parity is the odd
 * function, so the reference is its complement. */
static uint32_t ref_pf(uint32_t r)
{
    return (uint32_t)!__builtin_parity((unsigned)(uint8_t)r);
}

static uint32_t sign_bit(int sz)
{
    return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u;
}

static uint32_t size_mask(int sz)
{
    return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
}

/* Independent x86 flag computation; only PF is read back through WC3_PF(). */
static void ref_sub_c(CPU *c, uint32_t a, uint32_t b, int sz, unsigned bin)
{
    uint32_t m = size_mask(sz);
    uint32_t r = (a - b - bin) & m;
    c->cf = (uint64_t)(a & m) < (uint64_t)(b & m) + bin;
    c->zf = (r == 0);
    c->sf = (r & sign_bit(sz)) != 0;
    c->of = (((a ^ b) & (a ^ r)) & sign_bit(sz)) != 0;
    c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = ref_pf(r);
}

static void ref_add_c(CPU *c, uint32_t a, uint32_t b, int sz, unsigned cin)
{
    uint32_t m = size_mask(sz);
    uint32_t r = (a + b + cin) & m;
    c->cf = sz == 4 ? (r < (a & m) || (cin && r == (a & m)))
                    : ((uint64_t)(a & m) + (b & m) + cin > m);
    c->zf = (r == 0);
    c->sf = (r & sign_bit(sz)) != 0;
    c->of = (((~(a ^ b)) & (a ^ r)) & sign_bit(sz)) != 0;
    c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = ref_pf(r);
}

static void ref_sub(CPU *c, uint32_t a, uint32_t b, int sz)
{
    ref_sub_c(c, a, b, sz, 0);
}

static void ref_add(CPU *c, uint32_t a, uint32_t b, int sz)
{
    ref_add_c(c, a, b, sz, 0);
}

static void ref_logic(CPU *c, uint32_t r, int sz)
{
    r &= size_mask(sz);
    c->cf = 0;
    c->of = 0;
    c->sf = (r & sign_bit(sz)) != 0;
    c->zf = (r == 0);
    c->pf = ref_pf(r);
}

/* What the guest observes: the five stored bits plus PF through WC3_PF(). */
typedef struct {
    uint32_t cf, zf, sf, of, af, pf;
} obs;

static obs observe(const CPU *c)
{
    obs o;
    o.cf = c->cf; o.zf = c->zf; o.sf = c->sf;
    o.of = c->of; o.af = c->af;
    o.pf = WC3_PF(c);
    return o;
}

/* The reference writes the bit itself, so it is read back raw. */
static obs expect(const CPU *c)
{
    obs o;
    o.cf = c->cf; o.zf = c->zf; o.sf = c->sf;
    o.of = c->of; o.af = c->af;
    o.pf = c->pf;
    return o;
}

static void cmp(const char *what, const CPU *got, const CPU *ref,
                uint32_t a, uint32_t b, int sz)
{
    obs g = observe(got), w = expect(ref);
    if (g.cf != w.cf) bad(what, g.cf, w.cf, a, b, sz);
    if (g.zf != w.zf) bad(what, g.zf, w.zf, a, b, sz);
    if (g.sf != w.sf) bad(what, g.sf, w.sf, a, b, sz);
    if (g.of != w.of) bad(what, g.of, w.of, a, b, sz);
    if (g.af != w.af) bad(what, g.af, w.af, a, b, sz);
    if (g.pf != w.pf) bad("pf", g.pf, w.pf, a, b, sz);
}

static void test_arith(void)
{
    static const uint32_t in[] = {
        0x00000000u, 0x00000001u, 0x0000000Fu, 0x00000010u, 0x0000007Fu,
        0x00000080u, 0x000000FFu, 0x00000100u, 0x00007FFFu, 0x00008000u,
        0x0000FFFFu, 0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0xFFFFFFFEu,
        0xFFFFFFFFu, 0x12345678u, 0xDEADBEEFu,
    };
    static const int szs[] = { 1, 2, 4 };
    const size_t n = sizeof in / sizeof in[0];
    size_t i, j, k;
    for (k = 0; k < sizeof szs / sizeof szs[0]; k++) {
        int sz = szs[k];
        for (i = 0; i < n; i++) {
            for (j = 0; j < n; j++) {
                uint32_t a = in[i], b = in[j];
                CPU g, ref;
                memset(&g, 0, sizeof g);
                memset(&ref, 0, sizeof ref);
                (void)flags_sub(&g, a, b, sz);
                ref_sub(&ref, a, b, sz);
                cmp("flags_sub", &g, &ref, a, b, sz);
                (void)flags_add(&g, a, b, sz);
                ref_add(&ref, a, b, sz);
                cmp("flags_add", &g, &ref, a, b, sz);
                (void)flags_logicz(&g, a & b, sz);
                ref_logic(&ref, a & b, sz);
                cmp("flags_logicz", &g, &ref, a, b, sz);
                /* Literal 4 selects the compile-time specialized helper in
                 * cpu.h; variable sz above uses the generic helper. */
                memset(&g, 0, sizeof g);
                memset(&ref, 0, sizeof ref);
                (void)flags_logicz(&g, a ^ b, 4);
                ref_logic(&ref, a ^ b, 4);
                cmp("flags_logicz4", &g, &ref, a, b, 4);
                /* Literal 1/2 select the masked width-specialized helpers. */
                memset(&g, 0, sizeof g);
                memset(&ref, 0, sizeof ref);
                (void)flags_logicz(&g, a ^ b, 1);
                ref_logic(&ref, a ^ b, 1);
                cmp("flags_logicz1", &g, &ref, a, b, 1);
                memset(&g, 0, sizeof g);
                memset(&ref, 0, sizeof ref);
                (void)flags_logicz(&g, a ^ b, 2);
                ref_logic(&ref, a ^ b, 2);
                cmp("flags_logicz2", &g, &ref, a, b, 2);
                /* inc/dec keep CF, adc/sbb consume it. */
                g.cf = 1;
                (void)flags_incs(&g, a, sz);
                ref_add_c(&ref, a, 1u, sz, 0);
                ref.cf = 1;
                cmp("flags_incs", &g, &ref, a, 1, sz);
                g.cf = 0;
                (void)flags_decs(&g, a, sz);
                ref_sub_c(&ref, a, 1u, sz, 0);
                ref.cf = 0;
                cmp("flags_decs", &g, &ref, a, 1, sz);
                g.cf = 1;
                (void)flags_adc(&g, a, b, sz);
                ref_add_c(&ref, a, b, sz, 1);
                cmp("flags_adc", &g, &ref, a, b, sz);
                g.cf = 1;
                (void)flags_sbb(&g, a, b, sz);
                ref_sub_c(&ref, a, b, sz, 1);
                cmp("flags_sbb", &g, &ref, a, b, sz);
            }
        }
    }
}

/* Every 8-bit pair: 65 536 cases per family, cheap on a host. */
static void test_arith8_exhaustive(void)
{
    uint32_t a, b;
    for (a = 0; a < 256; a++) {
        for (b = 0; b < 256; b++) {
            CPU g, ref;
            memset(&g, 0, sizeof g);
            memset(&ref, 0, sizeof ref);
            (void)flags_sub(&g, a, b, 1);
            ref_sub(&ref, a, b, 1);
            cmp("sub8", &g, &ref, a, b, 1);
            (void)flags_logicz(&g, a ^ b, 1);
            ref_logic(&ref, a ^ b, 1);
            cmp("logic8", &g, &ref, a, b, 1);
        }
    }
}

/* Masked helpers: PF is written only when WC3_FLAG_PF is in the mask and the
 * field is untouched otherwise, in either mode. */
static void test_masked(void)
{
    static const uint32_t in[] = { 0, 1, 0x7F, 0x80, 0xFF, 0x100, 0xFFFF,
                                   0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu };
    static const int szs[] = { 1, 2, 4 };
    const size_t n = sizeof in / sizeof in[0];
    size_t i, j, k;
    unsigned mask;
    for (k = 0; k < sizeof szs / sizeof szs[0]; k++) {
        int sz = szs[k];
        for (i = 0; i < n; i++) {
            for (j = 0; j < n; j++) {
                uint32_t a = in[i], b = in[j];
                for (mask = 0; mask < 64; mask++) {
                    CPU g, ref;
                    uint32_t before;
                    memset(&g, 0, sizeof g);
                    memset(&ref, 0, sizeof ref);
                    g.pf = 0x5Au;
                    before = WC3_PF(&g);
                    (void)flags_sub_mask(&g, a, b, sz, mask);
                    ref_sub(&ref, a, b, sz);
                    if (mask & WC3_FLAG_PF) {
                        if (WC3_PF(&g) != ref.pf)
                            bad("sub_mask pf", WC3_PF(&g), ref.pf, a, b, sz);
                    }
                    else if (WC3_PF(&g) != before)
                        bad("sub_mask pf left", WC3_PF(&g), before, a, b, sz);
                    memset(&g, 0, sizeof g);
                    g.pf = 0x5Au;
                    before = WC3_PF(&g);
                    (void)flags_add_mask(&g, a, b, sz, mask);
                    ref_add(&ref, a, b, sz);
                    if (mask & WC3_FLAG_PF) {
                        if (WC3_PF(&g) != ref.pf)
                            bad("add_mask pf", WC3_PF(&g), ref.pf, a, b, sz);
                    }
                    else if (WC3_PF(&g) != before)
                        bad("add_mask pf left", WC3_PF(&g), before, a, b, sz);
                    memset(&g, 0, sizeof g);
                    g.pf = 0x5Au;
                    before = WC3_PF(&g);
                    (void)flags_logicz_mask(&g, a & b, sz, mask);
                    ref_logic(&ref, a & b, sz);
                    if (mask & WC3_FLAG_PF) {
                        if (WC3_PF(&g) != ref.pf)
                            bad("logic_mask pf", WC3_PF(&g), ref.pf, a, b, sz);
                    }
                    else if (WC3_PF(&g) != before)
                        bad("logic_mask pf left", WC3_PF(&g), before, a, b, sz);
                }
            }
        }
    }
}

/* popf/pushf round trip and sahf/lahf: a PF bit that comes from outside. */
static void test_pack_unpack(void)
{
    const uint32_t keep = 0x8D5u;   /* CF|PF|AF|ZF|SF|OF */
    uint32_t v;
    for (v = 0; v < 0x10000u; v++) {
        CPU c;
        uint32_t packed;
        memset(&c, 0, sizeof c);
        eflags_unpack(&c, v);
        packed = eflags_pack(&c);
        if ((packed & keep) != (v & keep))
            bad("eflags round trip", packed & keep, v & keep, v, 0, 4);
        if (WC3_PF(&c) != ((v >> 2) & 1u))
            bad("eflags pf", WC3_PF(&c), (v >> 2) & 1u, v, 0, 4);
    }
    {
        uint32_t ah;
        for (ah = 0; ah < 256; ah++) {
            CPU c;
            uint32_t lahf;
            memset(&c, 0, sizeof c);
            do_sahf(&c, (uint8_t)ah);
            if (WC3_PF(&c) != ((ah >> 2) & 1u))
                bad("sahf pf", WC3_PF(&c), (ah >> 2) & 1u, ah, 0, 1);
            /* The emitted LAHF line must reproduce AH bit 2 through WC3_PF(). */
            lahf = (c.sf << 7) | (c.zf << 6) | (c.af << 4) |
                   (WC3_PF(&c) << 2) | 2u | c.cf;
            if ((lahf & 0xD5u) != (ah & 0xD5u))
                bad("lahf", lahf & 0xD5u, ah & 0xD5u, ah, 0, 1);
        }
    }
}

static void test_sse_compare(void)
{
    CPU c;
    memset(&c, 0, sizeof c);
    sse_compare(&c, 1.0, 2.0);
    if (WC3_PF(&c) != 0) bad("sse ordered pf", WC3_PF(&c), 0, 0, 0, 4);
    memset(&c, 0, sizeof c);
    sse_compare(&c, NAN, 1.0);
    if (WC3_PF(&c) != 1) bad("sse nan pf", WC3_PF(&c), 1, 0, 0, 4);
}

int main(void)
{
    test_arith();
    test_arith8_exhaustive();
    test_masked();
    test_pack_unpack();
    test_sse_compare();
    if (fails) {
        printf("flags_lazy_pf_test: %d FAILURE(S) (WC3_LAZY_PF=%d)\n",
               fails, WC3_LAZY_PF);
        return 1;
    }
    printf("flags_lazy_pf_test: OK (WC3_LAZY_PF=%d)\n", WC3_LAZY_PF);
    return 0;
}

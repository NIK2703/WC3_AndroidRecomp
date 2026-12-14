/*
 * msvcr80_rand_test.c - T0 contract test for the MSVCR80 srand/rand pair.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"
#include "hle_bridge.h"
#include "rand_hle.h"

#define MAX_ROWS 4u

typedef struct Row {
    const char *dll;
    const char *name;
    void (*impl)(CPU *c);
} Row;

static Row g_rows[MAX_ROWS];
static unsigned g_row_count;
static uint32_t g_arg0;

int wc3_legacy_hle_override(const char *dll, const char *name,
                            void (*impl)(CPU *c))
{
    if (!dll || !name || !impl) return -1;
    if (g_row_count >= MAX_ROWS) return -1;
    g_rows[g_row_count].dll = dll;
    g_rows[g_row_count].name = name;
    g_rows[g_row_count].impl = impl;
    g_row_count++;
    return 0;
}

uint32_t wc3_legacy_arg32(const CPU *c, unsigned index)
{
    (void)c;
    return index == 0u ? g_arg0 : 0u;
}

static void (*find_impl(const char *name))(CPU *c)
{
    for (unsigned i = 0; i < g_row_count; i++)
        if (strcmp(g_rows[i].name, name) == 0) return g_rows[i].impl;
    return NULL;
}

static uint32_t invoke(const char *name, uint32_t arg)
{
    void (*impl)(CPU *c) = find_impl(name);
    if (!impl) {
        printf("missing handler: %s\n", name);
        return 0xFFFFFFFFu;
    }
    g_arg0 = arg;
    CPU c;
    memset(&c, 0, sizeof c);
    impl(&c);
    return c.eax;
}

/* Independent LCG: a 64-bit accumulator masked to 32 bits at every step, which
 * is the shape the module must have.  Written differently from rand_hle.c on
 * purpose, so the two are not the same expression.
 *
 * Not pinned, on purpose: the width of the module's state word.  rand() observes
 * only the low 32 bits, and a wider state adds a multiple of 2^32 whose >>16 is a
 * multiple of 2^16 that `& 0x7FFF` drops, so a uint64_t state returns the same
 * sequence; a check for it would be a test that cannot fail. */
static uint32_t lcg_next(uint32_t *state)
{
    uint64_t wide = (uint64_t)(*state) * 214013u + 2531011u;
    *state = (uint32_t)(wide & 0xFFFFFFFFu);
    return (*state >> 16) & 0x7FFFu;
}

#define CHECK(condition, message)                                         \
    do {                                                                  \
        if (!(condition)) {                                               \
            printf("FAIL: %s\n", message);                                \
            return 1;                                                     \
        }                                                                 \
    } while (0)

int main(void)
{
    const int installed = wc3_hle_msvcr80_rand_install();
    CHECK(installed == 2, "install count");
    CHECK(g_row_count == 2u, "row count");
    CHECK(find_impl("srand") != NULL, "srand row");
    CHECK(find_impl("rand") != NULL, "rand row");
    CHECK(strcmp(g_rows[0].dll, "MSVCR80.dll") == 0, "DLL name");

    CHECK(invoke("rand", 0) == 41u, "default sequence first");
    CHECK(invoke("rand", 0) == 18467u, "default sequence second");

    CHECK(invoke("srand", 0x150Bu) == 0u, "srand return");
    CHECK(invoke("rand", 0) == 17630u, "seeded sequence first");
    CHECK(invoke("rand", 0) == 8328u, "seeded sequence second");
    CHECK(invoke("rand", 0) == 15914u, "seeded sequence third");

    CHECK(invoke("srand", 1) == 0u, "srand reset return");
    CHECK(invoke("rand", 0) == 41u, "srand reset first");

    /* The published MSVCRT vector for srand(1), not just its first two terms:
     * constant, shift or mask-width drift changes every value. */
    CHECK(invoke("srand", 1) == 0u, "vector srand return");
    {
        static const uint32_t vector[10] = {
            41u, 18467u, 6334u, 26500u, 19169u,
            15724u, 11478u, 29358u, 26962u, 24464u
        };
        for (unsigned i = 0; i < 10u; i++)
            CHECK(invoke("rand", 0) == vector[i], "published srand(1) vector");
    }

    /* 64 steps against the independent recomputation. */
    CHECK(invoke("srand", 1) == 0u, "recompute srand return");
    {
        uint32_t state = 1u;
        for (unsigned i = 0; i < 64u; i++)
            CHECK(invoke("rand", 0) == lcg_next(&state),
                  "32-bit LCG recomputation");
    }

    /* Seeds at both ends of the uint32 range. */
    CHECK(invoke("srand", 0) == 0u, "srand(0) return");
    CHECK(invoke("rand", 0) == 38u, "srand(0) first");
    CHECK(invoke("rand", 0) == 7719u, "srand(0) second");
    CHECK(invoke("srand", 0xFFFFFFFFu) == 0u, "srand(-1) return");
    CHECK(invoke("rand", 0) == 35u, "srand(-1) first");
    CHECK(invoke("rand", 0) == 29739u, "srand(-1) second");

    /* rand() is 15-bit: the top bit of the shifted state is dropped. */
    CHECK(invoke("srand", 1) == 0u, "range srand return");
    for (unsigned i = 0; i < 500u; i++)
        CHECK(invoke("rand", 0) <= 0x7FFFu, "rand result is 15-bit");

    /* Reinstalling is a fresh process: the state returns to the CRT default. */
    CHECK(wc3_hle_msvcr80_rand_install() == 2, "reinstall count");
    CHECK(invoke("rand", 0) == 41u, "install resets the state");

    printf("msvcr80 rand OK (%d handlers)\n", installed);
    return 0;
}

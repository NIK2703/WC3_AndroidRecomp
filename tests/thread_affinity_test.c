/*
 * thread_affinity_test.c - T0 test for the pure affinity mask helpers.
 *
 * The syscall side lives in runtime/platform/android/thread_affinity.c and
 * needs a device; the algebra below is the part that decides which core a
 * thread is allowed to use, so it is checked on the host.  Cases come from
 * docs/research/THREAD_CORE_PARTITION_2026-12-12.md section 9.
 */
#include <stdint.h>
#include <stdio.h>

#include "thread_affinity.h"

static int fails;

static void eq_mask(const char *what, unsigned long long got,
                    unsigned long long want)
{
    if (got != want) {
        printf("FAIL %-32s got 0x%llX want 0x%llX\n", what, got, want);
        ++fails;
    }
}

static void eq_int(const char *what, int got, int want)
{
    if (got != want) {
        printf("FAIL %-32s got %d want %d\n", what, got, want);
        ++fails;
    }
}

int main(void)
{
    /* Eight cores, main is CPU7: children exclude exactly CPU7. */
    eq_mask("child 8 cores main 7",
            wc3_affinity_child_mask(0xFFull, 7, 3), 0x7Full);
    /* Fewer than min_cores: no child mask at all. */
    eq_mask("child min 9",
            wc3_affinity_child_mask(0xFFull, 7, 9), 0ull);
    /* Two cores with main inside: compressing is not worth it. */
    eq_mask("child 2 cores main 1",
            wc3_affinity_child_mask(0x3ull, 1, 3), 0ull);
    /* Main outside the cpuset. */
    eq_mask("child main outside",
            wc3_affinity_child_mask(0x7ull, 3, 3), 0ull);
    eq_mask("child empty cpuset",
            wc3_affinity_child_mask(0ull, 7, 3), 0ull);

    /* Android can hand android_main a narrow starting cpuset.  The live
     * foreground set on the test device is 0-2,4-7 (CPU3 is absent); the
     * boot-thread refresh must still exclude main CPU7 from every child. */
    eq_mask("child foreground 0xF7 main 7",
            wc3_affinity_child_mask(0xF7ull, 7, 3), 0x77ull);

    /* 1 prime + 3 big + 4 little.  The 70% threshold keeps CPU4-6 fast. */
    const int caps[8] = {100, 100, 100, 100, 700, 750, 800, 1024};
    eq_mask("fast main 7", wc3_affinity_fast_mask(0xFFull, 7, caps, 8),
            0x70ull);
    /* Same classification when CPU3 is absent from the cpuset. */
    const int caps_absent3[8] = {100, 100, 100, 0, 700, 750, 800, 1024};
    eq_mask("fast 0xF7 main 7",
            wc3_affinity_fast_mask(0xF7ull, 7, caps_absent3, 8), 0x70ull);
    /* With CPU5 as main, CPU6/7 still qualify (750, 1024). */
    eq_mask("fast main 5", wc3_affinity_fast_mask(0xFFull, 5, caps, 8),
            0xC0ull);
    /* Unknown capacity: do not separate, return all non-main cores. */
    const int zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    eq_mask("fast unknown capacity",
            wc3_affinity_fast_mask(0xFFull, 7, zero, 8), 0x7Full);
    /* Partial capacity knowledge is also "unknown": no separation. */
    const int partial[8] = {1024, 0, 0, 0, 0, 0, 0, 0};
    eq_mask("fast partial capacity",
            wc3_affinity_fast_mask(0xFFull, 7, partial, 8), 0x7Full);
    /* Main outside the cpuset: the mask is undefined, never all cores. */
    eq_mask("fast main outside",
            wc3_affinity_fast_mask(0xFFull, 8, caps, 8), 0ull);

    /* count/has boundaries: first, last, out of range, empty. */
    eq_int("count empty", (int)wc3_affinity_count(0ull), 0);
    eq_int("count bit 63",
           (int)wc3_affinity_count(0x8000000000000000ull), 1);
    eq_int("count 8 bits", (int)wc3_affinity_count(0xFFull), 8);
    eq_int("has cpu 0", wc3_affinity_has(0x1ull, 0), 1);
    eq_int("has cpu 63", wc3_affinity_has(0x8000000000000000ull, 63), 1);
    eq_int("has cpu 64", wc3_affinity_has(0x1ull, 64), 0);
    eq_int("has cpu -1", wc3_affinity_has(0x1ull, -1), 0);
    eq_int("has empty", wc3_affinity_has(0ull, 0), 0);

    if (fails) {
        printf("thread_affinity: %d failure(s)\n", fails);
        return 1;
    }
    printf("thread_affinity: masks ok\n");
    return 0;
}

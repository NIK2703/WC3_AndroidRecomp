/*
 * T0: guest_commit() publishes to the one target range registry.
 *
 * The as-built HLE range table is gone.  This test includes the mapping shim
 * so guest_commit() can run without a guest window, then checks the published
 * range through the target validator.  The implementation itself lives in
 * runtime/guest/guest_memory.c and is linked separately.
 */
#include "../runtime/hle/android/guest_mem.c"

#include <stdint.h>
#include <stdio.h>

/* Identity-mode stubs: no real mapping is made, but the commit path still
 * runs through wc3_guest_range_add(). */
int wc3_guest_window_active(void) { return 1; }
int wc3_guest_window_init(void) { return 0; }
int wc3_guest_window_map(uint32_t gva, uint32_t size)
{
    (void)gva;
    (void)size;
    return 0;
}
int wc3_guest_window_commit(uint32_t gva, uint32_t size)
{
    (void)gva;
    (void)size;
    return 0;
}
int wc3_guest_window_release(uint32_t gva, uint32_t size)
{
    (void)gva;
    (void)size;
    return 0;
}
void *wc3_guest_window_host_ptr(uint32_t gva)
{
    return (void *)(uintptr_t)gva;
}

static int failures;

static void check_int(const char *what, int want, int got)
{
    if (want != got) {
        fprintf(stderr, "FAIL %s: want %d, got %d\n", what, want, got);
        failures++;
    }
}

int main(void)
{
    const uint32_t base = 0x20000000u;
    const uint32_t span = 0x4000u;

    check_int("commit mapped range", 1, guest_commit(base, span));
    check_int("target range accepted", 1,
              wc3_guest_range_ok(base, span));
    check_int("target guest check accepted", 1, wc3_guest_ok(base, span));

    /* A commit that wraps the 32-bit address space is not a range.  The
     * mapping shim keeps its historical success return, but the registry must
     * stay exact. */
    check_int("commit wraps", 1, guest_commit(0xFFFFF000u, 0x2000u));
    check_int("wrapped range rejected", 0,
              wc3_guest_range_ok(0xFFFFF000u, 0x2000u));

    check_int("commit null", 0, guest_commit(0u, span));
    check_int("commit empty", 0, guest_commit(base, 0u));

    /* Adjacent commits coalesce in the one registry. */
    check_int("commit adjacent", 1, guest_commit(base + span, span));
    check_int("coalesced range accepted", 1,
              wc3_guest_range_ok(base, span * 2u));

    if (failures != 0) {
        fprintf(stderr, "hle guest memory: %d failure(s)\n", failures);
        return 1;
    }
    printf("hle guest memory: ok\n");
    return 0;
}

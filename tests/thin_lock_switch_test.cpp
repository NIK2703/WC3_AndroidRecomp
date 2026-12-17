/*
 * T0: the direct-upload switch owns the cached thin-lock decision.
 *
 * `low_cached()` answers "this pointer/size pair was already validated" but
 * the product switch is authoritative: a shadow warmed while direct upload
 * was on must not keep returning the native pointer after the switch is off.
 * The test includes the real lock translation unit and calls the static
 * predicate directly; `--gc-sections` keeps only the exercised path.
 */
#include "../runtime/hle/d3d9/d3d9_thin_lock.cpp"

#include <stdint.h>
#include <stdio.h>

static int g_direct_enabled = 1;

extern "C" int wc3_direct_upload_enabled(void)
{
    return g_direct_enabled;
}

static int failures;

static void expect(const char *what, int want, int got)
{
    if (want != got) {
        fprintf(stderr, "FAIL %s: want %d, got %d\n", what, want, got);
        failures++;
    }
}

int main(void)
{
    ThinShadow s{};
    void *p = (void *)(uintptr_t)0x12345678u;
    void *q = (void *)(uintptr_t)0x23456780u;

    g_direct_enabled = 1;
    low_cache(&s, p, 16);
    expect("hit while enabled", 1, low_cached(&s, p, 16));
    expect("smaller range while enabled", 1, low_cached(&s, p, 8));
    expect("larger range rejected", 0, low_cached(&s, p, 17));
    expect("different pointer rejected", 0, low_cached(&s, q, 8));

    /* The switch is checked on every predicate call, not only when the cache
     * is warmed.  This is the A/B semantics the fix restores. */
    g_direct_enabled = 0;
    expect("hit rejected while disabled", 0, low_cached(&s, p, 16));
    expect("smaller range rejected while disabled", 0, low_cached(&s, p, 8));

    /* Warming while disabled must not poison or bypass the switch. */
    low_cache(&s, q, 32);
    expect("cold cache rejected while disabled", 0, low_cached(&s, q, 32));

    g_direct_enabled = 1;
    expect("cache valid again after re-enable", 1, low_cached(&s, q, 32));
    expect("stale pointer remains rejected", 0, low_cached(&s, p, 8));

    if (failures != 0) {
        fprintf(stderr, "thin lock switch: %d failure(s)\n", failures);
        return 1;
    }
    printf("thin lock switch: ok\n");
    return 0;
}

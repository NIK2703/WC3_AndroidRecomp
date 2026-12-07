/*
 * T0: dynamic guest-image placement.
 *
 * guest_image.c is included so the first-fit policy can be checked without a
 * real 4 GiB window.  The stubs model the only three facts the allocator is
 * allowed to rely on: the window is active, the static layout is excluded, and
 * the window registry rejects overlapping maps.
 */
#include "../runtime/hle/android/guest_image.c"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TEST_START GUEST_STACK_BASE
#define TEST_STATIC_HI (GUEST_STACK_BASE + 0x03900000u)
#define TEST_SPAN 0x10000u

static int g_active = 1;
static int g_aligned = 1;
static int g_static_all;
static uint32_t g_static_hi = TEST_STATIC_HI;
static struct { uint32_t base, size; } g_maps[16];
static int g_map_count;
static unsigned char g_zero[0x40000];
static int g_legacy_adds;
static int g_new_adds;
static int failures;

static void check_int(const char *what, int want, int got)
{
    if (want != got) {
        fprintf(stderr, "FAIL %s: want %d, got %d\n", what, want, got);
        failures++;
    }
}

static void check_u32(const char *what, uint32_t want, uint32_t got)
{
    if (want != got) {
        fprintf(stderr, "FAIL %s: want 0x%08X, got 0x%08X\n", what, want, got);
        failures++;
    }
}

int wc3_guest_window_active(void)
{
    return g_active;
}

int wc3_guest_window_aligned(void)
{
    return g_aligned;
}

size_t wc3_guest_window_host_page_size(void)
{
    return 4096;
}

int wc3_guest_window_map(uint32_t base, uint32_t size)
{
    if (!g_active || !size) return -1;
    for (int i = 0; i < g_map_count; i++) {
        if (base < g_maps[i].base + g_maps[i].size &&
            g_maps[i].base < base + size)
            return -1;
    }
    if (g_map_count >= (int)(sizeof g_maps / sizeof g_maps[0])) return -1;
    g_maps[g_map_count].base = base;
    g_maps[g_map_count].size = size;
    g_map_count++;
    return 0;
}

int wc3_guest_window_release(uint32_t base, uint32_t size)
{
    for (int i = 0; i < g_map_count; i++) {
        if (g_maps[i].base == base && g_maps[i].size == size) {
            g_maps[i] = g_maps[g_map_count - 1];
            g_map_count--;
            return 0;
        }
    }
    return -1;
}

void *wc3_guest_window_host_ptr(uint32_t gva)
{
    (void)gva;
    return g_zero;
}

int hle_android_static_guest_range(uint32_t base, uint32_t size)
{
    if (g_static_all) return 1;
    return base < g_static_hi && base + size > TEST_START;
}

void guest_range_add(uint32_t base, uint32_t size)
{
    (void)base;
    (void)size;
    g_legacy_adds++;
}

void wc3_guest_range_add(uint32_t base, uint32_t size)
{
    (void)base;
    (void)size;
    g_new_adds++;
}

static void reset_state(void)
{
    g_active = 1;
    g_aligned = 1;
    g_static_all = 0;
    g_static_hi = TEST_STATIC_HI;
    g_map_count = 0;
    g_legacy_adds = 0;
    g_new_adds = 0;
    memset(g_zero, 0xA5, sizeof g_zero);
}

int main(void)
{
    uint32_t base = 0, span = 0;
    reset_state();
    check_int("first alloc", 0,
              wc3_guest_image_alloc(0x1234, 0, &base, &span));
    check_u32("first base", TEST_STATIC_HI, base);
    check_u32("first span", TEST_SPAN, span);
    check_int("one map", 1, g_map_count);
    check_int("zeroed by allocator", 0, g_zero[0]);

    base = span = 0;
    check_int("second alloc", 0,
              wc3_guest_image_alloc(0x2000, 0, &base, &span));
    check_u32("second base", TEST_STATIC_HI + TEST_SPAN, base);
    check_u32("second span", TEST_SPAN, span);

    wc3_guest_image_free(TEST_STATIC_HI, TEST_SPAN);
    base = span = 0;
    check_int("reuse released gap", 0,
              wc3_guest_image_alloc(0x2000, 0, &base, &span));
    check_u32("reused base", TEST_STATIC_HI, base);

    wc3_guest_image_commit(base, span);
    check_int("legacy commit", 1, g_legacy_adds);
    check_int("new commit", 1, g_new_adds);

    reset_state();
    check_int("aligned span", 0,
              wc3_guest_image_alloc(0x10001, 0, &base, &span));
    check_u32("aligned span value", 0x20000, span);

    reset_state();
    g_active = 0;
    check_int("identity mode fails", -1,
              wc3_guest_image_alloc(0x1000, 0, &base, &span));

    reset_state();
    g_aligned = 0;
    check_int("unaligned window fails", -1,
              wc3_guest_image_alloc(0x1000, 0, &base, &span));

    reset_state();
    g_static_all = 1;
    check_int("no static gap", -1,
              wc3_guest_image_alloc(0x1000, 0, &base, &span));

    reset_state();
    check_int("zero request", -1,
              wc3_guest_image_alloc(0, 0, &base, &span));
    check_int("oversize request", -1,
              wc3_guest_image_alloc(GI_MAX_IMAGE + 1u, 0, &base, &span));

    uint32_t preferred = 1;
    int relocate = 1;
    check_int("Reverb3 policy", 0,
              wc3_guest_image_rule("Reverb3.flt", &preferred, &relocate));
    check_int("Dolby policy", 0,
              wc3_guest_image_rule("Mssdolby.m3d", &preferred, &relocate));
    check_int("EAX policy", 0,
              wc3_guest_image_rule("Msseax2.m3d", &preferred, &relocate));
    check_int("null policy", 0,
              wc3_guest_image_rule(NULL, &preferred, &relocate));

    if (failures) {
        fprintf(stderr, "guest image: %d failure(s)\n", failures);
        return 1;
    }
    printf("guest image: ok\n");
    return 0;
}

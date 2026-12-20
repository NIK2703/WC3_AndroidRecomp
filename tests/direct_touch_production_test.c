/*
 * Production-path test for a selected unit ordering a transport by tap.
 *
 * The lifted fixture supplies the real native bodies:
 *   L_6F293F10 / L_6F293FB0  selection-side smart query
 *   L_6F69DF70               target-side unit-target oracle (+0x260)
 *   L_6F69E040               descriptor oracle (+0x250), descriptor branch
 *
 * This test calls the production dt_smart_decide() through a test hook, so the
 * probe builder, flag save/restore, exact four-argument composition and the
 * shared decision core all execute.  `transport_tap` keeps the synthetic
 * Cargo Hold accept shape whose +0x260 leaf answers 0x52.  The live empty
 * transport is `transport_live_empty`: selection 0xDC/1, target descriptor
 * 0xDC, target unit validator 0.  That pair is a descriptorless accept, so
 * tap orders and long tap selects; a building descriptor accept (0) keeps
 * the LOW select layout.
 *
 * The ability objects and their vtables are synthetic.  The +0x260/+0x250
 * leaves are recording stubs because those are game vtable slots, not curated
 * lifted functions.  The CargoHold/MeatCargo/DevourCargo +0x308 kind getters
 * and the shared +0x2FC validators are real lifted addresses; the missing-
 * getter, multi-ability and garbage-rawcode scenes cover the adapter edges.
 *
 * The Replenish scenarios run the real CAbilityReplenish target-side
 * validator: the generic +0x260 entry and the native +0x2FC body execute from
 * the curated lifted fixture.  Only ability metadata is injected; the
 * accept/refuse branch is native code.  The production gesture decision is
 * therefore checked end to end against real validator output.
 */
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "guest_host.h"
#include "guest_memory.h"
#include "dt_lifted_stubs.h"
#include "../runtime/hle/android/direct_touch/hle_direct_touch_camera_math.h"
#include "../runtime/hle/android/direct_touch/hle_direct_touch_smart_order.h"

/*
 * This test exercises the shipping decision path.  The capacity query is
 * unconditional there, guarded by the callee allowlist in
 * hle_direct_touch.c; do not add a test-only capacity define.
 */

/* Test hooks compiled into hle_direct_touch.c with WC3_DT_TEST_HOOKS. */
Wc3DtDecision wc3_dt_test_smart_decide(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t target_unit);
Wc3DtDecision wc3_dt_test_smart_decide_count(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t count, uint32_t target_unit);
uint32_t wc3_dt_test_tap_unit_order(CPU *c, uint32_t mode, uint32_t scratch,
                                    uint32_t object, uint32_t candidate);
int wc3_dt_test_tap_unit_uses_native_fallback(uint32_t accepted);
void wc3_dt_test_order_attack_point(CPU *c, uint32_t mode,
                                    uint32_t wx_bits, uint32_t wy_bits);
uint32_t wc3_dt_test_point_order_flags(CPU *c, uint32_t mode,
                                       uint32_t manager);
int wc3_dt_test_attack_selection_allowed(CPU *c, uint32_t manager);
int wc3_dt_test_execute_plan(
    CPU *c, uint32_t ui, uint32_t world, uint32_t manager, uint32_t mode,
    int action, int target_kind, uint32_t target_wx, uint32_t target_wy,
    uint32_t target_wz, uint32_t target_item,
    float x, float y, uint32_t width, uint32_t height);

typedef Wc3DtPriority Wc3DtSmartPriority;
#define WC3_DT_SMART_UNKNOWN WC3_DT_PRIORITY_NONE
#define WC3_DT_SMART_LOW WC3_DT_PRIORITY_LOW
#define WC3_DT_SMART_HIGH WC3_DT_PRIORITY_HIGH

static Wc3DtPriority test_decide(CPU *c, uint32_t selection_id,
                                 uint32_t primary, int nonempty,
                                 int controlled, uint32_t target_unit)
{
    return wc3_dt_test_smart_decide(c, selection_id, primary, nonempty,
                                    controlled, target_unit).priority;
}

static void expect_near_float(const char *name, float got, float want,
                              float tolerance)
{
    if (fabsf(got - want) > tolerance) {
        fprintf(stderr, "FAIL: %s: got %.6f want %.6f\n", name, got, want);
        exit(1);
    }
}

static void test_camera_scroll_targets(
    float baseline_aoa, float baseline_rotate, float deg_per_raw,
    float total_dx_px, float total_dy_px, float *aoa_raw, float *rotate_raw,
    int *aoa_clamped)
{
    const Wc3CameraScrollTarget target = wc3_dt_camera_scroll_targets(
        baseline_aoa, baseline_rotate, deg_per_raw, total_dx_px,
        total_dy_px, 1000);
    if (aoa_raw) *aoa_raw = target.aoa_raw;
    if (rotate_raw) *rotate_raw = target.rotate_raw;
    if (aoa_clamped) *aoa_clamped = target.aoa_clamped != 0;
}

static void test_camera_scroll_math(void)
{
    const float deg_per_rad = 57.2957795f;
    float aoa = 0.0f;
    float rotate = 0.0f;
    int clamped = 0;

    /* The stock span is inclusive and never leaves the AoA preset range. */
    test_camera_scroll_targets(304.0f, 90.0f, 1.0f, 0.0f, 0.0f,
                               &aoa, &rotate, &clamped);
    expect_near_float("degree baseline aoa", aoa, 304.0f, 1e-3f);
    expect_near_float("degree baseline rotate", rotate, 90.0f, 1e-3f);
    assert(!clamped);

    test_camera_scroll_targets(304.0f, 90.0f, 1.0f, 0.0f, -1000.0f,
                               &aoa, &rotate, &clamped);
    expect_near_float("aoa high clamp", aoa, 335.0f, 1e-3f);
    assert(clamped);

    test_camera_scroll_targets(304.0f, 90.0f, 1.0f, 0.0f, 1000.0f,
                               &aoa, &rotate, &clamped);
    expect_near_float("aoa low clamp", aoa, 304.0f, 1e-3f);
    assert(clamped);

    /* A radian field uses the same degree targets. */
    const float baseline_aoa_rad = 304.0f / deg_per_rad;
    test_camera_scroll_targets(
        baseline_aoa_rad, 90.0f / deg_per_rad, deg_per_rad, 1000.0f, 0.0f,
        &aoa, &rotate, &clamped);
    expect_near_float("radian baseline aoa", aoa * deg_per_rad, 304.0f,
                      0.01f);
    /* Integer camera scale: 2/5 deg per dp at 1.0x density (0.4 deg/dp).
     * The old 0.15 deg/px tuning is recovered at the 2.625x reference. */
    expect_near_float("radian rotate", rotate * deg_per_rad, 130.0f, 0.01f);
    assert(!clamped);

    /* Crossing 0/360 keeps the equivalent angle in the native range. */
    test_camera_scroll_targets(
        baseline_aoa_rad, 350.0f / deg_per_rad, deg_per_rad,
        200.0f, 0.0f, &aoa, &rotate, &clamped);
    expect_near_float("rotate seam", rotate * deg_per_rad, 70.0f, 0.01f);

    /* A pure axis changes only its own target. */
    test_camera_scroll_targets(
        baseline_aoa_rad, 90.0f / deg_per_rad, deg_per_rad,
        0.0f, -100.0f, &aoa, &rotate, &clamped);
    expect_near_float("vertical keeps rotate", rotate * deg_per_rad, 90.0f,
                      0.01f);
    expect_near_float("vertical aoa", aoa * deg_per_rad, 335.0f, 0.01f);
    test_camera_scroll_targets(
        baseline_aoa_rad, 90.0f / deg_per_rad, deg_per_rad,
        100.0f, 0.0f, &aoa, &rotate, &clamped);
    expect_near_float("horizontal keeps aoa", aoa * deg_per_rad, 304.0f,
                      0.01f);

    expect_near_float("return min",
                      wc3_dt_camera_scroll_return_duration(
                          90.0f / deg_per_rad, 100.0f / deg_per_rad,
                          deg_per_rad),
                      0.12f, 1e-4f);
    expect_near_float("return nominal",
                      wc3_dt_camera_scroll_return_duration(
                          90.0f / deg_per_rad, 180.0f / deg_per_rad,
                          deg_per_rad),
                      0.5f, 1e-4f);
    expect_near_float("return max",
                      wc3_dt_camera_scroll_return_duration(
                          90.0f / deg_per_rad, 260.0f / deg_per_rad,
                          deg_per_rad),
                      0.6f, 1e-4f);
    expect_near_float("return short way",
                      wc3_dt_camera_scroll_return_duration(
                          350.0f / deg_per_rad, 90.0f / deg_per_rad,
                          deg_per_rad),
                      100.0f / 180.0f, 1e-4f);
}

/* The six stock zoom presets: (AoA in degrees, camera distance).  The executor
 * reads the same pairs from the guest image at BEGIN, so these synthetic
 * values only check the pure interpolation. */
static Wc3CameraScrollLadder stock_zoom_ladder(void)
{
    Wc3CameraScrollLadder ladder;
    memset(&ladder, 0, sizeof ladder);
    const float aoa[6] = { 304.0f, 312.0f, 320.0f, 328.0f, 332.0f, 335.0f };
    const float distance[6] = {
        1650.0f, 1500.0f, 1400.0f, 1300.0f, 1275.0f, 1200.0f
    };
    ladder.count = 6;
    for (int i = 0; i < 6; i++) {
        ladder.point[i].aoa_deg = aoa[i];
        ladder.point[i].distance = distance[i];
    }
    return ladder;
}

static void test_camera_scroll_zoom_ladder(void)
{
    Wc3CameraScrollLadder ladder = stock_zoom_ladder();
    assert(wc3_dt_camera_scroll_ladder_valid(&ladder));

    /* The two ends are the stock far and near presets. */
    expect_near_float("ladder far",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 304.0f),
                      1650.0f, 1e-3f);
    expect_near_float("ladder near",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 335.0f),
                      1200.0f, 1e-3f);

    /* Between presets the distance interpolates, so the eye descends as the
     * tilt grows instead of only pivoting. */
    expect_near_float("ladder mid segment",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 308.0f),
                      1575.0f, 1e-3f);
    expect_near_float("ladder tail segment",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 333.5f),
                      1237.5f, 1e-3f);

    /* Outside the curve the nearest endpoint holds, never extrapolates. */
    expect_near_float("ladder below",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 280.0f),
                      1650.0f, 1e-3f);
    expect_near_float("ladder above",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 350.0f),
                      1200.0f, 1e-3f);

    /* The nearest preset keeps the wheel stepping the right way afterwards. */
    assert(wc3_dt_camera_scroll_nearest_level(&ladder, 304.0f) == 0);
    assert(wc3_dt_camera_scroll_nearest_level(&ladder, 307.0f) == 0);
    assert(wc3_dt_camera_scroll_nearest_level(&ladder, 309.0f) == 1);
    assert(wc3_dt_camera_scroll_nearest_level(&ladder, 333.0f) == 4);
    assert(wc3_dt_camera_scroll_nearest_level(&ladder, 340.0f) == 5);

    /* Distance is not an independent axis: it follows the tilt sample by
     * sample, shrinking monotonically and without steps between presets. */
    float previous = wc3_dt_camera_scroll_distance_for_aoa(&ladder, 304.0f);
    for (int tenth = 3041; tenth <= 3350; tenth++) {
        const float aoa = (float)tenth / 10.0f;
        const float distance =
            wc3_dt_camera_scroll_distance_for_aoa(&ladder, aoa);
        assert(distance <= previous + 1e-6f);
        assert(previous - distance <= 15.0f);
        previous = distance;
    }
    expect_near_float("ladder continuous end", previous, 1200.0f, 1e-3f);

    /* A custom camera slides the whole curve by a constant, so the pairing of
     * tilt and distance keeps the same shape instead of snapping. */
    expect_near_float("ladder shifted",
                      wc3_dt_camera_scroll_distance_for_aoa(&ladder, 320.0f) +
                          200.0f,
                      1600.0f, 1e-3f);

    /* Degenerate input disables distance control instead of misbehaving. */
    Wc3CameraScrollLadder empty;
    memset(&empty, 0, sizeof empty);
    assert(!wc3_dt_camera_scroll_ladder_valid(&empty));
    expect_near_float("ladder invalid",
                      wc3_dt_camera_scroll_distance_for_aoa(&empty, 320.0f),
                      0.0f, 1e-6f);
    assert(wc3_dt_camera_scroll_nearest_level(&empty, 320.0f) == -1);

    Wc3CameraScrollLadder unsorted = stock_zoom_ladder();
    unsorted.point[2].aoa_deg = 300.0f;
    assert(!wc3_dt_camera_scroll_ladder_valid(&unsorted));

    Wc3CameraScrollLadder zero_distance = stock_zoom_ladder();
    zero_distance.point[3].distance = 0.0f;
    assert(!wc3_dt_camera_scroll_ladder_valid(&zero_distance));
}

/* Pinch-to-zoom: the pinch sets the far end of the same distance curve the
 * tilt walks, so the two gestures compose instead of fighting. */
static void test_camera_pinch_math(void)
{
    Wc3CameraScrollLadder ladder = stock_zoom_ladder();
    /* The stock far and near heights are the ladder's own endpoints; the
     * production code reads them from the guest image, so the test does not
     * repeat them either. */
    const float far = wc3_dt_camera_scroll_ladder_far_distance(&ladder);
    const float near = wc3_dt_camera_scroll_ladder_near_distance(&ladder);
    assert(far > near);

    /* The stock height is a no-op: every sample matches the wheel curve. */
    for (int tenth = 3000; tenth <= 3400; tenth += 25) {
        const float aoa = (float)tenth / 10.0f;
        expect_near_float("pinch stock curve",
                          wc3_dt_camera_scroll_distance_for_aoa_height(
                              &ladder, aoa, far),
                          wc3_dt_camera_scroll_distance_for_aoa(&ladder, aoa),
                          1e-3f);
    }

    /* The pinch height is the distance at the standard (farthest) angle.  The
     * near end keeps its stock distance, so a tilt that starts at the minimum
     * eye height stays there and rises to the pinch height at the far angle. */
    expect_near_float("pinch high far",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &ladder, 304.0f, 2000.0f),
                      2000.0f, 1e-3f);
    expect_near_float("pinch high near",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &ladder, 335.0f, 2000.0f),
                      near, 1e-3f);
    /* A stock midpoint scales by the new span: its distance above the near
     * end grows in the same ratio as the far end does. */
    const float stock_mid =
        wc3_dt_camera_scroll_distance_for_aoa(&ladder, 320.0f);
    expect_near_float("pinch high mid",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &ladder, 320.0f, 2000.0f),
                      near + (stock_mid - near) * (2000.0f - near) /
                        (far - near), 1e-3f);

    /* The product floor is 1200.  The stock near endpoint is the same value,
     * so this is also the lowest tilt level. */
    expect_near_float("pinch floor far",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &ladder, 304.0f, 1200.0f), 1200.0f, 1e-3f);
    expect_near_float("pinch floor near",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &ladder, 335.0f, 1200.0f), 1200.0f, 1e-3f);

    /* A pinch below a higher custom near end flattens the curve instead of
     * inverting it: the tilt keeps the chosen height as its floor. */
    Wc3CameraScrollLadder lifted = ladder;
    lifted.point[5].distance = 1500.0f;
    expect_near_float("pinch low far",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &lifted, 304.0f, 1200.0f), 1200.0f, 1e-3f);
    expect_near_float("pinch low near",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &lifted, 335.0f, 1200.0f), 1200.0f, 1e-3f);
    expect_near_float("pinch low mid",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &lifted, 320.0f, 1200.0f), 1200.0f, 1e-3f);

    /* Heights are clamped to the product range. */
    expect_near_float("pinch clamp high",
                      wc3_dt_camera_pinch_height(far, 2.0f, far), 3000.0f,
                      1e-3f);
    expect_near_float("pinch clamp low",
                      wc3_dt_camera_pinch_height(far, 0.5f, far), 1200.0f,
                      1e-3f);

    /* The stock band is a per-sample detent: a sample inside ±100 sticks to
     * the preset, so the eye holds still while the fingers cross the band. */
    expect_near_float("pinch stick high",
                      wc3_dt_camera_pinch_height(far, 1.03f, far), far,
                      1e-3f);
    expect_near_float("pinch stick low",
                      wc3_dt_camera_pinch_height(far, 0.97f, far), far,
                      1e-3f);
    /* The curve takes the already-detented height as given; it must not apply
     * the band a second time. */
    expect_near_float("pinch curve no double snap",
                      wc3_dt_camera_scroll_distance_for_aoa_height(
                          &ladder, 304.0f, 1700.0f), 1700.0f, 1e-3f);
    expect_near_float("pinch just outside snap",
                      wc3_dt_camera_pinch_height(far, 1.07f, far),
                      far * 1.07f, 1e-3f);
    expect_near_float("pinch beyond snap",
                      wc3_dt_camera_pinch_height(far, 1.10f, far),
                      far * 1.10f, 1e-3f);
    expect_near_float("pinch unchanged",
                      wc3_dt_camera_pinch_height(far, 1.0f, far), far,
                      1e-3f);
    /* Outside the band the ratio is applied directly, so a spread grip
     * lowers the eye continuously instead of stepping. */
    expect_near_float("pinch spread",
                      wc3_dt_camera_pinch_height(far, 0.8f, far),
                      far * 0.8f, 1e-3f);
    /* A dropped span sample leaves the chosen height alone. */
    expect_near_float("pinch no sample",
                      wc3_dt_camera_pinch_height(far + 200.0f, 0.0f, far),
                      far + 200.0f, 1e-3f);

    /* The height starts at the ladder's far endpoint, never a literal. */
    assert(wc3_dt_camera_pinch_is_stock(far, far));
    /* Every sample inside the band lands on the preset. */
    assert(wc3_dt_camera_pinch_is_stock(
        wc3_dt_camera_pinch_height(far, 1.05f, far), far));
    assert(!wc3_dt_camera_pinch_is_stock(far * 1.10f, far));
    assert(!wc3_dt_camera_pinch_is_stock(far * 0.8f, far));
}

static void test_camera_pan_amplified_anchor(void)
{
    /* 1.0 is the native anchor: 0x6F399CB0 gets the previous ground point
     * bit for bit, which is the shipped 1:1 drag (prev - now). */
    const float now[3] = { 1234.5f, -678.25f, 42.0f };
    const float prev[3] = { 1200.0f, -700.0f, 42.0f };
    float anchor[3];
    wc3_dt_camera_pan_amplified_anchor(now, prev, 1.0f, anchor);
    assert(memcmp(&anchor[0], &prev[0], sizeof anchor[0]) == 0);
    assert(memcmp(&anchor[1], &prev[1], sizeof anchor[1]) == 0);
    assert(anchor[2] == now[2]);

    /* 0x6F399CB0 applies target -= (now - anchor).  For every factor the
     * applied step must be exactly `factor` times the 1:1 step and keep its
     * sign, so the camera still drags the map against the finger while the
     * cursor stays on it.  Only the world step grows, never the touch point,
     * so the surface edge cannot clip the pan. */
    const float factors[] = { 1.0f, 1.1f, 1.5f, 2.0f, 3.0f, 4.0f };
    for (unsigned f = 0; f < sizeof factors / sizeof factors[0]; f++) {
        wc3_dt_camera_pan_amplified_anchor(now, prev, factors[f], anchor);
        expect_near_float("step x",
                          anchor[0] - now[0],
                          -factors[f] * (now[0] - prev[0]), 1e-3f);
        expect_near_float("step y",
                          anchor[1] - now[1],
                          -factors[f] * (now[1] - prev[1]), 1e-3f);
        /* The height stays on the live unprojection plane; 0x6F391F80 reads
         * frame+0x80 as its unproject height. */
        assert(anchor[2] == now[2]);
    }

    /* A long slide accumulates linearly, with no saturation: the camera ends
     * up `factor` times as far as the finger's own ground travel, in the
     * native direction (against the finger). */
    for (unsigned f = 0; f < sizeof factors / sizeof factors[0]; f++) {
        float camera[3] = { 0.0f, 0.0f, 0.0f };
        float p[3] = { 0.0f, 0.0f, 10.0f };
        for (int step = 1; step <= 40; step++) {
            float q[3] = { 40.0f * (float)step, 25.0f * (float)step, 10.0f };
            wc3_dt_camera_pan_amplified_anchor(q, p, factors[f], anchor);
            for (int i = 0; i < 2; i++)
                camera[i] -= (q[i] - anchor[i]);
            p[0] = q[0];
            p[1] = q[1];
        }
        expect_near_float("pan x", camera[0],
                          -factors[f] * 40.0f * 40.0f, 1e-2f);
        expect_near_float("pan y", camera[1],
                          -factors[f] * 25.0f * 40.0f, 1e-2f);
    }

    /* A reversal answers at once: the step follows the same k-times law, so
     * the camera turns back immediately instead of spending an over-travel. */
    float q[3] = { now[0], now[1], now[2] };
    float back[3] = { prev[0], prev[1], prev[2] };
    wc3_dt_camera_pan_amplified_anchor(back, q, 4.0f, anchor);
    expect_near_float("reversal x", anchor[0] - back[0],
                      -4.0f * (back[0] - q[0]), 1e-3f);
}

/* Production dependencies that the host test replaces. */
uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args);
int hle_android_guest_ok(uint32_t addr, uint32_t size);
int hle_android_guest_committed(uint32_t addr, uint32_t size);
uint32_t hle_guest_alloc(uint32_t size);

static int g_failures;

static void failf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("FAIL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    g_failures++;
}

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond))                                                         \
            failf(__VA_ARGS__);                                              \
    } while (0)

/* DtOrderResult is private to hle_direct_touch.c; pin its public test values
 * so a new enum member cannot silently change what the executor reports. */
enum {
    DT_TEST_ORDER_NONE = 0,
    DT_TEST_ORDER_SELECT = 1,
    DT_TEST_ORDER_UNIT = 2,
    DT_TEST_ORDER_GROUND = 3,
    DT_TEST_ORDER_ATTACK_MOVE = 4,
    DT_TEST_ORDER_FALLBACK = 5
};

static int guest_range(uint32_t addr, uint32_t size)
{
    if (addr < DT_GUEST_BASE)
        return 0;
    const uint32_t off = addr - DT_GUEST_BASE;
    return size <= DT_GUEST_SIZE && off <= DT_GUEST_SIZE - size;
}

int hle_android_guest_ok(uint32_t addr, uint32_t size)
{
    return guest_range(addr, size);
}

/* The shipping executor validates through wc3_guest_ok_fast().  This host
 * fixture does not link guest_memory.c; keep the page map unbuilt so the
 * inline fast path always defers to this out-of-line scan over the same
 * fixture arena. */
uint8_t wc3_guest_page_map[WC3_GUEST_PAGE_COUNT];
int wc3_guest_page_map_ready = 0;
const Wc3GuestArena wc3_guest_arenas[1] = { { 0u, 0u } };
const unsigned wc3_guest_arena_count = 0u;

int wc3_guest_ok_scan(uint32_t addr, uint32_t size)
{
    return guest_range(addr, size);
}

int hle_android_guest_committed(uint32_t addr, uint32_t size)
{
    return guest_range(addr, size);
}

uint32_t hle_guest_alloc(uint32_t size)
{
    return dt_lifted_alloc(size, 16u);
}

/* The shared executor pulls the native right-click fallback into the host
 * link.  Record the replay instead of touching the host input gateway. */
static int g_native_right_clicks;
static float g_native_right_x;
static float g_native_right_y;
static int g_native_right_button;

void hle_android_mouse_press_replay(float nx, float ny, int button)
{
    g_native_right_clicks++;
    g_native_right_x = nx;
    g_native_right_y = ny;
    g_native_right_button = button;
}

int hle_android_mouse_is_down(int button)
{
    (void)button;
    return 0;
}

static void reset_native_right_clicks(void)
{
    g_native_right_clicks = 0;
    g_native_right_x = 0.0f;
    g_native_right_y = 0.0f;
    g_native_right_button = 0;
}

uint8_t wc3_rd8g(uint32_t addr)
{
    return *(volatile uint8_t *)guest_host_ptr(addr);
}

uint16_t wc3_rd16g(uint32_t addr)
{
    return *(volatile uint16_t *)guest_host_ptr(addr);
}

uint32_t wc3_rd32g(uint32_t addr)
{
    return *(volatile uint32_t *)guest_host_ptr(addr);
}

void wc3_wr8g(uint32_t addr, uint8_t value)
{
    *(volatile uint8_t *)guest_host_ptr(addr) = value;
}

void wc3_wr16g(uint32_t addr, uint16_t value)
{
    *(volatile uint16_t *)guest_host_ptr(addr) = value;
}

void wc3_wr32g(uint32_t addr, uint32_t value)
{
    *(volatile uint32_t *)guest_host_ptr(addr) = value;
}

uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args)
{
    const uint32_t sbx = c->ebx, ssi = c->esi;
    const uint32_t sdi = c->edi, sbp = c->ebp;
    const uint32_t sesp = c->esp;

    for (int i = argc - 1; i >= 0; i--)
        push32(c, args[i]);
    push32(c, 0x7EFFFFF6u);
    dispatch(c, fn);

    const uint32_t result = c->eax;
    c->ebx = sbx;
    c->esi = ssi;
    c->edi = sdi;
    c->ebp = sbp;
    c->esp = sesp;
    return result;
}

typedef struct {
    uint32_t target;
    uint32_t source;
    uint32_t target_ability;
    uint32_t source_ability;
    uint32_t vtable;        /* ability vtable */
    uint32_t unit_vtable;   /* target CUnit vtable, deliberately separate */
    uint32_t source_vtable; /* selected-source CUnit vtable */
    uint32_t selection;
    uint32_t node;
    uint32_t desc;
    uint32_t owner;
    uint32_t holder;
    uint32_t manager;
} Scene;

static void init_ability(uint32_t ability, uint32_t vtable, uint32_t owner)
{
    wr32(ability + 0x00u, vtable);
    wr32(ability + 0x24u, 0xFFFFFFFFu);
    wr32(ability + 0x28u, 0xFFFFFFFFu);
    wr32(ability + 0x30u, owner);
    wr32(ability + 0x3Cu, 0u);
    wr32(ability + 0x40u, 0u);
    wr32(ability + 0x44u, 0u);
    /* Native empty cargo-list sentinel.  Without it L_6F496B80 takes the
     * non-empty branch and walks an uninitialized list. */
    wr32(ability + 0x2BCu, 0xFFFFFFFFu);
    wr32(ability + 0x2C0u, 0xFFFFFFFFu);
}

static void init_vtable(uint32_t vt)
{
    wr32(vt + 0x000u, DT_STUB_VT_DTOR);
    wr32(vt + 0x01Cu, DT_STUB_VT_1C);
    wr32(vt + 0x0A0u, DT_STUB_VT_A0);
    wr32(vt + 0x0B8u, DT_STUB_VT_B8);
    wr32(vt + 0x0ECu, DT_STUB_VT_EC);
    wr32(vt + 0x114u, DT_STUB_VT_114);
    wr32(vt + 0x13Cu, DT_STUB_VT_13C);
    wr32(vt + 0x250u, DT_STUB_VT_250);
    wr32(vt + 0x260u, DT_STUB_VT_260);
    wr32(vt + 0x268u, DT_STUB_VT_268);
    wr32(vt + 0x2F8u, DT_STUB_VT_2F8);
    /* Ability-specific slots start empty.  Cargo scenes install them on the
     * ability vtable, never on the unit vtable. */
    wr32(vt + 0x2FCu, 0u);
    wr32(vt + 0x308u, 0u);
}

static int scene_init(Scene *s)
{
    memset(s, 0, sizeof *s);
    dt_lifted_guest_reset();

    s->target = dt_lifted_alloc(0x300u, 0x10u);
    s->source = dt_lifted_alloc(0x300u, 0x10u);
    s->target_ability = dt_lifted_alloc(0x400u, 0x10u);
    s->source_ability = dt_lifted_alloc(0x100u, 0x10u);
    s->vtable = dt_lifted_alloc(0x400u, 0x10u);
    s->unit_vtable = dt_lifted_alloc(0x400u, 0x10u);
    s->source_vtable = dt_lifted_alloc(0x400u, 0x10u);
    s->selection = dt_lifted_alloc(0x300u, 0x10u);
    s->node = dt_lifted_alloc(0x20u, 0x10u);
    s->desc = dt_lifted_alloc(0x100u, 0x10u);
    s->owner = dt_lifted_alloc(0x100u, 0x10u);
    s->holder = dt_lifted_alloc(0x100u, 0x10u);
    s->manager = dt_lifted_alloc(0x100u, 0x10u);
    if (!s->target || !s->source || !s->target_ability ||
        !s->source_ability || !s->vtable || !s->unit_vtable ||
        !s->source_vtable || !s->selection || !s->node ||
        !s->desc || !s->owner || !s->holder || !s->manager) {
        failf("guest allocation failed");
        return 0;
    }

    /* Empty ability lists for both units.  The iterator stubs decide which
     * one returns an ability; the source stays empty in the tap scenario. */
    wr32(s->target + 0x1DCu, 0u);
    wr32(s->target + 0x1E0u, 0u);
    wr32(s->target, s->unit_vtable);
    wr32(s->source + 0x1DCu, 0u);
    wr32(s->source + 0x1E0u, 0u);
    wr32(s->source, s->source_vtable);

    init_ability(s->target_ability, s->vtable, s->owner);
    init_ability(s->source_ability, s->vtable, s->owner);
    /* The native validator queries L_6F4968E0 with its own cargo ability
     * as `this`.  Give the target unit the same native empty cargo-list
     * sentinel; it is not the query object. */
    wr32(s->target + 0x2BCu, 0xFFFFFFFFu);
    wr32(s->target + 0x2C0u, 0xFFFFFFFFu);

    init_vtable(s->vtable);
    init_vtable(s->unit_vtable);
    init_vtable(s->source_vtable);
    /* The source gate belongs to the selected source, not the clicked
     * target.  Different stubs make a wrong-object read observable. */
    wr32(s->unit_vtable + 0x13Cu, DT_STUB_VT_13C_TARGET);
    wr32(s->vtable + 0x13Cu, DT_STUB_VT_13C_TARGET);
    /* Ability queries must use the ability vtable.  Unit vtables answer a
     * sentinel on +0x250/+0x260 so a wrong-object read cannot pass. */
    wr32(s->unit_vtable + 0x250u, DT_STUB_VT_250_UNIT);
    wr32(s->unit_vtable + 0x260u, DT_STUB_VT_260_UNIT);
    wr32(s->source_vtable + 0x250u, DT_STUB_VT_250_UNIT);
    wr32(s->source_vtable + 0x260u, DT_STUB_VT_260_UNIT);

    /* The selection contains the ordinary selected source, not the clicked
     * transport.  This is the distinction the old synthetic scene missed. */
    wr32(s->selection + 0x1F4u, s->node);
    wr32(s->node + 0x04u, 0u);
    wr32(s->node + 0x08u, s->source);

    wr32(s->source + 0x30u, 0x68706561u);
    wr32(s->source + 0x58u, s->owner);

    wr32(s->owner, s->unit_vtable);
    wr32(s->holder, s->unit_vtable);
    wr32(s->desc, s->owner);
    wr32(s->manager + 0x28u, 0u);

    dt_lifted_target_list = s->target + 0x1DCu;
    dt_lifted_iter_ability = s->target_ability;
    dt_lifted_source_list = s->source + 0x1DCu;
    dt_lifted_source_ability = 0u;
    dt_lifted_ability_list = s->target_ability + 0x24u;
    dt_lifted_iter_next = 0u;
    dt_lifted_target_kind = 0u;
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_owner_object = s->owner;
    dt_lifted_holder_object = s->holder;

    wr32(DT_LOCAL_PLAYER_MANAGER, s->manager);
    wr32(DT_SMART_ORDER_GLOBAL, 0xD0012u);
    return 1;
}

static const char *action_name(Wc3DtGestureAction action)
{
    switch (action) {
    case WC3_DT_ACTION_NATIVE_LEFT: return "NATIVE_LEFT";
    case WC3_DT_ACTION_NATIVE_RIGHT: return "NATIVE_RIGHT";
    case WC3_DT_ACTION_SMART_ORDER: return "SMART_ORDER";
    case WC3_DT_ACTION_ATTACK_MOVE: return "ATTACK_MOVE";
    case WC3_DT_ACTION_NONE:
    default: return "NONE";
    }
}

static Wc3DtDecision gesture_decision_for_priority(
    Wc3DtSmartPriority priority)
{
    Wc3DtSelectionVerdict selection = WC3_DT_SELECTION_FALLBACK;
    if (priority == WC3_DT_SMART_HIGH)
        selection = WC3_DT_SELECTION_HIGH;
    else if (priority == WC3_DT_SMART_LOW)
        selection = WC3_DT_SELECTION_LOW;
    return wc3_dt_gesture_decision(
        1, selection, WC3_DT_TARGET_UNKNOWN, WC3_DT_FIELD_TARGET_UNIT);
}

static void print_row(const char *name, Wc3DtSmartPriority priority,
                      Wc3DtGestureAction tap, Wc3DtGestureAction long_tap,
                      int target_calls, int old_calls)
{
    printf("%-30s priority=%-7s tap=%-12s long=%-12s "
           "target_calls=%d old_calls=%d\n",
           name,
           priority == WC3_DT_SMART_HIGH ? "HIGH" :
           priority == WC3_DT_SMART_LOW ? "LOW" : "UNKNOWN",
           action_name(tap), action_name(long_tap),
           target_calls, old_calls);
    fflush(stdout);
}

static void check_gestures(const char *name, Wc3DtSmartPriority priority,
                           Wc3DtGestureAction want_tap,
                           Wc3DtGestureAction want_long)
{
    const Wc3DtDecision decision =
        gesture_decision_for_priority(priority);
    const Wc3DtGestureAction tap = decision.tap_action;
    const Wc3DtGestureAction long_tap = decision.long_action;

    print_row(name, priority, tap, long_tap,
              dt_lifted_target_calls, dt_lifted_old_calls);
    CHECK(tap == want_tap, "%s tap action=%d, want %d", name, (int)tap,
          (int)want_tap);
    CHECK(long_tap == want_long, "%s long action=%d, want %d", name,
          (int)long_tap, (int)want_long);
}

static void check_common(const char *name, const Scene *s,
                         Wc3DtSmartPriority priority,
                         Wc3DtGestureAction want_tap,
                         Wc3DtGestureAction want_long,
                         int recording_260, uint32_t want_order)
{
    check_gestures(name, priority, want_tap, want_long);
    CHECK(dt_lifted_unknown_calls == 0,
          "%s unknown dispatch %08X", name, dt_lifted_unknown_target);
    if (recording_260) {
        CHECK(dt_lifted_last_order == want_order,
              "%s last order=%08X, want %08X", name,
              dt_lifted_last_order, want_order);
        CHECK(dt_lifted_last_source == s->source,
              "%s last source=%08X, want %08X", name,
              dt_lifted_last_source, s->source);
        CHECK(dt_lifted_last_ability_arg == 3u,
              "%s last ability arg=%u, want 3", name,
              dt_lifted_last_ability_arg);
    }
}

/*
 * Wire the selection query to the selected source's own ability.  This lets
 * the selection answer differ from the clicked target's answer, which is the
 * ambiguous-high case: the source resolves to result 0/flag 0 while the
 * target validator may reject the order.
 */
static void scene_source_answer(Scene *s, uint32_t answer, uint32_t flag)
{
    dt_lifted_source_ability = s->source_ability;
    dt_lifted_source_answer = answer;
    dt_lifted_source_flag = flag;
}

/*
 * Install a separate vtable for the selected source's ability so its +0x250
 * leaf can answer differently from the clicked target's +0x250 leaf.  The
 * selection-wide query 0x6F293FB0 reaches this leaf; the target descriptor
 * query 0x6F69E040 keeps the shared target leaf.
 */
static int scene_source_vtable(Scene *s)
{
    const uint32_t vtable = dt_lifted_alloc(0x400u, 0x10u);
    if (!vtable) {
        failf("source vtable allocation failed");
        return 0;
    }
    for (uint32_t off = 0; off < 0x400u; off += 4u)
        wr32(vtable + off, rd32(s->vtable + off));
    wr32(vtable + 0x250u, DT_STUB_VT_250_SOURCE);
    wr32(s->source_ability, vtable);
    dt_lifted_source_ability = s->source_ability;
    return 1;
}

/*
 * The transport/cargo/rally-mine scenario group lives in
 * direct_touch_production_scenarios.h (R4 split) and is included here so
 * it shares the scene/check helpers and translation-unit state above.
 */
#include "direct_touch_production_scenarios.h"

static void scenario_cargo_source_gate_reject(void)
{
    scenario_cargo_source_gate_reject_owned("cargo_source_gate_reject", 0u,
                                            0u);
}

/*
 * Controlled-selection gate.  Even with a target shape that would otherwise
 * order (empty Burrow: native validator 0x52), a selection that is not
 * controlled or is empty must take the native fallback without asking the
 * source or target validators.  This catches removal of the owner gate
 * independently of the pure priority truth table.  The returned priority is
 * UNKNOWN for both; the gesture policy turns that into select/select for an
 * uncontrolled selection.
 */
static void scenario_owner_gate(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;
    dt_lifted_capacity_answer = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtDecision uncontrolled_decision = wc3_dt_test_smart_decide(
        &c, s.selection, s.source, 1, 0, s.target);
    const Wc3DtSmartPriority uncontrolled = uncontrolled_decision.priority;
    CHECK(uncontrolled == WC3_DT_SMART_UNKNOWN,
          "owner_gate uncontrolled priority=%d, want UNKNOWN",
          (int)uncontrolled);
    CHECK(dt_lifted_source_iter_calls == 0 &&
              dt_lifted_source_calls == 0 &&
              dt_lifted_target_calls == 0 &&
              dt_lifted_old_calls == 0 &&
              dt_lifted_capacity_calls == 0,
          "owner_gate uncontrolled queries source=%d target=%d old=%d "
          "capacity=%d, want all 0",
          dt_lifted_source_calls, dt_lifted_target_calls,
          dt_lifted_old_calls, dt_lifted_capacity_calls);
    const Wc3DtGestureAction uncontrolled_tap =
        uncontrolled_decision.tap_action;
    const Wc3DtGestureAction uncontrolled_long =
        uncontrolled_decision.long_action;
    CHECK(uncontrolled_tap == WC3_DT_ACTION_NATIVE_LEFT,
          "owner_gate uncontrolled tap=%d, want NATIVE_LEFT",
          (int)uncontrolled_tap);
    CHECK(uncontrolled_long == WC3_DT_ACTION_NATIVE_LEFT,
          "owner_gate uncontrolled long=%d, want NATIVE_LEFT",
          (int)uncontrolled_long);

    const Wc3DtSmartPriority empty = test_decide(
        &c, s.selection, s.source, 0, 1, s.target);
    CHECK(empty == WC3_DT_SMART_UNKNOWN,
          "owner_gate empty selection priority=%d, want UNKNOWN",
          (int)empty);
    CHECK(dt_lifted_source_iter_calls == 0 &&
              dt_lifted_source_calls == 0 &&
              dt_lifted_target_calls == 0 &&
              dt_lifted_old_calls == 0 &&
              dt_lifted_capacity_calls == 0,
          "owner_gate empty selection queries source=%d target=%d old=%d "
          "capacity=%d, want all 0",
          dt_lifted_source_calls, dt_lifted_target_calls,
          dt_lifted_old_calls, dt_lifted_capacity_calls);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "owner_gate flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
}

/*
 * Live Peon + roomy Burrow case, following
 * DIRECT_TOUCH_TARGET_ACTION_GESTURE_SYSTEM §14: source 0xDC/flag 1,
 * generic unit/descriptor 0xDD, named Cargo validator 6F4965D0 answering
 * raw 0 on the game-resolved load order 0xD000F.  The checked slot path
 * returns 0 with out -1, so tap issues the load and long tap selects.  The
 * native entry stays at 0 because the +0x268 gate is blocked outside the
 * native dispatch; production must call the named validator directly (gate
 * calls == 0) and must not fall back to a native right-click.
 */
static void scenario_burrow_peon_room_live(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    /* Install the named validator so the production adapter exercises the
     * direct Cargo path.  The generic validators already answered 0xDD; the
     * raw 0 from the resolved load order is the target-execution accept. */
    wr32(s.vtable + 0x2FCu, DT_VA_CARGO_HOLD_VALIDATOR);
    wr32(s.vtable + 0x308u, DT_VA_CARGO_KIND_HOLD);
    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    /* Historical empty-Burrow accept metadata.  This row keeps the checked
     * raw-zero selected-slot shape; the 2026-12-02 Burrow capture's
     * 0xDD/-1 empty-list shape is accepted by the zero-gated Cargo policy. */
    wr32(s.target_ability + 0x20u, 0x80090u);
    wr32(s.source + 0x15Cu, 0u);
    wr32(s.source + 0x158u, 0u);
    wr32(0x6FCD52F0u, 1u);
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDDu;
    dt_lifted_capacity_answer = 0u;
    /* Device trace: the later +0x268 order gate is blocked (the entry
     * answers 0), but the validator's capacity query accepted the source.
     * Keep the gate blocked to prove the decision no longer reads it. */
    dt_lifted_cargo_gate_answer = 1u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;
    dt_lifted_result_predicate_answer = 0u;
    dt_lifted_cargo_slot_answer = 0u;
    dt_lifted_cargo_slot_ret = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "burrow_peon_room_live priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_source_iter_calls == 1,
          "burrow_peon_room_live source list calls=%d, want 1 "
          "(per-unit only)", dt_lifted_source_iter_calls);
    CHECK(dt_lifted_source_calls == 1,
          "burrow_peon_room_live source +0x260 calls=%d, want 1 "
          "(per-unit base)", dt_lifted_source_calls);
    CHECK(dt_lifted_old_calls == 1,
          "burrow_peon_room_live +0x250 calls=%d, want 1 "
          "(target descriptor only)", dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == 2,
          "burrow_peon_room_live +0x260 calls=%d, want 2 "
          "(source per-unit + target unit)", dt_lifted_target_calls);
    CHECK(dt_lifted_owner_check_calls == 0,
          "burrow_peon_room_live smart-order owner gate calls=%d, want 0",
          dt_lifted_owner_check_calls);
    CHECK(wc3_dt_test_capacity_calls == 1,
          "burrow_peon_room_live capacity check calls=%d, want 1",
          wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_cargo_kind_real_calls == 1,
          "burrow_peon_room_live real cargo kind calls=%d, want 1",
          dt_lifted_cargo_kind_real_calls);
    CHECK(dt_lifted_cargo_kind_this == s.target_ability,
          "burrow_peon_room_live cargo kind this=%08X, want target ability %08X",
          dt_lifted_cargo_kind_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_this == s.target_ability,
          "burrow_peon_room_live capacity this=%08X, want cargo ability "
          "%08X", wc3_dt_test_capacity_this, s.target_ability);
    CHECK(wc3_dt_test_capacity_this != s.target,
          "burrow_peon_room_live capacity this=%08X must not be target %08X",
          wc3_dt_test_capacity_this, s.target);
    CHECK(wc3_dt_test_capacity_ret == 0u,
          "burrow_peon_room_live capacity ret=%08X, want 00000000",
          wc3_dt_test_capacity_ret);
    CHECK(wc3_dt_test_capacity_out == 0u,
          "burrow_peon_room_live capacity out=%08X, want 00000000",
          wc3_dt_test_capacity_out);
    CHECK(dt_lifted_cargo_gate_calls == 0,
          "burrow_peon_room_live cargo entry +0x268 calls=%d, want 0 "
          "(production must call the named validator directly)",
          dt_lifted_cargo_gate_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "burrow_peon_room_live unknown dispatch %08X",
          dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "burrow_peon_room_live flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common("burrow_peon_room_live", &s, priority,
                 WC3_DT_ACTION_SMART_ORDER, WC3_DT_ACTION_NATIVE_LEFT,
                 1, 0xD0003u);

    /* Device regression: 0x6F394B90 dispatches the Peon load and leaves eax
     * zero.  The tap executor must not read that zero as "the unit event did
     * not run" and replay a native right-click; that replay selects the
     * Burrow instead of issuing the order.  This host stub models the device
     * return, not a new lifted body. */
    const uint32_t scratch = dt_lifted_alloc(0x100u, 0x10u);
    const uint32_t mode = dt_lifted_alloc(0x40u, 0x10u);
    CHECK(scratch != 0u && mode != 0u,
          "burrow_peon_room_live tap scene allocation failed");
    const uint32_t native_result =
        wc3_dt_test_tap_unit_order(&c, mode, scratch, s.target, 0u);
    CHECK(dt_lifted_unit_event_calls == 1,
          "burrow_peon_room_live unit event calls=%d, want 1",
          dt_lifted_unit_event_calls);
    CHECK(dt_lifted_unit_order_calls == 1,
          "burrow_peon_room_live unit order calls=%d, want 1",
          dt_lifted_unit_order_calls);
    CHECK(dt_lifted_unit_order_target == s.target,
          "burrow_peon_room_live unit order event target=%08X, want %08X",
          dt_lifted_unit_order_target, s.target);
    CHECK(dt_lifted_unit_order_button == 4u,
          "burrow_peon_room_live unit order event button=%u, want 4 "
          "(right button)", dt_lifted_unit_order_button);
    CHECK(native_result == 0u,
          "burrow_peon_room_live tap unit order returned %u, want the "
          "device's zero", native_result);
    CHECK(!wc3_dt_test_tap_unit_uses_native_fallback(native_result),
          "burrow_peon_room_live tap unit order returned 0; "
          "tap replays a native right-click and selects the Burrow");
}

/*
 * Live descriptor-accepting target case.  The unit-target base is the same
 * 0xDC/flag 1 marker as the Burrow, and the target descriptor validator
 * accepts with 0.  The target's own +0x260 validator also accepts with 0, so
 * the target has a descriptor ability: tap selects, long tap orders.  This
 * is the building/Return Resources shape; the descriptorless transport shape
 * is covered by transport_live_empty.
 */
static void scenario_ordinary_unit_live(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "ordinary_unit_live priority=%d, want LOW", (int)priority);
    CHECK(dt_lifted_source_iter_calls == 1,
          "ordinary_unit_live source list calls=%d, want 1 "
          "(per-unit only)", dt_lifted_source_iter_calls);
    CHECK(dt_lifted_source_calls == 1,
          "ordinary_unit_live source +0x260 calls=%d, want 1 "
          "(per-unit base)", dt_lifted_source_calls);
    CHECK(dt_lifted_old_calls == 1,
          "ordinary_unit_live +0x250 calls=%d, want 1 "
          "(target descriptor only)", dt_lifted_old_calls);
    CHECK(dt_lifted_target_calls == 2,
          "ordinary_unit_live +0x260 calls=%d, want 2 "
          "(source per-unit + target unit)", dt_lifted_target_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "ordinary_unit_live unknown dispatch %08X",
          dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "ordinary_unit_live flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common("ordinary_unit_live", &s, priority,
                 WC3_DT_ACTION_NATIVE_LEFT,
                 WC3_DT_ACTION_SMART_ORDER, 0, 0u);
}

/*
 * Device regression: t=115885535, selected wisps tap an `eaom` Tree of War.
 * The target's +0x2FC belongs to CAbilityAttack (6FADB5A4 / 6F4965D0), not
 * CAbilityCargoHold.  The old Cargo adapter matched the validator address,
 * asked the Attack capacity helper, and lifted the generic 0/0 refusal to an
 * execution accept.  The class gate must skip the Cargo query entirely and
 * keep the tap at LOW/SELECT/ORDER.
 */
static void scenario_eaom_attack_not_cargo(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    wr32(s.vtable + 0x2FCu, DT_VA_ATTACK_VALIDATOR);
    dt_lifted_probe_target_kind = 0u;
    dt_lifted_source_answer = 0xDCu;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0u;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0u;
    /* The Attack helper would return this raw-zero shape.  It must never be
     * queried for this target after the class gate is in place. */
    dt_lifted_capacity_answer = 0u;
    dt_lifted_owner_check_answer = 0u;
    dt_lifted_loadable_answer = 0u;
    dt_lifted_result_predicate_answer = 0u;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_LOW,
          "eaom_attack_not_cargo priority=%d, want LOW", (int)priority);
    CHECK(wc3_dt_test_capacity_calls == 0,
          "eaom_attack_not_cargo capacity calls=%d, want 0; "
          "CAbilityAttack is not Cargo Hold", wc3_dt_test_capacity_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "eaom_attack_not_cargo unknown dispatch %08X",
          dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "eaom_attack_not_cargo flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common("eaom_attack_not_cargo", &s, priority,
                 WC3_DT_ACTION_NATIVE_LEFT,
                 WC3_DT_ACTION_SMART_ORDER, 0, 0u);
}

/*
 * Nonzero HIGH with the flag set is an unambiguous ability order.  It must
 * keep the tap-order layout without paying for a target query.
 */
static void scenario_unambiguous_high(void)
{
    Scene s;
    if (!scene_init(&s))
        return;

    if (!scene_source_vtable(&s))
        return;

    wr32(DT_SMART_ORDER_GLOBAL, 0xD0003u);
    dt_lifted_source_answer = 0x10u;
    dt_lifted_source_flag = 1u;
    dt_lifted_source_concrete_answer = 0xDDu;
    dt_lifted_unit_answer = 0xDDu;
    dt_lifted_unit_flag = 0u;
    dt_lifted_desc_answer = 0xDCu;

    const uint32_t old_flag = 0x77u;
    wr32(DT_SMART_FLAG_GLOBAL, old_flag);

    CPU c;
    dt_lifted_cpu_init(&c);
    const Wc3DtSmartPriority priority = test_decide(
        &c, s.selection, s.source, 1, 1, s.target);

    CHECK(priority == WC3_DT_SMART_HIGH,
          "ordered_unit priority=%d, want HIGH", (int)priority);
    CHECK(dt_lifted_source_calls == 1,
          "ordered_unit source +0x260 calls=%d, want 1 "
          "(per-unit base)", dt_lifted_source_calls);
    CHECK(dt_lifted_target_calls == 1,
          "ordered_unit +0x260 calls=%d, want 1 "
          "(source per-unit only)", dt_lifted_target_calls);
    CHECK(dt_lifted_old_calls == 0,
          "ordered_unit old +0x250 calls=%d, want 0 (no target query)",
          dt_lifted_old_calls);
    CHECK(dt_lifted_unknown_calls == 0,
          "ordered_unit unknown dispatch %08X", dt_lifted_unknown_target);
    CHECK(rd32(DT_SMART_FLAG_GLOBAL) == old_flag,
          "ordered_unit flag=%08X, want %08X",
          rd32(DT_SMART_FLAG_GLOBAL), old_flag);
    check_common("ordered_unit", &s, priority, WC3_DT_ACTION_SMART_ORDER,
                 WC3_DT_ACTION_NATIVE_LEFT, 0, 0u);
}

/*
 * The attack executor has no synthetic A key and no deferred click.  It calls
 * the native point-order wrapper with exactly seven stack arguments.  Pin the
 * order id, world-point bits, point discriminator and the prep flag bit here;
 * the wrapper's own body is not part of the curated fixture.
 */
static void scenario_attack_point_order(void)
{
    dt_lifted_guest_reset();
    CPU c;
    dt_lifted_cpu_init(&c);
    const uint32_t mode = 0x1234ABCDu;
    const uint32_t wx = 0x41200000u; /* 10.0f */
    const uint32_t wy = 0xC1200000u; /* -10.0f */

    wc3_dt_test_order_attack_point(&c, mode, wx, wy);

    CHECK(dt_lifted_point_order_calls == 1,
          "attack_point_order calls=%d, want 1",
          dt_lifted_point_order_calls);
    CHECK(dt_lifted_point_order_this == mode,
          "attack_point_order this=%08X, want mode %08X",
          dt_lifted_point_order_this, mode);
    CHECK(dt_lifted_point_order_args[0] == 0xD000Fu,
          "attack_point_order order=%08X, want 000D000F",
          dt_lifted_point_order_args[0]);
    CHECK(dt_lifted_point_order_args[1] == 0u,
          "attack_point_order a1=%08X, want 0",
          dt_lifted_point_order_args[1]);
    CHECK(dt_lifted_point_order_args[2] == wx,
          "attack_point_order wx=%08X, want %08X",
          dt_lifted_point_order_args[2], wx);
    CHECK(dt_lifted_point_order_args[3] == wy,
          "attack_point_order wy=%08X, want %08X",
          dt_lifted_point_order_args[3], wy);
    CHECK(dt_lifted_point_order_args[4] == 0u,
          "attack_point_order a4=%08X, want 0",
          dt_lifted_point_order_args[4]);
    CHECK(dt_lifted_point_order_args[5] == 6u,
          "attack_point_order a5=%08X, want point target 6",
          dt_lifted_point_order_args[5]);
    CHECK(dt_lifted_point_order_args[6] == 0x1u,
          "attack_point_order flags=%08X, want prep bit 1",
          dt_lifted_point_order_args[6]);
    CHECK(dt_lifted_unknown_calls == 0,
          "attack_point_order unknown dispatch %08X",
          dt_lifted_unknown_target);
}

/*
 * The direct attack call must carry the native point-order modifier word.
 * The native ground path sets bit 3 whenever the selection holds more than one
 * unit and the primary is not special, and adds bit 4 when the mode's
 * formation setting is on.  Bit 0 follows 0x6F0731A0(0) and bit 2 follows
 * 0x6F3B03C0(mode).  Dropping bit 3/bit 4 is what turns one group point order
 * into independent per-unit orders.
 */
static void scenario_attack_point_group_flags(void)
{
    dt_lifted_guest_reset();
    const uint32_t manager = dt_lifted_alloc(0x100u, 4u);
    const uint32_t player = dt_lifted_alloc(0x100u, 4u);
    const uint32_t selection = dt_lifted_alloc(0x300u, 4u);
    const uint32_t unit = dt_lifted_alloc(0x100u, 4u);
    if (!manager || !player || !selection || !unit) {
        failf("attack_point_group_flags allocation failed");
        return;
    }

    const uint32_t mode = 0x1234ABCDu;
    wr32(manager + 0x28u, 0u);
    wr32(player + 0x34u, selection);
    wr32(selection + 0x1F8u, 2u);
    dt_lifted_player_object = player;
    dt_lifted_selection_count = 2u;
    dt_lifted_selection_primary = unit;

    CPU c;
    dt_lifted_cpu_init(&c);

    uint32_t flags = wc3_dt_test_point_order_flags(&c, mode, manager);
    CHECK(flags == 0x9u,
          "point_order_flags group=%08X, want prep|group 00000009", flags);

    dt_lifted_group_mode = 1u;
    flags = wc3_dt_test_point_order_flags(&c, mode, manager);
    CHECK(flags == 0x19u,
          "point_order_flags formation=%08X, want 00000019", flags);
    dt_lifted_group_mode = 0u;

    dt_lifted_primary_special = 1u;
    flags = wc3_dt_test_point_order_flags(&c, mode, manager);
    CHECK(flags == 0x1u,
          "point_order_flags special primary=%08X, want 00000001", flags);
    dt_lifted_primary_special = 0u;

    dt_lifted_selection_count = 1u;
    flags = wc3_dt_test_point_order_flags(&c, mode, manager);
    CHECK(flags == 0x1u,
          "point_order_flags single unit=%08X, want 00000001", flags);

    dt_lifted_order_mode_flag = 1u;
    flags = wc3_dt_test_point_order_flags(&c, mode, manager);
    CHECK(flags == 0x5u,
          "point_order_flags mode flag=%08X, want 00000005", flags);
}

/*
 * The release identity check is followed by a live order-source check.  A
 * neutral owner or an uncontrollable primary must not reach the point-order
 * wrapper, and an empty selection must fail before the primary is read.
 */
static void scenario_attack_selection_guard(void)
{
    dt_lifted_guest_reset();
    const uint32_t manager = dt_lifted_alloc(0x100u, 4u);
    const uint32_t player = dt_lifted_alloc(0x100u, 4u);
    const uint32_t selection = dt_lifted_alloc(0x300u, 4u);
    const uint32_t unit = dt_lifted_alloc(0x100u, 4u);
    if (!manager || !player || !selection || !unit) {
        failf("attack_selection_guard allocation failed");
        return;
    }

    wr32(manager + 0x28u, 0u);
    wr32(player + 0x34u, selection);
    wr32(selection + 0x1F8u, 1u);
    wr32(unit + 0x58u, 0u); /* playable owner */
    dt_lifted_player_object = player;
    dt_lifted_selection_count = 1u;
    dt_lifted_selection_primary = unit;
    dt_lifted_unit_controllable = 1u;

    CPU c;
    dt_lifted_cpu_init(&c);
    CHECK(wc3_dt_test_attack_selection_allowed(&c, manager) == 1,
          "attack_selection_guard rejected a controllable playable selection");

    wr32(unit + 0x58u, 12u); /* neutral owner */
    CHECK(wc3_dt_test_attack_selection_allowed(&c, manager) == 0,
          "attack_selection_guard accepted a neutral owner");

    wr32(unit + 0x58u, 0u);
    dt_lifted_unit_controllable = 0u;
    CHECK(wc3_dt_test_attack_selection_allowed(&c, manager) == 0,
          "attack_selection_guard accepted an uncontrollable primary");

    dt_lifted_unit_controllable = 1u;
    dt_lifted_selection_count = 0u;
    CHECK(wc3_dt_test_attack_selection_allowed(&c, manager) == 0,
          "attack_selection_guard accepted an empty selection");

    dt_lifted_selection_count = 1u;
    dt_lifted_selection_primary = 0u;
    CHECK(wc3_dt_test_attack_selection_allowed(&c, manager) == 0,
          "attack_selection_guard accepted a missing primary");
    CHECK(dt_lifted_feedback_calls == 0,
          "attack_selection_guard feedback calls=%d, want 0",
          dt_lifted_feedback_calls);
}

static int executor_scene(uint32_t *ui, uint32_t *world, uint32_t *mode)
{
    dt_lifted_guest_reset();
    *ui = dt_lifted_alloc(0x1000u, 4u);
    *world = dt_lifted_alloc(0x1000u, 4u);
    *mode = dt_lifted_alloc(0x100u, 4u);
    if (!*ui || !*world || !*mode) {
        failf("executor_scene allocation failed");
        return 0;
    }
    /* The right-button pick needs the select gate; the alt gate stays off so
     * dt_init_pick cannot add the terrain-only pick bit. */
    wr32(*world + 0x1A4u, 4u);
    wr32(*world + 0x1A8u, 0u);
    return 1;
}

/*
 * The left pick saw terrain and chose SMART_ORDER.  The execution-time right
 * pick sees the tree as an object, so the old native right-click route must
 * run instead of a ground move.  The 0x212 pick flags prove button=4 (no
 * left-only 0x20/0x04 bits).
 */
static void scenario_tap_tree_right_pick_fallback(void)
{
    uint32_t ui = 0u;
    uint32_t world = 0u;
    uint32_t mode = 0u;
    if (!executor_scene(&ui, &world, &mode)) return;
    reset_native_right_clicks();

    const uint32_t plan_wx = 0x41200000u; /* 10.0f */
    const uint32_t plan_wy = 0x41A00000u; /* 20.0f */
    const uint32_t tree_wx = 0x41C00000u; /* 24.0f */
    const uint32_t tree_wy = 0x42000000u; /* 32.0f */
    dt_lifted_input_x = plan_wx;
    dt_lifted_input_y = plan_wy;
    dt_lifted_pick_result = 1u;
    dt_lifted_pick_object = 0x12345678u;
    dt_lifted_pick_wx = tree_wx;
    dt_lifted_pick_wy = tree_wy;
    dt_lifted_pick_wz = 0u;

    CPU c;
    dt_lifted_cpu_init(&c);
    const int result = wc3_dt_test_execute_plan(
        &c, ui, world, 0u, mode, WC3_DT_ACTION_SMART_ORDER,
        WC3_DT_CACHED_TERRAIN, plan_wx, plan_wy, 0u, 0u, 0.5f, 0.5f,
        1024u, 768u);

    CHECK(result == DT_TEST_ORDER_FALLBACK,
          "tree_right_pick result=%d, want fallback", result);
    CHECK(dt_lifted_pick_calls == 1,
          "tree_right_pick pick calls=%d, want 1",
          dt_lifted_pick_calls);
    CHECK(dt_lifted_pick_flags == 0x212u,
          "tree_right_pick pick flags=%08X, want right-button 00000212",
          dt_lifted_pick_flags);
    CHECK(dt_lifted_ground_order_calls == 0,
          "tree_right_pick ground calls=%d, want 0",
          dt_lifted_ground_order_calls);
    CHECK(g_native_right_clicks == 1,
          "tree_right_pick native clicks=%d, want 1",
          g_native_right_clicks);
    CHECK(g_native_right_button == 2,
          "tree_right_pick native button=%d, want right",
          g_native_right_button);
    CHECK(g_native_right_x == 0.5f && g_native_right_y == 0.5f,
          "tree_right_pick native point=%.3f,%.3f, want 0.5,0.5",
          g_native_right_x, g_native_right_y);
}

/* A right pick that still sees terrain keeps the existing ground smart order,
 * using the right pick's world point. */
static void scenario_tap_terrain_right_pick_terrain(void)
{
    uint32_t ui = 0u;
    uint32_t world = 0u;
    uint32_t mode = 0u;
    if (!executor_scene(&ui, &world, &mode)) return;
    reset_native_right_clicks();

    const uint32_t plan_wx = 0x41200000u;
    const uint32_t plan_wy = 0x41A00000u;
    const uint32_t right_wx = 0x41C00000u;
    const uint32_t right_wy = 0x42000000u;
    dt_lifted_input_x = plan_wx;
    dt_lifted_input_y = plan_wy;
    dt_lifted_pick_result = 2u;
    dt_lifted_pick_object = 0u;
    dt_lifted_pick_wx = right_wx;
    dt_lifted_pick_wy = right_wy;
    dt_lifted_pick_wz = 0u;

    CPU c;
    dt_lifted_cpu_init(&c);
    const int result = wc3_dt_test_execute_plan(
        &c, ui, world, 0u, mode, WC3_DT_ACTION_SMART_ORDER,
        WC3_DT_CACHED_TERRAIN, plan_wx, plan_wy, 0u, 0u, 0.5f, 0.5f,
        1024u, 768u);

    CHECK(result == DT_TEST_ORDER_GROUND,
          "terrain_right_pick result=%d, want ground", result);
    CHECK(dt_lifted_ground_order_calls == 1,
          "terrain_right_pick ground calls=%d, want 1",
          dt_lifted_ground_order_calls);
    CHECK(dt_lifted_ground_order_args[0] == right_wx,
          "terrain_right_pick wx=%08X, want right pick %08X",
          dt_lifted_ground_order_args[0], right_wx);
    CHECK(dt_lifted_ground_order_args[1] == right_wy,
          "terrain_right_pick wy=%08X, want right pick %08X",
          dt_lifted_ground_order_args[1], right_wy);
    CHECK(g_native_right_clicks == 0,
          "terrain_right_pick native clicks=%d, want 0",
          g_native_right_clicks);
    CHECK(dt_lifted_marker_calls == 0,
          "terrain_right_pick marker calls=%d, want 0",
          dt_lifted_marker_calls);
}

/* A failed right pick must not post an empty native click; it keeps the
 * current move at the plan point. */
static void scenario_tap_terrain_right_pick_no_hit(void)
{
    uint32_t ui = 0u;
    uint32_t world = 0u;
    uint32_t mode = 0u;
    if (!executor_scene(&ui, &world, &mode)) return;
    reset_native_right_clicks();

    const uint32_t plan_wx = 0x41200000u;
    const uint32_t plan_wy = 0x41A00000u;
    dt_lifted_input_x = plan_wx;
    dt_lifted_input_y = plan_wy;
    dt_lifted_pick_result = 0u;
    dt_lifted_pick_object = 0u;

    CPU c;
    dt_lifted_cpu_init(&c);
    const int result = wc3_dt_test_execute_plan(
        &c, ui, world, 0u, mode, WC3_DT_ACTION_SMART_ORDER,
        WC3_DT_CACHED_TERRAIN, plan_wx, plan_wy, 0u, 0u, 0.5f, 0.5f,
        1024u, 768u);

    CHECK(result == DT_TEST_ORDER_GROUND,
          "terrain_no_hit result=%d, want ground", result);
    CHECK(dt_lifted_ground_order_calls == 1,
          "terrain_no_hit ground calls=%d, want 1",
          dt_lifted_ground_order_calls);
    CHECK(dt_lifted_ground_order_args[0] == plan_wx,
          "terrain_no_hit wx=%08X, want plan %08X",
          dt_lifted_ground_order_args[0], plan_wx);
    CHECK(dt_lifted_ground_order_args[1] == plan_wy,
          "terrain_no_hit wy=%08X, want plan %08X",
          dt_lifted_ground_order_args[1], plan_wy);
    CHECK(g_native_right_clicks == 0,
          "terrain_no_hit native clicks=%d, want 0",
          g_native_right_clicks);
}

/*
 * The direct attack path must issue the point order and then call the native
 * marker 0x6F380FD0 with the same world point and attack order id.  The call
 * sequence is part of the contract: the marker follows the order.
 */
static void scenario_attack_marker_after_point_order(void)
{
    uint32_t ui = 0u;
    uint32_t world = 0u;
    uint32_t mode = 0u;
    if (!executor_scene(&ui, &world, &mode)) return;

    const uint32_t manager = dt_lifted_alloc(0x100u, 4u);
    const uint32_t player = dt_lifted_alloc(0x100u, 4u);
    const uint32_t selection = dt_lifted_alloc(0x300u, 4u);
    const uint32_t unit = dt_lifted_alloc(0x100u, 4u);
    if (!manager || !player || !selection || !unit) {
        failf("attack_marker allocation failed");
        return;
    }

    wr32(manager + 0x28u, 0u);
    wr32(player + 0x34u, selection);
    wr32(selection + 0x1F8u, 1u);
    wr32(unit + 0x58u, 0u); /* playable owner */
    dt_lifted_player_object = player;
    dt_lifted_selection_count = 1u;
    dt_lifted_selection_primary = unit;
    dt_lifted_unit_controllable = 1u;

    const uint32_t wx = 0x41200000u; /* 10.0f */
    const uint32_t wy = 0xC1200000u; /* -10.0f */
    CPU c;
    dt_lifted_cpu_init(&c);
    const int result = wc3_dt_test_execute_plan(
        &c, ui, world, manager, mode, WC3_DT_ACTION_ATTACK_MOVE,
        WC3_DT_CACHED_TERRAIN, wx, wy, 0u, 0u, 0.5f, 0.5f, 1024u, 768u);

    CHECK(result == DT_TEST_ORDER_ATTACK_MOVE,
          "attack_marker result=%d, want attack-move", result);
    CHECK(dt_lifted_point_order_calls == 1,
          "attack_marker point calls=%d, want 1",
          dt_lifted_point_order_calls);
    CHECK(dt_lifted_marker_calls == 1,
          "attack_marker marker calls=%d, want 1",
          dt_lifted_marker_calls);
    CHECK(dt_lifted_marker_this == world,
          "attack_marker this=%08X, want world %08X",
          dt_lifted_marker_this, world);
    CHECK(dt_lifted_marker_order == 0xD000Fu,
          "attack_marker order=%08X, want 000D000F",
          dt_lifted_marker_order);
    CHECK(dt_lifted_marker_point_xyz[0] == wx,
          "attack_marker wx=%08X, want %08X",
          dt_lifted_marker_point_xyz[0], wx);
    CHECK(dt_lifted_marker_point_xyz[1] == wy,
          "attack_marker wy=%08X, want %08X",
          dt_lifted_marker_point_xyz[1], wy);
    CHECK(dt_lifted_marker_point_xyz[2] == 0u,
          "attack_marker wz=%08X, want 0",
          dt_lifted_marker_point_xyz[2]);
    CHECK(dt_lifted_point_order_seq > 0 &&
              dt_lifted_marker_seq > dt_lifted_point_order_seq,
          "attack_marker sequence point=%d marker=%d, want marker after",
          dt_lifted_point_order_seq, dt_lifted_marker_seq);
    CHECK(dt_lifted_feedback_calls == 1,
          "attack_marker feedback calls=%d, want 1",
          dt_lifted_feedback_calls);
    CHECK(dt_lifted_feedback_this == unit,
          "attack_marker feedback this=%08X, want primary %08X",
          dt_lifted_feedback_this, unit);
    CHECK(dt_lifted_feedback_seq > dt_lifted_marker_seq,
          "attack_marker sequence marker=%d feedback=%d, want feedback after",
          dt_lifted_marker_seq, dt_lifted_feedback_seq);
}

/* Smart ground uses the native ground-order path; the executor must not add
 * an attack marker of its own. */
static void scenario_attack_marker_not_called_for_smart_ground(void)
{
    uint32_t ui = 0u;
    uint32_t world = 0u;
    uint32_t mode = 0u;
    if (!executor_scene(&ui, &world, &mode)) return;
    reset_native_right_clicks();

    const uint32_t plan_wx = 0x41200000u;
    const uint32_t plan_wy = 0x41A00000u;
    dt_lifted_input_x = plan_wx;
    dt_lifted_input_y = plan_wy;
    dt_lifted_pick_result = 2u;
    dt_lifted_pick_wx = plan_wx;
    dt_lifted_pick_wy = plan_wy;

    CPU c;
    dt_lifted_cpu_init(&c);
    const int result = wc3_dt_test_execute_plan(
        &c, ui, world, 0u, mode, WC3_DT_ACTION_SMART_ORDER,
        WC3_DT_CACHED_TERRAIN, plan_wx, plan_wy, 0u, 0u, 0.5f, 0.5f,
        1024u, 768u);

    CHECK(result == DT_TEST_ORDER_GROUND,
          "smart_ground_marker result=%d, want ground", result);
    CHECK(dt_lifted_ground_order_calls == 1,
          "smart_ground_marker ground calls=%d, want 1",
          dt_lifted_ground_order_calls);
    CHECK(dt_lifted_point_order_calls == 0,
          "smart_ground_marker point calls=%d, want 0",
          dt_lifted_point_order_calls);
    CHECK(dt_lifted_marker_calls == 0,
          "smart_ground_marker marker calls=%d, want 0",
          dt_lifted_marker_calls);
    CHECK(dt_lifted_feedback_calls == 0,
          "smart_ground_marker feedback calls=%d, want 0",
          dt_lifted_feedback_calls);
}

int main(void)
{
    test_camera_scroll_math();
    test_camera_scroll_zoom_ladder();
    test_camera_pinch_math();
    test_camera_pan_amplified_anchor();

    const int init = dt_lifted_guest_init();
    if (init != 0) {
        printf("direct_touch_production: SKIP guest window unavailable\n");
        return 2;
    }

    scenario_transport_tap();
    scenario_transport_reject();
    scenario_descriptor_accept();
    scenario_attack_point_order();
    scenario_attack_point_group_flags();
    scenario_attack_selection_guard();
    scenario_tap_tree_right_pick_fallback();
    scenario_tap_terrain_right_pick_terrain();
    scenario_tap_terrain_right_pick_no_hit();
    scenario_attack_marker_after_point_order();
    scenario_attack_marker_not_called_for_smart_ground();

    /* Real CAbilityReplenish validator: damaged/organic or low mana accepts,
     * healthy/full-mana and mechanical units are refused by native code. */
    scenario_replenish("replenish_damaged_organic", DT_VA_REPLENISH_VALIDATOR,
                       1u, 1u, 0u, 0xD023Fu,
                       WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
                       WC3_DT_ACTION_NATIVE_LEFT);
    scenario_replenish("replenish_low_mana", DT_VA_REPLENISH_VALIDATOR,
                       1u, 0u, 1u, 0xD023Fu,
                       WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
                       WC3_DT_ACTION_NATIVE_LEFT);
    scenario_replenish("replenish_healthy_full_mana",
                       DT_VA_REPLENISH_VALIDATOR, 1u, 0u, 0u, 0xD023Fu,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_SMART_ORDER);
    scenario_replenish("replenish_mechanical_full_mana",
                       DT_VA_REPLENISH_VALIDATOR, 0u, 0u, 0u, 0xD023Fu,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_SMART_ORDER);
    scenario_replenish("replenish_mechanical_damaged",
                       DT_VA_REPLENISH_VALIDATOR, 0u, 1u, 0u, 0xD023Fu,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_SMART_ORDER);
    /* The shared generic validator alone is not Replenish.  A Purge order on
     * the same slot must not lift a generic raw-zero target. */
    scenario_replenish("replenish_core_purge_order",
                       DT_VA_REPLENISH_VALIDATOR, 1u, 1u, 0u, 0xD008Fu,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_SMART_ORDER);

    /* The Moon Well exposes the named wrapper 0x6F6261F0 on +0x2FC, not the
     * core validator directly.  The wrapper resolves the smart order through
     * +0x348 and forwards to the same native core; the production ability
     * walk must recognize the wrapper and lift the captured 0/0xDD unit
     * answer. */
    scenario_replenish("replenish_wrapper_damaged",
                       DT_VA_REPLENISH_WRAPPER, 1u, 1u, 0u, 0u,
                       WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
                       WC3_DT_ACTION_NATIVE_LEFT);
    scenario_replenish("replenish_wrapper_healthy_full_mana",
                       DT_VA_REPLENISH_WRAPPER, 1u, 0u, 0u, 0u,
                       WC3_DT_SMART_LOW, WC3_DT_ACTION_NATIVE_LEFT,
                       WC3_DT_ACTION_SMART_ORDER);

    /* Ambiguous HIGH: the source returns 0/flag 0 and the native branch
     * treats it as the ability path.  The target validator must not run. */
    scenario_ambiguous_high("worker_damaged_building", 0,
                            WC3_DT_SMART_HIGH,
                            WC3_DT_ACTION_SMART_ORDER,
                            WC3_DT_ACTION_NATIVE_LEFT);
    /* Damaged and full at once: repair is HIGH and the Cargo refusal is
     * never asked, so tap orders repair instead of selecting the Burrow. */
    scenario_ambiguous_high("worker_damaged_full_burrow", 1,
                            WC3_DT_SMART_HIGH,
                            WC3_DT_ACTION_SMART_ORDER,
                            WC3_DT_ACTION_NATIVE_LEFT);
    scenario_ambiguous_high("worker_neutral_mine", 0,
                            WC3_DT_SMART_HIGH,
                            WC3_DT_ACTION_SMART_ORDER,
                            WC3_DT_ACTION_NATIVE_LEFT);
    scenario_ambiguous_target_owner_matrix();
    /* One controlled Town Hall plus a gold-mine ability class keeps priority
     * LOW and REFUSE, but tap orders rally and long tap selects the mine. */
    scenario_rally_mine_all_classes();
    scenario_rally_mine_owner_matrix();
    scenario_rally_mine_negatives();
    scenario_neutral_empty_panel_matrix();
    /* LOW selection: a generic 0 on the 0xDC unit-target marker with a
     * descriptor accept (0) is a building ability (Return Resources) and
     * must select; 0x52 is the Cargo Hold accept and must order.  A generic
     * 0 on the 0xDD ground path is not execution proof either: it is the
     * farm + Town Hall Rally shape and must select. */
    scenario_low_target("building_answer_zero", 0xDCu, 1u, 0u, 0u,
                        WC3_DT_SMART_LOW,
                        WC3_DT_ACTION_NATIVE_LEFT,
                        WC3_DT_ACTION_SMART_ORDER);

    /* Live empty nzep: selection 0xDC/1, target descriptor 0xDC, target
     * unit validator 0.  This is descriptorless transport capability, not
     * validated execution, so tap selects and long tap orders. */
    scenario_low_target("transport_live_empty", 0xDCu, 1u, 0u, 0xDCu,
                        WC3_DT_SMART_LOW,
                        WC3_DT_ACTION_NATIVE_LEFT,
                        WC3_DT_ACTION_SMART_ORDER);
    scenario_low_target("building_cargo_accept", 0xDCu, 1u, 0x52u, 0xDCu,
                        WC3_DT_SMART_HIGH,
                        WC3_DT_ACTION_SMART_ORDER,
                        WC3_DT_ACTION_NATIVE_LEFT);
    scenario_low_target("building_reject", 0xDCu, 1u, 0xDDu, 0xDCu,
                        WC3_DT_SMART_LOW,
                        WC3_DT_ACTION_NATIVE_LEFT,
                        WC3_DT_ACTION_SMART_ORDER);
    scenario_low_target("ground_answer_zero", 0xDDu, 0u, 0u, 0xDCu,
                        WC3_DT_SMART_LOW,
                        WC3_DT_ACTION_NATIVE_LEFT,
                        WC3_DT_ACTION_SMART_ORDER);

    /* Full integration matrix: every low marker and target answer pair must
     * produce the exact priority/tap/long-tap layout. */
    scenario_low_target_matrix();
    scenario_low_target_owner_matrix();

    /* Burrow descriptor path: the unit-target +0x260 answer is 0xDD and
     * the descriptor answers 0x52.  Descriptor evidence is capability-only,
     * so this stays LOW; the named Cargo validator below is execution
     * authority and is the only path that can lift this shape. */
    scenario_burrow_descriptor("burrow_descriptor_capability", 0x52u,
                               WC3_DT_SMART_LOW,
                               WC3_DT_ACTION_NATIVE_LEFT,
                               WC3_DT_ACTION_SMART_ORDER);
    scenario_burrow_descriptor("burrow_descriptor_zero", 0u,
                               WC3_DT_SMART_LOW,
                               WC3_DT_ACTION_NATIVE_LEFT,
                               WC3_DT_ACTION_SMART_ORDER);

    /* Empty Burrow: the real capacity check reaches the live raw-zero
     * selected-slot accept, so the load orders on a short tap and selects
     * on a long tap. */
    scenario_burrow_capacity_live("burrow_peon_empty_live", 0u, 0u, 0u, 0u, 0u,
                                  0u, 0u, WC3_DT_SMART_HIGH,
                                  WC3_DT_ACTION_SMART_ORDER,
                                  WC3_DT_ACTION_NATIVE_LEFT);
    scenario_cargo_source_gate_reject();
    scenario_cargo_source_gate_reject_owned(
        "entangle_cargo_source_gate_reject", 7u, 0x65676F6Cu);
    scenario_cargo_source_gate_reject_owned(
        "bunker_source_gate_reject", 3u, 0x6F747262u);
    /* Full Burrow: the checked B80 path returns 0x36 with out -1, which is
     * the full-transport answer; a short tap selects and a long tap orders.
     * The source-flag gate is deliberately zero here, matching the captured
     * trace; production must force the checked branch itself. */
    scenario_burrow_capacity_live("burrow_peon_full_live", 0u, 1u, 0u, 0u,
                                  1u, 0xFFFFFFFFu, 0x36u,
                                  WC3_DT_SMART_LOW,
                                  WC3_DT_ACTION_NATIVE_LEFT,
                                  WC3_DT_ACTION_SMART_ORDER);
    scenario_burrow_peon_room_live();

    scenario_ordinary_unit_live();
    scenario_eaom_attack_not_cargo();
    scenario_owner_gate();

    scenario_unambiguous_high();

    /* A hero with room is accepted like any other unit. */
    scenario_cargo_hero_room();

    if (dt_lifted_order_page_ready()) {
        /* Full transport: the native cargo capacity helper refuses. */
        scenario_cargo_reject("cargo_full", 0xDDu, 0u);
        /* The smart-order owner gate refuses, but the decision asks the
         * target about the resolved load order, whose validator branch
         * skips that gate and accepts the concrete execution. */
        scenario_cargo_native("cargo_order_refused", 0u, 1u, 0,
                              WC3_DT_SMART_HIGH,
                              WC3_DT_ACTION_SMART_ORDER,
                              WC3_DT_ACTION_NATIVE_LEFT);
        /* A hero needs more room than this transport has left. */
        scenario_cargo_reject("cargo_hero_full", 0xDDu, 0u);

        /* Orc Burrow: the same Cargo Hold entry and validator load a Peon
         * into a friendly building.  The accepted path is native end to end;
         * a full burrow and a refused order are native refusals. */
        scenario_cargo_native("burrow_peon_load", 0u, 0u, 0,
                              WC3_DT_SMART_HIGH,
                              WC3_DT_ACTION_SMART_ORDER,
                              WC3_DT_ACTION_NATIVE_LEFT);
        scenario_cargo_native("burrow_peon_full", 0xDDu, 0u, 1,
                              WC3_DT_SMART_LOW,
                              WC3_DT_ACTION_NATIVE_LEFT,
                              WC3_DT_ACTION_SMART_ORDER);
        scenario_cargo_native("burrow_order_refused", 0u, 1u, 0,
                              WC3_DT_SMART_HIGH,
                              WC3_DT_ACTION_SMART_ORDER,
                              WC3_DT_ACTION_NATIVE_LEFT);

        /* Remaining target-initiated unit-cargo families. */
        scenario_cargo_shared_validator_matrix();
        scenario_cargo_full_families();
        /* The target rawcode is diagnostic only.  A garbage value must not
         * change the CargoHold decision. */
        scenario_cargo_native_owned(
            "cargo_garbage_target_type", 9u, 0xDEADBEEFu,
            DT_VA_CARGO_HOLD_VALIDATOR, 0u, 0u, 0,
            WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
            WC3_DT_ACTION_NATIVE_LEFT);
        scenario_cargo_native_owned_impl(
            "cargo_garbage_source_type", 0u, 0u, 0xDEADBEEFu,
            DT_VA_CARGO_HOLD_VALIDATOR, 0u, 0u, 0,
            WC3_DT_SMART_HIGH, WC3_DT_ACTION_SMART_ORDER,
            WC3_DT_ACTION_NATIVE_LEFT);

        /* Shared +0x2FC validator, but corpse/enemy cargo only. */
        scenario_cargo_kind_reject("meat_cargo_living_source",
                                   DT_VA_CARGO_KIND_MEAT);
        scenario_cargo_kind_reject("devour_cargo_living_source",
                                   DT_VA_CARGO_KIND_DEVOUR);
        scenario_cargo_kind_missing();
        scenario_cargo_kind_unreadable();
        scenario_cargo_middle_ability();

        /* Source/self abilities with their own validators, not Cargo Hold. */
        scenario_cargo_foreign_validator("cargo_base_not_hold",
                                         DT_VA_CARGO_BASE_VALIDATOR);
        scenario_cargo_foreign_validator("cargo_load_not_hold",
                                         DT_VA_CARGO_LOAD_VALIDATOR);
        scenario_cargo_foreign_validator("cargo_drop_not_hold",
                                         DT_VA_CARGO_DROP_VALIDATOR);
        scenario_cargo_foreign_validator("couple_not_target_cargo",
                                         DT_VA_COUPLE_VALIDATOR);
        scenario_cargo_foreign_validator("sacrifice_not_target_cargo",
                                         DT_VA_SACRIFICE_VALIDATOR);
    } else {
        printf("cargo_* SKIP order page unavailable\n");
    }

    if (g_failures) {
        printf("direct_touch_production: FAIL (%d checks)\n", g_failures);
        return 1;
    }
    printf("direct_touch_production: PASS\n");
    return 0;
}

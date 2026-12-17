/*
 * T0: field-selection reset/abort ordering.
 *
 * The unit is compiled alone with recording stubs for the native gateway and
 * gesture helpers.  It pins the rule that a reset or cancel of an active
 * selection aborts the press instead of posting a lone LEFT UP while the DOWN
 * is still armed behind the idle hover pass:
 *
 *   - dt_field_reset() cancels an unpublished press without a synthetic UP;
 *   - dt_field_reset() posts the matching UP only after the DOWN was published;
 *   - FIELD_SELECT_END with time_ms 0 (recognizer/pause reset) aborts the
 *     active selection instead of replaying a click;
 *   - a normal FIELD_SELECT_END still posts the matching UP through the
 *     native pointer path.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* ---- native gateway stubs ---------------------------------------------- */

static int g_down;
static int g_pending_press;
static int g_up_pending;
static int g_begin_calls;
static int g_pointer_calls;
static int g_end_calls;
static int g_abort_calls;
static int g_move_calls;
static Wc3DirectTouchEvent g_last_pointer;

int hle_android_guest_committed(uint32_t addr, uint32_t size)
{
    (void)addr;
    (void)size;
    return 0;
}

void hle_android_mouse_move(float x, float y)
{
    (void)x;
    (void)y;
    g_move_calls++;
}

int hle_android_mouse_is_down(int button)
{
    (void)button;
    return 0;
}

void dt_native_begin(float x, float y)
{
    (void)x;
    (void)y;
    g_begin_calls++;
    g_down = 1;
    g_pending_press = 1;
}

void dt_native_pointer(CPU *c, const Wc3DirectTouchEvent *ev)
{
    (void)c;
    g_pointer_calls++;
    g_last_pointer = *ev;
    if (g_up_pending) return;
    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_UP) {
        /* Publish an armed press before its release, then release it. */
        g_pending_press = 0;
        if (g_down) dt_native_end();
    }
}

void dt_native_end(void)
{
    g_end_calls++;
    g_down = 0;
}

void dt_native_abort(void)
{
    g_abort_calls++;
    if (g_pending_press) {
        g_pending_press = 0;
        g_down = 0;
        return;
    }
    if (g_down) dt_native_end();
}

int dt_native_is_down(void)
{
    return g_down;
}

int dt_native_release_left(void)
{
    return 0;
}

int dt_native_left_busy(Wc3DtNativeBusyMode mode)
{
    (void)mode;
    return 0;
}

/* ---- field helper stubs ------------------------------------------------ */

int dt_paused(CPU *c)
{
    (void)c;
    return 0;
}

int dt_field_contains(float nx, float ny)
{
    (void)nx;
    (void)ny;
    return 1;
}

int dt_field_hud_contains(float x, float y)
{
    (void)x;
    (void)y;
    return 0;
}

int dt_field_target_active(CPU *c, const DtContext *ctx)
{
    (void)c;
    (void)ctx;
    return 0;
}

void dt_release_object(CPU *c, uint32_t object)
{
    (void)c;
    (void)object;
}

int dt_selection_snapshot(CPU *c, const DtContext *ctx,
                          DtSelectionSnapshot *out)
{
    (void)c;
    (void)ctx;
    memset(out, 0, sizeof *out);
    return 0;
}

DtPickAtStatus dt_resolve_target_at(CPU *c, const DtContext *ctx,
                                    const Wc3DirectTouchEvent *ev,
                                    uint32_t width, uint32_t height,
                                    const char *label,
                                    DtTargetResolution *out)
{
    (void)c;
    (void)ctx;
    (void)ev;
    (void)width;
    (void)height;
    (void)label;
    memset(out, 0, sizeof *out);
    return DT_PICK_AT_NO_POINT;
}

Wc3DtDecision dt_decide_target(CPU *c,
                               const DtSelectionSnapshot *selection,
                               const DtTargetResolution *target)
{
    Wc3DtDecision decision;
    (void)c;
    (void)selection;
    (void)target;
    memset(&decision, 0, sizeof decision);
    return decision;
}

void dt_action_plan_from_resolution(Wc3DtActionPlan *plan,
                                    Wc3DtGestureAction action,
                                    const DtTargetResolution *target,
                                    float x, float y)
{
    (void)plan;
    (void)action;
    (void)target;
    (void)x;
    (void)y;
}

DtOrderResult dt_execute_plan(CPU *c, const DtContext *ctx,
                              const Wc3DtActionPlan *plan,
                              const Wc3DirectTouchEvent *ev,
                              uint32_t width, uint32_t height)
{
    (void)c;
    (void)ctx;
    (void)plan;
    (void)ev;
    (void)width;
    (void)height;
    return DT_ORDER_NONE;
}

/* ---- scenarios --------------------------------------------------------- */

static Wc3DirectTouchEvent make_event(uint32_t kind, uint32_t time_ms,
                                      int pointer, float x, float y)
{
    Wc3DirectTouchEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = kind;
    ev.time_ms = time_ms;
    ev.pointer_id = (uint32_t)pointer;
    ev.x = x;
    ev.y = y;
    return ev;
}

static void reset_records(void)
{
    g_down = 0;
    g_pending_press = 0;
    g_up_pending = 0;
    g_begin_calls = 0;
    g_pointer_calls = 0;
    g_end_calls = 0;
    g_abort_calls = 0;
    g_move_calls = 0;
    memset(&g_last_pointer, 0, sizeof g_last_pointer);
}

static void fresh(void)
{
    dt_field_reset(NULL);
    reset_records();
}

static void begin_selection(int pointer, int pending)
{
    Wc3DirectTouchEvent begin = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN, 1000u, pointer, 0.5f, 0.5f);
    dt_field_select_begin(NULL, NULL, &begin, 1000u, 1000u);
    assert(dt_field_select_active() == 1);
    assert(g_begin_calls == 1);
    assert(g_down == 1);
    g_pending_press = pending;
}

static void test_reset_cancels_unpublished_press(void)
{
    fresh();
    begin_selection(2, 1);
    dt_field_reset(NULL);
    assert(dt_field_select_active() == 0);
    assert(g_abort_calls == 1);
    assert(g_end_calls == 0);
    assert(g_pointer_calls == 0);
    assert(g_down == 0);
    assert(g_pending_press == 0);
}

static void test_reset_releases_published_press(void)
{
    fresh();
    begin_selection(3, 0);
    dt_field_reset(NULL);
    assert(dt_field_select_active() == 0);
    assert(g_abort_calls == 1);
    assert(g_end_calls == 1);
    assert(g_pointer_calls == 0);
    assert(g_down == 0);
}

static void test_reset_end_aborts_without_click(void)
{
    fresh();
    begin_selection(4, 1);
    Wc3DirectTouchEvent end = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_END, 0u, 4, 0.6f, 0.6f);
    dt_field_select_end(NULL, NULL, &end, 1000u, 1000u);
    assert(dt_field_select_active() == 0);
    assert(g_abort_calls == 1);
    assert(g_pointer_calls == 0);
    assert(g_end_calls == 0);
    assert(g_pending_press == 0);
    assert(g_down == 0);
}

static void test_normal_end_still_releases(void)
{
    fresh();
    begin_selection(5, 1);
    Wc3DirectTouchEvent end = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_END, 1200u, 5, 0.7f, 0.7f);
    dt_field_select_end(NULL, NULL, &end, 1000u, 1000u);
    assert(dt_field_select_active() == 0);
    assert(g_abort_calls == 0);
    assert(g_pointer_calls == 1);
    assert(g_last_pointer.kind == WC3_DIRECT_TOUCH_POINTER_UP);
    assert(g_last_pointer.pointer_id == 5u);
    assert(g_last_pointer.time_ms == 1200u);
    assert(g_end_calls == 1);
    assert(g_down == 0);
}

static void test_end_during_up_pending_does_not_leak(void)
{
    fresh();
    begin_selection(6, 1);
    g_up_pending = 1;
    Wc3DirectTouchEvent end = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_END, 1200u, 6, 0.7f, 0.7f);
    dt_field_select_end(NULL, NULL, &end, 1000u, 1000u);
    assert(dt_field_select_active() == 0);
    assert(g_pointer_calls == 1);
    assert(g_abort_calls == 1);
    assert(g_end_calls == 0);
    assert(g_pending_press == 0);
    assert(g_down == 0);
}

static void test_second_pointer_begin_ignored_while_select_active(void)
{
    fresh();
    begin_selection(7, 1);
    assert(g_begin_calls == 1);

    /* A second pointer's SELECT_BEGIN must not release or steal the active
     * selection; only the same owner may restart it. */
    Wc3DirectTouchEvent second = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN, 1100u, 8, 0.6f, 0.6f);
    dt_field_select_begin(NULL, NULL, &second, 1000u, 1000u);
    assert(dt_field_select_active() == 1);
    assert(g_begin_calls == 1);
    assert(g_abort_calls == 0);
    assert(g_end_calls == 0);
    assert(g_pointer_calls == 0);
    assert(g_down == 1);
    assert(g_pending_press == 1);

    /* An END from the non-owner is ignored; the owner's END releases. */
    Wc3DirectTouchEvent wrong_end = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_END, 1200u, 8, 0.6f, 0.6f);
    dt_field_select_end(NULL, NULL, &wrong_end, 1000u, 1000u);
    assert(dt_field_select_active() == 1);
    assert(g_pointer_calls == 0);
    assert(g_down == 1);

    Wc3DirectTouchEvent owner_end = make_event(
        WC3_DIRECT_TOUCH_FIELD_SELECT_END, 1300u, 7, 0.7f, 0.7f);
    dt_field_select_end(NULL, NULL, &owner_end, 1000u, 1000u);
    assert(dt_field_select_active() == 0);
    assert(g_pointer_calls == 1);
    assert(g_end_calls == 1);
    assert(g_down == 0);
}

int main(void)
{
    test_reset_cancels_unpublished_press();
    test_reset_releases_published_press();
    test_reset_end_aborts_without_click();
    test_normal_end_still_releases();
    test_end_during_up_pending_does_not_leak();
    test_second_pointer_begin_ignored_while_select_active();
    puts("direct_touch_field: ok");
    return 0;
}

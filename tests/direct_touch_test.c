/*
 * T0: direct-touch transport and recognizer.
 *
 * The queue is the host/HLE boundary: it must preserve order, drop cleanly
 * when full, and never expose a partial event.  The recognizer is the other
 * half: a tap is one event on release, a long press presses the native
 * selection button exactly once at the deadline and releases it on UP, a
 * second pointer cancels the tap, and all emitted coordinates are normalised
 * surface fractions.
 */
#include "direct_touch.h"
#include "direct_touch_event.h"
#include "direct_touch/hle_direct_touch_intent.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static Wc3DirectTouchEvent g_events[128];
static int g_event_count;
static int g_hover_count;
static int g_wake_count;
static int g_haptic_count;
static int g_haptic_effect;

#define CAMERA_KEYS_RECORDED 32
static struct {
    int keycode;
    int down;
} g_camera_keys[CAMERA_KEYS_RECORDED];
static int g_camera_key_count;

static void camera_keys_clear(void)
{
    g_camera_key_count = 0;
}

static void camera_key(int keycode, int down, void *user)
{
    (void)user;
    assert(g_camera_key_count < CAMERA_KEYS_RECORDED);
    g_camera_keys[g_camera_key_count].keycode = keycode;
    g_camera_keys[g_camera_key_count].down = down;
    g_camera_key_count++;
}

static void sink(const Wc3DirectTouchEvent *event, void *user)
{
    (void)user;
    /* Field hover is a native-cursor phase consumed by the service before
     * semantic dispatch.  Count it separately so the gesture tests below
     * keep asserting the semantic stream (tap/selection/camera) only. */
    if (event->kind == WC3_DIRECT_TOUCH_FIELD_HOVER) {
        g_hover_count++;
        return;
    }
    assert(g_event_count < (int)(sizeof(g_events) / sizeof(g_events[0])));
    g_events[g_event_count++] = *event;
}

static void haptic(int effect, void *user)
{
    (void)user;
    g_haptic_effect = effect;
    g_haptic_count++;
}

static void wake(void *user)
{
    (void)user;
    g_wake_count++;
}

static void events_clear(void)
{
    g_event_count = 0;
    g_hover_count = 0;
    g_haptic_count = 0;
    g_haptic_effect = 0;
    camera_keys_clear();
}

static void expect_near(const char *name, float got, float want)
{
    if (fabsf(got - want) > 0.0001f) {
        fprintf(stderr, "FAIL: %s: got %.6f want %.6f\n", name, got, want);
        assert(0);
    }
}

static void expect_camera_scroll_event(int index, Wc3DirectTouchKind kind)
{
    assert(index >= 0 && index < g_event_count);
    assert(g_events[index].kind == kind);
    assert(g_events[index].owner_role == WC3_DT_OWNER_CAMERA_SCROLL);
    assert(g_events[index].route == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    assert(g_events[index].gesture_id != 0);
}

/* Pinch ratio carried by a camera-scroll event, measured against the span the
 * pair had at BEGIN. */
static void expect_camera_scroll_pinch(int index, float want)
{
    assert(index >= 0 && index < g_event_count);
    if (fabsf(g_events[index].pinch - want) > 1e-4f) {
        fprintf(stderr, "FAIL: pinch[%d]: got %.6f want %.6f\n", index,
                g_events[index].pinch, want);
        assert(0);
    }
}

static void test_queue(void)
{
    Wc3DirectTouchEvent input;
    Wc3DirectTouchEvent output;
    memset(&input, 0, sizeof(input));
    memset(&output, 0, sizeof(output));

    wc3_direct_touch_clear();
    assert(wc3_direct_touch_pending() == 0);
    wc3_direct_touch_set_wake(wake, NULL);
    g_wake_count = 0;

    for (uint32_t i = 0; i < WC3_DIRECT_TOUCH_QUEUE_CAP; i++) {
        input.kind = WC3_DIRECT_TOUCH_TAP;
        input.pointer_id = i;
        input.x = (float)i / 100.0f;
        assert(wc3_direct_touch_push(&input) == 1);
    }
    assert(wc3_direct_touch_pending() == WC3_DIRECT_TOUCH_QUEUE_CAP);
    assert(g_wake_count == (int)WC3_DIRECT_TOUCH_QUEUE_CAP);
    assert(wc3_direct_touch_push(&input) == 0);
    assert(g_wake_count == (int)WC3_DIRECT_TOUCH_QUEUE_CAP);

    for (uint32_t i = 0; i < WC3_DIRECT_TOUCH_QUEUE_CAP; i++) {
        assert(wc3_direct_touch_pop(&output) == 1);
        assert(output.pointer_id == i);
        expect_near("queue x", output.x, (float)i / 100.0f);
    }
    assert(wc3_direct_touch_pop(&output) == 0);
    assert(wc3_direct_touch_pending() == 0);

    memset(&input, 0, sizeof(input));
    input.kind = WC3_DIRECT_TOUCH_LONG_PRESS;
    input.pointer_id = 77;
    assert(wc3_direct_touch_push(&input) == 1);
    assert(wc3_direct_touch_pending() == 1);
    wc3_direct_touch_clear();
    assert(wc3_direct_touch_pending() == 0);
    assert(wc3_direct_touch_pop(&output) == 0);

    wc3_direct_touch_set_wake(NULL, NULL);

    /* The battlefield recognizer and the command-card gesture share one
     * long-press deadline.  The getter always returns a usable value; an
     * unpublished profile falls back to the authored default. */
    wc3_direct_touch_set_long_press_ms(0);
    assert(wc3_direct_touch_long_press_ms() == WC3_DT_LONG_PRESS_DEFAULT_MS);
    wc3_direct_touch_set_long_press_ms(180);
    assert(wc3_direct_touch_long_press_ms() == 180);
    wc3_direct_touch_set_long_press_ms(0);
    assert(wc3_direct_touch_long_press_ms() == WC3_DT_LONG_PRESS_DEFAULT_MS);
}

static Wc3DirectTouch make_recognizer(void)
{
    Wc3DirectTouch dt;
    wc3_direct_touch_init(&dt, 1000.0f, 1000.0f, 20.0f, 120,
                          sink, NULL);
    wc3_direct_touch_set_haptic(&dt, haptic, NULL, 3);
    return dt;
}

static Wc3DirectTouch make_camera_recognizer_thresholds(int long_press_ms,
                                                       float step_px,
                                                       float hold_step_px,
                                                       float pair_max_px)
{
    Wc3DirectTouch dt;
    wc3_direct_touch_init(&dt, 1000.0f, 1000.0f, 20.0f, long_press_ms,
                          sink, NULL);
    wc3_direct_touch_set_haptic(&dt, haptic, NULL, 3);
    /* Camera intent thresholds are authored in dp and captured at pair
     * BEGIN.  Fix the test density at 2x so the expected pixel distances are
     * stable: the 1 dp deadband is 2 px and the 8 dp pinch floor is 16 px. */
    wc3_direct_touch_set_density_milli(2000);

    Wc3DirectTouchCameraScrollConfig config;
    memset(&config, 0, sizeof(config));
    config.up_keycode = 117;    /* KEY_PG_DOWN */
    config.down_keycode = 112;  /* KEY_PG_UP */
    config.left_keycode = 119;  /* KEY_DEL */
    config.right_keycode = 118; /* KEY_INSERT */
    config.step_px = step_px;
    config.hold_step_px = hold_step_px;
    config.pair_max_px = pair_max_px;
    config.pair_window_ms = 300;
    config.hold_vertical = 0;
    config.hold_horizontal = 1;
    wc3_direct_touch_set_camera_scroll(&dt, &config, camera_key, NULL);
    return dt;
}

static Wc3DirectTouch make_camera_recognizer(int long_press_ms)
{
    return make_camera_recognizer_thresholds(long_press_ms, 30.0f, 30.0f,
                                             100.0f);
}

static void test_tap(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 1, 100.0f, 200.0f, 1000);
    wc3_direct_touch_move(&dt, 1, 105.0f, 205.0f, 1010);
    wc3_direct_touch_up(&dt, 1, 105.0f, 205.0f, 1050);

    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_TAP);
    assert(g_events[0].route == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    assert(g_events[0].pointer_id == 1);
    expect_near("tap x", g_events[0].x, 0.105f);
    expect_near("tap y", g_events[0].y, 0.205f);
    assert(g_events[0].time_ms == 1050);
}

static void test_field_hover(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* A field contact publishes its point on DOWN so a target/placement
     * preview can move before the release click, then publishes the final
     * point again on UP.  The service ignores both outside a live target
     * mode, so a camera candidate does not move the shared cursor. */
    wc3_direct_touch_down(&dt, 40, 300.0f, 400.0f, 0);
    assert(g_hover_count == 1);
    assert(g_event_count == 0);

    wc3_direct_touch_move(&dt, 40, 310.0f, 410.0f, 10);
    assert(g_hover_count == 1);

    wc3_direct_touch_up(&dt, 40, 310.0f, 410.0f, 50);
    assert(g_hover_count == 2);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_TAP);
    assert(g_events[0].owner_role == WC3_DT_OWNER_ACTION);

    /* Each field DOWN publishes its contact point.  Roles are still resolved
     * on MOVE or at the long-press deadline, and both contacts stay camera
     * candidates until then, even when one of them is already a cursor. */
    events_clear();
    wc3_direct_touch_down(&dt, 41, 500.0f, 500.0f, 1000);
    wc3_direct_touch_down(&dt, 42, 600.0f, 600.0f, 1001);
    assert(g_hover_count == 2);
    assert(wc3_direct_touch_contact_role(&dt, 41) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 42) ==
           WC3_DT_CONTACT_UNASSIGNED);

    wc3_direct_touch_reset(&dt);
}

static void test_tap_cancelled_by_motion(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* Crossing the legacy drag threshold before the long-press deadline is
     * the singleTapDrag gesture: it becomes a native middle-button camera
     * drag, not a tap. */
    wc3_direct_touch_down(&dt, 2, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 2, 130.0f, 100.0f, 100);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[0].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[0].gesture_id != 0u);
    assert(wc3_direct_touch_field_drag_active(&dt) == 0);
    assert(wc3_direct_touch_camera_pointer(&dt) == 2);
    wc3_direct_touch_up(&dt, 2, 130.0f, 100.0f, 200);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].gesture_id == g_events[0].gesture_id);
    assert(wc3_direct_touch_field_drag_active(&dt) == 0);
    assert(g_haptic_count == 0);
}

static void test_up_without_move_uses_slop(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* A flick can arrive as DOWN+UP with no MOVE: the release point must
     * still be inside the tap slop, otherwise the tap is dropped. */
    wc3_direct_touch_down(&dt, 4, 100.0f, 100.0f, 0);
    wc3_direct_touch_up(&dt, 4, 130.0f, 100.0f, 100);
    assert(g_event_count == 0);

    wc3_direct_touch_down(&dt, 5, 200.0f, 200.0f, 200);
    wc3_direct_touch_up(&dt, 5, 210.0f, 205.0f, 250);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_TAP);
    expect_near("no-move tap x", g_events[0].x, 0.21f);

    /* A release after the long-press deadline but before any tick must not
     * degrade into a tap.  The press and release are emitted in one step so
     * the native left button is not left latched. */
    events_clear();
    wc3_direct_touch_down(&dt, 6, 300.0f, 300.0f, 300);
    wc3_direct_touch_up(&dt, 6, 300.0f, 300.0f, 800);
    assert(g_event_count == 2);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    expect_near("late tick press x", g_events[0].x, 0.3f);
    expect_near("late tick release x", g_events[1].x, 0.3f);
    assert(g_haptic_count == 1);
    assert(g_haptic_effect == 3);
}

static void test_long_press_presses_once(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 3, 500.0f, 600.0f, 2000);
    assert(wc3_direct_touch_tick(&dt, 2119) == 0);
    assert(g_event_count == 0);
    assert(g_haptic_count == 0);
    /* The deadline arms the hold, plays the legacy long-press haptic and
     * presses the native left button at the hold point.  The press stays
     * down until the finger is released. */
    assert(wc3_direct_touch_tick(&dt, 2120) == 1);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    assert(g_events[0].route == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    assert(g_events[0].pointer_id == 3);
    expect_near("long press x", g_events[0].x, 0.5f);
    expect_near("long press y", g_events[0].y, 0.6f);
    assert(g_events[0].time_ms == 2120);
    assert(g_haptic_count == 1);
    assert(g_haptic_effect == 3);
    assert(wc3_direct_touch_tick(&dt, 3000) == 0);
    wc3_direct_touch_up(&dt, 3, 500.0f, 600.0f, 3100);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(g_events[1].time_ms == 3100);
    assert(g_haptic_count == 1);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 0);
}

static void test_hold_drift_presses_at_last_point(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* 10 px is inside the 20 px legacy drag threshold: the hold survives and
     * presses at the long-press deadline with the last known point. */
    wc3_direct_touch_down(&dt, 8, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 8, 110.0f, 100.0f, 100);
    assert(wc3_direct_touch_tick(&dt, 119) == 0);
    assert(g_event_count == 0);
    assert(wc3_direct_touch_tick(&dt, 120) == 1);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    expect_near("drift press x", g_events[0].x, 0.11f);
    assert(g_haptic_count == 1);
    wc3_direct_touch_up(&dt, 8, 110.0f, 100.0f, 500);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(g_haptic_count == 1);
}

static void test_hold_then_drag_selects(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 9, 100.0f, 100.0f, 0);
    assert(wc3_direct_touch_tick(&dt, 120) == 1);
    assert(g_haptic_count == 1);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    expect_near("select begin x", g_events[0].x, 0.10f);
    expect_near("select begin y", g_events[0].y, 0.10f);
    assert(wc3_direct_touch_field_drag_active(&dt) == 1);

    /* The native left button is already down.  Every move after the
     * long-press deadline is a native selection move, even inside the old
     * drift slop. */
    wc3_direct_touch_move(&dt, 9, 115.0f, 100.0f, 500);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    expect_near("select move1 x", g_events[1].x, 0.115f);

    wc3_direct_touch_move(&dt, 9, 160.0f, 120.0f, 520);
    assert(g_event_count == 4);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    expect_near("select drag begin x", g_events[2].x, 0.10f);
    expect_near("select drag begin y", g_events[2].y, 0.10f);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    expect_near("select move2 x", g_events[3].x, 0.16f);

    wc3_direct_touch_up(&dt, 9, 180.0f, 140.0f, 600);
    assert(g_event_count == 5);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    expect_near("select end x", g_events[4].x, 0.18f);
    assert(wc3_direct_touch_field_drag_active(&dt) == 0);
    assert(g_haptic_count == 1);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 0);
}

static void test_quick_swipe_camera(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 10, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 10, 125.0f, 100.0f, 50);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[0].route == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    assert(g_events[0].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[0].gesture_id != 0u);
    /* The DOWN published one field hover before the camera claimed it. */
    assert(g_hover_count == 1);

    /* Once the camera drag owns the pointer, the hold deadline must not arm
     * a second gesture. */
    assert(wc3_direct_touch_tick(&dt, 500) == 0);
    assert(g_haptic_count == 0);

    wc3_direct_touch_move(&dt, 10, 160.0f, 120.0f, 510);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].gesture_id == g_events[0].gesture_id);

    wc3_direct_touch_up(&dt, 10, 170.0f, 130.0f, 600);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(wc3_direct_touch_field_drag_active(&dt) == 0);
    assert(g_haptic_count == 0);
}

static void test_late_move_starts_select(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* A batch can deliver a MOVE after the long-press deadline but before
     * controls_tick().  The move must arm the hold and start a selection
     * drag, not classify the gesture as a quick camera swipe. */
    wc3_direct_touch_down(&dt, 12, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 12, 125.0f, 100.0f, 130);
    assert(g_haptic_count == 1);
    assert(g_haptic_effect == 3);
    assert(g_event_count == 2);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    assert(g_events[0].route == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    expect_near("late select begin x", g_events[0].x, 0.125f);
    expect_near("late select move x", g_events[1].x, 0.125f);

    wc3_direct_touch_move(&dt, 12, 140.0f, 110.0f, 140);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);

    /* The release itself crosses the threshold from the hold point, so the
     * recognizer must emit DRAG_BEGIN + MOVE + END even without an earlier
     * MOVE that reported the crossing. */
    wc3_direct_touch_up(&dt, 12, 150.0f, 120.0f, 200);
    assert(g_event_count == 6);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    expect_near("late drag begin x", g_events[3].x, 0.125f);
    expect_near("late drag begin y", g_events[3].y, 0.10f);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    expect_near("late drag move x", g_events[4].x, 0.15f);
    assert(g_events[5].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(wc3_direct_touch_tick(&dt, 300) == 0);
    assert(g_haptic_count == 1);
}

static void test_raw_routes_never_emit_semantics(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* NATIVE and MINIMAP pointers are forwarded by controls.c as raw
     * phases.  The recognizer must not turn their move/up into a field
     * drag, a tap or a long press, even when the deadline has passed. */
    wc3_direct_touch_down_route(&dt, 30, 100.0f, 100.0f, 0,
                                WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    wc3_direct_touch_move(&dt, 30, 200.0f, 100.0f, 500);
    wc3_direct_touch_up(&dt, 30, 200.0f, 100.0f, 600);

    wc3_direct_touch_down_route(&dt, 31, 100.0f, 100.0f, 1000,
                                WC3_DIRECT_TOUCH_ROUTE_MINIMAP);
    wc3_direct_touch_move(&dt, 31, 200.0f, 100.0f, 1500);
    wc3_direct_touch_up(&dt, 31, 200.0f, 100.0f, 1600);

    /* The pause menu is also a native menu: a MENU contact must stay a raw
     * phase and never become a field camera/select or a long press. */
    wc3_direct_touch_down_route(&dt, 32, 100.0f, 100.0f, 2000,
                                WC3_DIRECT_TOUCH_ROUTE_MENU);
    wc3_direct_touch_move(&dt, 32, 200.0f, 100.0f, 2500);
    wc3_direct_touch_up(&dt, 32, 200.0f, 100.0f, 2600);

    assert(g_event_count == 0);
    assert(g_hover_count == 0);
    assert(g_haptic_count == 0);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_reset_releases_field_drag(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 11, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 11, 140.0f, 100.0f, 50);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);

    wc3_direct_touch_reset(&dt);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(wc3_direct_touch_field_drag_active(&dt) == 0);
}

static void test_two_finger_camera_and_action(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* Both field contacts stay camera candidates until one of them crosses
     * the drag threshold or reaches the long-press deadline. */
    wc3_direct_touch_down(&dt, 4, 100.0f, 100.0f, 0);
    wc3_direct_touch_down(&dt, 5, 500.0f, 500.0f, 10);
    assert(wc3_direct_touch_active_count(&dt) == 2);
    assert(wc3_direct_touch_contact_role(&dt, 4) == WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 5) == WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_camera_pointer(&dt) == -1);

    wc3_direct_touch_move(&dt, 4, 130.0f, 100.0f, 50);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[0].owner_role == WC3_DT_OWNER_CAMERA);
    assert(wc3_direct_touch_camera_pointer(&dt) == 4);
    assert(wc3_direct_touch_action_pointer(&dt) == -1);
    /* Both DOWN contacts published a field hover. */
    assert(g_hover_count == 2);

    /* The other finger reaches its long-press deadline and owns the native
     * left button while the camera keeps panning. */
    assert(wc3_direct_touch_tick(&dt, 130) == 1);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_ACTION);
    assert(wc3_direct_touch_action_pointer(&dt) == 5);
    /* Two DOWN hovers plus the long-press arm hover. */
    assert(g_hover_count == 3);

    wc3_direct_touch_move(&dt, 4, 160.0f, 100.0f, 200);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[2].owner_role == WC3_DT_OWNER_CAMERA);

    wc3_direct_touch_up(&dt, 5, 520.0f, 520.0f, 250);
    assert(g_event_count == 6);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    assert(g_events[5].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);

    wc3_direct_touch_up(&dt, 4, 160.0f, 100.0f, 300);
    assert(g_event_count == 7);
    assert(g_events[6].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_camera_scroll_pair_gate_close_and_fast(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 80, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 81, 540.0f, 600.0f, 1010);

    assert(wc3_direct_touch_active_count(&dt) == 2);
    assert(wc3_direct_touch_contact_role(&dt, 80) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 81) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_camera_pointer(&dt) == -1);
    assert(wc3_direct_touch_action_pointer(&dt) == -1);
    /* Only the first DOWN published a field hover; pairing suppresses the
     * second one and publishes the camera-scroll BEGIN at the centroid. */
    assert(g_hover_count == 1);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    expect_near("pair begin x", g_events[0].x, 0.52f);
    expect_near("pair begin y", g_events[0].y, 0.6f);
    assert(g_camera_key_count == 0);

    /* A pair owns no long-press deadline. */
    assert(wc3_direct_touch_tick(&dt, 1200) == 0);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 0);
    assert(g_haptic_count == 0);
    assert(g_event_count == 1);

    wc3_direct_touch_up(&dt, 80, 500.0f, 600.0f, 1300);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    wc3_direct_touch_up(&dt, 81, 540.0f, 600.0f, 1310);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(g_event_count == 2);
    assert(g_camera_key_count == 0);
}

static void test_camera_scroll_pinch_ratio_on_close_pair(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* A normal tilt grip: 40 px apart. */
    wc3_direct_touch_down(&dt, 100, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 101, 540.0f, 600.0f, 1010);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    /* The BEGIN carries no pinch sample; the pair's own span is the
     * reference, so the first move reports any change. */
    expect_camera_scroll_pinch(0, 0.0f);

    /* Spreading the grip about the same centroid keeps the tilt still and
     * reports the span change: 40 -> 60 -> 80 px.  One pointer update is
     * ambiguous (it moves the centroid and changes the span at once), so the
     * pair waits for the second contact before it commits to pinch. */
    wc3_direct_touch_move(&dt, 100, 480.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 101, 560.0f, 600.0f, 1030);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("pinch tilt x", g_events[1].x, 0.52f);
    expect_near("pinch tilt y", g_events[1].y, 0.6f);
    /* Half the starting span: the guest doubles the distance. */
    expect_camera_scroll_pinch(1, 0.5f);

    /* The release carries the last ratio so the final sample is not lost. */
    wc3_direct_touch_up(&dt, 100, 480.0f, 600.0f, 1040);
    assert(g_event_count == 3);
    expect_camera_scroll_event(2, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(2, 0.5f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_wide_pair_pinch(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* 120 px apart: outside the 100 px tilt grip, inside the 200 px direct
     * pair radius.  The pair starts undecided; a symmetric close commits to
     * pinch once both contacts have moved. */
    wc3_direct_touch_down(&dt, 102, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 103, 620.0f, 600.0f, 1010);
    assert(wc3_direct_touch_contact_role(&dt, 102) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 103) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_hover_count == 1);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    expect_camera_scroll_pinch(0, 0.0f);
    expect_near("wide pinch begin x", g_events[0].x, 0.56f);

    /* The first contact alone is ambiguous: the pair waits for the second
     * contact before it commits. */
    wc3_direct_touch_move(&dt, 102, 520.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 103, 580.0f, 600.0f, 1030);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    /* 120 -> 60 px: the grip halved, which doubles the distance. */
    expect_camera_scroll_pinch(1, 2.0f);
    expect_near("wide pinch frozen x", g_events[1].x, 0.56f);
    expect_near("wide pinch frozen y", g_events[1].y, 0.6f);

    wc3_direct_touch_up(&dt, 102, 520.0f, 600.0f, 1050);
    assert(g_event_count == 3);
    expect_camera_scroll_event(2, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(2, 2.0f);
    assert(wc3_direct_touch_active_count(&dt) == 1);
    wc3_direct_touch_up(&dt, 103, 580.0f, 600.0f, 1060);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(g_event_count == 3);
}

static void test_camera_scroll_wide_pair_pan(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* Same 120 px grip as the wide pinch, but both contacts travel right
     * with only 5 px of relative slip.  The pair is not forced into pinch:
     * the span change is slack and the centroid decides. */
    wc3_direct_touch_down(&dt, 114, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 115, 620.0f, 600.0f, 1010);

    wc3_direct_touch_move(&dt, 115, 625.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 114, 540.0f, 600.0f, 1030);
    assert(g_event_count == 1);

    /* Ambiguous until the 120 ms window: no pinch, then the pan commits. */
    wc3_direct_touch_move(&dt, 114, 540.0f, 600.0f, 1150);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_pinch(1, 0.0f);
    expect_near("wide pan x", g_events[1].x, 0.5825f);

    /* After the move lock a spread still must not pinch. */
    wc3_direct_touch_move(&dt, 114, 520.0f, 600.0f, 1160);
    assert(g_event_count == 3);
    expect_camera_scroll_pinch(2, 0.0f);
    expect_near("wide pan settle x", g_events[2].x, 0.5725f);

    wc3_direct_touch_up(&dt, 114, 520.0f, 600.0f, 1170);
    assert(g_event_count == 4);
    expect_camera_scroll_event(3, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(3, 0.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_beyond_pinch_radius_keeps_two_finger_pan(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* 260 px apart: past even the 200 px pinch grip, so the pair stays a
     * widespread two-finger contact and the legacy pan/selection path keeps
     * it. */
    wc3_direct_touch_down(&dt, 104, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 105, 760.0f, 600.0f, 1010);
    assert(wc3_direct_touch_contact_role(&dt, 104) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 105) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_hover_count == 2);
    assert(g_event_count == 0);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_move_locks_out_pinch(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 106, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 107, 540.0f, 600.0f, 1010);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);

    /* Both fingers travel right: the span stays 40 px and the centroid moves
     * 30 px.  The first sample is ambiguous, the second confirms a move. */
    wc3_direct_touch_move(&dt, 106, 530.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 107, 570.0f, 600.0f, 1030);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("move lock x", g_events[1].x, 0.55f);
    expect_camera_scroll_pinch(1, 0.0f);

    /* Opening the grip now must not zoom: the gesture is locked to move. */
    wc3_direct_touch_move(&dt, 106, 480.0f, 600.0f, 1040);
    wc3_direct_touch_move(&dt, 107, 620.0f, 600.0f, 1050);
    assert(g_event_count == 4);
    for (int i = 1; i < g_event_count; i++)
        expect_camera_scroll_pinch(i, 0.0f);

    wc3_direct_touch_up(&dt, 107, 620.0f, 600.0f, 1060);
    assert(g_event_count == 5);
    expect_camera_scroll_event(4, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(4, 0.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pinch_locks_out_tilt(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 108, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 109, 540.0f, 600.0f, 1010);

    /* Spreading the grip commits the pair to pinch once both contacts have
     * moved: 40 -> 80 px about the same origin. */
    wc3_direct_touch_move(&dt, 108, 480.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 109, 560.0f, 600.0f, 1030);
    assert(g_event_count == 2);
    expect_camera_scroll_pinch(1, 0.5f);
    expect_near("pinch lock x", g_events[1].x, 0.52f);
    expect_near("pinch lock y", g_events[1].y, 0.6f);

    /* Dragging both fingers now must not tilt.  The centroid stays frozen at
     * the pair origin; only the span may change, so the ratio returns to 1
     * after the pair has travelled back to its starting width. */
    wc3_direct_touch_move(&dt, 108, 500.0f, 600.0f, 1040);
    wc3_direct_touch_move(&dt, 109, 540.0f, 600.0f, 1050);
    assert(g_event_count == 4);
    for (int i = 2; i < g_event_count; i++) {
        expect_near("pinch drag x", g_events[i].x, 0.52f);
        expect_near("pinch drag y", g_events[i].y, 0.6f);
    }
    expect_near("pinch drag ratio", g_events[2].pinch, 2.0f / 3.0f);
    expect_camera_scroll_pinch(3, 1.0f);

    wc3_direct_touch_up(&dt, 108, 500.0f, 600.0f, 1060);
    assert(g_event_count == 5);
    expect_camera_scroll_event(4, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(4, 1.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pinch_with_one_finger_times_out(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 110, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 111, 540.0f, 600.0f, 1010);

    /* Only one contact is moving, so the span travel is ambiguous until the
     * confirmation window closes. */
    wc3_direct_touch_move(&dt, 110, 480.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 110, 470.0f, 600.0f, 1060);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 110, 460.0f, 600.0f, 1080);
    /* 60 ms of anchored span travel is not enough: the second finger may
     * still be starting the same pan. */
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 110, 460.0f, 600.0f, 1140);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("timeout pinch x", g_events[1].x, 0.52f);
    /* 40 -> 80 px: half the starting span, so the distance doubles. */
    expect_camera_scroll_pinch(1, 0.5f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_mode_waits_for_motion(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 112, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 113, 540.0f, 600.0f, 1010);

    /* Finger jitter below the deadband must not commit or publish. */
    wc3_direct_touch_move(&dt, 112, 501.0f, 600.0f, 1020);
    wc3_direct_touch_move(&dt, 113, 539.0f, 600.0f, 1030);
    assert(g_event_count == 1);

    /* Motion across the pair axis is unambiguous and commits at once. */
    wc3_direct_touch_move(&dt, 112, 501.0f, 610.0f, 1040);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_pinch(1, 0.0f);
    expect_near("across lock y", g_events[1].y, 0.605f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pan_slip_does_not_zoom(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 120, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 121, 540.0f, 600.0f, 1010);

    /* Both fingers travel right, but the leading one is 20 px ahead and the
     * trailing one only 5 px: span 40 -> 25 px while the centroid moved
     * 12.5 px.  The old "span change wins" rule locked PINCH here; the
     * dominance margin must keep it a pan. */
    wc3_direct_touch_move(&dt, 120, 520.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 121, 545.0f, 600.0f, 1030);
    assert(g_event_count == 1);

    /* The pan continues; once the centroid travel dominates, the pair
     * commits to a move and publishes no pinch sample. */
    wc3_direct_touch_move(&dt, 120, 560.0f, 600.0f, 1040);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_pinch(1, 0.0f);
    expect_near("slip pan x", g_events[1].x, 0.5525f);

    wc3_direct_touch_move(&dt, 121, 565.0f, 600.0f, 1050);
    assert(g_event_count == 3);
    expect_camera_scroll_pinch(2, 0.0f);
    expect_near("slip pan settle x", g_events[2].x, 0.5625f);

    wc3_direct_touch_up(&dt, 120, 560.0f, 600.0f, 1060);
    assert(g_event_count == 4);
    expect_camera_scroll_event(3, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(3, 0.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pan_lead_does_not_pinch(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 116, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 117, 540.0f, 600.0f, 1010);

    /* Both fingers travel right, the trailing one 5 px first and then the
     * leading one 40 px: span 40 -> 5 px.  That clears the 16 px pinch
     * floor and the span dominates the centroid, so only the
     * opposing-axial-travel gate keeps this a pan. */
    wc3_direct_touch_move(&dt, 117, 545.0f, 600.0f, 1020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 116, 540.0f, 600.0f, 1030);
    assert(g_event_count == 1);

    /* The pair resolves as a move after the 120 ms window, never a pinch. */
    wc3_direct_touch_move(&dt, 116, 540.0f, 600.0f, 1150);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_pinch(1, 0.0f);
    expect_near("lead pan x", g_events[1].x, 0.5425f);

    /* A later spread does not turn the locked move into a zoom. */
    wc3_direct_touch_move(&dt, 116, 520.0f, 600.0f, 1160);
    assert(g_event_count == 3);
    expect_camera_scroll_pinch(2, 0.0f);

    wc3_direct_touch_up(&dt, 116, 520.0f, 600.0f, 1170);
    assert(g_event_count == 4);
    expect_camera_scroll_event(3, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(3, 0.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pinch_needs_span_threshold(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 122, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 123, 540.0f, 600.0f, 1010);

    /* 40 -> 48 px is only an 8 px span change: below the 16 px floor at the
     * test density, so it is finger slack, not a zoom.  Nothing is
     * published. */
    wc3_direct_touch_move(&dt, 122, 496.0f, 600.0f, 1020);
    wc3_direct_touch_move(&dt, 123, 544.0f, 600.0f, 1030);
    assert(g_event_count == 1);

    /* The release carries no pinch sample: the guest leaves the height
     * untouched.  Ratio 1 is the identity. */
    wc3_direct_touch_up(&dt, 122, 496.0f, 600.0f, 1040);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    expect_camera_scroll_pinch(1, 1.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pinch_threshold_scales_with_grip(void)
{
    /* A wide tilt grip: 260 px within the 300 px pair radius.  The threshold
     * is 8% of the grip (20.8 px), not the 12 px floor. */
    Wc3DirectTouch dt = make_camera_recognizer_thresholds(
        120, 30.0f, 30.0f, 300.0f);
    events_clear();

    wc3_direct_touch_down(&dt, 124, 400.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 125, 660.0f, 600.0f, 1010);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);

    /* 260 -> 280 px: 20 px is still below the grip-scaled threshold. */
    wc3_direct_touch_move(&dt, 124, 395.0f, 600.0f, 1020);
    wc3_direct_touch_move(&dt, 125, 665.0f, 600.0f, 1030);
    wc3_direct_touch_move(&dt, 124, 385.0f, 600.0f, 1040);
    assert(g_event_count == 1);

    /* 260 -> 290 px crosses it; the frozen centroid proves this is a pinch
     * and not a pan. */
    wc3_direct_touch_move(&dt, 125, 675.0f, 600.0f, 1050);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("wide grip x", g_events[1].x, 0.53f);
    expect_camera_scroll_pinch(1, 260.0f / 290.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pinch_threshold_scales_with_density(void)
{
    /* The tests run at 2x; this pair captures 4x, so the 8 dp pinch floor
     * becomes 32 px instead of 16.  A 90 px grip must then change by 32 px
     * before the zoom starts, not by the 16 px a 2x screen needs. */
    Wc3DirectTouch dt = make_camera_recognizer(120);
    wc3_direct_touch_set_density_milli(4000);
    events_clear();

    wc3_direct_touch_down(&dt, 126, 400.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 127, 490.0f, 600.0f, 1010);
    assert(g_event_count == 1);

    /* 90 -> 120 px is a 30 px change: below the 32 px floor. */
    wc3_direct_touch_move(&dt, 126, 385.0f, 600.0f, 1020);
    wc3_direct_touch_move(&dt, 127, 505.0f, 600.0f, 1030);
    assert(g_event_count == 1);

    /* 90 -> 125 px crosses it; the frozen centroid proves the mode. */
    wc3_direct_touch_move(&dt, 126, 380.0f, 600.0f, 1040);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("4x density x", g_events[1].x, 0.445f);
    expect_camera_scroll_pinch(1, 90.0f / 125.0f);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pair_ignores_nonfield_contacts(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* A raw NATIVE contact is alive, but it is not an eligible FIELD partner
     * and must not prevent the two field fingers from pairing. */
    wc3_direct_touch_down_route(&dt, 70, 100.0f, 100.0f, 1000,
                                WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    wc3_direct_touch_down(&dt, 71, 500.0f, 600.0f, 1010);
    wc3_direct_touch_down(&dt, 72, 540.0f, 600.0f, 1020);

    assert(wc3_direct_touch_active_count(&dt) == 3);
    assert(wc3_direct_touch_contact_role(&dt, 71) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 72) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    wc3_direct_touch_reset(&dt);

    /* The portrait follow owns its pointer and is not a pair partner either. */
    events_clear();
    wc3_direct_touch_down_route(&dt, 73, 100.0f, 100.0f, 2000,
                                WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);
    wc3_direct_touch_down(&dt, 74, 500.0f, 600.0f, 2010);
    wc3_direct_touch_down(&dt, 75, 540.0f, 600.0f, 2020);

    assert(wc3_direct_touch_active_count(&dt) == 3);
    assert(wc3_direct_touch_contact_role(&dt, 73) == WC3_DT_CONTACT_ACTION);
    assert(wc3_direct_touch_contact_role(&dt, 74) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 75) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_event_count == 2);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FOLLOW_START);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pair_ignores_action_contact(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* The first finger is already an ACTION selection.  The next two field
     * fingers are still an unassigned pair. */
    wc3_direct_touch_down(&dt, 76, 100.0f, 100.0f, 1000);
    assert(wc3_direct_touch_tick(&dt, 1121) == 1);
    assert(wc3_direct_touch_contact_role(&dt, 76) ==
           WC3_DT_CONTACT_ACTION);
    events_clear();

    wc3_direct_touch_down(&dt, 77, 500.0f, 600.0f, 1130);
    wc3_direct_touch_down(&dt, 78, 540.0f, 600.0f, 1140);

    assert(wc3_direct_touch_contact_role(&dt, 76) ==
           WC3_DT_CONTACT_ACTION);
    assert(wc3_direct_touch_contact_role(&dt, 77) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 78) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_three_eligible_is_ambiguous(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(500);
    events_clear();

    /* The first two are too far apart to pair even through the wider pinch
     * grip (700 px vs. the 200 px limit), so both stay eligible.  A third
     * finger close to one of them must not guess a partner. */
    wc3_direct_touch_down(&dt, 79, 100.0f, 100.0f, 0);
    wc3_direct_touch_down(&dt, 80, 800.0f, 100.0f, 10);
    wc3_direct_touch_down(&dt, 81, 140.0f, 100.0f, 20);

    assert(wc3_direct_touch_contact_role(&dt, 79) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 80) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 81) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_event_count == 0);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_resize_ends_pair(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 82, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 83, 540.0f, 600.0f, 1010);
    assert(g_event_count == 1);

    wc3_direct_touch_set_size(&dt, 900.0f, 1000.0f);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);

    /* The pointers still finish normally, but the pair is already closed. */
    wc3_direct_touch_up(&dt, 83, 540.0f, 600.0f, 1050);
    wc3_direct_touch_up(&dt, 82, 500.0f, 600.0f, 1060);
    assert(g_event_count == 2);
}

static void test_camera_scroll_direct_without_sd2_keys(void)
{
    Wc3DirectTouch dt = make_recognizer();
    Wc3DirectTouchCameraScrollConfig config;
    memset(&config, 0, sizeof(config));
    config.pair_max_px = 100.0f;
    config.pair_window_ms = 300;
    wc3_direct_touch_set_camera_scroll(&dt, &config, NULL, NULL);
    events_clear();

    /* Direct mode is an event producer: the authored Sd2 keycodes are not a
     * prerequisite.  Only the sink is. */
    wc3_direct_touch_down(&dt, 0, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 1, 540.0f, 600.0f, 1010);
    assert(wc3_direct_touch_contact_role(&dt, 0) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 1) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    wc3_direct_touch_reset(&dt);

    /* Switching to the key-pulse fallback without a key callback disables
     * the pair instead of consuming two FIELD contacts silently. */
    wc3_direct_touch_set_camera_scroll_direct(&dt, 0);
    events_clear();
    wc3_direct_touch_down(&dt, 2, 500.0f, 600.0f, 2000);
    wc3_direct_touch_down(&dt, 3, 540.0f, 600.0f, 2010);
    assert(wc3_direct_touch_contact_role(&dt, 2) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 3) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_event_count == 0);
    wc3_direct_touch_reset(&dt);

    /* And back to direct. */
    wc3_direct_touch_set_camera_scroll_direct(&dt, 1);
    events_clear();
    wc3_direct_touch_down(&dt, 4, 500.0f, 600.0f, 3000);
    wc3_direct_touch_down(&dt, 5, 540.0f, 600.0f, 3010);
    assert(wc3_direct_touch_contact_role(&dt, 4) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 5) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_event_count == 1);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_far_keeps_two_finger_pan(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 82, 100.0f, 100.0f, 0);
    wc3_direct_touch_down(&dt, 83, 500.0f, 500.0f, 10);
    assert(wc3_direct_touch_contact_role(&dt, 82) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 83) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_hover_count == 2);
    assert(g_event_count == 0);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_move(&dt, 82, 130.0f, 100.0f, 50);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(wc3_direct_touch_camera_pointer(&dt) == 82);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_default_pair_radius(void)
{
    Wc3DirectTouch dt;
    wc3_direct_touch_init(&dt, 1000.0f, 1000.0f, 20.0f, 120,
                          sink, NULL);
    wc3_direct_touch_set_haptic(&dt, haptic, NULL, 3);
    Wc3DirectTouchCameraScrollConfig config;
    memset(&config, 0, sizeof(config));
    config.up_keycode = 117;
    config.down_keycode = 112;
    config.left_keycode = 119;
    config.right_keycode = 118;
    config.step_px = 30.0f;
    config.hold_step_px = 30.0f;
    config.pair_max_px = 0.0f;   /* 35% of the 1000 px short side */
    config.pair_window_ms = 300;
    config.hold_horizontal = 1;
    wc3_direct_touch_set_camera_scroll(&dt, &config, camera_key, NULL);
    events_clear();

    /* A normal two-finger camera grip is about 300 px apart here. */
    wc3_direct_touch_down(&dt, 86, 500.0f, 500.0f, 1000);
    wc3_direct_touch_down(&dt, 87, 800.0f, 500.0f, 1010);
    assert(wc3_direct_touch_contact_role(&dt, 86) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(wc3_direct_touch_contact_role(&dt, 87) ==
           WC3_DT_CONTACT_CAMERA_SCROLL);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_camera_key_count == 0);
    wc3_direct_touch_reset(&dt);

    /* A deliberately widespread pair beyond twice the tilt radius still
     * takes the legacy two-finger camera/selection path. */
    events_clear();
    wc3_direct_touch_down(&dt, 88, 50.0f, 50.0f, 2000);
    wc3_direct_touch_down(&dt, 89, 600.0f, 600.0f, 2010);
    assert(wc3_direct_touch_contact_role(&dt, 88) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 89) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_hover_count == 2);
    wc3_direct_touch_move(&dt, 88, 80.0f, 50.0f, 2050);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_late_second_keeps_pending(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(500);
    events_clear();

    wc3_direct_touch_down(&dt, 84, 500.0f, 600.0f, 0);
    wc3_direct_touch_down(&dt, 85, 540.0f, 600.0f, 301);
    assert(wc3_direct_touch_contact_role(&dt, 84) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 85) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_event_count == 0);
    assert(g_hover_count == 2);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_first_hold_wins_without_delay(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 86, 500.0f, 600.0f, 0);
    assert(wc3_direct_touch_tick(&dt, 120) == 1);
    assert(wc3_direct_touch_contact_role(&dt, 86) ==
           WC3_DT_CONTACT_ACTION);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    assert(g_haptic_count == 1);

    wc3_direct_touch_down(&dt, 87, 540.0f, 600.0f, 130);
    assert(wc3_direct_touch_contact_role(&dt, 86) ==
           WC3_DT_CONTACT_ACTION);
    assert(wc3_direct_touch_contact_role(&dt, 87) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_event_count == 1);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_first_moved_blocks_pair(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(500);
    events_clear();

    wc3_direct_touch_down(&dt, 88, 500.0f, 600.0f, 0);
    wc3_direct_touch_move(&dt, 88, 521.0f, 600.0f, 10);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(wc3_direct_touch_contact_role(&dt, 88) ==
           WC3_DT_CONTACT_CAMERA);

    wc3_direct_touch_down(&dt, 89, 540.0f, 600.0f, 20);
    assert(wc3_direct_touch_contact_role(&dt, 88) ==
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_contact_role(&dt, 89) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_event_count == 1);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_vertical_direction_and_release(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 90, 500.0f, 600.0f, 1000);
    wc3_direct_touch_down(&dt, 91, 540.0f, 600.0f, 1010);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_camera_key_count == 0);

    /* Every MOVE publishes the live centroid; the guest turns the net travel
     * into tilt deltas.  The first finger moves half the centroid, the second
     * completes it. */
    wc3_direct_touch_move(&dt, 90, 500.0f, 569.0f, 1020);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("tilt half y", g_events[1].y, 0.5845f);
    wc3_direct_touch_move(&dt, 91, 540.0f, 569.0f, 1030);
    assert(g_event_count == 3);
    expect_camera_scroll_event(2, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("tilt full y", g_events[2].y, 0.569f);

    /* More travel keeps producing moves, with no threshold or key pulse. */
    wc3_direct_touch_move(&dt, 90, 500.0f, 539.0f, 1040);
    wc3_direct_touch_move(&dt, 91, 540.0f, 539.0f, 1050);
    assert(g_event_count == 5);
    expect_camera_scroll_event(3, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_event(4, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("tilt deeper y", g_events[4].y, 0.539f);

    /* Reversal is just more centroid travel in the other direction. */
    wc3_direct_touch_move(&dt, 90, 500.0f, 661.0f, 1060);
    assert(g_event_count == 6);
    expect_camera_scroll_event(5, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("tilt reverse y", g_events[5].y, 0.6f);

    /* Lifting either finger ends the pair. */
    wc3_direct_touch_up(&dt, 90, 500.0f, 661.0f, 1080);
    assert(g_event_count == 7);
    expect_camera_scroll_event(6, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);

    /* The remaining finger is inert until its own UP. */
    wc3_direct_touch_move(&dt, 91, 540.0f, 700.0f, 1090);
    wc3_direct_touch_up(&dt, 91, 540.0f, 700.0f, 1100);
    assert(g_event_count == 7);
    assert(g_camera_key_count == 0);
    assert(g_haptic_count == 0);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_camera_scroll_horizontal_move(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 92, 500.0f, 600.0f, 2000);
    wc3_direct_touch_down(&dt, 93, 540.0f, 600.0f, 2010);
    assert(g_event_count == 1);

    /* The first pointer update is ambiguous while both fingers travel along
     * the pair axis, so the pair commits on the second and then publishes
     * every centroid, including small reversals; no hold threshold latches
     * a key. */
    wc3_direct_touch_move(&dt, 92, 540.0f, 600.0f, 2020);
    assert(g_event_count == 1);
    wc3_direct_touch_move(&dt, 93, 580.0f, 600.0f, 2030);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("rotate right x", g_events[1].x, 0.56f);

    wc3_direct_touch_move(&dt, 92, 510.0f, 600.0f, 2040);
    wc3_direct_touch_move(&dt, 93, 550.0f, 600.0f, 2050);
    assert(g_event_count == 4);
    expect_near("rotate back x", g_events[3].x, 0.53f);

    /* A reversal to the left is continuous travel too. */
    wc3_direct_touch_move(&dt, 92, 460.0f, 600.0f, 2060);
    wc3_direct_touch_move(&dt, 93, 460.0f, 600.0f, 2070);
    assert(g_event_count == 6);
    expect_near("rotate left x", g_events[5].x, 0.46f);

    wc3_direct_touch_move(&dt, 92, 490.0f, 600.0f, 2080);
    wc3_direct_touch_move(&dt, 93, 500.0f, 600.0f, 2090);
    assert(g_event_count == 8);
    expect_near("rotate settle x", g_events[7].x, 0.495f);

    wc3_direct_touch_up(&dt, 92, 490.0f, 600.0f, 2100);
    assert(g_event_count == 9);
    expect_camera_scroll_event(8, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    wc3_direct_touch_up(&dt, 93, 500.0f, 600.0f, 2110);
    assert(g_event_count == 9);
    assert(g_camera_key_count == 0);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_camera_scroll_continuous_below_legacy_thresholds(void)
{
    /* The profile still supplies a 30 px normal threshold and a 100 px hold
     * threshold, but the direct-camera path must not wait for either.  A
     * 4 px finger move (2 px of centroid travel) is already published. */
    Wc3DirectTouch dt = make_camera_recognizer_thresholds(
        120, 30.0f, 100.0f, 100.0f);
    events_clear();

    wc3_direct_touch_down(&dt, 102, 500.0f, 600.0f, 0);
    wc3_direct_touch_down(&dt, 103, 540.0f, 600.0f, 10);
    assert(g_event_count == 1);

    wc3_direct_touch_move(&dt, 102, 500.0f, 596.0f, 20);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("below-threshold tilt y", g_events[1].y, 0.598f);

    wc3_direct_touch_move(&dt, 103, 541.0f, 600.0f, 30);
    assert(g_event_count == 3);
    expect_camera_scroll_event(2, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_near("below-threshold rotate x", g_events[2].x, 0.5205f);

    wc3_direct_touch_up(&dt, 102, 500.0f, 596.0f, 40);
    assert(g_event_count == 4);
    expect_camera_scroll_event(3, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    wc3_direct_touch_up(&dt, 103, 541.0f, 600.0f, 50);
    assert(g_camera_key_count == 0);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_camera_scroll_one_finger_lift(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 94, 500.0f, 600.0f, 3000);
    wc3_direct_touch_down(&dt, 95, 540.0f, 600.0f, 3010);
    wc3_direct_touch_move(&dt, 94, 500.0f, 560.0f, 3020);
    wc3_direct_touch_move(&dt, 95, 540.0f, 560.0f, 3030);
    assert(g_event_count == 3);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_event(2, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);

    wc3_direct_touch_up(&dt, 94, 500.0f, 560.0f, 3040);
    assert(g_event_count == 4);
    expect_camera_scroll_event(3, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);

    /* The remaining finger must not turn into a tap, camera pan, or a
     * second camera-scroll gesture. */
    wc3_direct_touch_move(&dt, 95, 700.0f, 400.0f, 3050);
    assert(g_event_count == 4);
    assert(wc3_direct_touch_active_count(&dt) == 1);

    wc3_direct_touch_up(&dt, 95, 700.0f, 400.0f, 3060);
    assert(g_event_count == 4);
    assert(g_camera_key_count == 0);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_camera_scroll_reset_releases(void)
{
    Wc3DirectTouch dt = make_camera_recognizer_thresholds(
        120, 30.0f, 100.0f, 100.0f);
    events_clear();

    wc3_direct_touch_down(&dt, 96, 500.0f, 600.0f, 4000);
    wc3_direct_touch_down(&dt, 97, 540.0f, 600.0f, 4010);
    wc3_direct_touch_move(&dt, 96, 540.0f, 560.0f, 4020);
    wc3_direct_touch_move(&dt, 97, 580.0f, 560.0f, 4030);
    assert(g_event_count == 3);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    expect_camera_scroll_event(2, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);

    wc3_direct_touch_move(&dt, 96, 640.0f, 560.0f, 4040);
    wc3_direct_touch_move(&dt, 97, 680.0f, 560.0f, 4050);
    assert(g_event_count == 5);

    wc3_direct_touch_reset(&dt);
    assert(g_event_count == 6);
    expect_camera_scroll_event(5, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_camera_key_count == 0);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 0);
}

static void test_camera_scroll_disabled_keeps_close_two_finger_pan(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 98, 500.0f, 600.0f, 5000);
    wc3_direct_touch_down(&dt, 99, 540.0f, 600.0f, 5010);
    assert(wc3_direct_touch_contact_role(&dt, 98) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 99) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(g_hover_count == 2);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_move(&dt, 98, 530.0f, 600.0f, 5020);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(wc3_direct_touch_camera_pointer(&dt) == 98);
    assert(g_camera_key_count == 0);

    wc3_direct_touch_reset(&dt);
}

static void test_camera_scroll_pair_does_not_arm_hold(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    wc3_direct_touch_down(&dt, 100, 500.0f, 600.0f, 6000);
    wc3_direct_touch_down(&dt, 101, 540.0f, 600.0f, 6010);
    assert(wc3_direct_touch_tick(&dt, 6120) == 0);
    assert(wc3_direct_touch_tick(&dt, 7000) == 0);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 0);
    assert(g_event_count == 1);
    expect_camera_scroll_event(0, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_haptic_count == 0);

    wc3_direct_touch_reset(&dt);
    assert(g_event_count == 2);
    expect_camera_scroll_event(1, WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
}

static void test_camera_scroll_legacy_key_fallback(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    wc3_direct_touch_set_camera_scroll_direct(&dt, 0);
    events_clear();

    wc3_direct_touch_down(&dt, 110, 500.0f, 600.0f, 7100);
    wc3_direct_touch_down(&dt, 111, 540.0f, 600.0f, 7110);
    assert(g_event_count == 0);

    /* The fallback keeps the old 30 px discrete tilt pulse. */
    wc3_direct_touch_move(&dt, 110, 500.0f, 569.0f, 7120);
    wc3_direct_touch_move(&dt, 111, 540.0f, 569.0f, 7130);
    assert(g_camera_key_count == 2);
    assert(g_camera_keys[0].keycode == 117);
    assert(g_camera_keys[0].down == 1);
    assert(g_camera_keys[1].keycode == 117);
    assert(g_camera_keys[1].down == 0);

    wc3_direct_touch_reset(&dt);
    assert(g_camera_key_count == 2);
    assert(g_event_count == 0);
}

static void test_action_first_second_finger_camera(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* The first finger is already the ACTION cursor after a long press. */
    wc3_direct_touch_down(&dt, 40, 200.0f, 200.0f, 0);
    assert(wc3_direct_touch_tick(&dt, 130) == 1);
    assert(wc3_direct_touch_contact_role(&dt, 40) == WC3_DT_CONTACT_ACTION);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);

    /* The second finger lands later and still owns a camera claim: a quick
     * swipe in the field must become the camera, not a second cursor. */
    wc3_direct_touch_down(&dt, 41, 700.0f, 300.0f, 200);
    assert(wc3_direct_touch_contact_role(&dt, 41) == WC3_DT_CONTACT_UNASSIGNED);
    wc3_direct_touch_move(&dt, 41, 730.0f, 300.0f, 240);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].gesture_id != 0u);
    assert(wc3_direct_touch_camera_pointer(&dt) == 41);
    assert(wc3_direct_touch_action_pointer(&dt) == 40);
    /* DOWN 40, the long-press arm, and DOWN 41 each published a hover. */
    assert(g_hover_count == 3);

    /* The cursor keeps its native selection drag while the camera pans. */
    wc3_direct_touch_move(&dt, 40, 220.0f, 210.0f, 260);
    assert(g_event_count == 4);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    wc3_direct_touch_move(&dt, 41, 760.0f, 320.0f, 280);
    assert(g_event_count == 5);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[4].owner_role == WC3_DT_OWNER_CAMERA);

    wc3_direct_touch_up(&dt, 41, 760.0f, 320.0f, 300);
    wc3_direct_touch_up(&dt, 40, 220.0f, 210.0f, 320);
    assert(g_event_count == 7);
    assert(g_events[5].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[6].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_camera_first_second_finger_tap(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* The camera finger is already panning. */
    wc3_direct_touch_down(&dt, 60, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 60, 130.0f, 100.0f, 20);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);

    /* A second finger stays a full camera candidate while the first camera
     * drag is active.  A stationary release is still an ACTION tap, and a
     * quick swipe can instead join the camera pan (covered separately). */
    wc3_direct_touch_down(&dt, 61, 500.0f, 500.0f, 60);
    assert(wc3_direct_touch_contact_role(&dt, 61) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_camera_pointer(&dt) == 60);
    assert(g_event_count == 1);
    /* DOWN 60 and DOWN 61 each published a field hover. */
    assert(g_hover_count == 2);

    /* Its first tap reaches the semantic path while the camera continues. */
    wc3_direct_touch_up(&dt, 61, 500.0f, 500.0f, 80);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_TAP);
    assert(g_events[1].owner_role == WC3_DT_OWNER_ACTION);
    assert(g_events[1].route == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    /* The two DOWN hovers plus the release hover. */
    assert(g_hover_count == 3);

    wc3_direct_touch_move(&dt, 60, 160.0f, 120.0f, 100);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);

    wc3_direct_touch_up(&dt, 60, 160.0f, 120.0f, 120);
    assert(g_event_count == 4);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_second_finger_joins_camera(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 70, 100.0f, 100.0f, 0);
    wc3_direct_touch_move(&dt, 70, 130.0f, 100.0f, 20);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    const uint32_t first_gid = g_events[0].gesture_id;
    assert(first_gid != 0u);

    /* The second finger stays a camera candidate even while the first pan
     * is live.  Its quick swipe claims its own camera gesture. */
    wc3_direct_touch_down(&dt, 71, 500.0f, 500.0f, 30);
    assert(wc3_direct_touch_contact_role(&dt, 71) ==
           WC3_DT_CONTACT_UNASSIGNED);
    wc3_direct_touch_move(&dt, 71, 540.0f, 500.0f, 50);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].pointer_id == 71);
    assert(g_events[1].gesture_id != 0u);
    assert(g_events[1].gesture_id != first_gid);
    const uint32_t second_gid = g_events[1].gesture_id;
    assert(wc3_direct_touch_contact_role(&dt, 70) ==
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_contact_role(&dt, 71) ==
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_camera_pointer(&dt) == 70);
    /* DOWN 70 and DOWN 71 each published a field hover. */
    assert(g_hover_count == 2);

    /* Both fingers keep their own camera stream. */
    wc3_direct_touch_move(&dt, 70, 160.0f, 120.0f, 70);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[2].pointer_id == 70);
    assert(g_events[2].gesture_id == first_gid);
    wc3_direct_touch_move(&dt, 71, 580.0f, 520.0f, 90);
    assert(g_event_count == 4);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[3].pointer_id == 71);
    assert(g_events[3].gesture_id == second_gid);

    /* Releasing the first finger must not cancel the second camera pan. */
    wc3_direct_touch_up(&dt, 70, 160.0f, 120.0f, 110);
    assert(g_event_count == 5);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[4].pointer_id == 70);
    assert(g_events[4].gesture_id == first_gid);
    assert(wc3_direct_touch_active_count(&dt) == 1);
    assert(wc3_direct_touch_contact_role(&dt, 71) ==
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_camera_pointer(&dt) == 71);

    wc3_direct_touch_move(&dt, 71, 620.0f, 540.0f, 130);
    assert(g_event_count == 6);
    assert(g_events[5].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[5].pointer_id == 71);
    assert(g_events[5].gesture_id == second_gid);

    wc3_direct_touch_up(&dt, 71, 620.0f, 540.0f, 150);
    assert(g_event_count == 7);
    assert(g_events[6].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[6].pointer_id == 71);
    assert(g_events[6].gesture_id == second_gid);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(wc3_direct_touch_camera_pointer(&dt) == -1);
}

static void test_reset_discards_pending(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    wc3_direct_touch_down(&dt, 6, 100.0f, 100.0f, 0);
    wc3_direct_touch_reset(&dt);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(wc3_direct_touch_tick(&dt, 1000) == 0);
    wc3_direct_touch_up(&dt, 6, 100.0f, 100.0f, 1100);
    assert(g_event_count == 0);
}

static void test_pointer_snapshot(void)
{
    Wc3DirectTouch dt = make_recognizer();
    wc3_direct_touch_down(&dt, 7, 10.0f, 20.0f, 0);
    wc3_direct_touch_move(&dt, 7, 30.0f, 40.0f, 1);

    int id = -1;
    float x = 0.0f, y = 0.0f;
    assert(wc3_direct_touch_pointer_at(&dt, 0, &id, &x, &y) == 1);
    assert(id == 7);
    expect_near("snapshot x", x, 30.0f);
    expect_near("snapshot y", y, 40.0f);
    assert(wc3_direct_touch_pointer_at(&dt, 1, &id, &x, &y) == 0);
}

static void test_coordinate_mapping(void)
{
    /* Surface fraction -> client pixel float.  The +0.5 offset is the
     * existing mouse-path rounding; the native input event then truncates
     * to an integer pixel before 0x6F8B38A0. */
    expect_near("surface left", wc3_dt_surface_to_client(0.0f, 800), 0.5f);
    expect_near("surface mid", wc3_dt_surface_to_client(0.5f, 800), 400.0f);
    expect_near("surface right", wc3_dt_surface_to_client(1.0f, 800), 799.0f);
    expect_near("surface clamp", wc3_dt_surface_to_client(2.0f, 800), 799.0f);
    expect_near("surface negative", wc3_dt_surface_to_client(-1.0f, 800), 0.0f);

    expect_near("pixel left", wc3_dt_client_pixel(0.0f, 800), 0.0f);
    expect_near("pixel mid", wc3_dt_client_pixel(0.5f, 800), 400.0f);
    expect_near("pixel right", wc3_dt_client_pixel(1.0f, 800), 799.0f);
    expect_near("pixel y mid", wc3_dt_client_pixel(0.5f, 600), 300.0f);

    /* 0x6F8B38A0 multiplies by 0x6FAA9328 (0.8f) and 0x6FAA9324 (0.6f). */
    expect_near("pick x mid",
                wc3_dt_pick_axis(wc3_dt_client_pixel(0.5f, 800), 0.8f),
                320.0f);
    expect_near("pick y mid",
                wc3_dt_pick_axis(wc3_dt_client_pixel(0.5f, 600), 0.6f),
                180.0f);
    expect_near("pick x right",
                wc3_dt_pick_axis(wc3_dt_client_pixel(1.0f, 800), 0.8f),
                639.2f);
    expect_near("pick y bottom",
                wc3_dt_pick_axis(wc3_dt_client_pixel(1.0f, 600), 0.6f),
                359.4f);
}

static void test_native_smart_branch(void)
{
    /* L_6F393058: result == 0 is an ability order.  A nonzero result
     * with the 0x6FD707E8 flag clear is the ground path.  With the flag
     * set, the unit path accepts an ability below 0xDC; 0xDC is the
     * unit-target marker and 0xDD is the ground-move code, both low. */
    assert(!wc3_dt_native_smart_is_low(0u, 0u));
    assert(!wc3_dt_native_smart_is_low(0u, 1u));
    assert(wc3_dt_native_smart_is_low(0xDDu, 0u));
    assert(wc3_dt_native_smart_is_low(0xDDu, 1u));
    assert(wc3_dt_native_smart_is_low(0xB8u, 0u));
    assert(!wc3_dt_native_smart_is_low(0xB8u, 1u));
    assert(wc3_dt_native_smart_is_low(0xDCu, 0u));
    assert(wc3_dt_native_smart_is_low(0xDCu, 1u));
    assert(wc3_dt_native_smart_is_low(0x98u, 0u));
    assert(!wc3_dt_native_smart_is_low(0x98u, 1u));

    /* 0x6F370DA0 maps only 3..0xDB.  Codes 1 and 2 fall through to the
     * default, so no ability order is issued and the fallback point order
     * is move/patrol even when another validator set the 0xDC flag. */
    assert(wc3_dt_native_smart_is_low(1u, 0u));
    assert(wc3_dt_native_smart_is_low(1u, 1u));
    assert(wc3_dt_native_smart_is_low(2u, 1u));
    assert(!wc3_dt_native_smart_is_low(3u, 1u));

    /* Concrete low-list query: the game accepts rally 0xD000C and patrol
     * 0xD0016 with 0 and rejects them with 0xDD.  The move answer is
     * authoritative only on the unit path (result != 0 or flag != 0).
     * A damaged Ancient with a Wisp's Renew returns branch 0/flag 0 and a
     * concrete move answer of 0 (the ground-move fallback), while rally and
     * patrol reject with 0xDD; the move answer must not demote the ability.
     * Only branch result 0 is ambiguous, so only it pays for the concrete
     * queries. */
    assert(wc3_dt_low_order_is_low(0u));
    assert(!wc3_dt_low_order_is_low(0xDDu));
    assert(!wc3_dt_low_order_is_low(0x98u));
    assert(wc3_dt_smart_needs_concrete(0u));
    assert(!wc3_dt_smart_needs_concrete(1u));
    assert(!wc3_dt_smart_needs_concrete(2u));
    assert(!wc3_dt_smart_needs_concrete(3u));
    assert(!wc3_dt_smart_needs_concrete(0x98u));
    assert(!wc3_dt_smart_needs_concrete(0xDCu));
    assert(!wc3_dt_smart_needs_concrete(0xDDu));

    assert(!wc3_dt_concrete_move_authoritative(0u, 0u));
    assert(wc3_dt_concrete_move_authoritative(0u, 1u));
    assert(wc3_dt_concrete_move_authoritative(0xDCu, 0u));
    assert(wc3_dt_concrete_move_authoritative(0xDDu, 1u));
    assert(wc3_dt_concrete_low(0u, 0u, 0u, 0xDDu, 0xDDu) == 0);
    assert(wc3_dt_concrete_low(0u, 1u, 0u, 0xDDu, 0xDDu) == 1);
    assert(wc3_dt_concrete_low(0u, 0u, 0xDDu, 0u, 0xDDu) == 1);
    assert(wc3_dt_concrete_low(0u, 0u, 0xDDu, 0xDDu, 0u) == 1);
    assert(wc3_dt_concrete_low(0u, 0u, 0xDDu, 0xDDu, 0xDDu) == 0);

    /* Result 0 with the flag clear is the shared move/ability code.  It is
     * the only HIGH that must ask the target before issuing an order. */
    assert(wc3_dt_native_smart_is_ambiguous_high(0u, 0u));
    assert(!wc3_dt_native_smart_is_ambiguous_high(0u, 1u));
    assert(!wc3_dt_native_smart_is_ambiguous_high(0x10u, 1u));
    assert(!wc3_dt_native_smart_is_ambiguous_high(0xDCu, 1u));
}

static Wc3DtNativeSelectionSnapshot make_selection_snapshot(void)
{
    Wc3DtNativeSelectionSnapshot snapshot;
    memset(&snapshot, 0, sizeof snapshot);
    snapshot.query_ok = 1;
    snapshot.concrete_ok = 1;
    return snapshot;
}

static Wc3DtNativeTargetSnapshot make_target_snapshot(void)
{
    Wc3DtNativeTargetSnapshot snapshot;
    memset(&snapshot, 0, sizeof snapshot);
    snapshot.attempted = 1;
    snapshot.unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.descriptor_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.cargo_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.unit_answer = UINT32_MAX;
    snapshot.descriptor_answer = UINT32_MAX;
    snapshot.cargo_answer = UINT32_MAX;
    return snapshot;
}

/*
 * Compile-time owner/health-free contract.  The verdict may consume only the
 * native selection snapshot.  Adding a target owner or target health argument
 * fails to compile here before a runtime test can silently ignore it.
 */
typedef Wc3DtSelectionVerdict (*DtSelectionVerdictFn)(
    const Wc3DtNativeSelectionSnapshot *);

static void test_smart_selection_verdict(void)
{
    DtSelectionVerdictFn const verdict = wc3_dt_selection_verdict;
    Wc3DtNativeSelectionSnapshot snapshot = make_selection_snapshot();

    /* A failed or missing selection query is the safe fallback, never HIGH
     * and never a silent LOW. */
    assert(verdict(NULL) == WC3_DT_SELECTION_FALLBACK);
    snapshot.query_ok = 0;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_FALLBACK);

    /* Without concrete queries the native branch alone decides. */
    snapshot = make_selection_snapshot();
    snapshot.result = 0u;
    snapshot.flag = 0u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_HIGH);
    snapshot.result = 0x10u;
    snapshot.flag = 1u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_HIGH);
    snapshot.result = 0xDCu;
    snapshot.flag = 1u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_LOW);
    snapshot.result = 0xDDu;
    snapshot.flag = 0u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_LOW);

    /* Only branch result 0 asks the concrete low-list orders.  A failed
     * concrete query is FALLBACK rather than a guessed branch. */
    snapshot = make_selection_snapshot();
    snapshot.result = 0u;
    snapshot.flag = 0u;
    snapshot.concrete_queried = 1;
    snapshot.concrete_ok = 0;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_FALLBACK);

    /* Result 0/flag 0 with a concrete move accept is the native ability path:
     * the move answer is not authoritative there and must not demote HIGH.
     * The 2026-12-02 live neutral gold mine trace is exactly this shape:
     * result 0/flag 0, move 0, rally/patrol 0xDD, full-health repairable
     * target, target unit/descriptor 0xDD.  Target ownership and target
     * health are not inputs, so tap orders harvest and long tap selects. */
    snapshot.concrete_ok = 1;
    snapshot.move = 0u;
    snapshot.rally = 0xDDu;
    snapshot.patrol = 0xDDu;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_HIGH);

    /* On the unit path the concrete accept is authoritative LOW. */
    snapshot.flag = 1u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_LOW);
    snapshot.move = 0xDDu;
    snapshot.rally = 0u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_LOW);
    snapshot.rally = 0xDDu;
    snapshot.patrol = 0u;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_LOW);
    snapshot.patrol = 0xDDu;
    assert(verdict(&snapshot) == WC3_DT_SELECTION_HIGH);
}

static void test_smart_target_verdict(void)
{
    Wc3DtNativeTargetSnapshot snapshot = make_target_snapshot();

    assert(wc3_dt_target_verdict(0xDCu, NULL) == WC3_DT_TARGET_UNKNOWN);
    snapshot.attempted = 0;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);

    /* Unit-target execution evidence: 0x52 is an explicit accept.  Raw 0 is
     * never generic execution proof: the target oracle only says that some
     * target ability accepted, and a Town Hall Rally can return the same 0
     * for a farm.  The named Cargo/Replenish adapters are the only raw-zero
     * execution lifts. */
    snapshot = make_target_snapshot();
    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0x52u;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION);
    snapshot.unit_answer = 0u;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_REFUSE);
    assert(wc3_dt_target_verdict(0xDDu, &snapshot) ==
           WC3_DT_TARGET_REFUSE);
    snapshot.unit_answer = 0xDDu;
    assert(wc3_dt_target_verdict(0xDDu, &snapshot) ==
           WC3_DT_TARGET_REFUSE);
    snapshot.unit_status = WC3_DT_ADAPTER_FAILED;
    snapshot.unit_answer = UINT32_MAX;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);

    /* A named Replenish adapter is specific execution authority.  It accepts
     * raw 0/0x52 and refuses 0xDD even when the generic unit answer is 0. */
    snapshot = make_target_snapshot();
    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0u;
    snapshot.replenish_status = WC3_DT_ADAPTER_OK;
    snapshot.replenish_answer = 0u;
    assert(wc3_dt_target_verdict(0xDDu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION);
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION);
    snapshot.replenish_answer = 0xDDu;
    assert(wc3_dt_target_verdict(0xDDu, &snapshot) ==
           WC3_DT_TARGET_REFUSE);
    snapshot.replenish_status = WC3_DT_ADAPTER_FAILED;
    snapshot.replenish_answer = UINT32_MAX;
    assert(wc3_dt_target_verdict(0xDDu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);

    /* Descriptor evidence is capability-only.  It is a candidate for the
     * gesture table, but cannot lift LOW to HIGH by itself. */
    snapshot = make_target_snapshot();
    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0xDDu;
    snapshot.descriptor_status = WC3_DT_ADAPTER_OK;
    snapshot.descriptor_answer = 0x52u;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_CAPABILITY);
    snapshot.unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    snapshot.unit_answer = UINT32_MAX;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_CAPABILITY);
    snapshot.descriptor_status = WC3_DT_ADAPTER_FAILED;
    snapshot.descriptor_answer = UINT32_MAX;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);

    /* Empty descriptorless transport shape is capability-only too. */
    snapshot = make_target_snapshot();
    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0u;
    snapshot.descriptor_status = WC3_DT_ADAPTER_OK;
    snapshot.descriptor_answer = 0xDCu;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_CAPABILITY);

    /* A named Cargo validator is specific execution authority.  It wins
     * over generic evidence in both directions: 0x52 accepts even when the
     * generic unit oracle refuses, and 0xDD refuses even when the generic
     * oracle accepts. */
    snapshot = make_target_snapshot();
    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0xDDu;
    snapshot.cargo_status = WC3_DT_ADAPTER_OK;
    snapshot.cargo_answer = 0x52u;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION);
    snapshot.unit_answer = 0x52u;
    snapshot.cargo_answer = 0xDDu;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_REFUSE);

    /* A specific failure is UNKNOWN, not a fallback to generic refusal. */
    snapshot.cargo_status = WC3_DT_ADAPTER_FAILED;
    snapshot.cargo_answer = UINT32_MAX;
    snapshot.unit_answer = 0x52u;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);
    snapshot.unit_answer = 0xDDu;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);

    /* 0xB8 remains a strong explicit Cargo accept for the legacy entry. */
    snapshot.cargo_status = WC3_DT_ADAPTER_OK;
    snapshot.cargo_answer = 0xB8u;
    snapshot.unit_answer = 0xDDu;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION);

    /* DIRECT_TOUCH_TARGET_ACTION_GESTURE_SYSTEM §14: the named validator is
     * asked the resolved load 0xD000F.  Raw 0 is reached on the real
     * capacity branch after the generic validators already answered 0xDD,
     * so it is a specific execution accept even with unit/descriptor 0xDD. */
    snapshot.cargo_answer = 0u;
    snapshot.unit_answer = 0xDDu;
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_ACCEPT_EXECUTION);

    /* A control unit with no target adapter evidence is unknown, not an
     * accidental accept. */
    snapshot = make_target_snapshot();
    assert(wc3_dt_target_verdict(0xDCu, &snapshot) ==
           WC3_DT_TARGET_UNKNOWN);
}

static void check_decision(const char *name, Wc3DtDecision decision,
                           Wc3DtPriority priority,
                           Wc3DtDecisionReason reason,
                           Wc3DtGestureAction tap,
                           Wc3DtGestureAction long_action)
{
    if (decision.priority != priority || decision.reason != reason ||
        decision.tap_action != tap || decision.long_action != long_action) {
        fprintf(stderr,
                "FAIL: %s got priority=%d reason=%d tap=%d long=%d "
                "want priority=%d reason=%d tap=%d long=%d\n",
                name, (int)decision.priority, (int)decision.reason,
                (int)decision.tap_action, (int)decision.long_action,
                (int)priority, (int)reason, (int)tap, (int)long_action);
        assert(0);
    }
}

static void test_smart_gesture_decision(void)
{
    /* No controlled source: no selection verdict and no policy priority.
     * Both gestures use the native left click. */
    Wc3DtDecision decision = wc3_dt_gesture_decision(
        0, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("uncontrolled", decision, WC3_DT_PRIORITY_NONE,
                   WC3_DT_REASON_NONE, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_NATIVE_LEFT);

    /* A controlled failed selection is the safe fallback: tap selects and
     * long tap orders, for a unit target. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("fallback", decision, WC3_DT_PRIORITY_FALLBACK,
                   WC3_DT_REASON_FALLBACK, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);

    /* HIGH is final and keeps the tap-order layout regardless of the
     * target verdict. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_HIGH, WC3_DT_TARGET_REFUSE,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("selection-high", decision, WC3_DT_PRIORITY_HIGH,
                   WC3_DT_REASON_SELECTION_HIGH, WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT);

    /* LOW with refusal or unknown target keeps the safe select/order pair. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_REFUSE,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("low-refuse", decision, WC3_DT_PRIORITY_LOW,
                   WC3_DT_REASON_LOW_ORDER, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("low-unknown", decision, WC3_DT_PRIORITY_LOW,
                   WC3_DT_REASON_LOW_ORDER, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);

    /* Capability evidence is a candidate only: same safe LOW pair. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_ACCEPT_CAPABILITY,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("low-candidate", decision, WC3_DT_PRIORITY_LOW,
                   WC3_DT_REASON_TARGET_CANDIDATE,
                   WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);

    /* Only execution truth lifts LOW. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_ACCEPT_EXECUTION,
        WC3_DT_FIELD_TARGET_UNIT);
    check_decision("low-execution", decision, WC3_DT_PRIORITY_HIGH,
                   WC3_DT_REASON_TARGET_ACTION,
                   WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT);

    /* Terrain and non-unit objects keep their own symmetric action pair. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_TERRAIN);
    check_decision("terrain", decision, WC3_DT_PRIORITY_LOW,
                   WC3_DT_REASON_LOW_ORDER, WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_ATTACK_MOVE);
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_OBJECT_INVALID);
    check_decision("object", decision, WC3_DT_PRIORITY_LOW,
                   WC3_DT_REASON_LOW_ORDER, WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_SMART_ORDER);

    /* A controlled miss is a native right click on tap and attack-move on
     * long tap; without a source both select. */
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_NONE);
    check_decision("miss", decision, WC3_DT_PRIORITY_LOW,
                   WC3_DT_REASON_LOW_ORDER, WC3_DT_ACTION_NATIVE_RIGHT,
                   WC3_DT_ACTION_ATTACK_MOVE);
    decision = wc3_dt_gesture_decision(
        0, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
        WC3_DT_FIELD_TARGET_NONE);
    check_decision("miss-uncontrolled", decision, WC3_DT_PRIORITY_NONE,
                   WC3_DT_REASON_NONE, WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_NATIVE_LEFT);
}

static Wc3DtSelectionIdentity make_selection_identity(uint32_t selection,
                                                     uint32_t primary,
                                                     uint32_t count,
                                                     uint32_t hash)
{
    Wc3DtSelectionIdentity id;
    memset(&id, 0, sizeof id);
    id.selection = selection;
    id.primary = primary;
    id.nonempty = 1;
    id.controlled = 1;
    id.count = count;
    id.hash = hash;
    return id;
}

/* Fake-native temporal harness for the Phase 6 deadline/release contract.
 * It models the executor surface instead of guest memory: the deadline
 * creates one cache, time advances, and release reports what the cache chose,
 * not what the live pointer would have chosen. */
typedef struct {
    Wc3DtSelectionIdentity live_selection;
    int target_alive;
    int execute_count;
    int release_count;
    uint32_t executed_unit;
    uint32_t executed_ghost;
    float executed_x;
    float executed_y;
    uint32_t released_handle;
    uint32_t released_ghost;
} DtFakeNative;

static DtFakeNative g_fake_native;

static Wc3DtGestureContext fake_deadline(uint32_t selection,
                                         uint32_t primary,
                                         Wc3DtCachedTargetKind kind,
                                         uint32_t unit,
                                         float hold_x, float hold_y)
{
    Wc3DtGestureContext context;
    memset(&context, 0, sizeof context);
    context.active = 1;
    context.pointer = 1;
    context.selection = make_selection_identity(selection, primary, 2u,
                                                0x5151u);
    context.plan.action = WC3_DT_ACTION_SMART_ORDER;
    context.plan.target.kind = kind;
    context.plan.target.unit = unit;
    context.plan.target.wx = 1u;
    context.plan.target.wy = 2u;
    context.plan.target.wz = 3u;
    context.plan.x = hold_x;
    context.plan.y = hold_y;
    return context;
}

static void fake_release_handle(Wc3DtGestureContext *context)
{
    if (!context->active) return;
    if (context->plan.target.unit) {
        g_fake_native.release_count++;
        g_fake_native.released_handle = context->plan.target.unit;
        context->plan.target.unit = 0;
    }
    if (context->plan.target.ghost) {
        g_fake_native.release_count++;
        g_fake_native.released_ghost = context->plan.target.ghost;
        context->plan.target.ghost = 0;
    }
    context->active = 0;
}

static int fake_release(Wc3DtGestureContext *context)
{
    if (!wc3_dt_gesture_context_valid(
            context, &g_fake_native.live_selection,
            g_fake_native.target_alive)) {
        fake_release_handle(context);
        return 0;
    }
    g_fake_native.execute_count++;
    g_fake_native.executed_unit = context->plan.target.unit;
    g_fake_native.executed_ghost = context->plan.target.ghost;
    g_fake_native.executed_x = context->plan.x;
    g_fake_native.executed_y = context->plan.y;
    fake_release_handle(context);
    return 1;
}

static void test_gesture_temporal_harness(void)
{
    memset(&g_fake_native, 0, sizeof g_fake_native);
    g_fake_native.live_selection =
        make_selection_identity(0x1000u, 0x2000u, 2u, 0x5151u);

    /* Target moved: release would find 0x4000 under the finger, but the
     * cached unit 0x3000 and the hold point remain the order. */
    g_fake_native.target_alive = 1;
    Wc3DtGestureContext context = fake_deadline(
        0x1000u, 0x2000u, WC3_DT_CACHED_UNIT, 0x3000u, 0.25f, 0.50f);
    assert(fake_release(&context) == 1);
    assert(g_fake_native.execute_count == 1);
    assert(g_fake_native.executed_unit == 0x3000u);
    assert(g_fake_native.executed_x == 0.25f);
    assert(g_fake_native.executed_y == 0.50f);
    assert(g_fake_native.release_count == 1);
    assert(context.active == 0);

    /* Double release is a no-op: no second execute and no second ref. */
    assert(fake_release(&context) == 0);
    assert(g_fake_native.execute_count == 1);
    assert(g_fake_native.release_count == 1);

    /* Target died between deadline and release: drop, no new resolve, one
     * ref release. */
    memset(&g_fake_native, 0, sizeof g_fake_native);
    g_fake_native.live_selection =
        make_selection_identity(0x1000u, 0x2000u, 2u, 0x5151u);
    g_fake_native.target_alive = 0;
    context = fake_deadline(0x1000u, 0x2000u, WC3_DT_CACHED_UNIT, 0x3000u,
                            0.1f, 0.1f);
    assert(fake_release(&context) == 0);
    assert(g_fake_native.execute_count == 0);
    assert(g_fake_native.release_count == 1);
    g_fake_native.release_count = 0;

    /* Selection changed by hash/count/primary: drop without applying the
     * order to the new selection. */
    g_fake_native.target_alive = 1;
    context = fake_deadline(0x1000u, 0x2000u, WC3_DT_CACHED_UNIT, 0x3000u,
                            0.1f, 0.1f);
    g_fake_native.live_selection.count = 3u;
    assert(fake_release(&context) == 0);
    assert(g_fake_native.execute_count == 0);
    assert(g_fake_native.release_count == 1);
    g_fake_native.release_count = 0;

    /* Drag after ORDER_READY cancels and releases exactly once. */
    g_fake_native.live_selection.count = 2u;
    context = fake_deadline(0x1000u, 0x2000u, WC3_DT_CACHED_UNIT, 0x3000u,
                            0.1f, 0.1f);
    fake_release_handle(&context);
    assert(g_fake_native.execute_count == 0);
    assert(g_fake_native.release_count == 1);
    g_fake_native.release_count = 0;

    /* Pause/system cancel takes the same release path. */
    context = fake_deadline(0x1000u, 0x2000u, WC3_DT_CACHED_UNIT, 0x3000u,
                            0.1f, 0.1f);
    fake_release_handle(&context);
    assert(g_fake_native.execute_count == 0);
    assert(g_fake_native.release_count == 1);
    g_fake_native.release_count = 0;

    /* Non-unit object: no raw pointer and no ghost, so release executes the
     * cached hold point even when the live target differs. */
    context = fake_deadline(0x1000u, 0x2000u,
                            WC3_DT_CACHED_NONUNIT_POINT, 0, 0.4f, 0.6f);
    assert(fake_release(&context) == 1);
    assert(g_fake_native.execute_count == 1);
    assert(g_fake_native.executed_unit == 0);
    assert(g_fake_native.executed_x == 0.4f);
    assert(g_fake_native.executed_y == 0.6f);
    assert(g_fake_native.release_count == 0);

    /* Cached ghost: the retained ghost handle is the executed target and is
     * released exactly once. */
    memset(&g_fake_native, 0, sizeof g_fake_native);
    g_fake_native.live_selection =
        make_selection_identity(0x1000u, 0x2000u, 2u, 0x5151u);
    g_fake_native.target_alive = 1;
    context = fake_deadline(0x1000u, 0x2000u, WC3_DT_CACHED_GHOST, 0,
                            0.3f, 0.7f);
    context.plan.target.ghost = 0x5000u;
    assert(fake_release(&context) == 1);
    assert(g_fake_native.execute_count == 1);
    assert(g_fake_native.executed_unit == 0);
    assert(g_fake_native.executed_ghost == 0x5000u);
    assert(g_fake_native.release_count == 1);
    assert(g_fake_native.released_ghost == 0x5000u);
    assert(context.active == 0);
}

static void test_gesture_context(void)
{
    Wc3DtSelectionIdentity live =
        make_selection_identity(0x1000u, 0x2000u, 3u, 0xA5A5u);
    Wc3DtSelectionIdentity cached = live;
    assert(wc3_dt_selection_equal(&cached, &live));

    /* Pointer, primary, count and hash are all part of the proof. */
    Wc3DtSelectionIdentity changed = live;
    changed.selection = 0x1004u;
    assert(!wc3_dt_selection_equal(&cached, &changed));
    changed = live;
    changed.primary = 0x2004u;
    assert(!wc3_dt_selection_equal(&cached, &changed));
    changed = live;
    changed.count = 4u;
    assert(!wc3_dt_selection_equal(&cached, &changed));
    changed = live;
    changed.hash = 0xA5A6u;
    assert(!wc3_dt_selection_equal(&cached, &changed));
    changed = live;
    changed.controlled = 0;
    assert(!wc3_dt_selection_equal(&cached, &changed));
    changed = live;
    changed.nonempty = 0;
    assert(!wc3_dt_selection_equal(&cached, &changed));

    /* Generation is used only when both sides publish one. */
    cached.generation = 7u;
    live.generation = 7u;
    assert(wc3_dt_selection_equal(&cached, &live));
    live.generation = 8u;
    assert(!wc3_dt_selection_equal(&cached, &live));
    live.generation = 0u;
    assert(wc3_dt_selection_equal(&cached, &live));

    Wc3DtGestureContext context;
    memset(&context, 0, sizeof context);
    context.active = 1;
    context.pointer = 2;
    context.selection = make_selection_identity(0x1000u, 0x2000u, 3u,
                                                0xA5A5u);
    context.plan.action = WC3_DT_ACTION_SMART_ORDER;
    context.plan.target.kind = WC3_DT_CACHED_UNIT;
    context.plan.target.unit = 0x3000u;
    context.plan.target.wx = 1u;
    context.plan.target.wy = 2u;
    context.plan.target.wz = 3u;
    context.plan.x = 0.25f;
    context.plan.y = 0.75f;
    assert(context.plan.action == WC3_DT_ACTION_SMART_ORDER);
    assert(context.plan.target.unit == 0x3000u);

    /* A moved unit stays valid: the cached handle is the order recipient,
     * not the release point. */
    Wc3DtSelectionIdentity live_again = context.selection;
    assert(wc3_dt_gesture_context_valid(&context, &live_again, 1));
    assert(!wc3_dt_gesture_context_valid(&context, &live_again, 0));
    changed = live_again;
    changed.hash ^= 1u;
    assert(!wc3_dt_gesture_context_valid(&context, &changed, 1));

    /* A cached ghost is a ref-owned handle too: it must be alive at release. */
    context.plan.target.kind = WC3_DT_CACHED_GHOST;
    context.plan.target.unit = 0;
    context.plan.target.ghost = 0x4000u;
    assert(wc3_dt_gesture_context_valid(&context, &live_again, 1));
    assert(!wc3_dt_gesture_context_valid(&context, &live_again, 0));

    /* A non-unit target stores only the point, so target liveness is not a
     * pointer dereference and the cached point remains executable. */
    context.plan.target.kind = WC3_DT_CACHED_NONUNIT_POINT;
    context.plan.target.unit = 0;
    context.plan.target.ghost = 0;
    assert(wc3_dt_gesture_context_valid(&context, &live_again, 0));

    /* Cancel/drop clears active.  A second release cannot execute twice. */
    context.active = 0;
    assert(!wc3_dt_gesture_context_valid(&context, &live_again, 1));
}

static void test_burrow_full_and_validated_empty(void)
{
    Wc3DtNativeTargetSnapshot snapshot = make_target_snapshot();
    snapshot.unit_status = WC3_DT_ADAPTER_OK;
    snapshot.unit_answer = 0xDDu;
    snapshot.descriptor_status = WC3_DT_ADAPTER_OK;
    snapshot.descriptor_answer = 0xDDu;

    /* Explicit native refusal shape: the named Cargo validator answers
     * 0xDD.  The selected worker must select on tap. */
    snapshot.cargo_status = WC3_DT_ADAPTER_OK;
    snapshot.cargo_answer = 0xDDu;
    Wc3DtTargetVerdict verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_REFUSE);
    Wc3DtDecision decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, verdict, WC3_DT_FIELD_TARGET_UNIT);
    check_decision("burrow-full-explicit-refusal", decision,
                   WC3_DT_PRIORITY_LOW, WC3_DT_REASON_LOW_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);

    /* Empty Burrow with validated execution: the Cargo validator answers
     * 0x52.  The load order must be the tap action. */
    snapshot.cargo_answer = 0x52u;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_ACCEPT_EXECUTION);
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, verdict, WC3_DT_FIELD_TARGET_UNIT);
    check_decision("burrow-empty", decision, WC3_DT_PRIORITY_HIGH,
                   WC3_DT_REASON_TARGET_ACTION,
                   WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT);

    /* 0xB8 remains a strong explicit Cargo accept for the legacy entry. */
    snapshot.cargo_answer = 0xB8u;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_ACCEPT_EXECUTION);
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, verdict, WC3_DT_FIELD_TARGET_UNIT);
    check_decision("burrow-cargo-handled", decision, WC3_DT_PRIORITY_HIGH,
                   WC3_DT_REASON_TARGET_ACTION,
                   WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT);

    /* Queried capacity accept: the real L_6F4968E0 fast path returns 0 in
     * raw and slot_ret and writes a nonzero slot to the out argument. */
    snapshot.cargo_status = WC3_DT_ADAPTER_OK;
    snapshot.cargo_answer = 0u;
    snapshot.cargo_facts_present = 1;
    snapshot.cargo_facts.queried = 1;
    snapshot.cargo_facts.raw = 0u;
    snapshot.cargo_facts.slot_ret = 0u;
    snapshot.cargo_facts.slot_out = 1u;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_ACCEPT_EXECUTION);
    assert(wc3_dt_cargo_capacity_state(&snapshot.cargo_facts) ==
           WC3_DT_CARGO_CAPACITY_ROOMY);
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, verdict, WC3_DT_FIELD_TARGET_UNIT);
    check_decision("burrow-cargo-raw-zero-slot1", decision,
                   WC3_DT_PRIORITY_HIGH, WC3_DT_REASON_TARGET_ACTION,
                   WC3_DT_ACTION_SMART_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT);

    /* Full Burrow: the checked capacity path returns 0x36/-1 and must
     * select, matching the real full-transport shape. */
    snapshot.cargo_facts.raw = 0x36u;
    snapshot.cargo_facts.slot_ret = 0x36u;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_REFUSE);
    assert(wc3_dt_cargo_capacity_state(&snapshot.cargo_facts) ==
           WC3_DT_CARGO_CAPACITY_FULL);
    decision = wc3_dt_gesture_decision(
        1, WC3_DT_SELECTION_LOW, verdict, WC3_DT_FIELD_TARGET_UNIT);
    check_decision("burrow-cargo-raw-36-full", decision,
                   WC3_DT_PRIORITY_LOW, WC3_DT_REASON_LOW_ORDER,
                   WC3_DT_ACTION_NATIVE_LEFT,
                   WC3_DT_ACTION_SMART_ORDER);

    /* 0xBC/-1 is the other full-transport refusal. */
    snapshot.cargo_facts.raw = 0xBCu;
    snapshot.cargo_facts.slot_ret = 0xBCu;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_REFUSE);
    assert(wc3_dt_cargo_capacity_state(&snapshot.cargo_facts) ==
           WC3_DT_CARGO_CAPACITY_FULL);

    /* The live empty Burrow takes the queried fast path L_6F496D0E and
     * returns 0/0.  With the fullness requirement retired, that ambiguous
     * result is accepted so the tap can order the load.  A checked 0/-1
     * row is not a real B80 shape and stays a refusal. */
    snapshot.cargo_facts.raw = 0u;
    snapshot.cargo_facts.slot_ret = 0u;
    snapshot.cargo_facts.slot_out = 0u;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_ACCEPT_EXECUTION);
    assert(wc3_dt_cargo_capacity_state(&snapshot.cargo_facts) ==
           WC3_DT_CARGO_CAPACITY_ROOMY);
    snapshot.cargo_facts.slot_out = 0xFFFFFFFFu;
    verdict = wc3_dt_target_verdict(0xDCu, &snapshot);
    assert(verdict == WC3_DT_TARGET_REFUSE);
    assert(wc3_dt_cargo_capacity_state(&snapshot.cargo_facts) ==
           WC3_DT_CARGO_CAPACITY_UNKNOWN);
}

static void test_selection_can_order(void)
{
    /* Only playable slots 0..11 can be an order source.  Slots 12..15 are
     * neutral: selectable, but not controllable by the local player.  The
     * native predicate alone accepted a selected neutral Goblin Ammo Dump
     * (ngad, owner 15), so the owner gate is required.
     *
     * This is the only owner rule.  It is applied to the selected source;
     * target ownership never reaches this helper or the tap/long-tap
     * decision. */
    for (uint32_t owner = 0u; owner < 12u; owner++)
        assert(wc3_dt_selection_can_order(owner, 1));
    for (uint32_t owner = 12u; owner < 16u; owner++)
        assert(!wc3_dt_selection_can_order(owner, 1));
    assert(!wc3_dt_selection_can_order(0u, 0));
    assert(!wc3_dt_selection_can_order(15u, 0));
}

static void test_configured_long_press_and_threshold(void)
{
    Wc3DirectTouch dt;
    events_clear();

    /* The deadline and the drag threshold are configuration, not constants:
     * 50 ms and 11 px here, 120 ms and 20 px in make_recognizer(). */
    wc3_direct_touch_init(&dt, 1000.0f, 1000.0f, 11.0f, 50, sink, NULL);
    wc3_direct_touch_set_haptic(&dt, haptic, NULL, 3);
    wc3_direct_touch_down(&dt, 80, 100.0f, 100.0f, 0);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 50);
    assert(wc3_direct_touch_tick(&dt, 49) == 0);
    assert(g_event_count == 0);
    assert(wc3_direct_touch_tick(&dt, 50) == 1);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);

    /* 10 px is inside the configured 11 px threshold: still a held click. */
    wc3_direct_touch_move(&dt, 80, 110.0f, 100.0f, 60);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);

    /* The radius is captured at DOWN: raising it under the finger must not
     * turn this contact's 12 px move into a no-op.  The new value applies to
     * the next contact, not to the one already in progress. */
    wc3_direct_touch_set_drag_threshold_px(&dt, 100.0f);

    /* 12 px from the hold point starts the selection rectangle. */
    wc3_direct_touch_move(&dt, 80, 112.0f, 100.0f, 70);
    assert(g_event_count == 4);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    expect_near("configured drag begin x", g_events[2].x, 0.10f);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    wc3_direct_touch_up(&dt, 80, 112.0f, 100.0f, 80);
    assert(g_event_count == 5);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);

    /* A 200 ms deadline must not arm at 120 ms. */
    events_clear();
    wc3_direct_touch_init(&dt, 1000.0f, 1000.0f, 11.0f, 200, sink, NULL);
    wc3_direct_touch_set_haptic(&dt, haptic, NULL, 3);
    wc3_direct_touch_down(&dt, 81, 300.0f, 300.0f, 1000);
    assert(wc3_direct_touch_next_deadline_ms(&dt) == 1200);
    assert(wc3_direct_touch_tick(&dt, 1120) == 0);
    assert(g_event_count == 0);
    assert(wc3_direct_touch_tick(&dt, 1200) == 1);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    wc3_direct_touch_up(&dt, 81, 300.0f, 300.0f, 1210);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
}

static void test_smart_order_candidate(void)
{
    /* A long tap becomes a smart order only when every gate holds: a
     * controlled selection, the field rectangle, no HUD overlap, no live
     * target/placement mode, not paused and no other native button owner.
     * The target itself is resolved on release, so no pick is part of the
     * gate. */
    assert(wc3_dt_smart_order_candidate(1, 1, 0, 0, 0, 0));
    assert(!wc3_dt_smart_order_candidate(0, 1, 0, 0, 0, 0));
    assert(!wc3_dt_smart_order_candidate(1, 0, 0, 0, 0, 0));
    assert(!wc3_dt_smart_order_candidate(1, 1, 1, 0, 0, 0));
    assert(!wc3_dt_smart_order_candidate(1, 1, 0, 1, 0, 0));
    assert(!wc3_dt_smart_order_candidate(1, 1, 0, 0, 1, 0));
    assert(!wc3_dt_smart_order_candidate(1, 1, 0, 0, 0, 1));
}

static void test_point_in_rect(void)
{
    /* Published HUD snapshots are half-open. */
    assert(wc3_dt_point_in_rect(0.5f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(wc3_dt_point_in_rect(0.1f, 0.1f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_point_in_rect(0.9f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_point_in_rect(0.5f, 0.9f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_point_in_rect(0.5f, 0.5f, 0.9f, 0.1f, 0.1f, 0.9f));
    assert(!wc3_dt_point_in_rect(0.5f, 0.5f, 0.1f, 0.9f, 0.9f, 0.1f));

    /* Button frames are half-open too: left/top belong to the cell, while
     * right/bottom belong to the next one. */
    assert(wc3_dt_button_rect_hit(0.1f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(wc3_dt_button_rect_hit(0.5f, 0.1f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_button_rect_hit(0.9f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_button_rect_hit(0.5f, 0.9f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_button_rect_hit(0.5f, 0.5f, 0.9f, 0.1f, 0.1f, 0.9f));
    assert(!wc3_dt_button_rect_hit(0.5f, 0.5f, 0.1f, 0.9f, 0.9f, 0.1f));
    assert(!wc3_dt_button_rect_hit(-0.1f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_button_rect_hit(0.5f, -0.1f, 0.1f, 0.1f, 0.9f, 0.9f));

    /* The field rectangle is inclusive: all four boundary points belong to
     * it, while a point outside any edge does not. */
    assert(wc3_dt_rect_contains_inclusive(0.1f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(wc3_dt_rect_contains_inclusive(0.5f, 0.1f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(wc3_dt_rect_contains_inclusive(0.9f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(wc3_dt_rect_contains_inclusive(0.5f, 0.9f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_rect_contains_inclusive(0.09f, 0.5f, 0.1f, 0.1f, 0.9f, 0.9f));
    assert(!wc3_dt_rect_contains_inclusive(0.5f, 0.91f, 0.1f, 0.1f, 0.9f, 0.9f));
}

static void test_rect_union(void)
{
    Wc3DtRect dst = {0.0f, 0.0f, 0.0f, 0.0f};
    const Wc3DtRect first = {0.1f, 0.2f, 0.3f, 0.4f};
    wc3_dt_rect_union(&dst, &first);
    assert(dst.left == 0.1f && dst.top == 0.2f);
    assert(dst.right == 0.3f && dst.bottom == 0.4f);

    const Wc3DtRect second = {0.0f, 0.25f, 0.5f, 0.3f};
    wc3_dt_rect_union(&dst, &second);
    assert(dst.left == 0.0f && dst.top == 0.2f);
    assert(dst.right == 0.5f && dst.bottom == 0.4f);

    /* Touching edges extend the union; no gap is introduced. */
    const Wc3DtRect touching = {0.5f, 0.4f, 0.6f, 0.5f};
    wc3_dt_rect_union(&dst, &touching);
    assert(dst.left == 0.0f && dst.top == 0.2f);
    assert(dst.right == 0.6f && dst.bottom == 0.5f);

    /* An empty or inverted source is ignored. */
    const Wc3DtRect empty = {0.7f, 0.7f, 0.7f, 0.8f};
    wc3_dt_rect_union(&dst, &empty);
    assert(dst.right == 0.6f && dst.bottom == 0.5f);

    const Wc3DtRect inverted = {0.8f, 0.8f, 0.7f, 0.9f};
    wc3_dt_rect_union(&dst, &inverted);
    assert(dst.right == 0.6f && dst.bottom == 0.5f);

    /* Null is a no-op. */
    wc3_dt_rect_union(NULL, &first);
    wc3_dt_rect_union(&dst, NULL);
    assert(dst.right == 0.6f && dst.bottom == 0.5f);

    /* An empty destination adopts the first valid source. */
    Wc3DtRect empty_dst = {0.0f, 0.0f, 0.0f, 0.0f};
    wc3_dt_rect_union(&empty_dst, &first);
    assert(empty_dst.left == 0.1f && empty_dst.top == 0.2f);
    assert(empty_dst.right == 0.3f && empty_dst.bottom == 0.4f);
}

static void test_native_left_busy(void)
{
    /* FULL: any owner blocks; a queued release with no hardware press does
     * not. */
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL, 1, 0, 0, 0));
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL, 0, 1, 0, 0));
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL, 0, 0, 0, 1));
    assert(!wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL, 0, 0, 1, 1));
    assert(!wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL, 0, 0, 0, 0));

    /* DOWN_OR_UP ignores the hardware state and the queued-release flag. */
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_OR_UP, 0, 1, 1, 0));
    assert(!wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_OR_UP, 0, 0, 0, 1));

    /* DOWN_ONLY ignores up_pending and the hardware state. */
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_ONLY, 1, 0, 0, 0));
    assert(!wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_ONLY, 0, 1, 0, 0));

    /* HARDWARE: down or a hardware press, but no up_pending. */
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_HARDWARE, 1, 0, 0, 0));
    assert(wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_HARDWARE, 0, 0, 0, 1));
    assert(!wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_HARDWARE, 0, 1, 0, 0));
    assert(!wc3_dt_native_left_busy(WC3_DT_NATIVE_BUSY_HARDWARE, 0, 0, 1, 1));
}

static void test_route(void)
{
    /* Normal gameplay: CSelectMode is stacked and owns the top input. */
    assert(wc3_dt_route(1, 1, 0, 1) == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    /* Targeting on top: native pointer phases place the target or building;
     * direct touch must not drop the tap and must not use the overlay. */
    assert(wc3_dt_route(1, 1, 1, 1) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    /* Select mode is stacked, but another mode owns the top input. */
    assert(wc3_dt_route(1, 1, 0, 0) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    /* Menu/loading/modal: the native UI is still the right recipient. */
    assert(wc3_dt_route(1, 0, 0, 0) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    assert(wc3_dt_route(1, 0, 0, 1) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    /* UI singleton not readable yet: direct touch cannot claim the pointer. */
    assert(wc3_dt_route(0, 0, 0, 0) == WC3_DIRECT_TOUCH_ROUTE_LEGACY);
}

static void test_physical_route(void)
{
    /* A live battlefield is FIELD regardless of the active input mode.
     * Target/placement and transient panel modes are resolved on release,
     * not by handing the DOWN to raw native phases. */
    assert(wc3_dt_physical_route(1, 1, 1) == WC3_DIRECT_TOUCH_ROUTE_FIELD);
    assert(wc3_dt_physical_route(1, 1, 0) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    assert(wc3_dt_physical_route(1, 0, 1) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    assert(wc3_dt_physical_route(1, 0, 0) == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    assert(wc3_dt_physical_route(0, 1, 1) == WC3_DIRECT_TOUCH_ROUTE_LEGACY);
}

static void test_menu_event_policy(void)
{
    /* Pause menu = main menu: key signals and raw native pointer phases are
     * the whole gesture set. */
    assert(wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_KEY_SIGNAL,
                                     WC3_DIRECT_TOUCH_ROUTE_NATIVE));
    assert(wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_KEY_SIGNAL,
                                     WC3_DIRECT_TOUCH_ROUTE_MENU));
    assert(wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_DOWN,
                                     WC3_DIRECT_TOUCH_ROUTE_NATIVE));
    assert(wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_MOVE,
                                     WC3_DIRECT_TOUCH_ROUTE_NATIVE));
    assert(wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_UP,
                                     WC3_DIRECT_TOUCH_ROUTE_NATIVE));
    /* Cancel is the one minimap-routed phase that must reach the native
     * button: it releases a press that was live when the menu opened. */
    assert(wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_CANCEL,
                                     WC3_DIRECT_TOUCH_ROUTE_MINIMAP));

    /* A raw minimap drag is a game gesture, not a menu click. */
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_DOWN,
                                      WC3_DIRECT_TOUCH_ROUTE_MINIMAP));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_MOVE,
                                      WC3_DIRECT_TOUCH_ROUTE_MINIMAP));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_POINTER_UP,
                                      WC3_DIRECT_TOUCH_ROUTE_MINIMAP));

    /* Control-group chords and every semantic world/portrait gesture are
     * game input and are dropped while the menu is open. */
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_GROUP_SIGNAL, 0));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_TAP,
                                      WC3_DIRECT_TOUCH_ROUTE_FIELD));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_LONG_PRESS,
                                      WC3_DIRECT_TOUCH_ROUTE_FIELD));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_FIELD_HOVER,
                                      WC3_DIRECT_TOUCH_ROUTE_FIELD));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN,
                                      WC3_DIRECT_TOUCH_ROUTE_FIELD));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_FIELD_SELECT_END,
                                      WC3_DIRECT_TOUCH_ROUTE_FIELD));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_FOLLOW_START,
                                      WC3_DIRECT_TOUCH_ROUTE_PORTRAIT));
    assert(!wc3_dt_menu_event_allowed(WC3_DIRECT_TOUCH_HOLD_RELEASE,
                                      WC3_DIRECT_TOUCH_ROUTE_PORTRAIT));

    /* Pause menu pointer phases never enter the field tap deferral.  The
     * battlefield rectangle is still live underneath, but the pause menu
     * uses the same direct native gateway as the main menu; holding the
     * DOWN for the field resolver would drop the release. */
    assert(!wc3_dt_native_deferral_allowed(1));
    assert(wc3_dt_native_deferral_allowed(0));

    /* The live UI/world under CEscMenu is not a context switch.  Treating it
     * as one cancels the native DOWN on every pause event and leaves only
     * the hover move. */
    assert(!wc3_dt_context_switch_relevant(1));
    assert(wc3_dt_context_switch_relevant(0));
}

static void test_field_release_resolution(void)
{
    /* FIELD is the only semantic outcome. */
    assert(wc3_dt_field_release(1, 0, 1) == WC3_DT_FIELD_RELEASE_SEMANTIC);
    assert(wc3_dt_field_release(1, 1, 1) == WC3_DT_FIELD_RELEASE_SEMANTIC);
    assert(wc3_dt_field_release(1, 0, 0) == WC3_DT_FIELD_RELEASE_SEMANTIC);
    /* Map-load opens the separate replay path. */
    assert(wc3_dt_field_release(0, 1, 1) == WC3_DT_FIELD_RELEASE_DEFER);
    /* Target/transient/menu has a native recipient; never a silent NONE. */
    assert(wc3_dt_field_release(0, 0, 1) == WC3_DT_FIELD_RELEASE_NATIVE);
    /* No UI is an explicit drop. */
    assert(wc3_dt_field_release(0, 0, 0) == WC3_DT_FIELD_RELEASE_DROP);
    assert(wc3_dt_field_release(0, 1, 0) == WC3_DT_FIELD_RELEASE_DEFER);
}

static void test_field_defer_hud(void)
{
    /* The field rectangle alone owns a raw press. */
    assert(wc3_dt_field_defer_allowed(1, 0));
    assert(!wc3_dt_field_defer_allowed(0, 0));
    /* A published HUD rectangle owns the point even when it lies inside the
     * field.  The idle-worker icon is the concrete case: without this rule
     * the peon press is held and replayed as a semantic world tap.  The hero
     * handler covers the hero's in-field target-mode presses; the peon has no
     * such handler. */
    assert(!wc3_dt_field_defer_allowed(1, 1));
    assert(!wc3_dt_field_defer_allowed(0, 1));
}

static void test_field_drag_keep(void)
{
    /* An idle field can start a drag only while the route is FIELD. */
    assert(wc3_dt_field_drag_keep(WC3_DIRECT_TOUCH_ROUTE_FIELD, 0));
    assert(!wc3_dt_field_drag_keep(WC3_DIRECT_TOUCH_ROUTE_NATIVE, 0));
    assert(!wc3_dt_field_drag_keep(WC3_DIRECT_TOUCH_ROUTE_LEGACY, 0));

    /* The native press can change the active mode after BEGIN.  The owned
     * drag must survive that transient route change until its END. */
    assert(wc3_dt_field_drag_keep(WC3_DIRECT_TOUCH_ROUTE_NATIVE, 1));
    assert(wc3_dt_field_drag_keep(WC3_DIRECT_TOUCH_ROUTE_LEGACY, 1));
}

static void test_pointer_phases(void)
{
    Wc3DirectTouch dt;
    wc3_direct_touch_init(&dt, 100.0f, 200.0f, 8.0f, 120,
                          sink, NULL);
    events_clear();
    wc3_direct_touch_emit_pointer(&dt, WC3_DIRECT_TOUCH_POINTER_DOWN,
                                  7, 50.0f, 100.0f, 10);
    wc3_direct_touch_emit_pointer(&dt, WC3_DIRECT_TOUCH_POINTER_MOVE,
                                  7, 60.0f, 120.0f, 11);
    wc3_direct_touch_emit_pointer(&dt, WC3_DIRECT_TOUCH_POINTER_UP,
                                  7, 60.0f, 120.0f, 12);
    /* Semantic kinds are not accepted by the raw-pointer entry point. */
    wc3_direct_touch_emit_pointer(&dt, WC3_DIRECT_TOUCH_TAP,
                                  7, 60.0f, 120.0f, 13);

    assert(g_event_count == 3);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_POINTER_DOWN);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_POINTER_MOVE);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_POINTER_UP);
    assert(g_events[0].route == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    assert(g_events[1].route == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    assert(g_events[2].route == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
    expect_near("pointer move x", g_events[1].x, 0.6f);
    expect_near("pointer move y", g_events[1].y, 0.6f);

    /* A minimap-owned raw phase carries MINIMAP so the service can drop a
     * stale minimap drag when a menu opens.  Any other requested route is
     * clamped to NATIVE: a raw phase can never claim to be semantic. */
    wc3_direct_touch_emit_pointer_route(&dt, WC3_DIRECT_TOUCH_POINTER_CANCEL,
                                        8, 70.0f, 130.0f, 14,
                                        WC3_DIRECT_TOUCH_ROUTE_MINIMAP);
    wc3_direct_touch_emit_pointer_route(&dt, WC3_DIRECT_TOUCH_POINTER_DOWN,
                                        9, 80.0f, 140.0f, 15,
                                        WC3_DIRECT_TOUCH_ROUTE_MENU);
    assert(g_event_count == 5);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_POINTER_CANCEL);
    assert(g_events[3].route == WC3_DIRECT_TOUCH_ROUTE_MINIMAP);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_POINTER_DOWN);
    assert(g_events[4].route == WC3_DIRECT_TOUCH_ROUTE_NATIVE);
}

static void test_portrait_gesture(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* The portrait follow starts on DOWN, not after a long-press deadline,
     * and the matching UP ends it. */
    wc3_direct_touch_down_route(&dt, 20, 100.0f, 850.0f, 1000,
                                WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FOLLOW_START);
    assert(g_events[0].route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);
    expect_near("portrait follow x", g_events[0].x, 0.1f);
    expect_near("portrait follow y", g_events[0].y, 0.85f);
    wc3_direct_touch_up(&dt, 20, 100.0f, 850.0f, 1050);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_HOLD_RELEASE);
    assert(g_events[1].route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);

    /* Moving anywhere, including outside the portrait, does not cancel the
     * follow and does not create a long-press event.  Only the owning
     * finger's UP ends it. */
    events_clear();
    wc3_direct_touch_down_route(&dt, 21, 100.0f, 850.0f, 2000,
                                WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FOLLOW_START);
    wc3_direct_touch_move(&dt, 21, 800.0f, 100.0f, 2100);
    assert(g_event_count == 1);
    assert(wc3_direct_touch_tick(&dt, 2450) == 0);
    assert(g_event_count == 1);
    wc3_direct_touch_up(&dt, 21, 800.0f, 100.0f, 2500);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_HOLD_RELEASE);
    assert(g_events[1].route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);

    /* A cancelled gesture must not leave the follow latched. */
    events_clear();
    wc3_direct_touch_down_route(&dt, 23, 100.0f, 850.0f, 4000,
                                WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FOLLOW_START);
    wc3_direct_touch_reset(&dt);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_HOLD_RELEASE);

    /* A second pointer does not cancel the follow owned by the first one;
     * the release still arrives for the portrait pointer. */
    events_clear();
    wc3_direct_touch_down_route(&dt, 24, 100.0f, 850.0f, 5000,
                                WC3_DIRECT_TOUCH_ROUTE_PORTRAIT);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FOLLOW_START);
    wc3_direct_touch_down(&dt, 25, 200.0f, 200.0f, 5010);
    assert(g_event_count == 1);
    wc3_direct_touch_up(&dt, 24, 100.0f, 850.0f, 5100);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_HOLD_RELEASE);
    /* The second finger is an action cursor, even while a portrait follow is
     * held: a quick tap is a real TAP, not a swallowed multi-touch contact. */
    wc3_direct_touch_up(&dt, 25, 200.0f, 200.0f, 5110);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_TAP);
    assert(g_events[2].owner_role == WC3_DT_OWNER_ACTION);
}

static void test_beacon_release_resolution(void)
{
    /* Release on the button arms the next minimap tap, even after jitter.
     * A release over the minimap places there; over the portrait places on
     * the displayed unit; over the field places at the world point.  Any
     * other drag cancels.  Portrait wins over field because it overlaps it. */
    assert(wc3_dt_beacon_release(1, 0, 0, 0, 0) == WC3_DT_BEACON_ARM);
    assert(wc3_dt_beacon_release(1, 0, 0, 0, 1) == WC3_DT_BEACON_ARM);
    assert(wc3_dt_beacon_release(0, 1, 0, 0, 0) == WC3_DT_BEACON_MINIMAP);
    assert(wc3_dt_beacon_release(0, 1, 1, 1, 1) == WC3_DT_BEACON_MINIMAP);
    assert(wc3_dt_beacon_release(0, 0, 1, 0, 0) == WC3_DT_BEACON_PORTRAIT);
    assert(wc3_dt_beacon_release(0, 0, 1, 1, 1) == WC3_DT_BEACON_PORTRAIT);
    assert(wc3_dt_beacon_release(0, 0, 0, 1, 1) == WC3_DT_BEACON_FIELD);
    assert(wc3_dt_beacon_release(0, 0, 0, 0, 1) == WC3_DT_BEACON_NONE);
    assert(wc3_dt_beacon_release(0, 0, 0, 0, 0) == WC3_DT_BEACON_ARM);
    /* A HUD button must win over the field if the rectangles overlap. */
    assert(wc3_dt_beacon_release(1, 1, 1, 1, 1) == WC3_DT_BEACON_ARM);

    /* Hold on the button, drag onto the minimap/portrait/world, release.
     * Movement comes from the endpoints, so a deferred/coalesced MOVE cannot
     * turn the drag into a button tap or cancel it. */
    assert(wc3_dt_beacon_release_from_points(0, 1, 0, 0,
                                             0.160f, 0.900f,
                                             0.080f, 0.830f,
                                             1000u, 1000u, 10.0f) ==
           WC3_DT_BEACON_MINIMAP);
    assert(wc3_dt_beacon_release_from_points(0, 0, 1, 0,
                                             0.160f, 0.900f,
                                             0.250f, 0.900f,
                                             1000u, 1000u, 10.0f) ==
           WC3_DT_BEACON_PORTRAIT);
    assert(wc3_dt_beacon_release_from_points(0, 0, 0, 1,
                                             0.160f, 0.900f,
                                             0.500f, 0.400f,
                                             1000u, 1000u, 10.0f) ==
           WC3_DT_BEACON_FIELD);
    assert(wc3_dt_beacon_release_from_points(1, 0, 0, 0,
                                             0.160f, 0.900f,
                                             0.165f, 0.902f,
                                             1000u, 1000u, 10.0f) ==
           WC3_DT_BEACON_ARM);
}

/* A surface-normalised radius is anisotropic: 0.02 on a 2400x1080 surface is
 * 48 px across but 21.6 px down.  The pixel-radius form must trigger at the
 * same distance on both axes, otherwise a vertical drag becomes shorter than
 * a horizontal one. */
static void test_pixel_slop_is_isotropic(void)
{
    const uint32_t w = 2400u;
    const uint32_t h = 1080u;
    const float slop = 20.0f;
    const float below = 15.0f;
    const float above = 25.0f;
    /* Normalised points that map to the same pixel distance on each axis. */
    assert(!wc3_dt_past_slop_px(0.5f, 0.5f, 0.5f + below / 2400.0f, 0.5f,
                                w, h, slop));
    assert(!wc3_dt_past_slop_px(0.5f, 0.5f, 0.5f, 0.5f + below / 1080.0f,
                                w, h, slop));
    assert(wc3_dt_past_slop_px(0.5f, 0.5f, 0.5f + above / 2400.0f, 0.5f,
                               w, h, slop));
    assert(wc3_dt_past_slop_px(0.5f, 0.5f, 0.5f, 0.5f + above / 1080.0f,
                               w, h, slop));
}

static void test_command_release_resolution(void)
{
    /* A press posts nothing on DOWN: the timer and the movement decide
     * between autocast, aim and tap.  A swipe that began before the deadline
     * always wins over the timer, even when the release lands after it; the
     * deadline only claims a finger that was still.  A button without a right
     * entry falls back to the tap when the finger did not swipe. */
    assert(wc3_dt_command_hold(0, 0, 120, 1) == WC3_DT_COMMAND_HOLD_TAP);
    assert(wc3_dt_command_hold(0, 100, 120, 1) == WC3_DT_COMMAND_HOLD_TAP);
    assert(wc3_dt_command_hold(1, 100, 120, 1) == WC3_DT_COMMAND_HOLD_DRAG);
    assert(wc3_dt_command_hold(0, 120, 120, 1) == WC3_DT_COMMAND_HOLD_AUTOCAST);
    assert(wc3_dt_command_hold(1, 120, 120, 1) == WC3_DT_COMMAND_HOLD_DRAG);
    assert(wc3_dt_command_hold(0, 500, 120, 1) == WC3_DT_COMMAND_HOLD_AUTOCAST);
    assert(wc3_dt_command_hold(0, 500, 120, 0) == WC3_DT_COMMAND_HOLD_TAP);
    assert(wc3_dt_command_hold(1, 500, 120, 0) == WC3_DT_COMMAND_HOLD_DRAG);
    assert(wc3_dt_command_hold(1, 119, 120, 0) == WC3_DT_COMMAND_HOLD_DRAG);

    /* The swipe is timed by the first movement sample, not by the release:
     * only a sample strictly before down + timeout makes the contact a
     * drag.  No movement, a sample at the deadline, and a sample after it are
     * not swipes. */
    assert(wc3_dt_command_drag_beat_deadline(0, 1000, 0, 120) == 0);
    assert(wc3_dt_command_drag_beat_deadline(1, 1000, 1119, 120) == 1);
    assert(wc3_dt_command_drag_beat_deadline(1, 1000, 1120, 120) == 0);
    assert(wc3_dt_command_drag_beat_deadline(1, 1000, 1200, 120) == 0);
    assert(wc3_dt_command_drag_beat_deadline(1, 0, 50, 120) == 0);

    /* The drag commit posted the selecting click.  Only a drag from a
     * targeted command that ends over the field confirms the target; a tap,
     * a non-targeted command, or a release outside the field is a no-op. */
    assert(wc3_dt_command_release(0, 1, 1) == WC3_DT_COMMAND_NONE);
    assert(wc3_dt_command_release(1, 0, 1) == WC3_DT_COMMAND_NONE);
    assert(wc3_dt_command_release(1, 1, 0) == WC3_DT_COMMAND_NONE);
    assert(wc3_dt_command_release(1, 1, 1) == WC3_DT_COMMAND_TARGET);

    /* A drag that ends on a selected-unit grid button targets that unit when
     * a target mode is live; a tap or an instant command does not. */
    assert(wc3_dt_command_grid_target(1, 1, 1));
    assert(!wc3_dt_command_grid_target(0, 1, 1));
    assert(!wc3_dt_command_grid_target(1, 0, 1));
    assert(!wc3_dt_command_grid_target(1, 1, 0));

    /* A tap on a cell of the already-active subgroup selects that unit; a
     * target press, a drag that crossed cells, a release on a different cell,
     * and a press that activated another subgroup do not. */
    assert(wc3_dt_grid_release_select(0, 0, 1, 0));
    assert(!wc3_dt_grid_release_select(1, 0, 1, 0));
    assert(!wc3_dt_grid_release_select(0, 1, 1, 0));
    assert(!wc3_dt_grid_release_select(0, 0, 0, 0));
    assert(!wc3_dt_grid_release_select(0, 0, 1, 1));

    /* Portrait is the same kind of HUD target: the displayed/selected unit
     * is resolved by the HLE, so the pure rule only gates live target mode,
     * portrait hit and movement. */
    assert(wc3_dt_command_portrait_target(1, 1, 1));
    assert(!wc3_dt_command_portrait_target(0, 1, 1));
    assert(!wc3_dt_command_portrait_target(1, 0, 1));
    assert(!wc3_dt_command_portrait_target(1, 1, 0));
}

static void test_inventory_release_resolution(void)
{
    /* A stale source never clicks, with or without a taken item. */
    assert(wc3_dt_inventory_release(0, -1, 0, 1, 1, 0) ==
           WC3_DT_INV_CANCEL);
    assert(wc3_dt_inventory_release(1, -1, -1, 0, 0, 0) ==
           WC3_DT_INV_CANCEL);

    /* Without a pickup the gesture never left the slot: it is a tap and uses
     * the item even when the release point is over another slot or the
     * world. */
    assert(wc3_dt_inventory_release(0, 2, 2, 1, 1, 0) ==
           WC3_DT_INV_USE);
    assert(wc3_dt_inventory_release(0, 2, 3, 1, 1, 0) ==
           WC3_DT_INV_USE);
    assert(wc3_dt_inventory_release(0, 2, -1, 0, 1, 0) ==
           WC3_DT_INV_USE);

    /* Returning to the source slot puts the taken item back, even when the
     * release point would also match a drop. */
    assert(wc3_dt_inventory_release(1, 2, 2, 1, 1, 0) ==
           WC3_DT_INV_RETURN);

    /* Another slot is a move; its rect gates the confirming click. */
    assert(wc3_dt_inventory_release(1, 2, 3, 1, 1, 1) ==
           WC3_DT_INV_MOVE_SLOT);

    /* A destination slot without a readable button rect puts the item back,
     * never a world drop at the same point. */
    assert(wc3_dt_inventory_release(1, 2, 3, 0, 1, 0) ==
           WC3_DT_INV_RETURN);

    /* A taken item is dropped only on the battlefield outside every HUD
     * panel; any other release puts it back. */
    assert(wc3_dt_inventory_release(1, 2, -1, 0, 1, 0) ==
           WC3_DT_INV_DROP_FIELD);
    assert(wc3_dt_inventory_release(1, 2, -1, 0, 1, 1) ==
           WC3_DT_INV_RETURN);
    assert(wc3_dt_inventory_release(1, 2, -1, 0, 0, 0) ==
           WC3_DT_INV_RETURN);
}

static void test_command_target_mode(void)
{
    /* The command card's click handler selects a mode by the command data
     * type.  The selected-unit grid target (+0x210) and the four command
     * target modes all count; the select mode and a null mode do not. */
    assert(!wc3_dt_command_target_mode(0, 0x210, 0x228, 0x238, 0x23c,
                                       0x240));
    assert(!wc3_dt_command_target_mode(0x214, 0x210, 0x228, 0x238, 0x23c,
                                       0x240));
    assert(!wc3_dt_command_target_mode(0x300, 0, 0, 0, 0, 0));
    assert(wc3_dt_command_target_mode(0x210, 0x210, 0x228, 0x238, 0x23c,
                                      0x240));
    assert(wc3_dt_command_target_mode(0x228, 0x210, 0x228, 0x238, 0x23c,
                                      0x240));
    assert(wc3_dt_command_target_mode(0x238, 0x210, 0x228, 0x238, 0x23c,
                                      0x240));
    assert(wc3_dt_command_target_mode(0x23c, 0x210, 0x228, 0x238, 0x23c,
                                      0x240));
    assert(wc3_dt_command_target_mode(0x240, 0x210, 0x228, 0x238, 0x23c,
                                      0x240));
}

static void test_command_target_live(void)
{
    /* The command data word at +0x8 is not a reliable type (T2 saw pairs and
     * ASCII-like values on commands that did enter target mode), so the
     * release uses the live input mode.  A targeted command is live only after
     * the game leaves CSelectMode; the target object need not match any of the
     * four fixed CGameUI fields.  The 02:05 trace saw active=42B10088 while
     * select=42AD0088. */
    assert(!wc3_dt_command_target_live(0x214, 0x214));
    assert(!wc3_dt_command_target_live(0, 0x214));
    assert(!wc3_dt_command_target_live(0x300, 0));
    assert(wc3_dt_command_target_live(0x300, 0x214));
    assert(wc3_dt_command_target_live(0x42B10088, 0x42AD0088));
    assert(wc3_dt_command_target_live(0x43420088, 0x42AD0088));
    /* The helper only knows the live mode; the caller uses it only while a
     * command gesture or its queued confirmation owns the pointer. */
    assert(wc3_dt_command_target_live(0x43400088, 0x42AD0088));
}

static void test_target_mode_live(void)
{
    const uint32_t select_mode = 0x42AD0088u;
    const uint32_t target_mode = 0x43420088u;
    const uint32_t camera_mode = 0x42B10088u;
    const uint32_t other_mode = 0x42B20088u;

    /* Target/placement mode owns the next world click even when it closes the
     * click gate.  The live mode, not the gate, is the authority. */
    assert(wc3_dt_target_mode_live(target_mode, select_mode, target_mode,
                                   camera_mode));
    /* The command card can allocate a target object outside the fixed
     * CGameUI fields; any live non-select mode is still a target. */
    assert(wc3_dt_target_mode_live(other_mode, select_mode, target_mode,
                                   camera_mode));
    assert(!wc3_dt_target_mode_live(select_mode, select_mode, target_mode,
                                    camera_mode));
    /* Camera is also non-select but never confirms a target. */
    assert(!wc3_dt_target_mode_live(camera_mode, select_mode, target_mode,
                                    camera_mode));
    assert(!wc3_dt_target_mode_live(0, select_mode, target_mode, camera_mode));
}

static void test_camera_mode_active(void)
{
    /* Direct-touch camera is mode-neutral: it never calls SetInputMode, so
     * select/target mode stays live and a second finger can act immediately.
     * CGameUI+0x21C is still the dedicated camera mode and is never a command
     * target if a native or legacy source sets it. */
    const uint32_t select_mode = 0x42AD0088u;
    const uint32_t target_mode = 0x43420088u;
    const uint32_t camera_mode = 0x42B10088u;

    assert(wc3_dt_camera_mode_active(camera_mode, camera_mode));
    assert(!wc3_dt_camera_mode_active(target_mode, camera_mode));
    assert(!wc3_dt_camera_mode_active(select_mode, camera_mode));
    assert(!wc3_dt_camera_mode_active(camera_mode, 0u));

    /* The generic live-mode check cannot distinguish camera from target; the
     * camera guard above is what keeps a camera mode out of a command
     * confirmation. */
    assert(wc3_dt_command_target_live(camera_mode, select_mode));
    assert(!wc3_dt_command_target_live(select_mode, select_mode));
}

static void test_field_click_defer(void)
{
    /* inside, ui, world, select present, select active, gate, ready field */
    /* A field press is held only while the game has a world and the select
     * mode is active, but the exact service route is not FIELD yet (map
     * load/fade-in) or the click gate is still closed.  A menu, a field drag
     * and a command target mode are all select-inactive and stay native. */
    assert(!wc3_dt_field_click_defer(0, 1, 1, 1, 1, 1, 1));
    assert(!wc3_dt_field_click_defer(1, 0, 1, 1, 1, 1, 1));
    assert(!wc3_dt_field_click_defer(1, 1, 0, 1, 1, 1, 1));
    assert(!wc3_dt_field_click_defer(1, 1, 1, 0, 0, 1, 1));
    assert(!wc3_dt_field_click_defer(1, 1, 1, 1, 0, 1, 1));
    /* Target mode: select is not active, so the target confirmation must not
     * be deferred even though the exact route is NATIVE. */
    assert(!wc3_dt_field_click_defer(1, 1, 1, 1, 0, 1, 0));
    /* Ready select mode: the native field path runs normally. */
    assert(!wc3_dt_field_click_defer(1, 1, 1, 1, 1, 1, 1));
    /* First tap after a map load: the snapshot sees select, the exact guest
     * route is still not FIELD.  Hold and replay it. */
    assert(wc3_dt_field_click_defer(1, 1, 1, 1, 1, 1, 0));
    /* The gate is still closed during the load. */
    assert(wc3_dt_field_click_defer(1, 1, 1, 1, 1, 0, 0));
    assert(wc3_dt_field_click_defer(1, 1, 1, 1, 1, 0, 1));
}

static void test_native_release_replay(void)
{
    /* A live target/placement mode outside LEGACY keeps the immediate replay:
     * the modal loop may never poll GetCursorPos. */
    assert(wc3_dt_native_release_replay(WC3_DIRECT_TOUCH_ROUTE_NATIVE, 1));
    /* A menu, loading screen or HUD release has no live target.  It must use
     * the universal idle gateway, not the replay that hit-tests the stale hot
     * control. */
    assert(!wc3_dt_native_release_replay(WC3_DIRECT_TOUCH_ROUTE_NATIVE, 0));
    /* A LEGACY route has no semantic context; a stale target word must not
     * turn a menu click into a placement confirmation. */
    assert(!wc3_dt_native_release_replay(WC3_DIRECT_TOUCH_ROUTE_LEGACY, 1));
    assert(!wc3_dt_native_release_replay(WC3_DIRECT_TOUCH_ROUTE_LEGACY, 0));
    /* FIELD releases are semantic and never reach the native branch. */
    assert(wc3_dt_native_release_replay(WC3_DIRECT_TOUCH_ROUTE_FIELD, 1));
    assert(!wc3_dt_native_release_replay(WC3_DIRECT_TOUCH_ROUTE_FIELD, 0));
}

static void test_event_cancels_field_click(void)
{
    /* A new semantic gesture supersedes a held map-load tap.  A camera begin
     * joins only after the camera accepted it; a rejected begin starts no pan
     * and must leave the held tap for replay. */
    assert(wc3_dt_event_cancels_field_click(WC3_DIRECT_TOUCH_POINTER_DOWN, 0));
    assert(wc3_dt_event_cancels_field_click(WC3_DIRECT_TOUCH_TAP, 0));
    assert(wc3_dt_event_cancels_field_click(WC3_DIRECT_TOUCH_FIELD_HOVER, 0));
    assert(!wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN, 0));
    assert(wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN, 1));
    assert(!wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE, 1));
    assert(!wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_END, 1));
    /* A deferred selection begin posts no native button, so it must cancel a
     * held map-load tap explicitly.  DRAG_BEGIN is defense-in-depth for a
     * lost BEGIN. */
    assert(wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN, 0));
    assert(wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN, 0));
    assert(!wc3_dt_event_cancels_field_click(
        WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE, 0));
}

static void test_event_bumps_input_epoch(void)
{
    /* A contact start begins a new command, so it must supersede a deferred
     * field click.  Portrait emits FOLLOW_START instead of POINTER_DOWN, and
     * a control-group chord emits GROUP_SIGNAL; both are new commands. */
    assert(wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_POINTER_DOWN));
    assert(wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_TAP));
    assert(wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_LONG_PRESS));
    assert(wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_FIELD_HOVER));
    assert(wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN));
    assert(wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN));
    assert(wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_FOLLOW_START));
    assert(wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_GROUP_SIGNAL));

    /* Motion, release and camera phases continue an existing gesture and must
     * not cancel.  FIELD_CAMERA_BEGIN cancels only after the guest accepts the
     * pan, through the camera_started path, not through the epoch. */
    assert(!wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_POINTER_MOVE));
    assert(!wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_POINTER_UP));
    assert(!wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_POINTER_CANCEL));
    assert(!wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_HOLD_RELEASE));
    assert(!wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN));
    assert(!wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE));
    assert(!wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_CAMERA_END));
    assert(!wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE));
    assert(!wc3_dt_event_bumps_input_epoch(
        WC3_DIRECT_TOUCH_FIELD_SELECT_END));
    /* KEY_SIGNAL has no producer today and does not carry an unambiguous
     * direction in its kind; a future producer must route its down transition
     * through hle_android_key_event or extend this predicate. */
    assert(!wc3_dt_event_bumps_input_epoch(WC3_DIRECT_TOUCH_KEY_SIGNAL));
}

static void test_command_movement_slop(void)
{
    /* The command handler can miss a MOVE that the recognizer routes over
     * the field path, so the release recomputes movement from DOWN to UP.
     * The slop is a surface-pixel radius: 20 px on a 1000x1000 surface is
     * 0.02 of either axis, and the per-axis scaling means a vertical drag
     * gets the same physical threshold as a horizontal one. */
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.5f, 0.5f, 1000, 1000,
                                20.0f) == 0);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.51f, 0.5f, 1000, 1000,
                                20.0f) == 0);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.51f, 0.51f, 1000, 1000,
                                20.0f) == 0);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.53f, 0.5f, 1000, 1000,
                                20.0f) == 1);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.5f, 0.53f, 1000, 1000,
                                20.0f) == 1);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.52f, 0.52f, 1000, 1000,
                                20.0f) == 1);
    /* The same normalised delta on a 2400x1080 surface is 48 px sideways but
     * only 21.6 px vertically; the pixel radius must not drift with the
     * aspect ratio. */
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.5042f, 0.5f, 2400, 1080,
                                20.0f) == 0);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.5f, 0.5139f, 2400, 1080,
                                20.0f) == 0);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.5f, 0.5240f, 2400, 1080,
                                20.0f) == 1);
    assert(wc3_dt_command_moved(0.5f, 0.5f, 0.5000f, 0.5108f, 2400, 1080,
                                11.0f) == 1);

    /* The command card authors its trigger in dp; the pure converter must
     * scale by the live density (in thousandths), not by a fixed constant or
     * a normalised fraction.  These are the densities of common buckets:
     * mdpi, hdpi and a 420 dpi phone (2.625x). */
    assert(wc3_dt_dp_to_px(6.0f, 1000) == 6.0f);
    assert(wc3_dt_dp_to_px(6.0f, 1500) == 9.0f);
    assert(wc3_dt_dp_to_px(6.0f, 2625) == 15.75f);
    /* A missing density falls back to 1.0x instead of collapsing the trigger
     * to zero pixels. */
    assert(wc3_dt_dp_to_px(6.0f, 0) == 6.0f);
    assert(wc3_dt_dp_to_px(6.0f, -2000) == 6.0f);
}

static void test_console_rect_scale(void)
{
    /* The 00:58 trace's command bar: the HLE-local rect
     * 0.6181,0.8690..0.7926,0.9980 is the visible card at
     * 0.7726,0.7817..0.9908,0.9967 on the surface.  The transform must
     * undo the 0.8x0.6 console scale, not just flip y. */
    float l = 0.6181f;
    float t = 0.8690f;
    float r = 0.7926f;
    float b = 0.9980f;
    wc3_dt_console_rect_scale(&l, &t, &r, &b);
    expect_near("console rect left", l, 0.7726f);
    expect_near("console rect top", t, 0.7817f);
    expect_near("console rect right", r, 0.9908f);
    expect_near("console rect bottom", b, 0.9967f);
}

static void test_minimap_inverse(void)
{
    /* Scale 2, translate (400,300): AddSignal maps world (0,0) to the
     * minimap point (400,300).  The inverse must recover the world point. */
    const float m[9] = { 2.0f, 0.0f, 0.0f,
                         0.0f, 2.0f, 0.0f,
                         400.0f, 300.0f, 1.0f };
    float wx = 0.0f, wy = 0.0f;
    assert(wc3_dt_minimap_screen_to_world(m, 400.0f, 300.0f, &wx, &wy));
    expect_near("minimap inverse origin x", wx, 0.0f);
    expect_near("minimap inverse origin y", wy, 0.0f);

    assert(wc3_dt_minimap_screen_to_world(m, 420.0f, 340.0f, &wx, &wy));
    expect_near("minimap inverse x", wx, 10.0f);
    expect_near("minimap inverse y", wy, 20.0f);

    /* Rotated 90 degrees and translated: (x,y) -> (100-2y, 50+2x). */
    const float r[9] = { 0.0f, 2.0f, 0.0f,
                         -2.0f, 0.0f, 0.0f,
                         100.0f, 50.0f, 1.0f };
    assert(wc3_dt_minimap_screen_to_world(r, 92.0f, 56.0f, &wx, &wy));
    expect_near("minimap rotate x", wx, 3.0f);
    expect_near("minimap rotate y", wy, 4.0f);

    const float singular[9] = { 1.0f, 2.0f, 0.0f,
                                2.0f, 4.0f, 0.0f,
                                0.0f, 0.0f, 1.0f };
    assert(!wc3_dt_minimap_screen_to_world(singular, 1.0f, 1.0f, &wx, &wy));

    const float bad[9] = { 1.0f, 0.0f, 0.0f,
                           0.0f, 1.0f, 0.0f,
                           NAN, 0.0f, 1.0f };
    assert(!wc3_dt_minimap_screen_to_world(bad, 1.0f, 1.0f, &wx, &wy));
}

static void test_minimap_local_point(void)
{
    /* The published frame and the local clamp rect share the same units, so
     * only the fractions matter.  Frame: x 0.10..0.50, y 0.20..0.60; local:
     * x 20..120, y 40..140.  The centre and both extremes must map exactly. */
    float x = 0.0f, y = 0.0f;
    assert(wc3_dt_minimap_local_point(0.10f, 0.20f, 0.20f, 0.10f, 0.60f,
                                      0.50f, 40.0f, 20.0f, 140.0f, 120.0f,
                                      &x, &y));
    expect_near("minimap local top-left x", x, 20.0f);
    expect_near("minimap local top-left y", y, 40.0f);

    assert(wc3_dt_minimap_local_point(0.30f, 0.40f, 0.20f, 0.10f, 0.60f,
                                      0.50f, 40.0f, 20.0f, 140.0f, 120.0f,
                                      &x, &y));
    expect_near("minimap local centre x", x, 70.0f);
    expect_near("minimap local centre y", y, 90.0f);

    assert(wc3_dt_minimap_local_point(0.50f, 0.60f, 0.20f, 0.10f, 0.60f,
                                      0.50f, 40.0f, 20.0f, 140.0f, 120.0f,
                                      &x, &y));
    expect_near("minimap local bottom-right x", x, 120.0f);
    expect_near("minimap local bottom-right y", y, 140.0f);

    /* A release outside the frame is clamped to its edge, matching the
     * native AddSignal clamp. */
    assert(wc3_dt_minimap_local_point(-1.0f, 2.0f, 0.20f, 0.10f, 0.60f,
                                      0.50f, 40.0f, 20.0f, 140.0f, 120.0f,
                                      &x, &y));
    expect_near("minimap local clamp x", x, 20.0f);
    expect_near("minimap local clamp y", y, 140.0f);

    /* Degenerate frame or local rect: no mapping, no divide by zero. */
    assert(!wc3_dt_minimap_local_point(0.3f, 0.4f, 0.2f, 0.5f, 0.6f, 0.5f,
                                       40.0f, 20.0f, 140.0f, 120.0f,
                                       &x, &y));
    assert(!wc3_dt_minimap_local_point(0.3f, 0.4f, 0.2f, 0.1f, 0.6f, 0.5f,
                                       40.0f, 20.0f, 40.0f, 120.0f,
                                       &x, &y));
    assert(!wc3_dt_minimap_local_point(NAN, 0.4f, 0.2f, 0.1f, 0.6f, 0.5f,
                                       40.0f, 20.0f, 140.0f, 120.0f,
                                       &x, &y));

    /* CMinimap+0x644 is CRect {minY,minX,maxY,maxX} in DDC space (Y up).
     * The beacon helper must map the surface top to maxY and the bottom to
     * minY; feeding the surface fraction straight through mirrors the signal
     * about the map's horizontal centre. */
    assert(wc3_dt_minimap_ddc_local_point(0.10f, 0.20f, 0.20f, 0.10f, 0.60f,
                                          0.50f, 40.0f, 20.0f, 140.0f,
                                          120.0f, &x, &y));
    expect_near("minimap ddc top-left x", x, 20.0f);
    expect_near("minimap ddc top-left y", y, 140.0f);

    assert(wc3_dt_minimap_ddc_local_point(0.30f, 0.40f, 0.20f, 0.10f, 0.60f,
                                          0.50f, 40.0f, 20.0f, 140.0f,
                                          120.0f, &x, &y));
    expect_near("minimap ddc centre x", x, 70.0f);
    expect_near("minimap ddc centre y", y, 90.0f);

    assert(wc3_dt_minimap_ddc_local_point(0.50f, 0.60f, 0.20f, 0.10f, 0.60f,
                                          0.50f, 40.0f, 20.0f, 140.0f,
                                          120.0f, &x, &y));
    expect_near("minimap ddc bottom-right x", x, 120.0f);
    expect_near("minimap ddc bottom-right y", y, 40.0f);
}

static void test_minimap_contact_lifetime(void)
{
    /* A minimap drag lives exactly one contact.  A DOWN for the tracked id
     * ends the previous contact even when its release was lost, so a recycled
     * Android pointer id can never let a later world contact match the stale
     * drag and be clamped into the panel. */
    assert(wc3_dt_minimap_contact_ended(1, 0, WC3_DIRECT_TOUCH_POINTER_DOWN, 0));
    assert(wc3_dt_minimap_contact_ended(1, 7, WC3_DIRECT_TOUCH_POINTER_DOWN, 7));
    assert(!wc3_dt_minimap_contact_ended(0, 7, WC3_DIRECT_TOUCH_POINTER_DOWN, 7));
    assert(!wc3_dt_minimap_contact_ended(1, 7, WC3_DIRECT_TOUCH_POINTER_DOWN, 8));
    /* Only a DOWN starts a new contact; the terminal phases belong to the
     * drag that is already tracked and must not be reclassified. */
    assert(!wc3_dt_minimap_contact_ended(1, 7, WC3_DIRECT_TOUCH_POINTER_MOVE, 7));
    assert(!wc3_dt_minimap_contact_ended(1, 7, WC3_DIRECT_TOUCH_POINTER_UP, 7));
    assert(!wc3_dt_minimap_contact_ended(1, 7,
                                         WC3_DIRECT_TOUCH_POINTER_CANCEL, 7));
}

static void test_minimap_input_rect_and_mapping(void)
{
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    /* Native map frame: the lower part of the visible panel.  The command
     * card publishes the console top, which is the top of the whole panel. */
    assert(wc3_dt_minimap_input_rect(0.0094f, 0.8550f, 0.1488f, 0.9931f,
                                     1, 0.7817f,
                                     &left, &top, &right, &bottom));
    expect_near("minimap input left", left, 0.0094f);
    expect_near("minimap input top", top, 0.7817f);
    expect_near("minimap input right", right, 0.1488f);
    expect_near("minimap input bottom", bottom, 0.9931f);

    /* The strip 0.7817..0.85 belongs to the minimap even though it overlaps
     * the field rectangle's bottom.  The native +0xB4 frame does not cover
     * it, so using that frame as the ownership gate would start both a field
     * tap and a minimap drag. */
    assert(wc3_dt_minimap_input_contains(0.08f, 0.80f,
                                         left, top, right, bottom));
    assert(!wc3_dt_minimap_input_contains(0.08f, 0.80f,
                                          0.0094f, 0.8550f,
                                          0.1488f, 0.9931f));

    /* The live CGameUI+0x41C panel wins when it contains the map image; it
     * also has to cover the button row above/right of that image. */
    assert(wc3_dt_minimap_panel_prefers(0.0094f, 0.7750f, 0.1700f, 0.9931f,
                                        0.0094f, 0.8550f,
                                        0.1488f, 0.9931f));
    assert(wc3_dt_minimap_panel_prefers(0.0094f, 0.8550f, 0.1488f, 0.9931f,
                                        0.0094f, 0.8550f,
                                        0.1488f, 0.9931f));
    assert(!wc3_dt_minimap_panel_prefers(0.0094f, 0.7800f, 0.1000f, 0.9900f,
                                         0.0094f, 0.8550f,
                                         0.1488f, 0.9931f));
    assert(!wc3_dt_minimap_panel_prefers(0.0094f, 0.7750f, 0.0100f, 0.9931f,
                                         0.0094f, 0.8550f,
                                         0.1488f, 0.9931f));

    /* A whole-screen frame contains the minimap but must not become the
     * minimap gate; the button row above/right of the image is plausible. */
    assert(wc3_dt_minimap_panel_plausible(0.0094f, 0.7700f,
                                          0.1750f, 0.9931f,
                                          0.0094f, 0.8550f,
                                          0.1488f, 0.9931f));
    assert(!wc3_dt_minimap_panel_plausible(0.0000f, 0.0000f,
                                           1.0000f, 1.0000f,
                                           0.0094f, 0.8550f,
                                           0.1488f, 0.9931f));
    assert(!wc3_dt_minimap_panel_plausible(0.0094f, 0.6500f,
                                           0.1750f, 0.9931f,
                                           0.0094f, 0.8550f,
                                           0.1488f, 0.9931f));
    assert(wc3_dt_minimap_beacon_plausible(0.1500f, 0.7700f,
                                           0.1750f, 0.8200f,
                                           0.0094f, 0.8550f,
                                           0.1488f, 0.9931f));
    assert(wc3_dt_minimap_beacon_plausible(0.1500f, 0.8500f,
                                           0.1750f, 0.9000f,
                                           0.0094f, 0.8550f,
                                           0.1488f, 0.9931f));
    assert(!wc3_dt_minimap_beacon_plausible(0.5000f, 0.5000f,
                                            0.6000f, 0.6000f,
                                            0.0094f, 0.8550f,
                                            0.1488f, 0.9931f));

    float ul = 0.0094f;
    float ut = 0.7817f;
    float ur = 0.1488f;
    float ub = 0.9931f;
    wc3_dt_minimap_input_union(&ul, &ut, &ur, &ub,
                               0.1500f, 0.7700f, 0.1750f, 0.8200f);
    expect_near("minimap union left", ul, 0.0094f);
    expect_near("minimap union top", ut, 0.7700f);
    expect_near("minimap union right", ur, 0.1750f);
    expect_near("minimap union bottom", ub, 0.9931f);
    wc3_dt_minimap_input_union(&ul, &ut, &ur, &ub, 0.0f, 0.0f, 0.0f, 0.0f);
    expect_near("minimap union degenerate top", ut, 0.7700f);

    /* No console snapshot: fall back to the native frame, never to a
     * hardcoded guess. */
    assert(wc3_dt_minimap_input_rect(0.0094f, 0.8550f, 0.1488f, 0.9931f,
                                     0, 0.0f,
                                     &left, &top, &right, &bottom));
    expect_near("minimap input fallback top", top, 0.8550f);

    /* A bogus console top cannot swallow the battlefield. */
    assert(wc3_dt_minimap_input_rect(0.0094f, 0.8550f, 0.1488f, 0.9931f,
                                     1, 0.1f,
                                     &left, &top, &right, &bottom));
    expect_near("minimap input rejected console top", top, 0.8550f);

    /* Full-panel top maps to the native map top; panel bottom to map bottom.
     * This mapping is for beacon signals only; pointer phases stay in panel
     * space so the camera does not stop at the frame top first. */
    float mx = 0.0f;
    float my = 0.0f;
    assert(wc3_dt_minimap_local_point(0.0094f, 0.7817f,
                                      0.7817f, 0.0094f, 0.9931f, 0.1488f,
                                      0.8550f, 0.0094f, 0.9931f, 0.1488f,
                                      &mx, &my));
    expect_near("minimap panel top to map top x", mx, 0.0094f);
    expect_near("minimap panel top to map top y", my, 0.8550f);

    assert(wc3_dt_minimap_local_point(0.0791f, 0.9931f,
                                      0.7817f, 0.0094f, 0.9931f, 0.1488f,
                                      0.8550f, 0.0094f, 0.9931f, 0.1488f,
                                      &mx, &my));
    expect_near("minimap panel bottom to map bottom x", mx, 0.0791f);
    expect_near("minimap panel bottom to map bottom y", my, 0.9931f);

    /* A drag keeps its finger coordinate in container space.  Compressing
     * MOVEs into the +0xB4 child frame is what caused the ~65% barrier:
     * the panel top would become the child top (0.8550), not the map top. */
    wc3_dt_minimap_pointer_point(0.1171f, 0.8011f,
                                 0.0094f, 0.7817f, 0.1488f, 0.9931f,
                                 &mx, &my);
    expect_near("minimap drag keeps upper-panel y", my, 0.8011f);
    wc3_dt_minimap_pointer_point(0.1171f, 0.7100f,
                                 0.0094f, 0.7817f, 0.1488f, 0.9931f,
                                 &mx, &my);
    expect_near("minimap drag clamps to panel top", my, 0.7817f);
    wc3_dt_minimap_pointer_point(0.1171f, 1.2000f,
                                 0.0094f, 0.7817f, 0.1488f, 0.9931f,
                                 &mx, &my);
    expect_near("minimap drag clamps to panel bottom", my, 0.9931f);
}

int main(void)
{
    test_queue();
    test_tap();
    test_field_hover();
    test_tap_cancelled_by_motion();
    test_up_without_move_uses_slop();
    test_long_press_presses_once();
    test_hold_drift_presses_at_last_point();
    test_hold_then_drag_selects();
    test_quick_swipe_camera();
    test_late_move_starts_select();
    test_raw_routes_never_emit_semantics();
    test_reset_releases_field_drag();
    test_two_finger_camera_and_action();
    test_camera_scroll_pair_gate_close_and_fast();
    test_camera_scroll_pinch_ratio_on_close_pair();
    test_camera_scroll_wide_pair_pinch();
    test_camera_scroll_wide_pair_pan();
    test_camera_scroll_beyond_pinch_radius_keeps_two_finger_pan();
    test_camera_scroll_move_locks_out_pinch();
    test_camera_scroll_pinch_locks_out_tilt();
    test_camera_scroll_pinch_with_one_finger_times_out();
    test_camera_scroll_mode_waits_for_motion();
    test_camera_scroll_pan_slip_does_not_zoom();
    test_camera_scroll_pan_lead_does_not_pinch();
    test_camera_scroll_pinch_needs_span_threshold();
    test_camera_scroll_pinch_threshold_scales_with_grip();
    test_camera_scroll_pinch_threshold_scales_with_density();
    test_camera_scroll_pair_ignores_nonfield_contacts();
    test_camera_scroll_pair_ignores_action_contact();
    test_camera_scroll_three_eligible_is_ambiguous();
    test_camera_scroll_resize_ends_pair();
    test_camera_scroll_direct_without_sd2_keys();
    test_camera_scroll_far_keeps_two_finger_pan();
    test_camera_scroll_default_pair_radius();
    test_camera_scroll_late_second_keeps_pending();
    test_camera_scroll_first_hold_wins_without_delay();
    test_camera_scroll_first_moved_blocks_pair();
    test_camera_scroll_vertical_direction_and_release();
    test_camera_scroll_horizontal_move();
    test_camera_scroll_continuous_below_legacy_thresholds();
    test_camera_scroll_one_finger_lift();
    test_camera_scroll_reset_releases();
    test_camera_scroll_disabled_keeps_close_two_finger_pan();
    test_camera_scroll_pair_does_not_arm_hold();
    test_camera_scroll_legacy_key_fallback();
    test_action_first_second_finger_camera();
    test_camera_first_second_finger_tap();
    test_second_finger_joins_camera();
    test_reset_discards_pending();
    test_pointer_snapshot();
    test_coordinate_mapping();
    test_native_smart_branch();
    test_smart_selection_verdict();
    test_smart_target_verdict();
    test_smart_gesture_decision();
    test_gesture_context();
    test_gesture_temporal_harness();
    test_burrow_full_and_validated_empty();
    test_selection_can_order();
    test_configured_long_press_and_threshold();
    test_smart_order_candidate();
    test_point_in_rect();
    test_rect_union();
    test_native_left_busy();
    test_route();
    test_physical_route();
    test_menu_event_policy();
    test_field_release_resolution();
    test_field_defer_hud();
    test_field_drag_keep();
    test_pointer_phases();
    test_portrait_gesture();
    test_beacon_release_resolution();
    test_pixel_slop_is_isotropic();
    test_command_release_resolution();
    test_inventory_release_resolution();
    test_command_target_mode();
    test_command_target_live();
    test_target_mode_live();
    test_camera_mode_active();
    test_field_click_defer();
    test_native_release_replay();
    test_event_cancels_field_click();
    test_event_bumps_input_epoch();
    test_command_movement_slop();
    test_console_rect_scale();
    test_minimap_local_point();
    test_minimap_contact_lifetime();
    test_minimap_input_rect_and_mapping();
    test_minimap_inverse();
    puts("direct_touch: ok");
    return 0;
}

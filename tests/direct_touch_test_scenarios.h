/*
 * Direct-touch recognizer scenarios moved out of direct_touch_test.c to
 * keep the test source under R4.  Included exactly once, after the shared
 * recording helpers; the static tests see the same translation-unit state.
 */
#ifndef WC3_TESTS_DIRECT_TOUCH_TEST_SCENARIOS_H
#define WC3_TESTS_DIRECT_TOUCH_TEST_SCENARIOS_H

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

static void test_selection_first_new_fingers_camera(void)
{
    Wc3DirectTouch dt = make_camera_recognizer(120);
    events_clear();

    /* The first finger is already a SELECT owner.  Every later field finger
     * is an immediate single-finger camera pan, never a second SELECT and
     * never a camera-scroll pair. */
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
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_contact_role(&dt, 78) ==
           WC3_DT_CONTACT_CAMERA);
    assert(g_event_count == 2);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[0].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[0].pointer_id == 77);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].pointer_id == 78);
    assert(g_events[0].gesture_id != 0u);
    assert(g_events[1].gesture_id != 0u);
    assert(g_events[0].gesture_id != g_events[1].gesture_id);
    assert(g_hover_count == 0);
    assert(g_camera_key_count == 0);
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
           WC3_DT_CONTACT_CAMERA);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].pointer_id == 87);
    assert(wc3_direct_touch_camera_pointer(&dt) == 87);
    assert(wc3_direct_touch_action_pointer(&dt) == 86);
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

    /* The second finger lands later and is immediately a camera pan: it must
     * never become a second cursor while the first owns the selection. */
    wc3_direct_touch_down(&dt, 41, 700.0f, 300.0f, 200);
    assert(wc3_direct_touch_contact_role(&dt, 41) == WC3_DT_CONTACT_CAMERA);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].pointer_id == 41);
    assert(g_events[1].gesture_id != 0u);
    assert(wc3_direct_touch_camera_pointer(&dt) == 41);
    assert(wc3_direct_touch_action_pointer(&dt) == 40);
    /* DOWN 40 and the long-press arm published hovers; the forced camera
     * contact publishes none. */
    assert(g_hover_count == 2);

    wc3_direct_touch_move(&dt, 41, 730.0f, 300.0f, 240);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[2].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[2].pointer_id == 41);
    assert(g_events[2].gesture_id == g_events[1].gesture_id);

    /* The cursor keeps its native selection drag while the camera pans. */
    wc3_direct_touch_move(&dt, 40, 220.0f, 210.0f, 260);
    assert(g_event_count == 5);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    wc3_direct_touch_move(&dt, 41, 760.0f, 320.0f, 280);
    assert(g_event_count == 6);
    assert(g_events[5].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[5].owner_role == WC3_DT_OWNER_CAMERA);

    wc3_direct_touch_up(&dt, 41, 760.0f, 320.0f, 300);
    wc3_direct_touch_up(&dt, 40, 220.0f, 210.0f, 320);
    assert(g_event_count == 8);
    assert(g_events[6].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[6].pointer_id == 41);
    assert(g_events[7].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(g_events[7].pointer_id == 40);
    assert(wc3_direct_touch_active_count(&dt) == 0);
}

static void test_selection_second_hold_never_selects(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* The first finger owns the selection. */
    wc3_direct_touch_down(&dt, 90, 100.0f, 100.0f, 0);
    assert(wc3_direct_touch_tick(&dt, 130) == 1);
    assert(wc3_direct_touch_contact_role(&dt, 90) ==
           WC3_DT_CONTACT_ACTION);
    assert(g_event_count == 1);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);

    /* The second finger lands and is immediately a camera pan. */
    wc3_direct_touch_down(&dt, 91, 700.0f, 300.0f, 200);
    assert(wc3_direct_touch_contact_role(&dt, 90) ==
           WC3_DT_CONTACT_ACTION);
    assert(wc3_direct_touch_contact_role(&dt, 91) ==
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_action_pointer(&dt) == 90);
    assert(wc3_direct_touch_camera_pointer(&dt) == 91);
    assert(g_event_count == 2);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].pointer_id == 91);
    assert(g_haptic_count == 1);

    /* Passing the second contact's own long-press deadline must neither
     * arm another selection nor replay a haptic. */
    assert(wc3_direct_touch_tick(&dt, 400) == 0);
    assert(wc3_direct_touch_contact_role(&dt, 90) ==
           WC3_DT_CONTACT_ACTION);
    assert(wc3_direct_touch_contact_role(&dt, 91) ==
           WC3_DT_CONTACT_CAMERA);
    assert(g_event_count == 2);
    assert(g_haptic_count == 1);

    /* Second finger moves the camera; first finger still drags selection. */
    wc3_direct_touch_move(&dt, 91, 760.0f, 340.0f, 420);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[2].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[2].pointer_id == 91);
    assert(g_events[2].gesture_id == g_events[1].gesture_id);

    wc3_direct_touch_move(&dt, 90, 140.0f, 130.0f, 430);
    assert(g_event_count == 5);
    assert(g_events[3].kind ==
           WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN);
    assert(g_events[3].pointer_id == 90);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE);
    assert(g_events[4].pointer_id == 90);

    wc3_direct_touch_up(&dt, 91, 760.0f, 340.0f, 450);
    assert(g_event_count == 6);
    assert(g_events[5].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[5].pointer_id == 91);
    assert(wc3_direct_touch_action_pointer(&dt) == 90);
    wc3_direct_touch_up(&dt, 90, 140.0f, 130.0f, 460);
    assert(g_event_count == 7);
    assert(g_events[6].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(g_events[6].pointer_id == 90);
    assert(wc3_direct_touch_active_count(&dt) == 0);
    assert(wc3_direct_touch_field_drag_active(&dt) == 0);
}

static void test_pending_second_finger_demoted_when_selection_arms(void)
{
    Wc3DirectTouch dt = make_recognizer();
    events_clear();

    /* Both fingers arrive before either deadline and remain pending. */
    wc3_direct_touch_down(&dt, 92, 100.0f, 100.0f, 0);
    wc3_direct_touch_down(&dt, 93, 700.0f, 300.0f, 50);
    assert(wc3_direct_touch_contact_role(&dt, 92) ==
           WC3_DT_CONTACT_UNASSIGNED);
    assert(wc3_direct_touch_contact_role(&dt, 93) ==
           WC3_DT_CONTACT_UNASSIGNED);

    /* The first deadline enters SELECT and demotes the other pending finger
     * to camera pan so its later deadline cannot start a second selection. */
    assert(wc3_direct_touch_tick(&dt, 130) == 1);
    assert(wc3_direct_touch_contact_role(&dt, 92) ==
           WC3_DT_CONTACT_ACTION);
    assert(wc3_direct_touch_contact_role(&dt, 93) ==
           WC3_DT_CONTACT_CAMERA);
    assert(wc3_direct_touch_action_pointer(&dt) == 92);
    assert(wc3_direct_touch_camera_pointer(&dt) == 93);
    assert(g_event_count == 2);
    assert(g_events[0].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN);
    assert(g_events[0].pointer_id == 92);
    assert(g_events[1].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN);
    assert(g_events[1].owner_role == WC3_DT_OWNER_CAMERA);
    assert(g_events[1].pointer_id == 93);
    assert(g_haptic_count == 1);

    assert(wc3_direct_touch_tick(&dt, 200) == 0);
    assert(wc3_direct_touch_contact_role(&dt, 93) ==
           WC3_DT_CONTACT_CAMERA);
    assert(g_event_count == 2);
    assert(g_haptic_count == 1);

    wc3_direct_touch_move(&dt, 93, 760.0f, 340.0f, 210);
    assert(g_event_count == 3);
    assert(g_events[2].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE);
    assert(g_events[2].pointer_id == 93);
    wc3_direct_touch_up(&dt, 93, 760.0f, 340.0f, 230);
    wc3_direct_touch_up(&dt, 92, 100.0f, 100.0f, 240);
    assert(g_event_count == 5);
    assert(g_events[3].kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END);
    assert(g_events[3].pointer_id == 93);
    assert(g_events[4].kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END);
    assert(g_events[4].pointer_id == 92);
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


#endif /* WC3_TESTS_DIRECT_TOUCH_TEST_SCENARIOS_H */

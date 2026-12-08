/*
 * T0: native minimap contact lifetime.
 *
 * The unit is compiled alone; the core's native-button gateway and the
 * published minimap rects are recording stubs.  The scenarios pin the rules
 * the device bug exposed:
 *
 *   - a MINIMAP-routed contact is one camera follow: DOWN presses, every MOVE
 *     is clamped to the panel, UP releases and drops the state, with no
 *     tap/drag classification;
 *   - a DOWN for the tracked pointer id closes a drag whose release was lost,
 *     so a later world contact that recycles that id is posted raw instead of
 *     being clamped into the panel (the camera jump);
 *   - the pause transition ends the drag;
 *   - a contact whose press was refused (the shared left button belongs to
 *     another gesture) stays inert: its phases are swallowed, never posted.
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* Published minimap geometry: the whole visible panel and the smaller +0xB4
 * map image inside it, both inclusive normalised surface bounds. */
#define PANEL_L 0.00f
#define PANEL_T 0.78f
#define PANEL_R 0.15f
#define PANEL_B 1.00f
#define FRAME_L 0.005f
#define FRAME_T 0.790f
#define FRAME_R 0.145f
#define FRAME_B 0.995f

/* One client pixel of inset at 1000x1000. */
#define INSET 0.001f

int wc3_hle_direct_touch_minimap_input_rect(float *left, float *top,
                                            float *right, float *bottom)
{
    if (left) *left = PANEL_L;
    if (top) *top = PANEL_T;
    if (right) *right = PANEL_R;
    if (bottom) *bottom = PANEL_B;
    return 1;
}

int wc3_hle_direct_touch_minimap_rect(float *left, float *top, float *right,
                                      float *bottom)
{
    if (left) *left = FRAME_L;
    if (top) *top = FRAME_T;
    if (right) *right = FRAME_R;
    if (bottom) *bottom = FRAME_B;
    return 1;
}

/* Native gateway stubs.  `g_refuse_down` models a DOWN the core rejects
 * because another gesture holds the shared left button. */
static int g_down;
static int g_refuse_down;
static int g_posts;
static int g_moves;
static int g_end_calls;
static int g_abort_calls;
static Wc3DirectTouchEvent g_last_post;
static float g_last_move_x;
static float g_last_move_y;

int dt_native_is_down(void) { return g_down; }
int dt_native_release_left(void) { return 0; }
int dt_field_select_active(void) { return 0; }
int hle_android_mouse_is_down(int button) { (void)button; return 0; }

void hle_android_mouse_move(float x, float y)
{
    g_moves++;
    g_last_move_x = x;
    g_last_move_y = y;
}

void dt_native_pointer(CPU *c, const Wc3DirectTouchEvent *ev)
{
    (void)c;
    g_posts++;
    g_last_post = *ev;
    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_DOWN && !g_refuse_down) {
        g_down = 1;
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
    g_down = 0;
}

static int near_float(float actual, float expected)
{
    return fabsf(actual - expected) < 1e-4f;
}

static Wc3DirectTouchEvent make_event(uint32_t kind, uint32_t route,
                                      int pointer, float x, float y)
{
    Wc3DirectTouchEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = kind;
    ev.route = route;
    ev.pointer_id = (uint32_t)pointer;
    ev.x = x;
    ev.y = y;
    return ev;
}

static void fresh(void)
{
    dt_minimap_native_reset();
    g_down = 0;
    g_refuse_down = 0;
    g_posts = 0;
    g_moves = 0;
    g_end_calls = 0;
    g_abort_calls = 0;
    memset(&g_last_post, 0, sizeof g_last_post);
    g_last_move_x = 0.0f;
    g_last_move_y = 0.0f;
}

static void send(uint32_t kind, uint32_t route, int pointer, float x, float y)
{
    Wc3DirectTouchEvent ev = make_event(kind, route, pointer, x, y);
    dt_minimap_native_pointer(NULL, &ev, 1000u, 1000u);
}

/* A routed contact is one camera follow from DOWN to UP: the press lands on
 * the finger, a MOVE outside the panel is clamped to its edge, and the UP
 * releases at that clamped point. */
static void test_routed_drag_lifetime(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.10f, 0.90f);
    assert(g_posts == 1);
    assert(g_last_post.kind == WC3_DIRECT_TOUCH_POINTER_DOWN);
    assert(near_float(g_last_post.x, 0.10f));
    assert(near_float(g_last_post.y, 0.90f));
    assert(dt_minimap_pressed() == 1);
    assert(dt_minimap_active() == 1);

    /* The finger leaves the panel: the phase stays in panel space. */
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.50f, 0.50f);
    assert(g_posts == 2);
    assert(near_float(g_last_post.x, PANEL_R - INSET));
    assert(near_float(g_last_post.y, PANEL_T + INSET));

    send(WC3_DIRECT_TOUCH_POINTER_UP, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.50f, 0.50f);
    assert(g_moves == 1);
    assert(near_float(g_last_move_x, PANEL_R - INSET));
    assert(near_float(g_last_move_y, PANEL_T + INSET));
    assert(g_end_calls == 1);
    assert(dt_minimap_pressed() == 0);
    assert(dt_minimap_active() == 0);
}

/* The reported device bug: the release was lost, Android recycles the pointer
 * id, and the next contact lands in the world.  It must be posted raw. */
static void test_lost_release_recycled_id(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 3,
         0.10f, 0.90f);
    assert(dt_minimap_pressed() == 1);

    /* No UP for id 3.  The next contact reuses id 3 outside the battlefield
     * HUD gate, i.e. a NATIVE world press. */
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 3,
         0.50f, 0.40f);
    assert(g_abort_calls == 1); /* the stale press was released */
    assert(g_posts == 2);       /* minimap DOWN + world DOWN, nothing clamped */
    assert(g_last_post.kind == WC3_DIRECT_TOUCH_POINTER_DOWN);
    assert(near_float(g_last_post.x, 0.50f));
    assert(near_float(g_last_post.y, 0.40f));
    assert(dt_minimap_active() == 0);

    /* The world MOVE with the same id must not be clamped into the panel. */
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 3,
         0.52f, 0.42f);
    assert(g_posts == 3);
    assert(near_float(g_last_post.x, 0.52f));
    assert(near_float(g_last_post.y, 0.42f));
}

/* A second finger in the world must not disturb the live minimap drag. */
static void test_second_pointer_independent(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.10f, 0.90f);
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.11f, 0.89f);
    assert(dt_minimap_pressed() == 1);
    g_posts = 0;

    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 1,
         0.50f, 0.50f);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.50f));
    assert(near_float(g_last_post.y, 0.50f));
    assert(dt_minimap_pressed() == 1);
}

/* The shared left button is held by another gesture: the routed contact is
 * owned but inert, so its phases never reach the world as raw moves. */
static void test_refused_press_is_swallowed(void)
{
    fresh();
    g_refuse_down = 1;
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 2,
         0.10f, 0.90f);
    assert(g_posts == 1);
    assert(dt_minimap_pressed() == 0);
    assert(dt_minimap_active() == 0);

    g_posts = 0;
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 2,
         0.50f, 0.50f);
    assert(g_posts == 0);
    assert(g_moves == 0);

    send(WC3_DIRECT_TOUCH_POINTER_UP, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 2,
         0.50f, 0.50f);
    assert(g_end_calls == 0);

    /* The contact is gone: a new one with the same id works normally. */
    g_refuse_down = 0;
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 2,
         0.10f, 0.90f);
    assert(dt_minimap_pressed() == 1);
    assert(dt_minimap_active() == 1);
}

/* The pause entry ends the drag and releases its press. */
static void test_pause_ends_drag(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 4,
         0.10f, 0.90f);
    assert(dt_minimap_pressed() == 1);
    dt_minimap_native_pause();
    assert(g_abort_calls == 1);
    assert(dt_minimap_pressed() == 0);
    assert(dt_minimap_active() == 0);

    /* A trailing phase for the recycled id is no longer clamped. */
    g_posts = 0;
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 4,
         0.50f, 0.50f);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.50f));
    assert(near_float(g_last_post.y, 0.50f));
}

/* A stale route snapshot can still deliver the panel press as NATIVE; the
 * rectangle backstop keeps that drag coherent. */
static void test_rectangle_backstop(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 5,
         0.10f, 0.90f);
    assert(dt_minimap_pressed() == 1);
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 5,
         0.50f, 0.50f);
    assert(near_float(g_last_post.x, PANEL_R - INSET));
    assert(near_float(g_last_post.y, PANEL_T + INSET));

    /* A world press outside the panel is not claimed. */
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 6,
         0.50f, 0.50f);
    assert(dt_minimap_active() == 0);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.50f));
}

int main(void)
{
    test_routed_drag_lifetime();
    test_lost_release_recycled_id();
    test_second_pointer_independent();
    test_refused_press_is_swallowed();
    test_pause_ends_drag();
    test_rectangle_backstop();
    puts("direct_touch_minimap: ok");
    return 0;
}

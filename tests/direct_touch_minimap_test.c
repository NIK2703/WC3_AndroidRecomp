/*
 * T0: cursor-free minimap camera follow.
 *
 * The unit is compiled alone with a guest word map and recording stubs for the
 * native camera setter, the pick-event conversion and the published minimap
 * rects.  The scenarios pin the rules the native path and the device bug
 * exposed:
 *
 *   - a MINIMAP-routed contact is one camera follow: DOWN starts it, every
 *     MOVE is clamped to the panel, UP/CANCEL ends it, with no tap/drag
 *     classification;
 *   - the follow never posts a mouse DOWN/MOVE/UP and never calls the native
 *     button gateway, so a second finger keeps the full world;
 *   - the world point is produced by the native CMinimap+0x72C inverse matrix
 *     and sent through 0x6F36B210, the same call the native right-drag command
 *     handler makes;
 *   - a DOWN for the tracked pointer id closes a follow whose release was
 *     lost, so a later world contact that recycles that id is forwarded raw
 *     instead of being clamped into the panel (the camera jump);
 *   - the pause transition drops the follow and its pending camera update;
 *   - a degenerate matrix drops the update instead of moving the camera to a
 *     bogus world point.
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* ---- guest word map ---------------------------------------------------- */

#define DT_VA_BASE   0x6F000000u
#define DT_VA_LIMIT  0x80000000u
#define DT_MAP_MAX   256

typedef struct {
    uint32_t addr;
    uint32_t value;
} DtMapWord;

static DtMapWord g_map[DT_MAP_MAX];
static int g_map_used;

static uint32_t *dt_map_find(uint32_t addr, int create)
{
    for (int i = 0; i < g_map_used; i++) {
        if (g_map[i].addr == addr) return &g_map[i].value;
    }
    if (!create || g_map_used >= DT_MAP_MAX) return NULL;
    g_map[g_map_used].addr = addr;
    g_map[g_map_used].value = 0;
    return &g_map[g_map_used++].value;
}

uint32_t wc3_rd32g(uint32_t addr)
{
    const uint32_t *p = dt_map_find(addr, 0);
    return p ? *p : 0;
}

void wc3_wr32g(uint32_t addr, uint32_t value)
{
    uint32_t *p = dt_map_find(addr, 1);
    if (p) *p = value;
}

int hle_android_guest_committed(uint32_t addr, uint32_t size)
{
    if (!addr || size > 0x100000u) return 0;
    return addr >= DT_VA_BASE && addr < DT_VA_LIMIT;
}

/* ---- fake native objects ----------------------------------------------- */

#define DT_VA_IMG     0x70000000u
#define DT_VA_UI      0x70010000u
#define DT_VA_CAMERA  0x70020000u
#define DT_VA_SCRATCH 0x70030000u
#define DT_FN_CAMERA_SET 0x6F36B210u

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

/* The peon icon is adjacent to the panel's top edge.  The unit can place its
 * published rect over the panel to pin the native-backstop exemption. */
static int g_peon_present;
static float g_peon_l = 0.02f;
static float g_peon_t = 0.76f;
static float g_peon_r = 0.06f;
static float g_peon_b = 0.80f;

int wc3_hle_direct_touch_peon_rect(float *left, float *top, float *right,
                                   float *bottom)
{
    if (!g_peon_present) return 0;
    if (left) *left = g_peon_l;
    if (top) *top = g_peon_t;
    if (right) *right = g_peon_r;
    if (bottom) *bottom = g_peon_b;
    return 1;
}

/* Native CMinimap inverse matrix coefficients, chosen so every expected world
 * point is easy to recompute without duplicating the implementation. */
static uint32_t g_minimap = DT_VA_IMG;
static int g_degenerate_matrix;

static void set_matrix(void)
{
    const uint32_t base = DT_VA_IMG + 0x72Cu;
    if (g_degenerate_matrix) {
        for (uint32_t i = 0; i < 8u; i++) wc3_wr32g(base + i * 4u, 0u);
        return;
    }
    wc3_wr32g(base + 0u, dt_bits(1.0f));  /* m00 */
    wc3_wr32g(base + 4u, dt_bits(0.5f));  /* m01 */
    wc3_wr32g(base + 8u, 0u);             /* unused m02 */
    wc3_wr32g(base + 12u, dt_bits(2.0f)); /* m10 */
    wc3_wr32g(base + 16u, dt_bits(3.0f)); /* m11 */
    wc3_wr32g(base + 20u, 0u);            /* unused m12 */
    wc3_wr32g(base + 24u, dt_bits(10.0f));/* tx */
    wc3_wr32g(base + 28u, dt_bits(20.0f));/* ty */
}

uint32_t dt_minimap_object(void) { return g_minimap; }

/* The native camera setter is the only guest call the follow makes.  The
 * stub records its exact receiver and world arguments. */
static int g_camera_calls;
static uint32_t g_camera_fn;
static uint32_t g_camera_this;
static float g_camera_x;
static float g_camera_y;

uint32_t dt_call_thiscall(CPU *c, uint32_t this_va, uint32_t fn,
                          int argc, const uint32_t *args)
{
    (void)c;
    if (fn == DT_FN_CAMERA_SET) {
        g_camera_calls++;
        g_camera_fn = fn;
        g_camera_this = this_va;
        assert(argc == 2);
        g_camera_x = dt_float(args[0]);
        g_camera_y = dt_float(args[1]);
        return 0;
    }
    assert(0 && "unexpected guest call");
    return 0;
}

uint32_t dt_camera(uint32_t ui)
{
    return ui == DT_VA_UI ? DT_VA_CAMERA : 0u;
}

uint32_t dt_scratch_alloc(void) { return DT_VA_SCRATCH; }
void dt_scratch_free(uint32_t va) { (void)va; }

/* Native 0x6F8B38A0 converts surface-normalised to pick-event space.  The
 * camera pan anchor uses this same helper. */
int dt_event_point(CPU *c, float nx, float ny, uint32_t width,
                   uint32_t height, uint32_t out)
{
    (void)c;
    (void)width;
    (void)height;
    wc3_wr32g(out, dt_bits(nx * 0.8f));
    wc3_wr32g(out + 4u, dt_bits((1.0f - ny) * 0.6f));
    return 1;
}

/* ---- native gateway stubs ---------------------------------------------- */

static int g_down;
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
    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_DOWN) g_down = 1;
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
    return fabsf(actual - expected) < 2e-4f;
}

static float pick_ex(float nx) { return nx * 0.8f; }
static float pick_ey(float ny) { return (1.0f - ny) * 0.6f; }

/* Matches the native 0x6F3C06DE math against set_matrix(). */
static float expect_wx(float nx, float ny)
{
    return pick_ex(nx) + 2.0f * pick_ey(ny) + 10.0f;
}

static float expect_wy(float nx, float ny)
{
    return 0.5f * pick_ex(nx) + 3.0f * pick_ey(ny) + 20.0f;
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
    memset(g_map, 0, sizeof(g_map));
    g_map_used = 0;
    g_minimap = DT_VA_IMG;
    g_degenerate_matrix = 0;
    g_down = 0;
    g_posts = 0;
    g_moves = 0;
    g_end_calls = 0;
    g_abort_calls = 0;
    g_camera_calls = 0;
    g_camera_fn = 0;
    g_camera_this = 0;
    g_camera_x = 0.0f;
    g_camera_y = 0.0f;
    g_peon_present = 0;
    memset(&g_last_post, 0, sizeof g_last_post);
    g_last_move_x = 0.0f;
    g_last_move_y = 0.0f;
    wc3_wr32g(DT_UI_GLOBAL, DT_VA_UI);
    set_matrix();
    dt_minimap_native_reset();
}

/* The stubs ignore the CPU state, but the unit requires a live guest context
 * for the pick-event conversion and the nested native camera call. */
static CPU g_cpu;

static void send(uint32_t kind, uint32_t route, int pointer, float x, float y)
{
    Wc3DirectTouchEvent ev = make_event(kind, route, pointer, x, y);
    dt_minimap_native_pointer(&g_cpu, &ev, 1000u, 1000u);
}

static void apply_camera(void)
{
    dt_minimap_camera_apply(&g_cpu, 1000u, 1000u);
}

/* A routed contact is one cursor-free camera follow from DOWN to UP: the
 * native setter receives the world point under the finger, a MOVE outside the
 * panel is clamped to its edge, and no mouse message is posted. */
static void test_routed_drag_is_cursor_free(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.10f, 0.90f);
    assert(dt_minimap_active() == 1);
    assert(g_posts == 0);
    assert(g_moves == 0);
    assert(g_end_calls == 0);
    assert(g_abort_calls == 0);
    assert(g_down == 0);

    /* The DOWN point is applied once by the pump, not per touch event. */
    assert(g_camera_calls == 0);
    apply_camera();
    assert(g_camera_calls == 1);
    assert(g_camera_fn == DT_FN_CAMERA_SET);
    assert(g_camera_this == DT_VA_UI);
    assert(near_float(g_camera_x, expect_wx(0.10f, 0.90f)));
    assert(near_float(g_camera_y, expect_wy(0.10f, 0.90f)));

    /* The finger leaves the panel: the point stays in panel space. */
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.50f, 0.50f);
    assert(dt_minimap_active() == 1);
    assert(g_posts == 0);
    apply_camera();
    assert(g_camera_calls == 2);
    assert(near_float(g_camera_x, expect_wx(PANEL_R - INSET, PANEL_T + INSET)));
    assert(near_float(g_camera_y, expect_wy(PANEL_R - INSET, PANEL_T + INSET)));

    send(WC3_DIRECT_TOUCH_POINTER_UP, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.50f, 0.50f);
    assert(dt_minimap_active() == 0);
    assert(g_posts == 0);
    assert(g_moves == 0);
    assert(g_end_calls == 0);
    assert(g_abort_calls == 0);
    apply_camera();
    assert(g_camera_calls == 3);
    assert(near_float(g_camera_x, expect_wx(PANEL_R - INSET, PANEL_T + INSET)));
    assert(near_float(g_camera_y, expect_wy(PANEL_R - INSET, PANEL_T + INSET)));

    /* The final point was consumed once. */
    apply_camera();
    assert(g_camera_calls == 3);
}

/* A CANCEL keeps a MOVE that was already pending but never moves the camera
 * to the cancel point. */
static void test_cancel_does_not_use_cancel_point(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 1,
         0.10f, 0.90f);
    apply_camera();
    assert(g_camera_calls == 1);

    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 1,
         0.12f, 0.88f);
    send(WC3_DIRECT_TOUCH_POINTER_CANCEL, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 1,
         0.60f, 0.60f);
    assert(dt_minimap_active() == 0);
    apply_camera();
    assert(g_camera_calls == 2);
    /* The last MOVE, not the cancel point. */
    assert(near_float(g_camera_x, expect_wx(0.12f, 0.88f)));
    assert(near_float(g_camera_y, expect_wy(0.12f, 0.88f)));
    assert(g_posts == 0);
    assert(g_end_calls == 0);
}

/* The reported device bug: the release was lost, Android recycles the pointer
 * id, and the next contact lands in the world.  It must be forwarded raw. */
static void test_lost_release_recycled_id(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 3,
         0.10f, 0.90f);
    assert(dt_minimap_active() == 1);

    /* No UP for id 3.  The next contact reuses id 3 outside the panel, i.e.
     * a NATIVE world press. */
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 3,
         0.50f, 0.40f);
    assert(dt_minimap_active() == 0);
    assert(g_posts == 1); /* the world DOWN, nothing clamped */
    assert(g_abort_calls == 0);
    assert(g_last_post.kind == WC3_DIRECT_TOUCH_POINTER_DOWN);
    assert(near_float(g_last_post.x, 0.50f));
    assert(near_float(g_last_post.y, 0.40f));

    /* The stale camera point was dropped with the follow. */
    apply_camera();
    assert(g_camera_calls == 0);

    /* The world MOVE with the same id must not be clamped into the panel. */
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 3,
         0.52f, 0.42f);
    assert(g_posts == 2);
    assert(near_float(g_last_post.x, 0.52f));
    assert(near_float(g_last_post.y, 0.42f));
}

/* A second finger in the world must not be consumed by the live minimap
 * follow; the follow keeps its camera and the world phase stays raw. */
static void test_second_pointer_independent(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 0,
         0.10f, 0.90f);
    apply_camera();
    assert(dt_minimap_active() == 1);
    assert(g_camera_calls == 1);
    g_posts = 0;

    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 1,
         0.50f, 0.50f);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.50f));
    assert(near_float(g_last_post.y, 0.50f));
    assert(dt_minimap_active() == 1);
    assert(g_camera_calls == 1);
}

/* A routed contact is authoritative: the controls layer decided the contact
 * belongs to the minimap, so the follow starts without needing the shared
 * native button and does not post one. */
static void test_routed_down_does_not_post_button(void)
{
    fresh();
    g_down = 1; /* another gesture holds the native button */
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 2,
         0.10f, 0.90f);
    assert(dt_minimap_active() == 1);
    assert(g_posts == 0);
    assert(g_down == 1);
    apply_camera();
    assert(g_camera_calls == 1);
    assert(g_end_calls == 0);
    assert(g_abort_calls == 0);
}

/* The pause entry ends the follow and drops the pending camera update. */
static void test_pause_ends_follow(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 4,
         0.10f, 0.90f);
    assert(dt_minimap_active() == 1);
    dt_minimap_native_pause();
    assert(dt_minimap_active() == 0);
    apply_camera();
    assert(g_camera_calls == 0);
    assert(g_posts == 0);
    assert(g_moves == 0);
    assert(g_end_calls == 0);
    assert(g_abort_calls == 0);

    /* A trailing phase for the recycled id is no longer claimed. */
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 4,
         0.50f, 0.50f);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.50f));
    assert(near_float(g_last_post.y, 0.50f));
}

/* A stale route snapshot can still deliver the panel press as NATIVE; the
 * rectangle backstop keeps that follow coherent. */
static void test_rectangle_backstop(void)
{
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 5,
         0.10f, 0.90f);
    assert(dt_minimap_active() == 1);
    assert(g_posts == 0);
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 5,
         0.50f, 0.50f);
    assert(g_posts == 0);
    apply_camera();
    assert(g_camera_calls == 1);
    assert(near_float(g_camera_x, expect_wx(PANEL_R - INSET, PANEL_T + INSET)));
    assert(near_float(g_camera_y, expect_wy(PANEL_R - INSET, PANEL_T + INSET)));

    /* A world press outside the panel is not claimed. */
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 6,
         0.50f, 0.50f);
    assert(dt_minimap_active() == 0);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.50f));

    /* The MinimapSignal/Terrain/Colors/Creeps column is inside the panel but
     * outside the map image.  It is a native button, not a camera surface: a
     * stale NATIVE press there must reach the native gateway instead of being
     * clamped to the map's right edge. */
    fresh();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 7,
         0.148f, 0.90f);
    assert(dt_minimap_active() == 0);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.148f));
    assert(near_float(g_last_post.y, 0.90f));
}

/* The idle-worker icon can sit inside the panel's top strip.  A NATIVE press
 * that the peon snapshot places inside the icon is a HUD button, not a camera
 * follow; a MINIMAP-routed contact stays authoritative. */
static void test_peon_overlap_stays_native(void)
{
    fresh();
    g_peon_present = 1;
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_NATIVE, 8,
         0.04f, 0.79f);
    assert(dt_minimap_active() == 0);
    assert(g_posts == 1);
    assert(near_float(g_last_post.x, 0.04f));

    /* An explicit minimap route is still owned by the minimap. */
    fresh();
    g_peon_present = 1;
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 9,
         0.04f, 0.79f);
    assert(dt_minimap_active() == 1);
    assert(g_posts == 0);
}

/* A zeroed/recycled minimap object must not send the camera to (0,0). */
static void test_degenerate_matrix_drops_update(void)
{
    fresh();
    g_degenerate_matrix = 1;
    set_matrix();
    send(WC3_DIRECT_TOUCH_POINTER_DOWN, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 7,
         0.10f, 0.90f);
    assert(dt_minimap_active() == 1);
    apply_camera();
    assert(g_camera_calls == 0);
    assert(g_posts == 0);

    /* The follow recovers once the engine writes a live matrix again. */
    g_degenerate_matrix = 1;
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 7,
         0.11f, 0.89f);
    apply_camera();
    assert(g_camera_calls == 0);
    g_degenerate_matrix = 0;
    set_matrix();
    send(WC3_DIRECT_TOUCH_POINTER_MOVE, WC3_DIRECT_TOUCH_ROUTE_MINIMAP, 7,
         0.12f, 0.88f);
    apply_camera();
    assert(g_camera_calls == 1);
    assert(near_float(g_camera_x, expect_wx(0.12f, 0.88f)));
    assert(near_float(g_camera_y, expect_wy(0.12f, 0.88f)));
}

int main(void)
{
    test_routed_drag_is_cursor_free();
    test_cancel_does_not_use_cancel_point();
    test_lost_release_recycled_id();
    test_second_pointer_independent();
    test_routed_down_does_not_post_button();
    test_pause_ends_follow();
    test_rectangle_backstop();
    test_peon_overlap_stays_native();
    test_degenerate_matrix_drops_update();
    puts("direct_touch_minimap: ok");
    return 0;
}

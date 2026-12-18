/*
 * T0: inventory item drag.
 *
 * The unit is compiled alone with a tiny guest-word map and recording stubs
 * for the HUD geometry and the native click gateway.  The scenarios pin the
 * shape the device bug exposed:
 *
 *   - a gesture that never leaves the source slot is a tap and posts one left
 *     click (use);
 *   - the first move out of the source slot posts the taking right click, so
 *     the guest dispatches it before the confirming left click instead of
 *     after it in the same pump;
 *   - UP posts exactly one confirming left click, on the destination slot, at
 *     the world point, or back into the source slot;
 *   - the release never re-reads the source slot or the target mode, so a
 *     drag that empties the slot and turns the mode on still ends;
 *   - a recycled pointer id puts a taken item back before the new contact;
 *     an explicit cancel is a UI transition and only forgets the gesture;
 *   - a second finger cannot take the cursor away from the owned drag.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* ---- guest word map ---------------------------------------------------- */

/* Only the words the inventory unit reads exist.  A separate range check
 * keeps a fabricated pointer inside the fake guest. */
#define DT_VA_BASE   0x6F000000u
#define DT_VA_LIMIT  0x80000000u
#define DT_MAP_MAX   128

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

/* ---- fake inventory bar ------------------------------------------------ */

#define DT_VA_UI       0x70000000u
#define DT_VA_INFOBAR  0x70001000u
#define DT_VA_BAR      0x70002000u
#define DT_VA_ARRAY    0x70003000u
#define DT_VA_BUTTON(i) (0x70004000u + (uint32_t)(i) * 0x400u)
#define DT_VA_DATA(i)   (DT_VA_BUTTON(i) + 0x1000u)
#define DT_TEST_SLOTS  6

/* Inventory slot entry layout, private to the unit and mirrored here. */
#define DT_TEST_ENTRY_ITEM 0x00000000u
#define DT_TEST_DATA_ITEM  0x000005C0u

#define SLOT_LEFT(i)  (0.10f + 0.10f * (float)(i))
#define SLOT_TOP      0.80f
#define SLOT_RIGHT(i) (SLOT_LEFT(i) + 0.08f)
#define SLOT_BOTTOM   0.90f
#define SLOT_CX(i)    ((SLOT_LEFT(i) + SLOT_RIGHT(i)) * 0.5f)
#define SLOT_CY       ((SLOT_TOP + SLOT_BOTTOM) * 0.5f)

static int g_ui_live;
static int g_grid_targeting;
static int g_grid_active;

static void reset_world(void)
{
    memset(g_map, 0, sizeof(g_map));
    g_map_used = 0;
    g_ui_live = 1;
    g_grid_targeting = 0;
    g_grid_active = 0;
    dt_inventory_reset();
}

static void set_ui(int live)
{
    g_ui_live = live;
}

/* Publish a bar with six slots; `occupied[i]` marks a slot with an item. */
static void set_bar(const int *occupied)
{
    wc3_wr32g(DT_UI_GLOBAL, DT_VA_UI);
    wc3_wr32g(DT_VA_UI + DT_UI_INFO_BAR, DT_VA_INFOBAR);
    wc3_wr32g(DT_VA_INFOBAR + DT_INFO_INVENTORY, DT_VA_BAR);
    wc3_wr32g(DT_VA_BAR + DT_INV_CAP, (uint32_t)DT_TEST_SLOTS);
    wc3_wr32g(DT_VA_BAR + DT_INV_ARRAY, DT_VA_ARRAY);
    for (int i = 0; i < DT_TEST_SLOTS; i++) {
        const uint32_t entry = DT_VA_ARRAY + (uint32_t)i * 8u;
        wc3_wr32g(entry + DT_TEST_ENTRY_ITEM, occupied[i] ? 1u : 0u);
        wc3_wr32g(entry + DT_INV_ENTRY_BUTTON, DT_VA_BUTTON(i));
        wc3_wr32g(DT_VA_BUTTON(i) + DT_INV_BUTTON_DATA, DT_VA_DATA(i));
        wc3_wr32g(DT_VA_DATA(i) + DT_TEST_DATA_ITEM,
                  occupied[i] ? 1u : 0u);
    }
}

static int slot_of_button(uint32_t frame)
{
    if (frame < DT_VA_BUTTON(0)) return -1;
    const uint32_t off = frame - DT_VA_BUTTON(0);
    if (off % 0x400u) return -1;
    const uint32_t i = off / 0x400u;
    return i < DT_TEST_SLOTS ? (int)i : -1;
}

/* ---- HUD geometry stubs ------------------------------------------------ */

int dt_console_rect_read(uint32_t frame, uint32_t width, uint32_t height,
                         float *out_left, float *out_top, float *out_right,
                         float *out_bottom)
{
    (void)width;
    (void)height;
    const int i = slot_of_button(frame);
    if (i < 0) return 0;
    if (out_left) *out_left = SLOT_LEFT(i);
    if (out_top) *out_top = SLOT_TOP;
    if (out_right) *out_right = SLOT_RIGHT(i);
    if (out_bottom) *out_bottom = SLOT_BOTTOM;
    return 1;
}

int dt_console_rect_read_known(uint32_t frame, uint32_t width,
                               uint32_t height, float *out_left,
                               float *out_top, float *out_right,
                               float *out_bottom)
{
    return dt_console_rect_read(frame, width, height, out_left, out_top,
                                out_right, out_bottom);
}

/* The battlefield rectangle from direct_touch_event.h. */
int dt_field_contains(float nx, float ny)
{
    return nx >= WC3_DT_FIELD_LEFT && nx <= WC3_DT_FIELD_RIGHT &&
           ny >= WC3_DT_FIELD_TOP && ny <= WC3_DT_FIELD_BOTTOM;
}

/* Bottom HUD strip (inventory/command card) and the right command card. */
int dt_field_hud_contains(float nx, float ny)
{
    if (ny >= 0.78f) return 1;
    return nx >= 0.62f && ny >= 0.62f;
}

/* ---- live-context stubs ------------------------------------------------ */

int dt_live_ui_ready(uint32_t *ui_out)
{
    if (!ui_out) return 0;
    *ui_out = g_ui_live ? DT_VA_UI : 0;
    return g_ui_live;
}

int dt_grid_targeting(uint32_t ui)
{
    (void)ui;
    return g_grid_targeting;
}

uint32_t dt_grid_target_mode_window(uint32_t ui, int ui_window_ok)
{
    (void)ui;
    (void)ui_window_ok;
    return g_grid_targeting ? 1u : 0u;
}

int dt_grid_gesture_active(void)
{
    return g_grid_active;
}

/* ---- recording click gateway ------------------------------------------- */

typedef struct {
    char kind;  /* 'L' left, 'R' right, 'M' move */
    float x;
    float y;
} DtLogged;

#define DT_LOG_MAX 64
static DtLogged g_log[DT_LOG_MAX];
static int g_log_n;

static void log_click(char kind, float x, float y)
{
    if (g_log_n >= DT_LOG_MAX) return;
    g_log[g_log_n].kind = kind;
    g_log[g_log_n].x = x;
    g_log[g_log_n].y = y;
    g_log_n++;
}

void dt_native_left_click(float x, float y) { log_click('L', x, y); }
void dt_native_right_click(float x, float y) { log_click('R', x, y); }
void dt_native_move(float x, float y) { log_click('M', x, y); }

static void clear_log(void) { g_log_n = 0; }

static int count_kind(char kind)
{
    int n = 0;
    for (int i = 0; i < g_log_n; i++) if (g_log[i].kind == kind) n++;
    return n;
}

static const DtLogged *nth_kind(char kind, int n)
{
    for (int i = 0; i < g_log_n; i++) {
        if (g_log[i].kind != kind) continue;
        if (n-- == 0) return &g_log[i];
    }
    return NULL;
}

/* Position of the n-th call of one kind in the recorded order.  The two
 * clicks of a drag must never be a same-pump pair, so the tests pin that the
 * taking right click is posted before the confirming left click. */
static int index_kind(char kind, int n)
{
    for (int i = 0; i < g_log_n; i++) {
        if (g_log[i].kind != kind) continue;
        if (n-- == 0) return i;
    }
    return -1;
}

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "inventory: check failed: %s (line %d)\n", \
                #cond, __LINE__); \
        assert(0); \
    } \
} while (0)

static int near(float a, float b)
{
    const float d = a - b;
    return d > -0.0001f && d < 0.0001f;
}

/* ---- scenarios --------------------------------------------------------- */

static Wc3DirectTouchEvent g_ev_scratch;

static Wc3DirectTouchEvent *ev_make(uint32_t kind, uint32_t pointer,
                                    float x, float y)
{
    Wc3DirectTouchEvent *ev = &g_ev_scratch;
    memset(ev, 0, sizeof(*ev));
    ev->kind = kind;
    ev->pointer_id = pointer;
    ev->route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
    ev->x = x;
    ev->y = y;
    return ev;
}

static Wc3DirectTouchEvent *ev_down(uint32_t p, float x, float y)
{
    return ev_make(WC3_DIRECT_TOUCH_POINTER_DOWN, p, x, y);
}
static Wc3DirectTouchEvent *ev_move(uint32_t p, float x, float y)
{
    return ev_make(WC3_DIRECT_TOUCH_POINTER_MOVE, p, x, y);
}
static Wc3DirectTouchEvent *ev_up(uint32_t p, float x, float y)
{
    return ev_make(WC3_DIRECT_TOUCH_POINTER_UP, p, x, y);
}
static Wc3DirectTouchEvent *ev_cancel(uint32_t p)
{
    return ev_make(WC3_DIRECT_TOUCH_POINTER_CANCEL, p, 0.0f, 0.0f);
}

static void test_tap_uses_once(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(1, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(1, SLOT_CX(0), SLOT_CY), 1000, 1000));

    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);
    CHECK(nth_kind('L', 0) != NULL);
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, SLOT_CY));
}

/* A tap whose only move stayed inside the source slot is still a tap. */
static void test_tap_slot_jitter_stays_tap(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(1, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(1, SLOT_LEFT(0) + 0.001f, SLOT_CY),
                               1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(1, SLOT_CX(0), SLOT_CY), 1000, 1000));

    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1);
}

/* The first move out of the slot takes the item; UP confirms once. */
static void test_drag_to_slot(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(4, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(4, SLOT_CX(1), SLOT_CY), 1000, 1000));
    /* The pickup is a complete native right click at the source. */
    CHECK(count_kind('R') == 1);
    CHECK(near(nth_kind('R', 0)->x, SLOT_CX(0)));
    CHECK(near(nth_kind('R', 0)->y, SLOT_CY));
    /* And the cursor followed the finger. */
    CHECK(count_kind('M') >= 1);
    CHECK(near(nth_kind('M', 0)->x, SLOT_CX(1)));

    CHECK(dt_inventory_pointer(ev_up(4, SLOT_CX(1), SLOT_CY), 1000, 1000));
    /* One confirming left click on the destination slot; never a pair.  The
     * take was posted first, so the guest dispatches the right click before
     * the confirming click instead of after it. */
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 1);
    CHECK(index_kind('R', 0) >= 0);
    CHECK(index_kind('R', 0) < index_kind('L', 0));
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(1)));
    CHECK(near(nth_kind('L', 0)->y, SLOT_CY));
}

static void test_drag_to_field(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(2, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(2, 0.50f, 0.50f), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(2, 0.50f, 0.50f), 1000, 1000));

    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 1);
    CHECK(index_kind('R', 0) >= 0);
    CHECK(index_kind('R', 0) < index_kind('L', 0));
    CHECK(near(nth_kind('L', 0)->x, 0.50f));
    CHECK(near(nth_kind('L', 0)->y, 0.50f));
}

/* A HUD release is never a world drop: the item goes back to its slot. */
static void test_drag_to_hud_puts_back(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(3, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(3, 0.80f, 0.80f), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(3, 0.80f, 0.80f), 1000, 1000));

    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, SLOT_CY));
}

/* Out and back to the source slot is a put-back, not a use. */
static void test_drag_out_and_back(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(5, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(5, 0.50f, 0.50f), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(5, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(5, SLOT_CX(0), SLOT_CY), 1000, 1000));

    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 1);
    CHECK(index_kind('R', 0) >= 0);
    CHECK(index_kind('R', 0) < index_kind('L', 0));
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(0)));
}

/*
 * The regression the device showed: after the pickup the source slot is empty
 * and the target mode is live.  The release must still confirm instead of
 * silently cancelling and leaving the item on the cursor.
 */
static void test_release_ignores_empty_source_and_target_mode(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(6, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(6, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('R') == 1);

    /* The guest applied the right click: the item left the slot and move
     * mode is the live target mode. */
    wc3_wr32g(DT_VA_ARRAY, 0);
    wc3_wr32g(DT_VA_DATA(0) + DT_TEST_DATA_ITEM, 0);
    g_grid_targeting = 1;

    CHECK(dt_inventory_pointer(ev_up(6, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, 0.50f));
    CHECK(near(nth_kind('L', 0)->y, 0.50f));
}

/* The same pin with a destination slot: the item still moves. */
static void test_release_ignores_empty_source_on_slot(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(7, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(7, SLOT_CX(1), SLOT_CY), 1000, 1000));
    wc3_wr32g(DT_VA_ARRAY, 0);
    wc3_wr32g(DT_VA_DATA(0) + DT_TEST_DATA_ITEM, 0);
    g_grid_targeting = 1;

    CHECK(dt_inventory_pointer(ev_up(7, SLOT_CX(1), SLOT_CY), 1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(1)));
}

/* A release with no MOVE at all is a tap: it never takes the item. */
static void test_up_without_move_is_tap(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(8, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(8, 0.50f, 0.50f), 1000, 1000));

    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(0)));
}

/* Android recycles pointer ids: a new DOWN closes the lost contact first. */
static void test_recycled_id_puts_back(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 1, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(9, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(9, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('R') == 1);

    /* The release was lost; the same id starts a new contact on slot 1. */
    CHECK(dt_inventory_pointer(ev_down(9, SLOT_CX(1), SLOT_CY), 1000, 1000));
    /* The taken item was put back into its source slot. */
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, SLOT_CX(0)));

    CHECK(dt_inventory_pointer(ev_up(9, SLOT_CX(1), SLOT_CY), 1000, 1000));
    /* The new contact is an ordinary tap. */
    CHECK(count_kind('L') == 2);
    CHECK(near(nth_kind('L', 1)->x, SLOT_CX(1)));
}

/* An explicit cancel is a UI/route transition: it forgets the gesture and
 * never clicks into the UI that is replacing the game. */
static void test_cancel_does_not_click(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(10, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(10, 0.50f, 0.50f), 1000, 1000));
    const Wc3DirectTouchEvent *cancel = ev_cancel(10);
    CHECK(dt_inventory_pointer(cancel, 1000, 1000));

    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 0);
}

static void test_cancel_without_pickup_does_nothing(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(11, SLOT_CX(0), SLOT_CY), 1000, 1000));
    const Wc3DirectTouchEvent *cancel = ev_cancel(11);
    CHECK(dt_inventory_pointer(cancel, 1000, 1000));

    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 0);
}

/* A second finger is swallowed, including its phases, and never moves the
 * cursor away from the owned drag. */
static void test_second_finger_is_swallowed(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 1, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(12, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_down(13, SLOT_CX(1), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(13, 0.50f, 0.50f), 1000, 1000));
    CHECK(g_log_n == 0);

    CHECK(dt_inventory_pointer(ev_move(12, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('R') == 1);

    CHECK(dt_inventory_pointer(ev_up(13, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('L') == 0);

    CHECK(dt_inventory_pointer(ev_up(12, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, 0.50f));
}

/* A contact that does not start on an occupied slot is not ours. */
static void test_down_requires_occupied_slot(void)
{
    const int occupied[DT_TEST_SLOTS] = {0, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(!dt_inventory_pointer(ev_down(14, SLOT_CX(0), SLOT_CY),
                                1000, 1000));
    CHECK(!dt_inventory_pointer(ev_down(14, 0.50f, 0.50f), 1000, 1000));
    CHECK(g_log_n == 0);
}

/* A live target mode and a selected-unit grid gesture own the contact. */
static void test_down_is_refused_in_target_or_grid(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);

    g_grid_targeting = 1;
    CHECK(!dt_inventory_pointer(ev_down(15, SLOT_CX(0), SLOT_CY),
                                1000, 1000));

    g_grid_targeting = 0;
    g_grid_active = 1;
    CHECK(!dt_inventory_pointer(ev_down(15, SLOT_CX(0), SLOT_CY),
                                1000, 1000));
}

/* A bar whose capacity is outside the fixed slot limit is not ours. */
static void test_down_rejects_bad_capacity(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    wc3_wr32g(DT_VA_BAR + DT_INV_CAP, DT_INV_MAX_SLOTS + 1u);

    CHECK(!dt_inventory_pointer(ev_down(16, SLOT_CX(0), SLOT_CY),
                                1000, 1000));
}

/* The UI is gone at release: never click into a menu or a torn-down world. */
static void test_release_refused_when_ui_is_gone(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(17, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_move(17, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('R') == 1);

    set_ui(0);
    CHECK(dt_inventory_pointer(ev_up(17, 0.50f, 0.50f), 1000, 1000));
    CHECK(count_kind('L') == 0);
}

/* A foreign pointer phase after the gesture ended is not ours. */
static void test_foreign_pointer_after_end(void)
{
    const int occupied[DT_TEST_SLOTS] = {1, 0, 0, 0, 0, 0};
    reset_world();
    set_bar(occupied);
    clear_log();

    CHECK(dt_inventory_pointer(ev_down(18, SLOT_CX(0), SLOT_CY), 1000, 1000));
    CHECK(dt_inventory_pointer(ev_up(18, SLOT_CX(0), SLOT_CY), 1000, 1000));

    CHECK(!dt_inventory_pointer(ev_move(19, 0.50f, 0.50f), 1000, 1000));
    CHECK(!dt_inventory_pointer(ev_up(19, 0.50f, 0.50f), 1000, 1000));
}

int main(void)
{
    test_tap_uses_once();
    test_tap_slot_jitter_stays_tap();
    test_drag_to_slot();
    test_drag_to_field();
    test_drag_to_hud_puts_back();
    test_drag_out_and_back();
    test_release_ignores_empty_source_and_target_mode();
    test_release_ignores_empty_source_on_slot();
    test_up_without_move_is_tap();
    test_recycled_id_puts_back();
    test_cancel_does_not_click();
    test_cancel_without_pickup_does_nothing();
    test_second_finger_is_swallowed();
    test_down_requires_occupied_slot();
    test_down_is_refused_in_target_or_grid();
    test_down_rejects_bad_capacity();
    test_release_refused_when_ui_is_gone();
    test_foreign_pointer_after_end();

    printf("direct_touch_inventory: tap, real drag, put-back, recycle, "
           "second finger\n");
    return 0;
}

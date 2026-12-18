/*
 * T0: command-card gesture.
 *
 * The unit is compiled alone with a tiny guest-word map and recording stubs
 * for the HUD geometry, the UI mode words and the native click gateway.  The
 * scenarios pin the shape the gesture must have:
 *
 *   - a press on a command button posts nothing on DOWN; a release before the
 *     deadline and within the slop is the only tap click;
 *   - the long-press deadline, the same configured value the battlefield uses,
 *     posts one right click (autocast) while the finger is still down;
 *   - a button without a right entry stays open at the deadline: a late swipe
 *     still selects and aims, and a held release is a tap;
 *   - movement before the deadline commits the command with one left click and
 *     the field release confirms with exactly one more;
 *   - the trigger is a physical 6 dp, converted with the published display
 *     density: at 2.0x the same gesture fires at 12 px, so a MOVE below it is
 *     still a tap and the first sample past it selects the command at once,
 *     before the deadline as well as after it;
 *   - a crossing stamped before the deadline wins over the timer even when the
 *     pump runs after it; a swipe that starts after the deadline is not a drag
 *     when the deadline posted the toggle, and without a right entry it selects
 *     and aims;
 *   - a committed drag released on a HUD panel cancels the target mode at the
 *     screen centre, immediately or queued until the mode is live;
 *   - a recycled pointer id and a second finger cannot leave the gesture
 *     armed; CANCEL forgets the gesture and posts nothing;
 *   - a page rebuilt under the finger is never clicked.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* ---- guest word map ---------------------------------------------------- */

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

/* ---- fake command card ------------------------------------------------- */

#define DT_VA_UI       0x70000000u
#define DT_VA_WORLD    0x70001000u
#define DT_VA_BAR      0x70002000u
#define DT_VA_ROWS     0x70003000u
#define DT_VA_BUTTONS  0x70004000u
#define DT_VA_BUTTON(i) (DT_VA_BUTTONS + (uint32_t)(i) * 0x400u)
#define DT_VA_DATA(i)   (DT_VA_BUTTON(i) + 0x1000u)
#define DT_TEST_BUTTONS 2

/* Command-card layout, private to the unit and mirrored here. */
#define DT_TEST_ROWS         0x00000124u
#define DT_TEST_COLS         0x00000128u
#define DT_TEST_ROW_ARRAY    0x00000154u
#define DT_TEST_ROW_BUTTONS  0x00000008u
#define DT_TEST_BUTTON_DATA  0x00000190u
#define DT_TEST_BUTTON_VISIBLE 0x00000054u
#define DT_TEST_DATA_TYPE    0x00000008u
#define DT_TEST_DATA_FLAGS   0x00000010u
#define DT_TEST_RIGHT_ENTRY  0x00002000u

/* The command card sits below the battlefield rectangle (the field ends at
 * y = 0.85), so a release here is not a world point. */
#define BTN_LEFT(i)  (0.78f + 0.08f * (float)(i))
#define BTN_TOP      0.88f
#define BTN_RIGHT(i) (BTN_LEFT(i) + 0.07f)
#define BTN_BOTTOM   0.94f
#define BTN_CX(i)    ((BTN_LEFT(i) + BTN_RIGHT(i)) * 0.5f)
#define BTN_CY       ((BTN_TOP + BTN_BOTTOM) * 0.5f)

/* UI mode words.  The active mode is the value the game's own update writes;
 * the test switches it to simulate leaving CSelectMode for a command target. */
#define DT_TEST_SELECT_MODE 0x6F200214u
#define DT_TEST_TARGET_MODE 0x6F300300u
#define DT_TEST_CAMERA_MODE 0x6F20021Cu

/* The configured long-press timeout is clamped to 50..200 ms by the profile
 * converter; the command unit reads the published value. */
#define TEST_LONG_MS  50
#define TEST_QUIET_MS 200

/* The gesture trigger is authored in dp.  Pin 2.0x so 6 dp is exactly 12 px;
 * the 1000x1000 surface then reads as one normalised unit per pixel. */
#define TEST_DENSITY_MILLI 2000

static uint32_t g_active_mode;

static void reset_world(void)
{
    memset(g_map, 0, sizeof(g_map));
    g_map_used = 0;
    g_active_mode = DT_TEST_SELECT_MODE;
    dt_command_reset();
    dt_command_target_reset();
    wc3_direct_touch_set_long_press_ms(TEST_QUIET_MS);
    wc3_direct_touch_set_density_milli(TEST_DENSITY_MILLI);
}

/* Publish a one-row command bar; `right[i]` gives button i a right entry. */
static void set_card(const int *right)
{
    wc3_wr32g(DT_UI_GLOBAL, DT_VA_UI);
    wc3_wr32g(DT_VA_UI + DT_UI_WORLD_FRAME, DT_VA_WORLD);
    wc3_wr32g(DT_VA_UI + DT_UI_CLICK_GATE, 1u);
    wc3_wr32g(DT_VA_UI + DT_UI_SELECT_MODE, DT_TEST_SELECT_MODE);
    wc3_wr32g(DT_VA_UI + DT_UI_ACTIVE_MODE, g_active_mode);
    wc3_wr32g(DT_VA_UI + DT_UI_CAMERA_MODE, DT_TEST_CAMERA_MODE);
    wc3_wr32g(DT_VA_UI + DT_UI_COMMAND_BAR, DT_VA_BAR);

    wc3_wr32g(DT_VA_BAR + DT_TEST_ROWS, 1u);
    wc3_wr32g(DT_VA_BAR + DT_TEST_COLS, DT_TEST_BUTTONS);
    wc3_wr32g(DT_VA_BAR + DT_TEST_ROW_ARRAY, DT_VA_ROWS);
    wc3_wr32g(DT_VA_ROWS + DT_TEST_ROW_BUTTONS, DT_VA_BUTTONS);

    for (int i = 0; i < DT_TEST_BUTTONS; i++) {
        wc3_wr32g(DT_VA_BUTTONS + (uint32_t)i * 4u, DT_VA_BUTTON(i));
        wc3_wr32g(DT_VA_BUTTON(i) + DT_TEST_BUTTON_VISIBLE, 1u);
        wc3_wr32g(DT_VA_BUTTON(i) + DT_TEST_BUTTON_DATA, DT_VA_DATA(i));
        wc3_wr32g(DT_VA_DATA(i) + DT_TEST_DATA_TYPE, 1u);
        /* Left entry: flags != 0, no 0x40, no 0x2000. */
        wc3_wr32g(DT_VA_DATA(i) + DT_TEST_DATA_FLAGS, 1u);
        /* Right entry: bit 0x2000 in the second flag slot. */
        wc3_wr32g(DT_VA_DATA(i) + DT_TEST_DATA_FLAGS + 4u,
                  right[i] ? DT_TEST_RIGHT_ENTRY : 0u);
    }
}

static int button_of_frame(uint32_t frame)
{
    if (frame < DT_VA_BUTTON(0)) return -1;
    const uint32_t off = frame - DT_VA_BUTTON(0);
    if (off % 0x400u) return -1;
    const uint32_t i = off / 0x400u;
    return i < DT_TEST_BUTTONS ? (int)i : -1;
}

/* ---- HUD geometry stubs ------------------------------------------------ */

int dt_console_rect_read(uint32_t frame, uint32_t width, uint32_t height,
                         float *out_left, float *out_top, float *out_right,
                         float *out_bottom)
{
    (void)width;
    (void)height;
    const int i = button_of_frame(frame);
    if (i < 0) return 0;
    if (out_left) *out_left = BTN_LEFT(i);
    if (out_top) *out_top = BTN_TOP;
    if (out_right) *out_right = BTN_RIGHT(i);
    if (out_bottom) *out_bottom = BTN_BOTTOM;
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

/* ---- live-context stubs ------------------------------------------------ */

uint32_t dt_ui_mode_read(uint32_t ui, uint32_t offset)
{
    (void)ui;
    if (offset == DT_UI_ACTIVE_MODE) return g_active_mode;
    if (offset == DT_UI_SELECT_MODE) return DT_TEST_SELECT_MODE;
    if (offset == DT_UI_CAMERA_MODE) return DT_TEST_CAMERA_MODE;
    return 0;
}

int dt_grid_gesture_active(void)
{
    return 0;
}

/* The live target mode is the game's CCommandTargetMode, which is what the
 * real grid helper compares against CGameUI+0x210.  A press on the card while
 * it is live must stay with the native path. */
uint32_t dt_grid_target_mode(uint32_t ui)
{
    (void)ui;
    return g_active_mode == DT_TEST_TARGET_MODE ? DT_TEST_TARGET_MODE : 0u;
}

uint32_t dt_grid_target_mode_window(uint32_t ui, int ui_window_ok)
{
    (void)ui_window_ok;
    return dt_grid_target_mode(ui);
}

int dt_grid_targeting(uint32_t ui)
{
    return dt_grid_target_mode(ui) != 0;
}

int dt_grid_hit(CPU *c, float nx, float ny, uint32_t width, uint32_t height,
                DtGridHit *out)
{
    (void)c;
    (void)nx;
    (void)ny;
    (void)width;
    (void)height;
    (void)out;
    return 0;
}

void dt_grid_target(CPU *c, uint32_t target_mode, uint32_t holder,
                    uint32_t unit)
{
    (void)c;
    (void)target_mode;
    (void)holder;
    (void)unit;
    assert(0 && "command card must not reach the grid target path here");
}

int dt_context(DtContext *ctx)
{
    if (!ctx) return 0;
    memset(ctx, 0, sizeof(*ctx));
    ctx->ui = DT_VA_UI;
    ctx->world = DT_VA_WORLD;
    ctx->manager = DT_VA_WORLD + 0x100u;
    ctx->mode = DT_TEST_SELECT_MODE;
    return 1;
}

int dt_portrait_lookup(CPU *c, const DtContext *ctx, uint32_t *holder_out,
                       uint32_t *unit_out)
{
    (void)c;
    (void)ctx;
    if (holder_out) *holder_out = 0;
    if (unit_out) *unit_out = 0;
    return DT_PORTRAIT_NONE;
}

uint32_t dt_portrait_unit(CPU *c, const DtContext *ctx)
{
    (void)c;
    (void)ctx;
    return 0;
}

uint32_t dt_unit_holder(CPU *c, uint32_t unit)
{
    (void)c;
    (void)unit;
    return 0;
}

/* No portrait in this harness: the portrait target branch is exercised by the
 * lifted gates, the command unit only needs it to stay out of the way. */
int wc3_hle_direct_touch_portrait_rect(float *left, float *top, float *right,
                                       float *bottom)
{
    if (left) *left = 0.0f;
    if (top) *top = 0.0f;
    if (right) *right = 0.0f;
    if (bottom) *bottom = 0.0f;
    return 0;
}

/* ---- recording click gateway ------------------------------------------- */

typedef struct {
    char kind; /* 'L' left, 'R' right, 'M' move */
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
    for (int i = 0; i < g_log_n; i++) {
        if (g_log[i].kind == kind) n++;
    }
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

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "command: check failed: %s (line %d)\n", \
                #cond, __LINE__); \
        assert(0); \
    } \
} while (0)

static int near(float a, float b)
{
    const float d = a - b;
    return d > -0.0001f && d < 0.0001f;
}

/* ---- event helpers ----------------------------------------------------- */

static Wc3DirectTouchEvent g_ev_scratch;

static Wc3DirectTouchEvent *ev_make_at(uint32_t kind, uint32_t pointer,
                                       float x, float y, uint64_t time_ms)
{
    Wc3DirectTouchEvent *ev = &g_ev_scratch;
    memset(ev, 0, sizeof(*ev));
    ev->kind = kind;
    ev->pointer_id = pointer;
    ev->route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
    ev->x = x;
    ev->y = y;
    ev->time_ms = time_ms;
    return ev;
}

static Wc3DirectTouchEvent *ev_make(uint32_t kind, uint32_t pointer,
                                    float x, float y)
{
    return ev_make_at(kind, pointer, x, y, 0);
}

static Wc3DirectTouchEvent *ev_down_at(uint32_t p, float x, float y,
                                       uint64_t t)
{
    return ev_make_at(WC3_DIRECT_TOUCH_POINTER_DOWN, p, x, y, t);
}
static Wc3DirectTouchEvent *ev_move_at(uint32_t p, float x, float y,
                                       uint64_t t)
{
    return ev_make_at(WC3_DIRECT_TOUCH_POINTER_MOVE, p, x, y, t);
}
static Wc3DirectTouchEvent *ev_up_at(uint32_t p, float x, float y,
                                     uint64_t t)
{
    return ev_make_at(WC3_DIRECT_TOUCH_POINTER_UP, p, x, y, t);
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

/* The game applies the commit click during its own update and leaves the
 * select mode for the command target. */
static void enter_target_mode(void)
{
    g_active_mode = DT_TEST_TARGET_MODE;
    wc3_wr32g(DT_VA_UI + DT_UI_ACTIVE_MODE, g_active_mode);
}

/* ---- scenarios --------------------------------------------------------- */

static void test_tap_posts_on_release(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(g_log_n == 0); /* DOWN posts nothing */
    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0), BTN_CY), 1000, 1000));

    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, BTN_CY));
}

/* A tiny wobble inside the slop is still a tap; the click lands on the
 * button centre, not on the finger. */
static void test_tap_slop_stays_tap(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(1, BTN_CX(0) + 0.004f,
                                     BTN_CY + 0.004f), 1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0) + 0.004f,
                                   BTN_CY + 0.004f), 1000, 1000));

    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, BTN_CY));
}

/* The deadline posts the autocast right click while the finger is down; the
 * release then posts nothing. */
static void test_long_press_toggles_autocast(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(count_kind('R') == 0);
    usleep(80 * 1000);
    dt_command_gesture_tick(NULL, 1000, 1000);
    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 0);
    CHECK(near(nth_kind('R', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('R', 0)->y, BTN_CY));
    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 1);
}

/* A button with no right entry cannot toggle autocast: the deadline passes
 * and the release is still the tap. */
static void test_long_without_right_entry_is_tap(void)
{
    const int right[DT_TEST_BUTTONS] = {0, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    usleep(80 * 1000);
    dt_command_gesture_tick(NULL, 1000, 1000);
    CHECK(count_kind('R') == 0);
    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
}

/* A long press on a button without a right entry is a tap even if the finger
 * travelled after the deadline: the timer wins, and the click still lands on
 * the button centre, not on the release point. */
/* A button without a right entry has nothing to toggle at the deadline, so
 * the deadline must not claim the contact.  The user's report: hold a little
 * longer than the timeout and then swipe into the field.  The swipe selects
 * the command while the finger is still down (one left click on the button)
 * and the field release confirms the aimed point (one more).  The old code
 * locked the gesture at the deadline and only armed the ability on release,
 * so the swipe never aimed. */
static void test_late_swipe_without_right_entry_aims(void)
{
    const int right[DT_TEST_BUTTONS] = {0, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    usleep(80 * 1000);
    /* The pump reaches the deadline while the finger is still.  There is no
     * right entry to toggle, so no click is posted and the contact stays
     * open. */
    dt_command_gesture_tick(NULL, 1000, 1000);
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 0);

    /* The swipe starts after the deadline and crosses the tap slop.  The
     * selection click is posted here, from the movement itself. */
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, BTN_CY));

    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_up(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 2);
    CHECK(near(nth_kind('L', 1)->x, 0.50f));
    CHECK(near(nth_kind('L', 1)->y, 0.40f));
}

/* The same late swipe with no MOVE reaching the handler: the release still
 * has to select the command before it can confirm, so the select click is
 * posted on UP and the confirm waits for the live target mode.  A bare tap
 * on the button centre would arm the ability without aiming. */
static void test_late_release_without_move_commits(void)
{
    const int right[DT_TEST_BUTTONS] = {0, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    usleep(80 * 1000);
    CHECK(dt_command_pointer(NULL, ev_up(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, BTN_CY));
    CHECK(dt_command_target_pending() == 1);
}

/* The gesture is timed by the touch event, not by the pump clock.  A slow
 * pump delivers the MOVE 80 ms late, long after the deadline has passed on
 * the wall clock, but the finger crossed the slop 10 ms after DOWN: the
 * swipe must commit, not fall into the long-press autocast branch. */
static void test_swipe_before_deadline_survives_slow_pump(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    const uint64_t t0 = 1000000u;
    CHECK(dt_command_pointer(NULL, ev_down_at(1, BTN_CX(0), BTN_CY, t0),
                             1000, 1000));
    usleep(80 * 1000); /* the pump did not run while the finger moved */
    CHECK(dt_command_pointer(NULL, ev_move_at(1, 0.50f, 0.40f, t0 + 10),
                             1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));

    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_up_at(1, 0.50f, 0.40f, t0 + 30),
                             1000, 1000));
    CHECK(count_kind('L') == 2);
    CHECK(near(nth_kind('L', 1)->x, 0.50f));
    CHECK(count_kind('R') == 0);
}

/* The other side of the same rule: a MOVE whose own stamp is past the
 * deadline takes the long branch even when the pump runs it immediately. */
static void test_move_stamped_after_deadline_is_autocast(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    const uint64_t t0 = 2000000u;
    CHECK(dt_command_pointer(NULL, ev_down_at(1, BTN_CX(0), BTN_CY, t0),
                             1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move_at(1, 0.50f, 0.40f, t0 + 60),
                             1000, 1000));
    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 0);
    CHECK(near(nth_kind('R', 0)->x, BTN_CX(0)));

    /* The finger is locked to the long branch: the release posts nothing. */
    CHECK(dt_command_pointer(NULL, ev_up_at(1, 0.50f, 0.40f, t0 + 90),
                             1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 1);
}

/* The trigger is 6 dp, converted with the display density published by the
 * platform: at 2.0x that is exactly 12 px.  A MOVE that stops 11 px from the
 * press point is still a tap candidate; the first sample past 12 px selects
 * the command immediately, and a committed swipe never turns into a long
 * press, even when the release is stamped after the deadline. */
static void test_gesture_trigger_is_six_dp(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    const uint64_t t0 = 4000000u;
    CHECK(dt_command_pointer(NULL, ev_down_at(1, BTN_CX(0), BTN_CY, t0),
                             1000, 1000));
    CHECK(dt_command_pointer(NULL,
                             ev_move_at(1, BTN_CX(0), BTN_CY - 0.011f,
                                        t0 + 10),
                             1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 0);

    CHECK(dt_command_pointer(NULL,
                             ev_move_at(1, BTN_CX(0), BTN_CY - 0.013f,
                                        t0 + 20),
                             1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, BTN_CY));

    /* The commit owns the contact: the deadline has nothing left to toggle. */
    dt_command_gesture_tick(NULL, 1000, 1000);
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1);

    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_up_at(1, 0.50f, 0.40f, t0 + 90),
                             1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 2);
    CHECK(near(nth_kind('L', 1)->x, 0.50f));
    CHECK(near(nth_kind('L', 1)->y, 0.40f));
}

/* The threshold is captured at DOWN, so a display-density change under the
 * finger does not move the trigger mid-contact.  The next press converts with
 * the new density.  This also pins the one-conversion-per-gesture design: the
 * MOVE path only compares against the stored pixel radius. */
static void test_density_change_mid_gesture_keeps_threshold(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world(); /* density 2.0x: 6 dp = 12 px */
    set_card(right);
    clear_log();

    const uint64_t t0 = 5500000u;
    CHECK(dt_command_pointer(NULL, ev_down_at(1, BTN_CX(0), BTN_CY, t0),
                             1000, 1000));
    /* The user changes the display density under the finger.  At 4.0x the
     * live trigger would be 24 px, but this contact keeps its 12 px. */
    wc3_direct_touch_set_density_milli(4000);
    CHECK(dt_command_pointer(NULL,
                             ev_move_at(1, BTN_CX(0), BTN_CY - 0.013f,
                                        t0 + 20),
                             1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);

    /* A new press converts with the new density: 13 px is below 24 px and
     * must stay a tap candidate; 25 px crosses. */
    dt_command_reset();
    clear_log();
    const uint64_t t1 = 5600000u;
    CHECK(dt_command_pointer(NULL, ev_down_at(1, BTN_CX(0), BTN_CY, t1),
                             1000, 1000));
    CHECK(dt_command_pointer(NULL,
                             ev_move_at(1, BTN_CX(0), BTN_CY - 0.013f,
                                        t1 + 20),
                             1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 0);
    CHECK(dt_command_pointer(NULL,
                             ev_move_at(1, BTN_CX(0), BTN_CY - 0.025f,
                                        t1 + 30),
                             1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);

    /* Leave the shared density as the other scenarios expect it. */
    wc3_direct_touch_set_density_milli(TEST_DENSITY_MILLI);
}

/* A slow crossing that is stamped just before the deadline still picks the
 * finger over the timer: the command is selected at that sample, and the
 * deadline pump must not toggle autocast on a contact that is already a
 * drag. */
static void test_slow_crossing_before_deadline_commits(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    const uint64_t t0 = 5000000u;
    CHECK(dt_command_pointer(NULL, ev_down_at(1, BTN_CX(0), BTN_CY, t0),
                             1000, 1000));
    /* 13 px at t0+40: past the 12 px trigger, still before the 50 ms
     * deadline. */
    CHECK(dt_command_pointer(NULL,
                             ev_move_at(1, BTN_CX(0), BTN_CY - 0.013f,
                                        t0 + 40),
                             1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));

    dt_command_gesture_tick(NULL, 1000, 1000);
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1);

    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_up_at(1, 0.50f, 0.40f, t0 + 90),
                             1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 2);
    CHECK(near(nth_kind('L', 1)->x, 0.50f));
    CHECK(near(nth_kind('L', 1)->y, 0.40f));
}

/* A finger that only starts moving after the timer expired is not a drag: the
 * long branch wins and the release posts nothing else. */
static void test_move_after_deadline_is_not_drag(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    usleep(80 * 1000);
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 0);
    CHECK(dt_command_pointer(NULL, ev_up(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 1);
}

/* A release before the deadline but with the pump tick late runs the same
 * autocast branch on UP. */
static void test_late_pump_deadline_on_release(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    wc3_direct_touch_set_long_press_ms(TEST_LONG_MS);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    usleep(80 * 1000);
    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(count_kind('R') == 1);
    CHECK(count_kind('L') == 0);
}

/* The slop crossing commits with one left click on the button; the field
 * release confirms with exactly one more left click at the release point. */
static void test_drag_commits_once_and_confirms(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(count_kind('R') == 0);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
    CHECK(near(nth_kind('L', 0)->y, BTN_CY));

    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_up(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('L') == 2);
    CHECK(near(nth_kind('L', 1)->x, 0.50f));
    CHECK(near(nth_kind('L', 1)->y, 0.40f));
    CHECK(count_kind('R') == 0);
}

/* A committed drag released on the HUD does not confirm the point: it cancels
 * the live target mode at the screen centre. */
static void test_drag_release_on_hud_cancels(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_up(1, 0.90f, 0.92f), 1000, 1000));

    CHECK(count_kind('L') == 1); /* only the commit */
    CHECK(count_kind('R') == 1);
    CHECK(near(nth_kind('R', 0)->x, 0.5f));
    CHECK(near(nth_kind('R', 0)->y, 0.5f));
}

/* If the game has not switched to target mode by the release, the cancel is
 * queued and the pump posts it once the mode is live. */
static void test_drag_hud_release_queues_cancel(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_up(1, 0.90f, 0.92f), 1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(dt_command_target_pending());

    enter_target_mode();
    dt_command_gesture_tick(NULL, 1000, 1000);
    CHECK(count_kind('R') == 1);
    CHECK(near(nth_kind('R', 0)->x, 0.5f));
    CHECK(near(nth_kind('R', 0)->y, 0.5f));
}

/* A recycled pointer id closes the previous contact without posting anything:
 * the new press is classified on its own, and in a live target mode it stays
 * native (the game resolves the mode the way it does for a mouse press). */
static void test_recycled_id_forgets_without_click(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    enter_target_mode();

    /* No UP: Android recycled id 1 for a new contact on the other button.
     * The live target mode routes the press to the native path, so the unit
     * does not consume it and posts no click. */
    CHECK(!dt_command_pointer(NULL, ev_down(1, BTN_CX(1), BTN_CY), 1000, 1000));
    CHECK(count_kind('R') == 0);
    CHECK(count_kind('L') == 1); /* only the old commit */

    CHECK(!dt_command_pointer(NULL, ev_up(1, BTN_CX(1), BTN_CY), 1000, 1000));
    CHECK(count_kind('L') == 1);
}

/* A real second finger is swallowed with every later phase and cannot take
 * the click away from the owning gesture. */
static void test_second_finger_is_swallowed(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_down(2, BTN_CX(1), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(2, 0.50f, 0.40f), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_up(2, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('L') == 0);

    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(count_kind('L') == 1);
    CHECK(near(nth_kind('L', 0)->x, BTN_CX(0)));
}

/* CANCEL is a UI transition: the gesture is forgotten and nothing is posted
 * for it afterwards. */
static void test_cancel_forgets_without_click(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(dt_command_pointer(NULL, ev_move(1, 0.50f, 0.40f), 1000, 1000));
    enter_target_mode();
    CHECK(dt_command_pointer(NULL, ev_cancel(1), 1000, 1000));
    CHECK(count_kind('R') == 0); /* no click into the replacing UI */
    CHECK(!dt_command_pointer(NULL, ev_up(1, 0.50f, 0.40f), 1000, 1000));
    CHECK(count_kind('L') == 1);
}

/* A page rebuilt under the finger must never be clicked: the release
 * re-checks the button under the press point. */
static void test_rebuilt_page_never_clicks(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    CHECK(dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));
    /* The button is gone (page rebuilt, new command set). */
    wc3_wr32g(DT_VA_BUTTON(0) + DT_TEST_BUTTON_VISIBLE, 0u);
    CHECK(dt_command_pointer(NULL, ev_up(1, BTN_CX(0), BTN_CY), 1000, 1000));
    CHECK(count_kind('L') == 0);
    CHECK(count_kind('R') == 0);
}

/* The card is only claimed in the normal select-mode UI.  A live target mode
 * and a press on the card background stay with the raw native path. */
static void test_foreign_context_is_native(void)
{
    const int right[DT_TEST_BUTTONS] = {1, 1};
    reset_world();
    set_card(right);
    clear_log();

    /* A live command target mode owns the contact. */
    g_active_mode = DT_TEST_TARGET_MODE;
    wc3_wr32g(DT_VA_UI + DT_UI_ACTIVE_MODE, g_active_mode);
    CHECK(!dt_command_pointer(NULL, ev_down(1, BTN_CX(0), BTN_CY), 1000, 1000));

    g_active_mode = DT_TEST_SELECT_MODE;
    wc3_wr32g(DT_VA_UI + DT_UI_ACTIVE_MODE, g_active_mode);
    CHECK(!dt_command_pointer(NULL, ev_down(1, 0.40f, 0.20f), 1000, 1000));
    CHECK(g_log_n == 0);
}

int main(void)
{
    test_tap_posts_on_release();
    test_tap_slop_stays_tap();
    test_long_press_toggles_autocast();
    test_long_without_right_entry_is_tap();
    test_late_swipe_without_right_entry_aims();
    test_late_release_without_move_commits();
    test_swipe_before_deadline_survives_slow_pump();
    test_gesture_trigger_is_six_dp();
    test_density_change_mid_gesture_keeps_threshold();
    test_slow_crossing_before_deadline_commits();
    test_move_stamped_after_deadline_is_autocast();
    test_move_after_deadline_is_not_drag();
    test_late_pump_deadline_on_release();
    test_drag_commits_once_and_confirms();
    test_drag_release_on_hud_cancels();
    test_drag_hud_release_queues_cancel();
    test_recycled_id_forgets_without_click();
    test_second_finger_is_swallowed();
    test_cancel_forgets_without_click();
    test_rebuilt_page_never_clicks();
    test_foreign_context_is_native();
    printf("direct_touch_command: ok\n");
    return 0;
}

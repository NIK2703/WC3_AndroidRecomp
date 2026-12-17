#include "wc3_debug.h"
#include "direct_touch.h"
#include "direct_touch_names.h"

#include <math.h>
#include <string.h>

#if WC3_DEBUG && WC3_DEBUG_INPUT
#include <android/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define DT_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "Wc3DirectTouch", __VA_ARGS__)

/*
 * Debug-only touch trace.  logcat is a ring buffer and the controls logger
 * runs on the input thread; this file survives a long menu/map session and
 * records the raw DOWN/UP plus every semantic event, so a tap that produces
 * no HLE event can still be seen.  Only opened when WC3_DATA_DIR is set.
 */
static FILE *g_touch_log;
static int g_touch_log_failed;
/* The input thread starts before wc3_app_boot_start() publishes
 * WC3_DATA_DIR, so a menu touch can arrive first.  Do not latch a
 * pthread_once on that missing variable: retry until boot sets it.  The
 * lock covers file I/O only and is never held across a guest call. */
static pthread_mutex_t g_touch_log_lock = PTHREAD_MUTEX_INITIALIZER;

static void touch_ensure_log_locked(void)
{
    const char *dir;
    char path[1024];

    if (g_touch_log || g_touch_log_failed) return;
    dir = getenv("WC3_DATA_DIR");
    if (!dir || !*dir) return;
    snprintf(path, sizeof(path), "%s/touch_trace.txt", dir);
    g_touch_log = fopen(path, "w");
    if (!g_touch_log) {
        g_touch_log_failed = 1;
        return;
    }
    setvbuf(g_touch_log, NULL, _IOLBF, 0);
    fprintf(g_touch_log, "[touch] trace start\n");
}

static uint64_t touch_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u +
           (uint64_t)(ts.tv_nsec / 1000000);
}

void wc3_direct_touch_debug_log(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&g_touch_log_lock);
    touch_ensure_log_locked();
    if (g_touch_log) {
        va_start(ap, fmt);
        fprintf(g_touch_log, "[touch] t=%llu ",
                (unsigned long long)touch_now_ms());
        vfprintf(g_touch_log, fmt, ap);
        fputc('\n', g_touch_log);
        va_end(ap);
    }
    pthread_mutex_unlock(&g_touch_log_lock);
}

#define TOUCH_LOG(...) wc3_direct_touch_debug_log(__VA_ARGS__)

static const char *dt_route_name(uint32_t route)
{
    return wc3_dt_route_name(route);
}

static const char *dt_kind_name(uint32_t kind)
{
    return wc3_dt_kind_name(kind);
}

static const char *dt_mode_name(uint8_t mode)
{
    switch (mode) {
    case WC3_DIRECT_TOUCH_FIELD_PENDING: return "PENDING";
    case WC3_DIRECT_TOUCH_FIELD_CAMERA: return "CAMERA";
    case WC3_DIRECT_TOUCH_FIELD_SELECT: return "SELECT";
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_SCROLL: return "CAMERA_SCROLL";
    default: return "?";
    }
}

static const char *dt_role_name(uint8_t role)
{
    switch (role) {
    case WC3_DT_CONTACT_UNASSIGNED: return "UNASSIGNED";
    case WC3_DT_CONTACT_ACTION: return "ACTION";
    case WC3_DT_CONTACT_CAMERA: return "CAMERA";
    case WC3_DT_CONTACT_IGNORED: return "IGNORED";
    case WC3_DT_CONTACT_CAMERA_SCROLL: return "CAMERA_SCROLL";
    default: return "?";
    }
}
#else
#define DT_LOG(...) ((void)0)
#define TOUCH_LOG(...) ((void)0)
#endif

static float clamp01(float value)
{
    if (!(value > 0.0f)) return 0.0f;
    if (value > 1.0f) return 1.0f;
    return value;
}

/* Surface pixels to the normalised coordinates carried by the IPC event.
 * The same conversion is used by the event and the debug trace. */
static float normalized_x(const Wc3DirectTouch *dt, float x)
{
    return clamp01(dt->width > 0.0f ? x / dt->width : 0.0f);
}

static float normalized_y(const Wc3DirectTouch *dt, float y)
{
    return clamp01(dt->height > 0.0f ? y / dt->height : 0.0f);
}

static void emit_event(Wc3DirectTouch *dt, Wc3DirectTouchKind kind,
                       int pointer_id, float x, float y, uint64_t now_ms,
                       uint32_t route, uint32_t owner_role,
                       uint32_t gesture_id, float pinch)
{
    if (!dt->sink) return;
    Wc3DirectTouchEvent event;
    memset(&event, 0, sizeof(event));
    event.kind = (uint32_t)kind;
    event.pointer_id = (uint32_t)pointer_id;
    event.x = normalized_x(dt, x);
    event.y = normalized_y(dt, y);
    event.time_ms = now_ms;
    event.route = route;
    event.gesture_id = gesture_id;
    event.owner_role = owner_role;
    event.pinch = pinch;
    DT_LOG("emit kind=%s(%u) ptr=%d px=%.1f,%.1f n=%.4f,%.4f "
           "route=%s role=%u gid=%u pinch=%.4f t=%llu",
           dt_kind_name((uint32_t)kind), (unsigned)kind, pointer_id, x, y,
           event.x, event.y, dt_route_name(route), owner_role, gesture_id,
           pinch, (unsigned long long)now_ms);
    /* Keep the file focused on contacts; the HLE trace already records the
     * move stream, and a camera drag can otherwise produce thousands of
     * lines. */
    if (kind != WC3_DIRECT_TOUCH_POINTER_MOVE) {
        TOUCH_LOG("emit kind=%s(%u) ptr=%d px=%.1f,%.1f n=%.4f,%.4f "
                  "route=%s role=%u gid=%u pinch=%.4f event_t=%llu",
                  dt_kind_name((uint32_t)kind), (unsigned)kind, pointer_id,
                  x, y, event.x, event.y, dt_route_name(route), owner_role,
                  gesture_id, pinch, (unsigned long long)now_ms);
    }
    dt->sink(&event, dt->user);
}

/* Emit from a classified pointer.  Hover is forced to ACTION even before the
 * contact has a role; every other semantic event follows the pointer's role. */
static void emit_pointer_event(Wc3DirectTouch *dt, Wc3DirectTouchKind kind,
                               const Wc3DirectTouchPointer *p, float x,
                               float y, uint64_t now_ms)
{
    const int is_camera = p->role == WC3_DT_CONTACT_CAMERA;
    emit_event(dt, kind, p->pointer_id, x, y, now_ms, p->route,
               is_camera ? WC3_DT_OWNER_CAMERA : WC3_DT_OWNER_ACTION,
               is_camera ? p->gesture_id : 0u, 0.0f);
}

static void emit_action_hover(Wc3DirectTouch *dt,
                              const Wc3DirectTouchPointer *p,
                              float x, float y, uint64_t now_ms)
{
    emit_event(dt, WC3_DIRECT_TOUCH_FIELD_HOVER, p->pointer_id, x, y, now_ms,
               p->route, WC3_DT_OWNER_ACTION, 0u, 0.0f);
}

static float distance_sq(float ax, float ay, float bx, float by)
{
    const float dx = ax - bx;
    const float dy = ay - by;
    return dx * dx + dy * dy;
}

static float drag_threshold_sq(const Wc3DirectTouchPointer *pointer)
{
    const float threshold = pointer->drag_threshold_px > 0.0f
        ? pointer->drag_threshold_px : 1.0f;
    return threshold * threshold;
}

static int drag_exceeded(const Wc3DirectTouchPointer *pointer, float x,
                         float y, float ox, float oy)
{
    return distance_sq(x, y, ox, oy) > drag_threshold_sq(pointer);
}

/* The one place that turns the configured long-press timeout into an
 * absolute deadline.  The timer and the release path both use it, so they
 * cannot disagree at the boundary. */
static uint64_t hold_deadline_ms(const Wc3DirectTouch *dt,
                                 const Wc3DirectTouchPointer *pointer)
{
    const uint64_t timeout = dt->long_press_ms > 0
        ? (uint64_t)dt->long_press_ms : 0u;
    const uint64_t deadline = pointer->down_ms + timeout;
    return deadline < pointer->down_ms ? UINT64_MAX : deadline;
}

static int hold_timer_eligible(const Wc3DirectTouchPointer *pointer)
{
    return pointer->route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
           !pointer->long_fired &&
           pointer->mode == WC3_DIRECT_TOUCH_FIELD_PENDING &&
           pointer->role != WC3_DT_CONTACT_CAMERA &&
           pointer->role != WC3_DT_CONTACT_IGNORED;
}

static void fire_haptic(Wc3DirectTouch *dt)
{
    if (dt->haptic && dt->haptic_effect > 0)
        dt->haptic(dt->haptic_effect, dt->haptic_user);
}

/* Only a field pointer can become a native selection press.  The deadline is
 * checked in both tick() and move(): a batch can deliver a MOVE after the
 * deadline but before the next tick, and that move must become a selection
 * move, not a camera swipe. */
static int hold_due(const Wc3DirectTouch *dt,
                    const Wc3DirectTouchPointer *pointer, uint64_t now_ms)
{
    if (!hold_timer_eligible(pointer)) return 0;
    return now_ms >= hold_deadline_ms(dt, pointer);
}

/* One contact at a time may own the native left-button selection.  While a
 * FIELD contact is in SELECT (selection rectangle, deferred order or target
 * gesture), every new contact is routed to the cursor-free camera pan: two
 * SELECT owners would race the same native press/release pair and leave one
 * rectangle latched after the other takes over. */
static int field_selection_owned_by_other(
    const Wc3DirectTouch *dt, const Wc3DirectTouchPointer *except)
{
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        const Wc3DirectTouchPointer *p = &dt->pointers[i];
        if (!p->active || p == except) continue;
        if (p->route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
            p->mode == WC3_DIRECT_TOUCH_FIELD_SELECT) {
            return 1;
        }
    }
    return 0;
}

static void claim_camera(Wc3DirectTouch *dt, Wc3DirectTouchPointer *pointer,
                         float x, float y, uint64_t now_ms);

static void arm_hold(Wc3DirectTouch *dt, Wc3DirectTouchPointer *pointer,
                     float x, float y, uint64_t now_ms)
{
    if (field_selection_owned_by_other(dt, pointer)) {
        DT_LOG("hold ptr=%d -> CAMERA (selection active)",
               pointer->pointer_id);
        claim_camera(dt, pointer, x, y, now_ms);
        return;
    }
    pointer->long_fired = 1;
    pointer->mode = WC3_DIRECT_TOUCH_FIELD_SELECT;
    pointer->role = WC3_DT_CONTACT_ACTION;
    pointer->camera_claim = 0;
    pointer->hold_x = x;
    pointer->hold_y = y;
    pointer->drag_started = 0;
    /* The legacy engine plays gestureLongPressHaptic exactly when the
     * long-press timer expires, before any drag. */
    fire_haptic(dt);
    /* Emit the BEGIN at the configured deadline.  The executor normally
     * posts WM_LBUTTONDOWN and keeps it down; for a controlled selection in
     * the field it may defer that press and turn a stationary release into a
     * smart order or attack-move.  The recognizer itself owns no native
     * button: a move beyond drag_threshold_px from the hold point emits
     * DRAG_BEGIN, which tells the executor to start the native selection
     * rectangle. */
    DT_LOG("hold ptr=%d -> SELECT_BEGIN", pointer->pointer_id);
    TOUCH_LOG("hold ptr=%d -> SELECT_BEGIN n=%.4f,%.4f event_t=%llu",
              pointer->pointer_id,
              normalized_x(dt, x),
              normalized_y(dt, y),
              (unsigned long long)now_ms);
    /* The action finger owns the cursor: hover first so a target-mode click
     * resolves against this contact's point.  The service keeps the click in
     * a later pump. */
    emit_action_hover(dt, pointer, x, y, now_ms);
    emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN, pointer,
                       x, y, now_ms);
    /* Any other contact already down must never arm a second selection at
     * its own deadline.  Hand it to the camera pan now; a selection may hold
     * the left button while the camera moves the view. */
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        Wc3DirectTouchPointer *other = &dt->pointers[i];
        if (other == pointer || !other->active) continue;
        if (other->route != WC3_DIRECT_TOUCH_ROUTE_FIELD) continue;
        if (other->mode != WC3_DIRECT_TOUCH_FIELD_PENDING) continue;
        if (other->role == WC3_DT_CONTACT_CAMERA ||
            other->role == WC3_DT_CONTACT_IGNORED) {
            continue;
        }
        DT_LOG("hold ptr=%d demotes ptr=%d PENDING -> CAMERA",
               pointer->pointer_id, other->pointer_id);
        claim_camera(dt, other, other->last_x, other->last_y, now_ms);
    }
}

/* Claim the camera role for a FIELD contact that crossed the drag threshold.
 * No hover is emitted: the camera drives the native drag manager directly
 * and must not move the shared virtual cursor. */
static void claim_camera(Wc3DirectTouch *dt, Wc3DirectTouchPointer *pointer,
                         float x, float y, uint64_t now_ms)
{
    pointer->role = WC3_DT_CONTACT_CAMERA;
    pointer->camera_claim = 0;
    pointer->mode = WC3_DIRECT_TOUCH_FIELD_CAMERA;
    uint32_t gid = ++dt->g_camera_seq;
    if (gid == 0) gid = ++dt->g_camera_seq;
    pointer->gesture_id = gid;
    DT_LOG("move ptr=%d PENDING -> CAMERA gid=%u", pointer->pointer_id,
           pointer->gesture_id);
    emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN, pointer,
                       x, y, now_ms);
}

static int dt_pointer_active(const Wc3DirectTouchPointer *pointer)
{
    return pointer && pointer->active;
}

static int active_count(const Wc3DirectTouch *dt)
{
    int count = 0;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        if (dt_pointer_active(&dt->pointers[i])) count++;
    }
    return count;
}

static Wc3DirectTouchPointer *find_pointer(Wc3DirectTouch *dt, int pointer_id)
{
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (dt_pointer_active(pointer) && pointer->pointer_id == pointer_id) {
            return pointer;
        }
    }
    return NULL;
}

static Wc3DirectTouchPointer *alloc_pointer(Wc3DirectTouch *dt)
{
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (!dt_pointer_active(pointer)) {
            /* A released slot keeps stale gesture flags.  Clear it before the
             * new contact fills the fields it owns; a leftover long_fired or
             * gesture_id would make the next contact ineligible for pairing. */
            memset(pointer, 0, sizeof(*pointer));
            return pointer;
        }
    }
    return NULL;
}

/* Default threshold used only by the legacy Sd2 key-pulse fallback.  The
 * direct-camera path ignores step_px and hold_step_px and publishes every
 * centroid. */
#define DT_CAMERA_SCROLL_DEFAULT_STEP 30.0f
#define DT_CAMERA_SCROLL_DEFAULT_WINDOW_MS 300u
/* Two-finger camera intent.  The pair starts undecided; the first sample
 * with strong enough evidence commits it.  A move is centroid travel with a
 * steady span, a pinch is span travel with a steady centroid.  Distances are
 * authored in dp and converted with the density captured at pair BEGIN, so
 * the gesture keeps the same physical size on every screen:
 *
 *   MODE_DP         sample deadband; below it the sample is finger jitter
 *   MOVE_DOMINANCE  centroid travel must beat span change by this factor to
 *                   commit a move without waiting for the second contact
 *   PINCH_MIN_DP    smallest span change that can be a pinch (8 dp is about
 *                   20 px at 395 dpi)
 *   PINCH_RATIO     ... or this fraction of the grip span, for wide grips
 *   PINCH_DOMINANCE span change must beat centroid travel by this factor, so
 *                   fingers that slide relative during a pan still pan
 *   PINCH_CONFIRM_MS  how long an anchored-finger pinch (only one contact
 *                   moves) may wait before the span evidence is trusted; it
 *                   matches the move window so a slow leading finger of a
 *                   pan has time to reveal the second contact
 *   MOVE_TIMEOUT_MS   last-resort decision window for an ambiguous pair
 *   PINCH_RATIO_STEP  smallest ratio change worth a queued event; below it
 *                   the height step is sub-pixel
 */
#define DT_CAMERA_SCROLL_MODE_DP 1.0f
#define DT_CAMERA_SCROLL_MOVE_DOMINANCE 1.2f
#define DT_CAMERA_SCROLL_PINCH_MIN_DP 8.0f
#define DT_CAMERA_SCROLL_PINCH_RATIO 0.08f
#define DT_CAMERA_SCROLL_PINCH_DOMINANCE 1.5f
#define DT_CAMERA_SCROLL_PINCH_CONFIRM_MS 120u
#define DT_CAMERA_SCROLL_MOVE_TIMEOUT_MS 120u
#define DT_CAMERA_SCROLL_PINCH_RATIO_STEP 0.002f

static float camera_scroll_pair_max_px(const Wc3DirectTouch *dt)
{
    if (dt->camera_scroll.pair_max_px > 0.0f)
        return dt->camera_scroll.pair_max_px;

    const float short_side = dt->width < dt->height ? dt->width : dt->height;
    /* Device testing puts a comfortable two-finger camera grip at roughly
     * 25-30% of the short side.  The old 20% radius rejected those contacts
     * before the pair could form, so keep a margin above the observed grip
     * while still leaving clearly widespread two-finger pans unpaired. */
    float max_px = short_side * 0.35f;
    if (max_px < 64.0f) max_px = 64.0f;
    return max_px;
}

/* Direct mode accepts camera pairs up to twice the tilt radius.  The extra
 * room lets a pinch start with a wide grip; the pair still starts undecided,
 * so a wide two-finger pan is not forced into a zoom. */
static float camera_scroll_pair_pinch_max_px(const Wc3DirectTouch *dt)
{
    return camera_scroll_pair_max_px(dt) * 2.0f;
}

static uint32_t camera_scroll_pair_window_ms(const Wc3DirectTouch *dt)
{
    return dt->camera_scroll.pair_window_ms != 0
        ? dt->camera_scroll.pair_window_ms
        : DT_CAMERA_SCROLL_DEFAULT_WINDOW_MS;
}

/* dp -> surface px with the density captured at pair BEGIN.  A live display
 * density change therefore cannot move a threshold under an active gesture.
 * The 1 px floor keeps a degenerate density from collapsing the threshold. */
static float camera_scroll_dp_px(const Wc3DirectTouch *dt, float dp)
{
    float density = dt->camera_scroll_density;
    if (!(density >= 0.5f && density <= 8.0f)) density = 1.0f;
    const float px = dp * density;
    return px > 1.0f ? px : 1.0f;
}

/* Smallest span change that can mean a pinch for this grip.  The dp floor
 * rejects finger jitter and the relative slip of a two-finger pan; the ratio
 * term keeps a wide grip from zooming on the same absolute slip. */
static float camera_scroll_pinch_min_px(const Wc3DirectTouch *dt)
{
    const float scaled = dt->camera_scroll_start_span *
                         DT_CAMERA_SCROLL_PINCH_RATIO;
    const float floor_px = camera_scroll_dp_px(
        dt, DT_CAMERA_SCROLL_PINCH_MIN_DP);
    return scaled > floor_px ? scaled : floor_px;
}

/*
 * Legacy Sd2 key-pulse path.  It stays selectable through
 * Wc3DirectTouch.camera_scroll_direct = 0 so the step gesture remains a
 * fallback until the guest-side adjuster is proven on a device.  The direct
 * path below does not use any of this state.
 */
enum {
    DT_CAMERA_AXIS_VERTICAL = 0,
    DT_CAMERA_AXIS_HORIZONTAL = 1
};

enum {
    DT_CAMERA_DIR_UP = 0,
    DT_CAMERA_DIR_DOWN = 1,
    DT_CAMERA_DIR_LEFT = 2,
    DT_CAMERA_DIR_RIGHT = 3
};

static int camera_scroll_keycode(const Wc3DirectTouch *dt, int dir)
{
    switch (dir) {
    case DT_CAMERA_DIR_UP: return dt->camera_scroll.up_keycode;
    case DT_CAMERA_DIR_DOWN: return dt->camera_scroll.down_keycode;
    case DT_CAMERA_DIR_LEFT: return dt->camera_scroll.left_keycode;
    case DT_CAMERA_DIR_RIGHT: return dt->camera_scroll.right_keycode;
    default: return 0;
    }
}

static void camera_scroll_emit_key(Wc3DirectTouch *dt, int keycode, int down)
{
    if (keycode <= 0 || !dt->camera_key) return;
    DT_LOG("camera-scroll-key keycode=%d down=%d", keycode, down);
    TOUCH_LOG("camera-scroll-key keycode=%d down=%d", keycode, down);
    dt->camera_key(keycode, down, dt->camera_key_user);
}

/* Change one axis to dir, releasing the old direction first.  dir < 0
 * releases the axis.  A missing binding still updates the logical direction
 * so a later reversal cannot leave the previous key latched. */
static void camera_scroll_change_dir(Wc3DirectTouch *dt, int axis, int dir)
{
    int old_dir = dt->camera_scroll_held_dir[axis];
    if (old_dir == dir) return;

    if (old_dir >= 0) {
        const int old_key = camera_scroll_keycode(dt, old_dir);
        dt->camera_scroll_held_dir[axis] = -1;
        camera_scroll_emit_key(dt, old_key, 0);
    }
    if (dir >= 0) {
        dt->camera_scroll_held_dir[axis] = dir;
        camera_scroll_emit_key(dt, camera_scroll_keycode(dt, dir), 1);
    }
}

/* A non-hold scroll axis is a sequence of discrete presses: the guest sees
 * a fresh key-down for every threshold step.  A latched key-down only
 * produces the first camera notch on the device. */
static void camera_scroll_pulse(Wc3DirectTouch *dt, int axis, int dir)
{
    camera_scroll_change_dir(dt, axis, dir);
    camera_scroll_change_dir(dt, axis, -1);
}

static void camera_scroll_emit(Wc3DirectTouch *dt, Wc3DirectTouchKind kind,
                               float x, float y, float pinch,
                               uint64_t now_ms)
{
    if (!dt->sink || !dt->camera_scroll_gesture_id) return;
    emit_event(dt, kind, dt->camera_scroll_a, x, y, now_ms,
               WC3_DIRECT_TOUCH_ROUTE_FIELD,
               WC3_DT_OWNER_CAMERA_SCROLL,
               dt->camera_scroll_gesture_id, pinch);
    dt->camera_scroll_last_x = x;
    dt->camera_scroll_last_y = y;
    if (pinch > 0.0f) dt->camera_scroll_last_pinch = pinch;
}

/* Span the pair had at BEGIN over the current span.  A spread grip returns
 * < 1, a closing grip > 1.  An unusable span yields 0, which the guest reads
 * as "no pinch sample". */
static float camera_scroll_pinch_ratio(const Wc3DirectTouch *dt, float span)
{
    const float start = dt->camera_scroll_start_span;
    if (!(start > 0.5f) || !(span > 0.5f)) return 0.0f;
    return start / span;
}

static int camera_scroll_pointer_eligible(const Wc3DirectTouch *dt,
                                          const Wc3DirectTouchPointer *pointer,
                                          uint64_t now_ms)
{
    return pointer->route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
           pointer->mode == WC3_DIRECT_TOUCH_FIELD_PENDING &&
           pointer->role == WC3_DT_CONTACT_UNASSIGNED &&
           pointer->camera_claim &&
           !pointer->long_fired &&
           now_ms < hold_deadline_ms(dt, pointer) &&
           !drag_exceeded(pointer, pointer->last_x, pointer->last_y,
                          pointer->down_x, pointer->down_y);
}

/* End the pair with one final centroid.  The remaining half stays inert until
 * its own UP so it cannot become a tap, camera pan, or selection. */
static void camera_scroll_end(Wc3DirectTouch *dt, uint64_t now_ms)
{
    if (!dt->camera_scroll_active) return;
    const int a = dt->camera_scroll_a;
    const int b = dt->camera_scroll_b;
    (void)a;
    (void)b;
    if (dt->camera_scroll_direct) {
        camera_scroll_emit(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_END,
                           dt->camera_scroll_last_x,
                           dt->camera_scroll_last_y,
                           dt->camera_scroll_last_pinch, now_ms);
    } else {
        camera_scroll_change_dir(dt, DT_CAMERA_AXIS_VERTICAL, -1);
        camera_scroll_change_dir(dt, DT_CAMERA_AXIS_HORIZONTAL, -1);
    }
    dt->camera_scroll_active = 0;
    dt->camera_scroll_a = -1;
    dt->camera_scroll_b = -1;
    dt->camera_scroll_gesture_id = 0;
    dt->camera_scroll_step_x = 0.0f;
    dt->camera_scroll_step_y = 0.0f;
    dt->camera_scroll_start_span = 0.0f;
    dt->camera_scroll_last_span = 0.0f;
    dt->camera_scroll_last_pinch = 0.0f;
    dt->camera_scroll_mode = WC3_DT_CAMERA_SCROLL_MODE_UNDECIDED;
    dt->camera_scroll_anchor_a_x = 0.0f;
    dt->camera_scroll_anchor_a_y = 0.0f;
    dt->camera_scroll_anchor_b_x = 0.0f;
    dt->camera_scroll_anchor_b_y = 0.0f;
    dt->camera_scroll_moved_mask = 0u;
    dt->camera_scroll_motion_seen = 0u;
    dt->camera_scroll_motion_ms = 0u;
    dt->camera_scroll_density = 0.0f;
    dt->camera_scroll_held_dir[DT_CAMERA_AXIS_VERTICAL] = -1;
    dt->camera_scroll_held_dir[DT_CAMERA_AXIS_HORIZONTAL] = -1;
    DT_LOG("camera-scroll-end ptr=%d,%d t=%llu direct=%d", a, b,
           (unsigned long long)now_ms, dt->camera_scroll_direct);
    TOUCH_LOG("camera-scroll-end ptr=%d,%d t=%llu direct=%d", a, b,
              (unsigned long long)now_ms, dt->camera_scroll_direct);
}

/* Both camera paths need the same two-finger centroid.  A lost half ends the
 * pair through the one release path, so neither path can leave the other
 * pointer inert in a different way.  The span feeds the pinch ratio: it is
 * the distance between the two live contacts, not their travel. */
static int camera_scroll_centroid(Wc3DirectTouch *dt, uint64_t now_ms,
                                  float *cx_out, float *cy_out,
                                  float *span_out)
{
    Wc3DirectTouchPointer *a = find_pointer(dt, dt->camera_scroll_a);
    Wc3DirectTouchPointer *b = find_pointer(dt, dt->camera_scroll_b);
    if (!a || !b) {
        camera_scroll_end(dt, now_ms);
        return 0;
    }
    *cx_out = (a->last_x + b->last_x) * 0.5f;
    *cy_out = (a->last_y + b->last_y) * 0.5f;
    *span_out = sqrtf(distance_sq(a->last_x, a->last_y,
                                  b->last_x, b->last_y));
    return 1;
}

static int camera_scroll_owns_pointer(const Wc3DirectTouch *dt,
                                      int pointer_id)
{
    return dt->camera_scroll_active &&
           (pointer_id == dt->camera_scroll_a ||
            pointer_id == dt->camera_scroll_b);
}

/* Fix the gesture intent.  Once committed the other input is ignored for the
 * rest of the gesture, so a move pair cannot drift into a pinch and a pinch
 * cannot drift into a move. */
static void camera_scroll_lock_mode(Wc3DirectTouch *dt, uint8_t mode)
{
    if (dt->camera_scroll_mode == mode) return;
    dt->camera_scroll_mode = mode;
    if (mode == WC3_DT_CAMERA_SCROLL_MODE_MOVE) {
        /* A move gesture never zooms; drop the begin ratio so the release
         * does not carry a stale pinch sample either. */
        dt->camera_scroll_last_pinch = 0.0f;
    }
    DT_LOG("camera-scroll-lock ptr=%d,%d mode=%u span=%.1f",
           dt->camera_scroll_a, dt->camera_scroll_b, (unsigned)mode,
           dt->camera_scroll_last_span);
}

/* Publish the centroid and pinch ratio on every MOVE.  The guest-side
 * executor coalesces the queued points per pump and turns the net travel into
 * camera-field deltas; there is no threshold, key pulse, or hold state in
 * this path.  The pair commits to one intent on its first unambiguous
 * sample: a move pair publishes centroid travel with no pinch sample, a pinch
 * pair publishes its frozen origin with only the span ratio.  The lock
 * compares centroid travel with span change, and a pinch must additionally
 * cross a grip-scaled span threshold, so a pan whose fingers slide relative
 * to each other cannot turn into a zoom. */
static void camera_scroll_process_direct(Wc3DirectTouch *dt, uint64_t now_ms)
{
    float cx = 0.0f;
    float cy = 0.0f;
    float span = 0.0f;
    if (!camera_scroll_centroid(dt, now_ms, &cx, &cy, &span)) return;

    if (dt->camera_scroll_mode == WC3_DT_CAMERA_SCROLL_MODE_UNDECIDED) {
        const float mode_px = camera_scroll_dp_px(
            dt, DT_CAMERA_SCROLL_MODE_DP);
        Wc3DirectTouchPointer *a = find_pointer(dt, dt->camera_scroll_a);
        Wc3DirectTouchPointer *b = find_pointer(dt, dt->camera_scroll_b);
        if (a && distance_sq(a->last_x, a->last_y,
                             dt->camera_scroll_anchor_a_x,
                             dt->camera_scroll_anchor_a_y) >=
                 mode_px * mode_px) {
            dt->camera_scroll_moved_mask |= 1u;
        }
        if (b && distance_sq(b->last_x, b->last_y,
                             dt->camera_scroll_anchor_b_x,
                             dt->camera_scroll_anchor_b_y) >=
                 mode_px * mode_px) {
            dt->camera_scroll_moved_mask |= 2u;
        }

        const float move_x = cx - dt->camera_scroll_origin_x;
        const float move_y = cy - dt->camera_scroll_origin_y;
        const float move_px = sqrtf(move_x * move_x + move_y * move_y);
        const float span_px = fabsf(span - dt->camera_scroll_start_span);
        /* Publish nothing until the pair commits, so the first sample cannot
         * leak into the gesture it did not choose. */
        if (move_px < mode_px && span_px < mode_px) {
            return;
        }
        if (!dt->camera_scroll_motion_seen) {
            dt->camera_scroll_motion_seen = 1;
            dt->camera_scroll_motion_ms = now_ms;
        }

        /* A pan whose fingers start asynchronously changes the span too: the
         * leading finger travels first, so the pair momentarily closes (or
         * opens) while both contacts still move in the same axial direction.
         * Measure each contact's travel along the BEGIN pair axis; a real
         * pinch is the only case where those two projections have opposite
         * signs.  Same-direction travel is a pan and must not zoom, however
         * large the transient span change is.  An anchored-finger pinch has
         * only one contact beyond the deadband and stays on the timed path. */
        const float axis_x = dt->camera_scroll_anchor_b_x -
                             dt->camera_scroll_anchor_a_x;
        const float axis_y = dt->camera_scroll_anchor_b_y -
                             dt->camera_scroll_anchor_a_y;
        const float axis_len_sq = axis_x * axis_x + axis_y * axis_y;
        int axial_opposed = 0;
        if (a && b && dt->camera_scroll_moved_mask == 3u &&
            axis_len_sq > 0.25f) {
            const float inv_len = 1.0f / sqrtf(axis_len_sq);
            const float a_axial =
                ((a->last_x - dt->camera_scroll_anchor_a_x) * axis_x +
                 (a->last_y - dt->camera_scroll_anchor_a_y) * axis_y) *
                inv_len;
            const float b_axial =
                ((b->last_x - dt->camera_scroll_anchor_b_x) * axis_x +
                 (b->last_y - dt->camera_scroll_anchor_b_y) * axis_y) *
                inv_len;
            axial_opposed = a_axial * b_axial < 0.0f;
        }
        const int same_direction =
            dt->camera_scroll_moved_mask == 3u && !axial_opposed;

        const float pinch_min = camera_scroll_pinch_min_px(dt);
        const int span_evident = span_px >= pinch_min;
        const int span_dominant = span_px >
            move_px * DT_CAMERA_SCROLL_PINCH_DOMINANCE;
        const uint64_t elapsed = now_ms - dt->camera_scroll_motion_ms;
        if (span_evident && span_dominant && !same_direction) {
            /* Fingers that move toward or away from each other commit at
             * once.  A pinch with one anchored finger waits for the
             * confirmation window so a single longitudinal pointer update
             * cannot lock it. */
            if (axial_opposed ||
                elapsed >= DT_CAMERA_SCROLL_PINCH_CONFIRM_MS) {
                camera_scroll_lock_mode(dt,
                                        WC3_DT_CAMERA_SCROLL_MODE_PINCH);
            } else {
                return;
            }
        } else if (move_px >
                   span_px * DT_CAMERA_SCROLL_MOVE_DOMINANCE) {
            /* The pair translated clearly more than it stretched: a pan,
             * tilt or rotation.  This is the common case and it does not
             * need the second contact to settle. */
            camera_scroll_lock_mode(dt, WC3_DT_CAMERA_SCROLL_MODE_MOVE);
        } else if (elapsed >= DT_CAMERA_SCROLL_MOVE_TIMEOUT_MS) {
            /* A sub-threshold stretch or a pan whose fingers slipped never
             * became a pinch within the window: treat it as the pan it
             * looks like, so the rest of the gesture is not dead. */
            camera_scroll_lock_mode(dt, WC3_DT_CAMERA_SCROLL_MODE_MOVE);
        } else {
            /* Still ambiguous: wait for the other contact or the window. */
            return;
        }
    }

    float pinch = 0.0f;
    if (dt->camera_scroll_mode == WC3_DT_CAMERA_SCROLL_MODE_PINCH) {
        /* Pinch owns the gesture: freeze the centroid at the pair origin so
         * the same fingers cannot tilt or rotate. */
        cx = dt->camera_scroll_origin_x;
        cy = dt->camera_scroll_origin_y;
        pinch = camera_scroll_pinch_ratio(dt, span);
    }

    const int moved = fabsf(cx - dt->camera_scroll_last_x) > 0.01f ||
                      fabsf(cy - dt->camera_scroll_last_y) > 0.01f;
    const int pinched = pinch > 0.0f &&
                        fabsf(pinch - dt->camera_scroll_last_pinch) >
                            DT_CAMERA_SCROLL_PINCH_RATIO_STEP;
    if (!moved && !pinched) return;

    dt->camera_scroll_last_span = span;
    camera_scroll_emit(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE, cx, cy, pinch,
                       now_ms);
}

static void camera_scroll_process_legacy(Wc3DirectTouch *dt, uint64_t now_ms)
{
    if (!dt->camera_scroll_active) return;

    float cx = 0.0f;
    float cy = 0.0f;
    float span = 0.0f;
    if (!camera_scroll_centroid(dt, now_ms, &cx, &cy, &span)) return;
    (void)span;
    const float dx = cx - dt->camera_scroll_origin_x;
    const float dy = cy - dt->camera_scroll_origin_y;

    float step = dt->camera_scroll.step_px;
    if (!(step > 0.0f)) step = DT_CAMERA_SCROLL_DEFAULT_STEP;
    float hold_step = dt->camera_scroll.hold_step_px;
    if (!(hold_step > 0.0f)) hold_step = step;

    /* Horizontal rotate.  With scrollHoldH enabled this is a hold gesture:
     * crossing the hold threshold presses the key, returning inside it
     * releases it, and a reversal swaps directions.  Without hold mode it
     * uses the normal scroll threshold and stays latched until reversal/UP. */
    const int hold_horizontal = dt->camera_scroll.hold_horizontal != 0;
    const float hstep = hold_horizontal ? hold_step : step;
    if (hold_horizontal) {
        if (fabsf(dx) < hstep) {
            camera_scroll_change_dir(dt, DT_CAMERA_AXIS_HORIZONTAL, -1);
        } else {
            camera_scroll_change_dir(dt, DT_CAMERA_AXIS_HORIZONTAL,
                                     dx < 0.0f ? DT_CAMERA_DIR_LEFT
                                               : DT_CAMERA_DIR_RIGHT);
        }
    } else {
        const float delta = cx - dt->camera_scroll_step_x;
        if (fabsf(delta) >= hstep) {
            camera_scroll_pulse(dt, DT_CAMERA_AXIS_HORIZONTAL,
                                delta < 0.0f ? DT_CAMERA_DIR_LEFT
                                             : DT_CAMERA_DIR_RIGHT);
            dt->camera_scroll_step_x += delta < 0.0f ? -hstep : hstep;
        }
    }

    /* Vertical tilt.  The authored profile leaves scrollHoldV disabled, so
     * this is the normal scroll axis: every scroll_threshold_px of centroid
     * movement sends one fresh press/release pair.  A profile that enables
     * hold mode gets the same threshold-return release as the horizontal
     * axis. */
    const int hold_vertical = dt->camera_scroll.hold_vertical != 0;
    const float vstep = hold_vertical ? hold_step : step;
    if (hold_vertical) {
        if (fabsf(dy) < vstep) {
            camera_scroll_change_dir(dt, DT_CAMERA_AXIS_VERTICAL, -1);
        } else {
            camera_scroll_change_dir(dt, DT_CAMERA_AXIS_VERTICAL,
                                     dy < 0.0f ? DT_CAMERA_DIR_UP
                                               : DT_CAMERA_DIR_DOWN);
        }
    } else {
        const float delta = cy - dt->camera_scroll_step_y;
        if (fabsf(delta) >= vstep) {
            camera_scroll_pulse(dt, DT_CAMERA_AXIS_VERTICAL,
                                delta < 0.0f ? DT_CAMERA_DIR_UP
                                             : DT_CAMERA_DIR_DOWN);
            dt->camera_scroll_step_y += delta < 0.0f ? -vstep : vstep;
        }
    }
}

static void camera_scroll_process(Wc3DirectTouch *dt, uint64_t now_ms)
{
    if (!dt->camera_scroll_active) return;
    if (dt->camera_scroll_direct)
        camera_scroll_process_direct(dt, now_ms);
    else
        camera_scroll_process_legacy(dt, now_ms);
}

/* Recognize the pair synchronously at the second DOWN.  There is no timer and
 * no deferred first-finger action: if either contact already crossed the
 * drag threshold or reached its long-press deadline, the pair is rejected and
 * the normal FIELD behaviour remains in force.  Non-FIELD or already assigned
 * contacts are ignored rather than counted as a second partner. */
static int camera_scroll_try_begin(Wc3DirectTouch *dt,
                                   Wc3DirectTouchPointer *second,
                                   uint64_t now_ms)
{
    if (!dt->camera_scroll_enabled || dt->camera_scroll_active) return 0;
    if (!second || second->route != WC3_DIRECT_TOUCH_ROUTE_FIELD) return 0;

    /* Count only contacts that can actually become the other half of this
     * pair.  ACTION/PORTRAIT/NATIVE/MINIMAP/CAMERA contacts and FIELD
     * contacts that already moved or reached their hold deadline must not
     * block a valid FIELD pair.  More than one eligible partner is
     * ambiguous, so leave all of them in the normal state machine. */
    Wc3DirectTouchPointer *first = NULL;
    int eligible = 0;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        Wc3DirectTouchPointer *p = &dt->pointers[i];
        if (!dt_pointer_active(p) || p == second) continue;
        if (!camera_scroll_pointer_eligible(dt, p, now_ms)) continue;
        first = p;
        eligible++;
    }
    if (eligible != 1) {
        DT_LOG("camera-scroll-reject eligible=%d", eligible);
        return 0;
    }
    const int second_ok = camera_scroll_pointer_eligible(dt, second, now_ms);
    if (!second_ok) {
        DT_LOG("camera-scroll-reject second_eligible=0 second_mode=%s "
               "second_claim=%d second_long=%d",
               dt_mode_name(second->mode), second->camera_claim,
               second->long_fired);
        return 0;
    }

    const uint64_t elapsed = now_ms >= first->down_ms
        ? now_ms - first->down_ms : 0u;
    const uint32_t window_ms = camera_scroll_pair_window_ms(dt);
    if (elapsed > window_ms) {
        DT_LOG("camera-scroll-reject window elapsed=%llu window=%u",
               (unsigned long long)elapsed, window_ms);
        return 0;
    }

    const float max_px = camera_scroll_pair_max_px(dt);
    /* Direct mode accepts the wider pinch radius; the legacy key-pulse path
     * keeps the original tilt radius so a wide pair still reaches two-finger
     * pan/selection there. */
    const float limit_px = dt->camera_scroll_direct
        ? camera_scroll_pair_pinch_max_px(dt) : max_px;
    const float pair_dist_sq = distance_sq(first->last_x, first->last_y,
                                           second->down_x, second->down_y);
    const float pair_dist = sqrtf(pair_dist_sq);
    if (pair_dist > limit_px) {
        DT_LOG("camera-scroll-reject distance=%.1f max=%.1f",
               pair_dist, limit_px);
        return 0;
    }

    first->mode = WC3_DIRECT_TOUCH_FIELD_CAMERA_SCROLL;
    first->role = WC3_DT_CONTACT_CAMERA_SCROLL;
    first->camera_claim = 0;
    first->long_fired = 0;
    first->drag_started = 0;
    second->mode = WC3_DIRECT_TOUCH_FIELD_CAMERA_SCROLL;
    second->role = WC3_DT_CONTACT_CAMERA_SCROLL;
    second->camera_claim = 0;
    second->long_fired = 0;
    second->drag_started = 0;

    dt->camera_scroll_active = 1;
    dt->camera_scroll_a = first->pointer_id;
    dt->camera_scroll_b = second->pointer_id;
    dt->camera_scroll_origin_x = (first->last_x + second->down_x) * 0.5f;
    dt->camera_scroll_origin_y = (first->last_y + second->down_y) * 0.5f;
    dt->camera_scroll_last_x = dt->camera_scroll_origin_x;
    dt->camera_scroll_last_y = dt->camera_scroll_origin_y;
    dt->camera_scroll_start_span = pair_dist;
    dt->camera_scroll_last_span = pair_dist;
    dt->camera_scroll_anchor_a_x = first->last_x;
    dt->camera_scroll_anchor_a_y = first->last_y;
    dt->camera_scroll_anchor_b_x = second->last_x;
    dt->camera_scroll_anchor_b_y = second->last_y;
    dt->camera_scroll_moved_mask = 0u;
    dt->camera_scroll_motion_seen = 0u;
    dt->camera_scroll_motion_ms = 0u;
    /* Capture the live density for the dp-authored intent thresholds.  A
     * configuration change cannot move the threshold under this gesture. */
    dt->camera_scroll_density =
        (float)wc3_direct_touch_density_milli() / 1000.0f;
    /* Every formed pair starts undecided.  The first unambiguous motion
     * picks the intent; a wide grip is not forced into a pinch, so a
     * two-finger pan there still pans. */
    dt->camera_scroll_mode = WC3_DT_CAMERA_SCROLL_MODE_UNDECIDED;
    /* The pair starts at ratio 1: the fingers are the reference span, so the
     * eye does not move until the grip actually changes.  The BEGIN event
     * carries no pinch sample; only a move that actually changes the span
     * publishes one. */
    dt->camera_scroll_last_pinch = pair_dist > 0.5f ? 1.0f : 0.0f;
    if (dt->camera_scroll_direct) {
        uint32_t gid = ++dt->g_camera_seq;
        if (gid == 0) gid = ++dt->g_camera_seq;
        dt->camera_scroll_gesture_id = gid;
        first->gesture_id = gid;
        second->gesture_id = gid;
        camera_scroll_emit(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN,
                           dt->camera_scroll_origin_x,
                           dt->camera_scroll_origin_y,
                           0.0f, now_ms);
    } else {
        dt->camera_scroll_step_x = dt->camera_scroll_origin_x;
        dt->camera_scroll_step_y = dt->camera_scroll_origin_y;
        dt->camera_scroll_held_dir[DT_CAMERA_AXIS_VERTICAL] = -1;
        dt->camera_scroll_held_dir[DT_CAMERA_AXIS_HORIZONTAL] = -1;
    }
    DT_LOG("camera-scroll-begin ptr=%d,%d origin=%.1f,%.1f elapsed=%llu "
           "max=%.1f limit=%.1f span=%.1f direct=%d "
           "keys=%d,%d,%d,%d",
           first->pointer_id, second->pointer_id,
           dt->camera_scroll_origin_x, dt->camera_scroll_origin_y,
           (unsigned long long)elapsed, max_px, limit_px,
           pair_dist, dt->camera_scroll_direct,
           dt->camera_scroll.up_keycode, dt->camera_scroll.down_keycode,
           dt->camera_scroll.left_keycode, dt->camera_scroll.right_keycode);
    TOUCH_LOG("camera-scroll-begin ptr=%d,%d origin=%.1f,%.1f elapsed=%llu "
              "max=%.1f limit=%.1f span=%.1f direct=%d",
              first->pointer_id, second->pointer_id,
              dt->camera_scroll_origin_x, dt->camera_scroll_origin_y,
              (unsigned long long)elapsed, max_px, limit_px,
              pair_dist, dt->camera_scroll_direct);
    return 1;
}

static int camera_scroll_has_key(const Wc3DirectTouch *dt)
{
    return dt->camera_scroll.up_keycode > 0 ||
           dt->camera_scroll.down_keycode > 0 ||
           dt->camera_scroll.left_keycode > 0 ||
           dt->camera_scroll.right_keycode > 0;
}

/* The two paths need different prerequisites.  Direct mode is a semantic
 * event producer and only needs a sink; the authored Sd2 keycodes are legacy
 * implementation details and must not disable it.  The key-pulse fallback
 * still needs both the callback and at least one authored binding. */
static void camera_scroll_refresh_enabled(Wc3DirectTouch *dt)
{
    if (!dt->camera_scroll_configured) {
        dt->camera_scroll_enabled = 0;
        return;
    }
    dt->camera_scroll_enabled = dt->camera_scroll_direct
        ? dt->sink != NULL
        : (dt->camera_key != NULL && camera_scroll_has_key(dt));
}

void wc3_direct_touch_set_camera_scroll_direct(Wc3DirectTouch *dt, int direct)
{
    if (!dt) return;
    direct = direct != 0;
    if (dt->camera_scroll_direct == direct) return;
    if (dt->camera_scroll_active) camera_scroll_end(dt, 0);
    dt->camera_scroll_direct = (uint8_t)direct;
    camera_scroll_refresh_enabled(dt);
}

void wc3_direct_touch_set_camera_scroll(
    Wc3DirectTouch *dt, const Wc3DirectTouchCameraScrollConfig *config,
    Wc3DirectTouchKey key, void *user)
{
    if (!dt) return;
    if (dt->camera_scroll_active) camera_scroll_end(dt, 0);
    memset(&dt->camera_scroll, 0, sizeof(dt->camera_scroll));
    if (config) dt->camera_scroll = *config;

    if (!(dt->camera_scroll.step_px > 0.0f))
        dt->camera_scroll.step_px = DT_CAMERA_SCROLL_DEFAULT_STEP;
    if (!(dt->camera_scroll.hold_step_px > 0.0f))
        dt->camera_scroll.hold_step_px = dt->camera_scroll.step_px;
    if (dt->camera_scroll.pair_max_px < 0.0f)
        dt->camera_scroll.pair_max_px = 0.0f;
    if (dt->camera_scroll.pair_window_ms == 0)
        dt->camera_scroll.pair_window_ms = DT_CAMERA_SCROLL_DEFAULT_WINDOW_MS;

    dt->camera_key = key;
    dt->camera_key_user = user;
    dt->camera_scroll_configured = config != NULL;
    camera_scroll_refresh_enabled(dt);
    dt->camera_scroll_active = 0;
    dt->camera_scroll_a = -1;
    dt->camera_scroll_b = -1;
    dt->camera_scroll_gesture_id = 0;
    dt->camera_scroll_last_x = 0.0f;
    dt->camera_scroll_last_y = 0.0f;
    dt->camera_scroll_step_x = 0.0f;
    dt->camera_scroll_step_y = 0.0f;
    dt->camera_scroll_held_dir[DT_CAMERA_AXIS_VERTICAL] = -1;
    dt->camera_scroll_held_dir[DT_CAMERA_AXIS_HORIZONTAL] = -1;
}

void wc3_direct_touch_init(Wc3DirectTouch *dt, float width, float height,
                           float drag_threshold_px, int long_press_ms,
                           Wc3DirectTouchSink sink, void *user)
{
    if (!dt) return;
    memset(dt, 0, sizeof(*dt));
    dt->width = width;
    dt->height = height;
    dt->drag_threshold_px = drag_threshold_px > 0.0f
        ? drag_threshold_px : 1.0f;
    dt->long_press_ms = long_press_ms;
    dt->sink = sink;
    dt->user = user;
    dt->camera_scroll_direct = 1;
    dt->camera_scroll_a = -1;
    dt->camera_scroll_b = -1;
}

void wc3_direct_touch_set_drag_threshold_px(Wc3DirectTouch *dt, float px)
{
    if (!dt) return;
    dt->drag_threshold_px = px > 0.0f ? px : 1.0f;
}

void wc3_direct_touch_set_haptic(Wc3DirectTouch *dt,
                                 Wc3DirectTouchHaptic haptic, void *user,
                                 int effect)
{
    if (!dt) return;
    dt->haptic = haptic;
    dt->haptic_user = user;
    dt->haptic_effect = effect;
}

void wc3_direct_touch_set_sink(Wc3DirectTouch *dt, Wc3DirectTouchSink sink,
                               void *user)
{
    if (!dt) return;
    dt->sink = sink;
    dt->user = user;
    camera_scroll_refresh_enabled(dt);
}

void wc3_direct_touch_set_size(Wc3DirectTouch *dt, float width, float height)
{
    if (!dt) return;
    if (dt->camera_scroll_active &&
        (dt->width != width || dt->height != height)) {
        /* Centroid travel is in old surface pixels.  End the pair before the
         * surface changes so the guest can apply the final centroid and
         * restore rotation against the old size. */
        camera_scroll_end(dt, 0);
    }
    dt->width = width;
    dt->height = height;
}

void wc3_direct_touch_down_route(Wc3DirectTouch *dt, int pointer_id,
                                 float x, float y, uint64_t now_ms,
                                 uint32_t route)
{
    if (!dt) return;

    DT_LOG("down ptr=%d px=%.1f,%.1f route=%s active_before=%d",
           pointer_id, x, y, dt_route_name(route), active_count(dt));
    TOUCH_LOG("down ptr=%d px=%.1f,%.1f n=%.4f,%.4f route=%s "
              "active_before=%d event_t=%llu",
              pointer_id, x, y,
              normalized_x(dt, x),
              normalized_y(dt, y),
              dt_route_name(route), active_count(dt),
              (unsigned long long)now_ms);

    Wc3DirectTouchPointer *pointer = find_pointer(dt, pointer_id);
    if (pointer) {
        /* A duplicate DOWN for the same id starts a new contact.  If it is
         * one half of a live camera-scroll pair, release both held keys
         * before the slot is reused. */
        if (camera_scroll_owns_pointer(dt, pointer_id)) {
            camera_scroll_end(dt, now_ms);
        }
        memset(pointer, 0, sizeof(*pointer));
    } else {
        pointer = alloc_pointer(dt);
    }
    if (!pointer) {
        DT_LOG("down ptr=%d no-free-slot", pointer_id);
        return;
    }

    /* Every FIELD contact is a camera candidate.  A second finger may land
     * while another camera drag is already active: it can still tap or hold,
     * and a quick swipe of its own must join the camera pan.  alloc_pointer()
     * has already proved a free slot, so there is no ignored-contact branch
     * here; active contacts never exceed WC3_DIRECT_TOUCH_MAX_POINTERS. */
    const int can_claim_camera = route == WC3_DIRECT_TOUCH_ROUTE_FIELD;

    pointer->pointer_id = pointer_id;
    pointer->down_x = x;
    pointer->down_y = y;
    pointer->drag_threshold_px = dt->drag_threshold_px;
    pointer->last_x = x;
    pointer->last_y = y;
    pointer->down_ms = now_ms;
    pointer->route = route;
    pointer->active = 1;
    pointer->mode = WC3_DIRECT_TOUCH_FIELD_PENDING;
    pointer->role = can_claim_camera ? WC3_DT_CONTACT_UNASSIGNED
                                     : WC3_DT_CONTACT_ACTION;
    pointer->camera_claim = (uint8_t)can_claim_camera;
    DT_LOG("down-state ptr=%d mode=%s role=%s claim=%d down_ms=%llu",
           pointer_id, dt_mode_name(pointer->mode),
           dt_role_name(pointer->role), pointer->camera_claim,
           (unsigned long long)now_ms);

    /* Pairing happens at this DOWN, before the second contact can publish a
     * hover or arm a long press.  Only a second FIELD contact can form a
     * pair.  The gate counts eligible FIELD partners, not every active
     * pointer: an ACTION cursor, portrait follow or raw NATIVE/MINIMAP
     * contact may be alive at the same time and must not block the pair.
     * A failed gate leaves the contact in the normal FIELD state machine.
     * A live selection owns the left button exclusively: later contacts
     * become single-finger camera pans instead of pairing for scroll keys. */
    const int selection_active =
        route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
        field_selection_owned_by_other(dt, pointer);
    int camera_scroll_paired = 0;
    if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD && !selection_active) {
        camera_scroll_paired = camera_scroll_try_begin(dt, pointer, now_ms);
    }

    if (route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
        /* The portrait is a tracking control, not a long-press gesture.
         * Start the native camera follow as soon as the finger lands on it;
         * the follow stays active until this pointer is released, even when
         * the finger moves outside the portrait. */
        pointer->long_fired = 1;
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_FOLLOW_START, pointer,
                           x, y, now_ms);
    } else if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
               selection_active && !camera_scroll_paired) {
        /* The second finger is always a camera pan while the first finger
         * owns a selection: it must never hover, tap, arm a second SELECT or
         * pair into a two-finger camera-scroll gesture. */
        DT_LOG("down ptr=%d -> CAMERA (selection active)", pointer_id);
        claim_camera(dt, pointer, x, y, now_ms);
    } else if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD && !camera_scroll_paired) {
        /* Publish the contact point before the release.  A target/placement
         * mode resolves its confirmation click against the preview it built
         * on the previous frame; with only the release hover the first tap
         * arrives before that preview has moved, so it is rejected and the
         * second tap confirms.  The service gates this hover on a live
         * target/placement mode, so select-mode and camera contacts do not
         * move the shared cursor.  A camera-scroll pair owns no cursor, so
         * the second half never publishes a hover. */
        emit_action_hover(dt, pointer, x, y, now_ms);
    }
}

void wc3_direct_touch_down(Wc3DirectTouch *dt, int pointer_id,
                           float x, float y, uint64_t now_ms)
{
    wc3_direct_touch_down_route(dt, pointer_id, x, y, now_ms,
                                WC3_DIRECT_TOUCH_ROUTE_FIELD);
}

/* Emit FIELD_SELECT_DRAG_BEGIN once when a SELECT pointer crosses the drag
 * threshold.  MOVE always follows with FIELD_SELECT_MOVE; UP feeds the
 * release point and always ends the selection. */
static int select_drag_begin_if_needed(Wc3DirectTouch *dt,
                                       Wc3DirectTouchPointer *pointer,
                                       float x, float y, uint64_t now_ms)
{
    if (!pointer->drag_started &&
        drag_exceeded(pointer, x, y, pointer->hold_x, pointer->hold_y)) {
        pointer->drag_started = 1;
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN,
                           pointer, pointer->hold_x, pointer->hold_y,
                           now_ms);
        return 1;
    }
    return 0;
}

void wc3_direct_touch_move(Wc3DirectTouch *dt, int pointer_id,
                           float x, float y, uint64_t now_ms)
{
    if (!dt) return;
    Wc3DirectTouchPointer *pointer = find_pointer(dt, pointer_id);
    if (!pointer) {
        DT_LOG("move ptr=%d no-pointer", pointer_id);
        return;
    }

    pointer->last_x = x;
    pointer->last_y = y;
    if (pointer->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
        /* The portrait follow is owned by the pointer, not by the rectangle.
         * Moving anywhere on the screen must not cancel it. */
        DT_LOG("move ptr=%d px=%.1f,%.1f route=PORTRAIT ignored",
               pointer_id, x, y);
        return;
    }
    /* NATIVE and MINIMAP pointers are forwarded as raw phases by controls.c;
     * they must never enter the field state machine or emit semantic events.
     * Keep last_x/last_y updated above for a reset/handoff. */
    if (pointer->route != WC3_DIRECT_TOUCH_ROUTE_FIELD) {
        DT_LOG("move ptr=%d px=%.1f,%.1f route=%s ignored",
               pointer_id, x, y, dt_route_name(pointer->route));
        return;
    }
    if (pointer->role == WC3_DT_CONTACT_IGNORED) {
        DT_LOG("move ptr=%d px=%.1f,%.1f role=IGNORED", pointer_id, x, y);
        return;
    }

    if (pointer->mode == WC3_DIRECT_TOUCH_FIELD_CAMERA_SCROLL) {
        if (camera_scroll_owns_pointer(dt, pointer_id)) {
            camera_scroll_process(dt, now_ms);
        } else {
            /* The partner already lifted; this half stays inert until UP so
             * it cannot turn into a tap, camera pan, or selection. */
            DT_LOG("move ptr=%d px=%.1f,%.1f CAMERA_SCROLL inert",
                   pointer_id, x, y);
        }
        return;
    }

    /* A MOVE can arrive in the same batch as the deadline but before
     * controls_tick().  Arm the hold here so the gesture below is classified
     * as a selection drag, not as a camera swipe. */
    if (hold_due(dt, pointer, now_ms)) {
        DT_LOG("move ptr=%d hold-due -> arm", pointer_id);
        arm_hold(dt, pointer, x, y, now_ms);
    }

    DT_LOG("move ptr=%d px=%.1f,%.1f mode=%s role=%s claim=%d moved_sq=%.1f "
           "threshold_sq=%.1f drag=%d route=%s",
           pointer_id, x, y, dt_mode_name(pointer->mode),
           dt_role_name(pointer->role), pointer->camera_claim,
           distance_sq(x, y, pointer->down_x, pointer->down_y),
           drag_threshold_sq(pointer), pointer->drag_started,
           dt_route_name(pointer->route));
    switch (pointer->mode) {
    case WC3_DIRECT_TOUCH_FIELD_CAMERA:
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE, pointer,
                           x, y, now_ms);
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT:
        (void)select_drag_begin_if_needed(dt, pointer, x, y, now_ms);
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE, pointer,
                           x, y, now_ms);
        break;
    case WC3_DIRECT_TOUCH_FIELD_PENDING:
    default:
        if (pointer->role == WC3_DT_CONTACT_UNASSIGNED &&
            pointer->camera_claim &&
            drag_exceeded(pointer, x, y, pointer->down_x, pointer->down_y)) {
            claim_camera(dt, pointer, x, y, now_ms);
        }
        /* An ACTION contact that moved before the long-press deadline is a
         * quick flick, not an order.  Wait for the deadline or the release. */
        break;
    }
}

void wc3_direct_touch_up(Wc3DirectTouch *dt, int pointer_id,
                         float x, float y, uint64_t now_ms)
{
    if (!dt) return;
    Wc3DirectTouchPointer *pointer = find_pointer(dt, pointer_id);
    if (!pointer) {
        DT_LOG("up ptr=%d no-pointer", pointer_id);
        return;
    }

    pointer->last_x = x;
    pointer->last_y = y;
    DT_LOG("up ptr=%d px=%.1f,%.1f route=%s mode=%s long_fired=%d",
           pointer_id, x, y, dt_route_name(pointer->route),
           dt_mode_name(pointer->mode), pointer->long_fired);

    if (pointer->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
        /* The follow started on DOWN and is owned by this finger.  Lifting
         * it stops the follow unconditionally; the portrait has no separate
         * tap or long-press action. */
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_HOLD_RELEASE, pointer,
                           x, y, now_ms);
        memset(pointer, 0, sizeof(*pointer));
        return;
    }
    if (pointer->route != WC3_DIRECT_TOUCH_ROUTE_FIELD) {
        /* Raw NATIVE/MINIMAP ownership ends here; controls.c already sent
         * the matching raw UP.  Never turn it into TAP or a field selection. */
        DT_LOG("up ptr=%d route=%s raw -> no semantic", pointer_id,
               dt_route_name(pointer->route));
        memset(pointer, 0, sizeof(*pointer));
        return;
    }

    if (pointer->mode == WC3_DIRECT_TOUCH_FIELD_CAMERA_SCROLL) {
        if (camera_scroll_owns_pointer(dt, pointer_id)) {
            /* Publish the final centroid before the END so travel on the
             * release frame is not lost.  The legacy path keeps its old
             * release behaviour and only clears the held key. */
            if (dt->camera_scroll_direct)
                camera_scroll_process(dt, now_ms);
            camera_scroll_end(dt, now_ms);
        }
        DT_LOG("up ptr=%d camera-scroll end", pointer_id);
        TOUCH_LOG("up ptr=%d px=%.1f,%.1f camera-scroll end event_t=%llu",
                  pointer_id, x, y, (unsigned long long)now_ms);
        memset(pointer, 0, sizeof(*pointer));
        return;
    }

    const int held_long = now_ms >= hold_deadline_ms(dt, pointer);
    DT_LOG("up-state ptr=%d moved_sq=%.1f threshold_sq=%.1f held_long=%d "
           "drag=%d hold_sq=%.1f",
           pointer_id, distance_sq(x, y, pointer->down_x, pointer->down_y),
           drag_threshold_sq(pointer), held_long, pointer->drag_started,
           distance_sq(x, y, pointer->hold_x, pointer->hold_y));
    TOUCH_LOG("up ptr=%d px=%.1f,%.1f n=%.4f,%.4f route=%s mode=%s "
              "long_fired=%d moved_sq=%.1f threshold_sq=%.1f "
              "held_long=%d event_t=%llu",
              pointer_id, x, y,
              normalized_x(dt, x),
              normalized_y(dt, y),
              dt_route_name(pointer->route), dt_mode_name(pointer->mode),
              pointer->long_fired,
              distance_sq(x, y, pointer->down_x, pointer->down_y),
              drag_threshold_sq(pointer), held_long,
              (unsigned long long)now_ms);

    switch (pointer->mode) {
    case WC3_DIRECT_TOUCH_FIELD_CAMERA:
        DT_LOG("up ptr=%d camera end gid=%u", pointer_id,
               pointer->gesture_id);
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_END, pointer,
                           x, y, now_ms);
        memset(pointer, 0, sizeof(*pointer));
        return;
    case WC3_DIRECT_TOUCH_FIELD_SELECT:
        /* A release already beyond the hold point is a drag even if no MOVE
         * reported the crossing.  Start the native rectangle at the hold
         * point, feed the release point, then end it.  The executor starts
         * the native press on DRAG_BEGIN and the input barrier publishes the
         * DOWN before the following MOVE. */
        if (select_drag_begin_if_needed(dt, pointer, x, y, now_ms)) {
            emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE,
                               pointer, x, y, now_ms);
        }
        DT_LOG("up ptr=%d select end", pointer_id);
        emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_END, pointer,
                           x, y, now_ms);
        memset(pointer, 0, sizeof(*pointer));
        return;
    case WC3_DIRECT_TOUCH_FIELD_PENDING:
    default:
        if (pointer->role == WC3_DT_CONTACT_IGNORED) {
            DT_LOG("up ptr=%d IGNORED", pointer_id);
        } else if (held_long) {
            /* The tick was late.  The finger is already up, so press
             * and release the native left button in one step instead of
             * degrading into a tap or leaving the button latched. */
            DT_LOG("up ptr=%d late-hold -> SELECT_BEGIN/END", pointer_id);
            arm_hold(dt, pointer, x, y, now_ms);
            emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_END,
                               pointer, x, y, now_ms);
        } else if (!drag_exceeded(pointer, x, y, pointer->down_x,
                                  pointer->down_y)) {
            /* A flick can arrive as DOWN+UP with no MOVE: the release
             * point must still be inside the tap slop, otherwise the tap
             * is dropped. */
            DT_LOG("up ptr=%d PENDING -> TAP", pointer_id);
            emit_action_hover(dt, pointer, x, y, now_ms);
            emit_pointer_event(dt, WC3_DIRECT_TOUCH_TAP, pointer,
                               x, y, now_ms);
        } else {
            DT_LOG("up ptr=%d PENDING -> no event moved_sq=%.1f", pointer_id,
                   distance_sq(x, y, pointer->down_x, pointer->down_y));
        }
        memset(pointer, 0, sizeof(*pointer));
        return;
    }
}

void wc3_direct_touch_reset(Wc3DirectTouch *dt)
{
    if (!dt) return;
    /* Publish the pair's final centroid before the pointer table disappears. */
    camera_scroll_end(dt, 0);
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (!dt_pointer_active(pointer)) continue;
        DT_LOG("reset ptr=%d route=%s mode=%s", pointer->pointer_id,
               dt_route_name(pointer->route), dt_mode_name(pointer->mode));
        TOUCH_LOG("reset ptr=%d route=%s mode=%s", pointer->pointer_id,
                  dt_route_name(pointer->route),
                  dt_mode_name(pointer->mode));
        if (pointer->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            emit_pointer_event(dt, WC3_DIRECT_TOUCH_HOLD_RELEASE, pointer,
                               pointer->last_x, pointer->last_y, 0);
        } else if (pointer->role == WC3_DT_CONTACT_CAMERA) {
            emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_CAMERA_END, pointer,
                               pointer->last_x, pointer->last_y, 0);
        } else if (pointer->mode == WC3_DIRECT_TOUCH_FIELD_SELECT) {
            emit_pointer_event(dt, WC3_DIRECT_TOUCH_FIELD_SELECT_END, pointer,
                               pointer->last_x, pointer->last_y, 0);
        }
    }
    memset(dt->pointers, 0, sizeof(dt->pointers));
}

int wc3_direct_touch_tick(Wc3DirectTouch *dt, uint64_t now_ms)
{
    if (!dt) return 0;
    int armed = 0;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (!dt_pointer_active(pointer) || !hold_due(dt, pointer, now_ms))
            continue;
        DT_LOG("tick ptr=%d hold-due -> arm", pointer->pointer_id);
        arm_hold(dt, pointer, pointer->last_x, pointer->last_y, now_ms);
        armed++;
    }
    return armed;
}

uint64_t wc3_direct_touch_next_deadline_ms(const Wc3DirectTouch *dt)
{
    if (!dt) return 0;
    uint64_t next = 0;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        const Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (!dt_pointer_active(pointer) || !hold_timer_eligible(pointer))
            continue;
        const uint64_t deadline = hold_deadline_ms(dt, pointer);
        if (next == 0 || deadline < next) next = deadline;
    }
    return next;
}

int wc3_direct_touch_field_drag_active(const Wc3DirectTouch *dt)
{
    if (!dt) return 0;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        const Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (!dt_pointer_active(pointer)) continue;
        /* Only the left-button selection drag owns a mouse button.  A camera
         * drag uses no cursor, so a second finger must stay actionable. */
        if (pointer->mode == WC3_DIRECT_TOUCH_FIELD_SELECT) return 1;
    }
    return 0;
}

int wc3_direct_touch_active_count(const Wc3DirectTouch *dt)
{
    return dt ? active_count(dt) : 0;
}

int wc3_direct_touch_pointer_at(const Wc3DirectTouch *dt, int index,
                                int *pointer_id, float *x, float *y)
{
    if (!dt || index < 0) return 0;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        const Wc3DirectTouchPointer *pointer = &dt->pointers[i];
        if (!dt_pointer_active(pointer)) continue;
        if (index-- != 0) continue;
        if (pointer_id) *pointer_id = pointer->pointer_id;
        if (x) *x = pointer->last_x;
        if (y) *y = pointer->last_y;
        return 1;
    }
    return 0;
}

void wc3_direct_touch_emit_pointer_route(Wc3DirectTouch *dt,
                                         Wc3DirectTouchKind kind,
                                         int pointer_id, float x, float y,
                                         uint64_t now_ms, uint32_t route)
{
    if (!dt) return;
    /* Raw phases are either menu/HUD native input or a minimap-owned drag.
     * Never let a stale or misused route turn a raw phase into a semantic
     * field/portrait event. */
    if (route != WC3_DIRECT_TOUCH_ROUTE_MINIMAP) {
        route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
    }
    switch (kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
    case WC3_DIRECT_TOUCH_POINTER_UP:
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        emit_event(dt, kind, pointer_id, x, y, now_ms, route,
                   WC3_DT_OWNER_ACTION, 0u, 0.0f);
        break;
    default:
        break;
    }
}

void wc3_direct_touch_emit_pointer(Wc3DirectTouch *dt,
                                   Wc3DirectTouchKind kind, int pointer_id,
                                   float x, float y, uint64_t now_ms)
{
    wc3_direct_touch_emit_pointer_route(dt, kind, pointer_id, x, y, now_ms,
                                       WC3_DIRECT_TOUCH_ROUTE_NATIVE);
}

static int find_role_pointer_id(const Wc3DirectTouch *dt, uint32_t role)
{
    if (!dt) return -1;
    for (int i = 0; i < WC3_DIRECT_TOUCH_MAX_POINTERS; i++) {
        const Wc3DirectTouchPointer *p = &dt->pointers[i];
        if (dt_pointer_active(p) && p->role == role) return p->pointer_id;
    }
    return -1;
}

int wc3_direct_touch_camera_pointer(const Wc3DirectTouch *dt)
{
    return find_role_pointer_id(dt, WC3_DT_CONTACT_CAMERA);
}

int wc3_direct_touch_action_pointer(const Wc3DirectTouch *dt)
{
    return find_role_pointer_id(dt, WC3_DT_CONTACT_ACTION);
}

uint32_t wc3_direct_touch_contact_role(const Wc3DirectTouch *dt, int pointer_id)
{
    if (!dt) return WC3_DT_CONTACT_IGNORED;
    const Wc3DirectTouchPointer *p = find_pointer((Wc3DirectTouch *)dt,
                                                  pointer_id);
    return p ? p->role : (uint32_t)WC3_DT_CONTACT_IGNORED;
}

uint32_t wc3_direct_touch_gesture_id(const Wc3DirectTouch *dt, int pointer_id)
{
    if (!dt) return 0u;
    const Wc3DirectTouchPointer *p = find_pointer((Wc3DirectTouch *)dt,
                                                  pointer_id);
    return p && p->role == WC3_DT_CONTACT_CAMERA ? p->gesture_id : 0u;
}

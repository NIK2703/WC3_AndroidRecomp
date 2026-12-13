/*
 * direct_touch.h - host-side gesture recognizer for semantic direct touch.
 *
 * This layer owns only touch classification.  It does not know about guest
 * addresses, Win32 messages, or the overlay profile; the controls adapter
 * decides whether a pointer belongs here and forwards the resulting tap,
 * long-press or portrait-follow event to the guest-thread service.
 */
#ifndef WC3_DIRECT_TOUCH_H
#define WC3_DIRECT_TOUCH_H

#include <stdint.h>

#include "direct_touch_event.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(WC3_DEBUG) && WC3_DEBUG && \
    defined(WC3_DEBUG_INPUT) && WC3_DEBUG_INPUT
/* Debug-only file trace shared by the controls router and the recognizer.
 * Writes to touch_trace.txt under WC3_DATA_DIR; without that variable it is
 * a no-op, so host tests do not create files. */
void wc3_direct_touch_debug_log(const char *fmt, ...);
#endif

/* One slot per owner slot in controls.c.  Android usually reports at most ten
 * contacts; 16 keeps the recognizer and router tables the same size so a
 * valid fifth contact is never silently dropped. */
#define WC3_DIRECT_TOUCH_MAX_POINTERS 16

/* Field gesture state.  A quick move before the long-press deadline becomes
 * a camera drag; a move after the deadline becomes a selection drag.  The
 * legacy profile uses one drag threshold for both, so there is no separate
 * long-press slop.
 *
 * HERO is a separate route: a short tap is replayed as a native click so the
 * bar keeps its selection action, while a long press is consumed and issues
 * the native smart order with the hero as the target.  HERO_PENDING holds the
 * press until that decision, HERO_NATIVE forwards a drag to the native bar,
 * and HERO_HOLD consumes the rest of the gesture after LONG_PRESS. */
typedef enum {
    WC3_DIRECT_TOUCH_FIELD_PENDING = 0,
    WC3_DIRECT_TOUCH_FIELD_CAMERA,
    WC3_DIRECT_TOUCH_FIELD_SELECT,
    WC3_DIRECT_TOUCH_HERO_PENDING,
    WC3_DIRECT_TOUCH_HERO_NATIVE,
    WC3_DIRECT_TOUCH_HERO_HOLD,
    /* Two close FIELD contacts that arrived together and drive the legacy
     * Sd2 tilt/rotate bindings instead of the camera cursor.  This mode owns
     * no mouse button and emits no semantic pointer events. */
    WC3_DIRECT_TOUCH_FIELD_CAMERA_SCROLL
} Wc3DirectTouchFieldMode;

/*
 * A FIELD contact starts UNASSIGNED.  Any contact that crosses the drag
 * threshold before its long-press deadline claims the CAMERA role; a contact
 * that reaches the deadline instead becomes ACTION and owns the virtual
 * mouse.  Several contacts may own CAMERA at once, each with its own gesture
 * id, so a second quick swipe joins an already active camera pan instead of
 * being forced to ACTION.  CAMERA never touches the virtual mouse.
 */
typedef enum {
    WC3_DT_CONTACT_UNASSIGNED = 0,
    WC3_DT_CONTACT_ACTION     = 1,
    WC3_DT_CONTACT_CAMERA     = 2,
    WC3_DT_CONTACT_IGNORED    = 3,
    WC3_DT_CONTACT_CAMERA_SCROLL = 4
} Wc3DirectTouchContactRole;

typedef struct {
    int pointer_id;
    float down_x;
    float down_y;
    /* Tap-vs-drag radius captured at DOWN.  A display-density change while
     * the finger is down must not move the threshold under the contact. */
    float drag_threshold_px;
    float last_x;
    float last_y;
    /* Point where the long-press deadline was recognized.  A post-deadline
     * move beyond drag_threshold_px from here is the first real drag, not a
     * long tap. */
    float hold_x;
    float hold_y;
    uint64_t down_ms;
    uint32_t route;      /* Wc3DirectTouchRoute that owns the gesture */
    uint32_t gesture_id; /* monotonic id of the claimed camera gesture */
    uint8_t active;
    uint8_t long_fired;
    uint8_t mode;        /* Wc3DirectTouchFieldMode */
    uint8_t role;        /* Wc3DirectTouchContactRole */
    uint8_t camera_claim;/* this FIELD contact may still claim the camera */
    uint8_t drag_started;/* FIELD_SELECT_DRAG_BEGIN already emitted */
} Wc3DirectTouchPointer;

/* Legacy haptic callback.  It runs on the Android input thread when the
 * long-press deadline expires; effect is the profile's
 * gestureLongPressHaptic value (3 in the authored Warcraft 3 profile). */
typedef void (*Wc3DirectTouchHaptic)(int effect, void *user);

/* Legacy fast key callback for the two-finger camera-scroll gesture.  The
 * default direct-camera path does not call it; the step-based fallback does.
 * It runs on the Android input thread and delivers the key through the same
 * legacy action path as an overlay key.  keycode is an X11 keycode, down is 1
 * for press and 0 for release. */
typedef void (*Wc3DirectTouchKey)(int keycode, int down, void *user);

/* Legacy Sd2 scroll configuration used by the two-finger tilt/rotate
 * gesture.  The four keycodes are X11 keycodes; <= 0 means that direction has
 * no usable keyboard binding.  If all four are <= 0, the pair is not claimed.
 * The direct-camera path uses the bindings only as the enable gate; step_px,
 * hold_step_px and the hold flags stay in the profile for compatibility with
 * the legacy key route.  A pair_max_px <= 0 selects 35% of the short surface
 * side (minimum 64 px).  That radius is the tilt/rotate grip.  A pinch pair is
 * recognized twice as far out: such contacts cannot tilt (they are outside the
 * tilt grip) but can still zoom by changing their span.  A pair_window_ms of 0
 * selects the 300 ms product default. */
typedef struct {
    int up_keycode;
    int down_keycode;
    int left_keycode;
    int right_keycode;
    float step_px;
    float hold_step_px;
    float pair_max_px;
    uint32_t pair_window_ms;
    uint8_t hold_vertical;
    uint8_t hold_horizontal;
} Wc3DirectTouchCameraScrollConfig;

/* Intent of a two-finger camera pair.  The pair starts undecided and the
 * first sample with strong enough evidence commits it: movement dominated by
 * centroid travel is a move (tilt/rotate), movement dominated by span change
 * is a pinch.  A move needs the centroid to beat the span change by a
 * margin, while a pinch additionally needs the span change to cross a
 * grip-scaled threshold, so finger jitter and the relative slip of a two
 * finger pan cannot turn a pan into a zoom.  After the lock the other input
 * is ignored for the rest of the gesture.  A pair formed beyond the tilt
 * radius starts in pinch mode. */
typedef enum {
    WC3_DT_CAMERA_SCROLL_MODE_UNDECIDED = 0,
    WC3_DT_CAMERA_SCROLL_MODE_MOVE = 1,
    WC3_DT_CAMERA_SCROLL_MODE_PINCH = 2
} Wc3DirectTouchCameraScrollMode;

typedef struct {
    float width;
    float height;
    float drag_threshold_px;
    int long_press_ms;
    int haptic_effect;
    Wc3DirectTouchSink sink;
    void *user;
    Wc3DirectTouchHaptic haptic;
    void *haptic_user;
    Wc3DirectTouchKey camera_key;
    void *camera_key_user;
    Wc3DirectTouchCameraScrollConfig camera_scroll;
    uint8_t camera_scroll_configured;
    uint8_t camera_scroll_enabled;
    /* 1 = publish FIELD_CAMERA centroid events for the guest-side direct
     * camera adjuster.  0 = legacy Sd2 key pulses.  Initialised to 1.  The
     * legacy path is reachable at runtime through
     * wc3_direct_touch_set_camera_scroll_direct() and the controls adapter. */
    uint8_t camera_scroll_direct;
    uint8_t camera_scroll_active;
    int camera_scroll_a;
    int camera_scroll_b;
    float camera_scroll_origin_x;
    float camera_scroll_origin_y;
    /* Last centroid published to the guest-side camera executor.  Every move
     * publishes the current centroid; the executor coalesces the queued
     * points and applies one field delta per pump. */
    float camera_scroll_last_x;
    float camera_scroll_last_y;
    /* Pinch state.  The span at BEGIN is the reference: every MOVE publishes
     * `start_span / current_span` in the event's pinch field, so the guest
     * can derive an absolute height for the gesture.  `mode` records the
     * intent fixed by the first motion; a pinch never emits centroid travel
     * and a move never emits a pinch sample. */
    float camera_scroll_start_span;
    float camera_scroll_last_span;
    float camera_scroll_last_pinch;
    uint8_t camera_scroll_mode;
    /* Per-contact pairing positions and first-motion lock state.  A pair
     * whose fingers move along the pair axis is ambiguous on the first
     * sample (one pointer update changes both centroid and span), so the
     * lock waits for both contacts to travel or for the confirmation
     * window.  moved_mask bit 0 is contact a, bit 1 is contact b. */
    float camera_scroll_anchor_a_x;
    float camera_scroll_anchor_a_y;
    float camera_scroll_anchor_b_x;
    float camera_scroll_anchor_b_y;
    /* Display density captured at pair BEGIN (densityDpi / 160).  The
     * first-motion thresholds are authored in dp and converted with this
     * value, so the same gesture is the same physical size on every screen
     * and a live density change cannot move the threshold mid-gesture. */
    float camera_scroll_density;
    uint8_t camera_scroll_moved_mask;
    uint8_t camera_scroll_motion_seen;
    uint64_t camera_scroll_motion_ms;
    /* Legacy key-pulse origin and latched direction.  Used only when
     * camera_scroll_direct is 0. */
    float camera_scroll_step_x;
    float camera_scroll_step_y;
    int camera_scroll_held_dir[2];
    uint32_t camera_scroll_gesture_id;
    uint32_t g_camera_seq;       /* monotonic camera gesture id */
    Wc3DirectTouchPointer pointers[WC3_DIRECT_TOUCH_MAX_POINTERS];
} Wc3DirectTouch;

/*
 * Configure a recognizer instance.  drag_threshold_px is the tap-vs-drag
 * radius in surface pixels; the controls layer converts the authored 8 dp
 * with the live display density and falls back to the legacy 11 px value for
 * profiles that predate dragThresholdDp.  long_press_ms is the profile's
 * gesture longPressTimeout (120 ms in the authored profile).  A
 * long_press_ms <= 0 arms the hold on the next tick.
 */
void wc3_direct_touch_init(Wc3DirectTouch *dt, float width, float height,
                           float drag_threshold_px, int long_press_ms,
                           Wc3DirectTouchSink sink, void *user);

/* Change the tap-vs-drag radius for the next contact, in surface pixels.
 * Active contacts keep the radius captured at their DOWN, so a display
 * density change cannot move the threshold under the finger. */
void wc3_direct_touch_set_drag_threshold_px(Wc3DirectTouch *dt, float px);

void wc3_direct_touch_set_sink(Wc3DirectTouch *dt, Wc3DirectTouchSink sink,
                               void *user);

/* Install the legacy long-press haptic.  effect <= 0 disables it.  The
 * callback and effect survive set_size/init only when the controls layer
 * reapplies them; controls_set_direct_touch_haptic_sink() does that. */
void wc3_direct_touch_set_haptic(Wc3DirectTouch *dt,
                                 Wc3DirectTouchHaptic haptic, void *user,
                                 int effect);

void wc3_direct_touch_set_size(Wc3DirectTouch *dt, float width, float height);

/* Install the two-finger camera-scroll gesture.  A NULL config disables it.
 * In direct mode it needs a sink, not the authored Sd2 keycodes: the
 * recognizer publishes FIELD_CAMERA BEGIN/MOVE/END with
 * WC3_DT_OWNER_CAMERA_SCROLL and the guest executor converts centroid travel
 * to camera-field values.  The key callback and bindings are used only by the
 * legacy key-pulse fallback.  The setter releases a live camera-scroll pair
 * before replacing the config, so callers should still install it only at an
 * input boundary. */
void wc3_direct_touch_set_camera_scroll(
    Wc3DirectTouch *dt, const Wc3DirectTouchCameraScrollConfig *config,
    Wc3DirectTouchKey key, void *user);

/* Switch between the semantic direct camera path (1, default) and the legacy
 * Sd2 key-pulse fallback (0).  Safe at an input boundary; a live pair is
 * ended with its current mode before the switch. */
void wc3_direct_touch_set_camera_scroll_direct(Wc3DirectTouch *dt, int direct);

/* Feed one pointer.  x,y are surface pixels.  The route is attached to every
 * semantic event the pointer produces; wc3_direct_touch_down() is the FIELD
 * shorthand.  A PORTRAIT down emits FOLLOW_START immediately and keeps that
 * pointer owned by the portrait until its UP, regardless of later movement.
 * A FIELD down stays pending: a move beyond drag_threshold_px before its own
 * long-press deadline claims the CAMERA role and emits FIELD_CAMERA_BEGIN with
 * an owning gesture_id; that drag uses no virtual mouse.  This is true for any
 * FIELD pointer, including a second finger while another finger already owns
 * the camera or the ACTION cursor.  At the deadline the pointer becomes
 * ACTION and emits FIELD_SELECT_BEGIN.  The executor normally turns BEGIN
 * into a native left-button DOWN.  When long tap is the selection gesture it
 * starts that DOWN at BEGIN, so stationary long tap and long-tap drag are one
 * native selection; otherwise a controlled selection may defer the press.  A
 * post-deadline move beyond drag_threshold_px from the hold point then emits
 * FIELD_SELECT_DRAG_BEGIN once, carrying the hold point, followed by
 * FIELD_SELECT_MOVE; the release emits FIELD_SELECT_END.  The executor turns
 * DRAG_BEGIN into the native DOWN at the hold point for the deferred path,
 * each MOVE into a native mouse move, and END into the matching UP, the smart
 * order, or the native fallback click.  A hover is emitted immediately before
 * an action click, never for the camera.  Raw pointer phases carry the
 * ACTION role and either NATIVE or MINIMAP as their physical owner.
 *
 * Two close FIELD contacts form the camera-scroll pair instead when the
 * second arrives within the pair window and before either long-press
 * deadline, and both contacts are still unassigned.  The pair's centroid
 * drives the camera fields directly and owns no mouse button.  Its span also
 * drives the eye height: every event carries `pinch = start_span /
 * current_span`, so spreading the grip zooms in and closing it zooms out.  A
 * pair recognized out to twice the tilt radius: the extra room admits a wide
 * pinch grip, but the pair still starts undecided, so a wide two-finger pan
 * still pans.  The first unambiguous motion commits it: centroid travel
 * locks it to tilt/rotate, while a span change that dominates the centroid
 * and moves the two contacts in opposite axial directions locks it to pinch.
 * A pinch with one anchored finger may confirm after the short window.  The
 * other input is ignored for the rest of the gesture.
 * ANOTHER active contact
 * only blocks the pair when it is itself an eligible unassigned FIELD
 * contact; an ACTION cursor, portrait follow or raw NATIVE/MINIMAP contact is
 * ignored.  The second DOWN suppresses its hover.  Lifting either
 * contact ends the pair; the remaining contact stays inert until its own UP
 * so it cannot become a tap, pan, or selection. */
void wc3_direct_touch_down_route(Wc3DirectTouch *dt, int pointer_id,
                                 float x, float y, uint64_t now_ms,
                                 uint32_t route);
void wc3_direct_touch_down(Wc3DirectTouch *dt, int pointer_id,
                           float x, float y, uint64_t now_ms);
void wc3_direct_touch_move(Wc3DirectTouch *dt, int pointer_id,
                           float x, float y, uint64_t now_ms);
void wc3_direct_touch_up(Wc3DirectTouch *dt, int pointer_id,
                         float x, float y, uint64_t now_ms);

/* Cancel every active pointer.  A PORTRAIT pointer emits HOLD_RELEASE, and a
 * FIELD camera/selection drag emits its END event.  A camera-scroll pair
 * emits one final FIELD_CAMERA_END with its last centroid; no native mouse
 * button can stay latched. */
void wc3_direct_touch_reset(Wc3DirectTouch *dt);

/*
 * Arm field holds whose deadline has expired, fire the haptic once per
 * pointer, and emit FIELD_SELECT_BEGIN at the hold point.  Returns the number
 * of holds armed.  The pointer then stays in FIELD_SELECT: a move beyond
 * drag_threshold_px from the hold point emits FIELD_SELECT_DRAG_BEGIN once,
 * later moves emit FIELD_SELECT_MOVE, and the release emits FIELD_SELECT_END.
 * The executor keeps the native left button down for the whole gesture when
 * long tap is selection, starting it at BEGIN.  For a deferred order it
 * starts the press at DRAG_BEGIN or resolves the smart
 * order/attack-move/fallback on END.
 */
int wc3_direct_touch_tick(Wc3DirectTouch *dt, uint64_t now_ms);

/* Earliest long-press deadline, or 0 when none is pending. */
uint64_t wc3_direct_touch_next_deadline_ms(const Wc3DirectTouch *dt);

/* Number of active pointers. */
int wc3_direct_touch_active_count(const Wc3DirectTouch *dt);

/* True while a FIELD pointer is in the long-press selection phase.  That
 * includes a deferred press before DRAG_BEGIN, which does not own the native
 * button yet.  A camera drag does not own a mouse button, so it is not
 * included here. */
int wc3_direct_touch_field_drag_active(const Wc3DirectTouch *dt);

/* Role/gesture queries for the controls adapter.  -1 means "none". */
int wc3_direct_touch_camera_pointer(const Wc3DirectTouch *dt);
int wc3_direct_touch_action_pointer(const Wc3DirectTouch *dt);
uint32_t wc3_direct_touch_contact_role(const Wc3DirectTouch *dt, int pointer_id);
uint32_t wc3_direct_touch_gesture_id(const Wc3DirectTouch *dt, int pointer_id);

/* Copy one active pointer's last position.  Returns 1 on success. */
int wc3_direct_touch_pointer_at(const Wc3DirectTouch *dt, int index,
                                int *pointer_id, float *x, float *y);

/*
 * Forward one raw pointer phase to the guest sink.  Native UI touches use
 * this instead of the semantic recognizer: the guest-side service posts the
 * same Win32 mouse messages a real mouse produces, so command-card clicks,
 * menus and targeting/placement keep their native behaviour.  A minimap drag
 * uses the MINIMAP route and a cursor-free camera follow; the controls
 * adapter clamps its point to the published minimap rectangle so leaving the
 * minimap does not end the drag.  The portrait does not use this path; it
 * has its own FOLLOW_START/HOLD_RELEASE events.  x,y are surface pixels,
 * like the recognizer input.
 */
void wc3_direct_touch_emit_pointer(Wc3DirectTouch *dt,
                                   Wc3DirectTouchKind kind, int pointer_id,
                                   float x, float y, uint64_t now_ms);

/* Same raw pointer phases, but carry the physical owner in the event.  The
 * minimap uses MINIMAP so the guest can drop a stale minimap drag when a
 * native menu opens; every other caller uses the NATIVE wrapper above. */
void wc3_direct_touch_emit_pointer_route(Wc3DirectTouch *dt,
                                         Wc3DirectTouchKind kind,
                                         int pointer_id, float x, float y,
                                         uint64_t now_ms, uint32_t route);

#ifdef __cplusplus
}
#endif

#endif /* WC3_DIRECT_TOUCH_H */

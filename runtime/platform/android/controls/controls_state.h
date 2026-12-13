/* Global state and small input helpers for controls.c.  Moved verbatim
 * out of the translation unit to keep controls.c under R4; include it
 * exactly where the block used to sit, after the public headers. */
#ifndef WC3_PLATFORM_ANDROID_CONTROLS_STATE_H
#define WC3_PLATFORM_ANDROID_CONTROLS_STATE_H

/*
 * The vendored engine expects these three symbols.  g_current_finger_idx is
 * intentionally not defined here: core/touch_input.c owns it.
 */
pthread_mutex_t g_state_mutex __attribute__((aligned(64)))
    = PTHREAD_MUTEX_INITIALIZER;
int g_timer_interval_ms = 16;

void udp_mouse_send(int flags, int dx, int dy, int wheel) {
    (void)flags;
    (void)dx;
    (void)dy;
    (void)wheel;
}

static Wc3ActionSink g_sink;
static void *g_sink_user;
/*
 * In direct mode the authored overlay is not a keyboard emulator.  A key
 * action from an overlay element is removed from the keyboard stream and
 * republished as WC3_DIRECT_TOUCH_KEY_SIGNAL, so the guest fires whatever
 * action the player bound to that key.  The VK map is installed by the host
 * from the same X11 table the legacy path uses.
 */
static Wc3KeyVkMap g_key_vk_map;
static void *g_key_vk_user;
static uint64_t g_last_event_ms;

void controls_set_key_signal_vk_map(Wc3KeyVkMap map, void *user)
{
    g_key_vk_map = map;
    g_key_vk_user = user;
}
static char *g_profile_json;
static ProfileData *g_profile_full;
static ProfileData *g_profile_simple;
static ProfileData *g_profile_simple_esc;
static Wc3OverlayMode g_overlay_mode = WC3_OVERLAY_MODE_FULL;
static uint32_t g_layout_id;
static int g_simple_build_rc;
static int g_simple_esc_build_rc;
static int g_width;
static int g_height;
static uint64_t g_last_engine_tick;
static bool g_initialized;
static bool g_double_tap_enabled = true;
static int g_double_tap_timeout_ms;
static int g_long_press_timeout_ms;
static int g_tap_click_delay_ms;
/*
 * Product opacity of the control overlay, in percent of the alpha channel.
 * 0 means "keep the authored profile opacity".
 */
static int g_opacity_percent;
/* The authored D-pad is part of the product layout by default.  When the
 * setting is off, controls_apply_profile() drops D_PAD elements so the
 * control is neither drawn nor hit-tested. */
static bool g_show_dpad = true;
static char g_error[256];
static bool g_key_down[256];
static bool g_button_down[8];

/*
 * Direct-touch routing owns a pointer from DOWN to UP.  A touch that starts
 * on an overlay element, outside the phase-1 field viewport, or while the
 * feature is disabled stays on the vendored path.  The ownership table is
 * touched only by the Android input thread.
 */
#define DIRECT_OWNER_SLOTS WC3_DIRECT_TOUCH_MAX_POINTERS
#define DIRECT_OWNER_NONE 0
#define DIRECT_OWNER_VENDOR 1
#define DIRECT_OWNER_FIELD 2
/* Raw pointer phases for native UI: command card, resource bar, menus,
 * targeting/placement.  The minimap has its own owner so its point can be
 * clamped to the minimap rectangle and drive the cursor-free camera follow.
 * The portrait has its own owner because it uses the portrait-follow events. */
#define DIRECT_OWNER_NATIVE 3
/* A second pointer that arrived while a native gesture was active.  It is
 * swallowed instead of being handed to the overlay engine: the native HUD
 * gesture is single-pointer, and mixing it with the vendor path would make
 * the same touch produce two different actions. */
#define DIRECT_OWNER_IGNORED 4
/* A gesture inside the visible portrait frame.  It starts the native camera
 * follow immediately and keeps it until the owning finger is released. */
#define DIRECT_OWNER_PORTRAIT 5
/* A gesture that started inside the visible minimap frame.  Its point is
 * clamped to the minimap panel and applied by the cursor-free camera follow
 * until the finger is released, even when it moves across the screen. */
#define DIRECT_OWNER_MINIMAP 6

typedef struct {
    int pointer_id;
    int owner;
    float last_x;
    float last_y;
} DirectOwner;

static bool g_direct_touch_enabled;
static Wc3DirectTouchSink g_direct_touch_sink;
static void *g_direct_touch_user;
static Wc3DirectTouchRouteGate g_direct_touch_route_gate;
static void *g_direct_touch_route_gate_user;
/* Last gate value observed by the input thread.  A transition to MENU tears
 * down every in-flight game gesture before the new menu touch is handled. */
static Wc3DirectTouchRoute g_direct_touch_gate_route =
    WC3_DIRECT_TOUCH_ROUTE_LEGACY;
static Wc3DirectTouchPortraitRectGate g_direct_touch_portrait_gate;
static void *g_direct_touch_portrait_gate_user;
static Wc3DirectTouchMinimapRectGate g_direct_touch_minimap_gate;
static void *g_direct_touch_minimap_gate_user;
static Wc3DirectTouchMinimapButtonRectGate g_direct_touch_minimap_button_gate;
static void *g_direct_touch_minimap_button_gate_user;
static Wc3DirectTouchBeaconRectGate g_direct_touch_beacon_gate;
static void *g_direct_touch_beacon_gate_user;
static Wc3DirectTouchCommandRectGate g_direct_touch_command_gate;
static void *g_direct_touch_command_gate_user;
static Wc3DirectTouchGridRectGate g_direct_touch_grid_gate;
static void *g_direct_touch_grid_gate_user;
static Wc3DirectTouchInventoryRectGate g_direct_touch_inventory_gate;
static void *g_direct_touch_inventory_gate_user;
static Wc3DirectTouchHeroRectGate g_direct_touch_hero_gate;
static void *g_direct_touch_hero_gate_user;
static Wc3DirectTouchPeonRectGate g_direct_touch_peon_gate;
static void *g_direct_touch_peon_gate_user;
static Wc3DirectTouchHapticSink g_direct_touch_haptic_sink;
static void *g_direct_touch_haptic_user;
/* Legacy profile default; direct_touch_configure() replaces it with the
 * authored gestureLongPressHaptic value. */
static int g_direct_touch_haptic_effect = 3;
/* 1 = semantic direct camera, 0 = legacy Sd2 key pulses.  -1 means "read the
 * WC3_CAMERA_SCROLL_DIRECT environment override once"; the public setter can
 * still change it at runtime.  Keeping this outside Wc3DirectTouch lets a
 * resize reapply the same mode without losing an explicit choice. */
static int g_camera_scroll_direct = -1;
/* Display density (densityDpi / 160), set by the host from the live Android
 * configuration before the first profile apply.  The guest-side command card
 * authors its gesture trigger in dp and converts it with this value, so the
 * physical distance never depends on the screen's pixel density.  The host
 * fallback is 1.0x (mdpi), the same value the IPC module documents. */
static float g_display_density = 1.0f;
/* The field recognizer's authored tap-vs-drag radius.  A new profile carries
 * dragThresholdDp; a legacy profile keeps its dragThreshold pixel value.  The
 * converted radius is re-applied when the live density changes. */
static float g_drag_threshold_dp;
static float g_drag_threshold_px = 11.0f;
static Wc3DirectTouch g_direct_touch;
/* Whole-dp gesture thresholds from the profile.  The vendored engine still
 * consumes pixels, so the controls boundary rounds dp * density to the
 * nearest whole pixel.  A zero field keeps the legacy px value. */
typedef struct {
    int drag;
    int gesture;
    int gesture_fallback;
    int double_tap;
    int range_scroll;
    int scroll;
    int scroll_hold;
    int cursor_accel;
} Wc3OverlayDpThresholds;

static Wc3OverlayDpThresholds g_overlay_dp;
/* Last config installed in the engine; a live density change updates only
 * the derived pixel thresholds and reinstalls it without a profile apply. */
static TouchProcessorConfig g_overlay_config;
static bool g_overlay_config_valid;

static int wc3_dp_to_px_round(int dp, float density)
{
    if (dp <= 0) return 0;
    const float px = (float)dp * density;
    return (int)(px + 0.5f);
}

static void overlay_dp_apply(TouchProcessorConfig *config,
                             const Wc3OverlayDpThresholds *dp,
                             float density)
{
    if (dp->drag > 0)
        config->drag_threshold_px = wc3_dp_to_px_round(dp->drag, density);
    if (dp->gesture > 0)
        config->gesture_threshold_px = wc3_dp_to_px_round(dp->gesture, density);
    if (dp->gesture_fallback > 0)
        config->gesture_threshold_px_fallback =
            wc3_dp_to_px_round(dp->gesture_fallback, density);
    if (dp->double_tap > 0)
        config->double_tap_distance_px =
            wc3_dp_to_px_round(dp->double_tap, density);
    if (dp->range_scroll > 0)
        config->range_scroll_threshold_px =
            wc3_dp_to_px_round(dp->range_scroll, density);
    if (dp->scroll > 0)
        config->scroll_threshold_px = wc3_dp_to_px_round(dp->scroll, density);
    if (dp->scroll_hold > 0)
        config->scroll_hold_threshold_px =
            wc3_dp_to_px_round(dp->scroll_hold, density);
    if (dp->cursor_accel > 0)
        config->cursor_acceleration_threshold =
            wc3_dp_to_px_round(dp->cursor_accel, density);
}

static void overlay_dp_reapply(void)
{
    if (!g_initialized || !g_overlay_config_valid) return;
    TouchProcessorConfig config = g_overlay_config;
    overlay_dp_apply(&config, &g_overlay_dp, g_display_density);
    touch_processor_update_config(&config);
    g_overlay_config = config;
}
static DirectOwner g_direct_owners[DIRECT_OWNER_SLOTS];

#if WC3_DEBUG && WC3_DEBUG_INPUT
static const char *direct_route_name(Wc3DirectTouchRoute route) {
    return wc3_dt_route_name((uint32_t)route);
}

static const char *direct_owner_name(int owner) {
    switch (owner) {
    case DIRECT_OWNER_NONE: return "NONE";
    case DIRECT_OWNER_VENDOR: return "VENDOR";
    case DIRECT_OWNER_FIELD: return "FIELD";
    case DIRECT_OWNER_NATIVE: return "NATIVE";
    case DIRECT_OWNER_IGNORED: return "IGNORED";
    case DIRECT_OWNER_PORTRAIT: return "PORTRAIT";
    case DIRECT_OWNER_MINIMAP: return "MINIMAP";
    default: return "?";
    }
}

static void direct_touch_trace_gate(const char *name,
                                    Wc3DirectTouchRectGate gate,
                                    void *user) {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    if (gate && gate(&left, &top, &right, &bottom, user)) {
        WC3_CTRL_LOG("dt %s=%.4f,%.4f..%.4f,%.4f",
                     name, left, top, right, bottom);
    } else {
        WC3_CTRL_LOG("dt %s=<none>", name);
    }
}

#define DT_ROUTE_RETURN(route, reason) \
    do { \
        WC3_CTRL_LOG("dt route-out => %s (%s)", \
                     direct_route_name(route), (reason)); \
        wc3_direct_touch_debug_log("gate => %s (%s)", \
                                   direct_route_name(route), (reason)); \
        return (route); \
    } while (0)
#else
#define DT_ROUTE_RETURN(route, reason) return (route)
#endif

static void direct_touch_configure(int width, int height,
                                   const ProfileData *profile);

static void set_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof(g_error), fmt, ap);
    va_end(ap);
    g_error[sizeof(g_error) - 1] = '\0';
}

static void clear_error(void) {
    g_error[0] = '\0';
}

static void reset_action_filter(void) {
    memset(g_key_down, 0, sizeof(g_key_down));
    memset(g_button_down, 0, sizeof(g_button_down));
}

/*
 * Touch taps click on finger-down.  The engine emits the cursor move before
 * the button, but both actions are normally delivered in one input drain; the
 * guest can process the click while the cursor is still at its old position.
 * In the SIMPLE overlays keep a configurable wall-clock gap between the move
 * and the LMB press.  This is not a timer tick: the tick engine still owns
 * every other delay.
 */
#define WC3_TAP_CLICK_DELAY_DEFAULT_MS 10
#define WC3_TAP_CLICK_DELAY_MIN_MS 8
#define WC3_TAP_CLICK_DELAY_MAX_MS 40

static int clamp_tap_click_delay_ms(int value) {
    if (value <= 0) return WC3_TAP_CLICK_DELAY_DEFAULT_MS;
    if (value < WC3_TAP_CLICK_DELAY_MIN_MS) return WC3_TAP_CLICK_DELAY_MIN_MS;
    if (value > WC3_TAP_CLICK_DELAY_MAX_MS) return WC3_TAP_CLICK_DELAY_MAX_MS;
    return value;
}

/* The settings screen exposes the same 10..50 range; the native clamp is the
 * product boundary and does not trust the caller. */
#define WC3_OVERLAY_OPACITY_MIN_PERCENT 10
#define WC3_OVERLAY_OPACITY_MAX_PERCENT 50

static int clamp_opacity_percent(int value) {
    if (value <= 0) return 0;
    if (value < WC3_OVERLAY_OPACITY_MIN_PERCENT)
        return WC3_OVERLAY_OPACITY_MIN_PERCENT;
    if (value > WC3_OVERLAY_OPACITY_MAX_PERCENT)
        return WC3_OVERLAY_OPACITY_MAX_PERCENT;
    return value;
}

void controls_set_opacity_percent(int percent) {
    g_opacity_percent = clamp_opacity_percent(percent);
}

int controls_opacity_percent(void) {
    return g_opacity_percent;
}

void controls_set_show_dpad(bool show) {
    g_show_dpad = show;
}

bool controls_show_dpad(void) {
    return g_show_dpad;
}

static float direct_touch_drag_threshold_px(void)
{
    if (g_drag_threshold_dp > 0.0f)
        return g_drag_threshold_dp * g_display_density;
    return g_drag_threshold_px > 0.0f ? g_drag_threshold_px : 1.0f;
}

static void direct_touch_apply_drag_threshold(void)
{
    if (!g_initialized) return;
    wc3_direct_touch_set_drag_threshold_px(
        &g_direct_touch, direct_touch_drag_threshold_px());
}

void controls_set_display_density(float density) {
    /* A dp threshold is a physical size; density converts it to surface
     * pixels.  Reject impossible values instead of letting one bad read
     * collapse the gesture to a few pixels (or make it unreachable). */
    if (!(density >= 0.5f && density <= 8.0f)) density = 1.0f;
    g_display_density = density;
    /* Publish immediately: a configuration change can arrive without a
     * surface resize, and the next gesture must convert with the new
     * density instead of waiting for the next profile apply.  Active
     * contacts keep the radius captured at their own DOWN. */
    wc3_direct_touch_set_density_milli(
        (int)(g_display_density * 1000.0f + 0.5f));
    direct_touch_apply_drag_threshold();
    overlay_dp_reapply();
}

/* A move delivered by the engine, but not yet followed by an LMB press. */
static bool g_pointer_move_pending;

/* The overlay profile binds long presses and gestures as KEY_N + MOD_CTRL /
 * MOD_SHIFT.  Those are not three independent inputs: they name one game
 * action (assign / add to control group N).  KEY_1..KEY_8 are keycodes
 * 10..17 in the vendored engine's table. */
static int group_of_keycode(int keycode)
{
    return (keycode >= 10 && keycode <= 17) ? keycode - 9 : 0;
}

static int modifier_action_of_keycode(int keycode)
{
    if (keycode == 37 || keycode == 105) return 1; /* MOD_CTRL  */
    if (keycode == 50 || keycode == 62) return 2;  /* MOD_SHIFT */
    return 0;
}

static bool emit_group_signal(int group, int action, uint64_t time_ms)
{
    if (!g_direct_touch_enabled || !g_direct_touch.sink || !group) return false;
    Wc3DirectTouchEvent event;
    memset(&event, 0, sizeof(event));
    event.kind = WC3_DIRECT_TOUCH_GROUP_SIGNAL;
    event.pointer_id = (uint32_t)group;
    /* route = 0 recall, 1 store (Ctrl), 2 add-to-selection (Shift). */
    event.route = (uint32_t)action;
    event.time_ms = time_ms;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_direct_touch_debug_log("group-signal-send group=%u action=%u t=%llu",
                               (unsigned)group, (unsigned)action,
                               (unsigned long long)time_ms);
#endif
    g_direct_touch.sink(&event, g_direct_touch.user);
    return true;
}

/*
 * The vendored engine can release the same binding twice, and can schedule
 * two presses of the same binding without an intervening release (second
 * finger double tap).  The host contract is one live press per binding, so
 * drop a press while already down and a release with no live press.  This is
 * a boundary filter only; the engine's gesture state is untouched.
 */

#endif /* WC3_PLATFORM_ANDROID_CONTROLS_STATE_H */

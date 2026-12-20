/*
 * host_shell.c - GameActivity Android host shell for libwc3gameactivity.so.
 *
 * This is the app-side lifecycle and startup path, not guest code.  It owns the
 * platform table, maps the fixed guest address space, and loads the licensed PE
 * images when they are present in the app-private directory.  HLE modules and
 * the dispatcher are deliberately not linked yet: the shell reports the exact
 * missing stage instead of pretending to run the game.
 */
#include <android/asset_manager.h>
#include <android/configuration.h>
#include <android/keycodes.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <errno.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "app_boot.h"
#include "controls.h"
#include "game_state.h"
#include "grid_android.h"
#include "guest_layout.h"
#include "vulkan_driver_android.h"
#include "guest_memory.h"
#include "haptics_android.h"
#include "input_adapter.h"
#include "input_ring.h"
#include "input_wake.h"
#include "hle_bridge.h"
#include "overlay.h"
#include "overlay_android.h"
#include "overlay_canvas.h"
#include "pe.h"
#include "platform.h"
#include "platform_android.h"
#include "thread_affinity.h"
#include "wc3_crash.h"
#include "wc3_debug.h"
#include "wc3_log_tee.h"
#include "wc3_trace.h"
#if defined(WC3_SELECTION_PROFILE) ||                                      \
    (defined(WC3_SELECTION_DUAL) && WC3_SELECTION_DUAL)
#include "selection.h"
#endif
#if defined(WC3_SELECTION_DUAL) && WC3_SELECTION_DUAL
#include "selection_profile.h"
#endif

#if WC3_WITH_ASBUILT_HLE
/* The direct-touch sink is owned by the HLE archive.  The host shell only
 * connects it to the controls layer; the event type comes from controls.h. */
void wc3_hle_direct_touch_enqueue(const Wc3DirectTouchEvent *event,
                                  void *user);
int wc3_hle_direct_touch_route(void);
int wc3_hle_direct_touch_portrait_rect(float *left, float *top,
                                       float *right, float *bottom);
int wc3_hle_direct_touch_minimap_rect(float *left, float *top,
                                      float *right, float *bottom);
int wc3_hle_direct_touch_minimap_input_rect(float *left, float *top,
                                            float *right, float *bottom);
int wc3_hle_direct_touch_beacon_rect(float *left, float *top,
                                     float *right, float *bottom);
int wc3_hle_direct_touch_command_rect(float *left, float *top,
                                      float *right, float *bottom);
int wc3_hle_direct_touch_grid_rect(float *left, float *top,
                                   float *right, float *bottom);
int wc3_hle_direct_touch_inventory_rect(float *left, float *top,
                                        float *right, float *bottom);
int wc3_hle_direct_touch_hero_rect(float *left, float *top,
                                   float *right, float *bottom);
int wc3_hle_direct_touch_peon_rect(float *left, float *top,
                                   float *right, float *bottom);

static Wc3DirectTouchRoute host_direct_touch_route_gate(void *user)
{
    (void)user;
    return (Wc3DirectTouchRoute)wc3_hle_direct_touch_route();
}

static int host_direct_touch_portrait_gate(float *left, float *top,
                                           float *right, float *bottom,
                                           void *user)
{
    (void)user;
    return wc3_hle_direct_touch_portrait_rect(left, top, right, bottom);
}

static int host_direct_touch_minimap_gate(float *left, float *top,
                                          float *right, float *bottom,
                                          void *user)
{
    (void)user;
    return wc3_hle_direct_touch_minimap_input_rect(left, top, right,
                                                   bottom);
}

/*
 * The MinimapSignal/Terrain/Colors/Creeps buttons share the minimap panel
 * with the map image.  Return the part of the panel outside the visible map
 * frame so a press there routes to the native button instead of a camera
 * follow.  The runtime layout puts the buttons in a right column; the top
 * strip is the fallback for a layout that places the row above the image.
 */
static int host_direct_touch_minimap_button_gate(float *left, float *top,
                                                 float *right, float *bottom,
                                                 void *user)
{
    (void)user;
    float panel_l = 0.0f;
    float panel_t = 0.0f;
    float panel_r = 0.0f;
    float panel_b = 0.0f;
    float map_l = 0.0f;
    float map_t = 0.0f;
    float map_r = 0.0f;
    float map_b = 0.0f;
    if (!wc3_hle_direct_touch_minimap_input_rect(&panel_l, &panel_t,
                                                 &panel_r, &panel_b) ||
        !wc3_hle_direct_touch_minimap_rect(&map_l, &map_t, &map_r, &map_b)) {
        return 0;
    }

    if (panel_r > map_r) {
        *left = map_r > panel_l ? map_r : panel_l;
        *top = panel_t;
        *right = panel_r;
        *bottom = panel_b;
        return *right > *left && *bottom > *top;
    }
    if (map_t > panel_t) {
        *left = panel_l;
        *top = panel_t;
        *right = panel_r;
        *bottom = map_t;
        return *right > *left && *bottom > *top;
    }
    return 0;
}

static int host_direct_touch_beacon_gate(float *left, float *top,
                                         float *right, float *bottom,
                                         void *user)
{
    (void)user;
    return wc3_hle_direct_touch_beacon_rect(left, top, right, bottom);
}

static int host_direct_touch_command_gate(float *left, float *top,
                                          float *right, float *bottom,
                                          void *user)
{
    (void)user;
    return wc3_hle_direct_touch_command_rect(left, top, right, bottom);
}

static int host_direct_touch_grid_gate(float *left, float *top,
                                       float *right, float *bottom,
                                       void *user)
{
    (void)user;
    return wc3_hle_direct_touch_grid_rect(left, top, right, bottom);
}

static int host_direct_touch_inventory_gate(float *left, float *top,
                                            float *right, float *bottom,
                                            void *user)
{
    (void)user;
    return wc3_hle_direct_touch_inventory_rect(left, top, right, bottom);
}

static int host_direct_touch_hero_gate(float *left, float *top,
                                       float *right, float *bottom,
                                       void *user)
{
    (void)user;
    return wc3_hle_direct_touch_hero_rect(left, top, right, bottom);
}

static int host_direct_touch_peon_gate(float *left, float *top,
                                       float *right, float *bottom,
                                       void *user)
{
    (void)user;
    return wc3_hle_direct_touch_peon_rect(left, top, right, bottom);
}
#endif
#include "window_settle.h"

#if WC3_WITH_ASBUILT_HLE
#include "overlay_actions_legacy.h"
#endif

#ifndef WC3_DEBUG
#define WC3_DEBUG 0
#endif

#ifndef WC3_WITH_ASBUILT_HLE
#define WC3_WITH_ASBUILT_HLE 0
#endif

#if WC3_DEBUG
#define TAG "wc3host"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#else
#define LOGI(...) ((void)0)
#define LOGE(...) ((void)0)
#endif

#if WC3_DEBUG && WC3_DEBUG_INPUT
#define IME_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3ime", __VA_ARGS__)
#define IME_LOGE(...) \
    __android_log_print(ANDROID_LOG_ERROR, "wc3ime", __VA_ARGS__)
#define INPUT_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3input", __VA_ARGS__)
#else
#define IME_LOG(...) ((void)0)
#define IME_LOGE(...) ((void)0)
#define INPUT_LOG(...) ((void)0)
#endif

#if WC3_DEBUG && WC3_DEBUG_GPU_DRIVERS
#define GPU_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "GPU_DRIVERS", __VA_ARGS__)
#else
#define GPU_LOG(...) ((void)0)
#endif

/* Present-scaling trace: what the launch bundle asked for and what reached the
 * environment.  This is the first half of the "grid enabled but the game is
 * still scaled smoothly" question; app_boot prints the second half. */
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#define SCALE_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3present", __VA_ARGS__)
#else
#define SCALE_LOG(...) ((void)0)
#endif

/* The Java trace uses the same tag, so one logcat filter sees the native
 * DirectShow gate and the Media3/FFmpeg player state on one timeline. */
#if WC3_DEBUG && WC3_DEBUG_MOVIE
#define MOVIE_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3movie", __VA_ARGS__)
#define MOVIE_LOGE(...) \
    __android_log_print(ANDROID_LOG_ERROR, "wc3movie", __VA_ARGS__)
#else
#define MOVIE_LOG(...) ((void)0)
#define MOVIE_LOGE(...) ((void)0)
#endif

/* Product CPU selection: main-thread pin and per-worker affinity. */
#if WC3_DEBUG && WC3_DEBUG_CPU
#define CPU_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3cpu", __VA_ARGS__)
#define CPU_LOGE(...) \
    __android_log_print(ANDROID_LOG_ERROR, "wc3cpu", __VA_ARGS__)
#else
#define CPU_LOG(...) ((void)0)
#define CPU_LOGE(...) ((void)0)
#endif

#include "host_shell_cpu.h"
#include "host_shell_overlay.h"
static void ime_read_insets(GameActivity *activity)
{
    if (!activity) return;

    ARect insets;
    memset(&insets, 0, sizeof insets);
    GameActivity_getWindowInsets(activity, GAMECOMMON_INSETS_TYPE_IME,
                                 &insets);
    const int bottom = insets.bottom > 0 ? (int)insets.bottom : 0;

    pthread_mutex_lock(&g_ime_lock);
    g_ime_inset_bottom = bottom;
    pthread_mutex_unlock(&g_ime_lock);

    IME_LOG("inset bottom=%d", bottom);
    ime_pan_update(activity);
}

static void ime_window_insets(GameActivity *activity)
{
    ime_read_insets(activity);
}

/* Called from the guest thread when the game focuses a text field.  CEditBox
 * is the only owner of pre-existing field text: the platform editor starts
 * empty on every show and receives only the characters typed through this
 * bridge.  Mirroring guest text into the IME would make the IME's own state
 * feedback look like a user edit and can insert stray characters into the
 * newly tapped field.  The hardware-only scheme keeps the soft keyboard
 * closed and lets the direct guest key path own text entry. */
static void ime_show(uint32_t field_id, const Wc3LegacyKeyboardRect *rect)
{
    (void)field_id;
    GameActivity *activity = host_activity();
    if (!activity) return;

    pthread_mutex_lock(&g_ime_lock);
    g_ime_active = 1;
    g_ime_rect_valid = rect != NULL;
    if (rect) g_ime_rect = *rect;
    ime_clear_locked();
    pthread_mutex_unlock(&g_ime_lock);

    /* The native reset and show requests travel through the same main-thread
     * work pipe, so the empty editor state is installed before the keyboard
     * opens in the touch schemes.  This is the as-built order.  A Java
     * runOnUiThread() reset uses a different queue, so its position relative
     * to showSoftInput() is not defined; keep the native pair. */
    GameTextInputState empty;
    memset(&empty, 0, sizeof empty);
    empty.text_UTF8 = "";
    empty.text_length = 0;
    empty.selection.start = 0;
    empty.selection.end = 0;
    empty.composingRegion.start = SPAN_UNDEFINED;
    empty.composingRegion.end = SPAN_UNDEFINED;
    GameActivity_setTextInputState(activity, &empty);
    /* The hardware-only scheme requires a physical keyboard and has no touch
     * surface; do not cover the game with the soft keyboard.  The guest field
     * still owns its text and receives direct WM_KEYDOWN/WM_CHAR input. */
    if (!g_keyboard_mouse_enabled) {
        GameActivity_showSoftInput(activity,
                                   GAMEACTIVITY_SHOW_SOFT_INPUT_IMPLICIT);
    }

    if (g_keyboard_mouse_enabled) {
        IME_LOG("show field=%08X rect=%s soft=off", field_id,
                rect ? "set" : "none");
    } else if (rect) {
        IME_LOG("show field=%08X rect=%.3f,%.3f..%.3f,%.3f",
                field_id, rect->left, rect->top, rect->right, rect->bottom);
    } else {
        IME_LOG("show field=%08X rect=none", field_id);
    }
    LOGI("IME show field=%08X empty", field_id);
    ime_pan_update(activity);
}

static void ime_hide(void)
{
    GameActivity *activity = host_activity();

    pthread_mutex_lock(&g_ime_lock);
    g_ime_active = 0;
    g_ime_rect_valid = 0;
    const int length = g_ime_text_len;
    (void)length;
    ime_clear_locked();
    pthread_mutex_unlock(&g_ime_lock);

    if (activity) {
        GameActivity_hideSoftInput(activity,
                                   GAMEACTIVITY_HIDE_SOFT_INPUT_NOT_ALWAYS);
    }
    IME_LOG("hide text=%d cleared", length);
    LOGI("IME hide requested (text=%d cleared)", length);
    ime_pan_update(activity);
}

static void ime_text_changed(GameActivity *activity,
                             const GameTextInputState *state)
{
    (void)activity;
    if (!state || !state->text_UTF8) return;

    const char *text = state->text_UTF8;
    int length = state->text_length;
    if (length < 0) length = (int)strlen(text);

    LOGI("IME text len=%d sel=%d..%d comp=%d..%d", length,
         state->selection.start, state->selection.end,
         state->composingRegion.start, state->composingRegion.end);

    pthread_mutex_lock(&g_ime_lock);
    if (!g_ime_active) {
        /* A late event from a hidden editor must not become a guest edit. */
        pthread_mutex_unlock(&g_ime_lock);
        IME_LOG("text ignored inactive len=%d", length);
        return;
    }

    /* The host editor is a staging buffer, not a copy of the guest field.  A
     * removal becomes the same Backspace the guest field already handles, and
     * additions become WM_CHAR units.  The guest field remains authoritative
     * for pre-existing text and for the caret. */
    Wc3LegacyTextDiff diff;
    wc3_legacy_text_diff(g_ime_text ? g_ime_text : "", g_ime_text_len,
                         text, length, &diff);
    for (int i = 0; i < diff.removed; i++)
        wc3_legacy_post_backspace();

    int pos = diff.new_start;
    while (pos < length) {
        uint16_t unit = 0;
        int step = wc3_legacy_mutf8_next(text, length, pos, &unit);
        if (step <= 0) break;
        pos += step;
        if (unit) wc3_legacy_post_char((uint32_t)unit);
    }

    if (ime_reserve_locked(length)) {
        memcpy(g_ime_text, text, (size_t)length);
        g_ime_text[length] = '\0';
        g_ime_text_len = length;
    } else {
        ime_clear_locked();
    }
    pthread_mutex_unlock(&g_ime_lock);

    LOGI("IME apply removed=%d added=%d", diff.removed, diff.added);
}

static bool ime_editor_action(GameActivity *activity, int action)
{
    (void)activity;
    if (action == IME_ACTION_DONE || action == IME_ACTION_GO ||
        action == IME_ACTION_SEND) {
        LOGI("IME editor action %d -> Enter", action);
        wc3_legacy_post_enter();
        return true;
    }
    return false;
}

/* Insets-based visibility is advisory only.  GameTextInput propagates text
 * changes even when this callback says the IME is invisible, because the
 * platform's keyboard-visibility state is unreliable.  The bridge tracks its
 * own show/hide lifetime and the editor state is reset by ime_show(). */
static void ime_visibility(GameActivity *activity, bool visible)
{
    wc3_legacy_set_keyboard_visible(visible ? 1 : 0);
    LOGI("IME visibility %d", visible ? 1 : 0);
    ime_read_insets(activity);
}

static void ime_text_event(void *context, const GameTextInputState *state)
{
    ime_text_changed((GameActivity *)context, state);
}

/* Called from Wc3GameActivity.onCreate() after super.onCreate() returns.
 * GameActivity starts android_main inside GameActivity_onCreate() and then
 * copies callbacks->onTextInputEvent into its GameTextInput object in
 * initializeNativeCode.  Writing that field from android_main races with the
 * one-time copy and can leave GameTextInput holding the default glue callback,
 * which only raises app->textInputState and never forwards text.  By the time
 * onCreate resumes, initializeNativeCode has finished, so this bind is
 * deterministic. */
static void ime_install(GameActivity *activity)
{
    if (!activity || !activity->callbacks) {
        LOGE("GameActivity callbacks are NULL; IME bridge unavailable");
        return;
    }

    GameActivityCallbacks *callbacks = activity->callbacks;
    callbacks->onTextInputEvent = ime_text_changed;
    callbacks->onEditorAction = ime_editor_action;
    callbacks->onSoftwareKeyboardVisibilityChanged = ime_visibility;
    callbacks->onWindowInsetsChanged = ime_window_insets;
    wc3_legacy_set_keyboard_bridge(ime_show, ime_hide);

    GameTextInput *input = GameActivity_getTextInput(activity);
    if (input)
        GameTextInput_setEventCallback(input, ime_text_event, activity);
    else
        LOGE("GameTextInput is NULL; IME text callback not bound");
    LOGI("IME callbacks installed");
}

static void ime_shutdown(struct android_app *app)
{
    wc3_legacy_set_keyboard_bridge(NULL, NULL);
    wc3_legacy_set_keyboard_visible(0);

    if (app && app->activity && app->activity->callbacks) {
        GameActivityCallbacks *callbacks = app->activity->callbacks;
        callbacks->onTextInputEvent = NULL;
        callbacks->onEditorAction = NULL;
        callbacks->onSoftwareKeyboardVisibilityChanged = NULL;
        callbacks->onWindowInsetsChanged = NULL;
    }

    pthread_mutex_lock(&g_ime_lock);
    ime_clear_locked();
    free(g_ime_text);
    g_ime_text = NULL;
    g_ime_text_len = 0;
    g_ime_text_cap = 0;
    g_ime_active = 0;
    g_ime_rect_valid = 0;
    g_ime_inset_bottom = 0;
    g_ime_pan_px = 0.0f;
    pthread_mutex_unlock(&g_ime_lock);

    if (app && app->activity)
        ime_request_pan_refresh(app->activity);
}

/* Deterministic IME callback registration from Wc3GameActivity.onCreate(),
 * after GameActivity's initializeNativeCode has installed its own callback.
 * game-activity 4.4.2's Java getGameActivityNativeHandle() is inverted and
 * returns 0 while the native handle is alive, so read the static nativeHandle
 * field directly. */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeImeInstall(JNIEnv *env, jobject thiz)
{
    jclass cls = (*env)->GetObjectClass(env, thiz);
    jfieldID fid = NULL;
    while (cls != NULL) {
        fid = (*env)->GetStaticFieldID(env, cls, "nativeHandle", "J");
        if (fid != NULL)
            break;
        (*env)->ExceptionClear(env);
        jclass super = (*env)->GetSuperclass(env, cls);
        (*env)->DeleteLocalRef(env, cls);
        cls = super;
    }
    if (fid == NULL) {
        LOGE("GameActivity nativeHandle field not found");
        return;
    }
    const jlong handle = (*env)->GetStaticLongField(env, cls, fid);
    (*env)->DeleteLocalRef(env, cls);
    ime_install((GameActivity *)(uintptr_t)handle);
}

/* The GameActivity input connection handles Backspace while its editor has
 * text and emits a state change that the diff translates.  When the editor is
 * empty it returns false and the key reaches the activity; this entry point
 * forwards the same Backspace messages a hardware keyboard would produce.  A
 * key-up is consumed without posting a second edit, so holding the key repeats
 * exactly once per key-down. */
JNIEXPORT jboolean JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeImeBackspace(
    JNIEnv *env, jobject thiz, jboolean down)
{
    (void)env;
    (void)thiz;

    pthread_mutex_lock(&g_ime_lock);
    const int active = g_ime_active;
    pthread_mutex_unlock(&g_ime_lock);
    if (!active)
        return JNI_FALSE;

    if (down) {
        wc3_legacy_post_backspace();
        IME_LOG("backspace");
    }
    return JNI_TRUE;
}

/* In the hardware-only scheme Back is consumed by the activity so Android
 * does not finish the game; the same signal is handed to the guest as Escape,
 * which is the Warcraft menu key.  This one direct JNI call is the exception
 * to the GameActivity buffer path because GameActivity's own key-down
 * currently falls through to AppCompatActivity.onKeyDown(), which finishes
 * the activity.  Touch schemes keep the normal Back/IME behavior. */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeKeyEvent(
    JNIEnv *env, jclass clazz, jint vk, jboolean down)
{
    (void)env;
    (void)clazz;
#if WC3_WITH_ASBUILT_HLE
    wc3_legacy_key_event((int)vk, down ? 1 : 0);
    INPUT_LOG("direct key vk=%02X %s", (int)vk, down ? "down" : "up");
#else
    (void)vk;
    (void)down;
#endif
}

/* Focus loss (notification shade, dialog, another window) may eat the key-up.
 * Keep the JNI callback free of host state and HLE calls: raise a flag, wake
 * android_main, and let the input drain release the guest on its own thread. */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeReleaseInput(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;
    atomic_store_explicit(&g_hw_release_requested, 1, memory_order_release);
    if (g_app && g_app->looper) ALooper_wake(g_app->looper);
}

static void haptics_init(struct android_app *app)
{
    if (g_haptics_ready || !app || !app->activity ||
        !app->activity->vm || !app->activity->javaGameActivity)
        return;

    JavaVM *vm = app->activity->vm;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return;
        attached = 1;
    }
    if (haptics_android_init(env, vm, app->activity->javaGameActivity) == 0)
        g_haptics_ready = 1;
    if (attached) (*vm)->DetachCurrentThread(vm);
}

static void host_haptic_sink(int effect, void *user)
{
    (void)user;
    if (g_haptics_ready) haptics_android_perform(effect);
}

/* The controls layer and the legacy action layer must agree on which VK a
 * profile keycode means.  The legacy table is the single owner of that
 * mapping; this wrapper only adapts its user pointer parameter. */
static int host_key_vk_map(int keycode, void *user)
{
    (void)user;
    return overlay_actions_keycode_to_vk(keycode);
}

/* A rejected transition is retried only after the published bits change, not
 * on every touch wake. */
static uint32_t g_switch_rejected_bits;
static int g_switch_rejected;

/*
 * Apply one exact guest-state transition on the input thread.  The wake is a
 * signal only; the state bits are the source of truth.  If a finger is still
 * live the switch waits for the next wake (the touch-up is one), so a profile
 * is never swapped under an active gesture.
 */
static void input_apply_game_state_mode(void)
{
    uint32_t bits = wc3_game_state_get();
    Wc3OverlayMode want = wc3_overlay_mode_for_state(bits);
    if (want == controls_overlay_mode()) {
        g_switch_rejected = 0;
        return;
    }
    if (g_switch_rejected && bits == g_switch_rejected_bits) return;
    /* Drain ran above; a non-empty ring means another control event arrived
     * while this loop was busy.  Switch only when the queue is empty too. */
    if (!input_ring_is_empty(&g_touch_ring)) return;
    if (!controls_switch_safe()) return;

    int rc = controls_set_overlay_mode(want);
    if (rc == 0) {
        g_switch_rejected = 0;
        if (visual_rebuild_layout(g_input_width, g_input_height) != 0)
            OVERLAY_LOGE("overlay rebuild after mode switch failed");
        return;
    }
    if (rc == -2) return;
    g_switch_rejected = 1;
    g_switch_rejected_bits = bits;
    OVERLAY_LOGE("overlay mode switch rejected: %s", controls_last_error());
}

static void *input_thread_main(void *arg)
{
    (void)arg;
    WC3_TRACE_THREAD_NAME("wc3-input");
    haptics_android_attach_thread();
    while (!atomic_load_explicit(&g_input_stop, memory_order_acquire)) {
        uint64_t now = host_now_ms();
        {
            WC3_TRACE_SCOPE("wc3.input.drain");
            input_adapter_drain(&g_input_adapter, now);
        }
        input_apply_game_state_mode();
        const Wc3InputAdapterStats *input_stats =
            input_adapter_stats(&g_input_adapter);
        /* A move-only batch is published only when the engine marked the
         * overlay dirty.  Down/up/cancel keep the input-event fallback so a
         * missing mark can never leave a control stuck on screen. */
        int visual_dirty = controls_visual_dirty() ||
                           (input_stats && input_stats->last_control_events > 0);
        int pending_visual = 0;
        if (visual_dirty) {
            WC3_TRACE_SCOPE("wc3.input.publish");
            publish_visual();
            /* A failed sync or an unavailable snapshot must be retried even
             * when the engine has no timer left to wake the input thread. */
            pending_visual = controls_visual_dirty();
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        else {
            g_dbg_publish_skipped++;
            if ((g_dbg_publish_skipped % 600u) == 0u) {
                OVERLAY_LOGI("overlay idle publish skips=%u",
                             g_dbg_publish_skipped);
            }
        }
#endif

        uint64_t deadline = input_adapter_next_deadline_ms(&g_input_adapter,
                                                           now);
        int timeout = -1;
        if (deadline != 0) {
            uint64_t after = host_now_ms();
            timeout = deadline > after ? (int)(deadline - after) : 0;
            if (timeout > 1000) timeout = 1000;
        }
        if (pending_visual && (timeout < 0 || timeout > 16))
            timeout = 16;
        /* timeout == -1 is the idle state: block until a touch or stop. */
        input_wake_wait(g_input_wake, timeout);
    }
    haptics_android_detach_thread();
    return NULL;
}

/*
 * The wake object is process-lifetime.  Guest threads can call the state
 * callback concurrently with overlay_input_stop(); destroying and NULLing the
 * wake here would leave a loaded pointer in notify_wake() pointing at freed
 * memory.  One eventfd for the process is cheaper than that race.
 */
static void game_state_wake(void *user)
{
    (void)user;
    Wc3InputWake *wake = g_input_wake;
    if (wake) input_wake_signal(wake);
}

static void apply_initial_game_state_mode(void)
{
    Wc3OverlayMode want =
        wc3_overlay_mode_for_state(wc3_game_state_get());
    if (want == controls_overlay_mode()) return;
    if (controls_set_overlay_mode(want) != 0) {
        OVERLAY_LOGE("initial overlay mode rejected: %s",
                     controls_last_error());
    }
}

/*
 * The live display density (densityDpi / 160).  GameActivity keeps app->config
 * in sync with the activity configuration, including a user density override,
 * so this is the same value Java's DisplayMetrics reports.  A dp gesture
 * threshold must be converted with it: a fixed pixel count would fire at a
 * different physical distance on every screen.
 */
static float host_display_density(void)
{
    const int dpi = (g_app && g_app->config)
                        ? AConfiguration_getDensity(g_app->config)
                        : 0;
    return dpi > 0 ? (float)dpi / 160.0f : 1.0f;
}

static int overlay_input_start(int width, int height)
{
    if (width <= 0 || height <= 0) return -1;
    /* Hardware-only scheme: no touch overlay, controls engine, haptics or
     * input thread is ever created.  A stale engine can only come from an
     * activity recreation, so stop it once and stay dormant. */
    if (g_keyboard_mouse_enabled) {
        if (atomic_load_explicit(&g_input_ready, memory_order_acquire))
            overlay_input_stop();
        return 0;
    }
    /* The D-pad toggle changes the engine element list, so it must be known
     * before the first profile apply and before a resize reapplies it. */
    controls_set_show_dpad(g_show_dpad != 0);
    /* The command-card gesture trigger is authored in dp; publish the live
     * density before the profile configure step converts it to pixels. */
    controls_set_display_density(host_display_density());
    if (atomic_load_explicit(&g_input_ready, memory_order_acquire)) {
        if (width == g_input_width && height == g_input_height) return 0;
        overlay_input_stop();
    }

#if WC3_WITH_ASBUILT_HLE
    overlay_actions_init(width, height);
    overlay_actions_set_haptic_sink(host_haptic_sink, NULL);
    controls_set_action_sink(overlay_actions_handle, NULL);
    controls_set_direct_touch_sink(wc3_hle_direct_touch_enqueue, NULL);
    controls_set_key_signal_vk_map(host_key_vk_map, NULL);
    controls_set_direct_touch_route_gate(host_direct_touch_route_gate, NULL);
    controls_set_direct_touch_portrait_gate(host_direct_touch_portrait_gate,
                                            NULL);
    controls_set_direct_touch_minimap_gate(host_direct_touch_minimap_gate,
                                           NULL);
    controls_set_direct_touch_minimap_button_gate(
        host_direct_touch_minimap_button_gate, NULL);
    controls_set_direct_touch_beacon_gate(host_direct_touch_beacon_gate,
                                          NULL);
    controls_set_direct_touch_command_gate(host_direct_touch_command_gate,
                                           NULL);
    controls_set_direct_touch_grid_gate(host_direct_touch_grid_gate, NULL);
    controls_set_direct_touch_inventory_gate(
        host_direct_touch_inventory_gate, NULL);
    controls_set_direct_touch_hero_gate(host_direct_touch_hero_gate, NULL);
    controls_set_direct_touch_peon_gate(host_direct_touch_peon_gate, NULL);
    controls_set_direct_touch_haptic_sink(host_haptic_sink, NULL);
#else
    controls_set_action_sink(NULL, NULL);
    controls_set_direct_touch_sink(NULL, NULL);
    controls_set_key_signal_vk_map(NULL, NULL);
    controls_set_direct_touch_haptic_sink(NULL, NULL);
    controls_set_direct_touch_route_gate(NULL, NULL);
    controls_set_direct_touch_portrait_gate(NULL, NULL);
    controls_set_direct_touch_minimap_gate(NULL, NULL);
    controls_set_direct_touch_minimap_button_gate(NULL, NULL);
    controls_set_direct_touch_beacon_gate(NULL, NULL);
    controls_set_direct_touch_command_gate(NULL, NULL);
    controls_set_direct_touch_grid_gate(NULL, NULL);
    controls_set_direct_touch_inventory_gate(NULL, NULL);
    controls_set_direct_touch_hero_gate(NULL, NULL);
    controls_set_direct_touch_peon_gate(NULL, NULL);
#endif

    /* A surface resize must not throw away the current FULL/SIMPLE/SIMPLE_ESC
     * layout or its transform.  controls_resize() rebuilds the active profile
     * at the new size; only the first start parses the authored profile. */
    int controls_ready = 0;
    if (controls_layout_id() != 0) {
        if (controls_resize(width, height) == 0) {
            controls_ready = 1;
        } else {
            OVERLAY_LOGE("controls resize failed: %s",
                         controls_last_error());
        }
    }
    if (!controls_ready) {
        char *profile = load_controls_profile();
        if (!profile) {
            OVERLAY_LOGE("controls profile missing; using the one-finger fallback");
            controls_set_action_sink(NULL, NULL);
            controls_set_direct_touch_sink(NULL, NULL);
            controls_set_key_signal_vk_map(NULL, NULL);
            controls_set_direct_touch_haptic_sink(NULL, NULL);
#if WC3_WITH_ASBUILT_HLE
            overlay_actions_set_haptic_sink(NULL, NULL);
#endif
            return -1;
        }
        if (controls_init_ex(profile, width, height,
                             g_double_tap_gestures != 0,
                             g_double_tap_timeout_ms,
                             g_long_press_timeout_ms,
                             g_tap_click_delay_ms) != 0) {
            OVERLAY_LOGE("controls init failed: %s", controls_last_error());
            free(profile);
            controls_set_action_sink(NULL, NULL);
            controls_set_direct_touch_sink(NULL, NULL);
            controls_set_key_signal_vk_map(NULL, NULL);
            controls_set_direct_touch_haptic_sink(NULL, NULL);
#if WC3_WITH_ASBUILT_HLE
            overlay_actions_set_haptic_sink(NULL, NULL);
#endif
            return -1;
        }
        free(profile);
    }

    /* The product opacity is a product setting, not a profile property, so it
     * is applied to the controls layer after the profile is parsed and before
     * the first overlay snapshot is built. */
    controls_set_opacity_percent(g_overlay_opacity_percent);
    controls_set_direct_touch_enabled(g_direct_touch_enabled != 0);

    /* The first published overlay must already match the exact current guest
     * state; otherwise a menu would flash the gameplay profile. */
    apply_initial_game_state_mode();

    if (visual_initialize(width, height) != 0)
        OVERLAY_LOGE("overlay visual initialization failed; input continues");

    input_ring_init(&g_touch_ring);
    if (!g_input_wake) g_input_wake = input_wake_create();
    if (!g_input_wake) {
        OVERLAY_LOGE("cannot create the controls wake primitive");
        controls_cancel_all();
#if WC3_WITH_ASBUILT_HLE
        overlay_actions_release_all();
#endif
        controls_set_action_sink(NULL, NULL);
        controls_set_direct_touch_sink(NULL, NULL);
        controls_set_key_signal_vk_map(NULL, NULL);
        controls_set_direct_touch_haptic_sink(NULL, NULL);
#if WC3_WITH_ASBUILT_HLE
        overlay_actions_set_haptic_sink(NULL, NULL);
#endif
        input_ring_destroy(&g_touch_ring);
        visual_destroy();
        return -1;
    }

    wc3_game_state_set_wake(game_state_wake, NULL);
    input_adapter_init(&g_input_adapter, &g_touch_ring);
    g_input_width = width;
    g_input_height = height;
    atomic_store_explicit(&g_input_stop, 0, memory_order_release);

    if (pthread_create(&g_input_thread, NULL, input_thread_main, NULL) != 0) {
        OVERLAY_LOGE("cannot start the controls input thread");
        wc3_game_state_set_wake(NULL, NULL);
        controls_cancel_all();
#if WC3_WITH_ASBUILT_HLE
        overlay_actions_release_all();
#endif
        controls_set_action_sink(NULL, NULL);
        controls_set_direct_touch_sink(NULL, NULL);
        controls_set_key_signal_vk_map(NULL, NULL);
        controls_set_direct_touch_haptic_sink(NULL, NULL);
#if WC3_WITH_ASBUILT_HLE
        overlay_actions_set_haptic_sink(NULL, NULL);
#endif
        input_ring_destroy(&g_touch_ring);
        visual_destroy();
        return -1;
    }
    g_input_thread_started = 1;
    atomic_store_explicit(&g_input_ready, 1, memory_order_release);
    OVERLAY_LOGI("controls ready %dx%d (ring -> adapter -> engine)", width,
                 height);
    return 0;
}

static void overlay_input_stop(void)
{
    if (!atomic_exchange_explicit(&g_input_ready, 0, memory_order_acq_rel)) {
        hardware_input_release_all();
        wc3_game_state_set_wake(NULL, NULL);
        visual_destroy();
        return;
    }
    atomic_store_explicit(&g_input_stop, 1, memory_order_release);
    if (g_input_wake) input_wake_signal(g_input_wake);
    if (g_input_thread_started) {
        pthread_join(g_input_thread, NULL);
        g_input_thread_started = 0;
    }

    wc3_game_state_set_wake(NULL, NULL);
    controls_cancel_all();
#if WC3_WITH_ASBUILT_HLE
    overlay_actions_release_all();
#endif
    hardware_input_release_all();
    controls_set_action_sink(NULL, NULL);
    controls_set_direct_touch_sink(NULL, NULL);
    controls_set_key_signal_vk_map(NULL, NULL);
    controls_set_direct_touch_haptic_sink(NULL, NULL);
#if WC3_WITH_ASBUILT_HLE
    overlay_actions_set_haptic_sink(NULL, NULL);
#endif
    input_ring_destroy(&g_touch_ring);
    visual_destroy();
    g_input_width = 0;
    g_input_height = 0;
    OVERLAY_LOGI("controls stopped");
}

static int queue_touch(Wc3TouchPhase phase, int32_t pointer_id, float x,
                       float y, uint64_t event_time_ms)
{
    WC3_TRACE_SCOPE("wc3.input.queue");
    if (!atomic_load_explicit(&g_input_ready, memory_order_acquire) ||
        !g_input_wake)
        return -1;
    Wc3TouchEvent event;
    memset(&event, 0, sizeof event);
    event.event_time_ms = event_time_ms ? event_time_ms : host_now_ms();
    event.pointer_id = pointer_id;
    event.x = x;
    event.y = y;
    event.phase = (uint8_t)phase;
    int rc = input_ring_push(&g_touch_ring, &event);
    input_wake_signal(g_input_wake);
    return rc;
}

static void *boot_thread(void *arg)
{
    (void)arg;
    /* This is the guest main thread: wc3_app_boot_start() runs the game here.
     * Keep it on the most performant selected core for the whole session. */
    pin_game_main_thread();
    /* android_main can run before Android promotes the process to its
     * foreground cpuset.  Re-read the live cpuset here, with the surface
     * present and the activity resumed; a narrow startup snapshot (for
     * example 0-2) would otherwise leave the policy off for the whole
     * session even though the main pin succeeds.  This runs before the guest
     * main starts, so later guest, DXVK and audio threads see the result. */
    wc3_affinity_refresh(read_main_cpu_env());
    /* Register this tid before the supervisor's first scan: the scan must
     * never move the main thread off its core, even for an instant. */
    wc3_affinity_set_main_tid((int)syscall(__NR_gettid));
    wc3_affinity_start_supervisor();
    ANativeWindow *window = NULL;
    uint32_t width = 0;
    uint32_t height = 0;
    WC3_TRACE_THREAD_NAME("wc3-boot");
    WC3_TRACE_SCOPE("wc3.boot.thread");

    /* GameActivity can replace the starting surface once the activity is laid
     * out.  The pointer must still survive one settle interval, but a surface
     * published before this thread starts has already done so: sleep only for
     * the remaining part of that interval instead of always waiting 300 ms. */
    int stable = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        pthread_mutex_lock(&g_window_lock);
        window = g_window;
        width = g_surface_w;
        height = g_surface_h;
        uint64_t since = g_window_since_ms;
        pthread_mutex_unlock(&g_window_lock);

        if (!window || !width || !height) {
            usleep(WINDOW_SETTLE_MS * 1000u);
            continue;
        }

        uint64_t remaining = wc3_window_settle_remaining_ms(
            since, host_now_ms(), WINDOW_SETTLE_MS);
        if (remaining == 0u) {
            stable = 1;
            break;
        }
        usleep((useconds_t)(remaining * 1000u));
    }
    if (!stable || !window || !width || !height) {
        LOGE("no stable ANativeWindow for the guest");
        return NULL;
    }

    int rc = wc3_app_boot_start(g_data_dir, g_state_dir, window, width, height,
                                g_game_mode);
    if (rc != 0)
        LOGE("guest boot failed: %d", rc);
    return NULL;
}

static void on_app_cmd(struct android_app *app, int32_t cmd)
{
    switch (cmd) {
    case APP_CMD_INIT_WINDOW:
        wc3_android_surface_set_window(app->window);
        if (app->window) {
            uint32_t width = (uint32_t)ANativeWindow_getWidth(app->window);
            uint32_t height = (uint32_t)ANativeWindow_getHeight(app->window);
            pthread_mutex_lock(&g_window_lock);
            g_window = app->window;
            g_surface_w = width;
            g_surface_h = height;
            g_window_since_ms = host_now_ms();
            pthread_mutex_unlock(&g_window_lock);
            /* Republish every replacement surface to the DXVK shim.  Without
             * this, Present keeps skipping frames after the activity comes
             * back because its window slot was cleared on TERM_WINDOW. */
            wc3_legacy_set_screen_size(width, height);
            wc3_android_set_window(app->window, width, height);
            if (wc3_android_set_surface_size(width, height) != 0)
                LOGE("setBuffersGeometry(%ux%u) failed", width, height);
#if WC3_DEBUG
            const Wc3Platform *platform = wc3_platform();
            uintptr_t surface = 0;
            if (platform && platform->surface.acquire &&
                platform->surface.acquire(platform->surface.ctx, &surface) ==
                    0) {
                LOGI("surface acquire %p", (void *)surface);
                platform->surface.release(platform->surface.ctx, surface);
            } else {
                LOGI("surface acquire failed");
            }
#endif
            LOGI("window %ux%u", width, height);
            overlay_input_start((int)width, (int)height);
            ime_pan_update(app->activity);
#if WC3_WITH_ASBUILT_HLE
            if (!g_boot_started && g_data_dir[0]) {
                g_boot_started = 1;
                if (pthread_create(&g_boot_thread, NULL, boot_thread, NULL) != 0) {
                    g_boot_started = 0;
                    LOGE("cannot start guest thread");
                }
            }
#endif
        } else {
            LOGE("APP_CMD_INIT_WINDOW without a window");
        }
        break;
    case APP_CMD_PAUSE:
        /* A captured mouse can be released while a button is held.  Clear the
         * host mirror and the guest state before the activity stops receiving
         * events, otherwise the button would stay down after resume. */
        hardware_input_release_all();
        /* fall through */
    case APP_CMD_STOP:
    case APP_CMD_SAVE_STATE:
        /* The activity may be finished or killed without the game's own quit
         * path.  Ask the guest thread to persist its in-memory preferences at
         * the next message-pump boundary; this also covers settings the player
         * changed but did not explicitly apply. */
        wc3_android_request_settings_save();
        break;
    case APP_CMD_TERM_WINDOW: {
        ANativeWindow *window;
        wc3_android_request_settings_save();
        ime_hide();
        overlay_input_stop();
        pthread_mutex_lock(&g_window_lock);
        window = g_window;
        g_window = NULL;
        g_surface_w = 0;
        g_surface_h = 0;
        g_window_since_ms = 0;
        pthread_mutex_unlock(&g_window_lock);
        if (!window)
            window = app->window;
        if (window)
            wc3_android_clear_window(window);
        wc3_android_surface_set_window(NULL);
        LOGI("window terminated");
        break;
    }
    case APP_CMD_WINDOW_RESIZED:
        wc3_android_surface_set_window(app->window);
        if (app->window) {
            uint32_t width = (uint32_t)ANativeWindow_getWidth(app->window);
            uint32_t height = (uint32_t)ANativeWindow_getHeight(app->window);
            pthread_mutex_lock(&g_window_lock);
            g_window = app->window;
            g_surface_w = width;
            g_surface_h = height;
            g_window_since_ms = host_now_ms();
            pthread_mutex_unlock(&g_window_lock);
            wc3_legacy_set_screen_size(width, height);
            wc3_android_set_window(app->window, width, height);
            if (wc3_android_set_surface_size(width, height) != 0)
                LOGE("setBuffersGeometry(%ux%u) failed", width, height);
            const Wc3Platform *platform = wc3_platform();
            if (platform && platform->surface.resize) {
                platform->surface.resize(platform->surface.ctx, width, height);
            }
            overlay_input_start((int)width, (int)height);
            LOGI("window resized %ux%u", width, height);
            ime_pan_update(app->activity);
        }
        break;
    case APP_CMD_CONFIG_CHANGED:
        /* Density is part of the configuration, and the manifest handles
         * the change without recreating the activity.  Republish it so a
         * mid-session display-size/density change moves the 6 dp gesture
         * trigger with the screen instead of leaving a stale value. */
        controls_set_display_density(host_display_density());
#if WC3_DEBUG && WC3_DEBUG_INPUT
        LOGI("configuration density %.2f", (double)host_display_density());
#endif
        break;
    case APP_CMD_DESTROY: {
        ANativeWindow *window;
        wc3_android_request_settings_save();
        ime_hide();
        overlay_input_stop();
        overlay_stop();
        pthread_mutex_lock(&g_window_lock);
        window = g_window;
        g_window = NULL;
        g_surface_w = 0;
        g_surface_h = 0;
        g_window_since_ms = 0;
        pthread_mutex_unlock(&g_window_lock);
        if (!window)
            window = app->window;
        if (window)
            wc3_android_clear_window(window);
        wc3_android_surface_set_window(NULL);
        LOGI("destroy requested");
        break;
    }
    default:
        break;
    }
}

/*
 * Input path.  GameActivity's native glue buffers motion/key events on the
 * activity thread; this thread drains that buffer.  Touch keeps using the
 * platform's lock-free SPSC mailbox and the touch engine.  A hardware mouse or
 * keyboard is a direct guest device: it posts the Win32 message through the
 * HLE on this same drain pass, with no recognizer and no deferred click.  It
 * never calls the guest dispatcher.
 */
static int32_t pointer_coord(float value)
{
    if (value != value) return 0;
    if (value >= 2147483520.0f) return INT32_MAX;
    if (value <= -2147483648.0f) return INT32_MIN;
    return (int32_t)lrintf(value);
}

static uint64_t motion_time_ns(int64_t java_milliseconds)
{
    if (java_milliseconds <= 0) return 0;
    return (uint64_t)java_milliseconds * 1000000ull;
}

#if !WC3_WITH_ASBUILT_HLE
static uint64_t key_time_ns(int64_t nanoseconds)
{
    return nanoseconds > 0 ? (uint64_t)nanoseconds : 0;
}
#endif

/*
 * A hardware mouse is not a touch gesture.  Its events bypass the direct-touch
 * recognizer and the platform mailbox: the Win32 message is queued from the
 * same drain pass that already ran because of the input wake.  That is the
 * shortest path the current architecture allows without calling guest code
 * from the Android UI thread.
 */
static int motion_is_hardware_mouse(const GameActivityMotionEvent *motion)
{
    if (!motion) return 0;
    const int32_t source = motion->source;
    if ((source & AINPUT_SOURCE_MOUSE) == AINPUT_SOURCE_MOUSE)
        return 1;
    if ((source & AINPUT_SOURCE_MOUSE_RELATIVE) ==
        AINPUT_SOURCE_MOUSE_RELATIVE)
        return 1;
    return motion->pointerCount > 0 &&
           motion->pointers[0].toolType == AMOTION_EVENT_TOOL_TYPE_MOUSE;
}

#if WC3_WITH_ASBUILT_HLE
/*
 * Android keycodes to the Windows VK values the guest already consumes.
 * Letters, digits, function keys and the numeric keypad are contiguous.  The
 * switch owns the layout-dependent keys; the returned VK is always the
 * unshifted US key, matching hle_key_char_for_state().
 */
static int android_keycode_to_vk(int keycode)
{
    if (keycode >= AKEYCODE_A && keycode <= AKEYCODE_Z)
        return 'A' + (keycode - AKEYCODE_A);
    if (keycode >= AKEYCODE_0 && keycode <= AKEYCODE_9)
        return '0' + (keycode - AKEYCODE_0);
    if (keycode >= AKEYCODE_F1 && keycode <= AKEYCODE_F12)
        return 0x70 + (keycode - AKEYCODE_F1);
    if (keycode >= AKEYCODE_NUMPAD_0 && keycode <= AKEYCODE_NUMPAD_9)
        return 0x60 + (keycode - AKEYCODE_NUMPAD_0);

    switch (keycode) {
    case AKEYCODE_ESCAPE:
    case AKEYCODE_BACK:          return 0x1B; /* VK_ESCAPE */
    case AKEYCODE_DEL:           return 0x08; /* VK_BACK */
    case AKEYCODE_TAB:           return 0x09;
    case AKEYCODE_ENTER:
    case AKEYCODE_NUMPAD_ENTER:
    case AKEYCODE_DPAD_CENTER:   return 0x0D; /* VK_RETURN */
    case AKEYCODE_SHIFT_LEFT:    return 0xA0;
    case AKEYCODE_SHIFT_RIGHT:   return 0xA1;
    case AKEYCODE_CTRL_LEFT:     return 0xA2;
    case AKEYCODE_CTRL_RIGHT:    return 0xA3;
    case AKEYCODE_ALT_LEFT:      return 0xA4;
    case AKEYCODE_ALT_RIGHT:     return 0xA5;
    case AKEYCODE_META_LEFT:     return 0x5B;
    case AKEYCODE_META_RIGHT:    return 0x5C;
    case AKEYCODE_MENU:          return 0x5D; /* VK_APPS */
    case AKEYCODE_SPACE:         return 0x20;
    case AKEYCODE_CAPS_LOCK:     return 0x14;
    case AKEYCODE_NUM_LOCK:      return 0x90;
    case AKEYCODE_SCROLL_LOCK:   return 0x91;
    case AKEYCODE_SYSRQ:         return 0x2C;
    case AKEYCODE_BREAK:         return 0x13;
    case AKEYCODE_SLEEP:         return 0x5F;
    case AKEYCODE_INSERT:        return 0x2D;
    case AKEYCODE_FORWARD_DEL:   return 0x2E;
    case AKEYCODE_MOVE_HOME:     return 0x24;
    case AKEYCODE_MOVE_END:      return 0x23;
    case AKEYCODE_PAGE_UP:       return 0x21;
    case AKEYCODE_PAGE_DOWN:     return 0x22;
    case AKEYCODE_DPAD_UP:       return 0x26;
    case AKEYCODE_DPAD_DOWN:     return 0x28;
    case AKEYCODE_DPAD_LEFT:     return 0x25;
    case AKEYCODE_DPAD_RIGHT:    return 0x27;
    case AKEYCODE_CLEAR:         return 0x0C;
    case AKEYCODE_GRAVE:         return 0xC0; /* VK_OEM_3 */
    case AKEYCODE_MINUS:         return 0xBD; /* VK_OEM_MINUS */
    case AKEYCODE_EQUALS:
    case AKEYCODE_PLUS:
    case AKEYCODE_NUMPAD_EQUALS: return 0xBB; /* VK_OEM_PLUS */
    case AKEYCODE_LEFT_BRACKET:  return 0xDB; /* VK_OEM_4 */
    case AKEYCODE_RIGHT_BRACKET: return 0xDD; /* VK_OEM_6 */
    case AKEYCODE_BACKSLASH:     return 0xDC; /* VK_OEM_5 */
    case AKEYCODE_SEMICOLON:     return 0xBA; /* VK_OEM_1 */
    case AKEYCODE_APOSTROPHE:    return 0xDE; /* VK_OEM_7 */
    case AKEYCODE_COMMA:
    case AKEYCODE_NUMPAD_COMMA:  return 0xBC; /* VK_OEM_COMMA */
    case AKEYCODE_PERIOD:        return 0xBE; /* VK_OEM_PERIOD */
    case AKEYCODE_SLASH:         return 0xBF; /* VK_OEM_2 */
    case AKEYCODE_STAR:          return 0x6A; /* VK_MULTIPLY */
    case AKEYCODE_NUMPAD_ADD:    return 0x6B;
    case AKEYCODE_NUMPAD_SUBTRACT: return 0x6D;
    case AKEYCODE_NUMPAD_MULTIPLY: return 0x6A;
    case AKEYCODE_NUMPAD_DIVIDE: return 0x6F;
    case AKEYCODE_NUMPAD_DOT:    return 0x6E;
    default:                     return 0;
    }
}
#endif /* WC3_WITH_ASBUILT_HLE */

static void hardware_mouse_clear_state(void)
{
    g_hw_mouse_buttons = 0;
    g_hw_mouse_relative = 0;
    g_hw_wheel_accum = 0.0f;
}

static void hardware_input_release_all(void)
{
    hardware_mouse_clear_state();
#if WC3_WITH_ASBUILT_HLE
    wc3_legacy_release_all();
#endif
}

static void hardware_mouse_post_position(float x, float y)
{
    const float width = g_surface_w > 1u ? (float)g_surface_w : 1.0f;
    const float height = g_surface_h > 1u ? (float)g_surface_h : 1.0f;

    if (x != x) x = 0.0f;
    if (y != y) y = 0.0f;
    if (x < 0.0f) x = 0.0f;
    if (y < 0.0f) y = 0.0f;
    if (x > width - 1.0f) x = width - 1.0f;
    if (y > height - 1.0f) y = height - 1.0f;

    g_hw_mouse_x = x;
    g_hw_mouse_y = y;
    g_hw_mouse_valid = 1;

#if WC3_WITH_ASBUILT_HLE
    /* Use the full surface range, not [0, surface_w): the hardware cursor
     * must be able to reach the last guest pixel and the screen edge. */
    const float nx = g_surface_w > 1u
                         ? x / ((float)g_surface_w - 1.0f)
                         : 0.5f;
    const float ny = g_surface_h > 1u
                         ? y / ((float)g_surface_h - 1.0f)
                         : 0.5f;
    wc3_legacy_mouse_move(nx, ny);
#endif
}

/*
 * The first captured event has no absolute coordinate.  Start from the guest
 * cursor itself instead of jumping to the surface centre, so capture can be
 * lost and regained without moving the pointer in the game.
 */
static void hardware_mouse_ensure_position(void)
{
    if (g_hw_mouse_valid) return;

#if WC3_WITH_ASBUILT_HLE
    int guest_x = 0;
    int guest_y = 0;
    int guest_w = 0;
    int guest_h = 0;
    wc3_legacy_mouse_position(&guest_x, &guest_y, &guest_w, &guest_h);
    if (guest_w > 1 && guest_h > 1 && g_surface_w > 1u && g_surface_h > 1u) {
        if (guest_x < 0) guest_x = 0;
        if (guest_y < 0) guest_y = 0;
        if (guest_x > guest_w - 1) guest_x = guest_w - 1;
        if (guest_y > guest_h - 1) guest_y = guest_h - 1;
        g_hw_mouse_x = (float)guest_x * ((float)g_surface_w - 1.0f) /
                       ((float)guest_w - 1.0f);
        g_hw_mouse_y = (float)guest_y * ((float)g_surface_h - 1.0f) /
                       ((float)guest_h - 1.0f);
        g_hw_mouse_valid = 1;
        return;
    }
#endif

    g_hw_mouse_x = g_surface_w > 1u ? (float)g_surface_w * 0.5f : 0.0f;
    g_hw_mouse_y = g_surface_h > 1u ? (float)g_surface_h * 0.5f : 0.0f;
    g_hw_mouse_valid = 1;
}

static void hardware_mouse_update_button(int button, int down)
{
    const uint32_t bit = 1u << (unsigned)button;
    if (down) {
        if (g_hw_mouse_buttons & bit) return;
        g_hw_mouse_buttons |= bit;
    } else {
        if (!(g_hw_mouse_buttons & bit)) return;
        g_hw_mouse_buttons &= ~bit;
    }

#if WC3_WITH_ASBUILT_HLE
    /* 0 left, 1 middle, 2 right: the same logical buttons the touch path and
     * the Win32 mouse_event imports use.  The HLE raises the logical state at
     * press time and clears it when the UP message is dispatched, so a short
     * click is never lost between game ticks. */
    wc3_legacy_mouse_button_ex(button, down);
#endif
    INPUT_LOG("mouse button %d %s", button, down ? "down" : "up");
}

static void hardware_mouse_wheel(float vscroll)
{
    if (vscroll != vscroll || vscroll == 0.0f) return;
    g_hw_wheel_accum += vscroll;

    int notches = 0;
    while (g_hw_wheel_accum >= 1.0f) {
        g_hw_wheel_accum -= 1.0f;
        notches++;
    }
    while (g_hw_wheel_accum <= -1.0f) {
        g_hw_wheel_accum += 1.0f;
        notches--;
    }
    if (!notches) return;

#if WC3_WITH_ASBUILT_HLE
    /* Android reports one wheel notch as 1.0; Win32 WHEEL_DELTA is 120. */
    wc3_legacy_mouse_wheel(notches * 120);
#endif
    INPUT_LOG("mouse wheel %d", notches * 120);
}

static void hardware_mouse_process(const GameActivityMotionEvent *motion)
{
    if (!motion) return;

    const int32_t action = motion->action & AMOTION_EVENT_ACTION_MASK;
    const int relative =
        (motion->source & AINPUT_SOURCE_MOUSE_RELATIVE) ==
        AINPUT_SOURCE_MOUSE_RELATIVE;
    const GameActivityPointerAxes *pointer =
        motion->pointerCount ? &motion->pointers[0] : NULL;

    if (action == AMOTION_EVENT_ACTION_CANCEL) {
        /* Capture was lost (focus change, activity switch).  Android may not
         * deliver the matching key/button ups to this window, so clear every
         * guest input state instead of waiting for them. */
        hardware_input_release_all();
        return;
    }

    /* A resize (rotation, multi-window) changes the surface pixel scale.  The
     * mirror coordinates belong to the old surface, so re-read the guest
     * cursor before applying another relative delta. */
    if (g_hw_mouse_surface_w != g_surface_w ||
        g_hw_mouse_surface_h != g_surface_h) {
        g_hw_mouse_surface_w = g_surface_w;
        g_hw_mouse_surface_h = g_surface_h;
        g_hw_mouse_valid = 0;
    }

    /* Entering capture turns a fresh relative stream on.  Re-read the guest
     * cursor at that moment: the game may have warped it since the last touch,
     * and capture must continue from where the game's own cursor is. */
    if (relative != g_hw_mouse_relative) {
        g_hw_mouse_relative = relative;
        if (relative) g_hw_mouse_valid = 0;
    }

    if (pointer && action != AMOTION_EVENT_ACTION_SCROLL) {
        if (relative) {
            hardware_mouse_ensure_position();
            /* In pointer-capture mode Android writes the movement to both X/Y
             * and RELATIVE_X/Y.  Prefer the explicit relative pair, but keep
             * the X/Y fallback for devices that omit it. */
            float dx = pointer->axisValues[AMOTION_EVENT_AXIS_RELATIVE_X];
            float dy = pointer->axisValues[AMOTION_EVENT_AXIS_RELATIVE_Y];
            if (dx == 0.0f && dy == 0.0f) {
                dx = pointer->axisValues[AMOTION_EVENT_AXIS_X];
                dy = pointer->axisValues[AMOTION_EVENT_AXIS_Y];
            }
            if (dx != 0.0f || dy != 0.0f)
                hardware_mouse_post_position(g_hw_mouse_x + dx,
                                             g_hw_mouse_y + dy);
        } else {
            /* Absolute hover/focus motion: the surface is translated while
             * the IME covers a field, so undo that translation like the touch
             * path does. */
            hardware_mouse_post_position(
                pointer->axisValues[AMOTION_EVENT_AXIS_X],
                pointer->axisValues[AMOTION_EVENT_AXIS_Y] +
                    ime_input_pan());
        }
    }

    /* The Win32 button state is the transition source, not the Android action:
     * CursorInputMapper emits ACTION_DOWN/UP for the primary button and
     * ACTION_BUTTON_PRESS/RELEASE for every button, and all of them carry the
     * complete state mask.  Comparing the mask makes each transition fire
     * exactly once. */
    const uint32_t buttons = (uint32_t)motion->buttonState;
    hardware_mouse_update_button(
        0, (buttons & AMOTION_EVENT_BUTTON_PRIMARY) != 0);
    hardware_mouse_update_button(
        1, (buttons & AMOTION_EVENT_BUTTON_TERTIARY) != 0);
    hardware_mouse_update_button(
        2, (buttons & AMOTION_EVENT_BUTTON_SECONDARY) != 0);

    if (pointer && action == AMOTION_EVENT_ACTION_SCROLL)
        hardware_mouse_wheel(
            pointer->axisValues[AMOTION_EVENT_AXIS_VSCROLL]);
}

static void push_input(const Wc3InputEvent *event)
{
    if (!g_platform_ready || !g_platform.input.push || !event) return;
    if (g_platform.input.push(g_platform.input.ctx, event) != 0) return;
#if WC3_DEBUG
    if (event->kind == WC3_INPUT_POINTER_DOWN) {
        LOGI("input pointer down id=%u x=%d y=%d",
             (unsigned)event->pointer_id, event->x, event->y);
    } else if (event->kind == WC3_INPUT_KEY_DOWN) {
        LOGI("input key down code=%u", (unsigned)event->key);
    }
#endif
}

static void push_pointer(uint32_t kind, const GameActivityPointerAxes *pointer,
                         uint32_t modifiers, uint64_t time_ns)
{
    if (!pointer) return;
    const float x = GameActivityPointerAxes_getX(pointer);
    /* The surface itself is translated up while the IME covers a field.
     * GameActivity hands us window coordinates, so undo that translation
     * before the guest hit-tests the point. */
    const float y = GameActivityPointerAxes_getY(pointer) + ime_input_pan();
    Wc3InputEvent event;
    memset(&event, 0, sizeof event);
    event.kind = kind;
    event.pointer_id = (uint32_t)pointer->id;
    event.x = pointer_coord(x);
    event.y = pointer_coord(y);
    event.modifiers = modifiers;
    event.time_ns = time_ns;
    if (kind == WC3_INPUT_POINTER_DOWN)
        IME_LOG("pointer down x=%d y=%d", event.x, event.y);
    push_input(&event);

    /* The game only consumes one virtual cursor.  The touch fraction of the
     * physical surface is the same fraction of DXVK's scaled client image, so
     * no display-mode conversion is needed here.  Keep the hardware-mouse
     * mirror on the same cursor so losing and regaining capture does not jump
     * the pointer. */
    if (pointer->id == 0) {
        g_hw_mouse_x = x;
        g_hw_mouse_y = y;
        g_hw_mouse_valid = 1;
        /* A touch used the absolute mapping (and the IME pan).  Force the next
         * relative hardware event to re-read the guest cursor instead of
         * adding deltas to a mirror from a different coordinate space. */
        g_hw_mouse_relative = 0;
#if WC3_WITH_ASBUILT_HLE
        float nx = g_surface_w ? x / (float)g_surface_w : 0.5f;
        float ny = g_surface_h ? y / (float)g_surface_h : 0.5f;
        wc3_legacy_mouse_move(nx, ny);
        if (kind == WC3_INPUT_POINTER_DOWN)
            wc3_legacy_mouse_button(1);
        else if (kind == WC3_INPUT_POINTER_UP)
            wc3_legacy_mouse_button(0);
#endif
    }
}

static float pointer_x(const GameActivityPointerAxes *pointer)
{
    return pointer->axisValues[AMOTION_EVENT_AXIS_X];
}

static float pointer_y(const GameActivityPointerAxes *pointer)
{
    return pointer->axisValues[AMOTION_EVENT_AXIS_Y];
}

static void queue_pointer(Wc3TouchPhase phase,
                          const GameActivityPointerAxes *pointer,
                          uint64_t event_time_ms)
{
    if (!pointer) return;
    queue_touch(phase, pointer->id, pointer_x(pointer),
                pointer_y(pointer) + ime_input_pan(), event_time_ms);
}

static void queue_overlay_motion(const GameActivityMotionEvent *motion)
{
    if (!motion || motion->pointerCount == 0) return;
    uint32_t count = motion->pointerCount;
    if (count > GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT)
        count = GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT;

    const int32_t action = motion->action & AMOTION_EVENT_ACTION_MASK;
    uint32_t index =
        (uint32_t)(motion->action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
        AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const uint64_t event_ms = motion->eventTime > 0
                                  ? (uint64_t)motion->eventTime
                                  : host_now_ms();

    switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
        queue_pointer(WC3_TOUCH_DOWN, &motion->pointers[0], event_ms);
        break;
    case AMOTION_EVENT_ACTION_POINTER_DOWN:
        if (index < count)
            queue_pointer(WC3_TOUCH_DOWN, &motion->pointers[index], event_ms);
        break;
    case AMOTION_EVENT_ACTION_MOVE:
        for (uint32_t i = 0; i < count; i++)
            queue_pointer(WC3_TOUCH_MOVE, &motion->pointers[i], event_ms);
        break;
    case AMOTION_EVENT_ACTION_UP:
        queue_pointer(WC3_TOUCH_UP, &motion->pointers[0], event_ms);
        break;
    case AMOTION_EVENT_ACTION_POINTER_UP:
        if (index < count)
            queue_pointer(WC3_TOUCH_UP, &motion->pointers[index], event_ms);
        break;
    case AMOTION_EVENT_ACTION_CANCEL:
        queue_touch(WC3_TOUCH_CANCEL, 0, 0.0f, 0.0f, event_ms);
        break;
    default:
        break;
    }
}

static void process_motion(const GameActivityMotionEvent *motion)
{
    if (!motion) return;

    /* A hardware mouse is a direct guest pointer, never a touch gesture. */
    if (motion_is_hardware_mouse(motion)) {
        hardware_mouse_process(motion);
        return;
    }

    /* Hardware-only scheme: the touch engine is never initialized, so every
     * non-mouse motion ends here.  This is one static branch, not per-event
     * device tracking. */
    if (g_keyboard_mouse_enabled) return;

    if (motion->pointerCount == 0) return;

    if (atomic_load_explicit(&g_input_ready, memory_order_acquire)) {
        queue_overlay_motion(motion);
        return;
    }

    uint32_t count = motion->pointerCount;
    if (count > GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT)
        count = GAMEACTIVITY_MAX_NUM_POINTERS_IN_MOTION_EVENT;

    const int32_t action = motion->action & AMOTION_EVENT_ACTION_MASK;
    uint32_t index =
        (uint32_t)(motion->action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
        AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const uint32_t modifiers = (uint32_t)motion->metaState;
    const uint64_t time_ns = motion_time_ns(motion->eventTime);

    switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN:
        if (index < count)
            push_pointer(WC3_INPUT_POINTER_DOWN, &motion->pointers[index],
                         modifiers, time_ns);
        break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
        if (index < count)
            push_pointer(WC3_INPUT_POINTER_UP, &motion->pointers[index],
                         modifiers, time_ns);
        break;
    case AMOTION_EVENT_ACTION_MOVE:
        for (uint32_t i = 0; i < count; i++)
            push_pointer(WC3_INPUT_POINTER_MOVE, &motion->pointers[i],
                         modifiers, time_ns);
        break;
    case AMOTION_EVENT_ACTION_CANCEL:
        for (uint32_t i = 0; i < count; i++)
            push_pointer(WC3_INPUT_POINTER_UP, &motion->pointers[i],
                         modifiers, time_ns);
        break;
    default:
        break;
    }
}

static void process_key(const GameActivityKeyEvent *key, int down)
{
    if (!key) return;

    /* GameActivity installs its InputConnection as the surface's OnKeyListener.
     * While the soft keyboard is active, printable and editing keys are
     * consumed there and reach the guest through the IME text bridge; only
     * keys the editor declines (function keys, hotkeys) arrive in this buffer.
     * The hardware-only scheme never opens the soft keyboard, so the same
     * buffer carries every hardware key.  Do not add a deviceId == -1 filter:
     * IMEs that use InputConnection.sendKeyEvent rely on this path. */
#if WC3_WITH_ASBUILT_HLE
    const int vk = android_keycode_to_vk((int)key->keyCode);
    if (!vk) {
        INPUT_LOG("unmapped hardware keycode=%d", (int)key->keyCode);
        return;
    }

    /* Direct to the guest Win32 queue.  The platform mailbox has no product
     * consumer and would only add a second queue between the keyboard and the
     * game.  Repeat key-downs are real WM_KEYDOWN messages; the HLE marks
     * only the first transition as a new command. */
    wc3_legacy_key_event(vk, down);
    INPUT_LOG("key vk=%02X %s repeat=%d", vk, down ? "down" : "up",
              (int)key->repeatCount);
#else
    /* The non-HLE platform target keeps the Android keycode contract of the
     * input mailbox; it has no guest Win32 key table to translate into. */
    Wc3InputEvent event;
    memset(&event, 0, sizeof event);
    event.kind = down ? WC3_INPUT_KEY_DOWN : WC3_INPUT_KEY_UP;
    event.key = (uint32_t)key->keyCode;
    if (key->unicodeChar > 0)
        event.codepoint = (uint32_t)key->unicodeChar;
    event.modifiers = (uint32_t)(key->metaState | key->modifiers);
    event.time_ns = key_time_ns(key->eventTime);
    push_input(&event);
#endif
}

static void drain_input(struct android_app *app)
{
    if (!app) return;
    if (atomic_exchange_explicit(&g_hw_release_requested, 0,
                                 memory_order_acq_rel))
        hardware_input_release_all();
    struct android_input_buffer *buffer = android_app_swap_input_buffers(app);
    if (!buffer) return;

    for (uint64_t i = 0; i < buffer->motionEventsCount; i++)
        process_motion(&buffer->motionEvents[i]);
    for (uint64_t i = 0; i < buffer->keyEventsCount; i++) {
        const GameActivityKeyEvent *key = &buffer->keyEvents[i];
        if (key->action == AKEY_EVENT_ACTION_DOWN)
            process_key(key, 1);
        else if (key->action == AKEY_EVENT_ACTION_UP)
            process_key(key, 0);
    }

    if (buffer->motionEventsCount)
        android_app_clear_motion_events(buffer);
    if (buffer->keyEventsCount)
        android_app_clear_key_events(buffer);
}

static void inspect_assets(void)
{
    static const char *const required[] = {
        "war3.mpq", "War3x.mpq", "War3xlocal.mpq", "War3Patch.mpq",
    };

    g_asset_missing_count = 0;
    g_asset_missing[0] = '\0';
    if (!g_asset_root_ready || !g_platform.asset.present) return;

    size_t used = 0;
    for (size_t i = 0; i < sizeof required / sizeof required[0]; i++) {
        if (g_platform.asset.present(g_platform.asset.ctx, required[i]) == 1)
            continue;
        g_asset_missing_count++;
        int n = snprintf(g_asset_missing + used,
                         sizeof g_asset_missing - used, "%s%s",
                         used ? ", " : "", required[i]);
        if (n < 0) break;
        if ((size_t)n >= sizeof g_asset_missing - used) {
            used = sizeof g_asset_missing - 1u;
            break;
        }
        used += (size_t)n;
    }
}

#if !WC3_WITH_ASBUILT_HLE
static int load_image(const char *dir, const char *name, uint32_t base)
{
    char path[1024];
    int n = snprintf(path, sizeof path, "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof path) {
        LOGE("path too long: %s/%s", dir, name);
        return -1;
    }

    Wc3PeImage image;
    memset(&image, 0, sizeof image);
    if (wc3_pe_load(&g_platform, path, 0, &image, 0) != 0) {
        LOGE("PE missing or unreadable: %s", path);
        return -1;
    }
    if (image.base != base) {
        LOGE("PE %s mapped at %08X, expected %08X", name, image.base, base);
        return -1;
    }
    LOGI("PE %s base=%08X span=%X entry=%08X imports=%08X exports=%08X",
         name, image.base, image.span, image.entry, image.import_rva,
         image.export_rva);
    return 0;
}
#endif

JNIEXPORT void android_main(struct android_app *app)
{
    /* Capture the unrestricted process cpuset before any thread is pinned.
     * __wrap_pthread_create() falls back to it when the product affinity
     * policy is off. */
    capture_process_cpu_mask();
    /* Fix the MAIN/FAST/SLOW masks before the first pthread_create: the
     * trampoline reads them from any thread, and the supervisor inherits the
     * policy this call publishes. */
    wc3_affinity_init(captured_process_cpu_mask(), read_main_cpu_env());
    WC3_TRACE_THREAD_NAME("wc3-ui");
    WC3_TRACE_SCOPE("wc3.android_main");
    /* A direct ADB launch never calls nativeApplyLaunchSettings; the tee must
     * still be armed for the driver logs below. */
    wc3_log_tee_enable();
    LOGI("android_main pid=%d", (int)getpid());
#if defined(WC3_SELECTION_DUAL) && WC3_SELECTION_DUAL
    /* Adaptive selection profile (built into release and debug; runtime
     * default 12): only explicit WC3_SELECTION_CAP=24/40 select the patched
     * profile, while absent/12/anything else keeps every wrapper on the exact
     * OFF body (ORIG) without aborting.  Runtime network use or a
     * non-qualifying world also keeps the OFF body. */
    wc3_sel_profile_boot_check();
#elif defined(WC3_SELECTION_PROFILE)
    /* Explicit debug-only lab profile: refuse cap=12/missing before the
     * guest starts; standard play uses the WC3_SELECTION=OFF build. */
    wc3_selection_boot_check();
#endif
    g_app = app;
    app->onAppCmd = on_app_cmd;

    /* Relative mouse axes are opt-in in GameActivity.  Enable them before the
     * first input buffer is swapped: pointer capture writes the movement to
     * RELATIVE_X/Y and the wheel to VSCROLL/HSCROLL. */
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_RELATIVE_X);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_RELATIVE_Y);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_VSCROLL);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_HSCROLL);

    /* Exact guest state is process-lifetime state.  The wake consumer is
     * registered only while the overlay input thread exists. */
    wc3_game_state_init();

    if (wc3_android_platform_init(&g_platform) != 0) {
        LOGE("platform init failed");
    } else {
        GPU_LOG("platform init ok; installing Vulkan driver api");
        wc3_android_vulkan_driver_install(&g_platform.vulkan_driver);
        GPU_LOG("Vulkan driver api installed");
        g_platform.video.ctx = &g_platform;
        g_platform.video.play = video_play;
        g_platform.video.stop = video_stop;
        g_platform.video.active = video_active;
        if (wc3_platform_install(&g_platform) != 0)
            LOGE("platform install failed");
        else
            g_platform_ready = 1;
    }

    const char *data_dir = pick_data_dir(app);
    if (!data_dir && app->activity && app->activity->internalDataPath) {
        snprintf(g_data_dir, sizeof g_data_dir, "%s",
                 app->activity->internalDataPath);
        data_dir = g_data_dir;
    }
    if (!data_dir) {
        snprintf(g_data_dir, sizeof g_data_dir, "%s", "/data/local/tmp");
        data_dir = g_data_dir;
    }
    const char *state_dir =
        app->activity && app->activity->internalDataPath &&
        app->activity->internalDataPath[0]
            ? app->activity->internalDataPath
            : data_dir;
    snprintf(g_state_dir, sizeof g_state_dir, "%s", state_dir);
    if (!strcmp(g_game_mode, "roc")) {
        char roc_state[1200];
        int n = snprintf(roc_state, sizeof roc_state, "%s/roc", g_state_dir);
        if (n > 0 && (size_t)n < sizeof roc_state) {
            if (mkdir(roc_state, 0770) == 0 || errno == EEXIST)
                snprintf(g_state_dir, sizeof g_state_dir, "%s", roc_state);
            else
                LOGE("cannot create RoC state dir %s: %s", roc_state,
                     strerror(errno));
        }
    }
    LOGI("game mode %s", g_game_mode);
    LOGI("data dir %s", data_dir);
    LOGI("state dir %s", g_state_dir);
    canvas_attach_provider(app);
    if (g_platform_ready) haptics_init(app);
    if (g_platform_ready) {
        char config_path[512];
        int n = snprintf(config_path, sizeof config_path, "%s/wc3.cfg",
                         g_state_dir);
        if (n > 0 && (size_t)n < sizeof config_path)
            g_config_ready = wc3_android_config_load(config_path) == 0;
        if (!g_config_ready) LOGE("config load failed: %s", config_path);
    }
    if (g_platform_ready && g_platform.asset.init) {
        if (g_platform.asset.init(g_platform.asset.ctx, data_dir,
                                  g_state_dir) == 0)
            g_asset_root_ready = 1;
        else
            LOGE("asset roots missing: %s", data_dir);
    }
    inspect_assets();
    /* The static-arena page map is mapping-independent.  Build it before the
     * guest threads exist so the shim fast path needs no lazy init race. */
    wc3_guest_static_init();

#if WC3_WITH_ASBUILT_HLE
    /* The boot path owns the fixed guest mappings and maps the PE images at
     * the exact bases the lifted corpus was generated for.  Do not initialize
     * the new guest-memory manager here: two owners of [0, 4 GiB) would make
     * the second map fail. */
    {
        char probe[1200];
        int n = snprintf(probe, sizeof probe, "%s/war3.exe", data_dir);
        g_war3_mapped = n > 0 && (size_t)n < sizeof probe &&
                        access(probe, R_OK) == 0;
        n = snprintf(probe, sizeof probe, "%s/game.dll", data_dir);
        g_game_mapped = n > 0 && (size_t)n < sizeof probe &&
                        access(probe, R_OK) == 0;
    }
#else
    if (g_platform_ready && wc3_guest_memory_init(&g_platform) == 0) {
        g_guest_ready = 1;
        g_war3_mapped =
            load_image(data_dir, "war3.exe", GUEST_IMAGE_WAR3) == 0;
        g_game_mapped =
            load_image(data_dir, "game.dll", GUEST_IMAGE_GAME) == 0;
    } else {
        LOGE("guest memory init failed");
    }
#endif

    {
        char assets[384];
        if (!g_platform_ready) {
            (void)snprintf(assets, sizeof assets, "unavailable");
        } else if (!g_asset_root_ready) {
            (void)snprintf(assets, sizeof assets, "root missing");
        } else if (g_asset_missing_count) {
            (void)snprintf(assets, sizeof assets, "missing %d: %s",
                           g_asset_missing_count, g_asset_missing);
        } else {
            (void)snprintf(assets, sizeof assets, "ready");
        }

        const char *memory_state =
#if WC3_WITH_ASBUILT_HLE
            "boot-owned";
#else
            g_guest_ready ? "ready" : "failed";
#endif
        const char *corpus_state =
#if WC3_WITH_ASBUILT_HLE
            "linked";
#else
            "missing";
#endif
        const char *game_state =
#if WC3_WITH_ASBUILT_HLE
            (g_war3_mapped && g_game_mapped) ? "starting on window"
                                             : "waiting for assets";
#else
            "not started";
#endif
        char diagnostics[1024];
        (void)snprintf(
            diagnostics, sizeof diagnostics,
            "WC3 recomp diagnostic\n"
            "platform: %s\n"
            "guest memory: %s\n"
            "config: %s\n"
            "input: %s\n"
            "assets: %s\n"
            "war3.exe: %s\n"
            "game.dll: %s\n"
            "imports: guest boot\n"
            "corpus: %s\n"
            "HLE: %s\n"
            "dispatcher: %s\n"
            "game: %s",
            g_platform_ready ? "ready" : "failed", memory_state,
            g_config_ready ? "ready" : "failed",
            (g_platform_ready && g_platform.input.push) ? "ready" : "missing",
            assets, g_war3_mapped ? "found" : "missing",
            g_game_mapped ? "found" : "missing", corpus_state, corpus_state,
            corpus_state, game_state);
        set_activity_text(app, diagnostics);
    }

    while (!app->destroyRequested) {
        int events = 0;
        struct android_poll_source *source = NULL;
        int result = ALooper_pollOnce(-1, NULL, &events, (void **)&source);
        if (result >= 0 && source) source->process(app, source);
        drain_input(app);
    }
    overlay_input_stop();
    overlay_stop();
    cache_stop();
    canvas_detach_provider(app);
    ime_shutdown(app);
    (void)g_guest_ready;
    LOGI("android_main exit platform=%d guest=%d", g_platform_ready,
         g_guest_ready);
    /* The activity is leaving; mirror the app-private boot log to Download so
     * a normal session leaves the same variant-tagged file as a fatal one. */
    wc3_crash_export_log();
}

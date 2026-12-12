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

/*
 * Linux gives a new thread its creator's CPU affinity.  The game main thread
 * is pinned to one selected core, so every pthread created by this library
 * (guest, host and vendored DXVK) must start from the process cpuset;
 * otherwise those threads would silently inherit the single-core pin.
 *
 * CMakeLists.txt links this target with -Wl,--wrap=pthread_create, which
 * redirects every pthread_create reference in the linked objects to
 * __wrap_pthread_create().  The trampoline restores the captured process mask
 * before the real thread entry runs.  The first pin happens only after
 * android_main has captured that mask, so the glue/UI thread is never
 * restricted by this mechanism.
 */
static _Atomic unsigned long long g_process_cpu_mask;
static atomic_int g_process_cpu_mask_valid;

/* The kernel cpumask can be larger than 64 bits even when the product only
 * accepts CPU ids 0..63.  Always pass CPU_SETSIZE bytes to the syscall; an
 * 8-byte buffer fails with EINVAL on kernels whose NR_CPUS is above 64. */
#define WC3_CPU_MASK_BYTES 128

/* Read an affinity mask.  pid 0 is the calling thread; getpid() is the
 * thread-group leader, which carries the process cpuset that the settings
 * screen reads from /proc/self/status. */
static int read_cpu_mask_for(pid_t pid, unsigned long long *out)
{
#if defined(__NR_sched_getaffinity)
    unsigned char mask[WC3_CPU_MASK_BYTES];
    memset(mask, 0, sizeof mask);
    if (syscall(__NR_sched_getaffinity, pid, sizeof mask, mask) != 0)
        return 0;

    unsigned long long set = 0;
    for (unsigned cpu = 0; cpu < 64u; cpu++) {
        if (mask[cpu >> 3] & (1u << (cpu & 7u)))
            set |= 1ull << cpu;
    }
    if (!set) return 0;
    *out = set;
    return 1;
#else
    (void)pid;
    (void)out;
    return 0;
#endif
}

static int read_process_cpu_mask(unsigned long long *out)
{
    return read_cpu_mask_for(getpid(), out);
}

/* Apply a 64-bit mask to the calling thread through a full-size kernel mask. */
static int set_thread_cpu_mask(unsigned long long set)
{
#if defined(__NR_sched_setaffinity)
    unsigned char mask[WC3_CPU_MASK_BYTES];
    memset(mask, 0, sizeof mask);
    for (unsigned cpu = 0; cpu < 64u; cpu++) {
        if (set & (1ull << cpu))
            mask[cpu >> 3] |= (unsigned char)(1u << (cpu & 7u));
    }
    return syscall(__NR_sched_setaffinity, 0, sizeof mask, mask) == 0;
#else
    (void)set;
    return 0;
#endif
}

static void capture_process_cpu_mask(void)
{
    unsigned long long mask = 0;
    /* android_main is not pinned yet, so its own mask is a safe fallback if
     * the kernel refuses the leader query. */
    if (!read_process_cpu_mask(&mask) && !read_cpu_mask_for(0, &mask))
        return;
    atomic_store_explicit(
        &g_process_cpu_mask, mask, memory_order_release);
    atomic_store_explicit(
        &g_process_cpu_mask_valid, 1, memory_order_release);
}

static unsigned long long captured_process_cpu_mask(void)
{
    if (!atomic_load_explicit(
            &g_process_cpu_mask_valid, memory_order_acquire))
        return 0;
    return atomic_load_explicit(
        &g_process_cpu_mask, memory_order_acquire);
}

/* Product affinity policy: children never start on the main core.  When the
 * policy is off (no WC3_MAIN_CPU, a one-core cpuset, or the debug `off`
 * variant) keep the as-built behaviour and restore the captured process
 * cpuset.  The applied mask is intersected with the live leader cpuset: the
 * startup snapshot can be narrower than the foreground cpuset. */
static void apply_child_cpu_mask(void)
{
    unsigned long long mask = wc3_affinity_child();
    if (!mask) mask = captured_process_cpu_mask();
    if (mask) (void)wc3_affinity_apply_current(mask);
}

/* P2: background host threads (overlay cache, audio tap, audio supervisor)
 * run on the slow class.  slow() is 0 when the policy or the class is absent,
 * so this is a no-op in the two-core case and in the `off`/`child` variants. */
static void apply_slow_cpu_mask(void)
{
    (void)wc3_affinity_apply_current(wc3_affinity_slow());
}

typedef struct Wc3ThreadStart {
    void *(*entry)(void *);
    void *arg;
} Wc3ThreadStart;

static void *wc3_thread_start(void *opaque)
{
    Wc3ThreadStart *start = (Wc3ThreadStart *)opaque;
    void *(*entry)(void *) = start->entry;
    void *arg = start->arg;
    free(start);
    apply_child_cpu_mask();
    return entry(arg);
}

extern int __real_pthread_create(pthread_t *thread,
                                 const pthread_attr_t *attr,
                                 void *(*start_routine)(void *),
                                 void *arg);
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start_routine)(void *), void *arg);

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start_routine)(void *), void *arg)
{
    if (!start_routine)
        return __real_pthread_create(thread, attr, start_routine, arg);

    Wc3ThreadStart *start = (Wc3ThreadStart *)malloc(sizeof *start);
    if (!start) {
        /* Preserve the caller's semantics under OOM; the child may inherit
         * the main-thread pin, but the thread still starts. */
        return __real_pthread_create(thread, attr, start_routine, arg);
    }
    start->entry = start_routine;
    start->arg = arg;
    int rc = __real_pthread_create(thread, attr, wc3_thread_start, start);
    if (rc != 0) free(start);
    return rc;
}

/* The product core table passes the best selected core in WC3_MAIN_CPU.
 * Parse it once for both the pin and the affinity policy.  -1 means absent
 * or malformed; the pin logs the malformed case, init just disables. */
static int read_main_cpu_env(void)
{
    const char *value = getenv("WC3_MAIN_CPU");
    if (!value || !value[0]) return -1;

    char *end = NULL;
    long cpu = strtol(value, &end, 10);
    if (!end || *end != '\0' || cpu < 0 || cpu >= 64) return -1;
    return (int)cpu;
}

/* The product core table passes the best selected core in WC3_MAIN_CPU.
 * Pin the guest main thread before it starts booting the game. */
static void pin_game_main_thread(void)
{
    const char *value = getenv("WC3_MAIN_CPU");
    if (!value || !value[0]) return;

    int cpu = read_main_cpu_env();
    if (cpu < 0) {
        CPU_LOGE("WC3_MAIN_CPU='%s' ignored", value);
        return;
    }

    unsigned long long set = 1ull << (unsigned)cpu;
    /* Validate against the process leader, matching the settings table and
     * the worker filter.  This thread may already be narrowed by the
     * pthread_create trampoline; sched_setaffinity can widen it back to any
     * CPU in the process cpuset. */
    unsigned long long allowed = 0;
    if (!read_process_cpu_mask(&allowed) &&
        atomic_load_explicit(
            &g_process_cpu_mask_valid, memory_order_acquire)) {
        allowed = atomic_load_explicit(
            &g_process_cpu_mask, memory_order_acquire);
    }
    if (allowed && !(allowed & set)) {
        CPU_LOGE("WC3_MAIN_CPU=%d is outside the process cpuset", cpu);
        return;
    }
#if defined(__NR_sched_setaffinity)
    if (!set_thread_cpu_mask(set))
        CPU_LOGE("game main thread affinity cpu %d failed: %s", cpu,
                 strerror(errno));
    else
        CPU_LOG("game main thread pinned to cpu %d", cpu);
#else
    (void)set;
    CPU_LOGE("game main thread affinity unavailable; cpu %d ignored", cpu);
#endif
}

static Wc3Platform g_platform;
static _Atomic int g_movie_active;
static int g_platform_ready;
static int g_guest_ready;
static int g_config_ready;
static int g_asset_root_ready;
static int g_war3_mapped;
static int g_game_mapped;
static int g_asset_missing_count;
static char g_asset_missing[256];

#define WINDOW_SETTLE_MS 300u

static pthread_mutex_t g_window_lock = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *g_window;
static uint32_t g_surface_w;
static uint32_t g_surface_h;
static uint64_t g_window_since_ms;
static int g_boot_started;
static pthread_t g_boot_thread;

/* Hardware keyboard/mouse state.  The GameActivity buffer is only transport:
 * the event is posted to the guest on the same drain pass that wakes the
 * looper, without entering the touch engine or the unused platform mailbox.
 * g_hw_mouse_* mirrors the logical buttons and the surface-pixel cursor so a
 * captured relative stream can be converted to the absolute guest cursor. */
static uint32_t g_hw_mouse_buttons;
static float g_hw_mouse_x;
static float g_hw_mouse_y;
static int g_hw_mouse_valid;
static int g_hw_mouse_relative;
static uint32_t g_hw_mouse_surface_w;
static uint32_t g_hw_mouse_surface_h;
static float g_hw_wheel_accum;
/* Focus loss can happen while a key is held.  The UI thread only raises this
 * flag and wakes the looper; the drain thread owns the host input state and
 * performs the actual guest release. */
static atomic_int g_hw_release_requested;

static void hardware_input_release_all(void);

/*
 * Touch-control overlay host state.
 *
 * The Android input callback only enqueues plain touch records.  A dedicated
 * input thread owns the Winlator state machine, and a separate render thread
 * owns the overlay ANativeWindow.  No engine lock or SurfaceView lock is held
 * while the guest runs, and the guest sees input only through the action
 * bridge.
 */
#define OVERLAY_SNAPSHOTS 3
#define OVERLAY_CACHE_SLOTS 3

typedef struct {
    Wc3OverlayCache cache;
    int refs;
} OverlayCacheSlot;

static struct android_app *g_app;
static Wc3InputRing g_touch_ring;
static Wc3InputWake *g_input_wake;
static Wc3InputAdapter g_input_adapter;
static pthread_t g_input_thread;
static pthread_t g_overlay_thread;
static int g_input_thread_started;
static int g_overlay_thread_started;
static _Atomic int g_input_stop;
static _Atomic int g_overlay_stop;
static _Atomic int g_input_ready;
static int g_input_width;
static int g_input_height;

static Wc3Overlay g_visual[OVERLAY_SNAPSHOTS];
static _Atomic int g_visual_active;
static _Atomic int g_visual_reading;
static _Atomic unsigned g_visual_gen;
static _Atomic int g_visual_ready;

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Phase 0 overlay-load counters.  They live only in the debug variant and are
 * touched by one thread each: publish counters by the input thread, present
 * counters by the overlay thread. */
static unsigned g_dbg_publish_calls;
static unsigned g_dbg_publish_changed;
static unsigned g_dbg_publish_equal;
static unsigned g_dbg_publish_errors;
static unsigned g_dbg_publish_skipped;
static unsigned g_dbg_presents;
static uint64_t g_dbg_present_ns_total;
static uint64_t g_dbg_present_ns_max;
#endif

static pthread_mutex_t g_overlay_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_overlay_cond;
static pthread_once_t g_overlay_cond_once = PTHREAD_ONCE_INIT;

/* The overlay renderer waits for a generation/stop signal.  It does not need
 * a periodic timeout: every producer of g_visual_gen, every surface change
 * and overlay_stop() broadcast this condition.  Waiting indefinitely removes
 * the old 10 Hz idle wakeup while keeping the same wake paths. */
static void overlay_cond_init(void)
{
    pthread_cond_init(&g_overlay_cond, NULL);
}

static void overlay_cond_ensure(void)
{
    (void)pthread_once(&g_overlay_cond_once, overlay_cond_init);
}

static ANativeWindow *g_overlay_window;
static int g_overlay_width;
static int g_overlay_height;

/*
 * The Canvas atlas is built once on a worker, not on the render thread.  A
 * published slot is reference-counted because the render thread copies a
 * visual snapshot before it presents; the slot must outlive that copy even if
 * a resize/teardown retires it.
 *
 * Lock order is g_overlay_lock -> g_cache_lock.  The cache worker never takes
 * g_overlay_lock while holding g_cache_lock.
 */
static OverlayCacheSlot g_cache_slots[OVERLAY_CACHE_SLOTS];
static int g_cache_published = -1;
static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cache_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_cache_thread;
static int g_cache_thread_started;
static int g_cache_stop;
static int g_cache_requested;
static int g_cache_attached;

/*
 * Text-field/IME state.  The guest owns the focused field and its text.  This
 * side keeps only the text that the bridge itself has delivered to the guest,
 * so each Java editor change can be translated into the WM_CHAR and
 * WM_KEYDOWN messages the guest field already understands.  The platform
 * editor starts empty on every show; seeding it from the guest would make the
 * IME's own state feedback look like a user edit and insert stray characters.
 */
static pthread_mutex_t g_ime_lock = PTHREAD_MUTEX_INITIALIZER;
static char *g_ime_text;
static int g_ime_text_len;
static int g_ime_text_cap;
static int g_ime_active;
/* The IME inset and focused-field rectangle decide whether the game surface
 * has to move.  g_ime_pan_px is the translation applied by Java; input adds it
 * back so a screen tap still lands on the same guest point. */
static int g_ime_rect_valid;
static Wc3LegacyKeyboardRect g_ime_rect;
static int g_ime_inset_bottom;
static float g_ime_pan_px;

static int g_haptics_ready;

static void overlay_input_stop(void);
static void overlay_stop(void);

#if WC3_DEBUG && WC3_DEBUG_INPUT
#define OVERLAY_LOGI(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3overlay", __VA_ARGS__)
#define OVERLAY_LOGE(...) \
    __android_log_print(ANDROID_LOG_ERROR, "wc3overlay", __VA_ARGS__)
#else
#define OVERLAY_LOGI(...) ((void)0)
#define OVERLAY_LOGE(...) ((void)0)
#endif

/* Implemented by the DXVK Win32 shim.  The set call publishes a replacement
 * ANativeWindow so DXVK can rebuild its Vulkan surface; the clear call drops
 * the exact window Android is about to destroy. */
void wc3_android_set_window(ANativeWindow *window, uint32_t width,
                            uint32_t height);
void wc3_android_clear_window(ANativeWindow *window);
int wc3_android_set_surface_size(uint32_t width, uint32_t height);

/*
 * User-visible diagnostic text.  This is not a debug log: the product is not
 * allowed to look like a running game while the corpus, HLE and dispatcher are
 * still absent.  Failures to reach the activity are non-fatal; the native
 * startup path continues so the developer still gets logcat diagnostics.
 */
static void set_activity_text(struct android_app *app, const char *text)
{
    if (!app || !app->activity || !app->activity->vm ||
        !app->activity->javaGameActivity || !text)
        return;

    JavaVM *vm = app->activity->vm;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return;
        attached = 1;
    }

    jclass cls = (*env)->GetObjectClass(env, app->activity->javaGameActivity);
    if (cls) {
        jmethodID method = (*env)->GetStaticMethodID(
            env, cls, "setDiagnostics", "(Ljava/lang/String;)V");
        if (method) {
            jstring value = (*env)->NewStringUTF(env, text);
            if (value) {
                (*env)->CallStaticVoidMethod(env, cls, method, value);
                (*env)->DeleteLocalRef(env, value);
            }
        }
        (*env)->DeleteLocalRef(env, cls);
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (attached) (*vm)->DetachCurrentThread(vm);
}

static char g_data_dir[1024];
static char g_state_dir[1024];
/* Wc3RocActivity overrides the default before GameActivity starts android_main. */
static char g_game_mode[8] = "tft";
static char g_vulkan_driver_root[1024];
static char g_vulkan_driver_id[WC3_VULKAN_DRIVER_ID_MAX];
static char g_vulkan_driver_hook_dir[1024];
/* Diagnostic default.  A direct diagnostic launch keeps the authored profile;
 * zero here means "do not override the .icp timer".  The product bundle always
 * supplies the adaptive direct-touch default. */
static int g_double_tap_gestures = 1;
/* Diagnostic default is the authored legacy profile; the product settings
 * bundle enables adaptive direct touch.  The controls layer additionally
 * requires a guest sink before it can use the semantic field path. */
static int g_direct_touch_enabled;
/* Hardware-only product scheme.  When set, the touch overlay is never
 * installed, the controls engine is never initialized and touchscreen motion
 * is dropped before the direct-touch path.  Hardware mouse/keyboard input
 * stays on its existing direct route. */
static int g_keyboard_mouse_enabled;
static int g_double_tap_timeout_ms;
static int g_long_press_timeout_ms;
/* Zero means "use the controls-layer default" for a direct diagnostic launch. */
static int g_tap_click_delay_ms;
/* Product opacity of the control overlay in percent; 0 keeps the authored
 * profile opacity for a direct diagnostic launch. */
static int g_overlay_opacity_percent;
/* Diagnostic default keeps the authored D-pad; the product bundle controls
 * whether it is part of the engine layout. */
static int g_show_dpad = 1;
/* Direct-touch one-finger pan speed in percent of the native 1:1 drag.  Zero
 * keeps the native drag for a direct diagnostic launch. */
static int g_pan_speed_percent;

#define SHARED_DATA_DIR_NAME "Warcraft 3"

/* Derive the storage root from the app's external files path:
 * /storage/emulated/0/Android/data/<package>/files ->
 * /storage/emulated/0/Warcraft 3.  Keeping the storage root out of the C
 * code makes the same APK work for a secondary user as well. */
static int derive_shared_data_dir(const char *external, char *out,
                                  size_t out_size)
{
    if (!external || !*external || !out || out_size == 0)
        return -1;
    const char *marker = strstr(external, "/Android/data/");
    if (!marker)
        return -1;
    size_t root_len = (size_t)(marker - external);
    if (root_len == 0)
        return -1;
    int n = snprintf(out, out_size, "%.*s/%s", (int)root_len, external,
                     SHARED_DATA_DIR_NAME);
    return (n > 0 && (size_t)n < out_size) ? 0 : -1;
}

static const char *pick_data_dir(struct android_app *app)
{
    if (!app || !app->activity)
        return NULL;

    char shared[1024];
    const char *candidates[4];
    int count = 0;

    /* The launch settings screen owns this override.  Check it before the
     * historical auto-detection so a user-selected licensed game directory
     * wins even when the default shared path also contains a partial copy. */
    const char *override = getenv("WC3_GAME_DATA_DIR");
    if (override && override[0])
        candidates[count++] = override;

    if (derive_shared_data_dir(app->activity->externalDataPath, shared,
                               sizeof shared) == 0)
        candidates[count++] = shared;
    if (app->activity->externalDataPath && app->activity->externalDataPath[0])
        candidates[count++] = app->activity->externalDataPath;
    if (app->activity->internalDataPath && app->activity->internalDataPath[0])
        candidates[count++] = app->activity->internalDataPath;

    for (int i = 0; i < count; i++) {
        const char *candidate = candidates[i];
        char probe[1200];

        if (access(candidate, R_OK | W_OK | X_OK) != 0) {
            LOGE("data candidate %s not accessible: %s", candidate,
                 strerror(errno));
            continue;
        }
        int n = snprintf(probe, sizeof probe, "%s/war3.exe", candidate);
        if (n <= 0 || (size_t)n >= sizeof probe) continue;
        if (access(probe, R_OK) != 0) {
            LOGE("no war3.exe in %s", candidate);
            continue;
        }
        n = snprintf(probe, sizeof probe, "%s/war3.mpq", candidate);
        if (n <= 0 || (size_t)n >= sizeof probe) continue;
        if (access(probe, R_OK) != 0) {
            LOGE("no war3.mpq in %s", candidate);
            continue;
        }
        snprintf(g_data_dir, sizeof g_data_dir, "%s", candidate);
        LOGI("game data %s", g_data_dir);
        return g_data_dir;
    }
    return NULL;
}

static uint64_t host_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
static uint64_t host_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#endif

static char *read_text_file(const char *path)
{
    if (!path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size <= 0 || size > 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *text = (char *)malloc((size_t)size + 1u);
    if (!text) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(text, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(text);
        return NULL;
    }
    text[size] = '\0';
    if (size >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
        memmove(text, text + 3, (size_t)size - 2u);
    }
    return text;
}

static char *read_asset_text(const char *name)
{
    if (!g_app || !g_app->activity || !g_app->activity->assetManager || !name)
        return NULL;

    AAsset *asset = AAssetManager_open(g_app->activity->assetManager, name,
                                       AASSET_MODE_BUFFER);
    if (!asset) return NULL;

    off_t size = AAsset_getLength(asset);
    if (size <= 0 || size > 1024 * 1024) {
        AAsset_close(asset);
        return NULL;
    }
    char *text = (char *)malloc((size_t)size + 1u);
    if (!text) {
        AAsset_close(asset);
        return NULL;
    }
    size_t got = 0;
    while (got < (size_t)size) {
        int n = AAsset_read(asset, text + got, (size_t)size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    AAsset_close(asset);
    if (got != (size_t)size) {
        free(text);
        return NULL;
    }
    text[size] = '\0';
    if (size >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
        memmove(text, text + 3, (size_t)size - 2u);
    }
    return text;
}

static char *load_controls_profile(void)
{
    static const char *const primary = "Warcraft 3.icp";
    static const char *const legacy = "overlay.icp";
    char path[1200];

    /* The shared game directory may still contain the old overlay.icp from
     * the 1.26 host.  Prefer the current profile, then the packaged copy, and
     * only then fall back to the legacy name. */
    if (g_data_dir[0]) {
        int n = snprintf(path, sizeof path, "%s/%s", g_data_dir, primary);
        if (n > 0 && (size_t)n < sizeof path) {
            char *text = read_text_file(path);
            if (text) {
                OVERLAY_LOGI("controls profile %s", path);
                return text;
            }
        }
    }

    char *text = read_asset_text(primary);
    if (text) {
        OVERLAY_LOGI("controls profile assets/%s", primary);
        return text;
    }

    if (g_data_dir[0]) {
        int n = snprintf(path, sizeof path, "%s/%s", g_data_dir, legacy);
        if (n > 0 && (size_t)n < sizeof path) {
            text = read_text_file(path);
            if (text) {
                OVERLAY_LOGI("controls profile %s", path);
                return text;
            }
        }
    }

    text = read_asset_text(legacy);
    if (text) {
        OVERLAY_LOGI("controls profile assets/%s", legacy);
        return text;
    }
    return NULL;
}

static void visual_signal(void)
{
    overlay_cond_ensure();
    pthread_mutex_lock(&g_overlay_lock);
    pthread_cond_broadcast(&g_overlay_cond);
    pthread_mutex_unlock(&g_overlay_lock);
}

static void cache_slot_clear(OverlayCacheSlot *slot)
{
    if (!slot) return;
    free(slot->cache.pixels);
    memset(&slot->cache, 0, sizeof slot->cache);
}

static const Wc3OverlayCache *cache_acquire(int *slot_index)
{
    const Wc3OverlayCache *view = NULL;
    if (slot_index) *slot_index = -1;

    pthread_mutex_lock(&g_cache_lock);
    int index = g_cache_published;
    if (index >= 0 && index < OVERLAY_CACHE_SLOTS &&
        g_cache_slots[index].cache.pixels) {
        g_cache_slots[index].refs++;
        view = &g_cache_slots[index].cache;
        if (slot_index) *slot_index = index;
    }
    pthread_mutex_unlock(&g_cache_lock);
    return view;
}

static void cache_release(int slot_index)
{
    if (slot_index < 0 || slot_index >= OVERLAY_CACHE_SLOTS) return;

    pthread_mutex_lock(&g_cache_lock);
    OverlayCacheSlot *slot = &g_cache_slots[slot_index];
    if (slot->refs > 0) slot->refs--;
    if (slot->refs == 0 && slot_index != g_cache_published)
        cache_slot_clear(slot);
    pthread_mutex_unlock(&g_cache_lock);
}

static void cache_wake_render(void)
{
    /* Wake the render thread without nesting the overlay lock inside the
     * cache lock.  Lock order remains overlay -> cache. */
    overlay_cond_ensure();
    pthread_mutex_lock(&g_overlay_lock);
    atomic_fetch_add_explicit(&g_visual_gen, 1u, memory_order_release);
    pthread_cond_broadcast(&g_overlay_cond);
    pthread_mutex_unlock(&g_overlay_lock);
}

/* Store a completed atlas.  The caller holds g_overlay_lock and verifies that
 * the atlas still belongs to the published layout, then wakes the renderer
 * after unlocking. */
static int cache_store_locked(Wc3OverlayCache *built)
{
    int store = -1;

    pthread_mutex_lock(&g_cache_lock);
    for (int i = 0; i < OVERLAY_CACHE_SLOTS; i++) {
        if (i != g_cache_published && g_cache_slots[i].refs == 0) {
            store = i;
            break;
        }
    }
    if (store < 0 && g_cache_published >= 0 &&
        g_cache_slots[g_cache_published].refs == 0)
        store = g_cache_published;

    if (store >= 0) {
        cache_slot_clear(&g_cache_slots[store]);
        g_cache_slots[store].cache = *built;
        memset(built, 0, sizeof *built);
        g_cache_published = store;
    }
    pthread_mutex_unlock(&g_cache_lock);

    if (store < 0) {
        OVERLAY_LOGE("Canvas atlas dropped: all cache slots are in use");
        return 0;
    }
    return 1;
}

static void *cache_worker_main(void *arg)
{
    (void)arg;
    WC3_TRACE_THREAD_NAME("wc3-cache");
    apply_slow_cpu_mask();

    for (;;) {
        pthread_mutex_lock(&g_cache_lock);
        while (!g_cache_stop && !g_cache_requested)
            pthread_cond_wait(&g_cache_cond, &g_cache_lock);
        if (g_cache_stop) {
            pthread_mutex_unlock(&g_cache_lock);
            break;
        }
        g_cache_requested = 0;
        pthread_mutex_unlock(&g_cache_lock);

        Wc3Overlay source;
        int have_source = 0;
        memset(&source, 0, sizeof source);

        pthread_mutex_lock(&g_overlay_lock);
        if (atomic_load_explicit(&g_visual_ready, memory_order_acquire)) {
            int active = atomic_load_explicit(&g_visual_active,
                                              memory_order_acquire);
            if (active >= 0 && active < OVERLAY_SNAPSHOTS) {
                source = g_visual[active];
                memset(&source.cache, 0, sizeof source.cache);
                source.cache_view = NULL;
                have_source = 1;
            }
        }
        pthread_mutex_unlock(&g_overlay_lock);

        if (!have_source) continue;

        {
            WC3_TRACE_SCOPE("wc3.overlay.cache");
            if (overlay_canvas_build(&source) == 0) {
                Wc3OverlayCache built = source.cache;
                memset(&source.cache, 0, sizeof source.cache);

                /* The layout can change while Canvas rasterises.  Publish only
                 * if the active snapshot still has the same layout id, and do
                 * it under g_overlay_lock so a switch cannot race the store. */
                int published = 0;
                pthread_mutex_lock(&g_overlay_lock);
                if (atomic_load_explicit(&g_visual_ready,
                                         memory_order_acquire)) {
                    int active = atomic_load_explicit(
                        &g_visual_active, memory_order_acquire);
                    if (active >= 0 && active < OVERLAY_SNAPSHOTS &&
                        g_visual[active].layout_id == built.layout_id &&
                        g_visual[active].element_count == built.element_count)
                        published = cache_store_locked(&built);
                }
                pthread_mutex_unlock(&g_overlay_lock);

                if (published) cache_wake_render();
                free(built.pixels);
            }
        }
        overlay_destroy(&source);
    }
    return NULL;
}

static void cache_start(void)
{
    if (!g_cache_attached) {
        OVERLAY_LOGE("Canvas atlas provider is not attached");
        return;
    }

    pthread_mutex_lock(&g_cache_lock);
    if (g_cache_thread_started) {
        g_cache_requested = 1;
        pthread_cond_broadcast(&g_cache_cond);
        pthread_mutex_unlock(&g_cache_lock);
        return;
    }
    g_cache_stop = 0;
    g_cache_requested = 1;
    g_cache_thread_started = 1;
    pthread_mutex_unlock(&g_cache_lock);

    if (pthread_create(&g_cache_thread, NULL, cache_worker_main, NULL) != 0) {
        pthread_mutex_lock(&g_cache_lock);
        g_cache_thread_started = 0;
        g_cache_requested = 0;
        pthread_mutex_unlock(&g_cache_lock);
        OVERLAY_LOGE("cannot start the Canvas atlas worker");
        return;
    }
    OVERLAY_LOGI("Canvas atlas worker started");
}

static void cache_stop(void)
{
    pthread_mutex_lock(&g_cache_lock);
    int started = g_cache_thread_started;
    if (started) {
        g_cache_stop = 1;
        g_cache_requested = 0;
        pthread_cond_broadcast(&g_cache_cond);
    }
    pthread_mutex_unlock(&g_cache_lock);

    if (started) pthread_join(g_cache_thread, NULL);

    pthread_mutex_lock(&g_cache_lock);
    g_cache_thread_started = 0;
    g_cache_stop = 0;
    g_cache_requested = 0;
    g_cache_published = -1;
    for (int i = 0; i < OVERLAY_CACHE_SLOTS; i++) {
        if (g_cache_slots[i].refs == 0) cache_slot_clear(&g_cache_slots[i]);
    }
    pthread_mutex_unlock(&g_cache_lock);
}

static void visual_destroy(void)
{
    /* Stop the producer before the snapshots it reads are destroyed.  The
     * render thread may still hold a cache reference; cache_stop retires the
     * published slot and the last release frees it. */
    cache_stop();

    pthread_mutex_lock(&g_overlay_lock);
    atomic_store_explicit(&g_visual_ready, 0, memory_order_release);
    for (int i = 0; i < OVERLAY_SNAPSHOTS; i++) {
        overlay_destroy(&g_visual[i]);
        memset(&g_visual[i], 0, sizeof g_visual[i]);
    }
    atomic_store_explicit(&g_visual_reading, -1, memory_order_release);
    atomic_fetch_add_explicit(&g_visual_gen, 1u, memory_order_release);
    pthread_mutex_unlock(&g_overlay_lock);
    visual_signal();
}

static int visual_initialize(int width, int height)
{
    int failed = 0;
    pthread_mutex_lock(&g_overlay_lock);
    atomic_store_explicit(&g_visual_ready, 0, memory_order_release);
    for (int i = 0; i < OVERLAY_SNAPSHOTS; i++) {
        memset(&g_visual[i], 0, sizeof g_visual[i]);
        overlay_init(&g_visual[i], width, height, NULL);
    }
    for (int i = 0; i < OVERLAY_SNAPSHOTS; i++) {
        if (controls_populate_overlay(&g_visual[i]) != 0) {
            failed = 1;
            break;
        }
        g_visual[i].alpha_mode = WC3_OVERLAY_ALPHA_PREMULTIPLIED;
    }
    if (!failed) {
        atomic_store_explicit(&g_visual_active, 0, memory_order_release);
        atomic_store_explicit(&g_visual_reading, -1, memory_order_release);
        atomic_fetch_add_explicit(&g_visual_gen, 1u, memory_order_release);
        atomic_store_explicit(&g_visual_ready, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_overlay_lock);

    if (failed) {
        OVERLAY_LOGE("overlay populate failed: %s", controls_last_error());
        visual_destroy();
        return -1;
    }
    visual_signal();
    cache_start();
    OVERLAY_LOGI("overlay visual ready %dx%d, %d elements", width, height,
                 g_visual[0].element_count);
    return 0;
}

static void publish_visual(void)
{
    WC3_TRACE_SCOPE("wc3.overlay.publish");
    pthread_mutex_lock(&g_overlay_lock);
    if (!atomic_load_explicit(&g_visual_ready, memory_order_acquire)) {
        pthread_mutex_unlock(&g_overlay_lock);
        return;
    }
    int active = atomic_load_explicit(&g_visual_active, memory_order_acquire);
    if (active >= 0 && active < OVERLAY_SNAPSHOTS &&
        g_visual[active].layout_id != controls_layout_id()) {
        pthread_mutex_unlock(&g_overlay_lock);
        return;
    }
    int next = -1;
    for (int i = 0; i < OVERLAY_SNAPSHOTS; i++) {
        if (i != active) {
            next = i;
            break;
        }
    }
    int changed = 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    int sync_failed = 0;
#endif
    if (next >= 0) {
        int rc = controls_sync_visuals(&g_visual[next]);
        if (rc < 0) {
#if WC3_DEBUG && WC3_DEBUG_INPUT
            sync_failed = 1;
#endif
        } else if (active < 0 || active >= OVERLAY_SNAPSHOTS ||
                   !overlay_visual_state_equal(&g_visual[active],
                                               &g_visual[next])) {
            /* Compare with the displayed snapshot, not with the staging
             * buffer just filled.  A release that arrives before the next
             * publish must still become visible, while a steady-state tick
             * must not present a duplicate frame. */
            atomic_store_explicit(&g_visual_active, next, memory_order_release);
            atomic_fetch_add_explicit(&g_visual_gen, 1u, memory_order_release);
            changed = 1;
        }
    }
    pthread_mutex_unlock(&g_overlay_lock);

#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_dbg_publish_calls++;
    if (changed)
        g_dbg_publish_changed++;
    else if (sync_failed)
        g_dbg_publish_errors++;
    else
        g_dbg_publish_equal++;
    if ((g_dbg_publish_calls % 300u) == 0u) {
        OVERLAY_LOGI("publish calls=%u changed=%u equal=%u errors=%u",
                     g_dbg_publish_calls, g_dbg_publish_changed,
                     g_dbg_publish_equal, g_dbg_publish_errors);
    }
#endif

    if (changed > 0) visual_signal();
}

/*
 * Rebuild every visual snapshot for the current engine layout.  This runs on
 * the input thread; it must never stop the Canvas worker (that would join a
 * thread which may be reading these snapshots).  The new overlays are built
 * outside g_overlay_lock and swapped in one step.
 */
static int visual_rebuild_layout(int width, int height)
{
    if (width <= 0 || height <= 0) return -1;

    /* Hide the previous profile while the new one is being prepared.  Input
     * already uses the new geometry, so showing the old overlay would be a
     * false picture of what a tap will hit. */
    pthread_mutex_lock(&g_overlay_lock);
    atomic_store_explicit(&g_visual_ready, 0, memory_order_release);
    atomic_fetch_add_explicit(&g_visual_gen, 1u, memory_order_release);
    pthread_mutex_unlock(&g_overlay_lock);
    visual_signal();

    Wc3Overlay rebuilt[OVERLAY_SNAPSHOTS];
    memset(rebuilt, 0, sizeof rebuilt);

    int failed = 0;
    for (int i = 0; i < OVERLAY_SNAPSHOTS; i++) {
        overlay_init(&rebuilt[i], width, height, NULL);
        if (controls_populate_overlay(&rebuilt[i]) != 0) {
            failed = 1;
            break;
        }
        rebuilt[i].alpha_mode = WC3_OVERLAY_ALPHA_PREMULTIPLIED;
    }
    if (failed) {
        OVERLAY_LOGE("overlay layout rebuild failed: %s",
                     controls_last_error());
        for (int i = 0; i < OVERLAY_SNAPSHOTS; i++)
            overlay_destroy(&rebuilt[i]);
        return -1;
    }

    pthread_mutex_lock(&g_overlay_lock);
    for (int i = 0; i < OVERLAY_SNAPSHOTS; i++) {
        overlay_destroy(&g_visual[i]);
        g_visual[i] = rebuilt[i];
        memset(&rebuilt[i], 0, sizeof rebuilt[i]);
    }
    atomic_store_explicit(&g_visual_active, 0, memory_order_release);
    atomic_store_explicit(&g_visual_reading, -1, memory_order_release);
    atomic_fetch_add_explicit(&g_visual_gen, 1u, memory_order_release);
    atomic_store_explicit(&g_visual_ready, 1, memory_order_release);
    pthread_mutex_unlock(&g_overlay_lock);

    cache_start();
    visual_signal();
    return 0;
}

static void present_blank(ANativeWindow *window, int width, int height)
{
    Wc3Overlay blank;
    memset(&blank, 0, sizeof blank);
    overlay_init(&blank, width, height, NULL);
    overlay_android_present(window, &blank);
    overlay_destroy(&blank);
}

static void *overlay_thread_main(void *arg)
{
    (void)arg;
    unsigned seen = 0;
    int first = 1;
    WC3_TRACE_THREAD_NAME("wc3-overlay");

    overlay_cond_ensure();
    for (;;) {
        pthread_mutex_lock(&g_overlay_lock);
        while (!atomic_load_explicit(&g_overlay_stop, memory_order_acquire)) {
            unsigned gen = atomic_load_explicit(&g_visual_gen,
                                                memory_order_acquire);
            if (first || gen != seen) break;
            pthread_cond_wait(&g_overlay_cond, &g_overlay_lock);
        }
        if (atomic_load_explicit(&g_overlay_stop, memory_order_acquire)) {
            pthread_mutex_unlock(&g_overlay_lock);
            break;
        }
        seen = atomic_load_explicit(&g_visual_gen, memory_order_acquire);
        first = 0;
        WC3_TRACE_SCOPE("wc3.overlay.tick");
        ANativeWindow *window = g_overlay_window;
        int width = g_overlay_width;
        int height = g_overlay_height;
        Wc3Overlay local;
        const Wc3OverlayCache *cache_view = NULL;
        int cache_slot = -1;
        int have_snapshot = 0;
        if (seen && atomic_load_explicit(&g_visual_ready,
                                         memory_order_acquire) &&
            width > 0 && height > 0) {
            int active = atomic_load_explicit(&g_visual_active,
                                              memory_order_acquire);
            if (active >= 0 && active < OVERLAY_SNAPSHOTS) {
                local = g_visual[active];
                memset(&local.cache, 0, sizeof local.cache);
                /* Acquire while the overlay lock is held: visual_destroy
                 * stops the producer under this same ordering. */
                cache_view = cache_acquire(&cache_slot);
                local.cache_view = cache_view;
                have_snapshot = 1;
            }
        }
        if (window) ANativeWindow_acquire(window);
        pthread_mutex_unlock(&g_overlay_lock);

        if (!window) {
            cache_release(cache_slot);
            continue;
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        uint64_t present_start_ns = host_now_ns();
#endif
        {
            WC3_TRACE_SCOPE("wc3.overlay.present");
            if (have_snapshot) {
                overlay_android_present(window, &local);
            } else {
                present_blank(window, width > 0 ? width : 1,
                              height > 0 ? height : 1);
            }
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        uint64_t present_end_ns = host_now_ns();
        if (present_start_ns && present_end_ns &&
            present_end_ns >= present_start_ns) {
            uint64_t elapsed_ns = present_end_ns - present_start_ns;
            g_dbg_present_ns_total += elapsed_ns;
            if (elapsed_ns > g_dbg_present_ns_max)
                g_dbg_present_ns_max = elapsed_ns;
        }
        g_dbg_presents++;
        if ((g_dbg_presents % 60u) == 0u) {
            unsigned long long avg_us =
                (unsigned long long)(g_dbg_present_ns_total /
                                     (uint64_t)g_dbg_presents / 1000ull);
            OVERLAY_LOGI("overlay presents=%u avg_us=%llu max_us=%llu",
                         g_dbg_presents, avg_us,
                         (unsigned long long)(g_dbg_present_ns_max / 1000ull));
        }
#endif
        cache_release(cache_slot);
        ANativeWindow_release(window);
    }
    return NULL;
}

static void overlay_stop(void)
{
    pthread_mutex_lock(&g_overlay_lock);
    ANativeWindow *window = g_overlay_window;
    g_overlay_window = NULL;
    int started = g_overlay_thread_started;
    if (started) {
        atomic_store_explicit(&g_overlay_stop, 1, memory_order_release);
        overlay_cond_ensure();
        pthread_cond_broadcast(&g_overlay_cond);
    }
    pthread_mutex_unlock(&g_overlay_lock);

    if (started) pthread_join(g_overlay_thread, NULL);
    if (window) ANativeWindow_release(window);

    pthread_mutex_lock(&g_overlay_lock);
    g_overlay_thread_started = 0;
    g_overlay_width = 0;
    g_overlay_height = 0;
    pthread_mutex_unlock(&g_overlay_lock);
}

static void overlay_start(ANativeWindow *window, int width, int height)
{
    if (!window || width <= 0 || height <= 0) {
        if (window) ANativeWindow_release(window);
        return;
    }
    /* The Java side does not install the overlay view in the hardware-only
     * scheme.  Keep the native side dormant too if an older activity or a
     * diagnostic path still provides a surface. */
    if (g_keyboard_mouse_enabled) {
        overlay_stop();
        ANativeWindow_release(window);
        return;
    }
    overlay_stop();
    overlay_android_configure(window, width, height);

    pthread_mutex_lock(&g_overlay_lock);
    g_overlay_window = window;
    g_overlay_width = width;
    g_overlay_height = height;
    atomic_store_explicit(&g_overlay_stop, 0, memory_order_release);
    g_overlay_thread_started = 1;
    pthread_mutex_unlock(&g_overlay_lock);

    if (pthread_create(&g_overlay_thread, NULL, overlay_thread_main, NULL) != 0) {
        pthread_mutex_lock(&g_overlay_lock);
        g_overlay_window = NULL;
        g_overlay_thread_started = 0;
        pthread_mutex_unlock(&g_overlay_lock);
        ANativeWindow_release(window);
        OVERLAY_LOGE("cannot start the overlay render thread");
    } else {
        visual_signal();
        OVERLAY_LOGI("overlay surface %dx%d started", width, height);
    }
}

static void JNICALL native_set_overlay_surface(JNIEnv *env, jobject thiz,
                                               jobject surface, jint width,
                                               jint height)
{
    (void)thiz;
    /* No overlay surface is created in the hardware-only scheme; an older
     * activity could still deliver one.  Make sure a stale render thread from
     * a previous activity in this process is stopped, then drop the surface
     * before acquiring a window. */
    if (g_keyboard_mouse_enabled) {
        overlay_stop();
        return;
    }
    if (!surface) return;
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (!window) {
        OVERLAY_LOGE("ANativeWindow_fromSurface failed");
        return;
    }
    int w = width > 0 ? (int)width : ANativeWindow_getWidth(window);
    int h = height > 0 ? (int)height : ANativeWindow_getHeight(window);
    overlay_start(window, w, h);
}

static void JNICALL native_clear_overlay_surface(JNIEnv *env, jobject thiz,
                                                 jobject surface)
{
    (void)env;
    (void)thiz;
    (void)surface;
    overlay_stop();
}

/* Dynamic-lookup fallbacks: the overlay SurfaceView can be created before
 * android_main registers any JNI method. */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeSetOverlaySurface(
    JNIEnv *env, jobject thiz, jobject surface, jint width, jint height)
{
    native_set_overlay_surface(env, thiz, surface, width, height);
}

JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeClearOverlaySurface(
    JNIEnv *env, jobject thiz, jobject surface)
{
    native_clear_overlay_surface(env, thiz, surface);
}

/*
 * Grid SurfaceView bridge.  grid_android_set_surface() takes ownership of the
 * ANativeWindow reference on both paths, so this wrapper never releases it.
 */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeSetGridSurface(
    JNIEnv *env, jobject thiz, jobject surface, jint width, jint height)
{
    (void)thiz;
    if (!surface) return;
    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (!window) return;
    grid_android_set_surface(window, (int)width, (int)height);
}

JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeClearGridSurface(
    JNIEnv *env, jobject thiz, jobject surface)
{
    (void)env;
    (void)thiz;
    (void)surface;
    grid_android_clear_surface();
}

/*
 * Activity visibility bridge.  onStart/onStop are the only callers; the grid
 * worker must not retain buffers while the window is not consumed.
 */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeSetGridActive(
    JNIEnv *env, jobject thiz, jboolean active)
{
    (void)env;
    (void)thiz;
    grid_android_set_active(active ? 1 : 0);
}

/*
 * Present-path probe (K-7).  The mask normally lives on its own SurfaceView
 * layer; when the present pass already fills the screen at exactly twice the
 * guest size it draws the mask itself.  The activity asks these two questions
 * once after the game starts: if the pass is drawing the mask, no layer is
 * created at all, otherwise the ordinary layer is installed.  Both values are
 * lock-free snapshots published by the present thread.
 */
JNIEXPORT jboolean JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeGridInPassActive(JNIEnv *env,
                                                       jobject thiz)
{
    (void)env;
    (void)thiz;
    return grid_android_present_grid_active() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_wc3_recomp_Wc3GameActivity_nativePresentFrames(JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;
    return (jint)grid_android_present_frames();
}

/*
 * Activity teardown bridge.  GameActivity does not join android_main before
 * the process can be killed after a recents swipe, so the activity asks for a
 * synchronous export while the log file and its path are still valid.
 */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeExportLog(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;
    wc3_crash_export_log();
}

JNIEXPORT jfloat JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeImePan(JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;
    pthread_mutex_lock(&g_ime_lock);
    const float pan = g_ime_pan_px;
    pthread_mutex_unlock(&g_ime_lock);
    return (jfloat)pan;
}

JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeSetGameMode(
    JNIEnv *env, jclass clazz, jstring mode)
{
    (void)clazz;
    if (!mode) return;
    const char *value = (*env)->GetStringUTFChars(env, mode, NULL);
    if (!value) return;
    if (!strcmp(value, "roc") || !strcmp(value, "tft"))
        snprintf(g_game_mode, sizeof g_game_mode, "%s", value);
    else
        LOGE("unknown game mode: %s", value);
    (*env)->ReleaseStringUTFChars(env, mode, value);
}

/* Whole-token match for a space-separated guest command line. */
static int has_arg_token(const char *args, const char *token)
{
    if (!args || !args[0] || !token || !token[0]) return 0;
    const size_t token_len = strlen(token);
    const char *p = args;
    while ((p = strstr(p, token)) != NULL) {
        const int left = (p == args) || p[-1] == ' ' || p[-1] == '\t';
        const int right = p[token_len] == '\0' || p[token_len] == ' ' ||
                          p[token_len] == '\t';
        if (left && right) return 1;
        p += token_len;
    }
    return 0;
}

/*
 * The guest changed resolution in its own Video options while the half grid was
 * active.  The HLE has already retired the half present target and switched to
 * the normal compositor path; this marshals the Java-side work (hide the mask,
 * persist the option off) to the activity's UI thread.  The HLE calls it on the
 * guest thread, so the JNI environment may need attaching first.
 */
static void on_grid_runtime_disabled(uint32_t width, uint32_t height)
{
    struct android_app *app = g_app;
    if (!app || !app->activity || !app->activity->vm ||
        !app->activity->javaGameActivity)
        return;

    JavaVM *vm = app->activity->vm;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) {
            LOGE("grid disable: cannot attach thread");
            return;
        }
        attached = 1;
    }

    jclass cls = (*env)->GetObjectClass(env, app->activity->javaGameActivity);
    jmethodID method = cls
        ? (*env)->GetMethodID(env, cls, "onGridRuntimeDisabled", "(II)V")
        : NULL;
    if (method) {
        (*env)->CallVoidMethod(env, app->activity->javaGameActivity, method,
                              (jint)width, (jint)height);
    } else {
        LOGE("grid disable: onGridRuntimeDisabled missing");
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attached) (*vm)->DetachCurrentThread(vm);
}

/*
 * Called before GameActivity.onCreate starts android_main.  Only the variables
 * owned by the settings screen are written; a host launch without the launch
 * bundle never reaches this function, so ADB/diagnostic launches keep their
 * environment untouched.
 */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeApplyLaunchSettings(
    JNIEnv *env, jclass clazz, jstring game_dir, jint width, jint height,
    jboolean sound, jstring extra_args, jstring driver_id, jstring driver_root,
    jstring hook_dir, jstring dxvk_version, jstring dxvk_config_path,
    jboolean double_tap_gestures, jboolean direct_touch_enabled,
    jboolean keyboard_mouse_enabled,
    jint double_tap_timeout_ms,
    jint long_press_timeout_ms, jint tap_click_delay_ms,
    jint selection_cap, jboolean hide_cursor, jboolean parallel_execution,
    jint overlay_opacity_percent, jboolean grid_enabled,
    jint grid_darken_percent, jint grid_cycle_seconds, jstring present_scale,
    jstring present_mode, jint present_buffers, jstring worker_cpus,
    jint main_cpu, jboolean direct_upload, jboolean show_dpad,
    jint pan_speed_percent, jint aa_mode)
{
    /* JNI has no type checking between two jstring parameters.  Keep this
     * order identical to Wc3GameActivity.nativeApplyLaunchSettings: id before
     * root, DXVK version and config path, then the two gesture flags, the
     * hardware-only flag and the timers, the SIMPLE tap delay, the selection
     * cap (12/24/40), the hideCursor toggle, the derived parallelExecution
     * flag, the overlay opacity percent, then the grid toggle, darken percent
     * and cycle seconds, the presentation scale string, the screen present
     * mode string plus buffering count, the comma-separated worker CPU list,
     * the main-thread CPU, the direct-upload toggle, the D-pad visibility
     * toggle, the direct-touch pan speed percent, and the AA mode last, or
     * values are copied into the wrong slot. */
    (void)clazz;
    /* Enable the logcat tee before the first GPU/present log of this process.
     * Those lines arrive before android_main opens the boot log, so the tee
     * buffers them until the flush in app_boot. */
    wc3_log_tee_enable();
    wc3_legacy_set_grid_disabled_callback(on_grid_runtime_disabled);
    grid_android_configure(grid_enabled ? 1 : 0, (int)grid_darken_percent,
                           (int)grid_cycle_seconds);
    g_double_tap_gestures = double_tap_gestures ? 1 : 0;
    g_direct_touch_enabled = direct_touch_enabled ? 1 : 0;
    g_keyboard_mouse_enabled = keyboard_mouse_enabled ? 1 : 0;
    g_double_tap_timeout_ms = (int)double_tap_timeout_ms;
    g_long_press_timeout_ms = (int)long_press_timeout_ms;
    g_tap_click_delay_ms = (int)tap_click_delay_ms;
    g_overlay_opacity_percent = (int)overlay_opacity_percent;
    g_show_dpad = show_dpad ? 1 : 0;
    g_pan_speed_percent = (int)pan_speed_percent;
    /* The 24-unit selection module latches this before the first panel is
     * constructed.  "1" enables the 24-unit cap and the 8x3 panel; "0" (the
     * product default) keeps the original 12-unit cap and 6x2 panel without a
     * second corpus. */
    /* The selection cap is a runtime choice over the fixed 40-unit structure:
     * 12 keeps the original 6x2 panel, 24 uses 8x3, 40 adds the 10x4 panel.
     * Anything else falls back to the product default of 12. */
    {
        char selection_cap_value[4];
        int cap = (selection_cap == 24 || selection_cap == 40)
                      ? (int)selection_cap
                      : 12;
        snprintf(selection_cap_value, sizeof selection_cap_value, "%d", cap);
        setenv("WC3_SELECTION_CAP", selection_cap_value, 1);
    }
    /* Direct-touch one-finger pan speed, in percent of the native 1:1 drag.
     * Zero keeps a diagnostic launch's own value; the camera unit clamps
     * 100..400 and latches the value on the first camera gesture. */
    /* Values are the indices of LaunchContract.AA_MODES:
     * 0 off, 1 layer-fxaa, 2 layer-smaa, 3 msaa2, 4 msaa4. */
    {
        const char *mode = aa_mode == 1 ? "layer-fxaa"
                         : aa_mode == 2 ? "layer-smaa"
                         : aa_mode == 3 ? "msaa2"
                         : aa_mode == 4 ? "msaa4" : "off";
        setenv("WC3_AA_MODE", mode, 1);
    }
    if (g_pan_speed_percent > 0) {
        int speed = g_pan_speed_percent;
        if (speed < 100) speed = 100;
        if (speed > 400) speed = 400;
        speed -= speed % 10;
        char pan_speed_value[8];
        snprintf(pan_speed_value, sizeof pan_speed_value, "%d", speed);
        setenv("WC3_PAN_SPEED_PERCENT", pan_speed_value, 1);
    }
    /* CCursorFrame::Render checks this before drawing the guest cursor sprite.
     * The hardware-only scheme needs the cursor on screen, so the stored touch
     * preference is ignored there.  "0" explicitly overrides an inherited
     * diagnostic value. */
    setenv("WC3_HIDE_CURSOR",
           (hide_cursor && !g_keyboard_mouse_enabled) ? "1" : "0", 1);
    /* Read once by the raycast/vertex/triangle pool startup.  "0" makes every
     * wrapper call the original sequential guest function; "1" lets the
     * existing WC3_PARALLEL_RAYCAST / WC3_VERTEX / WC3_TRIANGLE diagnostics
     * run. */
    setenv("WC3_PARALLEL_GAMEPLAY", parallel_execution ? "1" : "0", 1);
    /* The product core table: one worker per listed CPU, pinned to that CPU.
     * A single selected core is the sequential product path, so it must not
     * publish a worker list at all.  This also removes a stale list from a
     * previous launch; WC3_PARALLEL_GAMEPLAY=0 is the primary switch. */
    const char *worker_cpu_list = NULL;
    if (worker_cpus)
        worker_cpu_list = (*env)->GetStringUTFChars(env, worker_cpus, NULL);
    if (parallel_execution && worker_cpu_list && worker_cpu_list[0])
        setenv("WC3_PARALLEL_WORKER_CPUS", worker_cpu_list, 1);
    else
        unsetenv("WC3_PARALLEL_WORKER_CPUS");
    /* The boot thread pins itself to this CPU before running the guest.  It is
     * derived from the selected set (capacity, then max frequency). */
    if (main_cpu >= 0 && main_cpu < 64) {
        char main_cpu_value[8];
        snprintf(main_cpu_value, sizeof main_cpu_value, "%d", (int)main_cpu);
        setenv("WC3_MAIN_CPU", main_cpu_value, 1);
    } else {
        unsetenv("WC3_MAIN_CPU");
    }

    const char *dir = NULL;
    const char *user_args = NULL;
    const char *vulkan_root = NULL;
    const char *vulkan_id = NULL;
    const char *vulkan_hooks = NULL;
    const char *dxvk = NULL;
    const char *dxvk_config = NULL;
    const char *present = NULL;
    const char *present_mode_value = NULL;
    int dxvk_forced = 0;

    if (game_dir)
        dir = (*env)->GetStringUTFChars(env, game_dir, NULL);
    if (extra_args)
        user_args = (*env)->GetStringUTFChars(env, extra_args, NULL);
    if (driver_root)
        vulkan_root = (*env)->GetStringUTFChars(env, driver_root, NULL);
    if (driver_id)
        vulkan_id = (*env)->GetStringUTFChars(env, driver_id, NULL);
    if (hook_dir)
        vulkan_hooks = (*env)->GetStringUTFChars(env, hook_dir, NULL);
    if (dxvk_version)
        dxvk = (*env)->GetStringUTFChars(env, dxvk_version, NULL);
    if (dxvk_config_path)
        dxvk_config = (*env)->GetStringUTFChars(env, dxvk_config_path, NULL);
    if (present_scale)
        present = (*env)->GetStringUTFChars(env, present_scale, NULL);
    if (present_mode)
        present_mode_value = (*env)->GetStringUTFChars(env, present_mode, NULL);

    GPU_LOG("apply launch driver id='%s' root='%s' hooks='%s' dxvk='%s' "
            "config='%s'",
            vulkan_id ? vulkan_id : "(null)",
            vulkan_root ? vulkan_root : "(null)",
            vulkan_hooks ? vulkan_hooks : "(null)",
            dxvk ? dxvk : "(null)",
            dxvk_config ? dxvk_config : "(null)");

    /* An explicit version is a compatibility override, not an automatic
     * choice: the as-built thin bridge treats "1"/"3"/"ll" as forced and skips
     * its version selector.  The DXVK entry wrappers also suppress the
     * 3.1.1/LL -> 1.10.3 fallback while a newer archive is forced. */
    dxvk_forced = dxvk && (strcmp(dxvk, "1") == 0 || strcmp(dxvk, "3") == 0 ||
                           strcmp(dxvk, "ll") == 0);
    if (dxvk_forced)
        setenv("WC3_DXVK_VERSION", dxvk, 1);
    else
        unsetenv("WC3_DXVK_VERSION");
    GPU_LOG("DXVK selection '%s'", dxvk_forced ? dxvk : "auto");

    /* Both vendored DXVK versions read DXVK_CONFIG_FILE.  DXVK 1.10.3 has no
     * DXVK_CONFIG environment form, so the app writes one key-value file and
     * points both majors at it.  Unset the 3.1.1-only environment override so
     * an inherited shell variable cannot silently win after the file parse. */
    if (dxvk_config && dxvk_config[0]) {
        setenv("DXVK_CONFIG_FILE", dxvk_config, 1);
        GPU_LOG("DXVK config file '%s'", dxvk_config);
    } else {
        unsetenv("DXVK_CONFIG_FILE");
        GPU_LOG("DXVK config file disabled");
    }
    unsetenv("DXVK_CONFIG");

    /* The package choice is latched before android_main installs the platform
     * table.  A missing/empty root keeps the system loader. */
    snprintf(g_vulkan_driver_root, sizeof g_vulkan_driver_root, "%s",
             vulkan_root ? vulkan_root : "");
    snprintf(g_vulkan_driver_id, sizeof g_vulkan_driver_id, "%s",
             vulkan_id ? vulkan_id : "");
    snprintf(g_vulkan_driver_hook_dir, sizeof g_vulkan_driver_hook_dir, "%s",
             vulkan_hooks ? vulkan_hooks : "");

    if (dir && dir[0])
        setenv("WC3_GAME_DATA_DIR", dir, 1);
    else
        unsetenv("WC3_GAME_DATA_DIR");

    if (width > 0 && height > 0) {
        char value[16];
        snprintf(value, sizeof value, "%d", (int)width);
        setenv("WC3_DXVK_WIDTH", value, 1);
        snprintf(value, sizeof value, "%d", (int)height);
        setenv("WC3_DXVK_HEIGHT", value, 1);
    } else {
        unsetenv("WC3_DXVK_WIDTH");
        unsetenv("WC3_DXVK_HEIGHT");
    }

    char args[512];
    args[0] = '\0';
    if (user_args && user_args[0])
        snprintf(args, sizeof args, "%s", user_args);
    /* The guest-level switch stops the game from building a sound graph.  The
     * host-level switch (WC3_SOUND) is what keeps the audio subsystem itself
     * unloaded, so both are needed for a fully silent launch.  A manual
     * "-nosound" in the extra arguments turns sound off as well. */
    const int has_nosound = has_arg_token(args, "-nosound");
    const int sound_off = !sound || has_nosound;
    if (sound_off && !has_nosound) {
        static const char token[] = "-nosound";
        size_t len = strlen(args);
        const size_t token_len = sizeof token - 1u;
        if (len > 0 && len + 1u + token_len < sizeof args) {
            args[len++] = ' ';
            args[len] = '\0';
        }
        if (len + token_len < sizeof args)
            snprintf(args + len, sizeof args - len, "%s", token);
    }
    /* The sound switch is latched before android_main installs the platform
     * table.  "0" means the guest never gets an audio device and the platform
     * never opens an AAudio stream, so the audio subsystem stays unloaded: no
     * real-time callback, no mixer and no supervisor thread exist. */
    setenv("WC3_SOUND", sound_off ? "0" : "1", 1);
    if (args[0])
        setenv("WC3_ARGS", args, 1);
    else
        unsetenv("WC3_ARGS");

    /* Presentation scaling policy: "half" renders the guest at half the surface
     * and upscales 2x with nearest sampling (the grid path); anything else,
     * including the empty default, leaves the guest at native and lets the
     * compositor scale a lower mode.  The grid layer is meaningless without the
     * exact 2x source it masks, so enabling it forces the half path even when a
     * shortcut or an older settings file still says "system". */
    if (grid_enabled)
        setenv("WC3_PRESENT_SCALE", "half", 1);
    else if (present && present[0])
        setenv("WC3_PRESENT_SCALE", present, 1);
    else
        unsetenv("WC3_PRESENT_SCALE");
    const int known_screen_mode =
        present_mode_value &&
        (strcmp(present_mode_value, "fifo") == 0 ||
         strcmp(present_mode_value, "fifo_relaxed") == 0 ||
         strcmp(present_mode_value, "mailbox") == 0 ||
         strcmp(present_mode_value, "immediate") == 0);
    const char *screen_mode = known_screen_mode ? present_mode_value : "fifo";
    int screen_buffers = (int)present_buffers;
    if (screen_buffers < 0) screen_buffers = 0;
    if (screen_buffers > 2) screen_buffers = 2;
    setenv("WC3_PRESENT_MODE", screen_mode, 1);
    char screen_buffers_value[8];
    snprintf(screen_buffers_value, sizeof screen_buffers_value, "%d",
             screen_buffers);
    setenv("WC3_PRESENT_BUFFERS", screen_buffers_value, 1);
    /* Direct guest uploads place DXVK's host-visible memory inside the guest
     * window and let the thin bridge hand the guest the driver pointer.  Off
     * keeps the ordinary high mapping and the staging copy path, matching the
     * behavior before guest-window placement. */
    setenv("WC3_THIN_DIRECT", direct_upload ? "1" : "0", 1);
    /* The swap-chain wrapper applies these to DXVK's final real-window swap
     * chain when the pass is dormant.  Do not force a 1:1 presentation pass:
     * that would add a full-frame copy just to configure the mode. */
    unsetenv("WC3_PRESENT_FORCE_TARGET");

    SCALE_LOG("launch: grid=%d present_scale='%s' env='%s' saved=%dx%d "
              "screen_mode='%s' screen_buffers=%d direct_upload=%d",
              grid_enabled ? 1 : 0, present ? present : "(null)",
              getenv("WC3_PRESENT_SCALE") ? getenv("WC3_PRESENT_SCALE")
                                          : "(unset)",
              (int)width, (int)height, screen_mode, screen_buffers,
              direct_upload ? 1 : 0);

    if (wc3_android_vulkan_driver_configure(g_vulkan_driver_root,
                                            g_vulkan_driver_id,
                                            g_vulkan_driver_hook_dir) != 0)
        LOGE("Vulkan driver settings rejected (id=%s)",
             g_vulkan_driver_id);
    else
        GPU_LOG("driver settings configured");

    if (dir)
        (*env)->ReleaseStringUTFChars(env, game_dir, dir);
    if (user_args)
        (*env)->ReleaseStringUTFChars(env, extra_args, user_args);
    if (vulkan_root)
        (*env)->ReleaseStringUTFChars(env, driver_root, vulkan_root);
    if (vulkan_id)
        (*env)->ReleaseStringUTFChars(env, driver_id, vulkan_id);
    if (vulkan_hooks)
        (*env)->ReleaseStringUTFChars(env, hook_dir, vulkan_hooks);
    if (dxvk)
        (*env)->ReleaseStringUTFChars(env, dxvk_version, dxvk);
    if (dxvk_config)
        (*env)->ReleaseStringUTFChars(env, dxvk_config_path, dxvk_config);
    if (present)
        (*env)->ReleaseStringUTFChars(env, present_scale, present);
    if (present_mode_value)
        (*env)->ReleaseStringUTFChars(env, present_mode, present_mode_value);
    if (worker_cpu_list)
        (*env)->ReleaseStringUTFChars(env, worker_cpus, worker_cpu_list);
}

static void canvas_attach_provider(struct android_app *app)
{
    if (g_cache_attached || !app || !app->activity ||
        !app->activity->vm || !app->activity->javaGameActivity)
        return;

    JavaVM *vm = app->activity->vm;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return;
        attached = 1;
    }
    if (overlay_canvas_attach(env, app->activity->javaGameActivity) == 0) {
        g_cache_attached = 1;
        OVERLAY_LOGI("Canvas atlas provider attached");
    }
    if (attached) (*vm)->DetachCurrentThread(vm);
}

static void canvas_detach_provider(struct android_app *app)
{
    if (!g_cache_attached || !app || !app->activity || !app->activity->vm)
        return;

    JavaVM *vm = app->activity->vm;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return;
        attached = 1;
    }
    overlay_canvas_detach(env);
    g_cache_attached = 0;
    if (attached) (*vm)->DetachCurrentThread(vm);
}

static GameActivity *host_activity(void)
{
    return g_app && g_app->activity ? g_app->activity : NULL;
}

/* Implemented by runtime/hle/win32/ole32/ole32_hle.c.  The Java player calls
 * this after it has hidden the movie surface; the HLE then queues the
 * DirectShow completion event into the guest message loop. */
extern void wc3_hle_ole32_video_finished(int status);

static JNIEnv *video_attach_env(GameActivity *activity, int *attached)
{
    *attached = 0;
    if (!activity || !activity->vm) return NULL;

    JNIEnv *env = NULL;
    if ((*activity->vm)->GetEnv(activity->vm, (void **)&env,
                                JNI_VERSION_1_6) != JNI_OK) {
        if ((*activity->vm)->AttachCurrentThread(activity->vm, &env, NULL) !=
            JNI_OK)
            return NULL;
        *attached = 1;
    }
    return env;
}

static int video_active(void *ctx)
{
    (void)ctx;
    return atomic_load_explicit(&g_movie_active, memory_order_acquire);
}

static int video_play(void *ctx, const char *host_path)
{
    (void)ctx;
    GameActivity *activity = host_activity();
    if (!activity || !activity->javaGameActivity || !host_path ||
        !host_path[0])
        return -1;
    MOVIE_LOG("[jni] video_play path=%s", host_path);

    int attached = 0;
    JNIEnv *env = video_attach_env(activity, &attached);
    if (!env) return -1;

    int rc = -1;
    jclass cls = (*env)->GetObjectClass(env, activity->javaGameActivity);
    if (cls) {
        jmethodID method = (*env)->GetMethodID(
            env, cls, "playMovie", "(Ljava/lang/String;)Z");
        if (method) {
            jstring path = (*env)->NewStringUTF(env, host_path);
            if (path) {
                /* Publish the gate before the player can finish.  The worker
                 * runs as soon as playMovie() posts it, so a fast parse
                 * failure would otherwise clear the flag from
                 * nativeMovieFinished() and then be overwritten here. */
                atomic_store_explicit(&g_movie_active, 1,
                                      memory_order_release);
                MOVIE_LOG("[jni] movie gate on (playMovie pending)");
                jboolean started = (*env)->CallBooleanMethod(
                    env, activity->javaGameActivity, method, path);
                if ((*env)->ExceptionCheck(env)) {
                    MOVIE_LOGE("[jni] video_play: Java exception in playMovie");
#if WC3_DEBUG && WC3_DEBUG_MOVIE
                    (*env)->ExceptionDescribe(env);
#endif
                    (*env)->ExceptionClear(env);
                    started = JNI_FALSE;
                }
                if (!started)
                    MOVIE_LOGE("[jni] video_play: playMovie returned false");
                if (started) {
                    rc = 0;
                    MOVIE_LOG("[jni] movie play accepted");
                } else {
                    atomic_store_explicit(&g_movie_active, 0,
                                          memory_order_release);
                    MOVIE_LOG("[jni] movie gate off (playMovie rejected)");
                }
                (*env)->DeleteLocalRef(env, path);
            } else {
                MOVIE_LOGE("[jni] video_play: NewStringUTF failed");
#if WC3_DEBUG && WC3_DEBUG_MOVIE
                (*env)->ExceptionDescribe(env);
#endif
                (*env)->ExceptionClear(env);
            }
        } else {
            MOVIE_LOGE("[jni] video_play: playMovie method not found");
            (*env)->ExceptionClear(env);
        }
        (*env)->DeleteLocalRef(env, cls);
    } else {
        (*env)->ExceptionClear(env);
    }

    if (attached) (*activity->vm)->DetachCurrentThread(activity->vm);
    return rc;
}

static void video_stop(void *ctx)
{
    (void)ctx;
    MOVIE_LOG("[jni] video_stop gate off");
    atomic_store_explicit(&g_movie_active, 0, memory_order_release);
    GameActivity *activity = host_activity();
    if (!activity || !activity->javaGameActivity) return;

    int attached = 0;
    JNIEnv *env = video_attach_env(activity, &attached);
    if (!env) return;

    jclass cls = (*env)->GetObjectClass(env, activity->javaGameActivity);
    if (cls) {
        jmethodID method = (*env)->GetMethodID(env, cls, "stopMovie", "()V");
        if (method)
            (*env)->CallVoidMethod(env, activity->javaGameActivity, method);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, cls);
    } else {
        (*env)->ExceptionClear(env);
    }

    if (attached) (*activity->vm)->DetachCurrentThread(activity->vm);
}

JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeMovieFinished(JNIEnv *env, jclass clazz,
                                                    jint status)
{
    (void)env;
    (void)clazz;
    MOVIE_LOG("[jni] movie_finished status=%d gate off", (int)status);
    atomic_store_explicit(&g_movie_active, 0, memory_order_release);
    wc3_hle_ole32_video_finished((int)status);
}

static void ime_clear_locked(void)
{
    g_ime_text_len = 0;
    if (g_ime_text) g_ime_text[0] = '\0';
}

static int ime_reserve_locked(int length)
{
    if (length < 0) return 0;
    if (length + 1 <= g_ime_text_cap) return 1;

    int cap = g_ime_text_cap > 0 ? g_ime_text_cap : 64;
    while (cap < length + 1) {
        if (cap > 1 << 20) {
            cap = length + 1;
            break;
        }
        cap *= 2;
    }
    char *next = (char *)realloc(g_ime_text, (size_t)cap);
    if (!next) return 0;
    g_ime_text = next;
    g_ime_text_cap = cap;
    return 1;
}

static float ime_input_pan(void)
{
    pthread_mutex_lock(&g_ime_lock);
    const float pan = g_ime_pan_px;
    pthread_mutex_unlock(&g_ime_lock);
    return pan;
}

/* Apply the current pan on the UI thread.  The runnable asks the native side
 * for the value when it runs, so a show from the guest thread and an inset
 * update from the UI thread cannot overwrite a newer translation with an
 * older one. */
static void ime_request_pan_refresh(GameActivity *activity)
{
    if (!activity || !activity->vm || !activity->javaGameActivity)
        return;

    JavaVM *vm = activity->vm;
    JNIEnv *env = NULL;
    int attached = 0;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) {
            IME_LOGE("IME pan: cannot attach thread");
            return;
        }
        attached = 1;
    }

    jclass cls = (*env)->GetObjectClass(env, activity->javaGameActivity);
    jmethodID method = cls
        ? (*env)->GetMethodID(env, cls, "requestImePan", "()V")
        : NULL;
    if (method) {
        (*env)->CallVoidMethod(env, activity->javaGameActivity, method);
    } else {
        IME_LOGE("IME pan: requestImePan missing");
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (attached) (*vm)->DetachCurrentThread(vm);
}

static void ime_pan_update(GameActivity *activity)
{
    pthread_mutex_lock(&g_window_lock);
    const uint32_t surface_h = g_surface_h;
    pthread_mutex_unlock(&g_window_lock);

    float previous;
    float desired;
    int inset;
    int rect_valid;
    Wc3LegacyKeyboardRect rect;

    pthread_mutex_lock(&g_ime_lock);
    previous = g_ime_pan_px;
    inset = g_ime_inset_bottom;
    rect_valid = g_ime_rect_valid;
    rect = g_ime_rect;
    if (g_ime_active && rect_valid)
        desired = wc3_legacy_keyboard_pan_px(&rect, inset, surface_h);
    else
        desired = 0.0f;
    g_ime_pan_px = desired;
    pthread_mutex_unlock(&g_ime_lock);

    if (desired == previous)
        return;

    if (rect_valid) {
        IME_LOG("pan %.1f -> %.1f inset=%d surface=%u field=%.3f,%.3f..%.3f,%.3f",
                previous, desired, inset, (unsigned)surface_h,
                rect.left, rect.top, rect.right, rect.bottom);
    } else {
        IME_LOG("pan %.1f -> %.1f inset=%d surface=%u field=none",
                previous, desired, inset, (unsigned)surface_h);
    }
    ime_request_pan_refresh(activity);
}

/* The IME inset is the only reliable keyboard height: the native window stays
 * full-screen and the swap chain keeps its extent while the IME is open. */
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

static void ime_install(struct android_app *app)
{
    if (!app || !app->activity || !app->activity->callbacks) {
        LOGE("GameActivity callbacks are NULL; IME bridge unavailable");
        return;
    }

    GameActivityCallbacks *callbacks = app->activity->callbacks;
    callbacks->onTextInputEvent = ime_text_changed;
    callbacks->onEditorAction = ime_editor_action;
    callbacks->onSoftwareKeyboardVisibilityChanged = ime_visibility;
    callbacks->onWindowInsetsChanged = ime_window_insets;
    wc3_legacy_set_keyboard_bridge(ime_show, ime_hide);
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
    g_app = app;
    app->onAppCmd = on_app_cmd;

    /* Relative mouse axes are opt-in in GameActivity.  Enable them before the
     * first input buffer is swapped: pointer capture writes the movement to
     * RELATIVE_X/Y and the wheel to VSCROLL/HSCROLL. */
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_RELATIVE_X);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_RELATIVE_Y);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_VSCROLL);
    GameActivityPointerAxes_enableAxis(AMOTION_EVENT_AXIS_HSCROLL);

    ime_install(app);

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

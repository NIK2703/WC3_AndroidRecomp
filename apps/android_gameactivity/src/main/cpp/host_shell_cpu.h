/* CPU affinity, data-directory and overlay-cache helpers for host_shell.c.
 * Moved verbatim out of host_shell.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_ANDROID_GAMEACTIVITY_HOST_SHELL_CPU_H
#define WC3_ANDROID_GAMEACTIVITY_HOST_SHELL_CPU_H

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

/* Read an affinity mask.  pid 0 is the calling thread; a positive pid is the
 * target thread.  The process cpuset itself comes from
 * wc3_affinity_process_cpuset(), never from this per-thread mask. */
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
    return wc3_affinity_process_cpuset(out);
}

/* Apply a 64-bit mask to the calling thread through a full-size kernel mask.
 * The kernel can silently intersect a request with the current cpuset, so
 * read back the applied mask and require the exact requested set. */
static int set_thread_cpu_mask(unsigned long long set)
{
#if defined(__NR_sched_setaffinity)
    unsigned char mask[WC3_CPU_MASK_BYTES];
    unsigned long long actual = 0;

    memset(mask, 0, sizeof mask);
    for (unsigned cpu = 0; cpu < 64u; cpu++) {
        if (set & (1ull << cpu))
            mask[cpu >> 3] |= (unsigned char)(1u << (cpu & 7u));
    }
    if (syscall(__NR_sched_setaffinity, 0, sizeof mask, mask) != 0)
        return 0;
    if (read_cpu_mask_for(0, &actual) && actual != set) {
        errno = EINVAL;
        return 0;
    }
    return 1;
#else
    (void)set;
    return 0;
#endif
}

static void capture_process_cpu_mask(void)
{
    unsigned long long mask = 0;

    /* The authoritative process cpuset reads cgroupfs first and then the
     * union of thread masks; the calling thread's own mask is only the last
     * fallback when the kernel refuses every process query. */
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
    if (!mask) {
        /* Restore the live process cpuset, not the launch snapshot: Android
         * can widen the cpuset after android_main captured it. */
        if (!wc3_affinity_process_cpuset(&mask))
            mask = captured_process_cpu_mask();
    }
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
    /* Validate against the process cpuset, not the leader's transient
     * per-thread affinity.  This thread may already be narrowed by the
     * pthread_create trampoline; sched_setaffinity can widen it back to any
     * CPU in the process cpuset.  When the cpuset is still narrow, the
     * supervisor retries this pin after foreground promotion. */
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


#endif /* WC3_ANDROID_GAMEACTIVITY_HOST_SHELL_CPU_H */

/* Overlay cache, visual, JNI surface and launch-settings helpers for host_shell.c.
 * Moved verbatim out of host_shell.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_ANDROID_GAMEACTIVITY_HOST_SHELL_OVERLAY_H
#define WC3_ANDROID_GAMEACTIVITY_HOST_SHELL_OVERLAY_H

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
 * App visibility bridge for the Present frame-rate policy.  onStart/onStop
 * are the only callers; the grid worker must not retain buffers while the
 * window is not consumed.  While stopped, the Present pacer uses the
 * configured background cap (default 1 FPS); onStart restores the foreground
 * caps.
 */
JNIEXPORT void JNICALL
Java_wc3_recomp_Wc3GameActivity_nativeSetAppVisible(
    JNIEnv *env, jobject thiz, jboolean visible)
{
    (void)env;
    (void)thiz;
    wc3_game_state_set_background(visible ? 0 : 1);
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
    jint pan_speed_percent, jint max_fps, jint menu_max_fps,
    jboolean menu_max_fps_enabled, jint background_max_fps,
    jint aa_mode)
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
     * toggle, the direct-touch pan speed percent, the gameplay frame-rate cap
     * (0..1000, 0 = off), the menu frame-rate cap (same contract), whether
     * that separate menu cap is enabled, the background frame-rate cap
     * (1..30, default 1), and the AA mode last, or values are copied into the
     * wrong slot. */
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
    /* The selection cap is a runtime choice over the adaptive corpus:
     * 12 keeps the exact original 6x2 path, 24 selects the 8x3 panel and 40
     * the 10x4 panel.  Anything else falls back to the product default 12.
     * The boot check treats 12 as ORIG (the exact OFF path) and only changes
     * the profile when the selected cap is 24 or 40.  Product and debug
     * builds both carry the adaptive corpus; explicit --selection off remains
     * the exact baseline. */
#if defined(WC3_SELECTION_PROFILE) ||                                      \
    (defined(WC3_SELECTION_DUAL) && WC3_SELECTION_DUAL)
    {
        char selection_cap_value[4];
        int cap = (selection_cap == 24 || selection_cap == 40)
                      ? (int)selection_cap
                      : 12;
        snprintf(selection_cap_value, sizeof selection_cap_value, "%d", cap);
        setenv("WC3_SELECTION_CAP", selection_cap_value, 1);
    }
#else
    (void)selection_cap;
#endif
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
    /* Guest frame-rate caps enforced at the HLE Present boundary.  Gameplay
     * uses the main slider.  Menus inherit WC3_MAX_FPS unless the separate
     * menu cap is enabled; when enabled it uses the 20..240 menu slider
     * (out-of-range falls back to the 60 FPS default), and when disabled an
     * inherited value is removed so frame_pacer.cpp falls back to
     * WC3_MAX_FPS. */
    {
        int fps = (int)max_fps;
        if (fps < 20 || fps > 240) fps = 60;
        char max_fps_value[8];
        snprintf(max_fps_value, sizeof max_fps_value, "%d", fps);
        setenv("WC3_MAX_FPS", max_fps_value, 1);
    }
    if (menu_max_fps_enabled) {
        int menu_fps = (int)menu_max_fps;
        if (menu_fps < 20 || menu_fps > 240) menu_fps = 60;
        char menu_max_fps_value[8];
        snprintf(menu_max_fps_value, sizeof menu_max_fps_value, "%d",
                 menu_fps);
        setenv("WC3_MENU_MAX_FPS", menu_max_fps_value, 1);
    } else {
        unsetenv("WC3_MENU_MAX_FPS");
    }
    /* Background Present cap: 1..30 FPS, default 1.  Out-of-range values fall
     * back to the 1 FPS product default. */
    {
        int background_fps = (int)background_max_fps;
        if (background_fps < 1 || background_fps > 30) background_fps = 1;
        char background_fps_value[8];
        snprintf(background_fps_value, sizeof background_fps_value, "%d",
                 background_fps);
        setenv("WC3_BACKGROUND_MAX_FPS", background_fps_value, 1);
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
    /* DXVK's FpsLimiter overlays DXVK_FRAME_RATE on top of the config file
     * (1.10.3 marks it as an env override).  The frame cap lives in the HLE
     * Present pacer, so an inherited variable must not re-enable DXVK's. */
    unsetenv("DXVK_FRAME_RATE");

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

#endif /* WC3_ANDROID_GAMEACTIVITY_HOST_SHELL_OVERLAY_H */

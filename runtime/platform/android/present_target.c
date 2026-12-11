#include "present_target.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <errno.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "grid_android.h"
#include "present_target_policy.h"
#include "wc3_debug.h"

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
#define PT_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3present", __VA_ARGS__)
#else
#define PT_LOG(...) ((void)0)
#endif

/*
 * DXVK keeps `caps.minImageCount + 1` swap chain images (pickImageCount in
 * vulkan_presenter.cpp), and the producer side of this reader must be able to
 * dequeue that many at once or vkCreateSwapchainKHR deadlocks in dequeueBuffer.
 * The device reports minImageCount=4 for the real window, so 8 leaves room for
 * a driver that reports more, and costs 8 * 2.6 MB in half mode.
 */
#define PT_MAX_IMAGES 8

/* Bounded drain: a frame queues one image, so a handful covers a backlog after
 * a pause.  The loop exists to keep the call O(1) if a driver misbehaves. */
#define PT_DRAIN_LIMIT 6

/* Published to the DXVK Win32 shim (third_party/dxvk/shim/dxvk_win32.cpp). */
extern void wc3_android_set_present_target(ANativeWindow *window,
                                           uint32_t width, uint32_t height);
/* Grid off at a guest extent below the surface: DXVK presents directly into
 * the real window, whose buffer geometry is the guest extent.  The compositor
 * scales the layer to the view; no reader and no screen swap chain exist. */
extern void wc3_android_set_direct_present(uint32_t width, uint32_t height);

/* Readers that were unpublished while DXVK might still own a swap chain on
 * their window.  They are destroyed only by reap(), after that swap chain is
 * gone.  Four slots cover every realistic start/retire sequence in one
 * session; if the array is full the reader is leaked on purpose, because a
 * use-after-free here is worse than a few megabytes until process exit. */
#define PT_MAX_RETIRED 4

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AImageReader *g_reader;
static ANativeWindow *g_window;
static AImageReader *g_retired_readers[PT_MAX_RETIRED];
static ANativeWindow *g_retired_windows[PT_MAX_RETIRED];
static _Atomic uint32_t g_width;
static _Atomic uint32_t g_height;
/* Surface extent last reported by the mode layer.  This is the same value the
 * half-mode choice was derived from and it does not move when the screen swap
 * chain changes the real window's buffer geometry. */
static _Atomic uint32_t g_surface_width;
static _Atomic uint32_t g_surface_height;
/* Guest display mode, i.e. the extent the game itself renders at.  Every
 * presentation shape knows it (reader, direct real window, native), while the
 * swap chain extent is only guaranteed to equal it on the reader path: a WSI
 * that ignores the buffer geometry reports the SurfaceView size instead. */
static _Atomic uint32_t g_mode_width;
static _Atomic uint32_t g_mode_height;
static _Atomic int g_active;
static _Atomic int g_half_grid;
/* Grid off below native: DXVK owns the real window and the compositor scales
 * its guest-sized buffers. No reader is involved. */
static _Atomic int g_direct;
static _Atomic uint32_t g_direct_width;
static _Atomic uint32_t g_direct_height;

/* Number of images the reader was created with (K-2).  The default is the
 * historical 8; the pass replaces it with minImageCount + 2 once it knows the
 * producer surface's real minimum, which is before DXVK creates its swap
 * chain.  `g_guest_swapchain_live` prevents a resize after that point: the
 * reader cannot be destroyed while a swap chain references its buffers. */
static uint32_t g_reader_images = PT_MAX_IMAGES;
static _Atomic int g_guest_swapchain_live;

/* Published display plan (K-1).  The mode layer computes it once per change and
 * every reader takes a snapshot, so the pass, `ensure` and the shim cannot
 * disagree about the frame's shape.  Written under g_lock; generation 0 means
 * "nothing published yet".  The struct is tiny and publication happens on a
 * mode change, so a short copy under the lock is cheaper than a seqlock. */
static Wc3DisplayPlan g_plan;
static uint32_t g_plan_generation;

/* Caller holds g_lock. */
static void pt_publish_plan_locked(const Wc3DisplayPlan *plan)
{
    g_plan = *plan;
    g_plan.generation = ++g_plan_generation;
}

/* Caller holds g_lock.  A retired target has no canvas and the pass is not
 * involved until the next ensure() publishes a new plan.  `filter` and
 * `system_scale` are rewritten so the snapshot is self-consistent: any reader
 * that recomputes the direct predicate from it gets "pass bypassed", the same
 * answer `direct` already carries. */
static void pt_retire_plan_locked(void)
{
    g_plan.target_w = 0;
    g_plan.target_h = 0;
    g_plan.filter = PRESENT_SCALE_FILTER_NONE;
    g_plan.system_scale =
        (g_plan.guest_w != g_plan.surface_w ||
         g_plan.guest_h != g_plan.surface_h)
            ? 1
            : 0;
    g_plan.direct = 1;
    g_plan.generation = ++g_plan_generation;
}

static void pt_publish_plan(const Wc3DisplayPlan *plan)
{
    pthread_mutex_lock(&g_lock);
    pt_publish_plan_locked(plan);
    pthread_mutex_unlock(&g_lock);
}

/* Queue-buffer geometry.  Best effort on purpose: the reader was already
 * created at the guest extent and the swap chain extent comes from the surface
 * capabilities, so this call only helps a WSI that derives currentExtent from
 * the requested buffer dimensions.  Its return value is logged, not fatal. */
static void pt_apply_geometry(ANativeWindow *window, uint32_t width,
                              uint32_t height)
{
    int rc = ANativeWindow_setBuffersGeometry(window, (int32_t)width,
                                              (int32_t)height,
                                              WINDOW_FORMAT_RGBA_8888);
    if (rc != 0) {
        PT_LOG("geometry %ux%u rejected rc=%d", width, height, rc);
    }
}

static void pt_publish(uint32_t width, uint32_t height)
{
    atomic_store_explicit(&g_width, width, memory_order_relaxed);
    atomic_store_explicit(&g_height, height, memory_order_relaxed);
    atomic_store_explicit(&g_direct, 0, memory_order_release);
    atomic_store_explicit(&g_direct_width, 0, memory_order_relaxed);
    atomic_store_explicit(&g_direct_height, 0, memory_order_relaxed);
    wc3_android_set_present_target(g_window, width, height);
    PT_LOG("publish guest=%ux%u window=%p", width, height, (void *)g_window);
}

/* Bounded drain of one reader.  Caller holds g_lock. */
static void pt_drain_reader(AImageReader *reader)
{
    for (int i = 0; reader && i < PT_DRAIN_LIMIT; ++i) {
        AImage *image = NULL;
        if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK ||
            !image) {
            break;
        }
        AImage_delete(image);
    }
}

/* Caller holds g_lock. */
static void pt_destroy_reader(AImageReader *reader, ANativeWindow *window)
{
    pt_drain_reader(reader);
    if (reader) AImageReader_delete(reader);
    if (window) ANativeWindow_release(window);
}

/* Caller holds g_lock.  Park a reader whose producer may still feed a live
 * VkSwapchainKHR.  It is destroyed only by reap(). */
static void pt_park_locked(AImageReader *reader, ANativeWindow *window)
{
    if (!reader) return;

    int slot = -1;
    for (int i = 0; i < PT_MAX_RETIRED; ++i) {
        if (!g_retired_readers[i]) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        /* No safe place to park it.  Leaking is deliberate: deleting now can
         * free buffers a live VkSwapchain still references. */
        PT_LOG("retire: no free slot, leaking reader %p", (void *)reader);
        return;
    }

    g_retired_readers[slot] = reader;
    g_retired_windows[slot] = window;
}

/* Caller holds g_lock.  The reader and window move to the retired list; they
 * are not destroyed here.  A direct real-window target is unpublished too. */
static void pt_retire_locked(void)
{
    int published = 0;

    if (g_reader) {
        pt_park_locked(g_reader, g_window);
        g_reader = NULL;
        g_window = NULL;
        published = 1;
    }
    if (atomic_load_explicit(&g_direct, memory_order_relaxed)) {
        atomic_store_explicit(&g_direct, 0, memory_order_release);
        atomic_store_explicit(&g_direct_width, 0, memory_order_relaxed);
        atomic_store_explicit(&g_direct_height, 0, memory_order_relaxed);
        published = 1;
    }
    /* The plan is retired even when no producer was published: ensure() may
     * have published a direct plan that a failed start never turned into a
     * producer, and a stale canvas must not survive into the next frame. */
    if (g_plan.target_w || g_plan.target_h || !g_plan.direct)
        pt_retire_plan_locked();

    if (!published) return;

    atomic_store_explicit(&g_active, 0, memory_order_release);
    /* Clears the producer and the direct mode in one step and restores the
     * real window's geometry to the surface extent.  DXVK sees the generation
     * change and rebuilds its presenter on the real window. */
    wc3_android_set_present_target(NULL, 0, 0);
    atomic_store_explicit(&g_width, 0, memory_order_relaxed);
    atomic_store_explicit(&g_height, 0, memory_order_relaxed);
    PT_LOG("retire: target unpublished");
}

int wc3_present_target_start(uint32_t width, uint32_t height)
{
    if (!width || !height) return -EINVAL;

    PT_LOG("start request %ux%u active=%d", width, height,
           atomic_load_explicit(&g_active, memory_order_relaxed) ? 1 : 0);

    pthread_mutex_lock(&g_lock);

    if (g_reader &&
        atomic_load_explicit(&g_width, memory_order_relaxed) == width &&
        atomic_load_explicit(&g_height, memory_order_relaxed) == height) {
        pt_apply_geometry(g_window, width, height);
        pthread_mutex_unlock(&g_lock);
        PT_LOG("extent %ux%u (already started)", width, height);
        return 0;
    }

    AImageReader *reader = NULL;
    /* RGBA8, not PRIVATE: the producer window is handed to Vulkan's Android
     * WSI, which has to name a VkFormat for the buffers it dequeues.  An
     * implementation-defined private format leaves that naming to the vendor,
     * while RGBA8 maps to VK_FORMAT_R8G8B8A8_UNORM on every driver and is the
     * same 32-bit order the real SurfaceView reports.  AImageReader takes an
     * AHardwareBuffer format, and this is the RGBA8 value. */
    media_status_t status = AImageReader_newWithUsage(
        (int32_t)width, (int32_t)height, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
        (int32_t)g_reader_images, &reader);
    if (status != AMEDIA_OK || !reader) {
        pthread_mutex_unlock(&g_lock);
        PT_LOG("reader create %ux%u failed status=%d", width, height,
               (int)status);
        return status ? -(int)status : -ENOMEM;
    }

    ANativeWindow *window = NULL;
    status = AImageReader_getWindow(reader, &window);
    if (status != AMEDIA_OK || !window) {
        AImageReader_delete(reader);
        pthread_mutex_unlock(&g_lock);
        PT_LOG("reader window failed status=%d", (int)status);
        return status ? -(int)status : -ENODEV;
    }
    /* AImageReader_getWindow returns a new reference; this module owns it. */

    pt_apply_geometry(window, width, height);

    PT_LOG("reader %ux%u window geometry=%dx%d format=%d",
           width, height, ANativeWindow_getWidth(window),
           ANativeWindow_getHeight(window), ANativeWindow_getFormat(window));

    /* A reader's extent is fixed at creation; its producer surface reports
     * that extent to the Vulkan WSI.  Keeping the old reader and only changing
     * its buffer geometry would leave DXVK recreating a swap chain against the
     * old caps, so a new extent gets a new reader.  The old one is parked
     * until DXVK has destroyed the swap chain that references it. */
    pt_park_locked(g_reader, g_window);

    g_reader = reader;
    g_window = window;
    /* A freshly created reader has no swap chain yet, so the pass may still
     * resize it once it learns the surface's real minImageCount (K-2). */
    atomic_store_explicit(&g_guest_swapchain_live, 0, memory_order_release);
    pt_publish(width, height);
    atomic_store_explicit(&g_active, 1, memory_order_release);

#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    int32_t max_images = 0;
    AImageReader_getMaxImages(reader, &max_images);
#endif
    pthread_mutex_unlock(&g_lock);

    PT_LOG("started %ux%u window=%p maxImages=%d", width, height,
           (void *)window, (int)max_images);
    return 0;
}

/* Grid off below native: DXVK presents into the real window at the guest
 * geometry; active() stays false, so the present hook forwards unchanged. */
static int pt_start_direct(uint32_t width, uint32_t height)
{
    if (!width || !height) return -EINVAL;

    pthread_mutex_lock(&g_lock);
    if (atomic_load_explicit(&g_direct, memory_order_relaxed) &&
        atomic_load_explicit(&g_direct_width, memory_order_relaxed) == width &&
        atomic_load_explicit(&g_direct_height, memory_order_relaxed) == height) {
        wc3_android_set_direct_present(width, height);
        pthread_mutex_unlock(&g_lock);
        PT_LOG("direct %ux%u (already started)", width, height);
        return 0;
    }

    /* Unpublish a reader or an older direct extent before publishing the new
     * one.  The reader is parked, not deleted: DXVK may still own a swap chain
     * on its window. */
    pt_retire_locked();

    atomic_store_explicit(&g_direct_width, width, memory_order_relaxed);
    atomic_store_explicit(&g_direct_height, height, memory_order_relaxed);
    atomic_store_explicit(&g_direct, 1, memory_order_release);
    wc3_android_set_direct_present(width, height);
    pthread_mutex_unlock(&g_lock);

    PT_LOG("direct started %ux%u (real window)", width, height);
    return 0;
}

void wc3_present_target_drain(void)
{
    if (!atomic_load_explicit(&g_active, memory_order_acquire)) return;

    pthread_mutex_lock(&g_lock);
    pt_drain_reader(g_reader);
    pthread_mutex_unlock(&g_lock);
}

int wc3_present_target_set_extent(uint32_t width, uint32_t height)
{
    if (!width || !height) return -EINVAL;
    if (atomic_load_explicit(&g_direct, memory_order_acquire))
        return pt_start_direct(width, height);
    if (!wc3_present_target_active()) return 0;

    /* The reader cannot be resized in place: replace it and park the old one
     * until DXVK destroys the swap chain that references it. */
    return wc3_present_target_start(width, height);
}

int wc3_present_target_ensure(uint32_t guest_w, uint32_t guest_h,
                              uint32_t surface_w, uint32_t surface_h)
{
    if (!guest_w || !guest_h || !surface_w || !surface_h) return -EINVAL;

    /* Remember the surface extent the mode layer is working against.  The
     * pass must not re-read the live ANativeWindow geometry: after the screen
     * swap chain is created that value can be the swap chain extent, not the
     * SurfaceView.  Using it for the half test would then never see exact
     * half and would silently take the compositor path. */
    atomic_store_explicit(&g_surface_width, surface_w, memory_order_relaxed);
    atomic_store_explicit(&g_surface_height, surface_h, memory_order_relaxed);
    atomic_store_explicit(&g_mode_width, guest_w, memory_order_relaxed);
    atomic_store_explicit(&g_mode_height, guest_h, memory_order_relaxed);

    int needed =
        wc3_present_pass_needed(guest_w, guest_h, surface_w, surface_h);
    const int halfGrid = wc3_present_target_half_grid();
    int forcePass = 0;
#if WC3_DEBUG && WC3_DEBUG_GRAPHICS
    /* A/B and regression lever: force the pass even when it is a 1:1 copy, so
     * the old always-on behaviour can be reproduced on a device. */
    const char *force = getenv("WC3_PRESENT_FORCE");
    if (force && *force && strcmp(force, "0") != 0) {
        forcePass = 1;
        PT_LOG("force pass for %ux%u on %ux%u", guest_w, guest_h, surface_w,
               surface_h);
    }
#endif

    /* Grid off at a lower mode has no work for the pass: the real window's
     * buffer geometry is the guest extent and the compositor scales it.
     * Half-grid keeps the reader and screen pass for the exact 2x nearest
     * image the grid masks.  The decision is taken by the plan's filter, not
     * by the raw flag: a half flag on an odd surface (or on a mode below half)
     * still yields the copy branch, and that copy is exactly what the direct
     * window does without a reader, a second swap chain or a full-frame copy.
     * Screen present settings apply to DXVK's final real-window swap chain,
     * not to a forced 1:1 pass. */
    const int direct = wc3_present_target_use_direct(
        guest_w, guest_h, surface_w, surface_h, halfGrid, forcePass);

    /* Publish the one plan every reader will use.  It is computed here, on the
     * mode-change thread, and not re-derived per frame: `direct` says whether
     * the pass is involved at all, while `needed` only says the two extents
     * differ.  A forced pass (debug) keeps the canvas even at a 1:1 size. */
    {
        Wc3DisplayPlan plan = wc3_display_plan_compute(
            guest_w, guest_h, surface_w, surface_h, halfGrid);
        plan.direct = wc3_display_plan_direct(&plan, forcePass);
        pt_publish_plan(&plan);
    }

    PT_LOG("ensure guest=%ux%u surface=%ux%u needed=%d direct=%d active=%d "
           "half=%d",
           guest_w, guest_h, surface_w, surface_h, needed, direct,
           wc3_present_target_active(), halfGrid);

    if (direct) return pt_start_direct(guest_w, guest_h);
    if (needed) return wc3_present_target_start(guest_w, guest_h);

    if (wc3_present_target_active() ||
        atomic_load_explicit(&g_direct, memory_order_acquire)) {
        /* The mode is back at the surface extent: the pass would only copy 1:1
         * and the direct window would only be a guest-sized layer under a
         * composition that no longer needs it.  Unpublish now; readers stay
         * parked for reap() because a swap chain may still be in flight. */
        pthread_mutex_lock(&g_lock);
        pt_retire_locked();
        pthread_mutex_unlock(&g_lock);
        PT_LOG("retire for native %ux%u", surface_w, surface_h);
    } else {
        PT_LOG("bypass: guest %ux%u == surface %ux%u", guest_w, guest_h,
               surface_w, surface_h);
    }
    return 0;
}

void wc3_present_target_retire(void)
{
    pthread_mutex_lock(&g_lock);
    pt_retire_locked();
    pthread_mutex_unlock(&g_lock);
    /* No further present will reach the pass, so it can no longer own the
     * half-grid mask (K-7).  The activity's watch puts the layer back. */
    grid_android_note_pass_retired();
    PT_LOG("retired (reader kept for reap)");
}

void wc3_present_target_reap(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < PT_MAX_RETIRED; ++i) {
        if (!g_retired_readers[i]) continue;
        AImageReader *reader = g_retired_readers[i];
        ANativeWindow *window = g_retired_windows[i];
        g_retired_readers[i] = NULL;
        g_retired_windows[i] = NULL;
        pt_destroy_reader(reader, window);
        PT_LOG("reaped retired reader %p", (void *)reader);
    }
    pthread_mutex_unlock(&g_lock);
}

void wc3_present_target_stop(void)
{
    pthread_mutex_lock(&g_lock);
    AImageReader *reader = g_reader;
    ANativeWindow *window = g_window;
    g_reader = NULL;
    g_window = NULL;
    atomic_store_explicit(&g_active, 0, memory_order_release);
    atomic_store_explicit(&g_direct, 0, memory_order_release);
    atomic_store_explicit(&g_direct_width, 0, memory_order_relaxed);
    atomic_store_explicit(&g_direct_height, 0, memory_order_relaxed);
    wc3_android_set_present_target(NULL, 0, 0);
    atomic_store_explicit(&g_width, 0, memory_order_relaxed);
    atomic_store_explicit(&g_height, 0, memory_order_relaxed);
    /* Shutdown: nobody may read a plan after this point. */
    memset(&g_plan, 0, sizeof g_plan);
    g_plan_generation = 0;
    if (reader) pt_destroy_reader(reader, window);

    /* Shutdown/fail-safe: DXVK is idle or gone, so retired readers are safe to
     * free here as well. */
    for (int i = 0; i < PT_MAX_RETIRED; ++i) {
        if (!g_retired_readers[i]) continue;
        AImageReader *retired = g_retired_readers[i];
        ANativeWindow *retired_window = g_retired_windows[i];
        g_retired_readers[i] = NULL;
        g_retired_windows[i] = NULL;
        pt_destroy_reader(retired, retired_window);
    }
    pthread_mutex_unlock(&g_lock);

    grid_android_note_pass_retired();
    PT_LOG("stopped");
}

int wc3_present_target_active(void)
{
    return atomic_load_explicit(&g_active, memory_order_acquire) ? 1 : 0;
}

int wc3_present_target_direct(void)
{
    return atomic_load_explicit(&g_direct, memory_order_acquire) ? 1 : 0;
}

int wc3_present_target_extent(uint32_t *width, uint32_t *height)
{
    if (!atomic_load_explicit(&g_active, memory_order_acquire)) return 0;

    uint32_t w = atomic_load_explicit(&g_width, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_height, memory_order_relaxed);
    if (!w || !h) return 0;

    if (width) *width = w;
    if (height) *height = h;
    return 1;
}

int wc3_present_target_mode_extent(uint32_t *width, uint32_t *height)
{
    /* Follow the live shape first: a runtime mode change updates the reader or
     * the direct extent through start()/set_extent(), not ensure().  The mode
     * ensure() latched is the boot value and the native fallback. */
    uint32_t w = 0, h = 0;
    if (atomic_load_explicit(&g_active, memory_order_acquire)) {
        w = atomic_load_explicit(&g_width, memory_order_relaxed);
        h = atomic_load_explicit(&g_height, memory_order_relaxed);
    } else if (atomic_load_explicit(&g_direct, memory_order_acquire)) {
        w = atomic_load_explicit(&g_direct_width, memory_order_relaxed);
        h = atomic_load_explicit(&g_direct_height, memory_order_relaxed);
    }
    if (!w || !h) {
        w = atomic_load_explicit(&g_mode_width, memory_order_relaxed);
        h = atomic_load_explicit(&g_mode_height, memory_order_relaxed);
    }
    if (!w || !h) return 0;

    if (width) *width = w;
    if (height) *height = h;
    return 1;
}

int wc3_present_target_surface_extent(uint32_t *width, uint32_t *height)
{
    uint32_t w = atomic_load_explicit(&g_surface_width, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&g_surface_height, memory_order_relaxed);
    if (!w || !h) return 0;

    if (width) *width = w;
    if (height) *height = h;
    return 1;
}

int wc3_present_target_plan(Wc3DisplayPlan *out)
{
    if (!out) return 0;

    pthread_mutex_lock(&g_lock);
    const int have = g_plan_generation != 0;
    if (have) *out = g_plan;
    pthread_mutex_unlock(&g_lock);
    return have;
}

int wc3_present_target_resize_reader(uint32_t images)
{
    if (images < 3u || images > (uint32_t)PT_MAX_IMAGES) return -EINVAL;

    pthread_mutex_lock(&g_lock);
    const int live = atomic_load_explicit(&g_guest_swapchain_live,
                                          memory_order_acquire);
    if (!g_reader || live || g_reader_images == images) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    const uint32_t width = atomic_load_explicit(&g_width, memory_order_relaxed);
    const uint32_t height =
        atomic_load_explicit(&g_height, memory_order_relaxed);
    AImageReader *old = g_reader;
    ANativeWindow *oldWindow = g_window;
    g_reader = NULL;
    g_window = NULL;
    atomic_store_explicit(&g_active, 0, memory_order_release);
    wc3_android_set_present_target(NULL, 0, 0);
    atomic_store_explicit(&g_width, 0, memory_order_relaxed);
    atomic_store_explicit(&g_height, 0, memory_order_relaxed);
    g_reader_images = images;
    pthread_mutex_unlock(&g_lock);

    /* No swap chain exists yet (the flag was checked above), so the old reader
     * can be destroyed immediately instead of being parked. */
    pt_destroy_reader(old, oldWindow);
    PT_LOG("reader resized to %u images", images);

    if (!width || !height) return -EINVAL;
    return wc3_present_target_start(width, height);
}

void wc3_present_target_note_guest_swapchain(int live)
{
    atomic_store_explicit(&g_guest_swapchain_live, live ? 1 : 0,
                          memory_order_release);
}

ANativeWindow *wc3_present_target_window(void)
{
    pthread_mutex_lock(&g_lock);
    ANativeWindow *window = g_window;
    pthread_mutex_unlock(&g_lock);
    return window;
}

void wc3_present_target_set_half_grid(int enabled)
{
    atomic_store_explicit(&g_half_grid, enabled ? 1 : 0, memory_order_release);
}

int wc3_present_target_half_grid(void)
{
    return atomic_load_explicit(&g_half_grid, memory_order_acquire) ? 1 : 0;
}

#ifndef WC3_GRID_ANDROID_H
#define WC3_GRID_ANDROID_H

#include <android/native_window.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Native presenter for the half-resolution grid display mode.
 *
 * This is a static presentation layer: the pattern is rasterised once into the
 * grid SurfaceView buffer and re-posted only when the OLED cycle advances the
 * phase.  SurfaceFlinger composites the layer; there is no per-frame Java,
 * JNI or CPU work.
 *
 * Threading: configure/set_active/set_surface/clear_surface are UI-thread
 * functions.  The only other thread is the private cycle worker, which never
 * calls back into this API.  The worker is always joined before its state is
 * replaced, so a surface, visibility or settings change cannot race an
 * in-flight post.
 */

/*
 * Latched launch settings.  Called from nativeApplyLaunchSettings before the
 * grid surface exists, so the first posted buffer already carries the final
 * darken value.  `darken_percent` is clamped to 0..100 and `cycle_seconds` to
 * 0..3600; a non-positive cycle keeps one static phase.
 */
void grid_android_configure(int enabled, int darken_percent, int cycle_seconds);

/*
 * Attach the grid SurfaceView buffer.  Takes ownership of `window` on success
 * and on failure (matching overlay_start), so the JNI wrapper must not release
 * it separately.  The first frame is posted synchronously; a cycle worker is
 * started only when the effect is enabled and the interval is positive.
 * Returns 0 on success, -1 on invalid arguments.
 */
int grid_android_set_surface(ANativeWindow *window, int width, int height);

/*
 * Start/stop presentation for the activity's visible lifetime.  Inactive stops
 * the cycle worker and suppresses posting: a background window can stop
 * consuming its BufferQueue, and a producer that keeps locking it would block
 * the UI thread in the join.  Active reposts the current phase once and
 * restarts the interval.  The default after configure is active.
 */
void grid_android_set_active(int active);

/*
 * Detach the current surface and stop the cycle worker.  Called from the
 * matching surfaceDestroyed callback and again from onDestroy; idempotent.
 */
void grid_android_clear_surface(void);

/*
 * Present-path state (K-7).  The mask can be drawn by the present pass instead
 * of a SurfaceView layer, but only while no layer exists: whoever is attached
 * first owns the mask, so it is never applied twice.  These read atomics that
 * the launch-settings and surface calls publish; they are safe from any
 * thread, including the render thread, and never take the module lock.
 */

/* 1 when the mask is configured (enabled and a positive darken).  `alpha`, when
 * non-null, receives the premultiplied black alpha 0..255. */
int grid_android_mask_configured(int *alpha);

/* Phase 0..3 for the mask.  Derived from the monotonic clock anchored at the
 * last configure, so it keeps cycling while the layer does not exist and the
 * cycle worker is stopped.  Returns 0 with a non-positive cycle. */
int grid_android_present_phase(void);

/* 1 while a grid SurfaceView buffer is attached.  The present pass must not
 * draw the mask in that case: the layer already applies it. */
int grid_android_layer_installed(void);

/* Called once per frame presented by the pass.  `grid_drawn` is 1 when that
 * frame carried the mask in the pass.  The activity reads the two values below
 * to decide whether it needs a layer at all. */
void grid_android_note_present(int grid_drawn);
unsigned grid_android_present_frames(void);
int grid_android_present_grid_active(void);

/* The present target was retired or stopped: no further frame will carry the
 * mask, so clear the "drawn" flag without inventing a frame.  The activity's
 * watch then restores the layer. */
void grid_android_note_pass_retired(void);

#ifdef __cplusplus
}
#endif

#endif /* WC3_GRID_ANDROID_H */

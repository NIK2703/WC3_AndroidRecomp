/*
 * hle_direct_touch_camera_scroll.c - two-finger camera scroll executor.
 *
 * The recognizer publishes the pair centroid as FIELD_CAMERA BEGIN/MOVE/END.
 * This unit coalesces moves per pump and applies the net centroid travel
 * directly to the camera's angle-of-attack and rotation fields.  It owns its
 * gesture and release-glide state; the routing core only calls the public
 * entry points declared in hle_direct_touch_internal.h.  Main guest thread
 * only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_camera_math.h"

#include <math.h>
#include <string.h>

/* Camera angle fields.  The direct gesture writes the raw field values so it
 * can use absolute targets from the baseline; the native field-adjust entry
 * point 0x6F35E710 was only needed for incremental deltas.  Field 2 is angle
 * of attack, field 5 is rotation.  Both accessors take a pointer to the value,
 * and the raw angles are radians. */
#define DT_FN_CAMERA_FIELD_GET 0x6F062910u
#define DT_FN_CAMERA_FIELD_SET 0x6F0628F0u
/* 0x6F362ED0 is the native SetCameraField(field, value, duration, degrees)
 * entry point.  With a non-zero duration it cancels the previous transition
 * and drives the field through 0x6F35ED30, the same interpolator the game's
 * own camera transitions use.  Field 5 is rotation.  0x6F364250 cancels a
 * field transition without changing its current value. */
#define DT_FN_CAMERA_FIELD_SET_DURATION 0x6F362ED0u
#define DT_FN_CAMERA_FIELD_CANCEL       0x6F364250u
#define DT_CAMERA_AOA_FIELD_ID     2u
#define DT_CAMERA_ROTATE_FIELD_ID  5u
/* The field accessors take a pointer to the value.  The raw angle fields are
 * radians; the adjuster converts a degree delta when its flag is 1. */
#define DT_CAMERA_AOA_OFFSET    0x00000174u
#define DT_CAMERA_ROTATE_OFFSET 0x0000015Cu
#define DT_CAMERA_FIELD_READ_SIZE 0x18u
/* A lost FIELD_CAMERA_END leaves the pair state active with no further
 * writes.  The backstop is deliberately much longer than a normal hold so a
 * stationary two-finger gesture is not mistaken for a dropped release. */
#define DT_CAMERA_SCROLL_EVENT_TIMEOUT_MS 2000u

typedef struct {
    uint8_t  active;
    uint8_t  pending;
    uint8_t  closing;
    uint8_t  baseline_valid;
    uint8_t  aoa_applied;
    uint8_t  rotate_applied;
    uint32_t gesture_id;
    uint32_t ui;
    uint32_t camera;
    uint32_t width;            /* surface size captured at BEGIN */
    uint32_t height;
    uint64_t last_event_ms;    /* last BEGIN/MOVE/END, lost-END backstop */
    float    last_x;           /* surface-normalised last applied centroid */
    float    last_y;
    float    pending_x;        /* surface-normalised latest MOVE */
    float    pending_y;
    float    total_dx_px;      /* centroid travel since BEGIN */
    float    total_dy_px;
    float    baseline_aoa;     /* raw field units captured at BEGIN */
    float    baseline_rotate;  /* raw field units captured at BEGIN */
    float    deg_per_raw;      /* calibration from the baseline AoA */
    float    applied_aoa_raw;  /* last absolute value written */
    float    applied_rotate_raw;
} Wc3CameraScroll;

static Wc3CameraScroll g_camera_scroll;

/* A release glide outlives the gesture state: dt_camera_scroll_reset() clears
 * the fingers, but the native rotation transition keeps running.  Keep its
 * owner here so pause, map change, a dropped END or a new BEGIN can cancel or
 * finish it explicitly.  Reset must not memset this structure. */
typedef struct {
    uint8_t  active;
    uint32_t camera;
    uint32_t ui;
    float    target_rotate;
    float    deg_per_raw;
} Wc3CameraScrollGlide;

static Wc3CameraScrollGlide g_camera_scroll_glide;

static int dt_camera_scroll_camera_live(CPU *c, uint32_t camera, uint32_t ui);

void dt_camera_scroll_reset(void)
{
    /* The release glide is deliberately outside this structure.  A normal
     * END resets the finger state while the native rotation transition is
     * still running; dt_camera_scroll_cancel_glide() owns that lifetime. */
    memset(&g_camera_scroll, 0, sizeof g_camera_scroll);
}

static uint32_t dt_camera_scroll_field_offset(uint32_t field_id)
{
    if (field_id == DT_CAMERA_ROTATE_FIELD_ID) return DT_CAMERA_ROTATE_OFFSET;
    if (field_id == DT_CAMERA_AOA_FIELD_ID) return DT_CAMERA_AOA_OFFSET;
    return 0u;
}

static int dt_camera_scroll_field_ready(uint32_t field)
{
    if (!dt_guest_readable(field, DT_CAMERA_FIELD_READ_SIZE)) return 0;
    /* The field object stores its two property-manager ids at +8/+0xC.  Both
     * start at -1 and are bound when the camera is initialised.  The native
     * getter dereferences the lookup result without a null check, so do not
     * call it while the ids are still unbound. */
    return wc3_rd32g(field + 8u) != 0xFFFFFFFFu &&
           wc3_rd32g(field + 0x0Cu) != 0xFFFFFFFFu;
}

static int dt_camera_scroll_field_get(CPU *c, uint32_t field, float *out)
{
    if (!c || !out || !dt_camera_scroll_field_ready(field)) return 0;
    const uint32_t arg = dt_scratch_alloc();
    if (!arg) return 0;
    const uint32_t args[1] = { arg };
    (void)dt_call_thiscall(c, field, DT_FN_CAMERA_FIELD_GET, 1, args);
    *out = dt_float(wc3_rd32g(arg));
    dt_scratch_free(arg);
    return isfinite(*out);
}

static int dt_camera_scroll_field_set(CPU *c, uint32_t field, float value)
{
    if (!c || !dt_camera_scroll_field_ready(field) || !isfinite(value))
        return 0;
    const uint32_t arg = dt_scratch_alloc();
    if (!arg) return 0;
    wc3_wr32g(arg, dt_bits(value));
    const uint32_t args[1] = { arg };
    (void)dt_call_thiscall(c, field, DT_FN_CAMERA_FIELD_SET, 1, args);
    dt_scratch_free(arg);
    return 1;
}

/* Stop a native transition on one camera field. */
static void dt_camera_scroll_cancel_field(CPU *c, uint32_t camera,
                                          uint32_t field_id)
{
    const uint32_t offset = dt_camera_scroll_field_offset(field_id);
    if (!c || !camera || !offset) return;
    if (!dt_camera_scroll_field_ready(camera + offset)) return;
    const uint32_t args[1] = { field_id };
    (void)dt_call_thiscall(c, camera, DT_FN_CAMERA_FIELD_CANCEL, 1, args);
}

/* Stop the release glide recorded by dt_camera_scroll_restore_rotation().
 * `snap` writes the stock heading immediately; pause/stale paths use it when
 * the camera is still live but the animation must not continue under a menu.
 * A new gesture and a map teardown cancel without snapping so the next
 * baseline is the heading the player actually sees. */
void dt_camera_scroll_cancel_glide(CPU *c, int snap)
{
    if (!g_camera_scroll_glide.active) return;
    const uint32_t camera = g_camera_scroll_glide.camera;
    const uint32_t ui = g_camera_scroll_glide.ui;
    const float target = g_camera_scroll_glide.target_rotate;
    if (dt_camera_scroll_camera_live(c, camera, ui)) {
        dt_camera_scroll_cancel_field(c, camera, DT_CAMERA_ROTATE_FIELD_ID);
        if (snap && isfinite(target) &&
            dt_camera_scroll_field_set(
                c, camera + DT_CAMERA_ROTATE_OFFSET, target)) {
            dt_trace("camera-scroll-glide-snap", dt_bits(target), camera);
        }
    }
    dt_trace("camera-scroll-glide-cancel", camera, (uint32_t)(snap != 0));
    memset(&g_camera_scroll_glide, 0, sizeof g_camera_scroll_glide);
}

/* Absolute field write with a native transition duration.  This is the same
 * entry point the game uses for SetCameraField; the value is a raw field
 * value and the degree flag stays zero. */
static int dt_camera_scroll_field_set_duration(CPU *c, uint32_t camera,
                                               uint32_t field_id, float value,
                                               float duration)
{
    if (!c || !camera || !isfinite(value) || !isfinite(duration) ||
        duration <= 0.0f) {
        return 0;
    }
    const uint32_t offset = dt_camera_scroll_field_offset(field_id);
    if (!offset) return 0;
    if (!dt_camera_scroll_field_ready(camera + offset)) return 0;
    const uint32_t args[4] = {
        field_id, dt_bits(value), dt_bits(duration), 0u
    };
    (void)dt_call_thiscall(c, camera, DT_FN_CAMERA_FIELD_SET_DURATION, 4,
                           args);
    return 1;
}

/* Capture the two angle fields before the first centroid travel is applied.
 * The field getter reports the raw radians stored by the native camera, which
 * is also what the field setter consumes. */
static int dt_camera_scroll_capture(CPU *c, uint32_t camera, uint32_t ui)
{
    g_camera_scroll.baseline_valid = 0;
    g_camera_scroll.aoa_applied = 0;
    g_camera_scroll.rotate_applied = 0;
    g_camera_scroll.camera = camera;
    g_camera_scroll.ui = ui;
    if (!camera) return 0;

    /* A release glide from the previous gesture may still be running.  Stop
     * it before sampling the live heading so the new gesture starts from the
     * value the player actually sees.  Also cancel both fields explicitly:
     * a native transition can exist without a glide record (for example a
     * camera preset), and the absolute targets below must not race it. */
    dt_camera_scroll_cancel_glide(c, 0);
    dt_camera_scroll_cancel_field(c, camera, DT_CAMERA_AOA_FIELD_ID);
    dt_camera_scroll_cancel_field(c, camera, DT_CAMERA_ROTATE_FIELD_ID);

    float aoa = 0.0f;
    float rotate = 0.0f;
    if (!dt_camera_scroll_field_get(
            c, camera + DT_CAMERA_AOA_OFFSET, &aoa) ||
        !dt_camera_scroll_field_get(
            c, camera + DT_CAMERA_ROTATE_OFFSET, &rotate)) {
        dt_trace("camera-scroll-no-baseline", camera, ui);
        return 0;
    }
    g_camera_scroll.baseline_aoa = aoa;
    g_camera_scroll.baseline_rotate = rotate;
    /* Either angle can reveal a degree-valued custom camera.  Stock rotation
     * is 90 degrees (1.57 rad), so this also covers a degree camera whose AoA
     * happens to sit below the ten-degree heuristic. */
    const int degree_field =
        fabsf(aoa) > WC3_DT_CAMERA_SCROLL_DEG_FIELD_THRESHOLD ||
        fabsf(rotate) > WC3_DT_CAMERA_SCROLL_DEG_FIELD_THRESHOLD;
    g_camera_scroll.deg_per_raw =
        degree_field ? 1.0f : WC3_DT_CAMERA_SCROLL_DEG_PER_RAD;
    g_camera_scroll.baseline_valid = 1;
    dt_trace("camera-scroll-baseline", dt_bits(aoa), dt_bits(rotate));
    dt_trace("camera-scroll-units", dt_bits(g_camera_scroll.deg_per_raw), 0u);
    return 1;
}

/* One liveness rule for apply and restore.  The captured camera must be
 * readable; when its UI owner is still readable and still points at a camera,
 * that camera must be the captured one.  A dead/recreated UI must not turn a
 * live captured camera into a false conflict during the release path. */
static int dt_camera_scroll_camera_live(CPU *c, uint32_t camera, uint32_t ui)
{
    if (!c || !camera) return 0;
    if (!dt_guest_readable(camera, DT_CAMERA_READ_SIZE)) return 0;
    if (ui && dt_guest_readable(ui, 4u)) {
        const uint32_t live = dt_camera(ui);
        if (live && live != camera) return 0;
    }
    return 1;
}

/* On release the camera rotation springs back to the stock heading, not to
 * whatever heading happened to be active before the gesture.  Validate both
 * the camera object and its UI owner so a map transition cannot make a
 * recycled pointer receive the old value.  A normal release uses the native
 * transition entry point so the heading glides home; pause and stale-event
 * paths snap immediately because the camera or map may be going away. */
void dt_camera_scroll_restore_rotation(CPU *c, int smooth)
{
    /* A glide from a previous release is never allowed to race this write.
     * Smooth restore replaces it from the current visible heading; immediate
     * restore first snaps the old target so a paused menu cannot keep moving
     * the camera. */
    dt_camera_scroll_cancel_glide(c, smooth ? 0 : 1);
    if (!g_camera_scroll.baseline_valid || !g_camera_scroll.camera) return;
    if (!dt_camera_scroll_camera_live(c, g_camera_scroll.camera,
                                      g_camera_scroll.ui)) {
        return;
    }
    const float deg_per_raw = g_camera_scroll.deg_per_raw > 0.0f
        ? g_camera_scroll.deg_per_raw : WC3_DT_CAMERA_SCROLL_DEG_PER_RAD;
    const float default_rotate =
        WC3_DT_CAMERA_SCROLL_DEFAULT_ROTATE_DEG / deg_per_raw;
    /* The native angle interpolator works in radians.  A custom camera whose
     * field is degree-valued keeps the immediate snap instead of letting the
     * interpolator wrap the heading through a full turn. */
    if (smooth && deg_per_raw > WC3_DT_CAMERA_SCROLL_DEG_FIELD_THRESHOLD) {
        float current = 0.0f;
        if (dt_camera_scroll_field_get(
                c, g_camera_scroll.camera + DT_CAMERA_ROTATE_OFFSET,
                &current)) {
            /* Releasing without horizontal travel must not start a no-op
             * native transition; just leave the stock heading in place. */
            if (fabsf(current - default_rotate) * deg_per_raw < 0.01f) {
                dt_trace("camera-scroll-rotate-already", dt_bits(current), 0u);
                return;
            }
            const float duration = wc3_dt_camera_scroll_return_duration(
                current, default_rotate, deg_per_raw);
            if (dt_camera_scroll_field_set_duration(
                    c, g_camera_scroll.camera, DT_CAMERA_ROTATE_FIELD_ID,
                    default_rotate, duration)) {
                g_camera_scroll_glide.active = 1;
                g_camera_scroll_glide.camera = g_camera_scroll.camera;
                g_camera_scroll_glide.ui = g_camera_scroll.ui;
                g_camera_scroll_glide.target_rotate = default_rotate;
                g_camera_scroll_glide.deg_per_raw = deg_per_raw;
                dt_trace("camera-scroll-rotate-glide",
                         dt_bits(default_rotate), dt_bits(duration));
                return;
            }
        }
    }
    /* Immediate fallback, and the pause/stale path. */
    dt_camera_scroll_cancel_field(c, g_camera_scroll.camera,
                                  DT_CAMERA_ROTATE_FIELD_ID);
    if (dt_camera_scroll_field_set(
            c, g_camera_scroll.camera + DT_CAMERA_ROTATE_OFFSET,
            default_rotate)) {
        dt_trace("camera-scroll-rotate-restore",
                 dt_bits(default_rotate), 0u);
    }
}

void dt_camera_scroll_finish(CPU *c, int smooth)
{
    dt_camera_scroll_restore_rotation(c, smooth);
    dt_camera_scroll_reset();
}

int dt_camera_scroll_begin(CPU *c, const DtContext *ctx,
                           const Wc3DirectTouchEvent *ev,
                           uint32_t width, uint32_t height)
{
    /* A new pair can arrive while a native click still owns the mouse queue.
     * Do not flush or capture through the barrier; the next MOVE retries this
     * begin with the latest centroid.  The old gesture's END stays pending
     * and its own apply pass will finish it once the barrier clears. */
    if (hle_android_native_button_pending()) {
        dt_trace("camera-scroll-begin-barrier", ev->gesture_id, 0u);
        return 0;
    }

    /* A second BEGIN can arrive in the same pump, before the previous END's
     * pending travel was applied.  Finish the old gesture first instead of
     * discarding its last centroid and rotation restore. */
    if (g_camera_scroll.active)
        dt_camera_scroll_flush(c, ctx, width, height);

    if (!c || !ctx || !ctx->ui) return 0;
    if (dt_paused(c)) {
        dt_trace("camera-scroll-begin-paused", ev->gesture_id, 0u);
        return 0;
    }
    if (!dt_call_ui_bool(c, ctx->ui, DT_FN_IN_GAME)) {
        dt_trace("camera-scroll-begin-not-ingame", ctx->ui, 0u);
        return 0;
    }
    const uint32_t camera = dt_camera(ctx->ui);
    if (!camera) {
        dt_trace("camera-scroll-begin-no-camera", ctx->ui, 0u);
        return 0;
    }

    dt_camera_scroll_reset();
    g_camera_scroll.active = 1;
    g_camera_scroll.gesture_id = ev->gesture_id;
    g_camera_scroll.width = width;
    g_camera_scroll.height = height;
    g_camera_scroll.last_x = ev->x;
    g_camera_scroll.last_y = ev->y;
    g_camera_scroll.last_event_ms = ev->time_ms ? ev->time_ms : dt_now_ms();
    (void)dt_camera_scroll_capture(c, camera, ctx->ui);
    return 1;
}

void dt_camera_scroll_move(CPU *c, const DtContext *ctx,
                           const Wc3DirectTouchEvent *ev,
                           uint32_t width, uint32_t height)
{
    if (!g_camera_scroll.active ||
        g_camera_scroll.gesture_id != ev->gesture_id) {
        (void)dt_camera_scroll_begin(c, ctx, ev, width, height);
        return;
    }
    g_camera_scroll.pending = 1;
    g_camera_scroll.pending_x = ev->x;
    g_camera_scroll.pending_y = ev->y;
    g_camera_scroll.last_event_ms = ev->time_ms ? ev->time_ms : dt_now_ms();
}

void dt_camera_scroll_end(const Wc3DirectTouchEvent *ev)
{
    if (!g_camera_scroll.active ||
        g_camera_scroll.gesture_id != ev->gesture_id) {
        return;
    }
    /* Keep the final centroid pending so the last travel is not lost.  The
     * apply pass runs after this batch and then clears the gesture. */
    g_camera_scroll.pending = 1;
    g_camera_scroll.pending_x = ev->x;
    g_camera_scroll.pending_y = ev->y;
    g_camera_scroll.closing = 1;
    g_camera_scroll.last_event_ms = ev->time_ms ? ev->time_ms : dt_now_ms();
}

void dt_camera_scroll_apply(CPU *c, const DtContext *ctx,
                            uint32_t width, uint32_t height)
{
    if (!c || !g_camera_scroll.active) return;

    /* The input barrier owns the guest mouse queue.  Leave the latest centroid
     * pending (and defer timeout/finish writes) for the next service call
     * instead of ordering a camera field write between a native DOWN and its
     * matching UP. */
    if (hle_android_native_button_pending()) return;

    const uint64_t now_ms = dt_now_ms();
    if (!g_camera_scroll.pending) {
        if (g_camera_scroll.closing) {
            dt_camera_scroll_finish(c, 1);
            return;
        }
        /* A dropped FIELD_CAMERA_END must not leave the pair latched for the
         * rest of the match.  The timeout is long enough that a stationary
         * two-finger hold is not mistaken for a lost release. */
        if (g_camera_scroll.last_event_ms && now_ms &&
            now_ms > g_camera_scroll.last_event_ms &&
            now_ms - g_camera_scroll.last_event_ms >
                DT_CAMERA_SCROLL_EVENT_TIMEOUT_MS) {
            dt_trace("camera-scroll-timeout", g_camera_scroll.gesture_id, 0u);
            dt_camera_scroll_finish(c, 0);
        }
        return;
    }

    const float pending_x = g_camera_scroll.pending_x;
    const float pending_y = g_camera_scroll.pending_y;
    const int closing = g_camera_scroll.closing;

    /* Pause and portrait/minimap conflict rebase rather than accumulate.
     * The field targets are absolute from the baseline, so silently adding
     * travel the player could not see would make the first post-conflict
     * move jump.  Update last to the latest centroid and drop the delta. */
    if (dt_paused(c)) {
        g_camera_scroll.pending = 0;
        g_camera_scroll.last_x = pending_x;
        g_camera_scroll.last_y = pending_y;
        if (closing) dt_camera_scroll_finish(c, 0);
        return;
    }
    if (dt_camera_conflict_active()) {
        dt_trace("camera-scroll-conflict", g_camera_scroll.gesture_id, 0u);
        g_camera_scroll.pending = 0;
        g_camera_scroll.last_x = pending_x;
        g_camera_scroll.last_y = pending_y;
        if (closing) dt_camera_scroll_finish(c, 0);
        return;
    }
    if (!ctx) {
        g_camera_scroll.pending = 0;
        if (closing) dt_camera_scroll_finish(c, 0);
        else dt_camera_scroll_reset();
        return;
    }

    /* Scale with the surface size captured at BEGIN.  If the window rotates
     * or resizes mid-gesture, the recognizer ends the pair, but a MOVE already
     * queued from the old surface must still use the old dimensions. */
    const uint32_t apply_width =
        g_camera_scroll.width ? g_camera_scroll.width : width;
    const uint32_t apply_height =
        g_camera_scroll.height ? g_camera_scroll.height : height;
    const float dx =
        (pending_x - g_camera_scroll.last_x) * (float)apply_width;
    const float dy =
        (pending_y - g_camera_scroll.last_y) * (float)apply_height;
    g_camera_scroll.pending = 0;
    g_camera_scroll.last_x = pending_x;
    g_camera_scroll.last_y = pending_y;
    if (fabsf(dx) < 0.001f && fabsf(dy) < 0.001f && !closing) return;
    g_camera_scroll.total_dx_px += dx;
    g_camera_scroll.total_dy_px += dy;

    const uint32_t camera = dt_camera(ctx->ui);
    if (!camera || camera != g_camera_scroll.camera) {
        dt_trace("camera-scroll-no-camera", camera, g_camera_scroll.camera);
        if (closing) dt_camera_scroll_finish(c, 0);
        else dt_camera_scroll_reset();
        return;
    }
    if (!g_camera_scroll.baseline_valid) {
        if (!dt_camera_scroll_capture(c, camera, ctx->ui)) {
            if (closing) dt_camera_scroll_finish(c, 0);
            return;
        }
        /* No field has been changed yet; this move starts the new baseline. */
        g_camera_scroll.total_dx_px = 0.0f;
        g_camera_scroll.total_dy_px = 0.0f;
    }

    const float deg_per_raw = g_camera_scroll.deg_per_raw > 0.0f
        ? g_camera_scroll.deg_per_raw : WC3_DT_CAMERA_SCROLL_DEG_PER_RAD;
    const Wc3CameraScrollTarget target = wc3_dt_camera_scroll_targets(
        g_camera_scroll.baseline_aoa, g_camera_scroll.baseline_rotate,
        deg_per_raw, g_camera_scroll.total_dx_px,
        g_camera_scroll.total_dy_px);
    if (!g_camera_scroll.aoa_applied ||
        fabsf(target.aoa_raw - g_camera_scroll.applied_aoa_raw) > 1e-5f) {
        if (dt_camera_scroll_field_set(
                c, camera + DT_CAMERA_AOA_OFFSET, target.aoa_raw)) {
            g_camera_scroll.aoa_applied = 1;
            g_camera_scroll.applied_aoa_raw = target.aoa_raw;
            dt_trace(target.aoa_clamped ?
                         "camera-scroll-tilt-stop" : "camera-scroll-tilt",
                     dt_bits(g_camera_scroll.total_dy_px),
                     dt_bits(target.aoa_raw));
        }
    }
    if (!g_camera_scroll.rotate_applied ||
        fabsf(target.rotate_raw - g_camera_scroll.applied_rotate_raw) > 1e-5f) {
        if (dt_camera_scroll_field_set(
                c, camera + DT_CAMERA_ROTATE_OFFSET, target.rotate_raw)) {
            g_camera_scroll.rotate_applied = 1;
            g_camera_scroll.applied_rotate_raw = target.rotate_raw;
            dt_trace("camera-scroll-rotate",
                     dt_bits(g_camera_scroll.total_dx_px),
                     dt_bits(target.rotate_raw));
        }
    }

    if (closing) {
        /* Rotation is a spring: apply the final horizontal travel first, then
         * release the gesture back to the stock heading. */
        dt_camera_scroll_finish(c, 1);
    }
}

/* Finish a gesture that is still active when the next BEGIN arrives.  The
 * recognizer can queue END+BEGIN for two pairs in one pump; the old END's
 * pending centroid and rotation restore must run before the new baseline is
 * captured. */
void dt_camera_scroll_flush(CPU *c, const DtContext *ctx,
                            uint32_t width, uint32_t height)
{
    if (!g_camera_scroll.active) return;
    if (!g_camera_scroll.pending) {
        g_camera_scroll.pending = 1;
        g_camera_scroll.pending_x = g_camera_scroll.last_x;
        g_camera_scroll.pending_y = g_camera_scroll.last_y;
    }
    g_camera_scroll.closing = 1;
    dt_camera_scroll_apply(c, ctx, width, height);
    if (g_camera_scroll.active) dt_camera_scroll_finish(c, 1);
}


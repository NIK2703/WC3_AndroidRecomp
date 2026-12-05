/*
 * hle_direct_touch_portrait.c - portrait tap/follow gesture and release request.
 *
 * The portrait is a sticky-finger camera control: a DOWN starts native camera
 * follow immediately, the follow stays live until that finger is released, and
 * a queued HOLD_RELEASE is serviced on the main guest thread.  The unit owns
 * the follow flag and the cross-thread release request.  The core keeps the
 * shared portrait lookup/CUnit resolution because the command-card and beacon
 * paths also read the portrait unit.  Main guest thread except for the release
 * request, which wc3_hle_direct_touch_reset() may set from any thread.
 */
#include "hle_direct_touch_internal.h"

/* Native camera entry points. */
#define DT_FN_CAMERA_PAN       0x6F361B90u
#define DT_FN_CAMERA_FOLLOW    0x6F3635E0u

/* Set by wc3_hle_direct_touch_reset() (any thread) when the game leaves the
 * in-game UI.  The service, on the main guest thread, clears the camera
 * follow before it drops the queue. */
static int g_portrait_release_pending;
/* True while the native camera follow started by a portrait finger is live.
 * A direct camera pan yields to it; otherwise both controllers fight over the
 * same camera target.  Main guest thread only. */
static int g_portrait_follow_active;

void dt_portrait_clear_release_request(void)
{
    __atomic_store_n(&g_portrait_release_pending, 0, __ATOMIC_RELEASE);
}

void dt_portrait_request_release(void)
{
    __atomic_store_n(&g_portrait_release_pending, 1, __ATOMIC_RELEASE);
}

void dt_portrait_request_release_if_active(void)
{
    if (__atomic_load_n(&g_portrait_follow_active, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_portrait_release_pending, 1, __ATOMIC_RELEASE);
    }
}

void dt_portrait_follow_forget(void)
{
    g_portrait_follow_active = 0;
}

int dt_portrait_follow_active(void)
{
    return __atomic_load_n(&g_portrait_follow_active, __ATOMIC_RELAXED);
}

void dt_portrait_service_release(CPU *c)
{
    if (__atomic_exchange_n(&g_portrait_release_pending, 0,
                            __ATOMIC_ACQ_REL)) {
        dt_portrait_release(c);
    }
}

/* Compatibility: a TAP queued by an older build.  The current recognizer
 * starts the follow on DOWN and emits no portrait tap.  The native
 * PanCameraTo path clears an active follow first. */
void dt_portrait_tap(CPU *c, const DtContext *ctx)
{
    if (dt_paused(c)) {
        dt_trace("portrait-tap-paused", 0, 0);
        return;
    }
    const uint32_t camera = dt_camera(ctx->ui);
    if (!camera) {
        dt_trace("portrait-no-camera", 0, 0);
        return;
    }
    const uint32_t unit = dt_portrait_unit(c, ctx);
    if (!unit) {
        dt_trace("portrait-no-unit", 0, 0);
        return;
    }
    float x = 0.0f;
    float y = 0.0f;
    if (!dt_unit_position(c, unit, &x, &y)) {
        dt_trace("portrait-no-position", unit, 0);
        return;
    }
    const uint32_t args[4] = { dt_bits(x), dt_bits(y), 0u, 0u };
    (void)dt_call_thiscall(c, camera, DT_FN_CAMERA_PAN, 4, args);
    dt_trace("portrait-pan", unit, 0);
}

/* Follow: native camera follow with a zero offset; it takes its own unit ref.
 * Started immediately on portrait DOWN and held until the owning finger is
 * released, not by a long-press deadline. */
void dt_portrait_follow_start(CPU *c, const DtContext *ctx)
{
    if (dt_paused(c)) {
        dt_trace("portrait-follow-paused", 0, 0);
        return;
    }
    const uint32_t camera = dt_camera(ctx->ui);
    if (!camera) {
        dt_trace("portrait-follow-no-camera", 0, 0);
        return;
    }
    uint32_t holder = 0;
    uint32_t unit = 0;
    const int portrait_state = dt_portrait_lookup(c, ctx, &holder, &unit);
    if (portrait_state == DT_PORTRAIT_BLOCKED) {
        dt_trace("portrait-follow-blocked", unit, 0);
        return;
    }
    if (portrait_state != DT_PORTRAIT_READY) {
        unit = dt_portrait_unit(c, ctx);
        if (!unit) {
            dt_trace("portrait-follow-no-unit", 0, 0);
            return;
        }
        /* 0x6F3635E0 follows a holder.  The portrait normally supplies the
         * exact holder; only the selection fallback has to derive one. */
        holder = dt_unit_holder(c, unit);
        if (!holder) {
            dt_trace("portrait-follow-no-holder", unit, 0);
            return;
        }
    }
    const uint32_t args[5] = { holder, 0u, 0u, 0u, 0u };
    (void)dt_call_thiscall(c, camera, DT_FN_CAMERA_FOLLOW, 5, args);
    g_portrait_follow_active = 1;
    dt_trace("portrait-follow", holder, unit);
}

/* Release: a null unit makes the native follow path drop its reference. */
void dt_portrait_release(CPU *c)
{
    g_portrait_follow_active = 0;
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    const uint32_t camera = dt_camera(ui);
    if (!camera) return;
    const uint32_t args[5] = { 0u, 0u, 0u, 0u, 0u };
    (void)dt_call_thiscall(c, camera, DT_FN_CAMERA_FOLLOW, 5, args);
    g_portrait_follow_active = 0;
    dt_trace("portrait-release", 0, 0);
}


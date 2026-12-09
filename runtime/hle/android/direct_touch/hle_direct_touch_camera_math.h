/*
 * hle_direct_touch_camera_math.h - pure camera math.
 *
 * The two-finger executor captures the raw AoA/rotation fields and the
 * centroid travel; this header turns that snapshot into absolute targets and a
 * release-glide duration.  It also holds the one-finger pan step and the
 * zoom-ladder interpolation.  No guest addresses, no platform calls and no
 * state, so the host production test can check it directly.
 */
#ifndef WC3_HLE_DIRECT_TOUCH_CAMERA_MATH_H
#define WC3_HLE_DIRECT_TOUCH_CAMERA_MATH_H

#include <math.h>
#include <stdint.h>

/* Original camera zoom presets run from AoA 304 (default/farthest) to 335
 * (closest).  The two-finger tilt uses that same angular span. */
#define WC3_DT_CAMERA_SCROLL_AOA_MIN_DEG 304.0f
#define WC3_DT_CAMERA_SCROLL_AOA_MAX_DEG 335.0f
/* Every stock camera setup sets field 5 (rotation) to 90 degrees.  Releasing
 * the rotation keys returns the camera to that standard heading rather than
 * leaving it at the heading it had before the gesture. */
#define WC3_DT_CAMERA_SCROLL_DEFAULT_ROTATE_DEG 90.0f
/* The release glide follows the camera's short way back to the stock heading
 * at a constant angular speed, so a small correction returns quickly and a
 * long drag does not snap.  Clamp the duration so the motion is always
 * visible and never drags.  Only used for radian-valued fields; a degree-
 * valued custom field falls back to the immediate setter because the native
 * angle interpolator normalises in radians. */
#define WC3_DT_CAMERA_SCROLL_RETURN_DEG_PER_SEC 180.0f
#define WC3_DT_CAMERA_SCROLL_RETURN_MIN_SEC 0.12f
#define WC3_DT_CAMERA_SCROLL_RETURN_MAX_SEC 0.60f
/* The raw angle fields are normally radians, but calibrate from the captured
 * AoA so a degree-valued field (baseline near 304 rather than 5.3) keeps the
 * same degree-based limits and sensitivity. */
#define WC3_DT_CAMERA_SCROLL_DEG_PER_RAD 57.29577951308232f
#define WC3_DT_CAMERA_SCROLL_DEG_FIELD_THRESHOLD 10.0f
/* Centroid travel to degrees, per whole dp.  Both axes use the same integer
 * ratio (2/5 = 0.4 deg/dp), so a diagonal drag changes tilt and heading by the
 * same angular amount and the physical distance does not depend on density.
 * At the authored 2.625x reference density this is 0.152 deg/px, matching the
 * old 0.15 deg/px tuning. */
#define WC3_DT_CAMERA_SCROLL_DEG_PER_DP_NUM 2
#define WC3_DT_CAMERA_SCROLL_DEG_PER_DP_DEN 5

/* Absolute targets from the captured baseline, expressed in degrees so the
 * native preset span is the reference.  The original camera's zoom presets
 * only span AoA 304..335, so the tilt stops at the same two ends and stays
 * there when the fingers lift.  A custom camera whose baseline is outside
 * that span keeps its own position as an extra endpoint instead of jumping on
 * the first move. */
typedef struct {
    float aoa_raw;
    float rotate_raw;
    uint8_t aoa_clamped;
} Wc3CameraScrollTarget;

/* The stock camera keeps six zoom presets.  Each preset applies the distance
 * field (SetCameraField id 0) and the angle-of-attack field (id 2) together,
 * so every wheel step lowers or raises the eye instead of only pivoting it.
 * The executor reads that (AoA, distance) curve from the guest image and the
 * tilt gesture walks it continuously, which is the continuous form of the
 * wheel.
 *
 * The curve is used shifted by a constant captured at BEGIN: the offset
 * between the live distance and the curve at the live AoA.  For a stock
 * camera the offset is zero and the gesture reproduces the wheel exactly; for
 * a map camera that set AoA and distance independently the whole curve slides
 * with it, so the distance still moves continuously with the tilt instead of
 * snapping to the nearest stock value on the first pixel. */
#define WC3_DT_CAMERA_SCROLL_LADDER_MAX 8

typedef struct {
    float aoa_deg;
    float distance;
} Wc3CameraScrollLadderPoint;

typedef struct {
    int count;
    Wc3CameraScrollLadderPoint point[WC3_DT_CAMERA_SCROLL_LADDER_MAX];
} Wc3CameraScrollLadder;

static inline int wc3_dt_camera_scroll_ladder_valid(
    const Wc3CameraScrollLadder *ladder)
{
    if (!ladder || ladder->count < 2 ||
        ladder->count > WC3_DT_CAMERA_SCROLL_LADDER_MAX)
        return 0;
    for (int i = 0; i < ladder->count; i++) {
        if (!isfinite(ladder->point[i].aoa_deg) ||
            !isfinite(ladder->point[i].distance) ||
            !(ladder->point[i].distance > 0.0f))
            return 0;
        if (i && !(ladder->point[i].aoa_deg > ladder->point[i - 1].aoa_deg))
            return 0;
    }
    return 1;
}

/* Distance that pairs with the given AoA on the stock zoom curve.  Outside
 * the curve the nearest endpoint is used; an unusable ladder returns 0 so
 * the caller leaves the distance field untouched. */
static inline float wc3_dt_camera_scroll_distance_for_aoa(
    const Wc3CameraScrollLadder *ladder, float aoa_deg)
{
    if (!wc3_dt_camera_scroll_ladder_valid(ladder) || !isfinite(aoa_deg))
        return 0.0f;
    if (aoa_deg <= ladder->point[0].aoa_deg)
        return ladder->point[0].distance;
    for (int i = 1; i < ladder->count; i++) {
        const float hi_deg = ladder->point[i].aoa_deg;
        if (aoa_deg <= hi_deg) {
            const float lo_deg = ladder->point[i - 1].aoa_deg;
            const float t = (aoa_deg - lo_deg) / (hi_deg - lo_deg);
            const float lo_distance = ladder->point[i - 1].distance;
            return lo_distance + t * (ladder->point[i].distance - lo_distance);
        }
    }
    return ladder->point[ladder->count - 1].distance;
}

/* Index of the stock zoom preset nearest the given AoA.  The gesture writes
 * this back to the native zoom index so the next wheel notch continues in the
 * direction the player is looking. */
static inline int wc3_dt_camera_scroll_nearest_level(
    const Wc3CameraScrollLadder *ladder, float aoa_deg)
{
    if (!wc3_dt_camera_scroll_ladder_valid(ladder) || !isfinite(aoa_deg))
        return -1;
    int best = 0;
    float best_delta = fabsf(aoa_deg - ladder->point[0].aoa_deg);
    for (int i = 1; i < ladder->count; i++) {
        const float delta = fabsf(aoa_deg - ladder->point[i].aoa_deg);
        if (delta < best_delta) {
            best = i;
            best_delta = delta;
        }
    }
    return best;
}

/* Constant-speed release glide.  Use the short way around the circle so a
 * heading just past the 0/360 seam does not take the long route home. */
static inline float wc3_dt_camera_scroll_return_duration(float current,
                                                         float target,
                                                         float deg_per_raw)
{
    float delta_deg = (target - current) * deg_per_raw;
    while (delta_deg > 180.0f) delta_deg -= 360.0f;
    while (delta_deg < -180.0f) delta_deg += 360.0f;
    float duration =
        fabsf(delta_deg) / WC3_DT_CAMERA_SCROLL_RETURN_DEG_PER_SEC;
    if (duration < WC3_DT_CAMERA_SCROLL_RETURN_MIN_SEC)
        duration = WC3_DT_CAMERA_SCROLL_RETURN_MIN_SEC;
    if (duration > WC3_DT_CAMERA_SCROLL_RETURN_MAX_SEC)
        duration = WC3_DT_CAMERA_SCROLL_RETURN_MAX_SEC;
    return duration;
}

static inline Wc3CameraScrollTarget wc3_dt_camera_scroll_targets(
    float baseline_aoa_raw, float baseline_rotate_raw, float deg_per_raw,
    float total_dx_px, float total_dy_px, int density_milli)
{
    Wc3CameraScrollTarget out = {0};
    if (!(deg_per_raw > 0.0f) || !isfinite(deg_per_raw))
        deg_per_raw = WC3_DT_CAMERA_SCROLL_DEG_PER_RAD;
    const float density = density_milli > 0
        ? (float)density_milli / 1000.0f : 1.0f;
    const float deg_per_dp =
        (float)WC3_DT_CAMERA_SCROLL_DEG_PER_DP_NUM /
        (float)WC3_DT_CAMERA_SCROLL_DEG_PER_DP_DEN;
    const float dx_dp = total_dx_px / density;
    const float dy_dp = total_dy_px / density;

    const float baseline_aoa_deg = baseline_aoa_raw * deg_per_raw;
    float lo_deg = WC3_DT_CAMERA_SCROLL_AOA_MIN_DEG;
    float hi_deg = WC3_DT_CAMERA_SCROLL_AOA_MAX_DEG;
    if (baseline_aoa_deg < lo_deg) lo_deg = baseline_aoa_deg;
    if (baseline_aoa_deg > hi_deg) hi_deg = baseline_aoa_deg;

    const float raw_aoa_deg = baseline_aoa_deg + (-dy_dp) * deg_per_dp;
    float target_aoa_deg = raw_aoa_deg;
    if (target_aoa_deg < lo_deg) target_aoa_deg = lo_deg;
    if (target_aoa_deg > hi_deg) target_aoa_deg = hi_deg;
    out.aoa_clamped = target_aoa_deg != raw_aoa_deg;
    out.aoa_raw = target_aoa_deg / deg_per_raw;

    float target_rotate = baseline_rotate_raw + (dx_dp * deg_per_dp) / deg_per_raw;
    /* Keep the target in the native angle range; equivalent orientations
     * differ by a full turn. */
    const float turn_raw = 360.0f / deg_per_raw;
    if (isfinite(turn_raw) && turn_raw > 0.0f) {
        target_rotate = fmodf(target_rotate, turn_raw);
        if (target_rotate < 0.0f) target_rotate += turn_raw;
    }
    out.rotate_raw = target_rotate;
    return out;
}

/*
 * One-finger pan amplification.
 *
 * 0x6F399CB0 applies exactly `frame.target -= world_under_mouse - frame.world`
 * and then stores the mouse world point back into `frame.world`.  The frame's
 * `world` field is an input of the call: the caller writes it before
 * dispatching.  That makes the anchor, not the cursor, the knob.  The native
 * 1:1 drag writes the previous ground point, so the applied step is
 * `prev - now`, which moves the camera against the finger and drags the map.
 * Putting the anchor `speed` steps behind the finger instead,
 * `out = now - speed * (now - prev)`, leaves the cursor on the finger while
 * making the same native update apply `speed` times the world step.  The
 * finger never leaves the surface, so only the map's own camera bounds
 * (0x6F35F1A0) can stop the pan, not the screen edge.
 *
 * `prev` and `now` are the ground points under the previous and the current
 * finger position, both unprojected under the current camera.  `out` is the
 * anchor to write into frame+0x78.  The z stays at the live unprojection plane
 * so 0x6F391F80, which reads frame+0x80 as its height, keeps the same plane.
 */
static inline void wc3_dt_camera_pan_amplified_anchor(const float now[3],
                                                      const float prev[3],
                                                      float speed,
                                                      float out[3])
{
    /* 1.0 is the native anchor bit for bit; the arithmetic below would round. */
    if (speed == 1.0f) {
        out[0] = prev[0];
        out[1] = prev[1];
        out[2] = now[2];
        return;
    }
    out[0] = now[0] - speed * (now[0] - prev[0]);
    out[1] = now[1] - speed * (now[1] - prev[1]);
    out[2] = now[2];
}

#endif /* WC3_HLE_DIRECT_TOUCH_CAMERA_MATH_H */

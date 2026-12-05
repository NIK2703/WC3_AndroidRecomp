/*
 * hle_direct_touch_camera_math.h - pure two-finger camera math.
 *
 * The executor captures the raw AoA/rotation fields and the centroid travel;
 * this header turns that snapshot into absolute targets and a release-glide
 * duration.  It has no guest addresses, no platform calls and no state, so
 * the host production test can check it directly.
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
/* Centroid pixels to degrees.  Both axes use the same scale so a diagonal
 * two-finger drag changes tilt and heading by the same angular amount.  A
 * 300 px drag spans 45 degrees, enough to cover the 31-degree stock tilt
 * span while keeping small corrections controllable. */
#define WC3_DT_CAMERA_SCROLL_DEG_PER_PX 0.15f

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
    float total_dx_px, float total_dy_px)
{
    Wc3CameraScrollTarget out = {0};
    if (!(deg_per_raw > 0.0f) || !isfinite(deg_per_raw))
        deg_per_raw = WC3_DT_CAMERA_SCROLL_DEG_PER_RAD;

    const float baseline_aoa_deg = baseline_aoa_raw * deg_per_raw;
    float lo_deg = WC3_DT_CAMERA_SCROLL_AOA_MIN_DEG;
    float hi_deg = WC3_DT_CAMERA_SCROLL_AOA_MAX_DEG;
    if (baseline_aoa_deg < lo_deg) lo_deg = baseline_aoa_deg;
    if (baseline_aoa_deg > hi_deg) hi_deg = baseline_aoa_deg;

    const float raw_aoa_deg = baseline_aoa_deg +
        (-total_dy_px) * WC3_DT_CAMERA_SCROLL_DEG_PER_PX;
    float target_aoa_deg = raw_aoa_deg;
    if (target_aoa_deg < lo_deg) target_aoa_deg = lo_deg;
    if (target_aoa_deg > hi_deg) target_aoa_deg = hi_deg;
    out.aoa_clamped = target_aoa_deg != raw_aoa_deg;
    out.aoa_raw = target_aoa_deg / deg_per_raw;

    float target_rotate = baseline_rotate_raw +
        (total_dx_px * WC3_DT_CAMERA_SCROLL_DEG_PER_PX) / deg_per_raw;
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

#endif /* WC3_HLE_DIRECT_TOUCH_CAMERA_MATH_H */

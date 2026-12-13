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

/* The curve is ordered by increasing AoA, so the first point is the standard
 * (farthest) camera and the last is the closest.  Both numbers come from the
 * guest image; 0 means the ladder is unusable. */
static inline float wc3_dt_camera_scroll_ladder_far_distance(
    const Wc3CameraScrollLadder *ladder)
{
    return wc3_dt_camera_scroll_ladder_valid(ladder)
        ? ladder->point[0].distance : 0.0f;
}

static inline float wc3_dt_camera_scroll_ladder_near_distance(
    const Wc3CameraScrollLadder *ladder)
{
    return wc3_dt_camera_scroll_ladder_valid(ladder)
        ? ladder->point[ladder->count - 1].distance : 0.0f;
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

/*
 * Pinch-to-zoom.
 *
 * The stock ladder pairs every AoA with a distance, so its far endpoint is
 * also the highest eye position the tilt can reach.  A pinch does not add a
 * second distance axis; it rescales that far endpoint.  The chosen height
 * becomes "the distance at the standard (farthest) angle", while the near
 * endpoint keeps its stock value, so the tilt still runs from the same
 * minimum eye height up to the height the pinch selected.  Both endpoints
 * come from the ladder read out of the guest image; nothing here repeats the
 * game's numbers.  A height equal to the far endpoint is the stock curve
 * exactly; a height below the near endpoint flattens the curve at the chosen
 * value so it stays monotonic.
 */
#define WC3_DT_CAMERA_PINCH_HEIGHT_MIN     1200.0f
#define WC3_DT_CAMERA_PINCH_HEIGHT_MAX     3000.0f
/* A pinch that stops this close to the stock far endpoint lands exactly on
 * it, so the eye holds the preset while the fingers cross the band and the
 * wheel keeps stepping from the right level instead of starting a few units
 * off.  This is a per-sample detent: the band is the magnet, and its edge is
 * where the raw height takes over again. */
#define WC3_DT_CAMERA_PINCH_SNAP          100.0f

static inline float wc3_dt_camera_pinch_clamp(float height, float stock_far)
{
    if (!isfinite(height) || !(height > 0.0f)) height = stock_far;
    if (!isfinite(height) || !(height > 0.0f)) return 0.0f;
    if (height < WC3_DT_CAMERA_PINCH_HEIGHT_MIN)
        return WC3_DT_CAMERA_PINCH_HEIGHT_MIN;
    if (height > WC3_DT_CAMERA_PINCH_HEIGHT_MAX)
        return WC3_DT_CAMERA_PINCH_HEIGHT_MAX;
    return height;
}

/* Clamp, then stick to the stock height while the pinch stays inside the
 * band.  Apply this to every pinch sample: the band is what the player feels
 * as the magnet around the stock preset. */
static inline float wc3_dt_camera_pinch_snap(float height, float stock_far)
{
    height = wc3_dt_camera_pinch_clamp(height, stock_far);
    if (height <= 0.0f) return 0.0f;
    if (stock_far >= WC3_DT_CAMERA_PINCH_HEIGHT_MIN &&
        stock_far <= WC3_DT_CAMERA_PINCH_HEIGHT_MAX &&
        fabsf(height - stock_far) <= WC3_DT_CAMERA_PINCH_SNAP) {
        return stock_far;
    }
    return height;
}

/* Height for one pinch sample.  `base` is the height captured at BEGIN and
 * `ratio` is start_span / current_span, so the result is absolute for the
 * whole gesture: it does not compound across moves and a dropped sample
 * cannot drift the camera.  A spread grip (ratio < 1) lowers the distance,
 * a closed grip (ratio > 1) raises it.  The sample is clamped and detented:
 * a height inside the stock band sticks to the preset for the whole gesture. */
static inline float wc3_dt_camera_pinch_height(float base, float ratio,
                                               float stock_far)
{
    if (!isfinite(base) || !(base > 0.0f)) base = stock_far;
    if (!isfinite(base) || !(base > 0.0f)) return 0.0f;
    if (!isfinite(ratio) || !(ratio > 0.0f))
        return wc3_dt_camera_pinch_snap(base, stock_far);
    return wc3_dt_camera_pinch_snap(base * ratio, stock_far);
}

/* True while the height is still the stock far preset.  Only then does the
 * written distance match the wheel's presets, so the native zoom index may be
 * synced. */
static inline int wc3_dt_camera_pinch_is_stock(float height, float stock_far)
{
    return stock_far > 0.0f && fabsf(height - stock_far) <= 0.5f;
}

/* Stock curve rescaled to a pinch-chosen height.  At the stock far endpoint
 * the result is the unmodified ladder (the common case returns it verbatim);
 * the near end stays at its stock distance so the tilt's minimum is
 * unchanged, and only the far end follows the pinch.  The height is taken as
 * given (clamped only): the caller has already applied the stock detent, so
 * this function does not double-snap a mid-gesture sample. */
static inline float wc3_dt_camera_scroll_distance_for_aoa_height(
    const Wc3CameraScrollLadder *ladder, float aoa_deg, float height)
{
    const float stock = wc3_dt_camera_scroll_distance_for_aoa(ladder, aoa_deg);
    if (!(stock > 0.0f)) return 0.0f;
    const float far = wc3_dt_camera_scroll_ladder_far_distance(ladder);
    const float stock_near = wc3_dt_camera_scroll_ladder_near_distance(ladder);
    if (!(far > stock_near)) return stock;
    height = wc3_dt_camera_pinch_clamp(height, far);
    if (!(height > 0.0f) || height == far) return stock;
    const float near = height < stock_near ? height : stock_near;
    const float scale = (height - near) / (far - stock_near);
    const float distance = near + (stock - stock_near) * scale;
    return distance > 0.0f ? distance : near;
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

/*
 * hle_direct_touch_minimap.c - cursor-free minimap camera follow and panel
 * mapping.
 *
 * A contact on the minimap is one camera follow: DOWN starts it, every MOVE
 * is clamped to the panel, UP/CANCEL ends it.  There is no tap/drag threshold.
 * The follow owns no mouse button and posts no mouse message, so a second
 * finger keeps the full world: it can select, order, long-press or target
 * while the first finger moves the camera.
 *
 * Native path.  CMinimap vtable+0x40 (0x6F3C0690) is the right-drag entry; its
 * continuation 0x6F3C06DE converts the pick-event mouse point with the inverse
 * matrix at CMinimap+0x72C and sends command 0x10065.  The command handler
 * 0x6F3BD968 resolves the live UI and calls 0x6F36B210(ui, world_x, world_y),
 * the native immediate camera setter.  This unit reproduces that conversion
 * and that call without WM_* input or the shared left button.  The inverse
 * matrix is the engine's own, not a rectangle heuristic: the same code path
 * maps the full minimap container, including the button row.
 *
 * Owned contacts arrive with the MINIMAP route, which is authoritative; the
 * rectangle backstop below only exists for a stale route snapshot that
 * delivered the same press as NATIVE.  The gesture is bound to one pointer id
 * and can never outlive its contact: Android recycles pointer ids, so a DOWN
 * for the tracked id closes a drag whose release was lost.  It owns the
 * minimap gesture state and the panel mapping used by beacon placement.  Main
 * guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

#include <math.h>

/* Native CMinimap inverse matrix: pick-event mouse point -> world point.
 * 0x6F3C06DE reads the six coefficients below; 0x734/0x740/0x74C are the
 * unused third column of the same affine matrix. */
#define DT_MINIMAP_INV_MATRIX 0x0000072Cu

/* Native immediate camera set: 0x6F3BD968 calls it after resolving CGameUI.
 * It performs the native lock check (0x6F360990), map clamp and follow
 * release internally. */
#define DT_FN_CAMERA_SET      0x6F36B210u

/* Native minimap backstop.  The controls layer marks a minimap-owned DOWN
 * with the MINIMAP route, but a stale/empty snapshot can still deliver it as
 * NATIVE.  Track a DOWN that lands in the published minimap rectangle and
 * claim every later phase for the cursor-free follow.  Main guest thread
 * only. */
typedef struct {
    uint8_t active;
    uint8_t pointer;
    /* One coalesced camera update awaits the service pump.  The final point
     * stays pending after UP so the last MOVE/UP is still applied; a new
     * contact or a reset drops it. */
    uint8_t pending;
    float x;
    float y;
    float pending_x;
    float pending_y;
} DtMinimapGesture;

static DtMinimapGesture g_minimap;

/*
 * Convert a point claimed by the full minimap input area into the smaller
 * native map frame.  This is used only for beacon signal placement, whose
 * AddSignal matrix is defined in the child frame's local space.  It must NOT
 * be used for camera phases: the native camera handler maps the whole
 * container at CGameUI+0x41C, and the inverse matrix already includes that
 * mapping.
 */
void dt_minimap_input_point(float x, float y,
                            float *out_x, float *out_y)
{
    *out_x = x;
    *out_y = y;
    float il = 0.0f;
    float it = 0.0f;
    float ir = 0.0f;
    float ib = 0.0f;
    float ml = 0.0f;
    float mt = 0.0f;
    float mr = 0.0f;
    float mb = 0.0f;
    if (!wc3_hle_direct_touch_minimap_input_rect(&il, &it, &ir, &ib) ||
        !wc3_hle_direct_touch_minimap_rect(&ml, &mt, &mr, &mb)) return;
    /* A release on the map image is already in the frame's surface space.
     * The input gate also covers the button row, so compressing that whole
     * gate into the smaller image would move a valid map release. */
    if (wc3_dt_minimap_input_contains(x, y, ml, mt, mr, mb)) return;
    (void)wc3_dt_minimap_local_point(x, y,
                                     it, il, ib, ir,
                                     mt, ml, mb, mr,
                                     out_x, out_y);
}

static int dt_minimap_inner_rect(int use_input, uint32_t width,
                                 uint32_t height, float *left, float *top,
                                 float *right, float *bottom)
{
    const int have = use_input
        ? wc3_hle_direct_touch_minimap_input_rect(left, top, right, bottom)
        : wc3_hle_direct_touch_minimap_rect(left, top, right, bottom);
    if (!have) return 0;
    const float inset_x = width > 1u ? 1.0f / (float)width : 0.001f;
    const float inset_y = height > 1u ? 1.0f / (float)height : 0.001f;
    float inner_left = *left + inset_x;
    float inner_top = *top + inset_y;
    float inner_right = *right - inset_x;
    float inner_bottom = *bottom - inset_y;
    if (inner_left > inner_right) {
        inner_left = inner_right = (*left + *right) * 0.5f;
    }
    if (inner_top > inner_bottom) {
        inner_top = inner_bottom = (*top + *bottom) * 0.5f;
    }
    *left = inner_left;
    *top = inner_top;
    *right = inner_right;
    *bottom = inner_bottom;
    return 1;
}

/*
 * Clamp a minimap point to a point strictly inside the published native
 * frame.  This is the fallback when the full container rectangle is
 * unavailable.  The snapshot and the controls layer use inclusive normalised
 * bounds, while the frame bounds follow Win32 RECT semantics (exclusive
 * right/bottom).  One client pixel of inset keeps the mapped point inside.
 * A vanished frame (UI transition) reuses the last in-rect point so a camera
 * update never receives a stale outside point.
 */
static void dt_minimap_native_clamp(float *x, float *y,
                                    uint32_t width, uint32_t height)
{
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    if (!dt_minimap_inner_rect(0, width, height,
                               &left, &top, &right, &bottom)) {
        *x = g_minimap.x;
        *y = g_minimap.y;
        return;
    }
    if (*x < left) *x = left;
    if (*x > right) *x = right;
    if (*y < top) *y = top;
    if (*y > bottom) *y = bottom;
    g_minimap.x = *x;
    g_minimap.y = *y;
}

/*
 * Clamp a minimap drag point to the full visible panel (the container frame),
 * not to the smaller +0xB4 map image.  The native camera action maps the
 * container to the whole map; the cursor-free follow applies the clamped
 * point, so an upward drag reaches the north edge instead of stopping at the
 * child frame's top edge.
 */
static void dt_minimap_input_clamp(float *x, float *y,
                                   uint32_t width, uint32_t height)
{
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    if (!dt_minimap_inner_rect(1, width, height,
                               &left, &top, &right, &bottom)) {
        /* No live container: fall back to the published native frame. */
        dt_minimap_native_clamp(x, y, width, height);
        return;
    }
    wc3_dt_minimap_pointer_point(*x, *y, left, top, right, bottom, x, y);
    g_minimap.x = *x;
    g_minimap.y = *y;
}

void dt_minimap_native_reset(void)
{
    g_minimap.active = 0;
    g_minimap.pointer = 0;
    g_minimap.pending = 0;
}

int dt_minimap_active(void)
{
    return g_minimap.active;
}

/*
 * One contact owns the follow.  Android recycles pointer ids, so a DOWN for
 * the tracked id proves the previous contact ended even when its release was
 * lost (queue drop, menu transition, context cut).  Close it before any
 * consumer classifies the new contact: otherwise the new contact's MOVE
 * phases would be clamped into the panel and the camera would jump to the
 * minimap edge.
 */
void dt_minimap_note_down(const Wc3DirectTouchEvent *ev)
{
    if (!ev) return;
    if (!wc3_dt_minimap_contact_ended(g_minimap.active, g_minimap.pointer,
                                      ev->kind, ev->pointer_id)) {
        return;
    }
    dt_log("minimap-recycled ptr=%u active=%d pending=%d",
           ev->pointer_id, g_minimap.active, g_minimap.pending);
    dt_trace("minimap-recycled", ev->pointer_id, g_minimap.active);
    dt_minimap_native_reset();
}

/*
 * A pause-menu entry ends every game gesture.  A minimap follow must not
 * survive into the menu: its pointer id would later be recycled by the first
 * menu or world contact, and a pending camera update would write a stale
 * world point into the new UI.
 */
void dt_minimap_native_pause(void)
{
    if (!g_minimap.active && !g_minimap.pending) return;
    dt_log("minimap-pause ptr=%u active=%d pending=%d", g_minimap.pointer,
           g_minimap.active, g_minimap.pending);
    dt_trace("minimap-pause", g_minimap.pointer, g_minimap.active);
    dt_minimap_native_reset();
}

/*
 * Native right-drag camera update.  The six coefficients are read from the
 * live CMinimap; a missing/recycled object or a degenerate matrix drops the
 * update instead of moving the camera to a bogus world point.  The pick-event
 * conversion is the same one the field gestures and the camera pan use.
 */
static int dt_minimap_camera_move(CPU *c, uint32_t minimap,
                                  float nx, float ny,
                                  uint32_t width, uint32_t height)
{
    /* Caller dt_minimap_camera_apply() resolved `minimap` through
     * dt_minimap_object(), which already required the full matrix window
     * [minimap, DT_MINIMAP_MATRIX + DT_MINIMAP_MATRIX_SIZE).  No guest call
     * runs between that lookup and these reads, so the nested 0x74C guard is
     * redundant. */
    if (!c || !minimap) return 0;

    const float m00 = dt_float(wc3_rd32g(minimap + DT_MINIMAP_INV_MATRIX));
    const float m01 = dt_float(wc3_rd32g(minimap + DT_MINIMAP_INV_MATRIX + 4u));
    const float m10 = dt_float(wc3_rd32g(minimap + DT_MINIMAP_INV_MATRIX + 12u));
    const float m11 = dt_float(wc3_rd32g(minimap + DT_MINIMAP_INV_MATRIX + 16u));
    const float tx = dt_float(wc3_rd32g(minimap + DT_MINIMAP_INV_MATRIX + 24u));
    const float ty = dt_float(wc3_rd32g(minimap + DT_MINIMAP_INV_MATRIX + 28u));
    const float det = m00 * m11 - m10 * m01;
    if (!isfinite(m00) || !isfinite(m01) || !isfinite(m10) ||
        !isfinite(m11) || !isfinite(tx) || !isfinite(ty) ||
        !isfinite(det) || fabsf(det) < 1e-12f) {
        return 0;
    }

    const uint32_t point = dt_scratch_alloc();
    if (!point) return 0;
    if (!dt_event_point(c, nx, ny, width, height, point)) {
        dt_scratch_free(point);
        return 0;
    }
    const float ex = dt_float(wc3_rd32g(point));
    const float ey = dt_float(wc3_rd32g(point + 4u));
    dt_scratch_free(point);
    if (!isfinite(ex) || !isfinite(ey)) return 0;

    /* 0x6F3C06DE: x = m00*ex + m10*ey + tx,
     *              y = m01*ex + m11*ey + ty. */
    const float wx = m00 * ex + m10 * ey + tx;
    const float wy = m01 * ex + m11 * ey + ty;
    if (!isfinite(wx) || !isfinite(wy)) return 0;

    const uint32_t ui = dt_guest_readable(DT_UI_GLOBAL, 4u)
        ? wc3_rd32g(DT_UI_GLOBAL) : 0u;
    if (!dt_camera(ui)) return 0;

    const uint32_t args[2] = { dt_bits(wx), dt_bits(wy) };
    (void)dt_call_thiscall(c, ui, DT_FN_CAMERA_SET, 2, args);
    return 1;
}

/*
 * One camera update per pump.  A 120 Hz touch stream is coalesced exactly
 * like the one-finger camera pan, and no host lock is held around the guest
 * call.  The minimap object is re-read because the UI may have been recycled
 * between the event and the pump.
 */
void dt_minimap_camera_apply(CPU *c, uint32_t width, uint32_t height)
{
    if (!g_minimap.pending) return;
    const float nx = g_minimap.pending_x;
    const float ny = g_minimap.pending_y;
    g_minimap.pending = 0;

    const uint32_t minimap = dt_minimap_object();
    if (!dt_minimap_camera_move(c, minimap, nx, ny, width, height)) {
        dt_trace("minimap-camera-blocked", dt_bits(nx), dt_bits(ny));
        return;
    }
    dt_trace("minimap-camera", dt_bits(nx), dt_bits(ny));
}

/*
 * Native minimap entry.  The controls layer owns a minimap contact for its
 * whole lifetime and marks every phase with the MINIMAP route; that route is
 * authoritative, so the follow always starts on DOWN and no tap/drag
 * classification is made here.  Only a NON-minimap press needs the rectangle
 * backstop: a stale/empty snapshot at DOWN could deliver the panel press as
 * NATIVE.  The follow no longer posts a press, so the old shared-button and
 * release bookkeeping is gone; a contact that cannot claim the backstop is
 * forwarded to the native gateway unchanged.
 */
void dt_minimap_native_pointer(CPU *c,
                               const Wc3DirectTouchEvent *ev,
                               uint32_t width, uint32_t height)
{
    if (!ev) return;

    const int routed = ev->route == WC3_DIRECT_TOUCH_ROUTE_MINIMAP;

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_DOWN) {
        dt_minimap_note_down(ev);

        float il = 0.0f;
        float it = 0.0f;
        float ir = 0.0f;
        float ib = 0.0f;
        float ml = 0.0f;
        float mt = 0.0f;
        float mr = 0.0f;
        float mb = 0.0f;
        float pl = 0.0f;
        float pt = 0.0f;
        float pr = 0.0f;
        float pb = 0.0f;
        (void)wc3_hle_direct_touch_minimap_input_rect(&il, &it, &ir, &ib);
        const int native_present =
            wc3_hle_direct_touch_minimap_rect(&ml, &mt, &mr, &mb);
        /* The minimap input rect is the whole panel, including the button
         * row above the map image.  The idle-worker icon sits just above that
         * row and can overlap the panel's top edge.  An explicitly NATIVE
         * press that the peon snapshot places inside the icon is a HUD button,
         * not a camera follow: leave it for the native gateway. */
        const int on_peon =
            !routed && wc3_hle_direct_touch_peon_rect(&pl, &pt, &pr, &pb) &&
            wc3_dt_rect_contains_inclusive(ev->x, ev->y, pl, pt, pr, pb);
        /* A routed contact is owned unconditionally.  A stale NATIVE press
         * is claimed only when it lands on the visible map frame and no other
         * native gesture or field selection already owns the world.  The
         * panel's button column is not a map: claiming it here would clamp
         * the press to the map's right edge and swallow the native button
         * click the controls layer just routed. */
        const int inside =
            !on_peon &&
            (routed ||
             (!dt_native_is_down() && !dt_field_select_active() &&
              !hle_android_mouse_is_down(0) &&
              native_present &&
              wc3_dt_minimap_input_contains(ev->x, ev->y, ml, mt, mr, mb)));
        dt_log("minimap-down ptr=%u n=%.4f,%.4f routed=%d peon=%d inside=%d "
               "native_down=%d field_select=%d hw_down=%d "
               "rect=%.4f,%.4f..%.4f,%.4f input=%.4f,%.4f..%.4f,%.4f "
               "peon_rect=%.4f,%.4f..%.4f,%.4f",
               ev->pointer_id, ev->x, ev->y, routed, on_peon, inside,
               dt_native_is_down(), dt_field_select_active(),
               hle_android_mouse_is_down(0),
               ml, mt, mr, mb, il, it, ir, ib, pl, pt, pr, pb);
        if (!inside) {
            dt_native_pointer(c, ev);
            return;
        }
        Wc3DirectTouchEvent clamped = *ev;
        g_minimap.active = 1;
        g_minimap.pointer = ev->pointer_id;
        g_minimap.pending = 1;
        /* Post the DOWN point in panel space.  Mapping it into the +0xB4
         * child frame first made the camera jump to the ~60% barrier on the
         * tap, then to the tap point on the first MOVE.  The whole visible
         * panel is the native minimap's input area. */
        dt_minimap_input_clamp(&clamped.x, &clamped.y, width, height);
        g_minimap.pending_x = clamped.x;
        g_minimap.pending_y = clamped.y;
        dt_trace("minimap-down", dt_bits(clamped.x), dt_bits(clamped.y));
        return;
    }

    const int ours = g_minimap.active &&
                     ev->pointer_id == g_minimap.pointer &&
                     (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE ||
                      ev->kind == WC3_DIRECT_TOUCH_POINTER_UP ||
                      ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL);
    if (!ours) {
        dt_native_pointer(c, ev);
        return;
    }

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL) {
        /* A cancel keeps the last MOVE pending but never moves the camera to
         * the cancel point. */
        dt_trace("minimap-cancel", ev->pointer_id, g_minimap.pending);
        g_minimap.active = 0;
        g_minimap.pointer = 0;
        return;
    }

    Wc3DirectTouchEvent clamped = *ev;
    /* Keep every phase of the drag in panel space so the native camera
     * handler reaches the full map without an intermediate frame-top jump. */
    dt_minimap_input_clamp(&clamped.x, &clamped.y, width, height);
    g_minimap.pending = 1;
    g_minimap.pending_x = clamped.x;
    g_minimap.pending_y = clamped.y;

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE) {
        dt_trace("minimap-move", dt_bits(clamped.x), dt_bits(clamped.y));
        return;
    }

    /* UP: keep the final point pending for the next pump, then release the
     * pointer.  No mouse UP exists because the follow never posted a DOWN. */
    dt_log("minimap-up ptr=%u n=%.4f,%.4f", ev->pointer_id,
           clamped.x, clamped.y);
    g_minimap.active = 0;
    g_minimap.pointer = 0;
    dt_trace("minimap-up", dt_bits(clamped.x), dt_bits(clamped.y));
}

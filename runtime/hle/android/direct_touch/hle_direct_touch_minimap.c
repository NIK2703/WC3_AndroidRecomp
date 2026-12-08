/*
 * hle_direct_touch_minimap.c - native minimap gesture and panel mapping.
 *
 * A contact on the minimap is one camera follow: DOWN starts it, every MOVE
 * keeps the point in panel space, UP/CANCEL ends it.  There is no tap/drag
 * threshold.  Owned contacts arrive with the MINIMAP route, which is
 * authoritative; the rectangle backstop below only exists for a stale route
 * snapshot that delivered the same press as NATIVE.  The gesture is bound to
 * one pointer id and can never outlive its contact: Android recycles pointer
 * ids, so a DOWN for the tracked id closes a drag whose release was lost.
 * It owns the minimap gesture state and the panel mapping used by beacon
 * placement.  The core keeps the native button state and the release
 * orchestration; it only queries this unit for pressed/active state and the
 * last clamped point.  Main guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* Native minimap backstop.  The controls layer marks a minimap-owned DOWN
 * with the MINIMAP route, but a stale/empty snapshot can still deliver it as
 * NATIVE.  Track a DOWN that lands in the published minimap rectangle, keep
 * every later phase inside it, and force the release: the native frame
 * manager only delivers the button-up to the minimap while the cursor is
 * over the frame, and SetCapture is a no-op in this HLE.  Main guest thread
 * only. */
typedef struct {
    uint8_t active;
    uint8_t pointer;
    uint8_t pressed;
    /* The contact is owned but its native press was refused because another
     * gesture holds the shared left button.  Its phases are swallowed so a
     * panel-space point can never be forwarded as a raw world move. */
    uint8_t swallow;
    float x;
    float y;
} DtMinimapGesture;

static DtMinimapGesture g_minimap;

/*
 * Convert a point claimed by the full minimap input area into the smaller
 * native map frame.  This is used only for beacon signal placement, whose
 * AddSignal matrix is defined in the child frame's local space.  It must NOT
 * be used for pointer phases: the native camera handler maps the whole
 * container at CGameUI+0x41C to the map, so compressing a DOWN/MOVE into the
 * child frame makes the camera jump to its top edge (~65% of the panel)
 * before the real point.  Native phases use dt_minimap_input_clamp.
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
 * Clamp a native minimap pointer to a point strictly inside the published
 * frame.  The snapshot and the controls layer use inclusive normalised
 * bounds, while the native frame manager tests its rectangle with Win32
 * RECT semantics (exclusive right/bottom).  One client pixel of inset keeps
 * the release inside after hle_android_mouse_move maps the fraction back to
 * client pixels.  A vanished frame (UI transition) reuses the last in-rect
 * point so the native handler still receives a coherent release.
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
 * not to the smaller +0xB4 map image.  The native camera handler maps the
 * container to the whole map; once the DOWN has started a drag, the guest
 * keeps receiving moves even when the point leaves the child frame.  Keeping
 * the raw finger coordinate in container space therefore lets an upward drag
 * reach the north edge instead of stopping at the child frame's top edge.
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
    g_minimap.pressed = 0;
    g_minimap.swallow = 0;
}


int dt_minimap_pressed(void)
{
    return g_minimap.pressed;
}

int dt_minimap_active(void)
{
    /* A swallowed contact owns no native cursor, so release orchestration
     * must not move the cursor into the panel for it. */
    return g_minimap.active && !g_minimap.swallow;
}

void dt_minimap_cursor(float *x, float *y)
{
    if (x) *x = g_minimap.x;
    if (y) *y = g_minimap.y;
}

/*
 * End the drag outside its own release phase (a recycled pointer id, a pause
 * menu entry).  The press is released at the last clamped panel point so the
 * native frame manager still routes the UP to the minimap, then the gesture
 * is dropped; a later world contact can no longer match its pointer id.
 */
static void dt_minimap_drop_drag(void)
{
    if (g_minimap.pressed) {
        hle_android_mouse_move(g_minimap.x, g_minimap.y);
        /* The press may still be armed behind the idle hover pass (a pause
         * edge can be seen before the gateway flush).  Cancel that copy
         * instead of posting a lone UP ahead of its DOWN. */
        dt_native_abort();
    }
    dt_minimap_native_reset();
}

/*
 * One contact owns the drag.  Android recycles pointer ids, so a DOWN for the
 * tracked id proves the previous contact ended even when its release was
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
    dt_log("minimap-recycled ptr=%u pressed=%d swallow=%d",
           ev->pointer_id, g_minimap.pressed, g_minimap.swallow);
    dt_trace("minimap-recycled", ev->pointer_id, g_minimap.pressed);
    dt_minimap_drop_drag();
}

/*
 * A pause-menu entry ends every game gesture.  A minimap drag is a native
 * press on the panel and must not survive into the menu: it would keep the
 * shared left button down and its pointer id would later be recycled by the
 * first menu or world contact.
 */
void dt_minimap_native_pause(void)
{
    if (!g_minimap.active) return;
    dt_log("minimap-pause ptr=%u pressed=%d swallow=%d", g_minimap.pointer,
           g_minimap.pressed, g_minimap.swallow);
    dt_trace("minimap-pause", g_minimap.pointer, g_minimap.pressed);
    dt_minimap_drop_drag();
}

/*
 * Native minimap entry.  The controls layer owns a minimap contact for its
 * whole lifetime and marks every phase with the MINIMAP route; that route is
 * authoritative, so the press always starts the camera follow on DOWN and no
 * tap/drag classification is made here.  Only a NON-minimap press needs the
 * rectangle backstop: a stale/empty snapshot at DOWN could deliver the panel
 * press as NATIVE, and the native frame manager only sees the release while
 * the cursor is over the panel.  The UP is forced because the logical left
 * bit may already be clear by the time the raw phase arrives.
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
        const int input_present =
            wc3_hle_direct_touch_minimap_input_rect(&il, &it, &ir, &ib);
        const int native_present =
            wc3_hle_direct_touch_minimap_rect(&ml, &mt, &mr, &mb);
        /* A routed contact is owned unconditionally: the controls layer
         * already decided it is a minimap press, so the shared left button
         * and the field-select state must not split the two layers into
         * different owners.  If the press cannot be posted, the contact is
         * swallowed instead of being forwarded as a raw world move. */
        const int inside =
            routed ||
            (!dt_native_is_down() && !dt_field_select_active() &&
             (!hle_android_mouse_is_down(0) || dt_native_release_left()) &&
             input_present && native_present &&
             wc3_dt_minimap_input_contains(ev->x, ev->y, il, it, ir, ib));
        dt_log("minimap-native-down ptr=%u n=%.4f,%.4f routed=%d inside=%d "
               "native_down=%d field_select=%d "
               "up_pending=%d hw_down=%d rect=%.4f,%.4f..%.4f,%.4f "
               "input=%.4f,%.4f..%.4f,%.4f",
               ev->pointer_id, ev->x, ev->y, routed, inside,
               dt_native_is_down(), dt_field_select_active(),
               dt_native_release_left(), hle_android_mouse_is_down(0),
               ml, mt, mr, mb, il, it, ir, ib);
        if (!inside) {
            dt_native_pointer(c, ev);
            return;
        }
        Wc3DirectTouchEvent clamped = *ev;
        g_minimap.active = 1;
        g_minimap.pointer = ev->pointer_id;
        g_minimap.pressed = 0;
        g_minimap.swallow = 0;
        /* Post the DOWN at the actual finger point in panel space.  Mapping
         * it into the +0xB4 child frame first made the camera jump to the
         * ~60% barrier on the tap, then to the tap point on the first MOVE.
         * The whole visible panel is the native minimap's input area. */
        dt_minimap_input_clamp(&clamped.x, &clamped.y, width, height);
        const int was_down = dt_native_is_down();
        dt_native_pointer(c, &clamped);
        g_minimap.pressed = !was_down && dt_native_is_down();
        g_minimap.swallow = !g_minimap.pressed;
        dt_trace("minimap-native-down", dt_bits(clamped.x),
                 dt_bits(clamped.y));
        if (g_minimap.swallow) {
            dt_log("minimap-native-inert ptr=%u bus=%d", ev->pointer_id,
                   was_down);
            dt_trace("minimap-native-inert", ev->pointer_id, was_down);
        }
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

    if (g_minimap.swallow) {
        /* The press belongs to another gesture; publishing these phases
         * would drag that owner's selection into the panel. */
        if (ev->kind != WC3_DIRECT_TOUCH_POINTER_MOVE) {
            dt_trace("minimap-native-inert-end", ev->kind, ev->pointer_id);
            dt_minimap_native_reset();
        }
        return;
    }

    Wc3DirectTouchEvent clamped = *ev;
    /* Keep every phase of the drag in panel space so the native camera
     * handler reaches the full map without an intermediate frame-top jump. */
    dt_minimap_input_clamp(&clamped.x, &clamped.y, width, height);

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE) {
        dt_native_pointer(c, &clamped);
        dt_trace("minimap-native-move", dt_bits(clamped.x),
                 dt_bits(clamped.y));
        return;
    }

    /* UP or CANCEL.  Post the final panel-space move first, then the release.
     * dt_native_pointer() would skip the release when g_native_down is
     * already clear, which is exactly the latched-drag case this unit exists
     * for. */
    hle_android_mouse_move(clamped.x, clamped.y);
    dt_log("minimap-native-release ptr=%u n=%.4f,%.4f kind=%s "
           "native_down=%d pressed=%d",
           ev->pointer_id, clamped.x, clamped.y, dt_kind_name(ev->kind),
           dt_native_is_down(), g_minimap.pressed);
    if (g_minimap.pressed) dt_native_end();
    dt_minimap_native_reset();
    dt_trace(ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL
                 ? "minimap-native-cancel" : "minimap-native-up",
             dt_bits(clamped.x), dt_bits(clamped.y));
}


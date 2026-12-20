/*
 * hle_direct_touch.c - resolve direct-touch gestures on the guest thread.
 *
 * The overlay layer has already decided that a touch belongs to the
 * battlefield.  This file turns the pointer-free event into the same native
 * calls the game would make for a left click (select) or a right click
 * (smart order).  It runs at the PeekMessageA/GetMessageA boundary, so the
 * nested guest calls are equivalent to the ones the window procedure makes
 * for a real mouse message.
 *
 * The semantic surface is deliberately small:
 *   - tap: select a unit, or smart-order when the selection is controlled;
 *   - long press: native left-button press-and-hold from the deadline to the
 *     finger release; with a controlled selection a stationary release is a
 *     smart order on a unit/decoration or attack-move on terrain, and a drag
 *     selects a box; without it a stationary release clicks one unit;
 *   - portrait: sticky-finger camera follow;
 *   - minimap: cursor-free camera follow from its clamped panel point;
 *   - selected-unit grid: a tap on an inactive subgroup activates it without
 *     collapsing the squad, a tap on the active subgroup selects that unit,
 *     and a drag switches the subgroup under the finger;
 *   - inventory: native click pairs for use/swap/move/drop;
 *   - command card: select on finger-down, targeted drag and autocast.
 * NATIVE-routed UI paths (command card, inventory, grid, menus and targeting)
 * post the same Win32 mouse messages a real mouse produces; the overlay touch
 * engine is not involved.  The minimap gesture reproduces the native camera
 * action directly and posts no mouse message.
 *
 * The guest pointers below are addresses from the fixed 1.27.1.7085 image
 * base.  They are pinned in docs/research/DIRECT_TOUCH_CONTROL_ANALYSIS.md;
 * do not replace them with guessed field offsets.
 */
#include "hle_direct_touch.h"
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "guest_host.h"
#include "guest_memory.h"
#include "hle_android.h"
#include "wc3_debug.h"
#include "wc3_frame_count.h"
#include "hle_direct_touch_state.h"
#include "hle_direct_touch_context.h"
#include "hle_direct_touch_actions.h"
void dt_native_pointer(CPU *c, const Wc3DirectTouchEvent *ev)
{
    /* A late-resolved click owns the button until its deferred UP is posted.
     * The original contact is already consumed, so any further pointer event
     * is a new gesture; letting it through would either post a second DOWN or
     * release the deferred press before its DOWN.  A cancel still aborts the
     * whole sequence. */
    if (g_native_up_pending) {
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL) {
            dt_native_release();
            dt_trace("native-cancel", ev->pointer_id, 0);
        } else {
            dt_trace("native-up-pending-busy", ev->kind, ev->pointer_id);
        }
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        static uint32_t move_count;
        if (ev->kind != WC3_DIRECT_TOUCH_POINTER_MOVE ||
            (move_count++ & 7u) == 0u) {
            dt_log("native-ptr kind=%s ptr=%u n=%.4f,%.4f down=%d "
                   "up_pending=%d hw_down=%d",
                   dt_kind_name(ev->kind), ev->pointer_id, ev->x, ev->y,
                   g_native_down, g_native_release.left,
                   hle_android_mouse_is_down(0));
        }
    }
#endif
    if (dt_native_defer_pointer(c, ev)) return;
    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
        if (g_native_release.left && !hle_android_mouse_is_down(0)) {
            /* The queued release has been dispatched; a normal DOWN will do. */
            g_native_release.left = 0;
        }
        if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_HARDWARE)) {
            /* The overlay engine already owns the left button, or a previous
             * native press has not been released yet.  Do not post a second
             * DOWN: the matching UP would then cancel the other owner. */
            dt_trace("native-down-busy", ev->pointer_id, 0);
            break;
        }
        /* One universal press path: the HLE posts the move and, when the
         * barrier is armed, holds this DOWN behind the idle hover pass.
         * No extra release is posted at the new position: the menu would
         * consume it before this DOWN. */
        dt_native_begin(ev->x, ev->y);
        dt_trace("native-down", dt_bits(ev->x), dt_bits(ev->y));
        break;
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        hle_android_mouse_move(ev->x, ev->y);
        break;
    case WC3_DIRECT_TOUCH_POINTER_UP:
        hle_android_mouse_move(ev->x, ev->y);
        /* The idle pass normally releases the press.  If the release arrived
         * first, post it now for the universal press slot; otherwise this UP
         * would sit ahead of its DOWN in the queue.  Flush only our press: a
         * camera sequence in the same slot belongs to another gesture. */
        if (hle_android_mouse_press_pending()) {
            hle_android_mouse_flush_pending_down();
        }
        if (g_native_down) {
            /* Force the UP: another release path may have cleared the
             * logical bit while the guest still owns the native press. */
            dt_native_end();
        }
        dt_trace("native-up", dt_bits(ev->x), dt_bits(ev->y));
        break;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        dt_native_release();
        dt_trace("native-cancel", ev->pointer_id, 0);
        break;
    default:
        break;
    }
}

/*
 * Beacon button gesture.  The signal button and the armed minimap press are
 * claimed here before any native mouse button is posted, so pressing the
 * button or placing the beacon never starts a camera drag or a native click.
 *
 *   DOWN on the signal button          -> start a button-origin drag;
 *   DOWN on the minimap while armed    -> start an armed placement;
 *   MOVE                               -> consume, remember whether it moved;
 *   UP on the minimap                  -> place at the release point;
 *   UP on the portrait                 -> place on the displayed unit;
 *   UP in the field                    -> pick and place at the release point;
 *   UP on the button without movement  -> arm the next minimap press;
 *   UP anywhere else after movement    -> cancel.
 *
 * A button-origin drag is resolved from its DOWN and UP points, not only from
 * the MOVE phases that happened to reach the service: a hold dragged onto the
 * minimap or into the world always drops the beacon where the finger lifted.
 *
 * A press anywhere else disarms the one-shot mode and is handled normally.
 */
static int dt_beacon_pointer(CPU *c, const DtContext *ctx,
                             const Wc3DirectTouchEvent *ev,
                             uint32_t width, uint32_t height)
{
    if (!ev) return 0;

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_DOWN) {
        if (g_beacon.active) {
            /* Native HUD gestures are single-pointer; a second press must not
             * start a second beacon or leak a native click. */
            return 1;
        }

        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        const int have_button =
            dt_beacon_signal_rect(width, height, &left, &top, &right,
                                  &bottom);
        const int on_button =
            have_button &&
            wc3_dt_rect_contains_inclusive(ev->x, ev->y, left, top, right,
                                           bottom);
        dt_log("beacon-down ptr=%u n=%.4f,%.4f active=%d armed=%d "
               "have_button=%d button=%.4f,%.4f..%.4f,%.4f on_button=%d",
               ev->pointer_id, ev->x, ev->y, g_beacon.active, g_beacon.armed,
               have_button, left, top, right, bottom, on_button);
        if (on_button) {
            g_beacon.armed = 0;
            g_beacon.active = 1;
            g_beacon.pointer = ev->pointer_id;
            g_beacon.down_x = ev->x;
            g_beacon.down_y = ev->y;
            g_beacon.slop_px = wc3_dt_dp_to_px(
                WC3_DT_FIELD_GESTURE_DP, wc3_direct_touch_density_milli());
            g_beacon.moved = 0;
            g_beacon.from_button = 1;
            dt_trace("beacon-button-down", dt_bits(ev->x), dt_bits(ev->y));
            return 1;
        }

        if (g_beacon.armed) {
            float ml = 0.0f;
            float mt = 0.0f;
            float mr = 0.0f;
            float mb = 0.0f;
            const int have_minimap =
                wc3_hle_direct_touch_minimap_input_rect(&ml, &mt, &mr, &mb);
            const int on_minimap =
                have_minimap &&
                wc3_dt_rect_contains_inclusive(ev->x, ev->y, ml, mt, mr,
                                               mb);
            dt_log("beacon-armed-down ptr=%u n=%.4f,%.4f have_minimap=%d "
                   "input=%.4f,%.4f..%.4f,%.4f on_minimap=%d",
                   ev->pointer_id, ev->x, ev->y, have_minimap,
                   ml, mt, mr, mb, on_minimap);
            if (on_minimap) {
                g_beacon.active = 1;
                g_beacon.pointer = ev->pointer_id;
                g_beacon.down_x = ev->x;
                g_beacon.down_y = ev->y;
                g_beacon.slop_px = wc3_dt_dp_to_px(
                    WC3_DT_FIELD_GESTURE_DP,
                    wc3_direct_touch_density_milli());
                g_beacon.moved = 0;
                g_beacon.from_button = 0;
                dt_trace("beacon-armed-down", dt_bits(ev->x),
                         dt_bits(ev->y));
                return 1;
            }
            /* One-shot: a press outside the minimap cancels the armed mode
             * and is handled by the normal route. */
            g_beacon.armed = 0;
            dt_trace("beacon-disarm", dt_bits(ev->x), dt_bits(ev->y));
        }
        return 0;
    }

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL) {
        if (!g_beacon.active && !g_beacon.armed) return 0;
        const int owned = g_beacon.active;
        dt_beacon_cancel();
        dt_trace("beacon-cancel", ev->pointer_id, 0);
        return owned ? 1 : 0;
    }

    if (!g_beacon.active || ev->pointer_id != g_beacon.pointer) return 0;

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE) {
        if (!g_beacon.moved &&
            wc3_dt_past_slop_px(g_beacon.down_x, g_beacon.down_y, ev->x,
                                ev->y, width, height, g_beacon.slop_px)) {
            g_beacon.moved = 1;
        }
        return 1;
    }

    if (ev->kind != WC3_DIRECT_TOUCH_POINTER_UP) return 0;

    float ml = 0.0f;
    float mt = 0.0f;
    float mr = 0.0f;
    float mb = 0.0f;
    const int inside_minimap =
        wc3_hle_direct_touch_minimap_input_rect(&ml, &mt, &mr, &mb) &&
        wc3_dt_rect_contains_inclusive(ev->x, ev->y, ml, mt, mr, mb);
    float bl = 0.0f;
    float bt = 0.0f;
    float br = 0.0f;
    float bb = 0.0f;
    const int inside_button =
        dt_beacon_signal_rect(width, height, &bl, &bt, &br, &bb) &&
        wc3_dt_rect_contains_inclusive(ev->x, ev->y, bl, bt, br, bb);
    float pl = 0.0f;
    float pt = 0.0f;
    float pr = 0.0f;
    float pb = 0.0f;
    const int have_portrait =
        wc3_hle_direct_touch_portrait_rect(&pl, &pt, &pr, &pb);
    const int inside_portrait =
        have_portrait &&
        wc3_dt_rect_contains_inclusive(ev->x, ev->y, pl, pt, pr, pb);
    const int inside_field = dt_field_contains(ev->x, ev->y);
    /* Resolve from the press/release endpoints.  The service may defer or
     * coalesce MOVE phases, so `g_beacon.moved` alone cannot prove that a
     * hold on the button was dragged onto the map. */
    const Wc3DtBeaconRelease release = wc3_dt_beacon_release_from_points(
        inside_button, inside_minimap, inside_portrait, inside_field,
        g_beacon.down_x, g_beacon.down_y, ev->x, ev->y,
        width, height, g_beacon.slop_px);
    dt_log("beacon-up ptr=%u n=%.4f,%.4f moved=%d from_button=%d button=%d"
           "(%.4f,%.4f..%.4f,%.4f) minimap=%d(%.4f,%.4f..%.4f,%.4f) "
           "portrait=%d(%.4f,%.4f..%.4f,%.4f) field=%d release=%d",
           ev->pointer_id, ev->x, ev->y, g_beacon.moved, g_beacon.from_button,
           inside_button,
           bl, bt, br, bb, inside_minimap, ml, mt, mr, mb,
           inside_portrait, pl, pt, pr, pb, inside_field, (int)release);

    g_beacon.active = 0;
    g_beacon.pointer = 0;
    g_beacon.moved = 0;
    g_beacon.from_button = 0;

    switch (release) {
    case WC3_DT_BEACON_MINIMAP: {
        g_beacon.armed = 0;
        float mx = ev->x;
        float my = ev->y;
        dt_minimap_input_point(mx, my, &mx, &my);
        if (dt_beacon_place_minimap(c, mx, my, width, height)) {
            dt_trace("beacon-place-minimap", dt_bits(mx), dt_bits(my));
        }
        return 1;
    }
    case WC3_DT_BEACON_PORTRAIT:
        g_beacon.armed = 0;
        if (dt_beacon_place_portrait(c, ctx)) {
            dt_trace("beacon-place-portrait", dt_bits(ev->x), dt_bits(ev->y));
        }
        return 1;
    case WC3_DT_BEACON_FIELD:
        g_beacon.armed = 0;
        if (dt_beacon_place_field(c, ctx, ev->x, ev->y, width, height)) {
            dt_trace("beacon-place-field", dt_bits(ev->x),
                     dt_bits(ev->y));
        }
        return 1;
    case WC3_DT_BEACON_ARM:
        g_beacon.armed = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_begin("beacon-arm", dt_bits(ev->x),
                                         dt_bits(ev->y));
#endif
        dt_trace("beacon-arm", dt_bits(ev->x), dt_bits(ev->y));
        return 1;
    default:
        g_beacon.armed = 0;
        dt_trace("beacon-none", dt_bits(ev->x), dt_bits(ev->y));
        return 1;
    }
}

/*
 * True while the live world is not in CSelectMode and a battlefield gesture
 * therefore belongs to target/placement or another transient input mode.
 * Active != select is the authoritative release signal; it includes the
 * observed CGameUI+0x220 object that the +0x210-only grid check missed.
 */
int dt_field_target_active(CPU *c, const DtContext *ctx)
{
    if (!c || !ctx || !ctx->ui || !ctx->world) return 0;
    if (!dt_call_ui_bool(c, ctx->ui, DT_FN_IN_GAME)) return 0;
    const uint32_t select = wc3_rd32g(ctx->ui + DT_UI_SELECT_MODE);
    const uint32_t target = wc3_rd32g(ctx->ui + DT_UI_TARGET_MODE);
    const uint32_t active = wc3_rd32g(ctx->ui + DT_UI_ACTIVE_MODE);
    if (target && dt_mode_active(c, ctx->ui, target)) return 1;
    return wc3_dt_command_target_live(active, select);
}

int dt_camera_conflict_active(void)
{
    /* The minimap follow is a camera owner from DOWN to UP even though it no
     * longer holds a native button; a pan/scroll gesture must not fight it. */
    return dt_portrait_follow_active() || dt_minimap_active();
}

/*
 * Field selection and long-tap order.  Legacy longPressDragAction is
 * MOUSE_LEFT_BUTTON, so the native game draws and commits its own selection
 * rectangle.  The recognizer emits BEGIN at the configured long-press
 * deadline and END on release.
 *
 * If the target's long-tap leg is SELECT_UNIT (the game smart order resolves
 * low, or the CUnit is uncontrollable), the executor starts the native LMB
 * at BEGIN.  A
 * stationary release selects that target; a move extends the native
 * selection rectangle immediately.  Ordinary long tap and long-tap drag are
 * therefore one action with no drag-threshold wait.
 *
 * Every other controlled-selection field hold is deferred: a post-deadline
 * move beyond the configured drag threshold emits DRAG_BEGIN and starts the
 * native selection rectangle at the hold point; a stationary release becomes
 * a smart order (ordinary unit) or attack-move (terrain), not a selection
 * click.  A non-unit decoration stays on the smart-order leg.
 *
 * Every remaining case keeps the native press-at-BEGIN behavior.  MOVE/END
 * reuse the native pointer state machine so a rapid gesture gets the same
 * queued-release handling as a HUD click.
 */

/* True when the point is inside a published HUD rectangle.  These are the
 * same snapshots the controls layer uses for its route priority; no
 * frame-registry scan or DFS is involved.  Hero must be part of this list:
 * controls claims it before the field rectangle, and a tap that starts in
 * the field can release over the hero bar on short surfaces.  The peon icon
 * is the complementary case: its top edge overlaps the field rectangle, so
 * without this entry the field deferral turns its native click into a world
 * order whenever the press lands on the overlapping part. */
int dt_field_hud_contains(float x, float y)
{
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    if (wc3_hle_direct_touch_minimap_input_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_beacon_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_portrait_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_command_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_inventory_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_grid_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_hero_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    /* The idle-worker icon sits inside the battlefield rectangle and has no
     * guest pointer handler of its own.  It has its own controls gate and
     * native CPeonBar owner, so a field tap here must be rejected like any
     * other HUD point. */
    if (wc3_hle_direct_touch_peon_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    return 0;
}

static int dt_is_field_drag_kind(uint32_t kind)
{
    return kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN ||
           kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE ||
           kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN;
}

static int dt_is_field_drag_end(uint32_t kind)
{
    return kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END;
}

/* Pure motion never changes the game's input mode, so re-running the exact
 * readiness check (three guest dispatches) after every MOVE is wasted work.
 * Everything else - taps, button presses/releases, cancellations and the
 * portrait follow - can post a native click or change the mode and keeps the
 * old, unconditional re-check. */
static int dt_event_can_change_mode(uint32_t kind)
{
    switch (kind) {
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
    case WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE:
    case WC3_DIRECT_TOUCH_FIELD_HOVER:
    case WC3_DIRECT_TOUCH_FOLLOW_START:
        return 0;
    default:
        return 1;
    }
}

/* Post one native press (optionally with its release) through the universal
 * hot-control barrier.  The barrier orders the press behind the idle hover
 * pass; it does not add a LEFT UP release, because a release at the new
 * cursor position would consume the menu click before DOWN is seen.  The HLE
 * posts the move in both paths, so callers must not post a separate move for
 * the press itself. */
static void dt_press_native(float x, float y, int button, int release)
{
    /* A new press supersedes an armed camera start, as the native DOWN path
     * always did.  The hot-control barrier itself is owned by the HLE: no
     * caller here can decide to bypass it. */
    (void)hle_android_mouse_cancel_pending_camera();
    hle_android_mouse_press(x, y, button, release);
}

/*
 * A semantic gesture can be recognized just as the game enters targeting or
 * placement.  The controls layer decided FIELD on DOWN, so the event arrives
 * as TAP/LONG_PRESS, but the native UI now owns the click.  Replay it as a
 * native click instead of dropping the user's target selection.
 */
void dt_native_click(const Wc3DirectTouchEvent *ev)
{
    /* The caller already resolved the route and decided that the game owns
     * this click.  Do not let the raw field deferral re-queue it as a tap:
     * that would replay a target confirmation through the select path. */
    if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_ONLY)) {
        /* Another owner still holds the left button.  Posting only this
         * click's UP would release that owner's press; dropping the click is
         * the safe outcome because the target mode is already changing. */
        dt_trace("native-click-busy", dt_bits(ev->x), dt_bits(ev->y));
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("native-click-down", dt_bits(ev->x),
                                    dt_bits(ev->y));
#endif
    /* Already validated by the resolver: restore HEAD's immediate replay so
     * the placement loop sees the confirmation in this pump. */
    hle_android_mouse_press_replay(ev->x, ev->y, 0);
    dt_native_replay_done();
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("native-click-up", g_native_down, 0);
#endif
}

/*
 * A touch-originated native click (field unit selection or a late-resolved
 * native UI release) enters the universal gateway.  The DOWN is armed at the
 * release point; the gateway publishes it after the idle hover pass, and the
 * service posts this UP one pump later.  The old immediate replay hit-tested
 * the stale hot control, so the first tap only highlighted the previously
 * hovered button or selected nothing in the world.
 *
 * `modal_fallback` is 1 only for a late-resolved native UI click whose guest
 * loop may stop polling GetCursorPos (the pause menu).  A field selection
 * must keep it 0 and wait for the real idle pass: forcing its DOWN from the
 * message-pump boundary is the first-world-tap regression.  Main guest thread
 * only.
 */
static void dt_native_press_deferred(const Wc3DirectTouchEvent *ev,
                                     int modal_fallback)
{
    if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_OR_UP)) {
        dt_trace("native-press-deferred-busy", dt_bits(ev->x),
                 dt_bits(ev->y));
        return;
    }
    dt_native_begin(ev->x, ev->y);
    g_native_up_pending = 1;
    g_native_up_wait = 0;
    g_native_up_modal = modal_fallback;
    dt_trace("native-press-deferred", dt_bits(ev->x), dt_bits(ev->y));
}

/* A field contact was held only until this release so it could be classified
 * as a tap.  Resolve it now with the exact route and the live world:
 *
 *   FIELD      semantic select/order (the reason direct touch exists)
 *   target     validated target/placement confirmation, immediate replay
 *   native UI  ordinary menu/HUD click through the idle gateway
 *   loading    the separate map-load replay, not a panel tap
 *   no UI      explicit drop
 *
 * There is no "keep waiting for the next tap" outcome: the user's contact is
 * always consumed exactly once on its own release. */
static void dt_field_release_tap(CPU *c, const DtContext *ctx,
                                 Wc3DirectTouchRoute route, int pause_menu,
                                 const Wc3DirectTouchEvent *ev,
                                 uint32_t width, uint32_t height)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("field-release-enter", dt_bits(ev->x),
                                    dt_bits(ev->y));
#endif
    const int ui_present = dt_ui_present(NULL);
    /* A closed click gate during a target/transient mode is not a map-load
     * deferral.  The game is in control (route NATIVE); the release must be a
     * native click, not a replay queued until select mode returns. */
    const int should_defer =
        route != WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
        dt_field_click_should_defer(ev->x, ev->y);
    const uint32_t outcome =
        (uint32_t)wc3_dt_field_release(route == WC3_DIRECT_TOUCH_ROUTE_FIELD,
                                       should_defer, ui_present);
    /* Only a live target/placement mode may bypass the idle gateway.  A
     * menu, loading screen or stale target word on a LEGACY route is an
     * ordinary native UI click and must wait for the hover pass. */
    const int native_replay =
        wc3_dt_native_release_replay(
            route, dt_field_target_tap_ready(c, ev->x, ev->y, pause_menu));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("field-release-route", (uint32_t)route,
                                    (outcome << 8) |
                                    ((uint32_t)ui_present << 16) |
                                    (uint32_t)should_defer << 24);
    wc3_hle_direct_touch_probe_mark("field-release-native-mode",
                                    (uint32_t)native_replay, 0);
#endif
    switch (outcome) {
    case WC3_DT_FIELD_RELEASE_SEMANTIC: {
        Wc3DirectTouchEvent tap = *ev;
        tap.kind = WC3_DIRECT_TOUCH_TAP;
        tap.route = WC3_DIRECT_TOUCH_ROUTE_FIELD;
        dt_tap(c, ctx, &tap, width, height);
        dt_trace("field-tap-release", dt_bits(ev->x), dt_bits(ev->y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-semantic",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    }
    case WC3_DT_FIELD_RELEASE_DEFER:
        dt_field_click_queue(ev);
        dt_trace("field-tap-load-queue", dt_bits(ev->x), dt_bits(ev->y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-defer",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    case WC3_DT_FIELD_RELEASE_NATIVE:
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-native-pre",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        /* Native target confirmation is not dt_tap(): it must not be blocked
         * by dt_paused().  An open pause menu still owns the click and uses
         * the gateway; `native_replay` already excludes it.  A live target
         * click is queued for one frame so the placement preview catches up
         * with the release hover before the mode resolves the click. */
        if (native_replay && !pause_menu) {
            dt_field_target_click_queue(ev);
            dt_trace("field-tap-release-native-queue", dt_bits(ev->x),
                     dt_bits(ev->y));
        } else {
            if (native_replay) dt_trace("field-release-paused", 0, 0);
            /* A native UI release may sit in a modal menu loop that does not
             * poll GetCursorPos; keep the pump fallback for it. */
            dt_native_press_deferred(ev, 1);
            dt_trace("field-tap-release-deferred", dt_bits(ev->x),
                     dt_bits(ev->y));
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-native-post",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    case WC3_DT_FIELD_RELEASE_DROP:
    default:
        dt_trace("field-tap-release-drop", dt_bits(ev->x), dt_bits(ev->y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-drop",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    }
}

int dt_field_contains(float nx, float ny)
{
    return wc3_dt_rect_contains_inclusive(nx, ny, WC3_DT_FIELD_LEFT,
                                          WC3_DT_FIELD_TOP,
                                          WC3_DT_FIELD_RIGHT,
                                          WC3_DT_FIELD_BOTTOM);
}

/* Replay a native left click from a guest-thread modal path.  Use this only
 * for an already-resolved target/placement confirmation: the modal loop may
 * never call GetCursorPos, so the idle gateway slot cannot publish it.  A
 * touch-originated field selection must use dt_native_press_deferred(ev, 0)
 * so its DOWN is hit-tested only after the idle hover pass refreshed hot
 * control. */
void dt_native_left_click(float x, float y)
{
    hle_android_mouse_press_replay(x, y, 0);
    dt_native_replay_done();
}

/* Follow the contact with the native cursor during a drag.  The inventory
 * move mode keeps the taken item under the cursor, so every drag move needs
 * the same WM_MOUSEMOVE the ordinary native path posts.  This must never
 * touch the button state: the taking and confirming clicks are complete
 * clicks of their own. */
void dt_native_move(float x, float y)
{
    hle_android_mouse_move(x, y);
}

/* Replay a deferred field tap.  A map-load tap waits for the exact service
 * route FIELD; the semantic path gives a selected unit a smart order rather
 * than the left-click selection a native replay would do.  A live target
 * click waits for the guest to build its mode, then replays natively;
 * revalidation cancels a stale click when a new gesture or an open pause menu
 * takes over. */
static void dt_field_click_tick(CPU *c, uint32_t width, uint32_t height)
{
    if (!g_field_click_pending) return;
    /* The replay decides select vs. target from the live mode.  Do not read
     * that mode while an earlier native click is still waiting in the Win32
     * queue; the mode belongs to the previous state until it is applied. */
    if (hle_android_native_button_pending()) return;

    /* A newer command-starting input supersedes the deferred click.  This is
     * the cheap early check; the authoritative check happens inside
     * hle_android_mouse_click_if_epoch() under g_uq_lock.  Win32 input
     * advances the epoch under that lock; direct-touch input bumps it
     * atomically before queueing, and a click that passes this check before
     * the bump is applied by the service barrier ahead of the queued event. */
    if (hle_android_input_epoch() != g_field_click_input_epoch) {
        dt_trace("field-click-superseded",
                 dt_bits(g_field_click_event.x),
                 dt_bits(g_field_click_event.y));
        g_field_click_pending = 0;
        return;
    }

    const uint64_t now = dt_now_ms();
    /* A live target/placement click needs a guest update before the click.
     * The mode builds its target/placement preview from the hover on that
     * update; posting the click in the release pump made the first contact
     * resolve against the stale mode, so the user had to tap twice.
     * Revalidate the mode here: a new gesture, a pause menu, a context loss or
     * a mode exit cancels the queued click. */
    if (g_field_click_native) {
        if (g_field_click_ready_ms && now && now < g_field_click_ready_ms)
            return;
        /* Let an already queued contact resolve first.  A new gesture cancels
         * the click in the event loop; a continuation (move/end) is harmless
         * and the click posts on the next pump.  This closes the window where
         * a contact arrived after the release but before this tick, with the
         * event loop not having reached it yet. */
        if (wc3_direct_touch_pending() != 0) {
            dt_trace("field-target-click-wait-queue",
                     wc3_direct_touch_pending(), 0);
            return;
        }
        const int pause_menu = dt_pause_menu_active();
        if (pause_menu || !dt_field_load_context_alive()) {
            dt_trace("field-target-click-cancel",
                     dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
        if (!dt_field_target_tap_ready(c, g_field_click_event.x,
                                       g_field_click_event.y, pause_menu)) {
            /* Target/placement was already live before the gesture, so a
             * missing mode means the context changed and the click must be
             * dropped. */
            dt_trace("field-target-click-cancel",
                     dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
        if (g_native_down) {
            /* Another direct-touch gesture owns the left button.  Posting only
             * this click's UP would release that gesture's press. */
            dt_trace("native-click-busy", dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("native-click-down",
                                        dt_bits(g_field_click_event.x),
                                        dt_bits(g_field_click_event.y));
#endif
        if (!hle_android_mouse_click_if_epoch(g_field_click_event.x,
                                              g_field_click_event.y, 0,
                                              g_field_click_input_epoch)) {
            /* The mode was live when read, but a new input won the queue lock
             * before the click was posted.  The input owns the next command;
             * drop this click instead of confirming a target for it. */
            dt_trace("field-click-superseded-race",
                     dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
        dt_native_replay_done();
        dt_trace("field-target-click-deferred",
                 dt_bits(g_field_click_event.x),
                 dt_bits(g_field_click_event.y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("native-click-up", 0, 0);
#endif
        g_field_click_pending = 0;
        return;
    }

    /* The held map-load tap belongs to the context that deferred it.  A pause
     * menu, a return to the main menu or a map teardown destroys that
     * context; waiting is only for a load/fade-in that keeps it. */
    if (dt_pause_menu_active() || !dt_field_load_context_alive()) {
        dt_trace("field-tap-context-cancel",
                 dt_bits(g_field_click_event.x),
                 dt_bits(g_field_click_event.y));
        g_field_click_pending = 0;
        return;
    }

    /* A held tap happened before any gesture still waiting in the queue.
     * Replay it first: draining the new gesture first would cancel the held
     * tap and lose the first contact after a map load. */
    if (wc3_direct_touch_pending() != 0) {
        dt_trace("field-replay-before-queue", wc3_direct_touch_pending(), 0);
    }

    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    if (dt_ready_route(c, &ctx) != WC3_DIRECT_TOUCH_ROUTE_FIELD) return;

#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* The held map-load tap is a contact of its own even though its DOWN/UP
     * were drained while the world was not ready.  Start the map trace here
     * so the replay's native click and queue entries are captured too. */
    dt_map_note_contact("replay", WC3_DIRECT_TOUCH_TAP, 0,
                        g_field_click_event.x, g_field_click_event.y,
                        WC3_DIRECT_TOUCH_ROUTE_FIELD,
                        WC3_DIRECT_TOUCH_ROUTE_FIELD);
    wc3_hle_direct_touch_probe_mark("field-replay-pre",
                                    dt_bits(g_field_click_event.x),
                                    dt_bits(g_field_click_event.y));
#endif
    dt_tap(c, &ctx, &g_field_click_event, width, height);
    dt_trace("field-tap-replay", dt_bits(g_field_click_event.x),
             dt_bits(g_field_click_event.y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_map_contact_open = 0;
#endif
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("field-replay-post",
                                    dt_bits(g_field_click_event.x),
                                    dt_bits(g_field_click_event.y));
#endif
    g_field_click_pending = 0;
}

/* Replay a native right click.  The inventory uses it to enter move mode; the
 * command card uses it to toggle autocast.  The pending flag is shared because
 * both paths drive the same physical button. */
void dt_native_right_click(float x, float y)
{
    dt_log("native right click x=%.4f y=%.4f pending=%d down=%d",
           x, y, g_native_release.right, hle_android_mouse_is_down(2));
    if (g_native_release.right && !hle_android_mouse_is_down(2)) {
        g_native_release.right = 0;
    }
    hle_android_mouse_press_replay(x, y, 2);
    g_native_release.right = 1;
}

/* One named reset policy per transition.  The order below matches the
 * previous inline sequences; in particular dt_field_reset() may post a native
 * release, so it must run before dt_native_release() clears the bookkeeping. */
static void dt_state_reset(DtResetPolicy policy, CPU *c)
{
    switch (policy) {
    case DT_RESET_FULL:
        dt_scratch_invalidate();
        dt_grid_reset();
        dt_hero_reset();
        dt_inventory_reset();
        dt_command_reset();
        dt_command_target_reset();
        dt_field_reset(c);
        dt_camera_pan_reset();
        /* The map/UI may be recycled; stop a release glide but do not write a
         * stale camera value during teardown. */
        dt_camera_scroll_cancel_glide(c, 0);
        dt_camera_scroll_reset();
        dt_camera_scroll_forget_pinch_height();
        dt_field_click_reset();
        dt_native_release();
        dt_portrait_release(c);
        wc3_direct_touch_clear();
        break;
    case DT_RESET_PAUSE:
        /* The pause transition can clear the UI camera link below, so finish
         * the gesture and stop any release glide while the captured camera is
         * still live.  A glide that outlived its gesture is snapped home. */
        dt_camera_scroll_finish(c, 0);
        dt_grid_reset();
        dt_hero_reset();
        dt_inventory_reset();
        dt_command_reset();
        dt_command_target_reset();
        dt_field_reset(c);
        dt_camera_pan_reset();
        /* A minimap drag is a cursor-free follow.  It must end with the game
         * gesture: keeping it alive would let its recycled pointer id claim
         * the first menu or world contact and apply a stale camera point. */
        dt_minimap_native_pause();
        /* A field release may have armed its DOWN but not yet reached the
         * idle hover pass.  The pause entry supersedes that gesture; cancel
         * it before it can be forced into the menu or block the next tap. */
        if (g_native_up_pending) {
            dt_native_abort();
            g_native_up_pending = 0;
            g_native_up_wait = 0;
            g_native_up_modal = 0;
        }
        /* A field drag may already have published its native DOWN.  Release
         * the press before the defer state is cleared, otherwise the guest
         * keeps the left button down and the first menu tap is read as a
         * second press. */
        if (g_field_defer_active && g_field_defer_down_posted) {
            dt_native_abort();
        }
        dt_field_click_reset();
        dt_beacon_cancel();
        dt_portrait_request_release_if_active();
        break;
    case DT_RESET_STALE:
        dt_grid_reset();
        dt_hero_reset();
        dt_inventory_reset();
        dt_command_reset();
        dt_command_target_reset();
        dt_field_click_reset();
        dt_native_release();
        break;
    }
}

/* The command-card pump tick still owns the field-click replay order: the
 * field tap is resolved first, then the command unit's pending-confirmation
 * and long-press state machine runs.  The command unit owns its own state. */
static void dt_command_tick(CPU *c, uint32_t width, uint32_t height)
{
    dt_field_click_tick(c, width, height);
    dt_command_gesture_tick(c, width, height);
}

static void dt_dispatch(CPU *c, const DtContext *ctx,
                        Wc3DirectTouchRoute route, int pause_menu,
                        const Wc3DirectTouchEvent *ev,
                        uint32_t width, uint32_t height)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("dispatch kind=%s(%u) ptr=%u n=%.4f,%.4f route=%s",
           dt_kind_name(ev->kind), ev->kind, ev->pointer_id,
           ev->x, ev->y, dt_route_name(ev->route));
    /* The probe dumps the guest's own ring for every discrete event.  Moves
     * only get a light line: a drag can produce dozens, and none of them
     * posts a native message by itself. */
    if (wc3_hle_direct_touch_probe_active()) {
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE ||
            ev->kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE ||
            ev->kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE) {
            wc3_hle_direct_touch_tracef(
                "probe dispatch-move kind=%u ptr=%u n=%08X,%08X route=%u",
                ev->kind, ev->pointer_id, dt_bits(ev->x), dt_bits(ev->y),
                (uint32_t)ev->route);
        } else {
            wc3_hle_direct_touch_probe_mark("dispatch", ev->kind,
                                            ev->pointer_id);
        }
    }
#endif
    /* A camera gesture never owns the mouse and never enters the target-mode
     * gesture path: the action finger may be targeting at the same time. */
    if (ev->owner_role == WC3_DT_OWNER_CAMERA_SCROLL) {
        switch (ev->kind) {
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
            /* A camera owns the world now.  Do not leave a pending field
             * click or a beacon press armed underneath the two-finger
             * gesture; either could fire on release.  Disarm even if the
             * begin is rejected, because the recognizer has already consumed
             * both FIELD contacts and will not turn them into a tap. */
            g_beacon.armed = 0;
            dt_field_click_cancel_camera(ev);
            (void)dt_camera_scroll_begin(c, ctx, ev, width, height);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
            dt_camera_scroll_move(c, ctx, ev, width, height);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_END:
            dt_camera_scroll_end(ev);
            break;
        default:
            dt_trace("camera-scroll-role-unexpected", ev->kind,
                     ev->pointer_id);
            break;
        }
        return;
    }
    if (ev->owner_role == WC3_DT_OWNER_CAMERA) {
        switch (ev->kind) {
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
            g_beacon.armed = 0;
            (void)dt_camera_pan_begin(c, ctx, ev, width, height);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
            dt_camera_pan_move(ev);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_END:
            dt_camera_pan_end(c, ev);
            break;
        default:
            dt_trace("camera-role-unexpected", ev->kind, ev->pointer_id);
            break;
        }
        return;
    }
    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_KEY_SIGNAL:
        /* A D-pad arrow is a direct binding signal, not a touch gesture and
         * not a keyboard message.  It works in every route, including menus. */
        dt_key_signal(c, ev->pointer_id, ev->route ? 1u : 0u);
        break;
    case WC3_DIRECT_TOUCH_GROUP_SIGNAL:
        dt_group_signal(c, ev->pointer_id, ev->route);
        break;
    case WC3_DIRECT_TOUCH_TAP: {
        /* The controls gate normally routes a press on the signal button to
         * NATIVE raw phases.  If the gate missed the frame (stale or empty
         * snapshot), the field recognizer can still deliver the tap here;
         * arm instead of turning a HUD press into a battlefield order. */
        float bl = 0.0f;
        float bt = 0.0f;
        float br = 0.0f;
        float bb = 0.0f;
        const int on_button =
            dt_beacon_signal_rect(width, height, &bl, &bt, &br, &bb) &&
            wc3_dt_rect_contains_inclusive(ev->x, ev->y, bl, bt, br, bb);
        if (on_button) {
            g_beacon.armed = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
            wc3_hle_direct_touch_probe_begin("beacon-tap-arm", dt_bits(ev->x),
                                             dt_bits(ev->y));
#endif
            dt_trace("beacon-tap-arm", dt_bits(ev->x), dt_bits(ev->y));
            break;
        }
        if (g_beacon.armed && ev->route != WC3_DIRECT_TOUCH_ROUTE_PORTRAIT &&
            ev->route != WC3_DIRECT_TOUCH_ROUTE_MINIMAP) {
            /* A signal-button tap armed the next battlefield tap.  This is
             * the fallback for a button that the controls layer classified as
             * FIELD; the raw gesture path above normally handles it.  A tap
             * that lands on the minimap still uses the minimap mapping even
             * if the controls gate missed the frame. */
            g_beacon.armed = 0;
            float ml = 0.0f;
            float mt = 0.0f;
            float mr = 0.0f;
            float mb = 0.0f;
            const int on_minimap =
                wc3_hle_direct_touch_minimap_rect(&ml, &mt, &mr, &mb) &&
                wc3_dt_rect_contains_inclusive(ev->x, ev->y, ml, mt, mr,
                                               mb);
            const int on_field = dt_field_contains(ev->x, ev->y);
            int placed = 0;
            if (on_minimap) {
                placed = dt_beacon_place_minimap(c, ev->x, ev->y,
                                                 width, height);
            } else if (on_field) {
                placed = dt_beacon_place_field(c, ctx, ev->x, ev->y,
                                               width, height);
            }
            if (placed) {
                dt_trace(on_minimap ? "beacon-tap-minimap"
                                    : "beacon-tap-field",
                         dt_bits(ev->x), dt_bits(ev->y));
                break;
            }
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            dt_portrait_tap(c, ctx);
        } else {
            dt_tap(c, ctx, ev, width, height);
        }
        break;
    }
    case WC3_DIRECT_TOUCH_LONG_PRESS:
        g_beacon.armed = 0;
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            /* Compatibility for an event queued by an older build.  The
             * current recognizer starts the portrait follow on DOWN. */
            dt_portrait_follow_start(c, ctx);
        } else {
            /* Reserved.  The current field long press is a native
             * left-button press expressed as FIELD_SELECT_BEGIN; do not run
             * the old semantic pick/select action. */
            dt_trace("long-press-ignored", dt_bits(ev->x), dt_bits(ev->y));
        }
        break;
    case WC3_DIRECT_TOUCH_FOLLOW_START:
        g_beacon.armed = 0;
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            dt_portrait_follow_start(c, ctx);
        }
        break;
    case WC3_DIRECT_TOUCH_HOLD_RELEASE:
        dt_portrait_release(c);
        break;
    /* Legacy camera events (role 0) from an older producer: keep them as a
     * cursor-free pan rather than reviving the removed middle-button path. */
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
        g_beacon.armed = 0;
        (void)dt_camera_pan_begin(c, ctx, ev, width, height);
        break;
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
        dt_camera_pan_move(ev);
        break;
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_END:
        dt_camera_pan_end(c, ev);
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN:
        g_beacon.armed = 0;
        if (dt_field_target_active(c, ctx)) {
            dt_field_target_gesture_begin(ev);
        } else {
            dt_field_select_begin(c, ctx, ev, width, height);
        }
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN:
        g_beacon.armed = 0;
        if (!dt_field_target_gesture_active()) {
            dt_field_select_drag_begin(c, ctx, ev);
        }
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE:
        if (dt_field_target_gesture_active()) {
            dt_field_target_gesture_move(ev);
        } else {
            dt_field_select_move(ev);
        }
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_END:
        if (dt_field_target_gesture_active()) {
            dt_field_target_gesture_end(ev);
        } else {
            dt_field_select_end(c, ctx, ev, width, height);
        }
        break;
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
    case WC3_DIRECT_TOUCH_POINTER_UP:
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        /* A minimap drag lives exactly one contact.  Android recycles pointer
         * ids, so a DOWN for the tracked id proves the previous contact ended
         * even when its release was lost.  Close it before the pause menu,
         * the beacon or any HUD handler can classify the new contact. */
        dt_minimap_note_down(ev);
        if (g_pause_menu_active) {
            /* Pause menu: the same raw native pointer path as the main menu.
             * No game subgesture (beacon, command card, inventory, grid,
             * minimap backstop or field tap resolver) may claim the contact.
             * dt_native_pointer() posts the DOWN/MOVE/UP phases through the
             * universal gateway exactly like a main-menu click. */
            dt_native_pointer(c, ev);
            dt_log("consumed=native-menu ptr=%u", ev->pointer_id);
            break;
        }
        if (dt_beacon_pointer(c, ctx, ev, width, height)) {
            /* A beacon gesture owns this world touch. */
            dt_log("consumed=beacon ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_MINIMAP) {
            /* The controls layer marked this contact as minimap-owned for its
             * whole lifetime.  It is one camera follow from DOWN to UP, not a
             * tap and not a native click, so no tap/drag classification and
             * no HUD handler may take it.  Resolving it here also keeps a
             * clamped panel phase from leaking into the field, the command
             * card or the field tap deferral. */
            dt_minimap_native_pointer(c, ev, width, height);
            dt_log("consumed=minimap ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_UP &&
            g_field_defer_active &&
            ev->pointer_id == g_field_defer_pointer &&
            (!g_field_defer_moved ||
             g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET)) {
            /* Every raw field press is held only until this release so it
             * can be classified once, by the live route.  A target gesture
             * follows the cursor and is resolved on release even when the
             * finger moved.  The total resolver decides between semantic
             * tap, map-load replay, native click and explicit drop; this
             * path never queues a live select-mode tap. */
            dt_trace(g_field_defer_release_trace[g_field_defer_kind],
                     dt_bits(ev->x), dt_bits(ev->y));
            dt_field_release_tap(c, ctx, route, pause_menu, ev, width,
                                 height);
            dt_log("consumed=field-tap ptr=%u", ev->pointer_id);
            dt_field_defer_reset();
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_command_pointer(c, ev, width, height)) {
            dt_log("consumed=command ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_inventory_pointer(ev, width, height)) {
            dt_log("consumed=inventory ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_grid_pointer(c, ev, width, height)) {
            dt_log("consumed=grid ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_hero_pointer(c, ev, width, height)) {
            dt_log("consumed=hero ptr=%u", ev->pointer_id);
            break;
        }
        /* A native press outside the battlefield is HUD/menu input.  A press
         * that landed in the minimap panel while the controls snapshot was
         * stale is claimed by the rectangle backstop; everything else is
         * posted as a normal native click.  Minimap-routed contacts were
         * already resolved above. */
        dt_minimap_native_pointer(c, ev, width, height);
        dt_log("consumed=native ptr=%u", ev->pointer_id);
        break;
    default:
        dt_trace("unknown-kind", ev->kind, ev->pointer_id);
        break;
    }
}

static void dt_request_main_thread_wake(void *user)
{
    (void)user;
    wc3_android_request_direct_touch();
}

void wc3_hle_direct_touch_start(void)
{
    g_main_thread = pthread_self();
    g_main_thread_valid = 1;
    dt_scratch_reset();
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    dt_portrait_clear_release_request();
    dt_grid_reset();
    dt_hero_reset();
    dt_inventory_reset();
    dt_command_reset();
    dt_command_target_reset();
    dt_field_reset(NULL);
    dt_camera_pan_reset();
    dt_camera_scroll_cancel_glide(NULL, 0);
    dt_camera_scroll_reset();
    dt_field_click_reset();
    dt_native_release();
    dt_snapshot_clear_all();
    dt_publish_route(WC3_DIRECT_TOUCH_ROUTE_LEGACY);
    dt_portrait_follow_forget();
    g_last_ui = 0;
    g_last_world = 0;
    wc3_direct_touch_clear();
    wc3_direct_touch_set_wake(dt_request_main_thread_wake, NULL);
}

void wc3_hle_direct_touch_enqueue(const Wc3DirectTouchEvent *event, void *user)
{
    (void)user;
    if (!event) return;
    /* Advance the input epoch before publishing the event.  The bump is
     * lock-free and precedes the direct-touch push; a deferred click that
     * checked the old epoch under g_uq_lock linearizes before this input,
     * and the service's applied-input barrier applies that click before it
     * resolves the queued direct event.  No lock is nested across the two
     * queues. */
    if (wc3_dt_event_bumps_input_epoch(event->kind))
        hle_android_input_epoch_bump();
    const int pushed = wc3_direct_touch_push(event);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (!pushed) {
        dt_log("enqueue DROP kind=%s(%u) ptr=%u n=%.4f,%.4f route=%s",
               dt_kind_name(event->kind), event->kind, event->pointer_id,
               event->x, event->y, dt_route_name(event->route));
    }
#else
    (void)pushed;
#endif
}

void wc3_hle_direct_touch_reset(void)
{
    dt_scratch_invalidate();
    dt_portrait_request_release();
    dt_grid_reset();
    dt_inventory_reset();
    dt_command_reset();
    dt_command_target_reset();
    dt_field_reset(NULL);
    dt_camera_pan_reset();
    dt_camera_scroll_cancel_glide(NULL, 0);
    dt_camera_scroll_reset();
    dt_field_click_reset();
    dt_native_release();
    dt_snapshot_clear_all();
    dt_publish_route(WC3_DIRECT_TOUCH_ROUTE_LEGACY);
    dt_portrait_follow_forget();
    g_pause_menu_active = 0;
    wc3_direct_touch_clear();
}

int wc3_hle_direct_touch_route(void)
{
    return __atomic_load_n(&g_route, __ATOMIC_ACQUIRE);
}

int wc3_hle_direct_touch_can_service(void)
{
    if (!g_main_thread_valid) return 0;
    if (!pthread_equal(pthread_self(), g_main_thread)) return 0;
    return !__atomic_load_n(&g_busy, __ATOMIC_ACQUIRE);
}

/* A new touch supersedes a still-waiting command confirmation from the drag
 * release: the user has moved on to another explicit action.  A pending
 * confirmation is only valid while the game arms its target mode on the next
 * pump; any new gesture must win.  Moves and releases belong to the gesture
 * that is already running and do not cancel it. */
static int dt_event_starts_new_gesture(uint32_t kind)
{
    switch (kind) {
    case WC3_DIRECT_TOUCH_TAP:
    case WC3_DIRECT_TOUCH_LONG_PRESS:
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
    case WC3_DIRECT_TOUCH_FOLLOW_START:
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
    case WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN:
    case WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN:
    case WC3_DIRECT_TOUCH_FIELD_HOVER:
        return 1;
    default:
        return 0;
    }
}

void wc3_hle_direct_touch_service(CPU *c, uint32_t width, uint32_t height)
{
    if (!c || !wc3_hle_direct_touch_can_service()) return;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++dt_c6_pumps;
    if ((dt_c6_pumps & 255ull) == 0ull) dt_c6_dump();
#endif
    g_service_surface_width = width > 0 ? width : 1;
    g_service_surface_height = height > 0 ? height : 1;
    dt_scratch_reset();
    /* Detect the pause entry edge before the deferred-press branch below.
     * That branch returns while a field DOWN waits for its idle hover pass,
     * so a pause sync after it would never see the menu open and could leave
     * the armed press stuck or force it into the first menu tap. */
    int pause_menu = dt_pause_menu_sync();
    /* A modal guest loop (building placement) may never poll GetCursorPos, so
     * the gateway's normal flush point does not run.  Flush any armed+ready
     * press here first: otherwise the pending button would keep the input
     * barrier closed and the whole direct-touch service would stall.  Return
     * after a fallback flush so this pump does not also dispatch the matching
     * UP — the guest needs one pump between DOWN and UP to activate a button. */
    if (hle_android_mouse_flush_pending_ready()) return;
    /* A late-resolved native UI click armed its DOWN at release time.  It
     * follows the same idle hover pass as a normal press; this state only
     * supplies the matching UP after the DOWN has been published.  The first
     * service call after arming gives the guest the idle pass.  Only when
     * g_native_up_modal is set (pause menu) may a modal loop with no
     * GetCursorPos pass force the DOWN here.  A field selection never takes
     * this fallback: the idle pass is the whole point of the gateway, and
     * forcing the first field press hit-tests a stale hot control.  Either
     * way the guest sees DOWN and UP in separate pumps. */
    if (g_native_up_pending) {
        if (hle_android_mouse_press_pending()) {
            if (g_native_up_modal && g_native_up_wait++ > 0) {
                hle_android_mouse_flush_pending_down();
                dt_trace("native-up-fallback",
                         (uint32_t)g_native_up_wait, 0);
            }
            return;
        }
        /* The armed press is gone: the DOWN was published or cancelled.
         * Post the UP only while the logical button is still held; a cancel
         * path clears g_native_down and this state together. */
        if (g_native_down && hle_android_mouse_is_down(0)) {
            dt_native_end();
        } else {
            g_native_down = 0;
        }
        g_native_up_pending = 0;
        g_native_up_wait = 0;
        g_native_up_modal = 0;
        dt_trace("native-up-deferred", 0, 0);
        return;
    }
    /* The command-card long press has no semantic event: the recognizer emits
     * only raw phases on the NATIVE route.  Time it at the pump boundary so
     * the right-click autocast toggle fires while the finger is still down.
     * Never tick while touch events are still queued: those events are older
     * than this pass and each one is timed by its own stub, so applying them
     * first is what lets a swipe that crossed the slop before the deadline
     * commit the command instead of losing the race to a slow pump. */
    if (wc3_direct_touch_pending() == 0) {
        dt_command_tick(c, width, height);
    }
    dt_portrait_service_release(c);
    /* Applied-input barrier.  A command-card click selects the command and
     * may change CGameUI's input mode.  The change exists only after the
     * guest wndproc has dispatched that click, so classifying a world release
     * before then reads the previous mode.  Leave the direct events in the
     * SPSC queue and let the Win32 pump apply the queued button messages
     * first; the next service call sees the new mode and the same contact is
     * resolved once, on its own release. */
    if (wc3_direct_touch_pending() != 0 &&
        hle_android_native_button_pending()) {
        dt_trace("input-barrier", wc3_direct_touch_pending(), 0);
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Sample the post-tap selection even when the direct-event queue is
     * empty: the guest applies a native click on its own input pump.  Do not
     * call guest code while an earlier native button is still queued. */
    if (!hle_android_native_button_pending()) {
        dt_map_audit_tick(NULL, 0);
    }
#endif
    if (wc3_direct_touch_pending() == 0) {
        dt_sync_idle_context(width, height);
        return;
    }

    __atomic_store_n(&g_busy, 1, __ATOMIC_RELEASE);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* An active pump already dispatches guest messages; sample the audit
     * here instead of from the idle pass, where guest calls were an isolated
     * cost on every empty queue. */
    if (!hle_android_native_button_pending())
        dt_map_audit_tick(c, 1);
#endif

    /* Pointer-only markers: dt_context() fails in menus and loading screens,
     * but a native menu click must still be serviced.  Keep the last non-zero
     * UI/world pointers; only a real replacement is a map transition. */
    uint32_t cur_ui = 0;
    uint32_t cur_world = 0;
    int ui_global_ok = 0;
    int ui_window_ok = 0;
    if (dt_guest_readable(DT_UI_GLOBAL, 4)) {
        ui_global_ok = 1;
        cur_ui = wc3_rd32g(DT_UI_GLOBAL);
        if (cur_ui && dt_guest_readable(cur_ui, DT_UI_WORLD_FRAME + 4u)) {
            ui_window_ok = 1;
            cur_world = wc3_rd32g(cur_ui + DT_UI_WORLD_FRAME);
        }
        if (!cur_world) cur_world = dt_world_global_fallback();
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    const int new_world = cur_world && cur_world != g_last_world;
#endif
    const int context_changed =
        (g_last_ui && cur_ui && g_last_ui != cur_ui) ||
        (g_last_world && cur_world && g_last_world != cur_world);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Arm the map-start trace as soon as a live world exists, before the
     * first touch.  A missing UI/world is a menu or loading transition; the
     * next world is a new map even when the allocator reuses its address. */
    if (!cur_ui || !cur_world) {
        dt_map_probe_clear();
    } else if (new_world || context_changed) {
        dt_map_probe_arm(cur_ui, cur_world,
                         context_changed ? "context" : "world", 1);
    } else {
        dt_map_probe_arm(cur_ui, cur_world, "service", 0);
    }
#endif
    if (cur_ui) g_last_ui = cur_ui;
    if (cur_world) g_last_world = cur_world;

    /* The portrait, minimap, beacon and command-card frames can change with
     * a selection or a UI transition; publish them before resolving the
     * batch so the next touch sees the new UI. */
    dt_snapshot_all(cur_ui, width, height);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++dt_c6_snaps;
    dt_trace_snapshots("service");
#endif

    if (context_changed) {
        /* Queued semantic events belong to the previous map.  Native events
         * are cleared too so a stale DOWN cannot leak a held button into the
         * new UI; the age bound below is the backstop when the pointers were
         * reused. */
        dt_trace("context-change", g_last_ui, g_last_world);
        dt_state_reset(DT_RESET_FULL, c);
    }

    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    /* One exact readiness check and one physical snapshot per pump boundary.
     * Both are cached below and refreshed only when an event can change the
     * mode or the context; pure motion then costs neither guest dispatches
     * nor an atomic route store. */
    Wc3DirectTouchRoute route;
    Wc3DirectTouchRoute physical;
    if (!pause_menu && !context_changed) {
        /* The snapshot above only reads guest memory, so the UI facts
         * resolved for it are still current.  A context reset may call guest
         * code, so that rare path re-probes fresh through dt_pump_routes(). */
        DtUiProbe pump_probe;
        dt_ui_probe_from_known_window(&pump_probe, cur_ui, ui_global_ok,
                                      ui_window_ok);
        dt_pump_routes_from_probe(c, &ctx, &pump_probe, 0, &route,
                                  &physical);
    } else {
        dt_pump_routes(c, &ctx, pause_menu, &route, &physical);
    }
    g_service_field_ready = route == WC3_DIRECT_TOUCH_ROUTE_FIELD;
    dt_publish_service_route(route, physical);
    /* The native press of an owned field drag can make the route read NATIVE
     * on the next pump.  Keep the drag until its END; only an idle field is
     * cancelled by a route change. */
    if (!wc3_dt_field_drag_keep(route, dt_field_drag_active())) {
        dt_field_reset(c);
    }

    uint32_t batch_events = 0;
    for (uint32_t i = 0; i < DT_MAX_EVENTS_PER_PUMP; i++) {
        /* An event handled earlier in this batch may have posted a native
         * button (command select, target confirmation, field drag).  Stop
         * before the next direct contact so the mode read for that contact
         * includes the click.  Remaining events stay queued for the next
         * pump. */
        if (hle_android_native_button_pending()) {
            dt_trace("input-barrier-mid", wc3_direct_touch_pending(), 0);
            break;
        }
        Wc3DirectTouchEvent event;
        if (!wc3_direct_touch_pop(&event)) break;
        batch_events++;

#if WC3_DEBUG && WC3_DEBUG_INPUT
        /* Count contact starts, not the individual hover/tap events of one
         * gesture.  A TAP or LONG_PRESS without a preceding hover still
         * starts a contact, so a fast flick cannot escape the trace. */
        const int contact_start =
            event.kind == WC3_DIRECT_TOUCH_FIELD_HOVER ||
            event.kind == WC3_DIRECT_TOUCH_POINTER_DOWN ||
            event.kind == WC3_DIRECT_TOUCH_FOLLOW_START ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN ||
            event.kind == WC3_DIRECT_TOUCH_TAP ||
            event.kind == WC3_DIRECT_TOUCH_LONG_PRESS;
        const int contact_end =
            event.kind == WC3_DIRECT_TOUCH_TAP ||
            event.kind == WC3_DIRECT_TOUCH_LONG_PRESS ||
            event.kind == WC3_DIRECT_TOUCH_POINTER_UP ||
            event.kind == WC3_DIRECT_TOUCH_POINTER_CANCEL ||
            event.kind == WC3_DIRECT_TOUCH_HOLD_RELEASE ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END;
        if (contact_start && !g_map_contact_open) {
            dt_map_note_contact("event", event.kind, event.pointer_id,
                                event.x, event.y, event.route, route);
        }
        if (contact_end) g_map_contact_open = 0;
#endif

        /* The input thread may have queued this event just before the game
         * left the map.  The context checks catch most transitions; the age
         * bound is the backstop when a map reload reuses the same UI/world
         * objects and the guest thread was blocked through the transition. */
        const uint64_t now_ms = dt_now_ms();
        if (now_ms && event.time_ms && now_ms > event.time_ms &&
            now_ms - event.time_ms > DT_EVENT_MAX_AGE_MS) {
            dt_trace("stale-event", event.kind, event.pointer_id);
            if (event.owner_role == WC3_DT_OWNER_CAMERA) {
                dt_camera_pan_reset();
            } else if (event.owner_role == WC3_DT_OWNER_CAMERA_SCROLL) {
                dt_camera_scroll_finish(c, 0);
            } else if (dt_is_field_drag_kind(event.kind)) {
                dt_field_reset(c);
            } else if (dt_is_native_pointer(event.kind)) {
                dt_state_reset(DT_RESET_STALE, c);
            }
            continue;
        }

        /* While CEscMenu is open the gesture set is exactly the main menu's:
         * key signals and raw native pointer phases.  Drop group chords,
         * semantic field/portrait events and stale minimap drag phases.  A
         * POINTER_CANCEL is still accepted so a gesture that was active when
         * the menu opened can release its native button. */
        if (pause_menu &&
            !wc3_dt_menu_event_allowed(event.kind, event.route)) {
            dt_trace("pause-menu-drop", event.kind, event.pointer_id);
            continue;
        }

        /* A key signal belongs to the binding layer, not to a touch route.
         * Run it before every semantic route gate so the D-pad keeps working
         * in menus and while another finger owns a gesture. */
        if (event.kind == WC3_DIRECT_TOUCH_KEY_SIGNAL) {
            dt_key_signal(c, event.pointer_id, event.route ? 1u : 0u);
            /* Escape or a menu key can open/close CEscMenu.  Refresh before
             * the next queued event so the new gesture set is in effect. */
            pause_menu = dt_pause_menu_sync();
            continue;
        }

        /* A chord is already resolved into one game action by the controls
         * layer.  Run it with the same route-independent priority as a key
         * signal; no modifier state is published for it. */
        if (event.kind == WC3_DIRECT_TOUCH_GROUP_SIGNAL) {
            dt_group_signal(c, event.pointer_id, event.route);
            continue;
        }

        /* A held first tap is only valid until the next gesture starts.
         * The tick above already yields to a non-empty queue, so a new
         * DOWN/TAP/HOVER that arrived while the replay was waiting must
         * cancel the stale tap instead of letting it run after the new
         * gesture.  A camera begin cancels it later, only after the camera
         * accepts the gesture. */
        if (g_field_click_pending &&
            wc3_dt_event_cancels_field_click(event.kind, 0)) {
            dt_trace("field-click-cancel", dt_bits(event.x),
                     dt_bits(event.y));
            g_field_click_pending = 0;
        }

        /* A queued command confirmation is only valid until the next touch
         * starts.  The command-card path resets it in its own DOWN handler;
         * field, minimap, portrait and menu gestures must do the same so a
         * new action cannot be followed by a stale confirmation click. */
        if (dt_command_target_pending() &&
            dt_event_starts_new_gesture(event.kind)) {
            dt_trace("cmd-target-cancel", event.kind, event.pointer_id);
            dt_command_target_reset();
        }

#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_log("event kind=%s(%u) ptr=%u n=%.4f,%.4f event_route=%s "
               "service_route=%s field=%d",
               dt_kind_name(event.kind), event.kind, event.pointer_id,
               event.x, event.y, dt_route_name(event.route),
               dt_route_name(route), dt_field_contains(event.x, event.y));
#endif

        if (event.kind == WC3_DIRECT_TOUCH_HOLD_RELEASE) {
            /* A portrait hold ends even if the UI moved to a menu: the
             * release only needs the current camera, not the semantic
             * context. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (event.kind == WC3_DIRECT_TOUCH_FIELD_HOVER) {
            /* Give the game's targeting cursor the tap point while the
             * finger is still down.  Earlier traces show the first release
             * after a command card resolving against the card's cursor and
             * only the next contact confirming, so the mode has to see this
             * contact as a hover before its click.  Select mode ignores the
             * event; its semantic path has no native cursor.  When the tap
             * already left the queue, stop here: the click must be a later
             * message than the hover. */
            if (ctx.ui && ctx.world && dt_field_target_active(c, &ctx)) {
#if WC3_DEBUG && WC3_DEBUG_INPUT
                wc3_hle_direct_touch_probe_mark("field-hover-pre",
                                                dt_bits(event.x),
                                                dt_bits(event.y));
#endif
                hle_android_mouse_move(event.x, event.y);
                dt_trace("field-target-hover", dt_bits(event.x),
                         dt_bits(event.y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
                wc3_hle_direct_touch_probe_mark("field-hover-post",
                                                dt_bits(event.x),
                                                dt_bits(event.y));
#endif
                if (wc3_direct_touch_pending() != 0) {
                    dt_trace("field-target-hover-barrier",
                             wc3_direct_touch_pending(), 0);
                    break;
                }
            }
        } else if (event.owner_role == WC3_DT_OWNER_CAMERA ||
                   event.owner_role == WC3_DT_OWNER_CAMERA_SCROLL) {
            /* Camera events are independent of the semantic route and of the
             * target-mode gesture owned by another finger. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (dt_is_field_drag_end(event.kind)) {
            /* The END only releases a native mouse button.  It must run even
             * if the game changed context between BEGIN and END; otherwise
             * the button would stay latched. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (dt_is_field_drag_kind(event.kind)) {
            /* Once BEGIN has pressed the native button, keep feeding MOVE to
             * that drag even if the button changed the active mode and the
             * route now reads NATIVE.  A new field gesture during target or
             * a transient mode is a target gesture, not a camera/selection
             * drag; its END posts the native click pair. */
            const int target_begin =
                !dt_field_drag_active() &&
                event.route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
                (event.kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN ||
                 event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN ||
                 event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN) &&
                dt_field_target_active(c, &ctx);
            if (target_begin ||
                wc3_dt_field_drag_keep(route, dt_field_drag_active())) {
                dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
            } else {
                dt_trace("field-drag-drop", event.kind, event.pointer_id);
                dt_field_reset(c);
            }
        } else if (dt_is_native_pointer(event.kind)) {
            /* Native UI input is independent of the semantic context: menus,
             * loading screens, HUD and targeting all use it. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (event.route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            /* Portrait follow/release resolves against the portrait's
             * displayed unit, not the field pick.  It still needs the
             * in-game context; in a menu the event belongs to the previous
             * map. */
            if (ctx.ui && ctx.world) {
                dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
            } else {
                dt_trace("portrait-drop", event.kind, event.pointer_id);
            }
        } else if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD) {
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (event.kind == WC3_DIRECT_TOUCH_TAP &&
                   event.route == WC3_DIRECT_TOUCH_ROUTE_FIELD) {
            /* The recognizer classified the contact on the physical FIELD
             * route, but the live semantic route is not select.  Resolve it
             * once, on this release: map-load -> separate replay;
             * target/transient/menu -> native click; no UI -> drop. */
            dt_field_release_tap(c, &ctx, route, pause_menu, &event, width,
                                 height);
        } else if (route == WC3_DIRECT_TOUCH_ROUTE_NATIVE) {
            /* A semantic event that was not a field TAP still has a native
             * recipient (menu/HUD/targeting).  Let the native click handler
             * consume it instead of losing the contact. */
            dt_trace("semantic-native", event.kind, event.pointer_id);
            dt_native_click(&event);
        } else {
            /* Not in game: the controls layer already routes menus as native
             * pointer phases, so a semantic event here belongs to a stale
             * map/menu transition. */
            dt_trace("semantic-drop", event.kind, event.pointer_id);
        }

        /* A context probe is pure guest-memory reads: no dispatch, no
         * readiness guest calls.  Run it for every event so a transition
         * during a long drag still aborts this batch exactly as before.  The
         * same probe feeds the post-event route refresh below; no guest call
         * occurs between them. */
        DtUiProbe event_probe;
        dt_ui_probe(&event_probe);
        DtContext probe;
        memset(&probe, 0, sizeof probe);
        (void)dt_context_from_probe(&probe, 1, &event_probe);
        /* In pause dt_ready_route() intentionally returns a zero semantic
         * context, while the live UI/world remains readable under the panel.
         * Comparing the two would report a context switch for every pause
         * event, reset the gesture state and cancel the native DOWN that was
         * just armed: the guest would see the hover move and no click.  The
         * menu is a native overlay, so the live world is not a new context
         * until the menu closes and the normal route returns. */
        const int context_switch =
            wc3_dt_context_switch_relevant(pause_menu) &&
            (probe.ui != ctx.ui || probe.world != ctx.world);

        /* Re-evaluate readiness after events that can post a click or change
         * the input mode.  A semantic action can enter targeting or load a
         * map; a native click can dismiss a modal or start a cinematic.
         * MOVE/HOVER/FOLLOW_START never do, so they keep the cached route. */
        if (context_switch || probe.mode != ctx.mode ||
            dt_event_can_change_mode(event.kind)) {
            /* A native click can open or dismiss the pause menu.  Refresh
             * the gesture set before the next queued contact. */
            pause_menu = dt_pause_menu_sync();
            DtContext next_ctx;
            memset(&next_ctx, 0, sizeof next_ctx);
            dt_pump_routes_from_probe(c, &next_ctx, &event_probe,
                                      pause_menu, &route, &physical);
            g_service_field_ready = route == WC3_DIRECT_TOUCH_ROUTE_FIELD;
            dt_publish_service_route(route, physical);
            /* Do not cancel the drag that the event just started/continued. */
            if (!wc3_dt_field_drag_keep(route, dt_field_drag_active())) {
                dt_field_reset(c);
            }

            if (context_switch) {
                dt_trace("batch-context-change", ctx.ui ^ next_ctx.ui,
                         ctx.world ^ next_ctx.world);
                if (next_ctx.ui) g_last_ui = next_ctx.ui;
                if (next_ctx.world) g_last_world = next_ctx.world;
                dt_state_reset(DT_RESET_FULL, c);
                break;
            }
            ctx = next_ctx;
        } else {
            /* Same UI/world/mode; adopt the cheaply refreshed pointers. */
            ctx = probe;
        }
    }

    /* One native camera update per camera finger with a pending point.  The
     * updates are coalesced per batch, so a 120 Hz touch stream does not
     * become 120 guest dispatches per pump.  No host lock is held and no
     * mouse message is posted. */
    dt_camera_pan_apply(c, &ctx, width, height);
    dt_camera_scroll_apply(c, &ctx, width, height);
    dt_minimap_camera_apply(c, width, height);

    /* A native click can dismiss a modal or open a menu; refresh the frames
     * once at the end of the batch so the input thread sees the new UI.  An
     * empty batch cannot change the frames between the start-of-pump snapshot
     * and this point, so skip the identical second publish. */
    if (batch_events) {
        uint32_t final_ui = 0;
        if (dt_guest_readable(DT_UI_GLOBAL, 4u)) {
            final_ui = wc3_rd32g(DT_UI_GLOBAL);
        }
        dt_snapshot_all(final_ui, width, height);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        ++dt_c6_snaps;
        dt_trace_snapshots("final");
#endif
    }

    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
}

#ifdef WC3_DT_TEST_HOOKS
/*
 * Host-test entry point for the production smart-order decision.  It takes the
 * selection snapshot as plain scalars so the test does not need the private
 * DtSelectionSnapshot layout, then runs the same dt_smart_decide() the tap and
 * long-tap executors call.  Compiled only into the host test.
 */
Wc3DtDecision wc3_dt_test_smart_decide_count(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t count, uint32_t target_unit)
{
    /* Each host scenario resets the guest bump allocator, so a scratch area
     * cached by an earlier scenario can overlap the new scene.  Drop it here;
     * the next allocation is placed after the scene's own objects. */
    dt_scratch_invalidate();
    DtSelectionSnapshot selection;
    memset(&selection, 0, sizeof selection);
    selection.selection = selection_id;
    selection.primary = primary;
    selection.nonempty = nonempty;
    selection.controlled = controlled;
    selection.count = count;
    return dt_smart_decide(c, &selection, target_unit);
}

Wc3DtDecision wc3_dt_test_smart_decide(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t target_unit)
{
    return wc3_dt_test_smart_decide_count(
        c, selection_id, primary, nonempty, controlled, 1u, target_unit);
}

/*
 * Host-test entry point for the unit-order leg.  The target is the raw CUnit
 * the tap resolver picked; the native event init and 0x6F394B90 are supplied
 * by the host stubs.  This returns exactly what dt_execute_plan() sees, so a
 * test can pin the executor's interpretation of the native handler return.
 */
uint32_t wc3_dt_test_tap_unit_order(CPU *c, uint32_t mode, uint32_t scratch,
                                    uint32_t object, uint32_t candidate)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mode = mode;
    return dt_order_unit(c, &ctx, scratch, object, 0u, candidate,
                         0u, 0u, 0u);
}

int wc3_dt_test_tap_unit_uses_native_fallback(uint32_t accepted)
{
    return dt_unit_order_result(accepted) == DT_ORDER_FALLBACK;
}

/*
 * Host-test entry points for the direct attack point order.  The first calls
 * the same seven-argument wrapper the executor uses; the second exercises the
 * final controlled-selection guard with a live manager/player/selection scene.
 */
void wc3_dt_test_order_attack_point(CPU *c, uint32_t mode,
                                    uint32_t wx_bits, uint32_t wy_bits)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mode = mode;
    dt_order_attack_point(c, &ctx, wx_bits, wy_bits);
}

/* Host-test entry point for the native point-order flag word.  The scenario
 * drives the selection/primary/group predicates through the lifted-stub
 * knobs and pins the exact bits the direct attack call must carry. */
uint32_t wc3_dt_test_point_order_flags(CPU *c, uint32_t mode, uint32_t manager)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mode = mode;
    ctx.manager = manager;
    return dt_point_order_flags(c, &ctx);
}

int wc3_dt_test_attack_selection_allowed(CPU *c, uint32_t manager)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.manager = manager;
    return dt_attack_selection_allowed(c, &ctx, NULL);
}

/*
 * Host-test entry point for the shared plan executor.  The caller supplies a
 * live UI/world scene and the plan fields; the native pick, order and marker
 * calls are supplied by the host stubs.  This is the same dt_execute_plan()
 * used by tap and long tap, including the execution-time right pick for a
 * terrain smart order.
 */
int wc3_dt_test_execute_plan(
    CPU *c, uint32_t ui, uint32_t world, uint32_t manager, uint32_t mode,
    int action, int target_kind, uint32_t target_wx, uint32_t target_wy,
    uint32_t target_wz, uint32_t target_item,
    float x, float y, uint32_t width, uint32_t height)
{
    dt_scratch_invalidate();
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ui = ui;
    ctx.world = world;
    ctx.manager = manager;
    ctx.mode = mode;

    Wc3DtActionPlan plan;
    memset(&plan, 0, sizeof plan);
    plan.action = (Wc3DtGestureAction)action;
    plan.target.kind = (Wc3DtCachedTargetKind)target_kind;
    plan.target.wx = target_wx;
    plan.target.wy = target_wy;
    plan.target.wz = target_wz;
    plan.target.item = target_item;
    plan.x = x;
    plan.y = y;

    Wc3DirectTouchEvent release;
    memset(&release, 0, sizeof release);
    release.pointer_id = 1;
    release.x = x;
    release.y = y;
    return (int)dt_execute_plan(c, &ctx, &plan, &release, width, height);
}
#endif

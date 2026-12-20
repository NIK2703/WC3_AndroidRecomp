/*
 * hle_direct_touch_field.c - controlled field selection and target gestures.
 *
 * The field unit owns the selection press that is withheld until the gesture
 * proves to be a drag or is released, the long-tap target cache and the
 * target-confirmation pointer.  The routing core still owns field geometry,
 * the native button state, the tap replay and the target-mode probe.
 *
 * Main guest thread only.  No host lock is held while calling the guest.
 */
#include <stdint.h>
#include <string.h>

#include "hle_direct_touch_internal.h"

/* Immediate answer at the long-press deadline.  SELECT starts the native
 * selection press now.  ORDER caches the decision and target for release.
 * UNKNOWN starts the safe native selection press and caches nothing. */
typedef enum {
    DT_LONG_DECISION_UNKNOWN = 0,
    DT_LONG_DECISION_SELECT,
    DT_LONG_DECISION_ORDER
} DtLongDecision;

/* A controlled selection in the field: the recognizer emitted BEGIN but the
 * native LMB press is withheld until the gesture proves to be a drag
 * (DRAG_BEGIN -> selection rectangle) or is released (END -> execute the
 * action cached at the hold deadline).  The hold point is the point where the
 * long press was recognised, not the release point: a finger that drifts a
 * few pixels inside the drag threshold must not turn an entangled gold mine
 * into a ground order.
 *
 * The context owns the target reference, the selection identity and the pure
 * decision.  Release does not resolve the target or run the policy again. */
typedef Wc3DtGestureContext DtDeferredHold;

/* Field selection and target gestures.  The camera drag has its own state
 * (Wc3CameraPan) and owns no mouse button.  Main guest thread only. */
typedef struct {
    uint8_t select_active;
    uint8_t select_pointer;
    DtDeferredHold deferred;
    uint8_t target_active;
    uint8_t target_pointer;
} DtFieldGesture;

static DtFieldGesture g_field_drag;

/* A null CPU is the process/map-teardown path: guest memory may already be
 * invalid, so the context is dropped without dereferencing the handle. */
static void dt_cached_target_release(CPU *c, Wc3DtCachedTarget *target)
{
    if (!target) return;
    if (target->unit) {
        if (c) dt_release_object(c, target->unit);
        target->unit = 0;
    }
    if (target->ghost) {
        if (c) dt_release_object(c, target->ghost);
        target->ghost = 0;
    }
    if (target->item) {
        if (c) dt_release_object(c, target->item);
        target->item = 0;
    }
}

static void dt_field_deferred_clear(CPU *c)
{
    dt_cached_target_release(c, &g_field_drag.deferred.plan.target);
    memset(&g_field_drag.deferred, 0, sizeof g_field_drag.deferred);
}

static void dt_field_select_clear(void)
{
    g_field_drag.select_active = 0;
    g_field_drag.select_pointer = 0;
}

int dt_field_select_active(void)
{
    return g_field_drag.select_active;
}

/* The release validator can only ask whether a cached ref-owned target is
 * still readable.  A moved unit stays valid; its handle, not the release
 * point, remains the order recipient. */
static int dt_cached_target_alive(CPU *c, const Wc3DtCachedTarget *target)
{
    (void)c;
    if (!target) return 0;
    if (target->kind == WC3_DT_CACHED_UNIT)
        return target->unit && dt_guest_readable(target->unit, 0x60u);
    if (target->kind == WC3_DT_CACHED_GHOST)
        return target->ghost && dt_guest_readable(target->ghost, 0x08u);
    if (target->kind == WC3_DT_CACHED_NONUNIT_POINT && target->item)
        return dt_guest_readable(target->item, 8u) &&
               wc3_rd32g(target->item + 4u) != 0u;
    return 1;
}

/* A battlefield drag that starts while target/placement/transient owns the
 * world.  The recognizer still sees the physical FIELD gesture, but the
 * gesture must confirm/settle the target instead of rotating the camera or
 * starting a selection box.  No native button is pressed until release. */
void dt_field_target_gesture_begin(const Wc3DirectTouchEvent *ev)
{
    if (g_field_drag.target_active) {
        dt_trace("field-target-gesture-restart",
                 g_field_drag.target_pointer, ev->pointer_id);
    }
    g_field_drag.target_active = 1;
    g_field_drag.target_pointer = ev->pointer_id;
    hle_android_mouse_move(ev->x, ev->y);
    dt_trace("field-target-gesture-begin", dt_bits(ev->x),
             dt_bits(ev->y));
}

void dt_field_target_gesture_move(const Wc3DirectTouchEvent *ev)
{
    if (!g_field_drag.target_active ||
        ev->pointer_id != g_field_drag.target_pointer) {
        dt_log("field-target-move ignored ptr=%u active=%d owner=%u",
               ev->pointer_id, g_field_drag.target_active,
               g_field_drag.target_pointer);
        return;
    }
    hle_android_mouse_move(ev->x, ev->y);
}

void dt_field_target_gesture_end(const Wc3DirectTouchEvent *ev)
{
    if (!g_field_drag.target_active ||
        ev->pointer_id != g_field_drag.target_pointer) {
        return;
    }
    hle_android_mouse_move(ev->x, ev->y);
    dt_native_click(ev);
    g_field_drag.target_active = 0;
    g_field_drag.target_pointer = 0;
    dt_trace("field-target-gesture-end", dt_bits(ev->x), dt_bits(ev->y));
}

int dt_field_target_gesture_active(void)
{
    return g_field_drag.target_active;
}

/*
 * Smart-order gate for a long tap without drag.  No pick happens here: the
 * target is resolved at the hold deadline, so the gate depends only on the
 * selection snapshot and the contact's ownership of the field.  A target/placement
 * mode, a paused game, a HUD edge or another native button owner keeps the
 * ordinary native press/click path.
 */
static int dt_smart_order_ready(CPU *c, const DtContext *ctx,
                                const Wc3DirectTouchEvent *ev,
                                const DtSelectionSnapshot *selection)
{
    if (!c || !ctx || !ctx->ui || !ctx->world) return 0;
    return wc3_dt_smart_order_candidate(
        selection && selection->controlled,
        dt_field_contains(ev->x, ev->y),
        dt_field_hud_contains(ev->x, ev->y),
        dt_field_target_active(c, ctx),
        dt_paused(c),
        dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL));
}

/* At the long-press deadline, resolve the target once and decide the
 * gesture once.  Only a validated CUnit whose pure policy answers SELECT
 * starts the native selection press now.  ORDER caches the selected target
 * and action for release; a failed pick starts the safe selection press and
 * caches nothing.  The resolver returns a reference-counted target; it is
 * released after the decision when no cache retains it. */
static DtLongDecision dt_long_tap_select_ready(
    CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
    uint32_t width, uint32_t height,
    const DtSelectionSnapshot *selection, DtDeferredHold *context_out)
{
    if (context_out) memset(context_out, 0, sizeof *context_out);
    if (!c || !ctx || !ctx->ui || !ctx->world ||
        !selection || !selection->controlled) {
        return DT_LONG_DECISION_UNKNOWN;
    }

    DtTargetResolution target;
    const DtPickAtStatus status = dt_resolve_target_at(
        c, ctx, ev, width, height, "long-tap-ready", &target);
    if (status != DT_PICK_AT_OK) return DT_LONG_DECISION_UNKNOWN;

    const Wc3DtDecision gesture = dt_decide_target(c, selection, &target);
    const DtLongDecision decision =
        gesture.long_action == WC3_DT_ACTION_NATIVE_LEFT
            ? DT_LONG_DECISION_SELECT
            : DT_LONG_DECISION_ORDER;

    if (context_out && decision == DT_LONG_DECISION_ORDER) {
        context_out->active = 1;
        context_out->pointer = (int)ev->pointer_id;
        context_out->selection = *selection;
        dt_action_plan_from_resolution(&context_out->plan,
                                       gesture.long_action, &target,
                                       ev->x, ev->y);
    }

    /* A unit/item reference is retained only by an ORDER context.  SELECT
     * and a failed/ignored context release it exactly once here. */
    if (target.unit &&
        !(context_out && context_out->plan.target.unit)) {
        dt_release_object(c, target.unit);
    }
    if (target.item &&
        !(context_out && context_out->plan.target.item)) {
        dt_release_object(c, target.item);
    }

    dt_log("long-tap-ready target=%s unit=%08X type=%08X "
           "selection_verdict=%d target_verdict=%d priority=%s reason=%s "
           "tap=%d long=%d decision=%d cached=%d",
           dt_target_kind_name(target.kind), target.unit, target.type,
           (int)gesture.selection_verdict, (int)gesture.target_verdict,
           dt_priority_name(gesture.priority), dt_reason_name(gesture.reason),
           (int)gesture.tap_action, (int)gesture.long_action, (int)decision,
           context_out ? context_out->active : 0);
    return decision;
}

/* Native selection button ownership lives in one place.  start() posts the
 * LMB down and records the pointer; release() posts the matching UP and
 * clears the owner.  The immediate long-tap selection, the ordinary native
 * selection and the drag-threshold selection all use these helpers. */
static void dt_field_select_start(int pointer, float x, float y)
{
    dt_native_begin(x, y);
    g_field_drag.select_active = 1;
    g_field_drag.select_pointer = (uint8_t)pointer;
}

static void dt_field_select_release(const Wc3DirectTouchEvent *ev)
{
    Wc3DirectTouchEvent release = *ev;
    release.kind = WC3_DIRECT_TOUCH_POINTER_UP;
    dt_native_pointer(NULL, &release);
    /* A late native click in the shared slot makes dt_native_pointer()
     * ignore non-CANCEL phases.  The selection still owns its left press, so
     * abort/release it instead of clearing the owner and leaking the button. */
    if (dt_native_is_down()) dt_native_abort();
    dt_field_select_clear();
}

void dt_field_select_begin(CPU *c, const DtContext *ctx,
                           const Wc3DirectTouchEvent *ev,
                           uint32_t width, uint32_t height)
{
    dt_log("field-select-begin ptr=%u n=%.4f,%.4f active=%d deferred=%d "
           "native_down=%d up_pending=%d hw_down=%d",
           ev->pointer_id, ev->x, ev->y, g_field_drag.select_active,
           g_field_drag.deferred.active, dt_native_is_down(),
           dt_native_release_left(), hle_android_mouse_is_down(0));
    /* One contact owns the native left button.  A second pointer's SELECT
     * start must not release and steal the active rectangle; the recognizer
     * routes additional contacts to the camera while a selection is live.
     * The same owner check protects a deferred long-tap order from being
     * discarded by another pointer. */
    if (g_field_drag.select_active) {
        if ((int)ev->pointer_id != (int)g_field_drag.select_pointer) {
            dt_trace("field-select-owner-busy", ev->pointer_id,
                     g_field_drag.select_pointer);
            return;
        }
        dt_field_select_release(ev);
    } else if (g_field_drag.deferred.active &&
               (int)ev->pointer_id != g_field_drag.deferred.pointer) {
        dt_trace("field-select-deferred-busy", ev->pointer_id,
                 g_field_drag.deferred.pointer);
        return;
    }
    dt_field_deferred_clear(c);
    if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL)) {
        /* A HUD click or another native press still owns the left button.
         * Do not steal it: the selection drag is dropped instead of posting
         * a DOWN whose matching UP would cancel the other owner. */
        hle_android_mouse_move(ev->x, ev->y);
        dt_trace("field-select-busy", ev->pointer_id, 0);
        return;
    }
    DtSelectionSnapshot selection;
    const int have_selection = dt_selection_snapshot(c, ctx, &selection);
    if (dt_smart_order_ready(c, ctx, ev,
                             have_selection ? &selection : NULL)) {
        /* When long tap is the selection gesture, ordinary long tap and
         * long-tap drag are one action: start the native selection press at
         * recognition, not after a drag-threshold square.  A stationary
         * release selects the target; a move extends the native selection
         * rectangle immediately. */
        DtDeferredHold cached;
        memset(&cached, 0, sizeof cached);
        const DtLongDecision decision = dt_long_tap_select_ready(
            c, ctx, ev, width, height,
            have_selection ? &selection : NULL, &cached);
        if (decision == DT_LONG_DECISION_SELECT ||
            decision == DT_LONG_DECISION_UNKNOWN) {
            /* A failed resolver has no order to cache.  Native selection at
             * the hold point is the safe action; it never replays a stale
             * order. */
            dt_field_select_start((int)ev->pointer_id, ev->x, ev->y);
            dt_trace(decision == DT_LONG_DECISION_SELECT
                         ? "field-long-tap-select-immediate"
                         : "field-long-tap-unknown-select",
                     dt_bits(ev->x), dt_bits(ev->y));
            dt_log("field-long-tap-select-immediate ptr=%u decision=%d",
                   ev->pointer_id, (int)decision);
            return;
        }
        /* Cache the selection identity, target reference, verdicts and the
         * action decided at this deadline.  END validates and executes this
         * context; it does not resolve or decide again. */
        g_field_drag.deferred = cached;
        dt_trace("field-select-deferred", dt_bits(ev->x), dt_bits(ev->y));
        dt_log("field-select-deferred ptr=%u decision=%d action=%d "
               "target_kind=%d",
               ev->pointer_id, (int)decision, (int)cached.plan.action,
               (int)cached.plan.target.kind);
        return;
    }
    dt_field_select_start((int)ev->pointer_id, ev->x, ev->y);
    dt_trace("field-select-begin", dt_bits(ev->x), dt_bits(ev->y));
}

/* The deferred long tap crossed the drag threshold.  Start the native
 * selection rectangle at the hold point, not at the current finger point; the
 * following FIELD_SELECT_MOVE carries the current point after the input
 * barrier publishes the DOWN. */
void dt_field_select_drag_begin(CPU *c, const DtContext *ctx,
                                const Wc3DirectTouchEvent *ev)
{
    if (g_field_drag.select_active) return;
    if (!g_field_drag.deferred.active ||
        (int)ev->pointer_id != g_field_drag.deferred.pointer) {
        return;
    }

    const int pointer = g_field_drag.deferred.pointer;
    dt_field_deferred_clear(c);

    if (dt_field_target_active(c, ctx)) {
        dt_field_target_gesture_begin(ev);
        dt_trace("field-select-drag-target", ev->pointer_id, 0);
        return;
    }
    if (dt_paused(c)) {
        dt_trace("field-select-drag-paused", ev->pointer_id, 0);
        return;
    }
    if (!dt_field_contains(ev->x, ev->y) ||
        dt_field_hud_contains(ev->x, ev->y)) {
        dt_trace("field-select-drag-hud", dt_bits(ev->x), dt_bits(ev->y));
        return;
    }
    if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL)) {
        dt_trace("field-select-drag-busy", ev->pointer_id, 0);
        return;
    }

    dt_field_select_start(pointer, ev->x, ev->y);
    dt_trace("field-select-drag-begin", dt_bits(ev->x), dt_bits(ev->y));
}

void dt_field_select_move(const Wc3DirectTouchEvent *ev)
{
    if (!g_field_drag.select_active ||
        (int)ev->pointer_id != g_field_drag.select_pointer) {
        dt_log("field-select-move ignored ptr=%u active=%d deferred=%d "
               "owner=%d",
               ev->pointer_id, g_field_drag.select_active,
               g_field_drag.deferred.active, g_field_drag.select_pointer);
        return;
    }
    Wc3DirectTouchEvent move = *ev;
    move.kind = WC3_DIRECT_TOUCH_POINTER_MOVE;
    dt_native_pointer(NULL, &move);
}

void dt_field_select_end(CPU *c, const DtContext *ctx,
                         const Wc3DirectTouchEvent *ev,
                         uint32_t width, uint32_t height)
{
    dt_log("field-select-end ptr=%u n=%.4f,%.4f active=%d deferred=%d "
           "owner=%d hold=%.4f,%.4f",
           ev->pointer_id, ev->x, ev->y, g_field_drag.select_active,
           g_field_drag.deferred.active, g_field_drag.select_pointer,
           g_field_drag.deferred.plan.x, g_field_drag.deferred.plan.y);

    if (g_field_drag.deferred.active &&
        (int)ev->pointer_id == g_field_drag.deferred.pointer) {
        Wc3DtGestureContext deferred = g_field_drag.deferred;
        memset(&g_field_drag.deferred, 0, sizeof g_field_drag.deferred);

        /* A reset/cancel path emits END with time_ms 0.  It must not turn a
         * held gesture into an order. */
        if (ev->time_ms == 0) {
            dt_trace("field-select-deferred-reset", ev->pointer_id, 0);
            dt_cached_target_release(c, &deferred.plan.target);
            return;
        }
        if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_FULL)) {
            dt_trace("field-select-deferred-busy", ev->pointer_id, 0);
            dt_cached_target_release(c, &deferred.plan.target);
            return;
        }
        if (!ctx || !ctx->ui || !ctx->world) {
            dt_trace("field-select-deferred-drop", ev->pointer_id, 0);
            dt_cached_target_release(c, &deferred.plan.target);
            return;
        }

        DtSelectionSnapshot live;
        const int have_selection = dt_selection_snapshot(c, ctx, &live);
        Wc3DtSelectionIdentity no_selection;
        memset(&no_selection, 0, sizeof no_selection);
        const int target_alive =
            dt_cached_target_alive(c, &deferred.plan.target);
        if (!wc3_dt_gesture_context_valid(
                &deferred, have_selection ? &live : &no_selection,
                target_alive)) {
            dt_log("field-order-invalid ptr=%u selection=%d target_alive=%d "
                   "cached_sel=%08X cached_primary=%08X cached_count=%u "
                   "cached_hash=%08X live_sel=%08X live_primary=%08X "
                   "live_count=%u live_hash=%08X",
                   ev->pointer_id, have_selection, target_alive,
                   deferred.selection.selection, deferred.selection.primary,
                   deferred.selection.count, deferred.selection.hash,
                   live.selection, live.primary, live.count, live.hash);
            dt_trace("field-order-invalid", ev->pointer_id, 0);
            dt_cached_target_release(c, &deferred.plan.target);
            return;
        }

        const DtOrderResult order =
            dt_execute_plan(c, ctx, &deferred.plan, ev, width, height);
        dt_cached_target_release(c, &deferred.plan.target);
        dt_log("field-order ptr=%u result=%d target_kind=%d action=%d",
               ev->pointer_id, order, (int)deferred.plan.target.kind,
               (int)deferred.plan.action);
        dt_trace(order == DT_ORDER_ATTACK_MOVE
                     ? "field-attack-move"
                     : order == DT_ORDER_NONE ? "field-order-dropped"
                                              : "field-smart-order",
                 dt_bits(deferred.plan.x), dt_bits(deferred.plan.y));
        return;
    }

    if (!g_field_drag.select_active ||
        (int)ev->pointer_id != g_field_drag.select_pointer) {
        return;
    }
    /* A reset/cancel path emits END with time_ms 0.  The host recognizer
     * reset may run before the pause/map teardown; aborting an unpublished
     * press avoids both a synthetic click and a lone UP ahead of the armed
     * DOWN, while a published press still receives its matching UP. */
    if (ev->time_ms == 0) {
        dt_trace("field-select-reset", ev->pointer_id, 0);
        dt_native_abort();
        dt_field_select_clear();
        return;
    }
    dt_field_select_release(ev);
    dt_trace("field-select-end", dt_bits(ev->x), dt_bits(ev->y));
}

/* Release a field drag without an END event (map change, reset, stale queue
 * entry).  The recognizer's END event is preferred; this is the safety net
 * that keeps a native button from staying latched.  An armed selection DOWN
 * is cancelled without a lone UP; a published one gets its matching UP.  A
 * deferred press owns no native button, so it is cleared without a synthetic
 * UP. */
void dt_field_reset(CPU *c)
{
    g_field_drag.target_active = 0;
    g_field_drag.target_pointer = 0;
    dt_field_deferred_clear(c);
    if (g_field_drag.select_active) {
        dt_log("field-reset select ptr=%d native_down=%d",
               g_field_drag.select_pointer, dt_native_is_down());
        dt_native_abort();
        dt_field_select_clear();
    }
}

int dt_field_drag_active(void)
{
    return g_field_drag.select_active || g_field_drag.target_active;
}


/*
 * hle_direct_touch_smart_order.h - pure smart-order and gesture policy.
 *
 * The guest-thread executor in hle_direct_touch.c owns the native queries;
 * the predicates and the tap/long-tap policy here are testable without a
 * guest image.  No guest addresses or platform dependencies live in this
 * header.  hle_direct_touch_intent.h includes it so existing users keep the
 * whole pure rule with one include.
 */
#ifndef WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H
#define WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WC3_DT_INTENT_NONE = 0,
    WC3_DT_INTENT_SELECT_UNIT,
    WC3_DT_INTENT_ORDER_UNIT,
    WC3_DT_INTENT_ORDER_GROUND,
    WC3_DT_INTENT_CLEAR_SELECTION
} Wc3DtTapIntent;

/*
 * One resolved battlefield target class.  The executor maps the raw pick
 * result, validation and CUnit test into this enum once; the pure policy
 * then has no illegal (pick_result, validated_object, is_unit) combinations.
 */
typedef enum {
    WC3_DT_FIELD_TARGET_NONE = 0,
    WC3_DT_FIELD_TARGET_TERRAIN,
    WC3_DT_FIELD_TARGET_OBJECT_INVALID,
    WC3_DT_FIELD_TARGET_UNIT
} Wc3DtFieldTarget;

/*
 * Warcraft III 1.27 has twelve playable player slots, 0..11.  Slots 12..15
 * are the neutral players (Passive/Hostile/Victim/Extra).  A neutral unit
 * can be selected, but it is not an order source for the local player.
 */
#define WC3_DT_PLAYER_NEUTRAL_FIRST 12u

/*
 * A live selection can receive an order only when its primary unit belongs
 * to a playable player and the native 0x6F66EC60 predicate accepts it.
 * 0x6F66EC60 alone is too broad for this decision: on 2026-11-27 a selected
 * neutral Goblin Ammo Dump (ngad, owner 15) returned native_controllable=1,
 * so a tap on egol took the order path instead of selecting the mine.  Owner
 * 12..15 must stay a select-only selection.  This rule gates the order
 * source only; the target path does not use the owner slot.
 */
static inline int wc3_dt_selection_can_order(uint32_t owner,
                                             int native_controllable)
{
    return owner < WC3_DT_PLAYER_NEUTRAL_FIRST && native_controllable != 0;
}

/*
 * Native unit-smart branch.  The game is the only resolver: the control
 * does not classify the target, its abilities or the order.  The native
 * handler 0x6F393058 clears 0x6FD707E8, calls the selection-wide query
 * 0x6F293FB0, then:
 *
 *   result == 0                          -> ability order (high)
 *   result != 0, flag == 0               -> ground path (low)
 *   result 1..2, flag != 0               -> no ability in the dispatch table (low)
 *   result 3..0xDB, flag != 0            -> ability order (high)
 *   result >= 0xDC                       -> unit target, no ability (low)
 *
 * 0xDC is the unit-target marker, not an accepted ability; 0xDD is the
 * ground-move code.  The dispatch table at 0x6F370DA0 only maps codes
 * 3..0xDB (`result - 3 <= 0xD8`); codes 1 and 2 fall through to its
 * default, so the unit path finds no ability and the fallback point order
 * issues move/patrol.  The flag only explains why the native unit path was
 * taken.  The native low-priority list is move 0xD0012, patrol 0xD0016 and
 * rally 0xD000C — the three outcomes the smart order may resolve into.
 */
static inline int wc3_dt_native_smart_is_low(uint32_t result, uint32_t flag)
{
    if (result == 0u) return 0;
    return result < 3u || flag == 0u || result >= 0xDCu;
}

/*
 * Only branch result 0 is ambiguous between a high unit-target ability and
 * a low move/patrol/rally order.  Every nonzero result is already classified
 * by wc3_dt_native_smart_is_low(): codes 1/2, the flag-clear ground path and
 * >=0xDC are low, while 3..0xDB with the flag set is a high ability.  The
 * concrete low-list queries are therefore needed only for result 0.
 */
static inline int wc3_dt_smart_needs_concrete(uint32_t result)
{
    return result == 0u;
}

/*
 * The branch result cannot tell a low concrete order apart from other
 * accepted unit-target abilities: all of them return 0.  Re-asking the game
 * with a concrete low-list order id gives a separate answer; 0 means the
 * game resolves the smart order as that order and every other code leaves
 * the branch answer unchanged.  The concrete low list is move 0xD0012,
 * patrol 0xD0016 and rally 0xD000C.  The unit-target gesture policy is the
 * only consumer: terrain keeps its own tap-order / long-tap-attack-move
 * layout.
 */
static inline int wc3_dt_low_order_is_low(uint32_t result)
{
    return result == 0u;
}

/*
 * The concrete move answer is authoritative only on the unit/no-ability
 * path.  Branch result 0 with the flag clear is the native ability path:
 * the concrete move query can still accept a ground move to the same point
 * (for example a damaged Ancient with a Wisp's Renew), so it must not
 * demote the ability.  A set flag is the unit path, where the concrete move
 * answer decides.  The concrete rally and patrol answers are authoritative
 * on both paths.
 */
static inline int wc3_dt_concrete_move_authoritative(uint32_t result,
                                                     uint32_t flag)
{
    return result != 0u || flag != 0u;
}

/*
 * Combined low answer for branch result 0.  The native branch predicate
 * already classifies every nonzero result; the concrete move/rally/patrol
 * answers refine the ambiguous zero.  Move is consumed only when it is
 * authoritative; rally and patrol are always authoritative.
 */
static inline int wc3_dt_concrete_low(uint32_t result, uint32_t flag,
                                      uint32_t move, uint32_t rally,
                                      uint32_t patrol)
{
    int low = wc3_dt_native_smart_is_low(result, flag);
    if (wc3_dt_concrete_move_authoritative(result, flag))
        low |= wc3_dt_low_order_is_low(move);
    low |= wc3_dt_low_order_is_low(rally);
    low |= wc3_dt_low_order_is_low(patrol);
    return low;
}

/*
 * Resolved smart-order priority for a unit target.  LOW is the game's
 * move/rally/patrol answer.  HIGH is an accepted ability order.  UNKNOWN is
 * a failed game query for a target rejected by the native 0x6F66EC60
 * predicate; it keeps the high layout, so tap orders and long tap selects.
 * A native-controllable target whose query failed uses LOW instead, so tap
 * selects and long tap orders.  The owner slot is not part of this rule; it
 * only gates the selection source.  This preserves the old
 * dt_smart_is_low() fallback without hiding a failed query behind an order.
 */
typedef enum {
    WC3_DT_SMART_UNKNOWN = 0,
    WC3_DT_SMART_LOW,
    WC3_DT_SMART_HIGH
} Wc3DtSmartPriority;

static inline int wc3_dt_smart_is_low(Wc3DtSmartPriority priority)
{
    return priority == WC3_DT_SMART_LOW;
}

/*
 * Native target-side answer.  The game's unit-target validator returns 0 for
 * an ordinary accepted order and 0x52 for the Cargo Hold validator; 0xDC and
 * 0xDD are its no-ability markers.  These are answer codes, not order ids and
 * not a target classification.  A caller that gets any other code must not
 * guess: it leaves the selection-side answer authoritative.
 */
static inline int wc3_dt_native_target_accepted(uint32_t answer)
{
    return answer == 0u || answer == 0x52u;
}

/*
 * One native target-side answer snapshot.  `attempted` is set only when the
 * caller actually asked the target; `query_ok` separates a game query
 * failure from a real rejection answer.  The pure rules below are the single
 * place that turns this snapshot into an accept boolean and a priority.
 */
typedef struct {
    int attempted;
    int query_ok;
    uint32_t answer;
} Wc3DtTargetAnswer;

static inline int wc3_dt_target_accepts_for_selection(
    int selection_ok, int selection_low, const Wc3DtTargetAnswer *target)
{
    if (!selection_ok || !selection_low || !target || !target->attempted)
        return 0;
    if (!target->query_ok)
        return 0;
    return wc3_dt_native_target_accepted(target->answer);
}

/*
 * A concrete low-order answer is usable only when every required query
 * completed.  If the branch result is 0 and one of the rally/patrol
 * queries failed, the low answer is unknown, not HIGH.  The caller falls
 * back to LOW for a target accepted by the native predicate and UNKNOWN for
 * every other target.
 */
static inline int wc3_dt_smart_answer_ok(int concrete_queried,
                                         int concrete_ok)
{
    return !concrete_queried || concrete_ok != 0;
}

/*
 * Single priority rule for a unit target.  A failed selection query keeps
 * the native-controllable fallback.  The owner slot is not part of the
 * target decision; it only gates the selection source in
 * wc3_dt_selection_can_order().  `target_accepts` is only set by the caller
 * when the selection-side answer is LOW and the native unit-target validator
 * accepted the order.  It lifts LOW to HIGH and can never demote HIGH; the
 * target answer is never inferred from a rawcode or class.
 */
static inline Wc3DtSmartPriority wc3_dt_smart_priority(
    int query_ok, int selection_low, int target_accepts,
    int target_controllable)
{
    if (!query_ok)
        return target_controllable ? WC3_DT_SMART_LOW
                                   : WC3_DT_SMART_UNKNOWN;
    if (target_accepts)
        return WC3_DT_SMART_HIGH;
    return selection_low ? WC3_DT_SMART_LOW : WC3_DT_SMART_HIGH;
}

/*
 * Decision core shared by the guest executor and the host tests.  The caller
 * only supplies the selection answer and the native target snapshot; this
 * function decides whether the target answer may lift a LOW selection
 * answer.  A failed selection query keeps the controllable-target fallback
 * inside wc3_dt_smart_priority().
 */
static inline Wc3DtSmartPriority wc3_dt_smart_decide_policy(
    int selection_ok, int selection_low, const Wc3DtTargetAnswer *target,
    int target_controllable)
{
    return wc3_dt_smart_priority(
        selection_ok, selection_low,
        wc3_dt_target_accepts_for_selection(selection_ok, selection_low,
                                            target),
        target_controllable);
}

/*
 * Tap/long-tap policy for a unit target.  The three-state priority is the
 * only input besides controllability:
 *
 *   controlled selection? | priority        | tap    | long tap
 *   no                    | any             | select | select
 *   yes                   | LOW             | select | order
 *   yes                   | HIGH/UNKNOWN    | order  | select
 *
 * With a controlled selection every target has exactly one selection and
 * one order gesture.  The executor consumes exactly one field; no second
 * condition is allowed there.
 */
typedef struct {
    Wc3DtTapIntent tap;
    Wc3DtTapIntent long_tap;
} Wc3DtUnitGesturePolicy;

static inline Wc3DtUnitGesturePolicy wc3_dt_unit_gesture_policy(
    int selection_controlled, Wc3DtSmartPriority priority)
{
    Wc3DtUnitGesturePolicy policy;
    if (!selection_controlled) {
        policy.tap = WC3_DT_INTENT_SELECT_UNIT;
        policy.long_tap = WC3_DT_INTENT_SELECT_UNIT;
    } else if (wc3_dt_smart_is_low(priority)) {
        policy.tap = WC3_DT_INTENT_SELECT_UNIT;
        policy.long_tap = WC3_DT_INTENT_ORDER_UNIT;
    } else {
        policy.tap = WC3_DT_INTENT_ORDER_UNIT;
        policy.long_tap = WC3_DT_INTENT_SELECT_UNIT;
    }
    return policy;
}

/* Tap leg.  Kept as the named entry point for wc3_dt_field_tap_intent(). */
static inline Wc3DtTapIntent wc3_dt_tap_unit_intent(
    int selection_controlled, Wc3DtSmartPriority priority)
{
    return wc3_dt_unit_gesture_policy(selection_controlled, priority).tap;
}

/* Long-tap leg.  The policy, not a second condition, decides whether a
 * stationary hold selects or orders. */
static inline Wc3DtTapIntent wc3_dt_long_tap_unit_intent(
    int selection_controlled, Wc3DtSmartPriority priority)
{
    return wc3_dt_unit_gesture_policy(selection_controlled,
                                      priority).long_tap;
}

/*
 * Single decision point for a battlefield tap.  The executor and T0 call
 * only this helper, so a unit tap can never be resolved by the non-unit leg
 * and the two rules cannot drift apart.  `OBJECT_INVALID` covers every
 * non-unit object; native treats it as the right-click analogue.  With a
 * controlled selection the executor re-picks with the right button and lets
 * the native handler resolve the decoration or ground target.
 */
static inline Wc3DtTapIntent wc3_dt_field_tap_intent(
    Wc3DtFieldTarget target, int selection_controlled,
    Wc3DtSmartPriority priority)
{
    switch (target) {
    case WC3_DT_FIELD_TARGET_UNIT:
        return wc3_dt_tap_unit_intent(selection_controlled, priority);
    case WC3_DT_FIELD_TARGET_TERRAIN:
        return selection_controlled ? WC3_DT_INTENT_ORDER_GROUND
                                    : WC3_DT_INTENT_CLEAR_SELECTION;
    case WC3_DT_FIELD_TARGET_OBJECT_INVALID:
        return selection_controlled ? WC3_DT_INTENT_ORDER_UNIT
                                    : WC3_DT_INTENT_CLEAR_SELECTION;
    case WC3_DT_FIELD_TARGET_NONE:
    default:
        return WC3_DT_INTENT_NONE;
    }
}

/*
 * Long-tap leg.  Only a validated CUnit can select; terrain, non-unit
 * objects and a failed pick use the order executor with the legacy
 * attack-move action.  ORDER_UNIT here means "run the field order executor",
 * whose right pick decides unit order, ground move or attack-move.  The
 * low-list layout switch applies only to a CUnit target.
 */
static inline Wc3DtTapIntent wc3_dt_field_long_tap_intent(
    Wc3DtFieldTarget target, int selection_controlled,
    Wc3DtSmartPriority priority)
{
    if (target == WC3_DT_FIELD_TARGET_UNIT)
        return wc3_dt_long_tap_unit_intent(selection_controlled, priority);
    return WC3_DT_INTENT_ORDER_UNIT;
}

/*
 * Gesture action, not target type.  The executor switches on this enum and
 * never decides SELECT/ORDER/CLEAR itself.  SMART_ORDER still right-picks
 * and lets the native route choose a unit order or ground order; the target
 * enum only chose the tap/long-tap policy above.  A no-hit tap on a
 * controlled selection is an explicit native right click; a no-hit long tap
 * keeps the legacy attack-move fallback.
 */
typedef enum {
    WC3_DT_GESTURE_TAP = 0,
    WC3_DT_GESTURE_LONG_TAP
} Wc3DtGesture;

typedef enum {
    WC3_DT_ACTION_NONE = 0,
    WC3_DT_ACTION_NATIVE_LEFT,
    WC3_DT_ACTION_NATIVE_RIGHT,
    WC3_DT_ACTION_SMART_ORDER,
    WC3_DT_ACTION_ATTACK_MOVE,
    WC3_DT_ACTION_CLEAR
} Wc3DtGestureAction;

static inline Wc3DtGestureAction wc3_dt_gesture_action(
    Wc3DtGesture gesture, Wc3DtFieldTarget target,
    int selection_controlled, Wc3DtSmartPriority priority)
{
    if (gesture == WC3_DT_GESTURE_LONG_TAP) {
        /* dt_long_tap_at() keeps the no-selection early exit: a native left
         * click selects/clears even for terrain. */
        if (!selection_controlled) return WC3_DT_ACTION_NATIVE_LEFT;
        return wc3_dt_field_long_tap_intent(target, 1, priority) ==
                       WC3_DT_INTENT_SELECT_UNIT
                   ? WC3_DT_ACTION_NATIVE_LEFT
                   : WC3_DT_ACTION_ATTACK_MOVE;
    }

    switch (wc3_dt_field_tap_intent(target, selection_controlled, priority)) {
    case WC3_DT_INTENT_SELECT_UNIT:
        return WC3_DT_ACTION_NATIVE_LEFT;
    case WC3_DT_INTENT_ORDER_UNIT:
    case WC3_DT_INTENT_ORDER_GROUND:
        return WC3_DT_ACTION_SMART_ORDER;
    case WC3_DT_INTENT_CLEAR_SELECTION:
        return WC3_DT_ACTION_CLEAR;
    case WC3_DT_INTENT_NONE:
    default:
        /* A controlled no-hit tap is the native right-click fallback.  With
         * no controlled selection there is nothing to clear or order. */
        return selection_controlled ? WC3_DT_ACTION_NATIVE_RIGHT
                                    : WC3_DT_ACTION_NONE;
    }
}

#ifdef __cplusplus
}
#endif
#endif /* WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H */

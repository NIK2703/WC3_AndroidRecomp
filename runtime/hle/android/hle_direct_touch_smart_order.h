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
    WC3_DT_FIELD_TARGET_OBJECT_VALID,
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
 * neutral Goblin Ammo Dump (ngad, owner 15) returned can_order=1, so a tap
 * on egol took the order path instead of selecting the mine.  Owner 12..15
 * must stay a select-only selection.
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
 * taken.  The low-priority list is move 0xD0012, rally 0xD000C and
 * patrol 0xD0016.
 */
static inline int wc3_dt_native_smart_is_low(uint32_t result, uint32_t flag)
{
    if (result == 0u) return 0;
    return result < 3u || flag == 0u || result >= 0xDCu;
}

/*
 * Only branch result 0 is ambiguous between a high ability and a low
 * rally/patrol order.  Every nonzero result is already classified by
 * wc3_dt_native_smart_is_low(): codes 1/2, the flag-clear ground path and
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
 * the branch answer unchanged.  The concrete low list is rally 0xD000C and
 * patrol 0xD0016 (move 0xD0012 stays on the branch answer).  The unit-target
 * gesture policy is the only consumer: terrain keeps its own tap-order /
 * long-tap-attack-move layout.
 */
static inline int wc3_dt_low_order_is_low(uint32_t result)
{
    return result == 0u;
}

/*
 * Tap/long-tap policy for a unit target.  `smart_is_low` is the game's
 * selection-wide answer (1 = low-priority move/rally/patrol, 0 = high):
 *
 *   controlled selection? | smart_is_low | tap    | long tap
 *   no                    | any          | select | select
 *   yes                   | low          | select | order
 *   yes                   | high/unknown | order  | select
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
    int selection_controlled, int smart_is_low)
{
    Wc3DtUnitGesturePolicy policy;
    if (!selection_controlled) {
        policy.tap = WC3_DT_INTENT_SELECT_UNIT;
        policy.long_tap = WC3_DT_INTENT_SELECT_UNIT;
    } else if (smart_is_low) {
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
    int selection_controlled, int smart_is_low)
{
    return wc3_dt_unit_gesture_policy(selection_controlled, smart_is_low).tap;
}

/* Long-tap leg.  The policy, not a second condition, decides whether a
 * stationary hold selects or orders. */
static inline Wc3DtTapIntent wc3_dt_long_tap_unit_intent(
    int selection_controlled, int smart_is_low)
{
    return wc3_dt_unit_gesture_policy(selection_controlled,
                                      smart_is_low).long_tap;
}

/*
 * Single decision point for a battlefield tap.  The executor and T0 call
 * only this helper, so a unit tap can never be resolved by the non-unit leg
 * and the two rules cannot drift apart.  `OBJECT_INVALID` covers a non-unit
 * object whose validation failed; native treats that as a terrain click.
 * A validated non-unit sprite is a no-op without a controlled selection.
 * With a controlled selection every non-unit object and the terrain become
 * the right-click analogue: the executor re-picks with the right button and
 * lets the native handler resolve the decoration or ground target.
 */
static inline Wc3DtTapIntent wc3_dt_field_tap_intent(
    Wc3DtFieldTarget target, int selection_controlled, int smart_is_low)
{
    switch (target) {
    case WC3_DT_FIELD_TARGET_UNIT:
        return wc3_dt_tap_unit_intent(selection_controlled, smart_is_low);
    case WC3_DT_FIELD_TARGET_TERRAIN:
        return selection_controlled ? WC3_DT_INTENT_ORDER_GROUND
                                    : WC3_DT_INTENT_CLEAR_SELECTION;
    case WC3_DT_FIELD_TARGET_OBJECT_INVALID:
        return selection_controlled ? WC3_DT_INTENT_ORDER_UNIT
                                    : WC3_DT_INTENT_CLEAR_SELECTION;
    case WC3_DT_FIELD_TARGET_OBJECT_VALID:
        return selection_controlled ? WC3_DT_INTENT_ORDER_UNIT
                                    : WC3_DT_INTENT_NONE;
    case WC3_DT_FIELD_TARGET_NONE:
    default:
        return WC3_DT_INTENT_NONE;
    }
}

/*
 * Long-tap leg.  Only a validated CUnit can select; terrain, non-unit
 * objects and a failed pick use the order executor with attack_move=1.
 * ORDER_UNIT here means "run the field order executor", whose right pick
 * decides unit order, ground move or attack-move.  The low-list layout
 * switch applies only to a CUnit target.
 */
static inline Wc3DtTapIntent wc3_dt_field_long_tap_intent(
    Wc3DtFieldTarget target, int selection_controlled, int smart_is_low)
{
    if (target == WC3_DT_FIELD_TARGET_UNIT)
        return wc3_dt_long_tap_unit_intent(selection_controlled,
                                           smart_is_low);
    return WC3_DT_INTENT_ORDER_UNIT;
}

#ifdef __cplusplus
}
#endif
#endif /* WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H */

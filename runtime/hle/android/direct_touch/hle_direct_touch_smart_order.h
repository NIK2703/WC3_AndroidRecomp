/*
 * hle_direct_touch_smart_order.h - pure smart-order and gesture policy.
 *
 * The guest-thread executor in hle_direct_touch.c owns the native queries.
 * This header turns their raw answers into one selection verdict, one target
 * verdict and one gesture decision.  It has no guest addresses or platform
 * dependencies.
 */
#ifndef WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H
#define WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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

typedef enum {
    WC3_DT_PRIORITY_NONE = 0,
    WC3_DT_PRIORITY_LOW,
    WC3_DT_PRIORITY_HIGH,
    WC3_DT_PRIORITY_FALLBACK
} Wc3DtPriority;

typedef enum {
    WC3_DT_REASON_NONE = 0,
    WC3_DT_REASON_LOW_ORDER,
    WC3_DT_REASON_SELECTION_HIGH,
    WC3_DT_REASON_TARGET_ACTION,
    WC3_DT_REASON_TARGET_CANDIDATE,
    WC3_DT_REASON_RALLY_TO_GOLD_MINE,
    WC3_DT_REASON_NEUTRAL_EMPTY_PANEL,
    WC3_DT_REASON_FALLBACK
} Wc3DtDecisionReason;

/*
 * A gesture intent is a native-fact exception to the normal priority table.
 * It does not raise priority or change target verdicts: it only selects an
 * alternate tap/long-tap layout for an exactly identified source/target pair.
 */
typedef enum {
    WC3_DT_INTENT_NONE = 0,
    WC3_DT_INTENT_RALLY_TO_GOLD_MINE,
    WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL
} Wc3DtGestureIntent;

typedef enum {
    WC3_DT_SELECTION_LOW = 0,
    WC3_DT_SELECTION_HIGH,
    WC3_DT_SELECTION_FALLBACK
} Wc3DtSelectionVerdict;

typedef enum {
    WC3_DT_TARGET_REFUSE = 0,
    WC3_DT_TARGET_ACCEPT_CAPABILITY,
    WC3_DT_TARGET_ACCEPT_EXECUTION,
    WC3_DT_TARGET_UNKNOWN
} Wc3DtTargetVerdict;

typedef enum {
    WC3_DT_GESTURE_TAP = 0,
    WC3_DT_GESTURE_LONG_TAP
} Wc3DtGesture;

typedef enum {
    WC3_DT_ACTION_NONE = 0,
    WC3_DT_ACTION_NATIVE_LEFT,
    WC3_DT_ACTION_NATIVE_RIGHT,
    WC3_DT_ACTION_SMART_ORDER,
    WC3_DT_ACTION_ATTACK_MOVE
} Wc3DtGestureAction;

typedef struct {
    int selection_controlled;
    Wc3DtSelectionVerdict selection_verdict;
    Wc3DtTargetVerdict target_verdict;
    Wc3DtPriority priority;
    Wc3DtDecisionReason reason;
    Wc3DtGestureAction tap_action;
    Wc3DtGestureAction long_action;
} Wc3DtDecision;

/*
 * The selection identity is captured at the deadline and compared again at
 * release.  Generation is native when available; this build has no native
 * generation source, so it stays 0 and the count/hash pair carries the
 * equality proof.
 */
typedef struct {
    uint32_t selection;
    uint32_t primary;
    int nonempty;
    int controlled;
    uint32_t count;
    uint32_t hash;
    uint32_t generation;
} Wc3DtSelectionIdentity;

static inline int wc3_dt_selection_equal(const Wc3DtSelectionIdentity *a,
                                         const Wc3DtSelectionIdentity *b)
{
    if (!a || !b || !a->selection || !b->selection) return 0;
    if (a->selection != b->selection) return 0;
    if (a->primary != b->primary) return 0;
    if (!a->nonempty || !b->nonempty) return 0;
    if (a->controlled != b->controlled) return 0;
    if (a->count != b->count) return 0;
    if (a->hash != b->hash) return 0;
    if (a->generation && b->generation &&
        a->generation != b->generation)
        return 0;
    return 1;
}

typedef enum {
    WC3_DT_CACHED_NONE = 0,
    WC3_DT_CACHED_UNIT,
    /* Reserved for a ghost-producing resolver.  The current left-pick
     * resolver caches a non-unit object as its hold point instead. */
    WC3_DT_CACHED_GHOST,
    WC3_DT_CACHED_NONUNIT_POINT,
    WC3_DT_CACHED_TERRAIN,
    WC3_DT_CACHED_NO_HIT
} Wc3DtCachedTargetKind;

typedef struct {
    Wc3DtCachedTargetKind kind;
    uint32_t unit;      /* ref-owned by the gesture context */
    uint32_t ghost;     /* ref-owned by the gesture context */
    uint32_t item;      /* ref-owned CItem, or 0 for a point-only non-unit */
    uint32_t candidate; /* stable hint only; never ref-owned */
    uint32_t wx, wy, wz;
} Wc3DtCachedTarget;

/*
 * One executable action.  Tap and long tap both resolve their target once,
 * then hand this plan to the same executor.  The plan owns no reference by
 * itself: a UNIT/GHOST/ITEM handle remains owned by the resolver/gesture
 * context and is released after execution.  `x`/`y` are the decision point
 * (tap release or long-tap hold point), not a later pick location.
 */
typedef struct {
    Wc3DtGestureAction action;
    Wc3DtCachedTarget target;
    float x, y;
} Wc3DtActionPlan;

/*
 * The long-tap context stores the executable plan directly.  It does not keep
 * a second copy of the target, the hold point or the gesture decision: the
 * plan built at the deadline is the action that release validates and runs.
 */
typedef struct {
    int active;
    int pointer;
    Wc3DtSelectionIdentity selection;
    Wc3DtActionPlan plan;
} Wc3DtGestureContext;

/*
 * Release validation.  The target liveness flag is supplied by the executor
 * because only guest memory can answer it.  A moved unit remains valid; its
 * cached handle is still the order recipient.  A missing handle or a changed
 * selection drops the gesture without a new resolve or a fallback click.
 */
static inline int wc3_dt_gesture_context_valid(
    const Wc3DtGestureContext *context,
    const Wc3DtSelectionIdentity *live_selection, int target_alive)
{
    if (!context || !context->active) return 0;
    if (!wc3_dt_selection_equal(&context->selection, live_selection))
        return 0;
    if (context->plan.target.kind == WC3_DT_CACHED_UNIT ||
        context->plan.target.kind == WC3_DT_CACHED_GHOST ||
        (context->plan.target.kind == WC3_DT_CACHED_NONUNIT_POINT &&
         context->plan.target.item)) {
        if (!target_alive) return 0;
    }
    return 1;
}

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
 * Native unit-smart branch.  The game is the only resolver: control does
 * not classify the target, its abilities or the order.  The native handler
 * 0x6F393058 clears 0x6FD707E8, calls the selection-wide query 0x6F293FB0,
 * then:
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
 * rally 0xD000C.
 */
static inline int wc3_dt_native_smart_is_low(uint32_t result, uint32_t flag)
{
    if (result == 0u) return 0;
    return result < 3u || flag == 0u || result >= 0xDCu;
}

/* Only branch result 0 needs the concrete low-list queries. */
static inline int wc3_dt_smart_needs_concrete(uint32_t result)
{
    return result == 0u;
}

/* Result 0 with the flag clear is the native ability path. */
static inline int wc3_dt_native_smart_is_ambiguous_high(uint32_t result,
                                                        uint32_t flag)
{
    return result == 0u && flag == 0u;
}

static inline int wc3_dt_low_order_is_low(uint32_t result)
{
    return result == 0u;
}

/*
 * The concrete move answer is authoritative only on the unit/no-ability
 * path.  Result 0 with the flag clear is the native ability path: a damage
 * repair can still accept a ground move, so it must not demote the ability.
 */
static inline int wc3_dt_concrete_move_authoritative(uint32_t result,
                                                     uint32_t flag)
{
    return result != 0u || flag != 0u;
}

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
 * One selection-side snapshot.  The executor fills it once per gesture from
 * the native query; the pure adapter is the only place that translates the
 * branch and concrete answers into a verdict.  A failed concrete query is
 * FALLBACK, never HIGH and never a silent LOW.
 *
 * Result 0/flag 0 is the native ability path.  The concrete move answer is
 * not authoritative on that path: a target can accept both a ground move and
 * an ability (repair, harvest, replenish).  Target ownership, target health
 * and target class are not inputs.  The 2026-12-02 live neutral gold mine
 * trace has exactly this shape: result 0/flag 0, move 0, rally/patrol 0xDD,
 * full-health repairable target, target unit/descriptor 0xDD.  It must stay
 * HIGH so tap orders harvest and long tap selects.
 */
typedef struct {
    int query_ok;
    uint32_t result;
    uint32_t flag;
    int concrete_queried;
    int concrete_ok;
    uint32_t move;
    uint32_t rally;
    uint32_t patrol;
} Wc3DtNativeSelectionSnapshot;

static inline Wc3DtSelectionVerdict wc3_dt_selection_verdict(
    const Wc3DtNativeSelectionSnapshot *snapshot)
{
    if (!snapshot || !snapshot->query_ok)
        return WC3_DT_SELECTION_FALLBACK;
    if (!snapshot->concrete_queried)
        return wc3_dt_native_smart_is_low(snapshot->result, snapshot->flag)
                   ? WC3_DT_SELECTION_LOW
                   : WC3_DT_SELECTION_HIGH;
    if (!snapshot->concrete_ok)
        return WC3_DT_SELECTION_FALLBACK;
    return wc3_dt_concrete_low(snapshot->result, snapshot->flag,
                               snapshot->move, snapshot->rally,
                               snapshot->patrol)
               ? WC3_DT_SELECTION_LOW
               : WC3_DT_SELECTION_HIGH;
}

/*
 * Target evidence.  Unit, descriptor and Cargo answers are separate raw
 * fields; there is no merged `answer` that can let a descriptor accept
 * masquerade as execution.
 */
typedef enum {
    WC3_DT_ADAPTER_NOT_APPLICABLE = 0,
    WC3_DT_ADAPTER_OK,
    WC3_DT_ADAPTER_FAILED
} Wc3DtAdapterStatus;

/*
 * The +0x2FC slot is shared by several unrelated ability classes.  The
 * address alone is not a Cargo Hold proof: CAbilityAttack also exposes a
 * validation-only body there.  Production records the class it found; policy
 * uses OTHER to ignore a Cargo answer that came from a non-Cargo ability.
 * UNKNOWN keeps legacy policy-only fixtures working; production always fills
 * a known class when it installs the Cargo adapter.
 */
typedef enum {
    WC3_DT_CARGO_CLASS_UNKNOWN = 0,
    WC3_DT_CARGO_CLASS_HOLD,
    WC3_DT_CARGO_CLASS_OTHER
} Wc3DtCargoClass;

typedef enum {
    WC3_DT_ADAPTER_UNIT = 0,
    WC3_DT_ADAPTER_DESCRIPTOR,
    WC3_DT_ADAPTER_TRANSPORT,
    WC3_DT_ADAPTER_CARGO,
    WC3_DT_ADAPTER_REPLENISH
} Wc3DtTargetAdapter;

typedef enum {
    WC3_DT_AUTHORITY_GENERIC = 0,
    WC3_DT_AUTHORITY_SPECIFIC
} Wc3DtAdapterAuthority;

typedef enum {
    WC3_DT_EVIDENCE_EXECUTION = 0,
    WC3_DT_EVIDENCE_CAPABILITY
} Wc3DtEvidenceKind;

typedef enum {
    WC3_DT_EVIDENCE_ACCEPT = 0,
    WC3_DT_EVIDENCE_REFUSE,
    WC3_DT_EVIDENCE_UNKNOWN
} Wc3DtEvidenceVerdict;

typedef struct {
    int present;
    Wc3DtTargetAdapter adapter;
    Wc3DtAdapterAuthority authority;
    Wc3DtEvidenceKind kind;
    Wc3DtEvidenceVerdict verdict;
    uint32_t native_answer; /* trace only; policy never reads it */
} Wc3DtTargetEvidence;

typedef struct {
    Wc3DtTargetEvidence unit;
    Wc3DtTargetEvidence descriptor;
    Wc3DtTargetEvidence transport;
    Wc3DtTargetEvidence cargo;
    Wc3DtTargetEvidence replenish;
} Wc3DtTargetEvidenceSet;

/*
 * Raw Cargo-capacity facts.  `raw` is the real L_6F4968E0 return value,
 * `slot_ret` is that same one-call return (kept as a separate trace field
 * for evidence), and `slot_out` is the value L_6F496B80 wrote through the
 * query's out argument.  A trace can omit any of them;
 * `queried` says whether the slot helper was actually called.  The mapping
 * below is the only place that turns these facts into the validator answer
 * consumed by the target policy.  It is deliberately separate from the
 * accept/refuse table so a test can feed captured device facts without
 * re-implementing the mapping.
 */
typedef struct {
    int queried;
    uint32_t raw;
    uint32_t slot_ret;
    uint32_t slot_out;
    /* Native source-side gate called by L_6F4968E0 before B80.  A known
     * nonzero answer is the wrapper's own refusal, not a roomy transport:
     * it returns the refusal shape raw=0xDD with the out slot untouched. */
    int source_gate_known;
    uint32_t source_gate_answer;
} Wc3DtCargoFacts;

/*
 * Trace-only classification of the raw capacity facts.  The action policy
 * never reads this: a full result already maps to the 0xDD refusal below, and
 * there is no separate FULL priority.  Keeping the classification explicit
 * lets a device trace say "full" without adding another policy input.
 */
typedef enum {
    WC3_DT_CARGO_CAPACITY_UNKNOWN = 0,
    WC3_DT_CARGO_CAPACITY_ROOMY,
    WC3_DT_CARGO_CAPACITY_FULL
} Wc3DtCargoCapacityState;

static inline uint32_t wc3_dt_cargo_answer_from_facts(
    const Wc3DtCargoFacts *facts)
{
    if (!facts) return UINT32_MAX;
    /* L_6F4968E0 refuses the source before it calls B80 when the source
     * vtable +0x13C query answers nonzero.  That refusal is 0xDD with the
     * out slot untouched (-1), which is indistinguishable from the checked
     * no-slot roomy result unless the source gate is kept as its own fact.
     * An ineligible selected source must not inherit the roomy accept. */
    if (facts->source_gate_known && facts->source_gate_answer != 0u)
        return 0xDDu;
    /* Device-derived mapping for the real capacity check L_6F4968E0,
     * which calls L_6F496B80 with the selected source and an out pointer.
     * B80 has two accept shapes.  A real selected slot returns raw=0,
     * slot_ret=0 and writes 0 or 1 through the out pointer; the live
     * empty-Burrow capture is raw=0, slot_ret=0, slot_out=0 with queried=1.
     * An empty cargo candidate list returns raw=0xDD, slot_ret=0xDD and
     * leaves the out pointer untouched at -1.  The empty airship hold has
     * exactly that shape, so a tap must be allowed to start boarding.
     *
     * L_6F4968E0 also returns 0xDD/-1 from its source-gate early refusal,
     * before B80 runs.  The two are distinguishable only by the captured
     * source-gate fact, which is why the empty-list accept below requires
     * a known zero gate.  Unknown gates and nonzero gates stay refusals.
     * Full transports return checked 0x36/-1 or 0xBC/-1 and are refusals;
     * unqueried or incomplete facts, mismatched raw/slot returns, and raw
     * values without a real selected slot also stay refusals. */
    if (facts->queried && facts->raw == 0u && facts->slot_ret == 0u &&
        facts->slot_out <= 1u)
        return 0u;
    if (facts->queried && facts->raw == 0xDDu &&
        facts->slot_ret == 0xDDu && facts->slot_out == 0xFFFFFFFFu &&
        facts->source_gate_known && facts->source_gate_answer == 0u)
        return 0u;
    return 0xDDu;
}

static inline Wc3DtCargoCapacityState wc3_dt_cargo_capacity_state(
    const Wc3DtCargoFacts *facts)
{
    if (!facts || !facts->queried) return WC3_DT_CARGO_CAPACITY_UNKNOWN;
    /* raw and slot_ret are the same one-call return.  The two checked full
     * return values are 0x36 and 0xBC. */
    if (facts->raw == facts->slot_ret &&
        (facts->raw == 0x36u || facts->raw == 0xBCu))
        return WC3_DT_CARGO_CAPACITY_FULL;
    /* The accepted shapes are a real selected slot (raw 0) and the
     * zero-gated empty candidate list (0xDD/-1).  Both mean the selected
     * source can board. */
    if (wc3_dt_cargo_answer_from_facts(facts) == 0u)
        return WC3_DT_CARGO_CAPACITY_ROOMY;
    return WC3_DT_CARGO_CAPACITY_UNKNOWN;
}

typedef struct {
    int attempted;
    Wc3DtAdapterStatus unit_status;
    uint32_t unit_answer;
    uint32_t unit_flag;
    Wc3DtAdapterStatus descriptor_status;
    uint32_t descriptor_answer;
    Wc3DtAdapterStatus cargo_status;
    uint32_t cargo_answer;
    /* Ability class that owns the +0x2FC Cargo answer.  OTHER means the
     * answer came from a non-Cargo ability (the device trace exposes
     * CAbilityAttack here); policy ignores it instead of letting it lift the
     * target to an execution accept. */
    Wc3DtCargoClass cargo_class;
    /* Named Replenish validator applicability.  The answer is the target's
     * generic +0x260 answer, because that native entry already dispatches to
     * the same ability +0x2FC validator.  The walk only proves that the
     * target actually has a named Replenish validator; it does not issue a
     * second query. */
    Wc3DtAdapterStatus replenish_status;
    uint32_t replenish_answer;
    /* Optional.  When present, target evidence is derived from these raw
     * facts rather than from the already-mapped cargo_answer.  Production
     * always fills this; legacy and policy-only fixtures may leave it clear. */
    int cargo_facts_present;
    Wc3DtCargoFacts cargo_facts;
    /* Native CAbilityGoldMineBase classification, resolved by the game's own
     * GetAbilityByClass query only after the narrow source gate.  The normal
     * target verdict ignores this fact; only RALLY_TO_GOLD_MINE reads it. */
    int gold_mine;
    /* Trace-only native facts for the neutral invulnerable empty-panel rule.
     * The normal target verdict ignores all of them. */
    int neutral_owner_known;
    uint32_t owner;
    int source_movable;
    int invulnerable;
    int selling_capable;
} Wc3DtNativeTargetSnapshot;

static inline Wc3DtTargetEvidence wc3_dt_evidence_make(
    Wc3DtTargetAdapter adapter, Wc3DtAdapterAuthority authority,
    Wc3DtEvidenceKind kind, Wc3DtEvidenceVerdict verdict, uint32_t answer)
{
    Wc3DtTargetEvidence evidence;
    evidence.present = 1;
    evidence.adapter = adapter;
    evidence.authority = authority;
    evidence.kind = kind;
    evidence.verdict = verdict;
    evidence.native_answer = answer;
    return evidence;
}

/*
 * Generic unit evidence is never execution proof for raw 0.  The target
 * oracle returns the minimum code from every target-side ability; 0 only
 * says that some ability accepted, not that the target initiated an action.
 * A Town Hall accepting a farm through CAbilityRally is the counterexample.
 * Only the named Cargo/Replenish adapters may lift raw 0.
 */
static inline Wc3DtTargetEvidence wc3_dt_evidence_unit(
    Wc3DtAdapterStatus status, uint32_t answer)
{
    if (status == WC3_DT_ADAPTER_NOT_APPLICABLE)
        return (Wc3DtTargetEvidence){0};
    if (status == WC3_DT_ADAPTER_FAILED) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_UNIT, WC3_DT_AUTHORITY_GENERIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_UNKNOWN, answer);
    }
    if (answer == 0x52u) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_UNIT, WC3_DT_AUTHORITY_GENERIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_ACCEPT, answer);
    }
    if (answer == 0u || answer == 0xDCu || answer == 0xDDu) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_UNIT, WC3_DT_AUTHORITY_GENERIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_REFUSE, answer);
    }
    return wc3_dt_evidence_make(
        WC3_DT_ADAPTER_UNIT, WC3_DT_AUTHORITY_GENERIC,
        WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_UNKNOWN, answer);
}

static inline Wc3DtTargetEvidence wc3_dt_evidence_descriptor(
    Wc3DtAdapterStatus status, uint32_t answer)
{
    if (status == WC3_DT_ADAPTER_NOT_APPLICABLE)
        return (Wc3DtTargetEvidence){0};
    if (status == WC3_DT_ADAPTER_FAILED) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_DESCRIPTOR, WC3_DT_AUTHORITY_GENERIC,
            WC3_DT_EVIDENCE_CAPABILITY, WC3_DT_EVIDENCE_UNKNOWN, answer);
    }
    if (answer == 0x52u) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_DESCRIPTOR, WC3_DT_AUTHORITY_GENERIC,
            WC3_DT_EVIDENCE_CAPABILITY, WC3_DT_EVIDENCE_ACCEPT, answer);
    }
    if (answer == 0u || answer == 0xDCu || answer == 0xDDu) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_DESCRIPTOR, WC3_DT_AUTHORITY_GENERIC,
            WC3_DT_EVIDENCE_CAPABILITY, WC3_DT_EVIDENCE_REFUSE, answer);
    }
    return wc3_dt_evidence_make(
        WC3_DT_ADAPTER_DESCRIPTOR, WC3_DT_AUTHORITY_GENERIC,
        WC3_DT_EVIDENCE_CAPABILITY, WC3_DT_EVIDENCE_UNKNOWN, answer);
}

static inline Wc3DtTargetEvidence wc3_dt_evidence_transport(
    uint32_t selection_result, const Wc3DtNativeTargetSnapshot *snapshot)
{
    if (!snapshot) return (Wc3DtTargetEvidence){0};
    if (selection_result != 0xDCu) return (Wc3DtTargetEvidence){0};
    if (snapshot->descriptor_status != WC3_DT_ADAPTER_OK ||
        snapshot->descriptor_answer != 0xDCu)
        return (Wc3DtTargetEvidence){0};
    if (snapshot->unit_status != WC3_DT_ADAPTER_OK ||
        snapshot->unit_answer != 0u)
        return (Wc3DtTargetEvidence){0};
    return wc3_dt_evidence_make(
        WC3_DT_ADAPTER_TRANSPORT, WC3_DT_AUTHORITY_GENERIC,
        WC3_DT_EVIDENCE_CAPABILITY, WC3_DT_EVIDENCE_ACCEPT,
        snapshot->unit_answer);
}

static inline Wc3DtTargetEvidence wc3_dt_evidence_replenish(
    Wc3DtAdapterStatus status, uint32_t answer)
{
    if (status == WC3_DT_ADAPTER_NOT_APPLICABLE)
        return (Wc3DtTargetEvidence){0};
    if (status == WC3_DT_ADAPTER_FAILED) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_REPLENISH, WC3_DT_AUTHORITY_SPECIFIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_UNKNOWN, answer);
    }
    if (answer == 0x52u || answer == 0u) {
        /* The named Replenish ability accepted the smart order.  The answer
         * is the same +0x260 value the game used to select the ability; the
         * ability walk only proves that a known Replenish validator is
         * present.  A healthy/full or non-organic target reaches 0xDD and is
         * a refusal, not a capability candidate. */
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_REPLENISH, WC3_DT_AUTHORITY_SPECIFIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_ACCEPT, answer);
    }
    if (answer == 0xDDu) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_REPLENISH, WC3_DT_AUTHORITY_SPECIFIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_REFUSE, answer);
    }
    return wc3_dt_evidence_make(
        WC3_DT_ADAPTER_REPLENISH, WC3_DT_AUTHORITY_SPECIFIC,
        WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_UNKNOWN, answer);
}

static inline Wc3DtTargetEvidence wc3_dt_evidence_cargo(
    Wc3DtAdapterStatus status, uint32_t answer)
{
    if (status == WC3_DT_ADAPTER_NOT_APPLICABLE)
        return (Wc3DtTargetEvidence){0};
    if (status == WC3_DT_ADAPTER_FAILED) {
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_CARGO, WC3_DT_AUTHORITY_SPECIFIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_UNKNOWN, answer);
    }
    if (answer == 0x52u || answer == 0u || answer == 0xB8u) {
        /* DIRECT_TOUCH_TARGET_ACTION_GESTURE_SYSTEM §14: the named Cargo
         * validator is asked the game-resolved load order 0xD000F.  Its
         * raw 0 is reached on the real capacity branch after the generic
         * validators have already answered 0xDD, so it is a specific
         * execution accept for the target-initiated load.  0x52 is the
         * explicit accept; 0xB8 stays accepted for the legacy entry. */
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_CARGO, WC3_DT_AUTHORITY_SPECIFIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_ACCEPT, answer);
    }
    if (answer == 0xDDu) {
        /* Explicit validator refusal: its capacity query returned nonzero
         * (full) or the source/order gate refused. */
        return wc3_dt_evidence_make(
            WC3_DT_ADAPTER_CARGO, WC3_DT_AUTHORITY_SPECIFIC,
            WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_REFUSE, answer);
    }
    return wc3_dt_evidence_make(
        WC3_DT_ADAPTER_CARGO, WC3_DT_AUTHORITY_SPECIFIC,
        WC3_DT_EVIDENCE_EXECUTION, WC3_DT_EVIDENCE_UNKNOWN, answer);
}

/*
 * The zero-gated empty-hold accept is only as good as the selected source.
 * The target's +0x260 unit query supplies the native branch for that source:
 * 0 is the ability path, 0xDD is the ground/building path, and 0xDC is the
 * unit-target/no-ability marker.  The 2026-12-01 airship invalid sources
 * answer 0xDC; the 2026-12-02 Orc Burrow valid load answers 0xDD with flag
 * 0.  0xDD is not a source refusal, so it must not veto the named Cargo
 * validator's zero-gated empty-list accept.  A failed query still refuses
 * even though dt_smart_query_run_raw() leaves result_out at 0 on failure.
 * The real selected-slot raw=0 accept is a different shape and stays
 * available to the historical empty-Burrow boarding path.
 */
static inline int wc3_dt_empty_hold_source_ok(
    const Wc3DtNativeTargetSnapshot *snapshot)
{
    if (snapshot->unit_status == WC3_DT_ADAPTER_FAILED) return 0;
    if (snapshot->unit_answer == 0u) return 1;
    /* 0xDD is the building/ground branch.  Require an actually completed
     * native query with the flag clear so a legacy snapshot with no status
     * and a unit-target fallback cannot claim it. */
    return snapshot->unit_status == WC3_DT_ADAPTER_OK &&
           snapshot->unit_answer == 0xDDu &&
           snapshot->unit_flag == 0u;
}

static inline uint32_t wc3_dt_cargo_answer_for_selection(
    const Wc3DtNativeTargetSnapshot *snapshot)
{
    uint32_t answer = wc3_dt_cargo_answer_from_facts(&snapshot->cargo_facts);
    if (answer == 0u && snapshot->cargo_facts.raw == 0xDDu &&
        !wc3_dt_empty_hold_source_ok(snapshot))
        return 0xDDu;
    return answer;
}

static inline void wc3_dt_target_evidence_build(
    Wc3DtTargetEvidenceSet *set, uint32_t selection_result,
    const Wc3DtNativeTargetSnapshot *snapshot)
{
    if (!set) return;
    *set = (Wc3DtTargetEvidenceSet){0};
    if (!snapshot) return;
    set->unit = wc3_dt_evidence_unit(snapshot->unit_status,
                                     snapshot->unit_answer);
    set->descriptor = wc3_dt_evidence_descriptor(
        snapshot->descriptor_status, snapshot->descriptor_answer);
    set->transport = wc3_dt_evidence_transport(selection_result, snapshot);
    const uint32_t cargo_answer =
        snapshot->cargo_facts_present
            ? wc3_dt_cargo_answer_for_selection(snapshot)
            : snapshot->cargo_answer;
    /* A +0x2FC body is not Cargo evidence by itself.  When the executor
     * identified a different ability class, drop the Cargo answer entirely;
     * the generic unit/descriptor evidence still decides the target.  An
     * UNKNOWN class is the legacy policy-only path and keeps the old table. */
    if (snapshot->cargo_class != WC3_DT_CARGO_CLASS_OTHER)
        set->cargo = wc3_dt_evidence_cargo(snapshot->cargo_status,
                                           cargo_answer);
    set->replenish = wc3_dt_evidence_replenish(
        snapshot->replenish_status, snapshot->replenish_answer);
}

static inline Wc3DtTargetVerdict wc3_dt_target_verdict(
    uint32_t selection_result, const Wc3DtNativeTargetSnapshot *snapshot)
{
    if (!snapshot || !snapshot->attempted) return WC3_DT_TARGET_UNKNOWN;

    Wc3DtTargetEvidenceSet set;
    wc3_dt_target_evidence_build(&set, selection_result, snapshot);

    /*
     * Specific execution authority wins over generic in both directions.
     * A specific failure is UNKNOWN, not a fallback to generic refusal.
     * The named Cargo validator is authoritative for a target-initiated
     * load: 0x52, raw 0 and legacy 0xB8 accept; 0xDD refuses.  The named
     * Replenish validator is authoritative for a target-initiated heal:
     * 0/0x52 accept, 0xDD refuses.  Generic unit/descriptor evidence is
     * not combined with either specific adapter.
     */
    if (set.cargo.present) {
        if (set.cargo.verdict == WC3_DT_EVIDENCE_ACCEPT)
            return WC3_DT_TARGET_ACCEPT_EXECUTION;
        if (set.cargo.verdict == WC3_DT_EVIDENCE_REFUSE)
            return WC3_DT_TARGET_REFUSE;
        return WC3_DT_TARGET_UNKNOWN;
    }

    /* The named Replenish validator is the second specific execution
     * adapter.  It is authoritative only when the target actually has that
     * validator; the generic unit 0/0 shape alone stays a refusal.  Cargo is
     * checked first so the existing target-initiated transport contract is
     * unchanged if a future target ever exposes both. */
    if (set.replenish.present) {
        if (set.replenish.verdict == WC3_DT_EVIDENCE_ACCEPT)
            return WC3_DT_TARGET_ACCEPT_EXECUTION;
        if (set.replenish.verdict == WC3_DT_EVIDENCE_REFUSE)
            return WC3_DT_TARGET_REFUSE;
        return WC3_DT_TARGET_UNKNOWN;
    }

    int any = 0;
    int exec_accept = 0;
    int exec_refuse = 0;
    int exec_unknown = 0;
    int cap_accept = 0;
    int cap_unknown = 0;

    const Wc3DtTargetEvidence *items[2] = {&set.unit, &set.descriptor};
    for (int i = 0; i < 2; i++) {
        const Wc3DtTargetEvidence *e = items[i];
        if (!e->present) continue;
        any = 1;
        if (e->kind == WC3_DT_EVIDENCE_EXECUTION) {
            if (e->verdict == WC3_DT_EVIDENCE_ACCEPT) exec_accept = 1;
            else if (e->verdict == WC3_DT_EVIDENCE_REFUSE) exec_refuse = 1;
            else exec_unknown = 1;
        } else {
            if (e->verdict == WC3_DT_EVIDENCE_ACCEPT) cap_accept = 1;
            else if (e->verdict == WC3_DT_EVIDENCE_UNKNOWN) cap_unknown = 1;
        }
    }
    if (set.transport.present) {
        any = 1;
        if (set.transport.verdict == WC3_DT_EVIDENCE_ACCEPT) cap_accept = 1;
        else if (set.transport.verdict == WC3_DT_EVIDENCE_UNKNOWN)
            cap_unknown = 1;
    }

    if (exec_accept) return WC3_DT_TARGET_ACCEPT_EXECUTION;
    if (exec_refuse) {
        if (cap_accept) return WC3_DT_TARGET_ACCEPT_CAPABILITY;
        if (cap_unknown) return WC3_DT_TARGET_UNKNOWN;
        return WC3_DT_TARGET_REFUSE;
    }
    if (exec_unknown) {
        if (cap_accept) return WC3_DT_TARGET_ACCEPT_CAPABILITY;
        return WC3_DT_TARGET_UNKNOWN;
    }
    if (cap_accept) return WC3_DT_TARGET_ACCEPT_CAPABILITY;
    if (any && !cap_unknown) return WC3_DT_TARGET_REFUSE;
    return WC3_DT_TARGET_UNKNOWN;
}

/*
 * Source gate for the single narrow rally-to-gold-mine exception.  These are
 * all facts already computed by the native selection query:
 *
 *   - one controlled unit is selected and its verdict is LOW;
 *   - all three concrete low-list answers were queried successfully;
 *   - move and patrol are refused (nonzero);
 *   - rally is accepted (zero).
 *
 * The native TOWNHALL bit and the target's gold-mine base class are separate
 * native facts and cannot be inferred from this answer alone.  The source bit
 * is read only after this gate; only a Town Hall then asks the game's ability
 * classifier for CAbilityGoldMineBase, so the general target path never pays
 * that walk.
 */
static inline int wc3_dt_rally_to_gold_mine_source_ok(
    int selection_controlled, uint32_t selection_count,
    Wc3DtSelectionVerdict selection_verdict, int concrete_queried,
    int concrete_ok, uint32_t move, uint32_t rally, uint32_t patrol)
{
    return selection_controlled &&
           selection_count == 1u &&
           selection_verdict == WC3_DT_SELECTION_LOW &&
           concrete_queried &&
           concrete_ok &&
           move != 0u &&
           rally == 0u &&
           patrol != 0u;
}

/* The exception exists only when both native object facts agree. */
static inline Wc3DtGestureIntent wc3_dt_rally_to_gold_mine_intent(
    int source_ok, int source_townhall, int target_gold_mine)
{
    return source_ok && source_townhall && target_gold_mine
               ? WC3_DT_INTENT_RALLY_TO_GOLD_MINE
               : WC3_DT_INTENT_NONE;
}

/*
 * Source gate and native-fact composition for the neutral invulnerable
 * empty-panel rule.  A controlled LOW selection with a native move ability
 * (Amov) may tap a neutral owner slot 12..15 target that carries the native
 * invulnerability ability (Avul) and has no ability in the native selling
 * base class (ASbs).  The normal selection verdict and target verdict are not
 * altered; the intent only swaps tap/long-tap for the exact LOW_ORDER shape.
 *
 * A native gold-mine target (CAbilityGoldMineBase family) is excluded from
 * this intent.  A non-worker LOW selection tapping a mine must stay on the
 * ordinary LOW layout (tap selects the mine, long tap orders); workers
 * already resolve the mine to HIGH and keep tap-order/long-select.  The
 * separate Town Hall RALLY_TO_GOLD_MINE intent still runs before this one.
 *
 * "Empty command panel" is represented on this narrow shape by the absence
 * of the whole native selling family: the lifted class registry registers
 * only Asei and Asel below ASbs, and their descendants are the item, hero and
 * unit sell abilities.  No rawcode, vtable allowlist or live CCommandBar scan
 * is involved.
 */
static inline int wc3_dt_neutral_owner_slot(uint32_t owner)
{
    return owner >= WC3_DT_PLAYER_NEUTRAL_FIRST && owner < 16u;
}

static inline int wc3_dt_neutral_empty_panel_source_ok(
    int selection_controlled, Wc3DtSelectionVerdict selection_verdict,
    int source_movable)
{
    return selection_controlled &&
           selection_verdict == WC3_DT_SELECTION_LOW &&
           source_movable != 0;
}

static inline Wc3DtGestureIntent wc3_dt_neutral_empty_panel_intent(
    int source_ok, uint32_t target_owner, int target_invulnerable,
    int target_can_sell, int target_gold_mine)
{
    return source_ok && wc3_dt_neutral_owner_slot(target_owner) &&
                   target_invulnerable && !target_can_sell &&
                   !target_gold_mine
               ? WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL
               : WC3_DT_INTENT_NONE;
}

/*
 * Gesture action lookup.  This is the only tap/long-tap table.  A controlled
 * unit FALLBACK is deliberately safe: tap selects, long orders.
 */
static inline Wc3DtGestureAction wc3_dt_action_for_gesture(
    Wc3DtGesture gesture, Wc3DtFieldTarget target, int selection_controlled,
    Wc3DtPriority priority)
{
    if (!selection_controlled) return WC3_DT_ACTION_NATIVE_LEFT;

    if (target == WC3_DT_FIELD_TARGET_UNIT) {
        if (gesture == WC3_DT_GESTURE_LONG_TAP) {
            if (priority == WC3_DT_PRIORITY_HIGH)
                return WC3_DT_ACTION_NATIVE_LEFT;
            return WC3_DT_ACTION_SMART_ORDER;
        }
        if (priority == WC3_DT_PRIORITY_HIGH)
            return WC3_DT_ACTION_SMART_ORDER;
        return WC3_DT_ACTION_NATIVE_LEFT;
    }
    if (target == WC3_DT_FIELD_TARGET_TERRAIN) {
        return gesture == WC3_DT_GESTURE_LONG_TAP
                   ? WC3_DT_ACTION_ATTACK_MOVE
                   : WC3_DT_ACTION_SMART_ORDER;
    }
    if (target == WC3_DT_FIELD_TARGET_OBJECT_INVALID)
        return WC3_DT_ACTION_SMART_ORDER;
    if (gesture == WC3_DT_GESTURE_LONG_TAP)
        return WC3_DT_ACTION_ATTACK_MOVE;
    return WC3_DT_ACTION_NATIVE_RIGHT;
}

/*
 * Intent-aware action lookup.  Both native-fact intents apply only to a
 * controlled UNIT target whose priority remains LOW.  RALLY_TO_GOLD_MINE
 * resolves to set-rally and NEUTRAL_EMPTY_PANEL would otherwise select a
 * passive target instead of ordering the movable controlled selection; in
 * either exact shape tap sends the smart order and long tap selects the
 * target.  Every other shape falls through to the unchanged table above.
 */
static inline Wc3DtGestureAction wc3_dt_action_for_gesture_intent(
    Wc3DtGesture gesture, Wc3DtFieldTarget target, int selection_controlled,
    Wc3DtPriority priority, Wc3DtGestureIntent intent)
{
    const int known_intent =
        intent == WC3_DT_INTENT_RALLY_TO_GOLD_MINE ||
        intent == WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL;
    if (known_intent &&
        selection_controlled &&
        target == WC3_DT_FIELD_TARGET_UNIT &&
        priority == WC3_DT_PRIORITY_LOW) {
        return gesture == WC3_DT_GESTURE_TAP
                   ? WC3_DT_ACTION_SMART_ORDER
                   : WC3_DT_ACTION_NATIVE_LEFT;
    }
    return wc3_dt_action_for_gesture(gesture, target, selection_controlled,
                                     priority);
}

static inline Wc3DtDecision wc3_dt_gesture_decision(
    int selection_controlled, Wc3DtSelectionVerdict selection,
    Wc3DtTargetVerdict target, Wc3DtFieldTarget target_kind)
{
    Wc3DtDecision decision;
    decision.selection_controlled = selection_controlled;
    decision.selection_verdict = selection;
    decision.target_verdict = target;
    decision.priority = WC3_DT_PRIORITY_NONE;
    decision.reason = WC3_DT_REASON_NONE;

    if (selection_controlled) {
        if (selection == WC3_DT_SELECTION_FALLBACK) {
            decision.priority = WC3_DT_PRIORITY_FALLBACK;
            decision.reason = WC3_DT_REASON_FALLBACK;
        } else if (selection == WC3_DT_SELECTION_HIGH) {
            decision.priority = WC3_DT_PRIORITY_HIGH;
            decision.reason = WC3_DT_REASON_SELECTION_HIGH;
        } else {
            if (target == WC3_DT_TARGET_ACCEPT_EXECUTION) {
                decision.priority = WC3_DT_PRIORITY_HIGH;
                decision.reason = WC3_DT_REASON_TARGET_ACTION;
            } else if (target == WC3_DT_TARGET_ACCEPT_CAPABILITY) {
                decision.priority = WC3_DT_PRIORITY_LOW;
                decision.reason = WC3_DT_REASON_TARGET_CANDIDATE;
            } else {
                decision.priority = WC3_DT_PRIORITY_LOW;
                decision.reason = WC3_DT_REASON_LOW_ORDER;
            }
        }
    }

    decision.tap_action = wc3_dt_action_for_gesture(
        WC3_DT_GESTURE_TAP, target_kind, selection_controlled,
        decision.priority);
    decision.long_action = wc3_dt_action_for_gesture(
        WC3_DT_GESTURE_LONG_TAP, target_kind, selection_controlled,
        decision.priority);
    return decision;
}

/*
 * Intent-aware decision.  Priority, selection verdict and target verdict stay
 * byte-for-byte the base decision.  The intent can only replace the reason and
 * the two actions, and only in the exact LOW controlled-unit layout that
 * wc3_dt_action_for_gesture_intent() recognizes.
 */
static inline Wc3DtDecision wc3_dt_gesture_decision_intent(
    int selection_controlled, Wc3DtSelectionVerdict selection,
    Wc3DtTargetVerdict target, Wc3DtFieldTarget target_kind,
    Wc3DtGestureIntent intent)
{
    Wc3DtDecision decision = wc3_dt_gesture_decision(
        selection_controlled, selection, target, target_kind);
    /* The common no-intent path returns the base decision untouched.  This
     * keeps the exceptions out of the ordinary tap/long-tap work. */
    if (intent != WC3_DT_INTENT_RALLY_TO_GOLD_MINE &&
        intent != WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL)
        return decision;

    const int applies =
        decision.selection_controlled &&
        decision.selection_verdict == WC3_DT_SELECTION_LOW &&
        decision.priority == WC3_DT_PRIORITY_LOW &&
        decision.reason == WC3_DT_REASON_LOW_ORDER &&
        target_kind == WC3_DT_FIELD_TARGET_UNIT;
    if (!applies)
        return decision;

    decision.reason = intent == WC3_DT_INTENT_RALLY_TO_GOLD_MINE
                          ? WC3_DT_REASON_RALLY_TO_GOLD_MINE
                          : WC3_DT_REASON_NEUTRAL_EMPTY_PANEL;
    decision.tap_action = wc3_dt_action_for_gesture_intent(
        WC3_DT_GESTURE_TAP, target_kind, selection_controlled,
        decision.priority, intent);
    decision.long_action = wc3_dt_action_for_gesture_intent(
        WC3_DT_GESTURE_LONG_TAP, target_kind, selection_controlled,
        decision.priority, intent);
    return decision;
}

#ifdef __cplusplus
}
#endif
#endif /* WC3_HLE_DIRECT_TOUCH_SMART_ORDER_H */

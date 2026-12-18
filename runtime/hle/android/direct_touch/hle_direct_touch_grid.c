/*
 * hle_direct_touch_grid.c - selected-unit grid gesture.
 *
 * The native panel only reacts to a completed button click (command 0x50065)
 * and that click arrives on release.  Direct touch activates the subgroup as
 * soon as the finger lands and follows the finger across the grid; in
 * targeting mode the same down applies the native unit-target call with the
 * button's live holder.  No synthetic button event is posted.  The grid
 * gesture state is private to this unit.  Main guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

#include <string.h>

/* Native grid/selection entry points.  These are only used by the grid
 * switch/select paths; the target application stays in the routing core
 * because the hero, inventory and portrait paths share it. */
#define DT_UI_MANAGER          0x0000024Cu
#define DT_GRID_BUTTON_UNIT    0x00000124u
#define DT_FN_GRID_ACTIVATE    0x6F293480u
#define DT_FN_SUBGROUP_HAS_UNIT 0x6F290820u
#define DT_FN_GRID_SELECT_UNIT 0x6F396CF0u
#define DT_FN_SELECTION_REALIZE 0x6F291240u
#define DT_FN_COMMAND_BAR_POP  0x6F3C4E40u
#define DT_FN_COMMAND_BAR_HIDE 0x6F3ACA80u
#define DT_FN_UI_DIRTY         0x6F377190u

/* A press on a cell makes that unit's subgroup active immediately.  A tap
 * that started on the already-active subgroup then selects the unit
 * individually; a tap that activated a different subgroup only switches the
 * panel and keeps the whole selection.  Crossing to another cell keeps
 * switching the active subgroup and suppresses the individual selection, so
 * a drag is a subgroup switch. */
typedef struct {
    uint8_t active;
    uint8_t pointer;
    uint8_t target;     /* DOWN applied a target; rest of gesture consumed */
    uint8_t moved;
    uint8_t switched;   /* DOWN activated a different subgroup */
    uint32_t ui;
    uint32_t selection;
    uint32_t unit;      /* cell currently under the finger */
    uint32_t down_unit; /* cell where the press started */
} DtGridGesture;

static DtGridGesture g_grid;

void dt_grid_reset(void)
{
    g_grid.active = 0;
    g_grid.pointer = 0;
    g_grid.target = 0;
    g_grid.moved = 0;
    g_grid.switched = 0;
    g_grid.ui = 0;
    g_grid.selection = 0;
    g_grid.unit = 0;
    g_grid.down_unit = 0;
}

/* Read-only ownership query for the inventory unit.  The grid state itself
 * stays private to this unit. */
int dt_grid_gesture_active(void)
{
    return g_grid.active != 0;
}

/* Selection is only needed when a subgroup is actually switched.  Keeping it
 * out of the hit test removes a guest call from every DOWN/MOVE/UP and stops
 * a transient player lookup from swallowing an otherwise valid cell press. */
static int dt_grid_context(CPU *c, uint32_t ui, uint32_t *selection_out)
{
    if (!c || !ui || !selection_out) return 0;
    *selection_out = 0;

    if (!dt_guest_readable(DT_PLAYER_MANAGER, 4u)) return 0;
    const uint32_t manager = wc3_rd32g(DT_PLAYER_MANAGER);
    if (!manager || !dt_guest_readable(manager, 0x60u)) return 0;

    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ui = ui;
    ctx.manager = manager;
    const uint32_t selection = dt_selection(c, &ctx);
    if (!selection) return 0;

    *selection_out = selection;
    return 1;
}

/* Return the CUnit under the normalised surface point, or 0 when the point is
 * outside the active grid or the cell has no live unit.  holder_out receives
 * the button's live holder, which selection and subgroup paths use directly;
 * target mode uses the CUnit. */
static uint32_t dt_grid_button_at(CPU *c, uint32_t ui, float nx, float ny,
                                  uint32_t width, uint32_t height,
                                  int ui_window_ok, uint32_t *holder_out)
{
    if (holder_out) *holder_out = 0;
    uint32_t rows = 0;
    uint32_t cols = 0;
    uint32_t row_array = 0;
    if (!c ||
        !dt_grid_layout_window(ui, &rows, &cols, &row_array,
                               ui_window_ok)) {
        return 0;
    }

    for (uint32_t row_index = 0; row_index < rows; row_index++) {
        const uint32_t row =
            row_array + row_index * DT_GRID_ROW_STRIDE;
        const uint32_t buttons = wc3_rd32g(row + DT_GRID_ROW_BUTTONS);
        if (!buttons || !dt_guest_readable(buttons, cols * 4u)) continue;

        for (uint32_t col = 0; col < cols; col++) {
            const uint32_t button = wc3_rd32g(buttons + col * 4u);
            if (!button ||
                !dt_guest_readable(button, DT_GRID_BUTTON_UNIT + 4u)) {
                continue;
            }
            if (!wc3_rd32g(button + DT_GRID_BUTTON_VISIBLE)) continue;

            float left = 0.0f;
            float top = 0.0f;
            float right = 0.0f;
            float bottom = 0.0f;
            /* CInfoPanelGroupButton uses +0x90 for visibility, not the
             * CFrame +0x54 flag checked by dt_console_rect_snapshot().  The
             * +0x90 check above is authoritative; read the rect without the
             * unrelated +0x54 gate.  The button guard above covers the frame
             * rect window, so the read skips the duplicate host range query. */
            if (!dt_console_rect_read_known(button, width, height, &left,
                                            &top, &right, &bottom)) {
                continue;
            }
            if (!wc3_dt_button_rect_hit(nx, ny, left, top, right, bottom)) {
                continue;
            }

            const uint32_t ref = wc3_rd32g(button + DT_GRID_BUTTON_UNIT);
            /* The native fill path and the target-mode 0x50065 handler both
             * skip a holder with [holder+0x5C] & 0x100.  Keep the same rule
             * here so a stale visible button cannot select a unit the game
             * already hides. */
            if (!ref || !dt_guest_readable(ref, 0x60u)) continue;
            if (wc3_rd32g(ref + 0x5Cu) & 0x100u) continue;
            const uint32_t unit = dt_handle_unit(c, ref);
            if (unit) {
                if (holder_out) *holder_out = ref;
                return unit;
            }
        }
    }
    return 0;
}

/* One grid hit-test for both the pointer gesture and the command-drag
 * release.  A successful call only means the UI half resolved; `unit` stays
 * zero when the point is outside every live cell.  Selection context is
 * resolved by the caller, only when the gesture actually needs it. */
int dt_grid_hit(CPU *c, float nx, float ny, uint32_t width,
                uint32_t height, DtGridHit *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);

    uint32_t ui = 0;
    if (!dt_live_ui_ready(&ui)) return 0;

    out->ui = ui;
    out->unit = dt_grid_button_at(c, ui, nx, ny, width, height, 1,
                                  &out->holder);
    return 1;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Explain a failed cell hit test.  The controls gate already claimed the
 * point from the published rect union, so the only remaining reasons are a
 * layout mismatch, a rect mismatch, or a cell whose unit field cannot be
 * resolved.  Keep this out of the success path. */
static void dt_grid_dump_miss(CPU *c, uint32_t ui, float nx, float ny,
                              uint32_t width, uint32_t height)
{
    uint32_t rows = 0;
    uint32_t cols = 0;
    uint32_t row_array = 0;
    if (!dt_grid_layout(ui, &rows, &cols, &row_array)) {
        dt_log("grid-miss-ui ui=%08X layout=0", ui);
        return;
    }
    dt_log("grid-miss-ui ui=%08X rows=%u cols=%u row_array=%08X n=%.4f,%.4f",
           ui, rows, cols, row_array, nx, ny);
    for (uint32_t r = 0; r < rows; r++) {
        const uint32_t row = row_array + r * DT_GRID_ROW_STRIDE;
        const uint32_t buttons = wc3_rd32g(row + DT_GRID_ROW_BUTTONS);
        if (!buttons || !dt_guest_readable(buttons, cols * 4u)) {
            dt_log("grid-miss-row r=%u buttons=%08X", r, buttons);
            continue;
        }
        for (uint32_t col = 0; col < cols; col++) {
            const uint32_t button = wc3_rd32g(buttons + col * 4u);
            if (!button ||
                !dt_guest_readable(button, DT_GRID_BUTTON_UNIT + 4u)) {
                dt_log("grid-miss-cell r=%u c=%u btn=%08X unreadable", r, col,
                       button);
                continue;
            }
            float l = 0.0f;
            float t = 0.0f;
            float rr = 0.0f;
            float b = 0.0f;
            const int rect_ok = dt_console_rect_read(button, width, height,
                                                     &l, &t, &rr, &b);
            const int inside = rect_ok && nx >= l && nx < rr &&
                               ny >= t && ny < b;
            const uint32_t ref = wc3_rd32g(button + DT_GRID_BUTTON_UNIT);
            const uint32_t flags = ref && dt_guest_readable(ref, 0x60u)
                ? wc3_rd32g(ref + 0x5Cu) : 0u;
            const uint32_t unit = inside && ref ? dt_handle_unit(c, ref) : 0u;
            dt_log("grid-miss-cell r=%u c=%u btn=%08X vis=%u "
                   "rect=%d(%.4f,%.4f..%.4f,%.4f) inside=%d "
                   "ref=%08X flags=%08X unit=%08X",
                   r, col, button,
                   wc3_rd32g(button + DT_GRID_BUTTON_VISIBLE),
                   rect_ok, l, t, rr, b, inside, ref, flags, unit);
        }
    }
}
#endif

/* Native single-unit selection: 0x6F396CF0(manager, holder, 0, 0, 0).  The
 * manager is [CGameUI+0x24C], exactly what the native 0x50065 branch uses. */
static void dt_grid_select_unit(CPU *c, uint32_t ui, uint32_t holder)
{
    if (!c || !ui || !holder) return;
    if (!dt_guest_readable(ui + DT_UI_MANAGER, 4u)) return;
    const uint32_t manager = wc3_rd32g(ui + DT_UI_MANAGER);
    if (!manager || !dt_guest_readable(manager, 0x60u)) return;

    const uint32_t args[4] = { holder, 0u, 0u, 0u };
    (void)dt_call_thiscall(c, manager, DT_FN_GRID_SELECT_UNIT, 4, args);
    dt_trace("grid-select-unit", holder, manager);
}

/* The native 0x50065 subgroup branch closes command-bar pages and hides the
 * old command buttons before 0x6F293480, then marks the UI dirty after
 * 0x6F291240.  Without that the command card can keep the previous page's
 * buttons after a direct-touch subgroup switch.  The native assert helper
 * 0x6F359350 is debug-only, and the target-mode cancel before the hide cannot
 * fire here because dt_grid_targeting() already routed that case.  The native
 * pop loop is unbounded; cap it so a corrupt mode count cannot hang the
 * guest. */
static void dt_grid_prepare_command_bar(CPU *c, uint32_t ui)
{
    if (!c || !ui || !dt_guest_readable(ui + DT_UI_COMMAND_BAR, 4u)) return;
    const uint32_t bar = wc3_rd32g(ui + DT_UI_COMMAND_BAR);
    if (!bar || !dt_guest_readable(bar, 0x1C0u)) return;

    for (int i = 0; i < 8; i++) {
        if (!dt_call_thiscall(c, bar, DT_FN_COMMAND_BAR_POP, 0, NULL)) break;
    }
    (void)dt_call_thiscall(c, bar, DT_FN_COMMAND_BAR_HIDE, 0, NULL);
}

/* Make the unit's subgroup current without changing the selection.  The
 * native 0x50065 handler uses 0x6F293480 for this and follows it with
 * 0x6F291240(selection, 0); the realize alone is only a mirror update.  The
 * command bar is reset first because the old page's buttons belong to the
 * previous subgroup.  The native selection-option overrides are not
 * reproduced: this is the standard panel path.  holder is the live grid
 * button holder; it is used synchronously, exactly like the native handler
 * uses [[unit+0x6C]+0x124].
 *
 * Returns 1 when the active subgroup changed.  The caller uses that to keep
 * the release from selecting the tapped unit individually: a tap on an
 * inactive subgroup is a panel switch, not a squad collapse. */
static int dt_grid_switch(CPU *c, uint32_t ui, uint32_t selection,
                          uint32_t holder)
{
    if (!c || !selection || !holder) return 0;
    if (!dt_guest_readable(selection + DT_SELECTION_ACTIVE_GROUP, 4u)) return 0;

    const uint32_t active =
        wc3_rd32g(selection + DT_SELECTION_ACTIVE_GROUP);
    if (active && dt_guest_readable(active, 0x10u)) {
        const uint32_t arg = holder;
        if (dt_call_thiscall(c, active, DT_FN_SUBGROUP_HAS_UNIT, 1, &arg)) {
            /* Already the active subgroup: the touch only selects the unit
             * on release, so there is no command-bar rebuild here. */
            return 0;
        }
    }

    const uint32_t arg = holder;
    dt_grid_prepare_command_bar(c, ui);
    (void)dt_call_thiscall(c, selection, DT_FN_GRID_ACTIVATE, 1, &arg);
    const uint32_t mode = 0;
    (void)dt_call_thiscall(c, selection, DT_FN_SELECTION_REALIZE, 1, &mode);
    (void)dt_call_thiscall(c, 0u, DT_FN_UI_DIRTY, 0, NULL);
    dt_trace("grid-switch", holder,
             wc3_rd32g(selection + DT_SELECTION_ACTIVE_GROUP));
    return 1;
}

/*
 * Consume a native-route pointer gesture that started on the selected-unit
 * grid.  Returns 1 when the event belongs to the grid and must not be posted
 * as a native mouse message.  Only the pointer that landed on the grid keeps
 * ownership; the rest of the gesture is consumed even after it leaves the
 * buttons, so the native UI never sees a MOVE/UP without its DOWN.
 */
int dt_grid_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                    uint32_t width, uint32_t height)
{
    if (!c || !ev || ev->route != WC3_DIRECT_TOUCH_ROUTE_NATIVE) return 0;

    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN: {
        if (g_grid.active) return 1;

        /* Hit-test first.  Selection resolution is a guest call and is not
         * needed to decide whether this press belongs to the grid; doing it
         * first made a transient player lookup swallow valid cell presses. */
        DtGridHit hit;
        if (!dt_grid_hit(c, ev->x, ev->y, width, height, &hit)) {
#if WC3_DEBUG && WC3_DEBUG_INPUT
            dt_log("grid-ui-fail n=%.4f,%.4f", ev->x, ev->y);
#endif
            return 0;
        }
        const uint32_t ui = hit.ui;
        const uint32_t holder = hit.holder;
        const uint32_t unit = hit.unit;
        if (!unit) {
#if WC3_DEBUG && WC3_DEBUG_INPUT
            dt_grid_dump_miss(c, ui, ev->x, ev->y, width, height);
#endif
            return 0;
        }

        const uint32_t target = dt_grid_target_mode(ui);
        uint32_t selection = 0;
        if (!target && !dt_grid_context(c, ui, &selection)) {
            /* The cell is still owned by the grid: the release can select
             * the unit through the manager without a selection pointer. */
            dt_trace("grid-no-selection", unit, ui);
        }

        g_grid.active = 1;
        g_grid.pointer = ev->pointer_id;
        g_grid.ui = ui;
        g_grid.selection = selection;
        g_grid.unit = unit;
        g_grid.down_unit = unit;
        g_grid.moved = 0;
        g_grid.target = 0;
        g_grid.switched = 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_begin("grid-select", unit, selection);
#endif

        if (target) {
            dt_grid_target(c, target, holder, unit);
            g_grid.target = 1;
        } else {
            /* The subgroup under the finger becomes current immediately.
             * If the finger then crosses into another cell, MOVE switches
             * again; the cell under the finger is always the highlighted
             * subgroup.  A DOWN that changed the subgroup is remembered so
             * the release cannot also collapse the squad to one unit. */
            g_grid.switched = (uint8_t)dt_grid_switch(c, ui, selection,
                                                      holder);
        }
        dt_trace("grid-down", unit, g_grid.target);
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_MOVE: {
        if (!g_grid.active || ev->pointer_id != g_grid.pointer) return 0;
        if (g_grid.target) return 1;

        uint32_t holder = 0;
        const uint32_t unit =
            dt_grid_button_at(c, g_grid.ui, ev->x, ev->y, width, height, 0,
                              &holder);
        if (!unit) {
            /* Leaving the cells makes this a drag, not a tap, even if the
             * finger returns to the original cell before release. */
            g_grid.moved = 1;
            return 1;
        }
        if (unit != g_grid.unit) {
            g_grid.moved = 1;
            g_grid.unit = unit;
            if (!g_grid.selection) {
                /* A failed player lookup at DOWN must not permanently
                 * disable subgroup switching for the rest of the drag. */
                (void)dt_grid_context(c, g_grid.ui, &g_grid.selection);
            }
            (void)dt_grid_switch(c, g_grid.ui, g_grid.selection, holder);
            dt_trace("grid-move", unit, 0);
        }
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_UP:
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_grid.active || ev->pointer_id != g_grid.pointer) return 0;
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_UP) {
            /* Re-hit-test the release point only while the gesture can still
             * become a unit-selecting tap.  A target press, a crossed cell,
             * or a DOWN that activated another subgroup has already decided
             * the gesture, so a hit test there would be wasted guest calls.
             * Android may deliver a UP at a different coordinate without an
             * intervening MOVE, so a release outside the starting cell must
             * still be classified as a drag. */
            const int tap_possible =
                !g_grid.target && !g_grid.moved && !g_grid.switched;
            uint32_t up_holder = 0;
            const uint32_t up_unit = tap_possible
                ? dt_grid_button_at(c, g_grid.ui, ev->x, ev->y,
                                    width, height, 0, &up_holder)
                : 0;
            if (wc3_dt_grid_release_select(g_grid.target, g_grid.moved,
                                           up_unit == g_grid.down_unit,
                                           g_grid.switched)) {
                if (up_holder) dt_grid_select_unit(c, g_grid.ui, up_holder);
                dt_trace("grid-select", g_grid.unit, 0);
            } else if (g_grid.switched) {
                dt_trace("grid-subgroup", g_grid.unit, 0);
            }
        }
        dt_trace("grid-up", g_grid.unit, g_grid.target);
        dt_grid_reset();
        return 1;
    default:
        return 0;
    }
}

/*
 * hle_direct_touch_inventory.c - inventory item gesture.
 *
 * The native inventory button registers 0x30065: a left click uses the item,
 * a right click enters move mode, and the next left click on a slot or in the
 * world confirms the move.  Direct touch consumes a gesture that starts on an
 * occupied slot and replays that click pair on release.  Item use, swap and
 * drop then stay on the exact native path instead of re-deriving the
 * target-mode fields.
 *
 * Only the pointer that landed on the item owns the gesture.  A second DOWN
 * is swallowed; a MOVE/UP from another pointer is forwarded so a native
 * button cannot stay held.  The gesture state is private to this unit.  Main
 * guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* CInventoryBar slot entry: item holder at +0, CCommandButton* at +4; the
 * button data is at +0x190 and its item pointer at +0x5C0. */
#define DT_INV_ENTRY_ITEM 0x00000000u
#define DT_INV_DATA_ITEM  0x000005C0u
#define DT_INV_TAP_SLOP   0.02f

typedef struct {
    uint8_t active;
    uint8_t pointer;
    uint8_t slot;
    uint32_t bar;
    float down_x;
    float down_y;
} DtInventoryGesture;

static DtInventoryGesture g_inv;

void dt_inventory_reset(void)
{
    g_inv.active = 0;
    g_inv.pointer = 0;
    g_inv.bar = 0;
    g_inv.slot = 0;
    g_inv.down_x = 0.0f;
    g_inv.down_y = 0.0f;
}

/* Resolve CInfoBar+0x148 -> CInventoryBar from the live UI singleton. */
static uint32_t dt_inventory_live_bar(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_INFO_BAR + 4u)) return 0;
    const uint32_t infobar = wc3_rd32g(ui + DT_UI_INFO_BAR);
    if (!infobar || !dt_guest_readable(infobar, DT_INFO_INVENTORY + 4u)) {
        return 0;
    }
    return wc3_rd32g(infobar + DT_INFO_INVENTORY);
}

/* Resolve the live inventory bar only in the normal in-game UI.  Target mode
 * owns the click while it is active, so a gesture there is forwarded to the
 * native handler unchanged. */
static int dt_inventory_context(uint32_t *bar_out)
{
    if (!bar_out) return 0;
    *bar_out = 0;

    uint32_t ui = 0;
    if (!dt_live_ui_ready(&ui)) return 0;
    if (dt_grid_targeting(ui)) return 0;

    const uint32_t bar = dt_inventory_live_bar();
    if (!bar || !dt_guest_readable(bar, DT_INV_ARRAY + 4u)) return 0;
    const uint32_t cap = wc3_rd32g(bar + DT_INV_CAP);
    if (!cap || cap > DT_INV_MAX_SLOTS) return 0;

    *bar_out = bar;
    return 1;
}

static int dt_inventory_has_item(uint32_t entry, uint32_t button)
{
    if (wc3_rd32g(entry + DT_INV_ENTRY_ITEM)) return 1;
    const uint32_t data = wc3_rd32g(button + DT_INV_BUTTON_DATA);
    if (!data || !dt_guest_readable(data, DT_INV_DATA_ITEM + 4u)) return 0;
    return wc3_rd32g(data + DT_INV_DATA_ITEM) != 0;
}

/*
 * Return the slot under the point, or -1.  need_item restricts the search to
 * occupied slots for the gesture source; the destination search accepts an
 * empty slot so a drag can move the item into it.  The rect is read without
 * the frame visibility test because the six inventory buttons stay laid out
 * even when an individual slot has no item icon.
 */
static int dt_inventory_slot_at(uint32_t bar, float nx, float ny,
                                uint32_t width, uint32_t height,
                                int need_item, uint32_t *button_out)
{
    if (button_out) *button_out = 0;
    if (!bar || !dt_guest_readable(bar, DT_INV_ARRAY + 4u)) return -1;
    const uint32_t cap = wc3_rd32g(bar + DT_INV_CAP);
    if (!cap || cap > DT_INV_MAX_SLOTS) return -1;
    const uint32_t array = wc3_rd32g(bar + DT_INV_ARRAY);
    if (!array || !dt_guest_readable(array, cap * 8u)) return -1;

    for (uint32_t i = 0; i < cap; i++) {
        const uint32_t entry = array + i * 8u;
        const uint32_t button = wc3_rd32g(entry + DT_INV_ENTRY_BUTTON);
        if (!button ||
            !dt_guest_readable(button, DT_INV_BUTTON_DATA + 4u)) {
            continue;
        }
        if (need_item && !dt_inventory_has_item(entry, button)) continue;

        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        if (!dt_console_rect_read(button, width, height, &left, &top,
                                  &right, &bottom)) {
            continue;
        }
        if (!wc3_dt_button_rect_hit(nx, ny, left, top, right, bottom)) {
            continue;
        }
        if (button_out) *button_out = button;
        return (int)i;
    }
    return -1;
}

/* A release over a live HUD panel is never a battlefield point.  The command
 * card, inventory bar and unit grid all overlap the field rectangle at the
 * bottom edge; without this exclusion a release on their top row would turn
 * an item drag into a world drop.
 *
 * Use the same gated rectangles as the controls layer and the field
 * recognizer.  In particular the minimap panel snapshot can hold a whole-HUD
 * or whole-screen frame while the game builds the HUD; the published
 * minimap-input rectangle applies wc3_dt_minimap_panel_plausible() and falls
 * back to the map frame, but a raw dt_rect_read() of g_minimap_panel_snapshot
 * would claim every release in the field as HUD. */
static int dt_inventory_hud_contains(float nx, float ny)
{
    return dt_field_hud_contains(nx, ny);
}

/*
 * Resolve the release through the pure release rule.  Same slot is a tap and
 * uses the item; another slot is a swap/move confirmed by a left click on
 * that slot; a field point is a drop confirmed by a left click at the world
 * position.  A HUD release cancels, and a tap that drifted out of its slot
 * still uses the item.  The destination rect is read once and supplies both
 * the decision and the native click centre.
 */
static void dt_inventory_finish(const Wc3DirectTouchEvent *ev,
                                uint32_t width, uint32_t height)
{
    const uint32_t bar = g_inv.bar;
    const uint32_t src_slot = g_inv.slot;
    const float down_x = g_inv.down_x;
    const float down_y = g_inv.down_y;

    /* The UI may have been replaced between DOWN and UP.  Never post a click
     * into a new inventory bar or a menu, and never start a move from a slot
     * that no longer holds an item. */
    uint32_t live_bar = 0;
    if (!dt_inventory_context(&live_bar) || live_bar != bar) {
        dt_trace("inv-context", src_slot, live_bar);
        dt_inventory_reset();
        return;
    }
    if (dt_inventory_slot_at(bar, down_x, down_y, width, height, 1,
                             NULL) != (int)src_slot) {
        dt_trace("inv-source", src_slot, 0);
        dt_inventory_reset();
        return;
    }

    uint32_t dest_button = 0;
    const int dest_slot = dt_inventory_slot_at(bar, ev->x, ev->y, width,
                                               height, 0, &dest_button);
    float dest_left = 0.0f;
    float dest_top = 0.0f;
    float dest_right = 0.0f;
    float dest_bottom = 0.0f;
    int dest_rect_ok = 0;
    if (dest_slot >= 0 && dest_button) {
        dest_rect_ok = dt_console_rect_read(dest_button, width, height,
                                            &dest_left, &dest_top,
                                            &dest_right, &dest_bottom);
    }

    const int tap_slop_ok = !wc3_dt_past_slop(down_x, down_y, ev->x, ev->y,
                                              DT_INV_TAP_SLOP);
    const int inside_field = dt_field_contains(ev->x, ev->y);
    const int inside_hud = dt_inventory_hud_contains(ev->x, ev->y);
    const Wc3DtInventoryRelease action =
        wc3_dt_inventory_release((int)src_slot, dest_slot, dest_rect_ok,
                                 tap_slop_ok, inside_field, inside_hud);
    dt_inventory_reset();

    switch (action) {
    case WC3_DT_INV_USE:
        dt_native_left_click(down_x, down_y);
        dt_trace("inv-tap", src_slot, 0);
        return;
    case WC3_DT_INV_MOVE_SLOT:
        dt_native_right_click(down_x, down_y);
        dt_native_left_click((dest_left + dest_right) * 0.5f,
                             (dest_top + dest_bottom) * 0.5f);
        dt_trace("inv-slot", src_slot, (uint32_t)dest_slot);
        return;
    case WC3_DT_INV_DROP_FIELD:
        dt_native_right_click(down_x, down_y);
        dt_native_left_click(ev->x, ev->y);
        dt_trace("inv-drop", src_slot, 0);
        return;
    case WC3_DT_INV_CANCEL:
    default:
        if (dest_slot >= 0 && !dest_rect_ok) {
            dt_trace("inv-dest-rect", src_slot, (uint32_t)dest_slot);
        } else if (inside_hud) {
            dt_trace("inv-hud", src_slot, 0);
        } else {
            dt_trace("inv-cancel", src_slot, 0);
        }
        return;
    }
}

int dt_inventory_pointer(const Wc3DirectTouchEvent *ev,
                         uint32_t width, uint32_t height)
{
    if (!ev || ev->route != WC3_DIRECT_TOUCH_ROUTE_NATIVE) return 0;

    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN: {
        if (g_inv.active) return 1;
        /* A grid gesture already owns the screen contact; let the grid
         * handler swallow this second DOWN instead of starting a second
         * gesture here. */
        if (dt_grid_gesture_active()) return 0;

        uint32_t bar = 0;
        if (!dt_inventory_context(&bar)) return 0;
        const int slot = dt_inventory_slot_at(bar, ev->x, ev->y, width,
                                              height, 1, NULL);
        if (slot < 0) return 0;

        g_inv.active = 1;
        g_inv.pointer = ev->pointer_id;
        g_inv.bar = bar;
        g_inv.slot = (uint32_t)slot;
        g_inv.down_x = ev->x;
        g_inv.down_y = ev->y;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_begin("inv-select", (uint32_t)slot, bar);
#endif
        dt_trace("inv-down", (uint32_t)slot, bar);
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        if (!g_inv.active || ev->pointer_id != g_inv.pointer) return 0;
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_UP:
        if (!g_inv.active || ev->pointer_id != g_inv.pointer) return 0;
        dt_inventory_finish(ev, width, height);
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_inv.active || ev->pointer_id != g_inv.pointer) return 0;
        dt_trace("inv-abort", g_inv.slot, 0);
        dt_inventory_reset();
        return 1;
    default:
        return 0;
    }
}

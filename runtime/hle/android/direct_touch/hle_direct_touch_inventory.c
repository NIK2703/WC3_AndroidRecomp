/*
 * hle_direct_touch_inventory.c - inventory item drag.
 *
 * The native inventory button registers 0x30065: a left click uses the item,
 * a right click takes it and enters move mode, and the next left click on a
 * slot or in the world puts it down.  Direct touch starts a gesture on an
 * occupied slot and replays those native steps in the same order: the right
 * click is posted the moment the finger leaves the source slot, the cursor
 * follows every later move, and UP posts exactly one left click (destination
 * slot, world point, or the source slot for a put-back).  Item use, swap,
 * drop and the target-mode bookkeeping then stay on the exact native path.
 *
 * Posting both clicks on UP was the old shape.  The guest had not dispatched
 * the right click yet, so the left click arrived in the same pump while the
 * right button was still marked down, and the release re-validated the source
 * slot and the target mode that a real drag has already changed.  The gesture
 * now commits at pickup and the release never re-reads the slot contents or
 * the target mode.
 *
 * Only the pointer that landed on the item owns the gesture.  A second DOWN
 * is swallowed with all its later phases; a recycled id closes the previous
 * contact (putting a taken item back) before the new one is classified.  The
 * gesture state is private to this unit.  Main guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* CInventoryBar slot entry: item holder at +0, CCommandButton* at +4; the
 * button data is at +0x190 and its item pointer at +0x5C0. */
#define DT_INV_ENTRY_ITEM 0x00000000u
#define DT_INV_DATA_ITEM  0x000005C0u

typedef struct {
    uint8_t active;
    /* The right click was posted and the item is on the cursor.  From here
     * on the release must post one confirming left click. */
    uint8_t picked;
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
    g_inv.picked = 0;
    g_inv.pointer = 0;
    g_inv.bar = 0;
    g_inv.slot = 0;
    g_inv.down_x = 0.0f;
    g_inv.down_y = 0.0f;
}

/* Resolve CInfoBar+0x148 -> CInventoryBar from an already chosen UI.  When
 * ui_window_ok is set, [ui, DT_UI_INFO_BAR + 4) is already known committed
 * (dt_live_ui_ready() just proved it) and the repeated host range query is
 * skipped; an unproven window still checks it exactly as before. */
static uint32_t dt_inventory_bar_from_ui(uint32_t ui, int ui_window_ok)
{
    if (!ui || (!ui_window_ok &&
                !dt_guest_readable(ui, DT_UI_INFO_BAR + 4u))) return 0;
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
    if (dt_grid_target_mode_window(ui, 1)) return 0;

    const uint32_t bar = dt_inventory_bar_from_ui(ui, 1);
    if (!bar || !dt_guest_readable(bar, DT_INV_ARRAY + 4u)) return 0;
    const uint32_t cap = wc3_rd32g(bar + DT_INV_CAP);
    if (!cap || cap > DT_INV_MAX_SLOTS) return 0;

    *bar_out = bar;
    return 1;
}

/* The same live inventory bar is still on screen.  This is the pickup gate:
 * nothing has been committed yet, so a bar rebuild must cancel instead of
 * taking an item from a stale slot.  The release cannot use it, because the
 * gesture itself takes the item off the bar and turns the target mode on. */
static int dt_inventory_bar_alive(uint32_t bar)
{
    uint32_t ui = 0;
    if (!bar || !dt_live_ui_ready(&ui) || !ui) return 0;
    return dt_inventory_bar_from_ui(ui, 1) == bar;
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
 * even when an individual slot has no item icon.  bar_window_ok says the
 * caller just validated [bar, bar + DT_INV_ARRAY + 4) in the same host
 * segment; the unproven path keeps the original bar guard. */
static int dt_inventory_slot_at(uint32_t bar, float nx, float ny,
                                uint32_t width, uint32_t height,
                                int need_item, int bar_window_ok,
                                uint32_t *button_out)
{
    if (button_out) *button_out = 0;
    if (!bar ||
        (!bar_window_ok && !dt_guest_readable(bar, DT_INV_ARRAY + 4u))) {
        return -1;
    }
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
        /* The button guard above already covers the frame rect window. */
        if (!dt_console_rect_read_known(button, width, height, &left, &top,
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

/* The button of one slot, without a rect test. */
static uint32_t dt_inventory_slot_button(uint32_t bar, int slot)
{
    if (!bar || slot < 0) return 0;
    if (!dt_guest_readable(bar, DT_INV_ARRAY + 4u)) return 0;
    const uint32_t cap = wc3_rd32g(bar + DT_INV_CAP);
    if (!cap || cap > DT_INV_MAX_SLOTS || (uint32_t)slot >= cap) return 0;
    const uint32_t array = wc3_rd32g(bar + DT_INV_ARRAY);
    if (!array || !dt_guest_readable(array, cap * 8u)) return 0;
    return wc3_rd32g(array + (uint32_t)slot * 8u + DT_INV_ENTRY_BUTTON);
}

/* Click the centre of one slot.  Returns 0 when the slot button or its rect
 * cannot be read; the caller then falls back to the stored press point. */
static int dt_inventory_click_slot(uint32_t bar, int slot,
                                   uint32_t width, uint32_t height)
{
    const uint32_t button = dt_inventory_slot_button(bar, slot);
    if (!button) return 0;
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    if (!dt_console_rect_read(button, width, height, &left, &top,
                              &right, &bottom)) {
        return 0;
    }
    dt_native_left_click((left + right) * 0.5f, (top + bottom) * 0.5f);
    return 1;
}

/* A contact that ended without a release.  A recycled pointer id proves the
 * game is live, so a taken item is put back before the new contact starts.
 * An explicit cancel is a UI/route transition (pause menu, profile switch,
 * surface loss); a click there could land in the new UI, so the gesture is
 * only forgotten and the next real click puts the item down. */
static void dt_inventory_abandon(int put_back, uint32_t width,
                                 uint32_t height)
{
    const int picked = g_inv.picked;
    const uint32_t bar = g_inv.bar;
    const int slot = (int)g_inv.slot;
    const float down_x = g_inv.down_x;
    const float down_y = g_inv.down_y;

    dt_inventory_reset();
    if (!picked || !put_back) return;

    uint32_t ui = 0;
    if (!dt_live_ui_ready(&ui)) {
        dt_trace("inv-cancel", (uint32_t)slot, 0);
        return;
    }
    if (!dt_inventory_click_slot(bar, slot, width, height)) {
        dt_native_left_click(down_x, down_y);
    }
    dt_trace("inv-abort", (uint32_t)slot, 0);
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
 * Resolve the release through the pure release rule and post exactly one
 * confirming click.  A gesture that never left the source slot is a tap and
 * uses the item.  A taken item is put down on the destination slot, at the
 * world point, or back into its source slot; a HUD release and a vanished
 * destination rect put it back, so the target mode always ends on UP.
 */
static void dt_inventory_finish(const Wc3DirectTouchEvent *ev,
                                uint32_t width, uint32_t height)
{
    const uint32_t bar = g_inv.bar;
    const int src_slot = (int)g_inv.slot;
    const int picked = g_inv.picked;
    const float down_x = g_inv.down_x;
    const float down_y = g_inv.down_y;

    uint32_t dest_button = 0;
    const int dest_slot = picked
        ? dt_inventory_slot_at(bar, ev->x, ev->y, width, height, 0, 0,
                               &dest_button)
        : -1;
    float dest_left = 0.0f;
    float dest_top = 0.0f;
    float dest_right = 0.0f;
    float dest_bottom = 0.0f;
    int dest_rect_ok = 0;
    if (dest_slot >= 0 && dest_button) {
        /* dt_inventory_slot_at() validated the destination button window. */
        dest_rect_ok = dt_console_rect_read_known(dest_button, width, height,
                                                  &dest_left, &dest_top,
                                                  &dest_right, &dest_bottom);
    }

    const int inside_field = dt_field_contains(ev->x, ev->y);
    const int inside_hud = dt_inventory_hud_contains(ev->x, ev->y);
    const Wc3DtInventoryRelease action =
        wc3_dt_inventory_release(picked, src_slot, dest_slot, dest_rect_ok,
                                 inside_field, inside_hud);

    /* A taken item is confirmed even though the target mode the gesture
     * created is live: dt_live_ui_ready() only proves the in-game UI is up.
     * A tap re-reads the bar because nothing was committed yet, so a bar
     * rebuild under the finger cannot click a new slot. */
    uint32_t ui = 0;
    const int ui_ready = action != WC3_DT_INV_CANCEL && dt_live_ui_ready(&ui);
    const int context_ok =
        ui_ready && (picked != 0 || dt_inventory_bar_from_ui(ui, 1) == bar);
    dt_inventory_reset();
    if (!context_ok) {
        dt_trace("inv-context", (uint32_t)src_slot, 0);
        return;
    }

    switch (action) {
    case WC3_DT_INV_USE:
        dt_native_left_click(down_x, down_y);
        dt_trace("inv-tap", (uint32_t)src_slot, 0);
        return;
    case WC3_DT_INV_MOVE_SLOT:
        dt_native_left_click((dest_left + dest_right) * 0.5f,
                             (dest_top + dest_bottom) * 0.5f);
        dt_trace("inv-slot", (uint32_t)src_slot, (uint32_t)dest_slot);
        return;
    case WC3_DT_INV_DROP_FIELD:
        dt_native_left_click(ev->x, ev->y);
        dt_trace("inv-drop", (uint32_t)src_slot, 0);
        return;
    case WC3_DT_INV_RETURN:
        if (!dt_inventory_click_slot(bar, src_slot, width, height)) {
            dt_native_left_click(down_x, down_y);
        }
        dt_trace("inv-return", (uint32_t)src_slot, 0);
        return;
    case WC3_DT_INV_CANCEL:
    default:
        return;
    }
}

int dt_inventory_pointer(const Wc3DirectTouchEvent *ev,
                         uint32_t width, uint32_t height)
{
    if (!ev || ev->route != WC3_DIRECT_TOUCH_ROUTE_NATIVE) return 0;

    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN: {
        if (g_inv.active) {
            /* A real second finger must not take over the gesture. */
            if (ev->pointer_id != g_inv.pointer) return 1;
            /* Android recycled the id: the previous contact ended without a
             * release.  Close it before this DOWN is classified, otherwise a
             * taken item stays on the cursor and the inventory is locked out
             * for the rest of the match. */
            dt_trace("inv-recycle", g_inv.slot, g_inv.picked);
            dt_inventory_abandon(1, width, height);
        }
        /* A grid gesture already owns the screen contact; let the grid
         * handler swallow this second DOWN instead of starting a second
         * gesture here. */
        if (dt_grid_gesture_active()) return 0;

        uint32_t bar = 0;
        if (!dt_inventory_context(&bar)) return 0;
        const int slot = dt_inventory_slot_at(bar, ev->x, ev->y, width,
                                              height, 1, 1, NULL);
        if (slot < 0) return 0;

        g_inv.active = 1;
        g_inv.picked = 0;
        g_inv.pointer = ev->pointer_id;
        g_inv.bar = bar;
        g_inv.slot = (uint8_t)slot;
        g_inv.down_x = ev->x;
        g_inv.down_y = ev->y;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_begin("inv-select", (uint32_t)slot, bar);
#endif
        dt_trace("inv-down", (uint32_t)slot, bar);
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_MOVE: {
        if (!g_inv.active) return 0;
        if (ev->pointer_id != g_inv.pointer) return 1;
        if (!g_inv.picked) {
            /* Stay a tap while the finger is still inside the source slot.
             * The first move out of it takes the item, exactly like the
             * native right click, so the guest dispatches the right click
             * before the confirming left click instead of after it. */
            const int slot = dt_inventory_slot_at(g_inv.bar, ev->x, ev->y,
                                                  width, height, 0, 0, NULL);
            if (slot == (int)g_inv.slot) return 1;
            if (!dt_inventory_bar_alive(g_inv.bar)) {
                dt_trace("inv-context", g_inv.slot, 0);
                dt_inventory_reset();
                return 1;
            }
            dt_native_right_click(g_inv.down_x, g_inv.down_y);
            g_inv.picked = 1;
            dt_trace("inv-pick", g_inv.slot, 0);
        }
        /* Keep the held item under the finger. */
        dt_native_move(ev->x, ev->y);
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_UP:
        if (!g_inv.active) return 0;
        if (ev->pointer_id != g_inv.pointer) return 1;
        dt_inventory_finish(ev, width, height);
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_inv.active) return 0;
        if (ev->pointer_id != g_inv.pointer) return 1;
        dt_inventory_abandon(0, width, height);
        return 1;
    default:
        return 0;
    }
}

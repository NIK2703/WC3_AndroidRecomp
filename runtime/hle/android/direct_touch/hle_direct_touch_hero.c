/*
 * hle_direct_touch_hero.c - hero-bar target gesture.
 *
 * The native hero bar selects a hero on a normal tap.  While a target mode is
 * live, a press on a visible hero icon is consumed here and the same 0x50065
 * unit-target event is applied on DOWN; the rest of that pointer is swallowed
 * so the native bar cannot process the tap twice.  The gesture state is
 * private to this unit.  Main guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

/* CStatBar links stored in one hero-bar slot.  The health bar is primary; the
 * mana bar covers a slot whose health bar has not been populated yet. */
#define DT_HERO_SLOT_HEALTH 0x000001CCu
#define DT_HERO_SLOT_MANA   0x000001D0u
#define DT_HERO_STAT_UNIT   0x00000154u

typedef struct {
    uint8_t active;
    uint8_t pointer;
    uint32_t unit;
} DtHeroGesture;

static DtHeroGesture g_hero;

void dt_hero_reset(void)
{
    g_hero.active = 0;
    g_hero.pointer = 0;
    g_hero.unit = 0;
}

/*
 * Resolve the CUnit shown by one hero-bar slot.  The hero-bar rebuild
 * 0x6F3C6E90 calls 0x6F3CE5E0(slot, unit), which stores the unit in each
 * stat bar through 0x6F3DABA0; CStatBar+0x154 is the live CUnit.  A hero
 * always has health, so the health bar is primary; the mana bar covers a
 * slot whose health bar has not been populated yet.  A dead or non-CUnit
 * pointer is rejected so the caller can leave the tap to the native path.
 */
static uint32_t dt_hero_slot_unit(uint32_t slot)
{
    if (!slot || !dt_guest_readable(slot, DT_HERO_SLOT_MANA + 4u)) return 0;

    uint32_t unit = 0;
    const uint32_t health = wc3_rd32g(slot + DT_HERO_SLOT_HEALTH);
    if (health && dt_guest_readable(health, DT_HERO_STAT_UNIT + 4u)) {
        unit = wc3_rd32g(health + DT_HERO_STAT_UNIT);
    }
    if (!unit) {
        const uint32_t mana = wc3_rd32g(slot + DT_HERO_SLOT_MANA);
        if (mana && dt_guest_readable(mana, DT_HERO_STAT_UNIT + 4u)) {
            unit = wc3_rd32g(mana + DT_HERO_STAT_UNIT);
        }
    }
    if (!unit || !dt_guest_readable(unit, 0x24u)) return 0;
    if (wc3_rd32g(unit + 0x0Cu) != DT_CLASS_UNIT) return 0;
    if (wc3_rd32g(unit + 0x20u) != 0) return 0;
    return unit;
}

/*
 * Return the CUnit shown by the visible hero-bar slot under the point, or 0.
 * The bar is a HUD frame in the fixed 0.8x0.6 DDC space; use the same
 * console scale as the portrait, minimap and beacon so the hit test compares
 * surface fractions.
 */
static uint32_t dt_hero_unit_at(float nx, float ny, uint32_t width,
                                uint32_t height, uint32_t *ui_out)
{
    if (ui_out) *ui_out = 0;

    uint32_t ui = 0;
    if (!dt_live_ui_ready_field(&ui, DT_UI_HERO_BAR)) return 0;
    const uint32_t bar = wc3_rd32g(ui + DT_UI_HERO_BAR);
    if (!bar || !dt_guest_readable(bar, DT_HERO_ROW_ARRAY + 4u)) return 0;
    const uint32_t row_array = wc3_rd32g(bar + DT_HERO_ROW_ARRAY);
    if (!row_array ||
        !dt_guest_readable(row_array, DT_HERO_ROWS * DT_HERO_ROW_STRIDE)) {
        return 0;
    }

    for (uint32_t row_index = 0; row_index < DT_HERO_ROWS; row_index++) {
        const uint32_t row = row_array + row_index * DT_HERO_ROW_STRIDE;
        const uint32_t buttons = wc3_rd32g(row + DT_HERO_ROW_BUTTONS);
        if (!buttons ||
            !dt_guest_readable(buttons, DT_HERO_ROW_SLOTS * 4u)) {
            continue;
        }
        const uint32_t slot = wc3_rd32g(buttons);
        if (!slot ||
            !dt_guest_readable(slot, DT_HERO_SLOT_VISIBLE + 4u) ||
            !wc3_rd32g(slot + DT_HERO_SLOT_VISIBLE)) {
            continue;
        }

        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        /* The slot guard above (DT_HERO_SLOT_VISIBLE + 4) covers the frame
         * rect window, so the read skips the duplicate host range query. */
        if (!dt_console_rect_read_known(slot, width, height, &left, &top,
                                        &right, &bottom)) {
            continue;
        }
        if (!wc3_dt_button_rect_hit(nx, ny, left, top, right, bottom)) {
            continue;
        }

        const uint32_t unit = dt_hero_slot_unit(slot);
        if (!unit) continue;
        if (ui_out) *ui_out = ui;
        return unit;
    }
    return 0;
}

/*
 * Consume a native-route press on a hero-bar icon while a target mode is
 * live.  A normal tap stays native: the hero bar's own click selects the
 * hero.  In target mode the native HUD path does not turn the icon into a
 * unit target, so apply the same 0x50065 target event the selected-unit grid
 * uses.  The rest of that pointer is consumed so the native bar cannot also
 * process the tap.
 */
int dt_hero_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                    uint32_t width, uint32_t height)
{
    if (!c || !ev || ev->route != WC3_DIRECT_TOUCH_ROUTE_NATIVE) return 0;

    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN: {
        if (g_hero.active) return 1;

        uint32_t ui = 0;
        const uint32_t unit =
            dt_hero_unit_at(ev->x, ev->y, width, height, &ui);
        if (!unit) return 0;

        /* dt_hero_unit_at() resolved ui through dt_live_ui_ready(), whose
         * committed window [ui, DT_UI_INFO_BAR + 4) covers the target-mode
         * words, and it makes no guest call between them. */
        const uint32_t target = dt_grid_target_mode_window(ui, 1);
        if (!target) return 0;

        /* The hero bar stores a CUnit, not a handle holder.  Heroes keep the
         * UI subobject the native validation walks, so recover the holder
         * from it; if that fails the unit cannot be a native target. */
        const uint32_t holder = dt_unit_holder(c, unit);
        if (!holder) {
            dt_trace("hero-target-skip", unit, 0);
            return 0;
        }
        dt_grid_target(c, target, holder, unit);
        g_hero.active = 1;
        g_hero.pointer = ev->pointer_id;
        g_hero.unit = unit;
        dt_trace("hero-target", unit, target);
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        if (!g_hero.active || ev->pointer_id != g_hero.pointer) return 0;
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_UP:
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_hero.active || ev->pointer_id != g_hero.pointer) return 0;
        dt_trace("hero-up", g_hero.unit, ev->kind);
        dt_hero_reset();
        return 1;
    default:
        return 0;
    }
}

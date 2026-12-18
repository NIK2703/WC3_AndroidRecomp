/*
 * hle_direct_touch_rects.c - HUD geometry snapshots for direct touch.
 *
 * The guest thread publishes the visible HUD rectangles here; the Android
 * input thread reads them through the public lock-free getters.  This unit
 * also owns the CFrame -> surface conversion shared by the gesture core.
 * It performs guest reads only on the guest thread and never calls guest
 * code.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

#include <math.h>

/* Portrait and minimap frame snapshots, surface-normalised.  The guest thread
 * is the only writer; the Android input thread reads them through
 * wc3_hle_direct_touch_portrait_rect()/wc3_hle_direct_touch_minimap_rect().
 * A seqlock keeps the four floats consistent without sharing a host lock
 * across threads. */
typedef struct {
    uint32_t seq;
    uint32_t rect[4];
} DtRectSnapshot;

static DtRectSnapshot g_portrait_snapshot;
static DtRectSnapshot g_minimap_snapshot;
/* Full minimap panel (CGameUI+0x41C), including the Minimap* button row.
 * Published on the guest thread so the controls layer can claim the whole
 * panel before the field recognizer turns a button press into a long press. */
static DtRectSnapshot g_minimap_panel_snapshot;
/* The beacon button (MinimapSignal) is a separate frame.  Publishing its
 * rectangle lets the controls layer force a press on the button to the raw
 * NATIVE route even if the button overlaps the field rectangle; the guest
 * service then claims the gesture before posting any native mouse button. */
static DtRectSnapshot g_beacon_snapshot;
/* The command card's top row overlaps the field rectangle (the card starts
 * at 0.7817 and the field ends at 0.85), so the controls layer needs the
 * card rect to claim the press for NATIVE before the field recognizer sees
 * it.  Published in surface coordinates, like the beacon snapshot. */
static DtRectSnapshot g_command_snapshot;
/* The selected-unit grid's top row overlaps the field rectangle, so the
 * controls layer needs the union of the visible cell rectangles to claim a
 * unit tap for NATIVE before the field recognizer turns it into a world
 * selection.  Published in surface coordinates. */
static DtRectSnapshot g_grid_snapshot;
/* The union of the live inventory slot-button rectangles.  The bar sits left
 * of the command card and its top row overlaps the field rectangle (the
 * inventory top row centre is around y 0.8355, inside the field bottom 0.85),
 * so the controls layer must claim a press inside this union for the raw
 * NATIVE route before the field recognizer sees it.  The same union is the
 * HUD exclusion for an item-drag release: a point over the bar is never a
 * battlefield drop. */
static DtRectSnapshot g_inventory_snapshot;
/* The union of the visible hero-bar slot rectangles.  The bar is anchored in
 * the upper-left and its bottom slots overlap the field rectangle on short
 * surfaces; the controls layer claims the union for NATIVE before the field
 * recognizer.  The guest hero handler then applies a target order when a
 * target mode is live. */
static DtRectSnapshot g_hero_snapshot;
/* CPeonBar's idle-worker icon.  Its top edge overlaps the field rectangle,
 * so the controls layer needs the frame rect to claim the press for NATIVE
 * before the field recognizer turns it into a world selection.  Published in
 * surface coordinates, like the command card and the hero-bar union. */
static DtRectSnapshot g_peon_snapshot;

static void dt_rect_publish(DtRectSnapshot *snap, float left, float top,
                            float right, float bottom)
{
    const uint32_t bl = dt_bits(left);
    const uint32_t bt = dt_bits(top);
    const uint32_t br = dt_bits(right);
    const uint32_t bb = dt_bits(bottom);
    const uint32_t seq = __atomic_load_n(&snap->seq, __ATOMIC_RELAXED);
    /* The guest thread is the only writer.  Readers never change a slot, so
     * an unchanged rectangle already has a complete published snapshot and
     * does not need a new odd/even sequence or cache-line invalidation on the
     * input thread. */
    if ((seq & 1u) == 0u &&
        __atomic_load_n(&snap->rect[0], __ATOMIC_RELAXED) == bl &&
        __atomic_load_n(&snap->rect[1], __ATOMIC_RELAXED) == bt &&
        __atomic_load_n(&snap->rect[2], __ATOMIC_RELAXED) == br &&
        __atomic_load_n(&snap->rect[3], __ATOMIC_RELAXED) == bb)
        return;
    __atomic_store_n(&snap->seq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&snap->rect[0], bl, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->rect[1], bt, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->rect[2], br, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->rect[3], bb, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->seq, seq + 2u, __ATOMIC_RELEASE);
}

static int dt_rect_read(const DtRectSnapshot *snap, float *left, float *top,
                        float *right, float *bottom)
{
    if (!left || !top || !right || !bottom) return 0;
    for (int attempt = 0; attempt < 4; attempt++) {
        const uint32_t seq1 =
            __atomic_load_n(&snap->seq, __ATOMIC_ACQUIRE);
        if (seq1 & 1u) continue;
        const uint32_t l =
            __atomic_load_n(&snap->rect[0], __ATOMIC_RELAXED);
        const uint32_t t =
            __atomic_load_n(&snap->rect[1], __ATOMIC_RELAXED);
        const uint32_t r =
            __atomic_load_n(&snap->rect[2], __ATOMIC_RELAXED);
        const uint32_t b =
            __atomic_load_n(&snap->rect[3], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t seq2 =
            __atomic_load_n(&snap->seq, __ATOMIC_RELAXED);
        if (seq1 != seq2 || (seq2 & 1u)) continue;

        const float fl = dt_float(l);
        const float ft = dt_float(t);
        const float fr = dt_float(r);
        const float fb = dt_float(b);
        if (!(fr > fl) || !(fb > ft)) return 0;
        *left = fl;
        *top = ft;
        *right = fr;
        *bottom = fb;
        return 1;
    }
    return 0;
}

static void dt_portrait_publish(float left, float top, float right,
                                float bottom)
{
    dt_rect_publish(&g_portrait_snapshot, left, top, right, bottom);
}

static void dt_minimap_publish(float left, float top, float right,
                               float bottom)
{
    dt_rect_publish(&g_minimap_snapshot, left, top, right, bottom);
}

static void dt_minimap_panel_publish(float left, float top, float right,
                                     float bottom)
{
    dt_rect_publish(&g_minimap_panel_snapshot, left, top, right, bottom);
}

static void dt_beacon_publish(float left, float top, float right,
                              float bottom)
{
    dt_rect_publish(&g_beacon_snapshot, left, top, right, bottom);
}

static void dt_command_publish(float left, float top, float right,
                               float bottom)
{
    dt_rect_publish(&g_command_snapshot, left, top, right, bottom);
}

static void dt_grid_publish(float left, float top, float right,
                            float bottom)
{
    dt_rect_publish(&g_grid_snapshot, left, top, right, bottom);
}

static void dt_inventory_publish(float left, float top, float right,
                                 float bottom)
{
    dt_rect_publish(&g_inventory_snapshot, left, top, right, bottom);
}

static void dt_hero_publish(float left, float top, float right,
                            float bottom)
{
    dt_rect_publish(&g_hero_snapshot, left, top, right, bottom);
}

static void dt_peon_publish(float left, float top, float right,
                            float bottom)
{
    dt_rect_publish(&g_peon_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_portrait_rect(float *left, float *top,
                                       float *right, float *bottom)
{
    return dt_rect_read(&g_portrait_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_minimap_rect(float *left, float *top,
                                      float *right, float *bottom)
{
    return dt_rect_read(&g_minimap_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_minimap_input_rect(float *left, float *top,
                                            float *right, float *bottom)
{
    float ml = 0.0f;
    float mt = 0.0f;
    float mr = 0.0f;
    float mb = 0.0f;
    if (!dt_rect_read(&g_minimap_snapshot, &ml, &mt, &mr, &mb)) return 0;

    /* The published panel frame is authoritative: it includes the button row
     * above the map image, which the console-derived rect missed. */
    float pl = 0.0f;
    float pt = 0.0f;
    float pr = 0.0f;
    float pb = 0.0f;
    if (dt_rect_read(&g_minimap_panel_snapshot, &pl, &pt, &pr, &pb) &&
        wc3_dt_minimap_panel_plausible(pl, pt, pr, pb, ml, mt, mr, mb)) {
        *left = pl;
        *top = pt;
        *right = pr;
        *bottom = pb;
        return 1;
    }

    float cl = 0.0f;
    float ct = 0.0f;
    float cr = 0.0f;
    float cb = 0.0f;
    const int console_valid =
        dt_rect_read(&g_command_snapshot, &cl, &ct, &cr, &cb);
    if (!wc3_dt_minimap_input_rect(ml, mt, mr, mb, console_valid, ct,
                                   left, top, right, bottom))
        return 0;

    /* Extend the gate to the MinimapSignal button.  Its frame is resolved by
     * native ID, so this is exact geometry rather than a margin guess; the
     * adjacency check rejects a stray frame with the same ID. */
    float bl = 0.0f;
    float bt = 0.0f;
    float br = 0.0f;
    float bb = 0.0f;
    if (dt_rect_read(&g_beacon_snapshot, &bl, &bt, &br, &bb) &&
        wc3_dt_minimap_beacon_plausible(bl, bt, br, bb, ml, mt, mr, mb)) {
        wc3_dt_minimap_input_union(left, top, right, bottom,
                                   bl, bt, br, bb);
    }
    return 1;
}

int wc3_hle_direct_touch_beacon_rect(float *left, float *top,
                                     float *right, float *bottom)
{
    return dt_rect_read(&g_beacon_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_command_rect(float *left, float *top,
                                      float *right, float *bottom)
{
    return dt_rect_read(&g_command_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_grid_rect(float *left, float *top,
                                   float *right, float *bottom)
{
    return dt_rect_read(&g_grid_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_inventory_rect(float *left, float *top,
                                        float *right, float *bottom)
{
    return dt_rect_read(&g_inventory_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_hero_rect(float *left, float *top,
                                   float *right, float *bottom)
{
    return dt_rect_read(&g_hero_snapshot, left, top, right, bottom);
}

int wc3_hle_direct_touch_peon_rect(float *left, float *top,
                                   float *right, float *bottom)
{
    return dt_rect_read(&g_peon_snapshot, left, top, right, bottom);
}

/*
 * Read a frame subobject rect in surface-normalised form.  The native layout
 * builds the rect from anchor fractions; depending on the UI path it is
 * either already 0..1 or in guest client pixels.  Detect the pixel form by
 * its magnitude, normalise it against the guest client size, and clamp both
 * forms to the surface.
 *
 * The CFrame rect at +0x44 is stored as {top, left, bottom, right}, not as
 * the Win32 {left, top, right, bottom}.  The native hit test 0x6F1111C0
 * compares x against +0x48/+0x50 and y against +0x44/+0x4C; 0x6F074010
 * builds the pick event with x at +0x24 and y at +0x28 (scaled by 0.8/0.6
 * for the 800x600 game space), and 0x6F385B80 passes +0x24 as the first
 * Pick argument.  Reading the fields in Win32 order transposes every HUD
 * rectangle and makes the minimap, portrait, grid and command gates miss.
 */
static int dt_frame_rect_read_in_range(uint32_t frame, uint32_t width,
                                        uint32_t height, float *out_left,
                                        float *out_top, float *out_right,
                                        float *out_bottom)
{
    float t = dt_float(wc3_rd32g(frame + DT_FRAME_RECT + 0u));
    float l = dt_float(wc3_rd32g(frame + DT_FRAME_RECT + 4u));
    float b = dt_float(wc3_rd32g(frame + DT_FRAME_RECT + 8u));
    float r = dt_float(wc3_rd32g(frame + DT_FRAME_RECT + 12u));
    if (!isfinite(l) || !isfinite(t) || !isfinite(r) || !isfinite(b) ||
        !(r > l) || !(b > t)) {
        return 0;
    }
    if (r > 1.5f || b > 1.5f) {
        if (width <= 1u || height <= 1u) return 0;
        l /= (float)width;
        r /= (float)width;
        t /= (float)height;
        b /= (float)height;
    }
    l = dt_clamp01(l);
    t = dt_clamp01(t);
    r = dt_clamp01(r);
    b = dt_clamp01(b);
    if (!(r > l) || !(b > t)) return 0;
    /* The guest frame rect is stored in the native bottom-left space (the
     * native event producer's y origin is bottom-left), while the overlay
     * touch coordinates are top-left.  Report the rect in the overlay space
     * so every HUD hit-test and the published controls gates compare the
     * same y axis. */
    *out_left = l;
    *out_top = 1.0f - b;
    *out_right = r;
    *out_bottom = 1.0f - t;
    return 1;
}

int dt_frame_rect_read(uint32_t frame, uint32_t width, uint32_t height,
                       float *out_left, float *out_top, float *out_right,
                       float *out_bottom)
{
    if (!dt_guest_readable(frame, DT_FRAME_RECT + 20u)) return 0;
    return dt_frame_rect_read_in_range(frame, width, height, out_left,
                                       out_top, out_right, out_bottom);
}

/* Same rect, but only when the frame is visible.  The portrait, minimap and
 * selected-unit grid use this; inventory slot buttons are laid out and
 * clickable even when an individual slot has no item, so their lookup reads
 * the rect without the visibility gate. */
static int dt_frame_rect_snapshot_in_range(uint32_t frame, uint32_t width,
                                           uint32_t height, float *out_left,
                                           float *out_top,
                                           float *out_right,
                                           float *out_bottom)
{
    if (wc3_rd32g(frame + DT_FRAME_VISIBLE) == 0) return 0;
    return dt_frame_rect_read_in_range(frame, width, height, out_left,
                                       out_top, out_right, out_bottom);
}

static int dt_frame_rect_snapshot(uint32_t frame, uint32_t width,
                                  uint32_t height, float *out_left,
                                  float *out_top, float *out_right,
                                  float *out_bottom)
{
    if (!dt_guest_readable(frame, DT_FRAME_RECT + 20u)) return 0;
    return dt_frame_rect_snapshot_in_range(frame, width, height, out_left,
                                           out_top, out_right, out_bottom);
}

/* The command card, inventory and selected-unit grid are console-space
 * frames; the minimap, portrait and beacon are full-surface frames.  These
 * wrappers apply the console scale to the former so hit-tests and synthetic
 * clicks use surface fractions, the same axis as the touch events. */
int dt_console_rect_read(uint32_t frame, uint32_t width, uint32_t height,
                         float *out_left, float *out_top, float *out_right,
                         float *out_bottom)
{
    if (!dt_frame_rect_read(frame, width, height, out_left, out_top,
                            out_right, out_bottom)) {
        return 0;
    }
    wc3_dt_console_rect_scale(out_left, out_top, out_right, out_bottom);
    return 1;
}

static int dt_console_rect_read_in_range(uint32_t frame, uint32_t width,
                                         uint32_t height, float *out_left,
                                         float *out_top, float *out_right,
                                         float *out_bottom)
{
    if (!dt_frame_rect_read_in_range(frame, width, height, out_left,
                                     out_top, out_right, out_bottom)) {
        return 0;
    }
    wc3_dt_console_rect_scale(out_left, out_top, out_right, out_bottom);
    return 1;
}

int dt_console_rect_read_known(uint32_t frame, uint32_t width,
                               uint32_t height, float *out_left,
                               float *out_top, float *out_right,
                               float *out_bottom)
{
    return dt_console_rect_read_in_range(frame, width, height, out_left,
                                         out_top, out_right, out_bottom);
}

static int dt_console_rect_snapshot_in_range(uint32_t frame, uint32_t width,
                                             uint32_t height,
                                             float *out_left,
                                             float *out_top,
                                             float *out_right,
                                             float *out_bottom)
{
    if (!dt_frame_rect_snapshot_in_range(frame, width, height, out_left,
                                         out_top, out_right, out_bottom)) {
        return 0;
    }
    wc3_dt_console_rect_scale(out_left, out_top, out_right, out_bottom);
    return 1;
}

static int dt_console_rect_snapshot(uint32_t frame, uint32_t width,
                                    uint32_t height, float *out_left,
                                    float *out_top, float *out_right,
                                    float *out_bottom)
{
    if (!dt_frame_rect_snapshot(frame, width, height, out_left, out_top,
                                out_right, out_bottom)) {
        return 0;
    }
    wc3_dt_console_rect_scale(out_left, out_top, out_right, out_bottom);
    return 1;
}

/*
 * Publish the visible portrait frame.  The portrait handler ignores the
 * frame while [portrait+0x260] is non-zero, so an empty rect keeps direct
 * touch from claiming a portrait the game itself would not follow.
 */
static void dt_portrait_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                                 int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_PORTRAIT, 4u))) {
        dt_portrait_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t portrait = wc3_rd32g(ui + DT_UI_PORTRAIT);
    if (!portrait ||
        !dt_guest_readable(portrait, DT_PORTRAIT_OFF + 4u) ||
        wc3_rd32g(portrait + DT_PORTRAIT_OFF) != 0) {
        /* The native handler treats a non-zero flag as "portrait off"
         * (0x6F3C203F); do not claim a frame the game itself ignores. */
        dt_portrait_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    /* CFrame+0x44 is the game's fixed 0.8x0.6 DDC space for every HUD frame
     * (0x6F193532), not a surface fraction.  Apply the same scale as the
     * command card and the signal button; publishing the raw rect would put
     * the portrait on top of the Minimap* button column. */
    /* The +0x260+4 check above already covers the +0xB4 frame window and its
     * visibility flag. */
    if (!dt_console_rect_snapshot_in_range(portrait + DT_PORTRAIT_FRAME,
                                           width, height, &l, &t, &r, &b)) {
        dt_portrait_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_portrait_publish(l, t, r, b);
}

/*
 * Publish the visible minimap frame.  [CGameUI+0x3C0] is the CMinimap
 * object; the visible frame is its +0xB4 subobject, anchored to the minimap
 * container at CGameUI+0x41C.  The primary object's +0x44 rect is not the
 * sized minimap frame, so read the subobject, matching the portrait layout.
 */
static void dt_minimap_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                                int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_MINIMAP, 4u))) {
        dt_minimap_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t minimap = wc3_rd32g(ui + DT_UI_MINIMAP);
    if (!minimap) {
        dt_minimap_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    /* The map image is a DDC-space HUD frame like the signal button.  Its
     * raw +0x44 rect must be scaled to surface fractions; without the scale
     * the input gate is narrower and lower than the visible map, so panel
     * edges and the button column leak into the FIELD route. */
    if (!dt_console_rect_snapshot(minimap + DT_MINIMAP_FRAME, width, height,
                                  &l, &t, &r, &b)) {
        dt_minimap_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_minimap_publish(l, t, r, b);
}

/*
 * The native camera handler maps CGameUI+0x41C (the full panel), not the
 * +0xB4 map image.  The panel also hosts the MinimapSignal/Terrain/Colors/
 * Creeps buttons above the image; those presses must be claimed before the
 * field recognizer can turn them into a long press.  Read the panel rect from
 * the frame itself instead of deriving it from the command bar top.
 */
static void dt_minimap_panel_snapshot(uint32_t ui, uint32_t width,
                                      uint32_t height, int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_MINIMAP_CONTAINER, 4u))) {
        dt_minimap_panel_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t panel = wc3_rd32g(ui + DT_UI_MINIMAP_CONTAINER);
    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    /* CGameUI+0x41C points at the panel object, not at a CFrame: like the
     * CMinimap object it embeds its frame at +0xB4.  The panel is a layout
     * container, so its own visible flag can be clear even though its rect
     * is live; wc3_dt_minimap_panel_plausible() gates the result. */
    if (panel &&
        dt_console_rect_read(panel + DT_MINIMAP_FRAME, width, height,
                             &l, &t, &r, &b) &&
        r > l && b > t) {
        dt_minimap_panel_publish(l, t, r, b);
        return;
    }
    if (panel &&
        dt_console_rect_snapshot(panel, width, height, &l, &t, &r, &b) &&
        r > l && b > t) {
        dt_minimap_panel_publish(l, t, r, b);
        return;
    }
    dt_minimap_panel_publish(0.0f, 0.0f, 0.0f, 0.0f);
}

/* CGameUI+0x3C0 is the live CMinimap.  The world->screen matrix used by
 * AddSignal is at +0x750.  Require the whole matrix window so a half-built
 * object is not mistaken for a usable minimap. */
uint32_t dt_minimap_object(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui + DT_UI_MINIMAP, 4u)) return 0;
    const uint32_t minimap = wc3_rd32g(ui + DT_UI_MINIMAP);
    if (!minimap ||
        !dt_guest_readable(minimap,
                           DT_MINIMAP_MATRIX + DT_MINIMAP_MATRIX_SIZE)) {
        return 0;
    }
    return minimap;
}

/* Snapshot path: the caller already proved ui and [ui, ui + DT_UI_MINIMAP_CONTAINER
 * + 4) committed, which covers CGameUI+0x3C0 and +0x408.  The minimap object
 * is a separate allocation and keeps its full matrix readability check; the
 * signal button keeps its frame guard inside dt_console_rect_snapshot(). */
static int dt_beacon_signal_rect_in_ui(uint32_t ui, uint32_t width,
                                       uint32_t height, float *left,
                                       float *top, float *right,
                                       float *bottom)
{
    const uint32_t minimap = wc3_rd32g(ui + DT_UI_MINIMAP);
    if (!minimap ||
        !dt_guest_readable(minimap,
                           DT_MINIMAP_MATRIX + DT_MINIMAP_MATRIX_SIZE)) {
        return 0;
    }
    const uint32_t button = wc3_rd32g(ui + DT_UI_SIGNAL_BUTTON);
    if (!button) return 0;

    /* Keep a stale button pointer from claiming a menu/loading touch after
     * the HUD has gone away. */
    float ml = 0.0f;
    float mt = 0.0f;
    float mr = 0.0f;
    float mb = 0.0f;
    if (!wc3_hle_direct_touch_minimap_rect(&ml, &mt, &mr, &mb)) return 0;

    /* CFrame+0x44 stores the rect in the game's 0.8x0.6 DDC space, with Y
     * growing up from the bottom of the root frame.  dt_console_rect_snapshot
     * flips it and applies the native 0.8/0.6 scale, giving the same surface
     * fractions the touch events use. */
    const int ok = dt_console_rect_snapshot(button, width, height,
                                            left, top, right, bottom);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        static uint32_t last_button = 0;
        if (button != last_button || !ok) {
            last_button = button;
            dt_log("beacon-frame button=%08X ui=%08X rect=%d "
                   "(%.4f,%.4f..%.4f,%.4f)",
                   button, ui, ok, *left, *top, *right, *bottom);
        }
    }
#endif
    return ok;
}

int dt_beacon_signal_rect(uint32_t width, uint32_t height, float *left,
                          float *top, float *right, float *bottom)
{
    if (!dt_minimap_object()) return 0;

    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui + DT_UI_SIGNAL_BUTTON, 4u)) return 0;

    /* The native constructor 0x6F36D890 stores the MinimapSignal button as a
     * CFrame directly in CGameUI+0x408; the signal textures are applied to
     * that frame at 0x6F36D9A1..D9EA.  It hangs off the +0x3D4 button
     * container under the +0x428 console frame, not off the minimap image
     * (+0xB4) or the +0x41C panel.  Walking those trees with a control-ID
     * scan only matched a false 0x47 deep in the world tree, and doing it on
     * every pointer event stalled the guest thread. */
    return dt_beacon_signal_rect_in_ui(ui, width, height, left, top, right,
                                       bottom);
}

/*
 * Publish the visible signal button.  The controls layer forces a touch that
 * starts on it to the raw NATIVE route so a beacon gesture never enters the
 * field recognizer, even when the button overlaps the field rectangle.
 */
static void dt_beacon_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                               int ui_ready)
{
    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    const int ok = ui_ready
        ? dt_beacon_signal_rect_in_ui(ui, width, height, &l, &t, &r, &b)
        : dt_beacon_signal_rect(width, height, &l, &t, &r, &b);
    if (!ok) {
        dt_beacon_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_beacon_publish(l, t, r, b);
}

/*
 * Publish the visible command bar in surface coordinates.  The card's top
 * row overlaps the field rectangle (the card starts at 0.7817 and the field
 * ends at 0.85), so the controls layer must claim a press inside the card
 * for the raw NATIVE route before the field recognizer can turn it into a
 * world tap.  CFrame+0x44 is console-local; dt_console_rect_read() applies
 * the 0.8x0.6 transform and returns surface fractions.
 */
static void dt_command_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                                int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_COMMAND_BAR, 4u))) {
        dt_command_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t bar = wc3_rd32g(ui + DT_UI_COMMAND_BAR);
    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    if (!bar || !dt_console_rect_read(bar, width, height, &l, &t, &r, &b)) {
        dt_command_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_command_publish(l, t, r, b);
}

/*
 * Resolve the active grid's rows, columns and row array.  The controls gate
 * snapshot and the pointer hit test share this check so they cannot disagree
 * about whether the panel is live and visible.
 */
static int dt_grid_layout_impl(uint32_t ui, uint32_t *rows_out,
                               uint32_t *cols_out, uint32_t *row_array_out,
                               int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_INFO_BAR, 4u))) return 0;
    const uint32_t infobar = wc3_rd32g(ui + DT_UI_INFO_BAR);
    if (!infobar || !dt_guest_readable(infobar + DT_INFO_GROUP, 4u)) return 0;
    const uint32_t group = wc3_rd32g(infobar + DT_INFO_GROUP);
    if (!group || !dt_guest_readable(group, DT_GROUP_ACTIVE_GRID + 4u) ||
        !wc3_rd32g(group + DT_GROUP_VISIBLE)) {
        return 0;
    }
    const uint32_t grid = wc3_rd32g(group + DT_GROUP_ACTIVE_GRID);
    if (!grid || !dt_guest_readable(grid, DT_GRID_ROW_ARRAY + 4u) ||
        !wc3_rd32g(grid + DT_GRID_VISIBLE)) {
        return 0;
    }
    const uint32_t rows = wc3_rd32g(grid + DT_GRID_ROWS);
    const uint32_t cols = wc3_rd32g(grid + DT_GRID_COLS);
    if (!rows || !cols || rows > DT_GRID_MAX_ROWS ||
        cols > DT_GRID_MAX_COLS) {
        return 0;
    }
    const uint32_t row_array = wc3_rd32g(grid + DT_GRID_ROW_ARRAY);
    if (!row_array ||
        !dt_guest_readable(row_array, rows * DT_GRID_ROW_STRIDE)) {
        return 0;
    }
    *rows_out = rows;
    *cols_out = cols;
    *row_array_out = row_array;
    return 1;
}

int dt_grid_layout_window(uint32_t ui, uint32_t *rows_out,
                          uint32_t *cols_out, uint32_t *row_array_out,
                          int ui_window_ok)
{
    return dt_grid_layout_impl(ui, rows_out, cols_out, row_array_out,
                               ui_window_ok);
}

int dt_grid_layout(uint32_t ui, uint32_t *rows_out, uint32_t *cols_out,
                   uint32_t *row_array_out)
{
    return dt_grid_layout_impl(ui, rows_out, cols_out, row_array_out, 0);
}

/*
 * Publish the union of the visible selected-unit cell rectangles.  The grid
 * frame's own +0x44 rect is not used here: the cells are the clickable
 * geometry, and their union is exactly the area the controls layer must keep
 * out of the field recognizer.  A hidden group/grid publishes an empty rect.
 */
static void dt_grid_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                             int ui_ready)
{
    uint32_t rows = 0;
    uint32_t cols = 0;
    uint32_t row_array = 0;
    if (!dt_grid_layout_impl(ui, &rows, &cols, &row_array, ui_ready)) {
        dt_grid_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    Wc3DtRect union_rect = {0.0f, 0.0f, 0.0f, 0.0f};
    for (uint32_t row_index = 0; row_index < rows; row_index++) {
        const uint32_t row = row_array + row_index * DT_GRID_ROW_STRIDE;
        const uint32_t buttons = wc3_rd32g(row + DT_GRID_ROW_BUTTONS);
        if (!buttons || !dt_guest_readable(buttons, cols * 4u)) continue;
        for (uint32_t col = 0; col < cols; col++) {
            const uint32_t button = wc3_rd32g(buttons + col * 4u);
            /* The gate claims every visible cell, including one whose unit
             * field is currently stale: the hit test will reject that cell,
             * but the press must still not fall through to the field. */
            if (!button ||
                !dt_guest_readable(button, DT_GRID_BUTTON_VISIBLE + 4u) ||
                !wc3_rd32g(button + DT_GRID_BUTTON_VISIBLE)) {
                continue;
            }
            Wc3DtRect cell = {0.0f, 0.0f, 0.0f, 0.0f};
            if (!dt_console_rect_read_in_range(button, width, height,
                                               &cell.left, &cell.top,
                                               &cell.right, &cell.bottom)) {
                continue;
            }
            wc3_dt_rect_union(&union_rect, &cell);
        }
    }
    if (!(union_rect.right > union_rect.left) ||
        !(union_rect.bottom > union_rect.top)) {
        dt_grid_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_grid_publish(union_rect.left, union_rect.top, union_rect.right,
                    union_rect.bottom);
}

/*
 * Publish the union of the inventory slot-button rectangles.  Empty slots
 * keep their buttons and rects, so the gate also claims a press on an empty
 * slot instead of letting the field recognizer turn it into a world click.
 * The bar's own frame rect is not used: the buttons are the clickable
 * geometry and their union is what dt_inventory_slot_at() hit-tests.
 */
static void dt_inventory_snapshot(uint32_t ui, uint32_t width,
                                  uint32_t height, int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_INFO_BAR, 4u))) {
        dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t infobar = wc3_rd32g(ui + DT_UI_INFO_BAR);
    if (!infobar || !dt_guest_readable(infobar + DT_INFO_INVENTORY, 4u)) {
        dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t bar = wc3_rd32g(infobar + DT_INFO_INVENTORY);
    if (!bar || !dt_guest_readable(bar, DT_INV_ARRAY + 4u)) {
        dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t cap = wc3_rd32g(bar + DT_INV_CAP);
    const uint32_t array = wc3_rd32g(bar + DT_INV_ARRAY);
    if (!cap || cap > DT_INV_MAX_SLOTS || !array ||
        !dt_guest_readable(array, cap * 8u)) {
        dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    Wc3DtRect union_rect = {0.0f, 0.0f, 0.0f, 0.0f};
    for (uint32_t i = 0; i < cap; i++) {
        const uint32_t button =
            wc3_rd32g(array + i * 8u + DT_INV_ENTRY_BUTTON);
        if (!button ||
            !dt_guest_readable(button, DT_INV_BUTTON_DATA + 4u)) {
            continue;
        }
        Wc3DtRect cell = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!dt_console_rect_read_in_range(button, width, height,
                                           &cell.left, &cell.top,
                                           &cell.right, &cell.bottom)) {
            continue;
        }
        wc3_dt_rect_union(&union_rect, &cell);
    }
    if (!(union_rect.right > union_rect.left) ||
        !(union_rect.bottom > union_rect.top)) {
        dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_inventory_publish(union_rect.left, union_rect.top, union_rect.right,
                         union_rect.bottom);
}

/*
 * Publish the union of the visible hero-bar slot rectangles.  The bar is a
 * HUD frame in the fixed 0.8x0.6 DDC space, so the slot's own +0x44 rect is
 * scaled to surface fractions like the portrait and minimap.  A slot with
 * +0x90 clear is empty or hidden and contributes no area; the guest handler
 * separately resolves the unit when a target mode is live.
 */
static void dt_hero_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                             int ui_ready)
{
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_HERO_BAR, 4u))) {
        dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t bar = wc3_rd32g(ui + DT_UI_HERO_BAR);
    if (!bar || !dt_guest_readable(bar, DT_HERO_ROW_ARRAY + 4u)) {
        dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    const uint32_t row_array = wc3_rd32g(bar + DT_HERO_ROW_ARRAY);
    if (!row_array ||
        !dt_guest_readable(row_array, DT_HERO_ROWS * DT_HERO_ROW_STRIDE)) {
        dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    Wc3DtRect union_rect = {0.0f, 0.0f, 0.0f, 0.0f};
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
        Wc3DtRect cell = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!dt_console_rect_read_in_range(slot, width, height, &cell.left,
                                           &cell.top, &cell.right,
                                           &cell.bottom)) {
            continue;
        }
        wc3_dt_rect_union(&union_rect, &cell);
    }
    if (!(union_rect.right > union_rect.left) ||
        !(union_rect.bottom > union_rect.top)) {
        dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    dt_hero_publish(union_rect.left, union_rect.top, union_rect.right,
                    union_rect.bottom);
}

/*
 * Publish the idle-worker icon's rect.  CPeonBar is the clickable CFrame in
 * the lower-left, above the console/minimap; its child at +0x134 is a
 * CTextFrame that displays the IdlePeon count and is inside the parent square.
 * While the icon is hidden there is no area to claim: an empty rect leaves the
 * touch on its normal FIELD/NATIVE route.
 * Both frames store +0x44 in console space, so the union of the parent's
 * 0.038 square and the child's text rect covers the icon without trusting the
 * child's class-specific visibility field.
 */
static void dt_peon_snapshot(uint32_t ui, uint32_t width, uint32_t height,
                             int ui_ready)
{
    dt_peon_publish(0.0f, 0.0f, 0.0f, 0.0f);
    if (!ui || (!ui_ready &&
                !dt_guest_readable(ui + DT_UI_PEON_BAR, 4u))) {
        return;
    }
    const uint32_t peon = wc3_rd32g(ui + DT_UI_PEON_BAR);
    if (!peon ||
        !dt_guest_readable(peon, DT_PEON_SHOWN + 4u)) {
        return;
    }
    if (wc3_rd32g(peon + DT_PEON_SHOWN) == 0) {
        return;
    }

    const uint32_t button = wc3_rd32g(peon + DT_PEON_FRAME);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        static uint32_t last_peon = 0;
        static uint32_t last_shown = 0;
        static uint32_t last_button = 0;
        static uint32_t last_button_shown = 0;
        static uint32_t last_button_visible = 0;
        const uint32_t button_shown =
            button && dt_guest_readable(button, DT_PEON_FRAME_SHOWN + 4u)
                ? wc3_rd32g(button + DT_PEON_FRAME_SHOWN) : 0u;
        const uint32_t button_visible =
            button && dt_guest_readable(button, DT_FRAME_VISIBLE + 4u)
                ? wc3_rd32g(button + DT_FRAME_VISIBLE) : 0u;
        if (peon != last_peon ||
            wc3_rd32g(peon + DT_PEON_SHOWN) != last_shown ||
            button != last_button ||
            button_shown != last_button_shown ||
            button_visible != last_button_visible) {
            last_peon = peon;
            last_shown = wc3_rd32g(peon + DT_PEON_SHOWN);
            last_button = button;
            last_button_shown = button_shown;
            last_button_visible = button_visible;
            dt_log("peon-frame peon=%08X shown=%u button=%08X "
                   "button_shown=%u button_visible=%u",
                   peon, last_shown, button, button_shown, button_visible);
        }
    }
#endif

    Wc3DtRect union_rect = {0.0f, 0.0f, 0.0f, 0.0f};
    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    if (dt_console_rect_read_in_range(peon, width, height, &l, &t, &r,
                                      &b)) {
        Wc3DtRect cell = {l, t, r, b};
        wc3_dt_rect_union(&union_rect, &cell);
    }
    if (button &&
        dt_console_rect_read(button, width, height, &l, &t, &r, &b)) {
        Wc3DtRect cell = {l, t, r, b};
        wc3_dt_rect_union(&union_rect, &cell);
    }
    if (union_rect.right > union_rect.left &&
        union_rect.bottom > union_rect.top) {
        dt_peon_publish(union_rect.left, union_rect.top,
                        union_rect.right, union_rect.bottom);
    }
}

/* Clear every published rect.  Start/reset call this so the nine snapshots
 * cannot drift apart at the lifecycle boundaries. */
void dt_snapshot_clear_all(void)
{
    dt_portrait_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_minimap_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_minimap_panel_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_beacon_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_command_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_grid_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);
    dt_peon_publish(0.0f, 0.0f, 0.0f, 0.0f);
}

/* Publish every surface snapshot the controls layer consumes.  The guest
 * thread is the only writer; call this at the idle, service and final pump
 * boundaries so the three sequences cannot drift apart. */
void dt_snapshot_all(uint32_t ui, uint32_t width, uint32_t height)
{
    /* Every snapshot field is a dword inside CGameUI up to +0x41C.  When the
     * whole window is committed, each per-field readability guard would pass;
     * one query replaces the eight g_va_lock round trips.  A partial object
     * keeps the original per-field guards. */
    const int ui_ready =
        ui && dt_guest_readable(ui, DT_UI_MINIMAP_CONTAINER + 4u);
    dt_portrait_snapshot(ui, width, height, ui_ready);
    dt_minimap_snapshot(ui, width, height, ui_ready);
    dt_minimap_panel_snapshot(ui, width, height, ui_ready);
    dt_beacon_snapshot(ui, width, height, ui_ready);
    dt_command_snapshot(ui, width, height, ui_ready);
    dt_grid_snapshot(ui, width, height, ui_ready);
    dt_inventory_snapshot(ui, width, height, ui_ready);
    dt_hero_snapshot(ui, width, height, ui_ready);
    dt_peon_snapshot(ui, width, height, ui_ready);
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
static void dt_trace_one_rect(const char *where, const char *name,
                              const DtRectSnapshot *snap,
                              float last[4], int *last_present)
{
    float l = 0.0f;
    float t = 0.0f;
    float r = 0.0f;
    float b = 0.0f;
    const int present = dt_rect_read(snap, &l, &t, &r, &b);
    int changed = present != *last_present;
    if (!changed && present) {
        changed = l != last[0] || t != last[1] ||
                  r != last[2] || b != last[3];
    }
    if (!changed) return;
    *last_present = present;
    if (present) {
        last[0] = l;
        last[1] = t;
        last[2] = r;
        last[3] = b;
    }
    dt_log("rects[%s] %s=%d(%.4f,%.4f..%.4f,%.4f)",
           where, name, present, l, t, r, b);
}

/* The beacon and command rectangles are the prime suspects for a field
 * touch being forced to NATIVE.  Log every change of the four input-thread
 * snapshots so the log shows whether either grew over the battlefield. */
void dt_trace_snapshots(const char *where)
{
    static float portrait[4];
    static float minimap[4];
    static float minimap_input[4];
    static float beacon[4];
    static float command[4];
    static float grid[4];
    static float inventory[4];
    static float peon[4];
    static int portrait_present = -1;
    static int minimap_present = -1;
    static int minimap_input_present = -1;
    static int beacon_present = -1;
    static int command_present = -1;
    static int grid_present = -1;
    static int inventory_present = -1;
    static int peon_present = -1;

    dt_trace_one_rect(where, "portrait", &g_portrait_snapshot,
                      portrait, &portrait_present);
    dt_trace_one_rect(where, "minimap", &g_minimap_snapshot,
                      minimap, &minimap_present);
    {
        float l = 0.0f;
        float t = 0.0f;
        float r = 0.0f;
        float b = 0.0f;
        const int present =
            wc3_hle_direct_touch_minimap_input_rect(&l, &t, &r, &b);
        int changed = present != minimap_input_present;
        if (!changed && present) {
            changed = l != minimap_input[0] || t != minimap_input[1] ||
                      r != minimap_input[2] || b != minimap_input[3];
        }
        if (changed) {
            minimap_input_present = present;
            if (present) {
                minimap_input[0] = l;
                minimap_input[1] = t;
                minimap_input[2] = r;
                minimap_input[3] = b;
            }
            dt_log("rects[%s] minimap-input=%d(%.4f,%.4f..%.4f,%.4f)",
                   where, present, l, t, r, b);
        }
    }
    dt_trace_one_rect(where, "beacon", &g_beacon_snapshot,
                      beacon, &beacon_present);
    dt_trace_one_rect(where, "command", &g_command_snapshot,
                      command, &command_present);
    dt_trace_one_rect(where, "grid", &g_grid_snapshot,
                      grid, &grid_present);
    dt_trace_one_rect(where, "inventory", &g_inventory_snapshot,
                      inventory, &inventory_present);
    dt_trace_one_rect(where, "peon", &g_peon_snapshot,
                      peon, &peon_present);
}
#endif

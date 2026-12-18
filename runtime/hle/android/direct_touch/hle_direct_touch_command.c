/*
 * hle_direct_touch_command.c - command-card gesture and queued confirmation.
 *
 * The command card is a native HUD control.  A press on a button posts
 * nothing: the gesture is decided by the long-press timer and by how far the
 * finger travels, so a tap never selects a command on DOWN.
 *
 *   - Release before the configured deadline and within the 6 dp trigger: one
 *     native left click on the button centre, exactly like a mouse tap.
 *   - The finger moved past the 6 dp trigger before the deadline: a swipe.  The
 *     native left click that selects the command (and enters target mode for a
 *     targeted/area command) is posted at the crossing, or by the deadline
 *     when the crossing is slower, and the release confirms the aimed point.
 *     A swipe never toggles autocast.
 *   - The deadline reached while the finger was still: the native right click
 *     on the button toggles autocast.  The deadline claims the contact only
 *     when that toggle is actually posted; a button with no right entry is
 *     left open, so a swipe that starts later still selects and aims, and a
 *     release without movement is the tap.  The deadline is the settings
 *     screen's long-press timeout, published by the controls layer: the same
 *     timer the battlefield long press uses.
 *   - A release over another HUD panel cancels the live target mode with the
 *     native right click so it cannot fire on the next world tap.
 *
 * The trigger is authored in dp, not in surface pixels: a dp is a physical
 * size, so the same 6 dp maps to a different pixel distance on every screen
 * (the Android configuration density, including a user override, is
 * published through the shared IPC module).  A normalised radius would be
 * worse still: it is anisotropic and made a vertical swipe, the direction a
 * command drag leaves the bottom-right card, twice as long as a horizontal
 * one, so the deadline could win a real swipe.
 *
 * The queued confirming click (or the queued cancel of a release that ended
 * on a HUD panel) is command state, not field state; it is posted by the pump
 * after the game switches to target mode.  The gesture state is private to
 * this unit.  Main guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

#include <string.h>

/* Command card: CGameUI+0x3C8 -> CCommandBar.  The bar is a CGridPanel with
 * 3 rows x 4 columns at +0x124/+0x128; +0x154 is the row array, each row is
 * 0x10 bytes and row+8 is the four CCommandButton*.  A command button
 * registers 0x30064 with CGameUI.  The native down handler only sets the
 * pressed state; the up handler sends the event with the old button mask, so
 * a tap must be a full native down/up pair.  CCommandButton+0x140 is refreshed
 * by 0x6F3AA387 from the entries: 0x10 when a left entry exists, 0x40 when a
 * right entry exists.  The right entry is the autocast toggle. */
#define DT_CMD_ROWS          0x00000124u
#define DT_CMD_COLS          0x00000128u
#define DT_CMD_ROW_ARRAY     0x00000154u
#define DT_CMD_ROW_STRIDE    0x00000010u
#define DT_CMD_ROW_BUTTONS   0x00000008u
#define DT_CMD_BUTTON_DATA   0x00000190u
#define DT_CMD_BUTTON_VISIBLE 0x00000054u
#define DT_CMD_BUTTON_SHOWN  0x00000094u
#define DT_CMD_DATA_TYPE     0x00000008u
#define DT_CMD_DATA_FLAGS    0x00000010u
#define DT_CMD_ENTRY_LEFT    1u
#define DT_CMD_ENTRY_RIGHT   4u
/* Target/area command flags.  A left entry with any of these bits needs a
 * world target.  Diagnostic only: the live target mode decides a release. */
#define DT_CMD_TARGET_FLAGS  0x00000281u
#define DT_CMD_MAX_ROWS      4u
#define DT_CMD_MAX_COLS      4u
/* The command-card trigger is authored in dp, never in surface pixels: a dp
 * value is a physical size, so the same 6 dp gesture fires at ~9 px on a
 * 240 dpi screen and at ~16 px on a 440 dpi screen.  The Android platform
 * publishes the live density (including a user density override) through
 * the shared IPC module; wc3_dt_dp_to_px() converts it here.  A hard-coded
 * pixel constant made the card feel different on every device, and a
 * normalised fraction is worse: 0.02 is 48 px sideways but 21.6 px
 * vertically on a 2400x1080 surface.
 *
 * One threshold decides both the swipe intent and the commit: the moment the
 * finger travels 6 dp the command is selected and the game starts aiming,
 * while a release that never left the radius is the tap. */
#define DT_CMD_GESTURE_DP 6

/* A drag release queues the confirming field click.  The game switches modes
 * on its own update, so the click is posted from a later pump tick.  Drop it
 * if the mode never becomes live. */
#define DT_CMD_TARGET_TIMEOUT_MS 400u
/* A finger aiming at the rightmost icon often lands on the card's right
 * border.  The margin is in surface units and covers the gap between the
 * last button and the card edge (0.9838..0.9908 on a 2400x1080 surface);
 * the click still targets the centre of the button, so the command
 * semantics do not change.  Do not add a top margin: the old 0.08 local
 * margin extended the top row above the card and captured world points. */
#define DT_CMD_HIT_MARGIN_RIGHT 0.017f


/* Command-card gesture.  Nothing is posted while the finger holds; the
 * deadline and the slop crossing decide between autocast, aim and tap.  Main
 * guest thread only. */
typedef struct {
    uint8_t active;
    /* The selecting left click was posted at the slop crossing: for a
     * targeted/area command the game is now aiming, and the release confirms
     * or cancels the target. */
    uint8_t committed;
    /* The long-press right click (autocast toggle) was posted. */
    uint8_t long_fired;
    /* The card or the button under the press point changed while the finger
     * was down.  The rest of the contact is swallowed and posts nothing. */
    uint8_t aborted;
    /* The command data has a right entry (the autocast toggle). */
    uint8_t has_right;
    uint8_t pointer;
    uint32_t bar;
    uint32_t button;
    uint32_t data;
    uint32_t type;
    float down_x;
    float down_y;
    /* The 6 dp trigger converted with the density that was live at DOWN.
     * One conversion per contact keeps the threshold stable if the display
     * configuration changes under the finger, and it keeps the MOVE path
     * free of a repeated dp->px conversion. */
    float slop_px;
    uint64_t down_ms;
    /* Event stamp of the first sample past the 6 dp trigger, or 0 while
     * the finger has not swiped.  Compared with down_ms + the configured
     * long-press timeout: a swipe that began before the deadline owns the
     * gesture and the deadline must not toggle autocast. */
    uint64_t drag_ms;
} DtCommandGesture;

static DtCommandGesture g_cmd;
/* Confirming field click queued by a drag release, or a queued cancel when
 * the drag ended on a HUD panel.  Both wait for the game to switch to the
 * command's target mode; the pump tick resolves them. */
typedef struct {
    uint8_t pending;
    /* 1: the release was not a world point, so end the target mode with the
     * native right click instead of confirming at x/y. */
    uint8_t cancel;
    uint32_t bar;
    uint32_t button;
    uint32_t data;
    uint32_t type;
    uint32_t mode;
    float x;
    float y;
    uint64_t ms;
} DtCommandTarget;

static DtCommandTarget g_cmd_target;
/* The live input mode the command gesture left CSelectMode for.  A field
 * select drag uses a different temporary mode, so a bare "active != select"
 * check could mistake the drag for a command target.  Recording the first
 * non-select mode seen after the card click keeps the confirmation tied to the
 * game's target mode. */

/*
 * Command-card helpers.  CGameUI+0x3C8 is the CCommandBar; its CGridPanel
 * fields hold 3 rows x 4 columns at +0x124/+0x128, the row array at +0x154,
 * and each row's four CCommandButton* at row+8.  A button is hittable only
 * when the frame is visible (+0x54), the control is shown (+0x94), and the
 * command data pointer (+0x190) is live.  +0x90 is the focus/enabled state,
 * not a visibility gate.
 */
void dt_command_reset(void)
{
    memset(&g_cmd, 0, sizeof(g_cmd));
}

/* The queued confirming click outlives the card gesture, so a context change
 * must drop it explicitly.  dt_command_reset() is also called at the end of a
 * drag release, after the click has just been queued, and therefore must not
 * touch this state. */
void dt_command_target_reset(void)
{
    g_cmd_target.pending = 0;
    g_cmd_target.cancel = 0;
    g_cmd_target.bar = 0;
    g_cmd_target.x = 0.0f;
    g_cmd_target.y = 0.0f;
    g_cmd_target.button = 0;
    g_cmd_target.data = 0;
    g_cmd_target.type = 0;
    g_cmd_target.mode = 0;
    g_cmd_target.ms = 0;
}

/* Read-only ownership query for the core event loop.  The queued click and
 * its reset stay private to this unit. */
int dt_command_target_pending(void)
{
    return g_cmd_target.pending != 0;
}

/* Resolve CGameUI+0x3C8 -> CCommandBar from an already chosen UI.  When
 * ui_window_ok is set, [ui, DT_UI_COMMAND_BAR + 4) is already known
 * committed; otherwise the repeated guard is kept exactly as before. */
static uint32_t dt_command_bar_from_ui(uint32_t ui, int ui_window_ok)
{
    if (!ui || (!ui_window_ok &&
                !dt_guest_readable(ui, DT_UI_COMMAND_BAR + 4u))) return 0;
    return wc3_rd32g(ui + DT_UI_COMMAND_BAR);
}

/* Resolve the live command bar only in the normal in-game UI.  Target mode
 * owns the click while it is active, so a gesture there is forwarded to the
 * native handler unchanged.
 *
 * The click gate is required when a gesture starts on the card (the card is
 * only clickable in select mode), but not when a drag release is resolved:
 * the command's own target mode closes the gate, and requiring it there made
 * the release drop the queued confirmation.  The world/bar identity is the
 * release context. */
static int dt_command_context(uint32_t *bar_out, int allow_targeting,
                              int require_gate)
{
    if (!bar_out) return 0;
    *bar_out = 0;

    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) {
        dt_log("cmd-ctx no-ui-global");
        return 0;
    }
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_COMMAND_BAR + 4u)) {
        dt_log("cmd-ctx no-ui ui=%08X", ui);
        return 0;
    }
    const uint32_t world = wc3_rd32g(ui + DT_UI_WORLD_FRAME);
    const uint32_t gate = wc3_rd32g(ui + DT_UI_CLICK_GATE);
    const uint32_t select_mode = wc3_rd32g(ui + DT_UI_SELECT_MODE);
    const int targeting = dt_grid_target_mode_window(ui, 1) != 0;
    if (!world || (require_gate && !gate) || !select_mode ||
        (!allow_targeting && targeting)) {
        dt_log("cmd-ctx-fail world=%08X gate=%08X sel=%08X tgt=%d allow=%d "
               "req=%d", world, gate, select_mode, targeting, allow_targeting,
               require_gate);
        return 0;
    }

    const uint32_t bar = dt_command_bar_from_ui(ui, 1);
    if (!bar || !dt_guest_readable(bar, DT_CMD_ROW_ARRAY + 4u)) {
        dt_log("cmd-ctx-no-bar bar=%08X", bar);
        return 0;
    }

    *bar_out = bar;
    return 1;
}

/* Read the three live mode words with one committed-range check.  The span
 * covers [ui+ACTIVE_MODE, ui+CAMERA_MODE+4), so every field used by the
 * original dt_ui_mode_read() calls is committed; a partially committed object
 * keeps the per-field guards through dt_ui_mode_read() unchanged. */
static int dt_command_modes_read(uint32_t ui, uint32_t *active_out,
                                 uint32_t *select_out,
                                 uint32_t *camera_out)
{
    *active_out = 0;
    *select_out = 0;
    *camera_out = 0;
    if (dt_guest_readable(ui + DT_UI_ACTIVE_MODE,
                          DT_UI_CAMERA_MODE + 4u - DT_UI_ACTIVE_MODE)) {
        *active_out = wc3_rd32g(ui + DT_UI_ACTIVE_MODE);
        *select_out = wc3_rd32g(ui + DT_UI_SELECT_MODE);
        *camera_out = wc3_rd32g(ui + DT_UI_CAMERA_MODE);
        return 1;
    }
    *active_out = dt_ui_mode_read(ui, DT_UI_ACTIVE_MODE);
    *select_out = dt_ui_mode_read(ui, DT_UI_SELECT_MODE);
    *camera_out = dt_ui_mode_read(ui, DT_UI_CAMERA_MODE);
    return 0;
}

/* The game's own command target-mode state.  The word at command data +0x8 is
 * not a reliable type across the observed commands: T2 saw small pairs and
 * ASCII-like values from adjacent data, while commands that clearly entered
 * target mode had the same kind of value.  Gating the release on that word
 * dropped every drag confirmation.  The live input mode is the authoritative
 * signal: selecting a command leaves CSelectMode, and confirming the target
 * returns to it.  The select-mode object is also the only mode a field drag
 * can set, so a non-select mode during a command gesture is the target mode;
 * the dedicated camera mode is the one exception and is never confirmed. */
static int dt_command_targeting(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui) return 0;
    uint32_t active = 0;
    uint32_t select = 0;
    uint32_t camera = 0;
    (void)dt_command_modes_read(ui, &active, &select, &camera);
    /* The target mode keeps the click gate open in 1.27b, so the gate is not
     * evidence either way.  The live mode decides, and the first non-select
     * mode seen after the card click is remembered. */
    if (!wc3_dt_command_target_live(active, select)) return 0;
    /* A camera drag is not a command target.  If one is live here (camera
     * started before the card, or a leaked mode switch), confirming would
     * post the target click into the camera mode. */
    if (wc3_dt_camera_mode_active(active, camera)) {
        dt_trace("cmd-target-camera", active, camera);
        return 0;
    }
    /* The target mode object is stable for the command.  Record the first one
     * seen after the card click and require the same object: the field select
     * drag mode is also non-select, but it is a different object. */
    if (!g_cmd_target.mode) {
        g_cmd_target.mode = active;
        return 1;
    }
    return g_cmd_target.mode == active;
}

/* Milliseconds the contact has been down at the event's own timestamp, or 0
 * when the timestamp is unusable.  The gesture must be timed by the touch
 * event, not by the pump: a slow pump can process a MOVE seconds after the
 * finger produced it, and reading the pump clock there would turn a swipe
 * that crossed the slop before the deadline into a long press.  The pump
 * tick is the only caller with no event; it passes the current clock. */
static uint64_t dt_command_held_ms(uint64_t at_ms)
{
    if (!at_ms || !g_cmd.down_ms || at_ms < g_cmd.down_ms) return 0;
    return at_ms - g_cmd.down_ms;
}

/* The event's monotonic stamp.  A producer that left it zero (a test or an
 * old path) falls back to the pump clock so the gesture still times. */
static uint64_t dt_command_event_ms(const Wc3DirectTouchEvent *ev)
{
    if (ev && ev->time_ms) return ev->time_ms;
    return dt_now_ms();
}

/* The 6 dp trigger in surface pixels for the live display.  Called once per
 * gesture, at DOWN: the contact keeps the threshold it started with even if
 * the user changes the display density while the finger is down. */
static float dt_command_gesture_px(void)
{
    return wc3_dt_dp_to_px(DT_CMD_GESTURE_DP,
                           wc3_direct_touch_density_milli());
}

/* 1 when the finger had already started a swipe before the long-press
 * deadline.  Such a contact is a drag for its whole lifetime: the timer must
 * not toggle autocast and the release aims or selects.  The stamp is the
 * event's own, so a slow pump cannot turn an early swipe into a long press. */
static int dt_command_swipe_began(void)
{
    return wc3_dt_command_drag_beat_deadline(
        g_cmd.drag_ms != 0, g_cmd.down_ms, g_cmd.drag_ms,
        (uint64_t)wc3_direct_touch_long_press_ms());
}

/* Record the first movement past the 6 dp trigger.  Returns 1 on the sample
 * that establishes the swipe.  A finger that never crosses it stays a
 * candidate for the tap/long press. */
static int dt_command_note_drag(const Wc3DirectTouchEvent *ev,
                                uint32_t width, uint32_t height)
{
    if (g_cmd.drag_ms) return 0;
    if (!wc3_dt_past_slop_px(g_cmd.down_x, g_cmd.down_y, ev->x, ev->y,
                             width, height, g_cmd.slop_px)) {
        return 0;
    }
    g_cmd.drag_ms = dt_command_event_ms(ev);
    return 1;
}

/*
 * End a live command target mode with the native cancel gesture.  A right
 * click on the battlefield cancels the pending order.  The point is the
 * screen centre, never the release point: a release over the command card or
 * the inventory would turn the cancel into an autocast toggle or an item
 * action.
 */
static void dt_command_cancel_target(void)
{
    if (!dt_command_targeting()) return;
    dt_native_right_click(0.5f, 0.5f);
    dt_trace("cmd-target-cancel", 0, 0);
}

/*
 * Exact 0x6F3B69C0: return the entry index (0 or 1) for the mouse mask, or -1
 * when the command data has no usable entry for that button.  A left entry
 * requires flags != 0, bit 0x40 clear and bit 0x2000 clear; a right entry
 * requires the same first two conditions and bit 0x2000 set.
 * data_window_ok says the caller just validated
 * [data, DT_CMD_DATA_FLAGS + 8); the unproven path keeps the original guard.
 */
static int dt_command_entry(uint32_t data, uint32_t mask,
                            int data_window_ok)
{
    if (!data ||
        (!data_window_ok &&
         !dt_guest_readable(data, DT_CMD_DATA_FLAGS + 8u))) return -1;

    for (uint32_t i = 0; i < 2; i++) {
        const uint32_t flags =
            wc3_rd32g(data + DT_CMD_DATA_FLAGS + i * 4u);
        if (!flags) continue;
        if (flags & 0x40u) continue;
        if (mask == DT_CMD_ENTRY_LEFT) {
            if (!(flags & 0x2000u)) return (int)i;
        } else if (mask == DT_CMD_ENTRY_RIGHT) {
            if (flags & 0x2000u) return (int)i;
        }
    }
    return -1;
}

/* A targeted/area command needs a world point or object after the button
 * click.  The flag word comes from the left entry selected above.  This is a
 * diagnostic only: the live target mode, not this flag, decides a release. */
#if WC3_DEBUG && WC3_DEBUG_INPUT
static int dt_command_targeted(uint32_t data)
{
    const int index = dt_command_entry(data, DT_CMD_ENTRY_LEFT, 0);
    if (index < 0) return 0;
    const uint32_t flags =
        wc3_rd32g(data + DT_CMD_DATA_FLAGS + (uint32_t)index * 4u);
    return (flags & DT_CMD_TARGET_FLAGS) != 0;
}
#endif

/* Return the command data under the point and store the button, or 0.
 * bar_window_ok says the caller just validated
 * [bar, DT_CMD_ROW_ARRAY + 4); the unproven path keeps the original guard. */
static uint32_t dt_command_button_at(uint32_t bar, float nx, float ny,
                                     uint32_t width, uint32_t height,
                                     int bar_window_ok,
                                     uint32_t *button_out)
{
    if (button_out) *button_out = 0;
    if (!bar ||
        (!bar_window_ok &&
         !dt_guest_readable(bar, DT_CMD_ROW_ARRAY + 4u))) return 0;

    const uint32_t rows = wc3_rd32g(bar + DT_CMD_ROWS);
    const uint32_t cols = wc3_rd32g(bar + DT_CMD_COLS);
    if (!rows || !cols || rows > DT_CMD_MAX_ROWS || cols > DT_CMD_MAX_COLS) {
        return 0;
    }
    const uint32_t row_array = wc3_rd32g(bar + DT_CMD_ROW_ARRAY);
    if (!row_array ||
        !dt_guest_readable(row_array, rows * DT_CMD_ROW_STRIDE)) {
        return 0;
    }

    for (uint32_t row_index = 0; row_index < rows; row_index++) {
        const uint32_t row = row_array + row_index * DT_CMD_ROW_STRIDE;
        const uint32_t buttons = wc3_rd32g(row + DT_CMD_ROW_BUTTONS);
        if (!buttons || !dt_guest_readable(buttons, cols * 4u)) continue;

        for (uint32_t col = 0; col < cols; col++) {
            const uint32_t button = wc3_rd32g(buttons + col * 4u);
            if (!button ||
                !dt_guest_readable(button, DT_CMD_BUTTON_DATA + 4u)) {
                continue;
            }
            /* The frame visible bit is the real gate.  The +0x94 control
             * shown bit is not set on a visible command button in 1.27b
             * (T2 item 18), so requiring it made every hit-test miss and
             * the gesture fell through to the native path. */
            if (!wc3_rd32g(button + DT_CMD_BUTTON_VISIBLE)) continue;

            const uint32_t data = wc3_rd32g(button + DT_CMD_BUTTON_DATA);
            if (!data || !dt_guest_readable(data, DT_CMD_DATA_FLAGS + 8u)) {
                continue;
            }

            float left = 0.0f;
            float top = 0.0f;
            float right = 0.0f;
            float bottom = 0.0f;
            /* The button guard above (DT_CMD_BUTTON_DATA + 4) covers the
             * frame rect window, so the read skips a duplicate range query. */
            if (!dt_console_rect_read_known(button, width, height, &left,
                                            &top, &right, &bottom)) {
                continue;
            }
            float hit_right = right;
            if (col + 1u == cols) hit_right += DT_CMD_HIT_MARGIN_RIGHT;
            if (!wc3_dt_button_rect_hit(nx, ny, left, top, hit_right,
                                        bottom)) {
                continue;
            }
            if (button_out) *button_out = button;
            return data;
        }
    }
    return 0;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Dump the live command-bar layout when a press misses every button.  The
 * dump is debug-only: it reads guest memory and writes the dt_trace file. */
static void dt_command_dump_bar(uint32_t bar, uint32_t width, uint32_t height)
{
    if (!bar || !dt_guest_readable(bar, DT_CMD_ROW_ARRAY + 4u)) {
        dt_log("cmd-bar bar=%08X unreadable", bar);
        return;
    }
    const uint32_t rows = wc3_rd32g(bar + DT_CMD_ROWS);
    const uint32_t cols = wc3_rd32g(bar + DT_CMD_COLS);
    const uint32_t row_array = wc3_rd32g(bar + DT_CMD_ROW_ARRAY);
    dt_log("cmd-bar bar=%08X rows=%u cols=%u row_array=%08X size=%ux%u", bar,
           rows, cols, row_array, width, height);
    float bar_l = 0.0f;
    float bar_t = 0.0f;
    float bar_r = 0.0f;
    float bar_b = 0.0f;
    if (dt_console_rect_read(bar, width, height, &bar_l, &bar_t, &bar_r,
                             &bar_b)) {
        dt_log("cmd-bar-rect %.4f,%.4f..%.4f,%.4f", bar_l, bar_t, bar_r,
               bar_b);
    }
    float local_l = 0.0f;
    float local_t = 0.0f;
    float local_r = 0.0f;
    float local_b = 0.0f;
    if (dt_frame_rect_read(bar, width, height, &local_l, &local_t, &local_r,
                           &local_b)) {
        dt_log("cmd-bar-local %.4f,%.4f..%.4f,%.4f", local_l, local_t,
               local_r, local_b);
    }
    if (dt_guest_readable(bar + DT_FRAME_RECT, 16u)) {
        dt_log("cmd-bar-raw t=%08X l=%08X b=%08X r=%08X",
               wc3_rd32g(bar + DT_FRAME_RECT + 0u),
               wc3_rd32g(bar + DT_FRAME_RECT + 4u),
               wc3_rd32g(bar + DT_FRAME_RECT + 8u),
               wc3_rd32g(bar + DT_FRAME_RECT + 12u));
    }
    if (!rows || !cols || rows > DT_CMD_MAX_ROWS || cols > DT_CMD_MAX_COLS) {
        return;
    }
    if (!row_array ||
        !dt_guest_readable(row_array, rows * DT_CMD_ROW_STRIDE)) {
        return;
    }
    for (uint32_t r = 0; r < rows; r++) {
        const uint32_t row = row_array + r * DT_CMD_ROW_STRIDE;
        const uint32_t buttons = wc3_rd32g(row + DT_CMD_ROW_BUTTONS);
        if (!buttons || !dt_guest_readable(buttons, cols * 4u)) continue;
        for (uint32_t c = 0; c < cols; c++) {
            const uint32_t button = wc3_rd32g(buttons + c * 4u);
            float l = 0.0f;
            float t = 0.0f;
            float rr = 0.0f;
            float b = 0.0f;
            if (!button ||
                !dt_console_rect_read(button, width, height, &l, &t, &rr,
                                      &b)) {
                dt_log("cmd-btn[%u,%u] btn=%08X rect=none", r, c, button);
                continue;
            }
            float local_l = 0.0f;
            float local_t = 0.0f;
            float local_r = 0.0f;
            float local_b = 0.0f;
            (void)dt_frame_rect_read(button, width, height, &local_l,
                                     &local_t, &local_r, &local_b);
            dt_log("cmd-btn[%u,%u] btn=%08X rect=%.4f,%.4f..%.4f,%.4f "
                   "local=%.4f,%.4f..%.4f,%.4f "
                   "raw=%08X,%08X,%08X,%08X vis=%u shown=%u data=%08X",
                   r, c, button, l, t, rr, b, local_l, local_t, local_r,
                   local_b,
                   wc3_rd32g(button + DT_FRAME_RECT + 0u),
                   wc3_rd32g(button + DT_FRAME_RECT + 4u),
                   wc3_rd32g(button + DT_FRAME_RECT + 8u),
                   wc3_rd32g(button + DT_FRAME_RECT + 12u),
                   wc3_rd32g(button + DT_CMD_BUTTON_VISIBLE),
                   wc3_rd32g(button + DT_CMD_BUTTON_SHOWN),
                   wc3_rd32g(button + DT_CMD_BUTTON_DATA));
        }
    }
}
#endif

/* Post the native left click that selects the command.  The click is what
 * enters target mode for a targeted/area command and what runs an instant
 * command; it is deliberately posted at the slop crossing, not on DOWN, so a
 * tap never selects and the deadline can still win the gesture.  The card
 * must still be the same live bar and the same button under the press point;
 * a rebuilt page must not be clicked. */
static int dt_command_commit(uint32_t width, uint32_t height)
{
    uint32_t bar = 0;
    if (!dt_command_context(&bar, 0, 1) || bar != g_cmd.bar) {
        dt_trace("cmd-pick-context", g_cmd.button, bar);
        return 0;
    }
    uint32_t button = 0;
    const uint32_t data = dt_command_button_at(bar, g_cmd.down_x,
                                               g_cmd.down_y, width, height, 1,
                                               &button);
    if (!data || button != g_cmd.button) {
        dt_trace("cmd-pick-moved", g_cmd.button, button);
        return 0;
    }
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    /* dt_command_button_at() validated the returned button's window. */
    if (!dt_console_rect_read_known(button, width, height, &left, &top,
                                    &right, &bottom)) {
        return 0;
    }
    dt_native_left_click((left + right) * 0.5f, (top + bottom) * 0.5f);
    g_cmd.committed = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("cmd pick button=%08X data=%08X center=%.4f,%.4f hle_tgt=%d "
           "held=%llu long=%d", button, data, (left + right) * 0.5f,
           (top + bottom) * 0.5f, dt_command_targeted(data),
           (unsigned long long)dt_command_held_ms(dt_now_ms()),
           wc3_direct_touch_long_press_ms());
#endif
    dt_trace("cmd-pick", button, data);
    return 1;
}

/* Long-press deadline.  The right click (autocast toggle) is posted only when
 * the button under the press point still has a right entry.  Returns 1 when
 * the click was posted.  Only a posted toggle locks the gesture to the long
 * branch: a button without a right entry has nothing to toggle, so its
 * contact must stay convertible to a swipe at any time.  Locking it before
 * the right-entry check was a real defect: holding for a moment and then
 * swiping armed the ability on release (a tap on the button centre) instead
 * of aiming, because the late movement could no longer cross the slop. */
static int dt_command_try_autocast(uint32_t width, uint32_t height)
{
    if (!g_cmd.active || g_cmd.committed || g_cmd.long_fired ||
        g_cmd.aborted) {
        return 0;
    }
    /* The timer never toggles autocast on a finger that was already swiping
     * before the deadline.  The callers make the same decision from their own
     * event stamps; this guard keeps the invariant in one place. */
    if (dt_command_swipe_began()) {
        dt_trace("cmd-long-swipe", (uint32_t)dt_command_held_ms(dt_now_ms()),
                 0);
        return 0;
    }

    uint32_t bar = 0;
    if (!dt_command_context(&bar, 0, 1) || bar != g_cmd.bar) {
        dt_trace("cmd-long-context", g_cmd.button, bar);
        return 0;
    }

    uint32_t button = 0;
    const uint32_t data = dt_command_button_at(bar, g_cmd.down_x,
                                               g_cmd.down_y, width, height, 1,
                                               &button);
    if (!data || button != g_cmd.button) {
        dt_trace("cmd-long-moved", g_cmd.button, button);
        return 0;
    }
    /* dt_command_button_at() validated the data window. */
    g_cmd.has_right =
        dt_command_entry(data, DT_CMD_ENTRY_RIGHT, 1) >= 0;
    if (!g_cmd.has_right) {
        dt_trace("cmd-long-none", g_cmd.button, data);
        return 0;
    }

    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    /* dt_command_button_at() validated the returned button's window. */
    if (!dt_console_rect_read_known(button, width, height, &left, &top,
                                    &right, &bottom)) {
        return 0;
    }

    dt_native_right_click((left + right) * 0.5f, (top + bottom) * 0.5f);
    g_cmd.long_fired = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("cmd long button=%08X data=%08X held=%llu long=%d", button, data,
           (unsigned long long)dt_command_held_ms(dt_now_ms()),
           wc3_direct_touch_long_press_ms());
#endif
    dt_trace("cmd-long", button, data);
    return 1;
}

/* Drop the gesture without posting anything.  Used when the contact ends in a
 * way that must not click into whatever replaced it: CANCEL from a route or UI
 * transition, and a recycled pointer id whose release never arrived.  The
 * replacement event (the new native press, the pause menu) is what the game
 * resolves its live mode with, exactly as it would for a mouse, so a
 * synthetic cancel click here would only duplicate that work. */
static void dt_command_abandon(void)
{
    dt_command_reset();
    dt_command_target_reset();
}

/* The recognizer emits only raw phases on the NATIVE route, so the long-press
 * deadline is timed here at the message-pump boundary.  Runs on the main guest
 * thread and only posts native input, never guest code. */
void dt_command_gesture_tick(CPU *c, uint32_t width, uint32_t height)
{
    (void)c;
    /* A drag release queued either a confirming field click or a cancel for a
     * release that ended on the HUD.  Wait until the game's own update has
     * left the select mode for target mode, then resolve; an instant command
     * leaves select active and the queued entry is dropped by the timeout.
     * The card page can be rebuilt or the map can change while the queue
     * waits, so a confirmation re-checks the same world/bar identity used at
     * release.  A new gesture in the event queue wins: let the service process
     * it first, then the event loop cancels this entry. */
    if (g_cmd_target.pending && wc3_direct_touch_pending() == 0) {
        const int targeted = dt_command_targeting();
        const uint64_t now = dt_now_ms();
        if (g_cmd_target.cancel) {
            if (targeted) {
                dt_command_cancel_target();
                dt_command_target_reset();
            } else if (g_cmd_target.ms && now && now >= g_cmd_target.ms &&
                       now - g_cmd_target.ms >= DT_CMD_TARGET_TIMEOUT_MS) {
                dt_trace("cmd-cancel-timeout", g_cmd_target.button, 0);
                dt_command_target_reset();
            }
        } else {
            uint32_t live_bar = 0;
            const int context_ok = dt_command_context(&live_bar, 1, 0);
            if (!context_ok || live_bar != g_cmd_target.bar) {
                dt_trace("cmd-target-context", g_cmd_target.button, live_bar);
                dt_command_cancel_target();
                dt_command_target_reset();
            } else if (wc3_dt_command_release(1, targeted, 1) ==
                       WC3_DT_COMMAND_TARGET) {
                dt_native_left_click(g_cmd_target.x, g_cmd_target.y);
                dt_log("cmd target button=%08X data=%08X x=%.4f y=%.4f",
                       g_cmd_target.button, g_cmd_target.data,
                       g_cmd_target.x, g_cmd_target.y);
                dt_trace("cmd-drag", g_cmd_target.button, g_cmd_target.data);
                dt_command_target_reset();
            } else if (g_cmd_target.ms && now && now >= g_cmd_target.ms &&
                       now - g_cmd_target.ms >= DT_CMD_TARGET_TIMEOUT_MS) {
                dt_trace("cmd-target-timeout", g_cmd_target.button,
                         g_cmd_target.data);
                dt_command_cancel_target();
                dt_command_target_reset();
            }
        }
    }

    if (!g_cmd.active || g_cmd.committed || g_cmd.long_fired ||
        g_cmd.aborted) {
        return;
    }
    /* The deadline is the same configured long-press timeout the battlefield
     * recognizer uses; the shared getter is the one source of that value. */
    if (dt_command_held_ms(dt_now_ms()) <
        (uint64_t)wc3_direct_touch_long_press_ms()) {
        return;
    }
    /* The deadline claims the contact.  A finger that was already swiping
     * must not toggle autocast: the swipe owns the gesture, so the deadline
     * selects the command instead (the same click the slop crossing posts).
     * This is the pump-side half of the rule; the MOVE and UP handlers make
     * the identical decision from their own event stamps. */
    if (dt_command_swipe_began()) {
        dt_trace("cmd-tick-drag", (uint32_t)dt_command_held_ms(dt_now_ms()),
                 (uint32_t)wc3_direct_touch_long_press_ms());
        if (!dt_command_commit(width, height)) {
            g_cmd.aborted = 1;
        }
        return;
    }
    dt_trace("cmd-tick", (uint32_t)dt_command_held_ms(dt_now_ms()),
             (uint32_t)wc3_direct_touch_long_press_ms());
    (void)dt_command_try_autocast(width, height);
}

/*
 * Post the tap click on release.  A gesture that never crossed the slop and
 * never reached the deadline is a plain mouse tap on the pressed button.  The
 * card page may have been rebuilt while the finger was down, so the live bar
 * and the button under the press point are re-checked and the click goes to
 * the centre of that button, not to the finger.
 */
static int dt_command_tap_click(uint32_t bar, uint32_t button, float down_x,
                                float down_y, uint32_t width,
                                uint32_t height)
{
    uint32_t live_bar = 0;
    if (!dt_command_context(&live_bar, 0, 0) || live_bar != bar) return 0;

    uint32_t live_button = 0;
    const uint32_t live_data =
        dt_command_button_at(live_bar, down_x, down_y, width, height, 1,
                             &live_button);
    if (!live_data || live_button != button) return 0;

    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    /* dt_command_button_at() validated the matched live button's window. */
    if (!dt_console_rect_read_known(button, width, height, &left, &top,
                                    &right, &bottom)) {
        return 0;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_begin("cmd-tap", button, live_data);
#endif
    dt_native_left_click((left + right) * 0.5f, (top + bottom) * 0.5f);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("cmd-click-post", button, live_data);
#endif
    return 1;
}

/* Resolve the release.  The tap click is posted here, on UP.  A committed
 * drag (the slop was crossed) already posted the left click that selects the
 * command and, for a targeted/area command, entered target mode, so its
 * release only confirms the aimed point or cancels the mode.  A release that
 * travelled without a MOVE reaching this handler commits here first.  The
 * deadline branch, when the pump has not run it yet, is executed here with
 * the same rules as the tick. */
static void dt_command_finish(CPU *c, const Wc3DirectTouchEvent *ev,
                              uint32_t width, uint32_t height)
{
    const uint32_t bar = g_cmd.bar;
    const uint32_t button = g_cmd.button;
    const uint32_t data = g_cmd.data;
    const uint32_t type = g_cmd.type;
    const float down_x = g_cmd.down_x;
    const float down_y = g_cmd.down_y;

    if (g_cmd.aborted) {
        dt_command_reset();
        return;
    }

    if (g_cmd.long_fired) {
        /* The long press toggled autocast; it never enters a target mode, so
         * there is nothing to confirm. */
        dt_trace("cmd-long-release", button, 0);
        dt_command_reset();
        return;
    }

    /* The recognizer routes a MOVE that leaves the HUD over the field path,
     * so the command handler may never see it.  Recompute the movement from
     * the DOWN and UP points; otherwise a drag into the field is mistaken for
     * a tap and the target click is never posted.  A long press that already
     * posted autocast returned above; a deadline that had nothing to toggle
     * (no right entry) does not claim the contact, so a swipe that starts late
     * still aims. */
    const int moved =
        g_cmd.committed ||
        wc3_dt_command_moved(down_x, down_y, ev->x, ev->y, width, height,
                             g_cmd.slop_px);
    /* A movement the MOVE handler never saw still has to select the command:
     * the confirmation below is meaningless on a command that was never
     * clicked.  Post the select click here, exactly where the crossing would
     * have posted it, before any target branch runs. */
    if (moved && !g_cmd.committed) {
        if (!dt_command_commit(width, height)) {
            dt_trace("cmd-release-context", button, 0);
            dt_command_reset();
            return;
        }
    }
    const int committed = g_cmd.committed;
    /* The swipe is decided by the first movement sample, not by the release
     * distance: a finger that swiped before the deadline keeps the gesture
     * even when it is released near the button.  Such a release is a tap
     * click (selecting the command), never an autocast toggle. */
    const int swiped_before_deadline = dt_command_swipe_began();
    int tap_release = 0;

    if (!committed && !swiped_before_deadline &&
        dt_command_held_ms(dt_command_event_ms(ev)) >=
            (uint64_t)wc3_direct_touch_long_press_ms()) {
        /* The pump tick normally posts the autocast click at the deadline.
         * When the release and the deadline land in the same pump, the tick
         * may not have run after the last MOVE; run the same branch here. */
        if (dt_command_try_autocast(width, height)) {
            dt_trace("cmd-long-release", button, 0);
            dt_command_reset();
            return;
        }
        if (g_cmd.has_right) {
            /* The card or the button under the press is gone.  Never post a
             * click into a stale page. */
            dt_trace("cmd-context", button, 0);
            dt_command_reset();
            return;
        }
        /* No right entry and the finger never crossed the 6 dp trigger: the
         * deadline branch is a plain tap.  A finger that did move far enough
         * was already committed above, so it aims instead. */
        tap_release = 1;
    }

    dt_trace("cmd-release",
             (uint32_t)dt_command_held_ms(dt_command_event_ms(ev)),
             (uint32_t)((moved ? 1u : 0u) | (tap_release ? 2u : 0u) |
                        (committed ? 4u : 0u)));
    if (!moved || tap_release) {
        if (dt_command_tap_click(bar, button, down_x, down_y, width,
                                 height)) {
            dt_trace("cmd-tap", button, data);
        } else {
            dt_trace("cmd-context", button, 0);
        }
        dt_command_reset();
        return;
    }

    /* The commit click is already in the queue: it selected the command and,
     * for a targeted/area command, the game is aiming now.  The release only
     * needs the release point. */

    /* A targeted command dragged onto the portrait targets the unit shown
     * there (or the primary selection).  The portrait is below the field
     * rectangle, so the generic field branch would otherwise cancel it. */
    {
        float pl = 0.0f;
        float pt = 0.0f;
        float pr = 0.0f;
        float pb = 0.0f;
        DtContext portrait_ctx;
        memset(&portrait_ctx, 0, sizeof portrait_ctx);
        if (wc3_hle_direct_touch_portrait_rect(&pl, &pt, &pr, &pb) &&
            dt_context(&portrait_ctx)) {
            const int portrait_hit =
                wc3_dt_rect_contains_inclusive(ev->x, ev->y, pl, pt, pr,
                                               pb);
            /* dt_context() validated [ui, DT_UI_WORLD_FRAME + 4), which
             * covers the target-mode fields. */
            const uint32_t target =
                dt_grid_target_mode_window(portrait_ctx.ui, 1);
            if (wc3_dt_command_portrait_target(target != 0, portrait_hit,
                                               moved)) {
                uint32_t portrait_holder = 0;
                uint32_t unit = 0;
                const int portrait_state =
                    dt_portrait_lookup(c, &portrait_ctx, &portrait_holder,
                                       &unit);
                if (portrait_state != DT_PORTRAIT_READY) {
                    unit = dt_portrait_unit(c, &portrait_ctx);
                    if (unit) portrait_holder = dt_unit_holder(c, unit);
                }
                if (unit && portrait_holder) {
                    dt_grid_target(c, target, portrait_holder, unit);
                    dt_command_target_reset();
                    dt_command_reset();
                    dt_trace("cmd-portrait-target", unit, target);
                    return;
                }
                dt_trace("cmd-portrait-no-unit", 0, 0);
            }
        }
    }

    /* A targeted command dragged onto a selected-unit grid button targets
     * that unit.  The grid is below the field rectangle, so the generic
     * field branch would otherwise cancel the command on release.  This uses
     * the same native target-mode event a grid press sends while targeting.
     * Only the UI half of the context is needed: resolving the selection here
     * would add a guest call to every command drag release. */
    {
        DtGridHit grid;
        if (dt_grid_hit(c, ev->x, ev->y, width, height, &grid)) {
            const uint32_t grid_ui = grid.ui;
            const uint32_t grid_unit = grid.unit;
            /* The live target mode is authoritative: the command data word
             * cannot reliably identify a targeted button. */
            const uint32_t target = dt_grid_target_mode(grid_ui);
            if (wc3_dt_command_grid_target(target != 0, grid_unit != 0,
                                           moved)) {
                dt_grid_target(c, target, grid.holder, grid_unit);
                dt_command_target_reset();
                dt_command_reset();
                dt_trace("cmd-grid-target", grid_unit, target);
                return;
            }
        }
    }

    if (dt_field_contains(ev->x, ev->y)) {
        const int targeted = dt_command_targeting();
        if (wc3_dt_command_release(moved, targeted, 1) ==
            WC3_DT_COMMAND_TARGET) {
            /* Target mode is already live; confirm now. */
            dt_native_left_click(ev->x, ev->y);
            dt_log("cmd target button=%08X data=%08X type=%u x=%.4f y=%.4f",
                   button, data, type, ev->x, ev->y);
            dt_trace("cmd-drag", button, data);
        } else {
            /* The game updates the mode on its own tick; queue the click so
             * the pump posts it once target mode is live. */
            g_cmd_target.pending = 1;
            g_cmd_target.bar = bar;
            g_cmd_target.x = ev->x;
            g_cmd_target.y = ev->y;
            g_cmd_target.button = button;
            g_cmd_target.data = data;
            g_cmd_target.type = type;
            g_cmd_target.ms = dt_now_ms();
            dt_log("cmd target queued button=%08X data=%08X type=%u "
                   "x=%.4f y=%.4f", button, data, type, ev->x, ev->y);
            dt_trace("cmd-target-queued", button, data);
        }
        dt_command_reset();
        return;
    }

    /* The release is neither a world point nor a unit target.  The command
     * was selected and may be aiming, so cancel that target mode instead of
     * leaving it armed for the next field tap.  The cancel goes to the screen
     * centre, never the release point: over the card it would toggle
     * autocast, over the inventory it would use an item.  The game may not
     * have switched to target mode yet; queue the cancel for the pump tick,
     * which waits for the live mode. */
    if (dt_command_targeting()) {
        dt_command_cancel_target();
        dt_command_target_reset();
    } else {
        g_cmd_target.pending = 1;
        g_cmd_target.cancel = 1;
        g_cmd_target.bar = bar;
        g_cmd_target.button = button;
        g_cmd_target.ms = dt_now_ms();
        dt_trace("cmd-cancel-queued", button, 0);
    }
    dt_trace("cmd-cancel", button, (uint32_t)moved);
    dt_command_reset();
}

int dt_command_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                       uint32_t width, uint32_t height)
{
    if (!ev || ev->route != WC3_DIRECT_TOUCH_ROUTE_NATIVE) return 0;

    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN: {
        if (g_cmd.active) {
            /* A real second finger must not take over the gesture. */
            if (ev->pointer_id != g_cmd.pointer) return 1;
            /* Android recycled the id: the previous contact ended without a
             * release.  Forget it without a click; this DOWN is then
             * classified like any other press, and in a live target mode it
             * stays native so the game handles it the way it handles a
             * mouse press (cancel/replace), instead of us posting a cancel
             * and then forwarding a press that would confirm at the centre. */
            dt_trace("cmd-recycle", g_cmd.button, g_cmd.committed);
            dt_command_abandon();
        }
        /* A grid gesture already owns the screen contact; let it swallow this
         * second DOWN instead of starting a second gesture here. */
        if (dt_grid_gesture_active()) return 0;

        uint32_t bar = 0;
        if (!dt_command_context(&bar, 0, 1)) return 0;
        uint32_t button = 0;
        const uint32_t data = dt_command_button_at(bar, ev->x, ev->y,
                                                   width, height, 1, &button);
        if (!data) {
#if WC3_DEBUG && WC3_DEBUG_INPUT
            dt_log("cmd-hit-none bar=%08X n=%.4f,%.4f", bar, ev->x, ev->y);
            dt_command_dump_bar(bar, width, height);
            /* A background press on the command bar is still a panel
             * interaction.  Start the sequence here so the next world tap is
             * traced. */
            wc3_hle_direct_touch_probe_begin("cmd-contact", bar, 0);
#endif
            return 0;
        }

        /* A new card gesture supersedes a still-waiting confirmation from an
         * earlier drag; the user is selecting a different command. */
        dt_command_target_reset();
        dt_command_reset();
        g_cmd.active = 1;
        g_cmd.pointer = (uint8_t)ev->pointer_id;
        g_cmd.bar = bar;
        g_cmd.button = button;
        g_cmd.data = data;
        g_cmd.type = wc3_rd32g(data + DT_CMD_DATA_TYPE);
        g_cmd.down_x = ev->x;
        g_cmd.down_y = ev->y;
        g_cmd.slop_px = dt_command_gesture_px();
        g_cmd.down_ms = dt_command_event_ms(ev);
        /* dt_command_button_at() validated the data window. */
        g_cmd.has_right =
            dt_command_entry(data, DT_CMD_ENTRY_RIGHT, 1) >= 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_begin("cmd-down", button, data);
#endif
        /* Nothing is posted on DOWN.  The gesture is a tap, a drag or an
         * autocast toggle; only the timer and the moved distance decide, so
         * a press that is still undecided must not select the command. */
        dt_trace("cmd-down", button, data);
        return 1;
    }
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        if (!g_cmd.active) return 0;
        if (ev->pointer_id != g_cmd.pointer) return 1;
        if (dt_command_note_drag(ev, width, height)) {
            dt_trace("cmd-drag-start",
                     (uint32_t)dt_command_held_ms(dt_command_event_ms(ev)),
                     (uint32_t)wc3_direct_touch_long_press_ms());
        }
        if (!g_cmd.committed && !g_cmd.long_fired && !g_cmd.aborted &&
            wc3_dt_command_moved(g_cmd.down_x, g_cmd.down_y, ev->x, ev->y,
                                 width, height, g_cmd.slop_px)) {
            /* One line per gesture: who wins the crossing, the finger or
             * the deadline.  dt_trace is compiled out in release. */
            dt_trace("cmd-cross",
                     (uint32_t)dt_command_held_ms(dt_command_event_ms(ev)),
                     (uint32_t)wc3_direct_touch_long_press_ms());
            if (dt_command_swipe_began()) {
                /* The swipe started before the deadline: the finger owns the
                 * gesture even though this sample arrived after it.  Select
                 * the command (aim) instead of toggling autocast. */
                if (!dt_command_commit(width, height)) {
                    /* The card or the button under the press point changed.
                     * The rest of the contact is swallowed and posts
                     * nothing. */
                    g_cmd.aborted = 1;
                }
            } else if (!dt_command_try_autocast(width, height)) {
                /* No toggle was posted: the button has no right entry, so
                 * the deadline did not claim the contact.  The movement is
                 * the user's decision now; select the command and aim.  The
                 * right-entry case posted the toggle and `long_fired` keeps
                 * the drag from starting. */
                if (!g_cmd.committed && !g_cmd.long_fired && !g_cmd.aborted &&
                    !dt_command_commit(width, height)) {
                    g_cmd.aborted = 1;
                }
            }
        }
        /* Follow the finger with the native cursor.  After the commit this is
         * the targeting cursor; before it, a plain hover move. */
        dt_native_move(ev->x, ev->y);
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_UP:
        if (!g_cmd.active) return 0;
        if (ev->pointer_id != g_cmd.pointer) return 1;
        dt_command_finish(c, ev, width, height);
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_cmd.active) return 0;
        if (ev->pointer_id != g_cmd.pointer) return 1;
        /* A UI/route transition: forget the gesture, but do not click into
         * the UI that replaced it. */
        dt_trace("cmd-abort", g_cmd.button, 0);
        dt_command_abandon();
        return 1;
    default:
        return 0;
    }
}

/*
 * hle_direct_touch_internal.h - shared surface of the direct-touch executor.
 *
 * The executor is split into the routing/gesture core (hle_direct_touch.c),
 * the one-finger camera-pan unit (hle_direct_touch_camera_pan.c), the
 * two-finger camera-scroll unit (hle_direct_touch_camera_scroll.c), the
 * selected-unit grid unit (hle_direct_touch_grid.c), the hero-bar unit
 * (hle_direct_touch_hero.c), the inventory unit
 * (hle_direct_touch_inventory.c), the command-card unit
 * (hle_direct_touch_command.c), the portrait unit
 * (hle_direct_touch_portrait.c), the field-selection unit
 * (hle_direct_touch_field.c), the native minimap backstop unit
 * (hle_direct_touch_minimap.c), the debug trace/probe unit
 * (hle_direct_touch_trace.c) and the HUD geometry unit
 * (hle_direct_touch_rects.c).  This header owns only the pieces they genuinely
 * share: guest offsets, the small value conversions, the debug log macro,
 * dispatcher helpers and the cross-unit entry points.  It is not a public ABI
 * and must not be included outside runtime/hle/android/direct_touch/.
 */
#ifndef WC3_HLE_DIRECT_TOUCH_INTERNAL_H
#define WC3_HLE_DIRECT_TOUCH_INTERNAL_H

#include <stdint.h>
#include <time.h>

#include "guest_memory.h"
#include "hle_android.h"
#include "hle_direct_touch.h"
#include "hle_direct_touch_intent.h"
#include "hle_direct_touch_smart_order.h"
#include "wc3_debug.h"
#include "direct_touch_names.h"

/* Live UI/world context for one dispatch.  Owned by the routing core and
 * passed to the camera-scroll, grid and command units; it is not guest
 * memory. */
typedef struct {
    uint32_t ui;
    uint32_t world;
    uint32_t manager;
    uint32_t mode;      /* [ui+0x214], CSelectMode */
} DtContext;

/* One selected-unit grid hit-test result.  The pointer gesture and the
 * portrait target path both use the same UI/unit/holder resolution. */
typedef struct {
    uint32_t ui;
    uint32_t unit;
    uint32_t holder;
} DtGridHit;

/* Selection identity and target resolution are shared by the tap path, the
 * field-selection unit and the long-tap cache.  They are value types, not
 * guest memory; the field unit owns the cached gesture context. */
typedef Wc3DtSelectionIdentity DtSelectionSnapshot;

typedef enum {
    DT_PICK_AT_OK = 0,
    DT_PICK_AT_NO_SCRATCH,
    DT_PICK_AT_NO_POINT,
} DtPickAtStatus;

typedef enum {
    DT_TARGET_NONE = 0,
    DT_TARGET_TERRAIN,
    DT_TARGET_UNIT,
    DT_TARGET_NON_UNIT
} DtTargetKind;

typedef struct {
    DtTargetKind kind;
    uint32_t object;
    uint32_t unit;      /* ref-owned CUnit; released by the caller */
    uint32_t item;      /* ref-owned CItem; released by the caller */
    uint32_t type;
    uint32_t wx;
    uint32_t wy;
    uint32_t wz;
    int pick_result;
} DtTargetResolution;

/* Result of the shared plan executor.  The caller uses it only for tracing;
 * the native handlers have already accepted or rejected the order. */
typedef enum {
    DT_ORDER_NONE = 0,
    DT_ORDER_SELECT,
    DT_ORDER_UNIT,
    DT_ORDER_GROUND,
    DT_ORDER_ATTACK_MOVE,
    DT_ORDER_FALLBACK,
    DT_ORDER_OBJECT
} DtOrderResult;

#if WC3_DEBUG && WC3_DEBUG_INPUT
static inline const char *dt_target_kind_name(DtTargetKind kind)
{
    switch (kind) {
    case DT_TARGET_TERRAIN: return "terrain";
    case DT_TARGET_UNIT: return "unit";
    case DT_TARGET_NON_UNIT: return "non-unit";
    case DT_TARGET_NONE:
    default: return "none";
    }
}
#endif

/* Result of resolving the portrait's holder and CUnit.  The portrait path in
 * the core and the command-card portrait target path share the state. */
enum {
    DT_PORTRAIT_NONE = 0,   /* no portrait unit: selection fallback is valid */
    DT_PORTRAIT_BLOCKED,    /* portrait is off or its holder is invalid */
    DT_PORTRAIT_READY       /* holder and CUnit resolved */
};

/* ---- guest offsets shared by the core and extracted units -------------- */

#define DT_PLAYER_MANAGER  0x6FD687A8u
#define DT_UI_GLOBAL       0x6FD6A8B8u
#define DT_UI_WORLD_FRAME  0x000003BCu
#define DT_UI_CLICK_GATE   0x000001ACu
#define DT_UI_ACTIVE_MODE  0x000001B4u
#define DT_UI_MODE_COUNT   0x000001BCu
#define DT_UI_TARGET_MODE  0x00000210u
#define DT_UI_SELECT_MODE  0x00000214u
#define DT_UI_CAMERA_MODE  0x0000021Cu

#define DT_UI_INFO_BAR     0x000003C4u
#define DT_UI_PORTRAIT     0x000003F4u
#define DT_UI_MINIMAP      0x000003C0u
#define DT_UI_COMMAND_BAR  0x000003C8u
/* CGameUI+0x41C is the full minimap panel frame: the map image at +0xB4
 * plus the Minimap* button row above it.  It is the authoritative input
 * area for the native camera handler. */
#define DT_UI_MINIMAP_CONTAINER 0x0000041Cu

#define DT_PORTRAIT_FRAME  0x000000B4u
#define DT_PORTRAIT_OFF    0x00000260u
#define DT_MINIMAP_FRAME   0x000000B4u
/* Native 0x6F36D890 stores the MinimapSignal CFrame directly in CGameUI;
 * it is not a child of the minimap image or the +0x41C panel. */
#define DT_UI_SIGNAL_BUTTON 0x00000408u
#define DT_MINIMAP_MATRIX  0x00000750u
#define DT_MINIMAP_MATRIX_SIZE 36u
/* CFrame+0x44 is {top,left,bottom,right} in the game's fixed 0.8x0.6 DDC
 * space.  +0x54 is the CFrame visibility flag. */
#define DT_FRAME_RECT      0x00000044u
#define DT_FRAME_VISIBLE   0x00000054u

/* Selected-unit panel: CInfoBar+0x13C -> CInfoPanelGroup; the active grid is
 * group+0x138 (6x2, 8x3 or 10x4 depending on the selection size). */
#define DT_INFO_GROUP        0x0000013Cu
#define DT_GROUP_ACTIVE_GRID 0x00000138u
#define DT_GROUP_VISIBLE     0x00000090u
#define DT_GRID_ROWS         0x00000124u
#define DT_GRID_COLS         0x00000128u
#define DT_GRID_ROW_ARRAY    0x00000154u
#define DT_GRID_VISIBLE      0x00000090u
#define DT_GRID_ROW_STRIDE   0x00000010u
#define DT_GRID_ROW_BUTTONS  0x00000008u
#define DT_GRID_BUTTON_VISIBLE 0x00000090u
/* CGridPanel stores rows at +0x124 and columns at +0x128: 2x6 for the
 * original panel, 3x8 for grid24 and 4x10 for grid40.  Do not swap these
 * limits: a cols limit of 4 would reject every grid, including 6x2. */
#define DT_GRID_MAX_ROWS     4u
#define DT_GRID_MAX_COLS     10u

/* CSelection+0x20C is the active subgroup.  The grid switch and the core
 * group-selection helpers read the same field. */
#define DT_SELECTION_ACTIVE_GROUP 0x0000020Cu

/* Inventory bar: CInfoBar+0x148 -> CInventoryBar.  Each slot entry is eight
 * bytes: item holder at +0, CCommandButton* at +4; the button data is at
 * +0x190. */
#define DT_INFO_INVENTORY    0x00000148u
#define DT_INV_CAP           0x0000012Cu
#define DT_INV_ARRAY         0x00000130u
#define DT_INV_ENTRY_BUTTON  0x00000004u
#define DT_INV_BUTTON_DATA   0x00000190u
#define DT_INV_MAX_SLOTS     6u

/* Hero bar: CGameUI+0x3DC -> CHeroBar, a CGridPanel like the command bar.
 * +0x154 is the row array; each row is 0x10 bytes and row+8 points at the
 * slot frames.  The bar has seven rows and one slot column; a slot's +0x90
 * visibility flag is set by the hero-bar rebuild at 0x6F3C6E90.  CFrame+0x44
 * is in the game's fixed 0.8x0.6 DDC space, so the slot rects use
 * dt_console_rect_read like the portrait, minimap, beacon and command card. */
#define DT_UI_HERO_BAR       0x000003DCu
/* CGameUI+0x3E0 is CPeonBar (native 0x6F36846B allocates 0x154 bytes and
 * 0x6F3A0B80 writes its vtable).  Its child text frame at +0x134 carries the
 * "IdlePeon" count inside the parent square; 0x6F3AFC00 toggles that child's
 * visibility.  The +0x44 rect of either frame is console space. */
#define DT_UI_PEON_BAR       0x000003E0u
#define DT_PEON_FRAME        0x00000134u
/* Cached shown state.  0x6F3AFC00 compares it and calls 0x6F10F240 on the
 * child frame.  The child is a CTextFrame: its own shown flag is +0x138
 * (0x6F10F5C0), not the base-class +0x54 field, which stays zero for this
 * class.  +0x150 mirrors the last value passed to the child and is the
 * authoritative "idle-worker icon is part of the visible HUD" flag. */
#define DT_PEON_SHOWN        0x00000150u
#define DT_PEON_FRAME_SHOWN  0x00000138u

#define DT_HERO_ROWS         7u
#define DT_HERO_ROW_ARRAY    0x00000154u
#define DT_HERO_ROW_STRIDE   0x00000010u
#define DT_HERO_ROW_BUTTONS  0x00000008u
#define DT_HERO_ROW_SLOTS    1u
#define DT_HERO_SLOT_VISIBLE 0x00000090u

/* CUnit class tag.  The holder resolver and the hero-bar slot reader both
 * reject objects whose class tag is not a unit. */
#define DT_CLASS_UNIT 0x2B61676Cu

/* ---- small shared conversions ----------------------------------------- */

static inline uint32_t dt_bits(float value)
{
    union {
        float f;
        uint32_t u;
    } u;
    u.f = value;
    return u.u;
}

static inline float dt_float(uint32_t bits)
{
    union {
        uint32_t u;
        float f;
    } v;
    v.u = bits;
    return v.f;
}

static inline float dt_clamp01(float value)
{
    if (!(value > 0.0f)) return 0.0f;
    if (value > 1.0f) return 1.0f;
    return value;
}

/* A selection/handle link left over from a released VirtualAlloc block still
 * passes the guest range validator; the live-block check keeps a debug walk
 * from dereferencing it. */
static inline int dt_guest_readable(uint32_t va, uint32_t size)
{
    return va && hle_android_guest_committed(va, size);
}

/* Event and probe timestamps use the same monotonic domain as the input
 * thread, so an age check never compares two clocks. */
static inline uint64_t dt_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u +
           (uint64_t)(ts.tv_nsec / 1000000);
}

/* ---- HUD geometry unit (hle_direct_touch_rects.c) ---------------------- */

void dt_snapshot_all(uint32_t ui, uint32_t width, uint32_t height);
/* Clear every published rect.  Used by start/reset so the eight snapshots
 * cannot drift apart at the lifecycle boundaries. */
void dt_snapshot_clear_all(void);

int dt_grid_layout(uint32_t ui, uint32_t *rows_out, uint32_t *cols_out,
                   uint32_t *row_array_out);
/* Grid layout from a caller that already proved [ui, DT_UI_INFO_BAR + 4)
 * committed (dt_live_ui_ready()); the unproven path keeps the range check. */
int dt_grid_layout_window(uint32_t ui, uint32_t *rows_out,
                          uint32_t *cols_out, uint32_t *row_array_out,
                          int ui_window_ok);
int dt_frame_rect_read(uint32_t frame, uint32_t width, uint32_t height,
                       float *out_left, float *out_top, float *out_right,
                       float *out_bottom);
int dt_console_rect_read(uint32_t frame, uint32_t width, uint32_t height,
                         float *out_left, float *out_top, float *out_right,
                         float *out_bottom);
/* Console rect read for a caller that already proved
 * [frame, frame + DT_FRAME_RECT + 20) committed; it keeps the rect parse and
 * console scale without repeating the host range query. */
int dt_console_rect_read_known(uint32_t frame, uint32_t width,
                               uint32_t height, float *out_left,
                               float *out_top, float *out_right,
                               float *out_bottom);
int dt_beacon_signal_rect(uint32_t width, uint32_t height, float *left,
                          float *top, float *right, float *bottom);
uint32_t dt_minimap_object(void);

/* ---- dispatcher/guest helpers shared with the camera units ------------- */

/* 0x6F36E1F0 is CGameUI::IsInGame; the routing core and both camera begin
 * gates use it. */
#define DT_FN_IN_GAME 0x6F36E1F0u
#define DT_CAMERA_READ_SIZE 0x00000060u

/* Scratch-block layout shared by the core pickers and the camera anchor. */
#define DT_PICK_OFFSET  0x00u
#define DT_POINT_OFFSET 0x30u

uint32_t dt_scratch_alloc(void);
void dt_scratch_free(uint32_t p);
uint32_t dt_call_thiscall(CPU *c, uint32_t this_va, uint32_t fn,
                          int argc, const uint32_t *args);
int dt_call_ui_bool(CPU *c, uint32_t ui, uint32_t fn);
int dt_paused(CPU *c);
uint32_t dt_ui_mode_read(uint32_t ui, uint32_t offset);
uint32_t dt_camera(uint32_t ui);
int dt_unit_position(CPU *c, uint32_t unit, float *x, float *y);
int dt_camera_conflict_active(void);

/* Guest picking helpers owned by the core.  The camera-pan anchor uses the
 * same coordinate conversion and world pick as the field gestures. */
int dt_event_point(CPU *c, float nx, float ny, uint32_t width,
                   uint32_t height, uint32_t out);
int dt_pick_world(CPU *c, const DtContext *ctx, uint32_t x_bits,
                  uint32_t y_bits, uint32_t pick, uint32_t *wx_bits,
                  uint32_t *wy_bits, uint32_t *wz_bits);

/* Drop a queued field click when a camera gesture takes the world.  The
 * click state stays in the core; the camera-pan unit only calls this hook. */
void dt_field_click_cancel_camera(const Wc3DirectTouchEvent *ev);

/* Native button state and the raw pointer gateway stay in the core.  The
 * minimap backstop uses these narrow queries and the same gateway; it never
 * touches the button bookkeeping directly. */
int dt_native_is_down(void);
int dt_native_release_left(void);
void dt_native_pointer(CPU *c, const Wc3DirectTouchEvent *ev);
void dt_native_end(void);
/* End a native press that may still be armed behind the idle hover pass. */
void dt_native_abort(void);

/* ---- native minimap camera unit (hle_direct_touch_minimap.c) ---------- */

/* The minimap unit owns the cursor-free camera follow state and the panel
 * mapping used by beacon placement.  The core only forwards pointer phases
 * and calls the coalesced camera update once per pump. */
void dt_minimap_input_point(float x, float y, float *out_x, float *out_y);
void dt_minimap_native_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                               uint32_t width, uint32_t height);
void dt_minimap_native_reset(void);
/* One coalesced native camera update per pump; no mouse input is involved. */
void dt_minimap_camera_apply(CPU *c, uint32_t width, uint32_t height);
/* A DOWN for the tracked pointer id closes a follow whose release was lost. */
void dt_minimap_note_down(const Wc3DirectTouchEvent *ev);
/* The pause menu ends the follow: drop its state and pending update. */
void dt_minimap_native_pause(void);
int dt_minimap_active(void);

/* ---- camera pan unit (hle_direct_touch_camera_pan.c) ------------------- */

void dt_camera_pan_reset(void);
int dt_camera_pan_begin(CPU *c, const DtContext *ctx,
                        const Wc3DirectTouchEvent *ev,
                        uint32_t width, uint32_t height);
void dt_camera_pan_move(const Wc3DirectTouchEvent *ev);
void dt_camera_pan_end(CPU *c, const Wc3DirectTouchEvent *ev);
void dt_camera_pan_apply(CPU *c, const DtContext *ctx,
                         uint32_t width, uint32_t height);

/* ---- HUD core helpers shared with the hero and command units ---------- */

/* These stay in the routing core: they read the live UI/selection state that
 * the HUD gestures share.  The hero unit only asks them whether a target mode
 * is live, resolves a holder, and applies the same 0x50065 target event.  The
 * command unit uses the same context and portrait resolution for a targeted
 * drag released over the portrait. */
int dt_live_ui_ready(uint32_t *ui_out);
/* Resolve the live UI and require one additional UI field at field_offset to
 * be readable.  A single wider committed-range check covers both windows when
 * possible; a partially committed UI falls back to dt_live_ui_ready() plus
 * the original field guard. */
int dt_live_ui_ready_field(uint32_t *ui_out, uint32_t field_offset);
uint32_t dt_grid_target_mode(uint32_t ui);
uint32_t dt_grid_target_mode_window(uint32_t ui, int ui_window_ok);
int dt_grid_targeting(uint32_t ui);
uint32_t dt_unit_holder(CPU *c, uint32_t unit);
uint32_t dt_selection(CPU *c, const DtContext *ctx);
uint32_t dt_handle_unit(CPU *c, uint32_t holder);
void dt_grid_target(CPU *c, uint32_t target_mode, uint32_t holder,
                    uint32_t unit);
int dt_context(DtContext *ctx);
int dt_portrait_lookup(CPU *c, const DtContext *ctx,
                       uint32_t *holder_out, uint32_t *unit_out);
uint32_t dt_portrait_unit(CPU *c, const DtContext *ctx);

/* Field/HUD geometry and native click replay stay in the core.  The
 * inventory unit uses them to decide drop vs. cancel and to replay the exact
 * native click pair; it does not own the field or native-button state. */
int dt_field_contains(float nx, float ny);
int dt_field_hud_contains(float x, float y);
void dt_native_left_click(float x, float y);
void dt_native_right_click(float x, float y);
void dt_native_move(float x, float y);

/* ---- target/selection helpers shared with the field unit --------------- */

/* The tap path and the field unit resolve targets through the same guest
 * scratch/pick frame and execute the same order plan.  The field unit owns
 * only the gesture state, the deferred target reference and the release
 * decision; these helpers stay in the routing core. */
void dt_release_object(CPU *c, uint32_t object);
int dt_selection_snapshot(CPU *c, const DtContext *ctx,
                          DtSelectionSnapshot *out);
DtPickAtStatus dt_resolve_target_at(CPU *c, const DtContext *ctx,
                                    const Wc3DirectTouchEvent *ev,
                                    uint32_t width, uint32_t height,
                                    const char *label,
                                    DtTargetResolution *out);
Wc3DtDecision dt_decide_target(CPU *c,
                               const DtSelectionSnapshot *selection,
                               const DtTargetResolution *target);
void dt_action_plan_from_resolution(Wc3DtActionPlan *plan,
                                    Wc3DtGestureAction action,
                                    const DtTargetResolution *target,
                                    float x, float y);
DtOrderResult dt_execute_plan(CPU *c, const DtContext *ctx,
                              const Wc3DtActionPlan *plan,
                              const Wc3DirectTouchEvent *ev,
                              uint32_t width, uint32_t height);
int dt_field_target_active(CPU *c, const DtContext *ctx);
int dt_native_left_busy(Wc3DtNativeBusyMode mode);
void dt_native_begin(float x, float y);
void dt_native_click(const Wc3DirectTouchEvent *ev);

/* ---- field-selection unit (hle_direct_touch_field.c) ------------------- */

/* The field unit owns the controlled-selection state, the deferred hold and
 * the target-confirmation gesture.  The core still owns the field geometry,
 * the native button state, the tap replay and the target-mode probe. */
void dt_field_reset(CPU *c);
int dt_field_drag_active(void);
int dt_field_select_active(void);
int dt_field_target_gesture_active(void);
void dt_field_target_gesture_begin(const Wc3DirectTouchEvent *ev);
void dt_field_target_gesture_move(const Wc3DirectTouchEvent *ev);
void dt_field_target_gesture_end(const Wc3DirectTouchEvent *ev);
void dt_field_select_begin(CPU *c, const DtContext *ctx,
                           const Wc3DirectTouchEvent *ev,
                           uint32_t width, uint32_t height);
void dt_field_select_drag_begin(CPU *c, const DtContext *ctx,
                                const Wc3DirectTouchEvent *ev);
void dt_field_select_move(const Wc3DirectTouchEvent *ev);
void dt_field_select_end(CPU *c, const DtContext *ctx,
                         const Wc3DirectTouchEvent *ev,
                         uint32_t width, uint32_t height);

/* ---- selected-unit grid unit (hle_direct_touch_grid.c) ---------------- */

void dt_grid_reset(void);
int dt_grid_gesture_active(void);
int dt_grid_hit(CPU *c, float nx, float ny, uint32_t width,
                uint32_t height, DtGridHit *out);
int dt_grid_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                    uint32_t width, uint32_t height);

/* ---- hero-bar unit (hle_direct_touch_hero.c) -------------------------- */

void dt_hero_reset(void);
int dt_hero_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                    uint32_t width, uint32_t height);

/* ---- inventory unit (hle_direct_touch_inventory.c) -------------------- */

void dt_inventory_reset(void);
int dt_inventory_pointer(const Wc3DirectTouchEvent *ev,
                         uint32_t width, uint32_t height);

/* ---- command-card unit (hle_direct_touch_command.c) ------------------- */

/* The command unit owns the card gesture and the queued confirming click.
 * The core only resets that state at lifecycle boundaries and queries the
 * queue before cancelling it when a new gesture starts.  The pump still runs
 * the field replay first, then the command gesture tick. */
void dt_command_reset(void);
void dt_command_target_reset(void);
int dt_command_target_pending(void);
void dt_command_gesture_tick(CPU *c, uint32_t width, uint32_t height);
int dt_command_pointer(CPU *c, const Wc3DirectTouchEvent *ev,
                       uint32_t width, uint32_t height);

/* ---- portrait unit (hle_direct_touch_portrait.c) ---------------------- */

/* The portrait unit owns the native camera-follow flag and the cross-thread
 * release request.  The core still owns the portrait lookup/CUnit resolution
 * because the command card and beacon paths read the same portrait.  The
 * release request may be set from any thread; the service consumes it on the
 * main guest thread. */
void dt_portrait_tap(CPU *c, const DtContext *ctx);
void dt_portrait_follow_start(CPU *c, const DtContext *ctx);
void dt_portrait_release(CPU *c);
void dt_portrait_clear_release_request(void);
void dt_portrait_request_release(void);
void dt_portrait_request_release_if_active(void);
void dt_portrait_follow_forget(void);
int dt_portrait_follow_active(void);
void dt_portrait_service_release(CPU *c);

/* ---- camera scroll unit (hle_direct_touch_camera_scroll.c) ------------- */

void dt_camera_scroll_reset(void);
void dt_camera_scroll_forget_pinch_height(void);
void dt_camera_scroll_cancel_glide(CPU *c, int snap);
void dt_camera_scroll_finish(CPU *c, int smooth);
void dt_camera_scroll_restore_rotation(CPU *c, int smooth);
void dt_camera_scroll_flush(CPU *c, const DtContext *ctx,
                            uint32_t width, uint32_t height);
int dt_camera_scroll_begin(CPU *c, const DtContext *ctx,
                           const Wc3DirectTouchEvent *ev,
                           uint32_t width, uint32_t height);
void dt_camera_scroll_move(CPU *c, const DtContext *ctx,
                           const Wc3DirectTouchEvent *ev,
                           uint32_t width, uint32_t height);
void dt_camera_scroll_end(const Wc3DirectTouchEvent *ev);
void dt_camera_scroll_apply(CPU *c, const DtContext *ctx,
                            uint32_t width, uint32_t height);

/* ---- debug log and probe ---------------------------------------------- */

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* game.dll stores WM_ACTIVATEAPP's wParam here.  The main loop gates its
 * foreground work on this word, so a synthetic first click must establish
 * it before posting button messages. */
#define DT_APP_ACTIVE_GLOBAL 0x6FCD5E74u

/* The guest input ring: sixteen entries of five dwords.  The window
 * procedure fills it from Win32 mouse messages; code 9/10/11/12/13 are
 * button down/absolute move/wheel/relative move/button up. */
#define DT_PROBE_LIFETIME_MS  60000u
#define DT_GAME_QUEUE_BASE    0x6FD3D410u
#define DT_GAME_QUEUE_HEAD    0x6FD3D550u
#define DT_GAME_QUEUE_TAIL    0x6FD3D554u
#define DT_GAME_QUEUE_SLOTS   16u
#define DT_GAME_QUEUE_STRIDE  20u
#define DT_GAME_CAPTURE       0x6FD3D3E8u
#define DT_GAME_PRESSED       0x6FD3D408u
#define DT_GAME_REL_GUARD     0x6FD3D40Cu
#define DT_GAME_UI_BUTTONS    0x6FD3CE54u
#define DT_GAME_UI_PRESSED    0x6FD3CE58u
#define DT_GAME_UI_CONTEXT    0x6FD3CE60u
#define DT_GAME_LAST_X        0x6FD3D558u
#define DT_GAME_LAST_Y        0x6FD3D55Cu
#define DT_UI_MODE_STACK      0x000001B8u

#define dt_log(...) wc3_hle_direct_touch_tracef(__VA_ARGS__)
#define dt_trace(what, a, b) \
    wc3_hle_direct_touch_tracef("[direct] %s a=%08X b=%08X", \
                                (what), (uint32_t)(a), (uint32_t)(b))
#define dt_route_name(route) wc3_dt_route_name((uint32_t)(route))
#define dt_kind_name(kind) wc3_dt_kind_name((uint32_t)(kind))

/* Human-readable policy names belong to the debug trace unit.  The core only
 * passes them to dt_log(), which is empty in release. */
const char *dt_cargo_capacity_name(Wc3DtCargoCapacityState state);
const char *dt_priority_name(Wc3DtPriority priority);
const char *dt_reason_name(Wc3DtDecisionReason reason);
const char *dt_intent_name(Wc3DtGestureIntent intent);

void dt_trace_snapshots(const char *where);
#else
#define dt_log(...) ((void)0)
#define dt_trace(what, a, b) ((void)0)
#endif

#endif /* WC3_HLE_DIRECT_TOUCH_INTERNAL_H */

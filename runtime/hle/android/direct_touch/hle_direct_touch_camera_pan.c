/*
 * hle_direct_touch_camera_pan.c - cursor-free battlefield camera pan.
 *
 * The recognizer publishes one-finger camera gestures as FIELD_CAMERA
 * BEGIN/MOVE/END.  This unit drives the guest's native drag manager directly,
 * coalesces one update per finger per pump, and owns the live pan state.  The
 * routing core only calls the entry points declared in
 * hle_direct_touch_internal.h.  Main guest thread only.
 */
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_camera_math.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Native drag-manager entry points.  CSimpleMessageFrame at CGameUI+0x250
 * owns the drag state; CDragScrollManager at +0x24C only provides the +0xA0
 * gate.  0x6F391170 captures projection/target, 0x6F390DE0 clears +0x84,
 * 0x6F399CB0 applies one native update using global mouse input. */
#define DT_FN_CAMERA_DRAG_BEGIN  0x6F391170u
#define DT_FN_CAMERA_DRAG_CANCEL 0x6F390DE0u
#define DT_FN_CAMERA_DRAG_UPDATE 0x6F399CB0u
#define DT_FN_CAMERA_CAN_DRAG    0x6F360990u
#define DT_UI_DRAG_MANAGER       0x0000024Cu
#define DT_UI_DRAG_FRAME         0x00000250u
#define DT_DRAG_MANAGER_GATE     0x000000A0u
#define DT_DRAG_TARGET           0x0000006Cu /* 12 bytes: x,y,z */
#define DT_DRAG_WORLD            0x00000078u /* 12 bytes: x,y,z */
#define DT_DRAG_ACTIVE           0x00000084u
#define DT_DRAG_MARK             0x00000088u
#define DT_MOUSE_INPUT_XY        0x6FD4789Cu
#define DT_MOUSE_INPUT_Z         0x6FD478A4u

/*
 * Cursor-free camera pan.  It owns no virtual mouse button: the native drag
 * manager is driven directly, with global mouse input swapped only around the
 * guest calls.  Several fingers may own the same camera pan at once; each
 * keeps its own world anchor and coalesced pending point, while the native
 * frame target is shared.  The recognizer's END and the service's reset paths
 * clear a finger, never a mouse message.  Main guest thread only.
 */
#define DT_CAMERA_PAN_MAX 4u

typedef struct {
    uint8_t  active;
    uint8_t  pending;          /* one coalesced MOVE awaits apply */
    uint8_t  pointer;
    uint32_t gesture_id;
    float    z;
    float    last_world[3];    /* world anchor under last_x/last_y */
    float    last_x;           /* pick-event space of last processed point */
    float    last_y;
    float    pending_x;        /* surface-normalised latest MOVE */
    float    pending_y;
} Wc3CameraPanPointer;

typedef struct {
    uint8_t  active;           /* at least one camera finger owns the pan */
    uint8_t  rebase_pending;
    uint32_t frame;            /* CSimpleMessageFrame at ui+0x250 */
    uint32_t camera;
    float    target[3];        /* frame+0x6C, diagnostics */
    Wc3CameraPanPointer pointers[DT_CAMERA_PAN_MAX];
} Wc3CameraPan;

static Wc3CameraPan g_camera_pan;

/*
 * One-finger drag amplification (product settings slider).  The native drag
 * keeps the terrain point under the finger, so one gesture moves the camera by
 * the screen-to-ground span of the finger's travel.  Scaling the world step of
 * the native update instead of the cursor keeps the pan continuous for the
 * whole slide; 100 percent is the native 1:1 drag.  The host publishes
 * WC3_PAN_SPEED_PERCENT before android_main, like the selection cap, so the
 * value is latched on the first camera gesture and never re-read in the hot
 * path.
 */
#define DT_CAMERA_PAN_SPEED_MIN 1.0f
#define DT_CAMERA_PAN_SPEED_MAX 4.0f
#define DT_CAMERA_PAN_SPEED_DEFAULT 1.0f

static float dt_camera_pan_speed(void)
{
    static int loaded;
    static float speed = DT_CAMERA_PAN_SPEED_DEFAULT;
    if (loaded) return speed;
    loaded = 1;
    const char *env = getenv("WC3_PAN_SPEED_PERCENT");
    if (env && *env) {
        char *end = NULL;
        const long percent = strtol(env, &end, 10);
        if (end && *end == '\0') {
            float value = (float)percent / 100.0f;
            if (!isfinite(value) || value < DT_CAMERA_PAN_SPEED_MIN)
                value = DT_CAMERA_PAN_SPEED_MIN;
            if (value > DT_CAMERA_PAN_SPEED_MAX)
                value = DT_CAMERA_PAN_SPEED_MAX;
            speed = value;
        }
    }
    dt_trace("field-camera-speed", dt_bits(speed), 0);
    return speed;
}

/*
 * Cursor-free camera pan.  The guest's native drag manager is driven directly
 * through CSimpleMessageFrame at CGameUI+0x250.  No mouse message is posted and
 * no virtual button is latched, so the second finger keeps the full cursor.
 *
 * Global mouse input (0x6FD4789C/A4) is swapped only around guest calls and
 * restored on every path.  frame+0x84 and frame+0x88 are zero between camera
 * events; otherwise the game's frame update would pan from the action finger.
 */
#define DT_FN_CAMERA_UNPROJECT   0x6F391F80u
#define DT_FN_CAMERA_READ_TARGET 0x6F360900u

static void dt_camera_vec_read(uint32_t va, float out[3])
{
    for (int i = 0; i < 3; i++) out[i] = dt_float(wc3_rd32g(va + (uint32_t)i * 4u));
}

static void dt_camera_vec_write(uint32_t va, const float v[3])
{
    for (int i = 0; i < 3; i++) wc3_wr32g(va + (uint32_t)i * 4u, dt_bits(v[i]));
}

static int dt_camera_vec_finite(const float v[3])
{
    return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

static void dt_camera_scope_save(uint32_t saved[3])
{
    if (!dt_guest_readable(DT_MOUSE_INPUT_XY, 12u)) {
        saved[0] = saved[1] = saved[2] = 0u;
        return;
    }
    saved[0] = wc3_rd32g(DT_MOUSE_INPUT_XY);
    saved[1] = wc3_rd32g(DT_MOUSE_INPUT_XY + 4u);
    saved[2] = wc3_rd32g(DT_MOUSE_INPUT_Z);
}

static void dt_camera_scope_set(float x, float y, float z)
{
    if (!dt_guest_readable(DT_MOUSE_INPUT_XY, 12u)) return;
    wc3_wr32g(DT_MOUSE_INPUT_XY, dt_bits(x));
    wc3_wr32g(DT_MOUSE_INPUT_XY + 4u, dt_bits(y));
    wc3_wr32g(DT_MOUSE_INPUT_Z, dt_bits(z));
}

static void dt_camera_scope_restore(const uint32_t saved[3])
{
    if (!dt_guest_readable(DT_MOUSE_INPUT_XY, 12u)) return;
    wc3_wr32g(DT_MOUSE_INPUT_XY, saved[0]);
    wc3_wr32g(DT_MOUSE_INPUT_XY + 4u, saved[1]);
    wc3_wr32g(DT_MOUSE_INPUT_Z, saved[2]);
}

/* Native 0x6F394490 refuses middle-drag while the drag-scroll manager gate is
 * set.  That gate is also left dirty by a UI contact, and the first finger may
 * already be an ACTION cursor holding the game's virtual mouse.  The direct
 * camera drag owns no mouse button and neither posts nor waits for messages,
 * so clear the gate only for the guest call and put it back afterwards. */
static uint32_t dt_camera_manager_gate_clear(uint32_t manager)
{
    if (!manager || !dt_guest_readable(manager + DT_DRAG_MANAGER_GATE, 4u))
        return 0u;
    const uint32_t saved = wc3_rd32g(manager + DT_DRAG_MANAGER_GATE);
    if (saved != 0u)
        wc3_wr32g(manager + DT_DRAG_MANAGER_GATE, 0u);
    return saved;
}

static void dt_camera_manager_gate_restore(uint32_t manager, uint32_t saved)
{
    if (saved == 0u) return;
    if (!manager || !dt_guest_readable(manager + DT_DRAG_MANAGER_GATE, 4u))
        return;
    wc3_wr32g(manager + DT_DRAG_MANAGER_GATE, saved);
}

static int dt_camera_pan_count(void)
{
    int count = 0;
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        if (g_camera_pan.pointers[i].active) count++;
    }
    return count;
}

static Wc3CameraPanPointer *dt_camera_pan_find(uint32_t pointer_id,
                                               uint32_t gesture_id)
{
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        Wc3CameraPanPointer *p = &g_camera_pan.pointers[i];
        if (p->active && (uint32_t)p->pointer == pointer_id &&
            p->gesture_id == gesture_id) {
            return p;
        }
    }
    return NULL;
}

/* Unproject one finger point under the current camera.  The caller's global
 * mouse scope is restored on every path. */
static int dt_camera_unproject_at(CPU *c, uint32_t frame, float x, float y,
                                  float z, float out[3])
{
    if (!c || !frame || !dt_guest_readable(frame, DT_DRAG_MARK + 4u))
        return 0;
    uint32_t saved[3];
    dt_camera_scope_save(saved);
    dt_camera_scope_set(x, y, z);
    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) {
        dt_camera_scope_restore(saved);
        return 0;
    }
    const uint32_t args[2] = { scratch, dt_bits(z) };
    (void)dt_call_thiscall(c, frame, DT_FN_CAMERA_UNPROJECT, 2, args);
    dt_camera_vec_read(scratch, out);
    dt_scratch_free(scratch);
    dt_camera_scope_restore(saved);
    return dt_camera_vec_finite(out);
}

/* Safety net for map changes and stale queue entries.  No mouse state is
 * touched: the recognizer's END is the normal path for a live gesture. */
void dt_camera_pan_reset(void)
{
    if (g_camera_pan.active && g_camera_pan.frame &&
        dt_guest_readable(g_camera_pan.frame, DT_DRAG_MARK + 4u)) {
        wc3_wr32g(g_camera_pan.frame + DT_DRAG_ACTIVE, 0u);
        wc3_wr32g(g_camera_pan.frame + DT_DRAG_MARK, 0u);
    }
    memset(&g_camera_pan, 0, sizeof(g_camera_pan));
}

/* Common anchor preparation for every camera finger.  Both the initial pan
 * and an added finger need the same event point, world pick and depth before
 * they diverge: begin starts the drag manager, add only records the anchor. */
typedef enum {
    DT_CAMERA_ANCHOR_OK = 0,
    DT_CAMERA_ANCHOR_NO_POINT,
    DT_CAMERA_ANCHOR_NO_PICK,
} DtCameraAnchorStatus;

typedef struct {
    uint32_t scratch;
    uint32_t point;
    uint32_t pick;
    float z;
    float event_x;
    float event_y;
} DtCameraAnchor;

static DtCameraAnchorStatus dt_camera_anchor_prepare(
    CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
    uint32_t width, uint32_t height, DtCameraAnchor *out)
{
    if (!out) return DT_CAMERA_ANCHOR_NO_POINT;
    memset(out, 0, sizeof *out);

    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) return DT_CAMERA_ANCHOR_NO_POINT;
    out->scratch = scratch;
    out->point = scratch + DT_POINT_OFFSET;
    out->pick = scratch + DT_PICK_OFFSET;
    if (!dt_event_point(c, ev->x, ev->y, width, height, out->point)) {
        dt_scratch_free(scratch);
        memset(out, 0, sizeof *out);
        return DT_CAMERA_ANCHOR_NO_POINT;
    }

    uint32_t wx = 0u;
    uint32_t wy = 0u;
    uint32_t wz = 0u;
    if (!dt_pick_world(c, ctx, wc3_rd32g(out->point),
                       wc3_rd32g(out->point + 4u), out->pick,
                       &wx, &wy, &wz) ||
        !isfinite(dt_float(wz))) {
        dt_scratch_free(scratch);
        memset(out, 0, sizeof *out);
        return DT_CAMERA_ANCHOR_NO_PICK;
    }

    out->z = dt_float(wz);
    out->event_x = dt_float(wc3_rd32g(out->point));
    out->event_y = dt_float(wc3_rd32g(out->point + 4u));
    wc3_wr32g(out->point + 8u, dt_bits(out->z));
    return DT_CAMERA_ANCHOR_OK;
}

static void dt_camera_anchor_free(DtCameraAnchor *anchor)
{
    if (!anchor || !anchor->scratch) return;
    dt_scratch_free(anchor->scratch);
    anchor->scratch = 0;
}

/* Add a second (or later) camera finger to the live pan.  The native drag
 * manager already has a target; only this finger's own anchor is needed. */
static int dt_camera_pan_add(CPU *c, const DtContext *ctx,
                             const Wc3DirectTouchEvent *ev,
                             uint32_t width, uint32_t height,
                             uint32_t frame)
{
    if (!c || !ctx || !ctx->world || !frame) return 0;

    int slot_index = -1;
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        const Wc3CameraPanPointer *p = &g_camera_pan.pointers[i];
        if (p->active && (uint32_t)p->pointer == ev->pointer_id) {
            slot_index = (int)i;
            break;
        }
    }
    if (slot_index < 0) {
        for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
            if (!g_camera_pan.pointers[i].active) {
                slot_index = (int)i;
                break;
            }
        }
    }
    if (slot_index < 0) return 0;

    DtCameraAnchor anchor;
    const DtCameraAnchorStatus anchor_status =
        dt_camera_anchor_prepare(c, ctx, ev, width, height, &anchor);
    if (anchor_status != DT_CAMERA_ANCHOR_OK) {
        if (anchor_status == DT_CAMERA_ANCHOR_NO_PICK) {
            dt_trace("field-camera-add-pick", dt_bits(ev->x),
                     dt_bits(ev->y));
        }
        return 0;
    }

    float world[3] = { 0.0f, 0.0f, 0.0f };
    const int projected = dt_camera_unproject_at(
        c, frame, anchor.event_x, anchor.event_y, anchor.z, world);
    dt_camera_anchor_free(&anchor);
    if (!projected) {
        dt_trace("field-camera-add-projection",
                 dt_bits(anchor.event_x), dt_bits(anchor.event_y));
        return 0;
    }

    const float z = anchor.z;
    const float event_x = anchor.event_x;
    const float event_y = anchor.event_y;
    Wc3CameraPanPointer *p = &g_camera_pan.pointers[slot_index];
    memset(p, 0, sizeof(*p));
    p->active = 1;
    p->pointer = (uint8_t)ev->pointer_id;
    p->gesture_id = ev->gesture_id;
    p->z = z;
    p->last_x = event_x;
    p->last_y = event_y;
    memcpy(p->last_world, world, sizeof(world));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("cam-add ptr=%u gid=%u px=%08X py=%08X z=%08X "
           "world=%08X/%08X/%08X",
           ev->pointer_id, ev->gesture_id, dt_bits(event_x), dt_bits(event_y),
           dt_bits(z), dt_bits(world[0]), dt_bits(world[1]),
           dt_bits(world[2]));
#endif
    dt_trace("field-camera-add", ev->pointer_id, ev->gesture_id);
    return 1;
}

int dt_camera_pan_begin(CPU *c, const DtContext *ctx,
                               const Wc3DirectTouchEvent *ev,
                               uint32_t width, uint32_t height)
{
    if (!c || !ctx || !ctx->ui || !ctx->world) return 0;
    if (dt_paused(c)) return 0;
    if (!dt_call_ui_bool(c, ctx->ui, DT_FN_IN_GAME)) return 0;
    if (!dt_guest_readable(ctx->ui + DT_UI_DRAG_MANAGER, 4u) ||
        !dt_guest_readable(ctx->ui + DT_UI_DRAG_FRAME, 4u)) return 0;

    const uint32_t frame = wc3_rd32g(ctx->ui + DT_UI_DRAG_FRAME);
    if (!frame || !dt_guest_readable(frame, DT_DRAG_MARK + 4u)) return 0;
    const uint32_t camera = dt_camera(ctx->ui);
    if (!camera) return 0;

    if (g_camera_pan.active) {
        if (g_camera_pan.frame == frame && g_camera_pan.camera == camera) {
            const int added =
                dt_camera_pan_add(c, ctx, ev, width, height, frame);
            if (added) dt_field_click_cancel_camera(ev);
            return added;
        }
        dt_camera_pan_reset();
    }

    const uint32_t manager = wc3_rd32g(ctx->ui + DT_UI_DRAG_MANAGER);
    const uint32_t manager_gate = dt_camera_manager_gate_clear(manager);
    if (manager_gate != 0u)
        dt_trace("field-camera-gate-bypass", manager_gate, manager);
    if (dt_call_thiscall(c, camera, DT_FN_CAMERA_CAN_DRAG, 0, NULL) != 0u) {
        dt_trace("field-camera-can-drag", camera, 0);
        dt_camera_manager_gate_restore(manager, manager_gate);
        return 0;
    }

    DtCameraAnchor anchor;
    const DtCameraAnchorStatus anchor_status =
        dt_camera_anchor_prepare(c, ctx, ev, width, height, &anchor);
    if (anchor_status != DT_CAMERA_ANCHOR_OK) {
        if (anchor_status == DT_CAMERA_ANCHOR_NO_PICK) {
            dt_trace("field-camera-pick", dt_bits(ev->x), dt_bits(ev->y));
        }
        dt_camera_manager_gate_restore(manager, manager_gate);
        return 0;
    }

    /* Same direct drag-manager sequence as the native middle-button path, but
     * without SetInputMode: globals at the finger first, then
     * 0x6F391170(frame, &point).  No mouse message is posted and no button is
     * latched, so the action finger keeps its cursor and left button.  Native
     * 0x6F0EF2C5 copies event+0x24/+0x28 into the global mouse, i.e. the
     * pick-event space produced by 0x6F8B38A0 (nx*0.8, (1-ny)*0.6), not raw
     * client pixels.  Client pixels skew the ray by 1/0.8 in X and 1/0.6 in Y
     * and couple the screen axes. */
    const float event_x = anchor.event_x;
    const float event_y = anchor.event_y;
    const float z = anchor.z;
    uint32_t saved[3];
    dt_camera_scope_save(saved);
    dt_camera_scope_set(event_x, event_y, z);
    dt_trace("field-camera-mode-neutral",
             wc3_rd32g(ctx->ui + DT_UI_ACTIVE_MODE),
             dt_ui_mode_read(ctx->ui, DT_UI_SELECT_MODE));
    const uint32_t arg = anchor.point;
    const uint32_t started =
        dt_call_thiscall(c, frame, DT_FN_CAMERA_DRAG_BEGIN, 1, &arg);
    if (started == 0u) {
        wc3_wr32g(frame + DT_DRAG_ACTIVE, 0u);
        wc3_wr32g(frame + DT_DRAG_MARK, 0u);
        dt_camera_scope_restore(saved);
        dt_camera_manager_gate_restore(manager, manager_gate);
        dt_camera_anchor_free(&anchor);
        dt_trace("field-camera-begin-rejected", frame, 0);
        return 0;
    }
    float target[3] = { 0.0f, 0.0f, 0.0f };
    float world[3] = { 0.0f, 0.0f, 0.0f };
    dt_camera_vec_read(frame + DT_DRAG_TARGET, target);
    dt_camera_vec_read(frame + DT_DRAG_WORLD, world);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("cam-begin px=%08X py=%08X z=%08X "
           "target=%08X/%08X/%08X world=%08X/%08X/%08X",
           dt_bits(event_x), dt_bits(event_y), dt_bits(z),
           dt_bits(target[0]), dt_bits(target[1]), dt_bits(target[2]),
           dt_bits(world[0]), dt_bits(world[1]), dt_bits(world[2]));
#endif
    (void)dt_call_thiscall(c, frame, DT_FN_CAMERA_DRAG_CANCEL, 0, NULL);
    wc3_wr32g(frame + DT_DRAG_MARK, 0u);
    dt_camera_scope_restore(saved);
    dt_camera_manager_gate_restore(manager, manager_gate);
    dt_camera_anchor_free(&anchor);

    if (!dt_camera_vec_finite(target) || !dt_camera_vec_finite(world)) {
        dt_trace("field-camera-projection", dt_bits(target[0]),
                 dt_bits(world[0]));
        return 0;
    }
    memset(&g_camera_pan, 0, sizeof(g_camera_pan));
    g_camera_pan.active = 1;
    g_camera_pan.frame = frame;
    g_camera_pan.camera = camera;
    memcpy(g_camera_pan.target, target, sizeof(target));
    Wc3CameraPanPointer *pan = &g_camera_pan.pointers[0];
    pan->active = 1;
    pan->pointer = (uint8_t)ev->pointer_id;
    pan->gesture_id = ev->gesture_id;
    pan->z = z;
    pan->last_x = event_x;
    pan->last_y = event_y;
    memcpy(pan->last_world, world, sizeof(world));
    dt_field_click_cancel_camera(ev);
    dt_trace("field-camera-begin", dt_bits(ev->x), dt_bits(ev->y));
    return 1;
}

/* MOVE only records the latest point for that finger.  One native update per
 * pending finger is applied after the service drains its batch, so a 120 Hz
 * touch stream does not cause 120 guest camera dispatches per pump. */
void dt_camera_pan_move(const Wc3DirectTouchEvent *ev)
{
    Wc3CameraPanPointer *p = dt_camera_pan_find(ev->pointer_id,
                                                ev->gesture_id);
    if (!p) {
        dt_log("field-camera-move ignored ptr=%u gid=%u", ev->pointer_id,
               ev->gesture_id);
        return;
    }
    p->pending_x = ev->x;
    p->pending_y = ev->y;
    p->pending = 1;
}

void dt_camera_pan_end(CPU *c, const Wc3DirectTouchEvent *ev)
{
    Wc3CameraPanPointer *p = dt_camera_pan_find(ev->pointer_id,
                                                ev->gesture_id);
    if (!p) return;

    const int remaining = dt_camera_pan_count() - 1;
    memset(p, 0, sizeof(*p));
    if (remaining > 0) {
        dt_trace("field-camera-end-one", ev->pointer_id,
                 (uint32_t)remaining);
        return;
    }
    if (c && g_camera_pan.frame &&
        dt_guest_readable(g_camera_pan.frame, DT_DRAG_MARK + 4u)) {
        (void)dt_call_thiscall(c, g_camera_pan.frame,
                               DT_FN_CAMERA_DRAG_CANCEL, 0, NULL);
        wc3_wr32g(g_camera_pan.frame + DT_DRAG_ACTIVE, 0u);
        wc3_wr32g(g_camera_pan.frame + DT_DRAG_MARK, 0u);
    }
    memset(&g_camera_pan, 0, sizeof(g_camera_pan));
    dt_trace("field-camera-end", dt_bits(ev->x), dt_bits(ev->y));
}

/* Same conversion as 0x6F074010 + 0x6F8B38A0: the global mouse that
 * 0x6F391F80 consumes is in pick-event space, not client pixels. */
static int dt_camera_event_point(CPU *c, float nx, float ny,
                                 uint32_t width, uint32_t height,
                                 float *out_x, float *out_y)
{
    *out_x = 0.0f;
    *out_y = 0.0f;
    const uint32_t out = dt_scratch_alloc();
    if (!out) return 0;
    const int ok = dt_event_point(c, nx, ny, width, height, out);
    if (ok) {
        *out_x = dt_float(wc3_rd32g(out));
        *out_y = dt_float(wc3_rd32g(out + 4u));
    }
    dt_scratch_free(out);
    return ok;
}

/* Rebase one idle finger after another finger moved the camera.  Its own
 * anchor must follow the camera so its next MOVE does not undo that pan. */
static void dt_camera_pan_rebase_pointer(CPU *c, Wc3CameraPanPointer *p)
{
    float cur[3] = { 0.0f, 0.0f, 0.0f };
    if (dt_camera_unproject_at(c, g_camera_pan.frame, p->last_x, p->last_y,
                               p->z, cur)) {
        memcpy(p->last_world, cur, sizeof(cur));
    }
}

static void dt_camera_pan_rebase_others(CPU *c,
                                        const Wc3CameraPanPointer *skip)
{
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        Wc3CameraPanPointer *p = &g_camera_pan.pointers[i];
        if (p->active && p != skip)
            dt_camera_pan_rebase_pointer(c, p);
    }
}

/* A portrait follow or minimap drag owns the camera for now.  Drop the queued
 * movement of every camera finger and re-anchor all of them, so the pan does
 * not jump when the conflict clears. */
static void dt_camera_pan_rebase_conflict(CPU *c, uint32_t width,
                                          uint32_t height)
{
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        Wc3CameraPanPointer *p = &g_camera_pan.pointers[i];
        if (!p->active) continue;
        float px = p->last_x;
        float py = p->last_y;
        if (p->pending) {
            float nx = 0.0f;
            float ny = 0.0f;
            if (dt_camera_event_point(c, p->pending_x, p->pending_y,
                                      width, height, &nx, &ny)) {
                px = nx;
                py = ny;
                p->last_x = px;
                p->last_y = py;
            }
            p->pending = 0;
        }
        float cur[3] = { 0.0f, 0.0f, 0.0f };
        if (dt_camera_unproject_at(c, g_camera_pan.frame, px, py, p->z,
                                   cur)) {
            memcpy(p->last_world, cur, sizeof(cur));
        }
    }
    g_camera_pan.rebase_pending = 1;
}

static void dt_camera_pan_update(CPU *c, Wc3CameraPanPointer *p,
                                 float px, float py, const float *anchor)
{
    /* NULL is the native 1:1 grab: the anchor is the world point the previous
     * update stored.  An explicit anchor lets the caller scale the step. */
    const float *wall = anchor ? anchor : p->last_world;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("cam-apply ptr=%u gid=%u px=%08X py=%08X z=%08X "
           "anchor=%08X/%08X/%08X",
           p->pointer, p->gesture_id, dt_bits(px), dt_bits(py), dt_bits(p->z),
           dt_bits(wall[0]), dt_bits(wall[1]), dt_bits(wall[2]));
#endif
    dt_camera_scope_set(px, py, p->z);
    dt_camera_vec_write(g_camera_pan.frame + DT_DRAG_WORLD, wall);
    wc3_wr32g(g_camera_pan.frame + DT_DRAG_ACTIVE, 1u);
    wc3_wr32g(g_camera_pan.frame + DT_DRAG_MARK, 1u);
    (void)dt_call_thiscall(c, g_camera_pan.frame,
                           DT_FN_CAMERA_DRAG_UPDATE, 0, NULL);
    wc3_wr32g(g_camera_pan.frame + DT_DRAG_ACTIVE, 0u);
    wc3_wr32g(g_camera_pan.frame + DT_DRAG_MARK, 0u);

    float target[3] = { 0.0f, 0.0f, 0.0f };
    float world[3] = { 0.0f, 0.0f, 0.0f };
    dt_camera_vec_read(g_camera_pan.frame + DT_DRAG_TARGET, target);
    dt_camera_vec_read(g_camera_pan.frame + DT_DRAG_WORLD, world);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("cam-apply-out ptr=%u gid=%u "
           "target=%08X/%08X/%08X world=%08X/%08X/%08X",
           p->pointer, p->gesture_id,
           dt_bits(target[0]), dt_bits(target[1]), dt_bits(target[2]),
           dt_bits(world[0]), dt_bits(world[1]), dt_bits(world[2]));
#endif
    if (dt_camera_vec_finite(target) && dt_camera_vec_finite(world)) {
        memcpy(g_camera_pan.target, target, sizeof(target));
        memcpy(p->last_world, world, sizeof(world));
    }
    p->pending = 0;
    p->last_x = px;
    p->last_y = py;
}

void dt_camera_pan_apply(CPU *c, const DtContext *ctx,
                         uint32_t width, uint32_t height)
{
    (void)ctx;
    if (!c || !g_camera_pan.active) return;
    int pending = 0;
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        if (g_camera_pan.pointers[i].active &&
            g_camera_pan.pointers[i].pending) {
            pending = 1;
            break;
        }
    }
    if (!pending) return;
    /* A queued native click must be dispatched by the Win32 pump first; the
     * camera update is kept pending for the next service call. */
    if (hle_android_native_button_pending()) return;
    if (!g_camera_pan.frame ||
        !dt_guest_readable(g_camera_pan.frame, DT_DRAG_MARK + 4u)) {
        dt_camera_pan_reset();
        return;
    }

    if (dt_camera_conflict_active()) {
        dt_camera_pan_rebase_conflict(c, width, height);
        return;
    }

    uint32_t saved[3];
    dt_camera_scope_save(saved);
    const float speed = dt_camera_pan_speed();
    for (uint32_t i = 0; i < DT_CAMERA_PAN_MAX; i++) {
        Wc3CameraPanPointer *p = &g_camera_pan.pointers[i];
        if (!p->active || !p->pending) continue;
        float px = 0.0f;
        float py = 0.0f;
        if (!dt_camera_event_point(c, p->pending_x, p->pending_y,
                                   width, height, &px, &py)) {
            p->pending = 0;
            continue;
        }
        /* 100 percent is the native 1:1 grab and keeps that exact path.  Above
         * it the cursor stays on the finger and the world step is scaled, so
         * a long slide is limited by the map's camera bounds, not by the
         * surface edge (the finger cannot leave the screen). */
        if (speed > 1.0f) {
            float prev[3];
            float now[3];
            float anchor[3];
            if (dt_camera_unproject_at(c, g_camera_pan.frame, p->last_x,
                                       p->last_y, p->z, prev) &&
                dt_camera_unproject_at(c, g_camera_pan.frame, px, py, p->z,
                                       now)) {
                wc3_dt_camera_pan_amplified_anchor(now, prev, speed, anchor);
                dt_camera_pan_update(c, p, px, py, anchor);
            } else {
                dt_camera_pan_update(c, p, px, py, NULL);
            }
        } else {
            dt_camera_pan_update(c, p, px, py, NULL);
        }
        dt_camera_pan_rebase_others(c, p);
    }
    dt_camera_scope_restore(saved);

    if (g_camera_pan.rebase_pending && g_camera_pan.camera) {
        const uint32_t out = dt_scratch_alloc();
        if (out) {
            const uint32_t args[1] = { out };
            (void)dt_call_thiscall(c, g_camera_pan.camera,
                                   DT_FN_CAMERA_READ_TARGET, 1, args);
            float live[3] = { 0.0f, 0.0f, 0.0f };
            dt_camera_vec_read(out, live);
            if (dt_camera_vec_finite(live)) {
                memcpy(g_camera_pan.target, live, sizeof(live));
                dt_camera_vec_write(g_camera_pan.frame + DT_DRAG_TARGET,
                                    g_camera_pan.target);
            }
            dt_scratch_free(out);
        }
        g_camera_pan.rebase_pending = 0;
    }
}


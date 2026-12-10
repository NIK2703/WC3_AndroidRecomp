/*
 * hle_direct_touch.h - guest-side executor for direct-touch events.
 *
 * The controls layer publishes pointer-free events through
 * runtime/ipc/direct_touch_event.h.  This module owns the other side of that
 * queue: it runs only on the main guest thread, at the message-pump boundary.
 *
 * The queue carries:
 *   - semantic TAP: resolved against the live CGameUI/CWorldFrameWar3;
 *     orders go through the native world click/order handlers and selection
 *     through the native selection builder.  A semantic event tagged
 *     PORTRAIT instead resolves against the portrait's displayed unit:
 *     FOLLOW_START makes the native camera follow it immediately, and
 *     HOLD_RELEASE clears that follow.  The current recognizer does not emit
 *     a portrait tap; a stale queued TAP is still resolved for compatibility.
 *     LONG_PRESS remains reserved for a queued event from an older build and
 *     no longer runs a semantic selection.
 *   - raw POINTER_DOWN/MOVE/UP/CANCEL: NATIVE-routed contacts are forwarded
 *     to the native Win32 mouse path, which is what makes command-card
 *     buttons, menus and targeting/placement work without the overlay touch
 *     engine.  A MINIMAP-routed contact is consumed here instead: the
 *     executor clamps its DOWN/MOVE points to the published panel and applies
 *     the native inverse-matrix camera action directly.  It posts no mouse
 *     message and owns no button, so a second finger can keep selecting or
 *     ordering.  A stale NATIVE press inside the published rectangle is
 *     claimed only when no other native gesture or field selection owns the
 *     world; its UP/CANCEL ends the follow.
 *   - FIELD_CAMERA_BEGIN/MOVE/END: the quick battlefield swipe.  The executor
 *     drives the native camera drag manager directly without a virtual mouse
 *     button.  Several fingers may own camera gestures at once; each keeps
 *     its own world anchor and contributes its relative movement.
 *   - FIELD_SELECT_BEGIN/MOVE/END: the battlefield selection press.  At the
 *     long-press deadline the executor posts the native left button DOWN and
 *     keeps it down for the whole gesture; moves are the native selection
 *     rectangle and the finger release posts the matching UP.  A stationary
 *     release is therefore a native click that selects one unit, and a drag
 *     commits the native box selection.
 *   - the selected-unit panel grid and the inventory bar are the native-route
 *     gestures the executor claims itself.  Touching or dragging onto a grid
 *     button activates that subgroup immediately; a tap on a button of the
 *     already-active subgroup selects that individual unit, while a tap that
 *     activates a different subgroup keeps the whole squad selected.  In
 *     target mode the same press applies the unit as a target instead of
 *     waiting for the native 0x50065 click on release.  A gesture that starts
 *     on an occupied inventory slot is replayed on release as the native left
 *     click (use) or right click + left click (swap/move/drop).
 *
 * The overlay engine remains only for overlay control elements.  It is never
 * used as a fallback for a native HUD or targeting touch in direct mode.
 */
#ifndef WC3_HLE_DIRECT_TOUCH_H
#define WC3_HLE_DIRECT_TOUCH_H

#include <stdint.h>

#include "cpu.h"
#include "direct_touch_event.h"
#include "wc3_debug.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Record the main guest thread and connect the queue wake to the Win32
 * message wait.  Called once from hle_android_start(). */
void wc3_hle_direct_touch_start(void);

/* Producer sink installed into the overlay controls layer.  It is safe on the
 * Android input thread: it only enqueues a fixed-size event. */
void wc3_hle_direct_touch_enqueue(const Wc3DirectTouchEvent *event,
                                  void *user);

/* Consumer.  Must be called at the message-pump boundary on the main guest
 * thread.  width/height are the guest client size; they convert the event's
 * surface-normalised coordinates to client pixels and then through the same
 * 0x6F8B38A0 conversion the native mouse path uses before picking. */
void wc3_hle_direct_touch_service(CPU *c, uint32_t width, uint32_t height);

/* ---- debug-only bounded input probe -------------------------------------
 *
 * The probe answers the "first battlefield tap after a panel click is idle"
 * question without guessing.  probe_begin() is called by the panel gesture
 * (command card, inventory, grid, beacon); while the probe is active every
 * native post/take/dispatch, every mouse injection and every field release
 * appends a line with the guest's own input ring at 0x6FD3D410 and the raw
 * CGameUI mode fields.  probe_mark() adds a step; probe_end() stops early.
 * The probe expires on its own.  There is no release form: the declarations,
 * definitions and every call site exist only under the debug tag, so release
 * contains no probe code or logging at all.
 */
#if WC3_DEBUG && WC3_DEBUG_INPUT
void wc3_hle_direct_touch_tracef(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
void wc3_hle_direct_touch_probe_begin(const char *reason,
                                      uint32_t a, uint32_t b);
void wc3_hle_direct_touch_probe_mark(const char *what, uint32_t a, uint32_t b);
int wc3_hle_direct_touch_probe_active(void);
void wc3_hle_direct_touch_probe_end(const char *reason);
#endif

/* True when a queued event can be consumed by the calling thread right now:
 * it is the main guest thread and no direct dispatch is already in progress.
 * GetMessageA uses this to avoid spinning on the queue from a worker thread or
 * from a nested pump inside a direct guest call. */
int wc3_hle_direct_touch_can_service(void);

/* Release a direct-owned native mouse button, clear a latched camera follow,
 * and drop any queued events when the game leaves the in-game UI.  Safe from
 * any thread: the camera release is deferred to the main guest thread. */
void wc3_hle_direct_touch_reset(void);

/* Lock-free routing snapshot for the Android input thread, one of
 * Wc3DirectTouchRoute.  FIELD means the semantic battlefield recognizer,
 * including its native camera and selection drags; NATIVE means raw pointer
 * phases for the native UI (HUD, menus, targeting/placement); PORTRAIT means the touch is inside the published
 * portrait frame; LEGACY means the UI singleton is not up yet and the
 * controls layer must keep the pointer on the overlay path.  The controls
 * layer derives its MINIMAP owner from the separate minimap rectangle, not
 * from this route.  The guest-thread service updates it at every
 * message-pump boundary.  Safe to call from any thread. */
int wc3_hle_direct_touch_route(void);

/* Lock-free snapshot of the visible portrait frame, in surface-normalised
 * coordinates (0..1, top-left origin).  Returns 1 and fills all four bounds
 * when the portrait is on screen; returns 0 otherwise.  The guest-thread
 * service republishes it at every message-pump boundary, so the Android input
 * thread can claim a portrait touch without calling guest code. */
int wc3_hle_direct_touch_portrait_rect(float *left, float *top,
                                       float *right, float *bottom);

/* Lock-free snapshot of the visible minimap frame, same contract as the
 * portrait rectangle.  The controls layer claims a touch over the larger
 * input area below.  This visible frame is the backstop for a stale NATIVE
 * press that would otherwise become a mouse drag; the cursor-free camera
 * follow uses the input-area snapshot and posts no mouse message. */
int wc3_hle_direct_touch_minimap_rect(float *left, float *top,
                                      float *right, float *bottom);

/* Lock-free snapshot of the minimap's full input area.  It shares the
 * native frame's left/right/bottom edges but extends the top edge to the
 * console top, because the visible minimap panel reaches higher than the
 * frame the native mouse handler accepts.  The controls gate claims touches
 * in this rectangle and the cursor-free camera follow clamps to it.
 * Beacon placement maps its point into the visible child frame separately. */
int wc3_hle_direct_touch_minimap_input_rect(float *left, float *top,
                                            float *right, float *bottom);

/* Lock-free snapshot of the visible beacon button (MinimapSignal) frame,
 * same contract as the portrait rectangle.  The controls layer forces a touch
 * that starts inside it to the raw NATIVE route so the guest beacon gesture
 * claims the press before any native mouse button is posted. */
int wc3_hle_direct_touch_beacon_rect(float *left, float *top,
                                     float *right, float *bottom);

/* Lock-free snapshot of the visible command card in surface-normalised
 * coordinates.  The card's top row overlaps the field rectangle (the card
 * starts at 0.7817 and the field ends at 0.85), so the controls layer forces
 * a press that starts inside the card to the raw NATIVE route before the
 * field recognizer can turn it into a world tap. */
int wc3_hle_direct_touch_command_rect(float *left, float *top,
                                      float *right, float *bottom);

/* Lock-free snapshot of the visible selected-unit grid in
 * surface-normalised coordinates.  The grid's top row starts above the field
 * bottom (the 6x2 panel reaches roughly y 0.82 while the field ends at 0.85),
 * so the controls layer must claim the whole grid for the raw NATIVE route
 * before the field recognizer turns a unit tap into a world selection. */
int wc3_hle_direct_touch_grid_rect(float *left, float *top,
                                   float *right, float *bottom);

/* Lock-free snapshot of the live inventory slot-button union in
 * surface-normalised coordinates.  The inventory bar sits left of the
 * command card and its top row overlaps the field rectangle (the slot centres
 * are around y 0.8355 while the field ends at 0.85), so the controls layer
 * must claim the whole union for the raw NATIVE route before the field
 * recognizer turns an item press into a world click. */
int wc3_hle_direct_touch_inventory_rect(float *left, float *top,
                                        float *right, float *bottom);

/* Lock-free snapshot of the visible hero-bar slot union in
 * surface-normalised coordinates.  The bar is anchored in the upper-left and
 * its lower slots can overlap the field rectangle; the controls layer forces
 * a press inside this union to the raw NATIVE route.  The guest hero handler
 * then applies a unit target when a target mode is live, and leaves a normal
 * tap to the native hero-bar selection. */
int wc3_hle_direct_touch_hero_rect(float *left, float *top,
                                   float *right, float *bottom);

/* Lock-free snapshot of the CPeonBar idle-worker icon in surface-normalised
 * coordinates.  Its upper edge overlaps the field rectangle, so the controls
 * layer forces a press inside it to the raw NATIVE route; otherwise a tap
 * with a selected unit would become a world order.  An empty rect means the
 * icon is not on screen. */
int wc3_hle_direct_touch_peon_rect(float *left, float *top,
                                   float *right, float *bottom);

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_DIRECT_TOUCH_H */

/* Context, picking and selection helpers for hle_direct_touch.c.
 * Moved verbatim out of hle_direct_touch.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_DIRECT_TOUCH_CONTEXT_H
#define WC3_HLE_ANDROID_DIRECT_TOUCH_CONTEXT_H

/*
 * Track the live UI/world pointers while the queue is empty.  Calling this
 * only when an event is queued would leave g_last_* at the previous map:
 * the first tap after a transition would then look like a stale event and
 * be discarded.  The queue is empty here, so adopting a new pointer cannot
 * rescue a stale event; it only keeps the next comparison honest.
 *
 * Pointer-only: no guest calls, no dispatch.  Runs on the main guest thread
 * through wc3_hle_direct_touch_can_service().
 */
#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6 measurement: the idle pump republishes nine control snapshots, and the
 * control layer reads them.  Deciding whether to throttle that needs the
 * number per *frame*, not per pump, so count pumps, published snapshots and
 * the idle share, and print the shares every 256 pumps against the presented
 * frame count (wc3_frame_count.h).  Debug-only; release compiles none of it. */
static unsigned long long dt_c6_pumps, dt_c6_snaps, dt_c6_idle;
static unsigned long long dt_c6_last_pumps, dt_c6_last_snaps;
static unsigned long long dt_c6_last_idle, dt_c6_last_frames;
static unsigned long long dt_c6_last_get, dt_c6_last_peek;

static void dt_c6_dump(void)
{
    unsigned long long frames = wc3_present_frames();
    unsigned long long get_calls = 0, peek_calls = 0;
    wc3_pump_counts(&get_calls, &peek_calls);
    unsigned long long dp = dt_c6_pumps - dt_c6_last_pumps;
    unsigned long long ds = dt_c6_snaps - dt_c6_last_snaps;
    unsigned long long di = dt_c6_idle - dt_c6_last_idle;
    unsigned long long df = frames - dt_c6_last_frames;
    unsigned long long dg = get_calls - dt_c6_last_get;
    unsigned long long dk = peek_calls - dt_c6_last_peek;

    dt_c6_last_pumps = dt_c6_pumps;
    dt_c6_last_snaps = dt_c6_snaps;
    dt_c6_last_idle = dt_c6_idle;
    dt_c6_last_frames = frames;
    dt_c6_last_get = get_calls;
    dt_c6_last_peek = peek_calls;
    fprintf(stderr,
            "[direct-touch] cp6 pumps=%llu snaps=%llu idle=%llu frames=%llu "
            "pumps/frame=%.2f snaps/frame=%.2f idle/frame=%.2f "
            "get/frame=%.2f peek/frame=%.2f\n",
            dp, ds, di, df,
            df ? (double)dp / (double)df : 0.0,
            df ? (double)ds / (double)df : 0.0,
            df ? (double)di / (double)df : 0.0,
            df ? (double)dg / (double)df : 0.0,
            df ? (double)dk / (double)df : 0.0);
}
#else
#define dt_c6_dump() ((void)0)
#endif

static void dt_sync_idle_context(uint32_t width, uint32_t height)
{
    uint32_t ui = 0;
    uint32_t world = 0;
    int ui_global_ok = 0;
    int ui_window_ok = 0;
    if (dt_guest_readable(DT_UI_GLOBAL, 4)) {
        ui_global_ok = 1;
        ui = wc3_rd32g(DT_UI_GLOBAL);
        if (ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) {
            ui_window_ok = 1;
            world = wc3_rd32g(ui + DT_UI_WORLD_FRAME);
        }
        if (!world) world = dt_world_global_fallback();
    }
    /* Keep the input thread's portrait, minimap, beacon and command-card
     * rectangles fresh even while no direct event is queued: the next touch
     * must not hit a stale frame. */
    dt_snapshot_all(ui, width, height);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++dt_c6_snaps;
    ++dt_c6_idle;
    dt_trace_snapshots("idle");
#endif
    /* The snapshot decides between FIELD, MENU and NATIVE, including menus
     * and loading screens.  Only a missing UI is LEGACY.  The service entry
     * has already synchronized the pause-menu edge before this idle path.
     * Reuse the UI read and committed-window result above instead of probing
     * the same global and CGameUI range again. */
    dt_publish_route(
        dt_route_snapshot(ui, ui_global_ok, ui_window_ok));
    /* A partial context is a transition in progress.  Keep the previous
     * marker: an event produced now (for example a tap on the loading
     * screen) must still compare against the old map and be dropped. */
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (!ui || !world) {
        /* Menu/loading: the next world is a new map.  This also re-arms the
         * first-contact probe when a map reload reuses the old pointers. */
        dt_map_probe_clear();
    } else {
        dt_map_probe_arm(ui, world, "idle", 0);
    }
#endif
    if (!ui || !world) return;
    g_last_ui = ui;
    g_last_world = world;
}

/*
 * Exact readiness for the semantic executor.  NATIVE pointer events do not
 * need this context: they post Win32 mouse messages, while the MINIMAP route
 * reproduces the native camera action directly.  LEGACY here means "no
 * semantic field action", not "send the touch to the overlay engine".
 */
static Wc3DirectTouchRoute dt_ready_route_from_probe(
    CPU *c, DtContext *ctx, const DtUiProbe *probe, int pause_menu)
{
    Wc3DirectTouchRoute route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
    const char *reason = "unknown";
    int context_ok = 0;
    int in_game = 0;
    int target_active = 0;
    int select_active = 0;
    int active_eq = 0;
    uint32_t target_mode = 0;
    uint32_t active_mode = 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Command-mode words are read only for the debug readiness line. */
    uint32_t cmd_228 = 0;
    uint32_t cmd_238 = 0;
    uint32_t cmd_23c = 0;
    uint32_t cmd_240 = 0;
    int cmd_target = 0;
#endif

    /* The pause menu is a native menu.  It has no semantic executor path:
     * its contacts are raw pointer phases, exactly like the main menu.  The
     * native dispatch path does not need this context, so leave it zero. */
    if (pause_menu) {
        route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        reason = "pause-menu";
        goto done;
    }

    if (!dt_context_from_probe(ctx, 1, probe)) {
        /* Target/placement mode closes the click gate but still owns the
         * next world click.  Keep the route native so the release resolves
         * as a target confirmation instead of an ordinary UI click.  An open
         * pause menu is excluded: the menu owns that click.  Do NOT gate
         * native target replay on dt_paused(): dt_tap() drops semantic world
         * orders while paused, but a native target confirmation is not a
         * semantic order; drag-from-icon already confirms without checking
         * dt_paused().  The original 810af4e native replay had no dt_paused
         * gate either. */
        DtContext target_ctx;
        memset(&target_ctx, 0, sizeof target_ctx);
        if (dt_context_from_probe(&target_ctx, 0, probe) &&
            dt_target_mode_live(target_ctx.ui, probe->ui_ok) &&
            !pause_menu &&
            dt_call_ui_bool(c, target_ctx.ui, DT_FN_IN_GAME)) {
            *ctx = target_ctx;
            route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
            reason = "target-mode-closed-gate";
            goto done;
        }
        route = WC3_DIRECT_TOUCH_ROUTE_LEGACY;
        reason = "context";
#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_trace_context_failure();
#endif
        goto done;
    }
    context_ok = 1;
    in_game = dt_call_ui_bool(c, ctx->ui, DT_FN_IN_GAME);
    if (!in_game) {
        route = WC3_DIRECT_TOUCH_ROUTE_LEGACY;
        reason = "not-in-game";
        goto done;
    }

    target_mode = wc3_rd32g(ctx->ui + DT_UI_TARGET_MODE);
    target_active = target_mode && dt_mode_active(c, ctx->ui, target_mode);
    if (target_active) {
        route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        reason = "target-mode";
        goto done;
    }

    select_active = dt_mode_active(c, ctx->ui, ctx->mode);
    active_mode = wc3_rd32g(ctx->ui + DT_UI_ACTIVE_MODE);
    active_eq = active_mode == ctx->mode;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    cmd_228 = dt_ui_mode_read(ctx->ui, DT_UI_CMD_MODE_228);
    cmd_238 = dt_ui_mode_read(ctx->ui, DT_UI_CMD_MODE_238);
    cmd_23c = dt_ui_mode_read(ctx->ui, DT_UI_CMD_MODE_23C);
    cmd_240 = dt_ui_mode_read(ctx->ui, DT_UI_CMD_MODE_240);
    cmd_target = wc3_dt_command_target_mode(active_mode, target_mode,
                                            cmd_228, cmd_238, cmd_23c,
                                            cmd_240);
#endif
    if (select_active && active_eq) {
        route = WC3_DIRECT_TOUCH_ROUTE_FIELD;
        reason = "select-mode";
    } else {
        route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        reason = select_active ? "active-mode-mismatch"
                               : "select-mode-inactive";
    }

done:
#if !(WC3_DEBUG && WC3_DEBUG_INPUT)
    (void)reason;
    (void)context_ok;
#endif
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        const uint32_t ui = ctx ? ctx->ui : 0;
        dt_log("ready route=%s reason=%s ui=%08X world=%08X manager=%08X "
               "mode=%08X target=%08X active=%08X context=%d in_game=%d "
               "target_active=%d select_active=%d active_eq=%d "
               "cmd=%08X/%08X/%08X/%08X cmd_target=%d",
               dt_route_name(route), reason, ui,
               ctx ? ctx->world : 0, ctx ? ctx->manager : 0,
               ctx ? ctx->mode : 0, target_mode, active_mode, context_ok,
               in_game, target_active, select_active, active_eq,
               cmd_228, cmd_238, cmd_23c, cmd_240, cmd_target);
    }
#endif
    return route;
}

static Wc3DirectTouchRoute dt_ready_route(CPU *c, DtContext *ctx)
{
    const int pause_menu = dt_pause_menu_active();
    if (pause_menu) return WC3_DIRECT_TOUCH_ROUTE_NATIVE;
    DtUiProbe probe;
    dt_ui_probe(&probe);
    return dt_ready_route_from_probe(c, ctx, &probe, pause_menu);
}

/* Evaluate both routes from one already built UI probe.  A pause menu
 * short-circuits before the probe is consulted, matching the old path. */
static void dt_pump_routes_from_probe(CPU *c, DtContext *ctx,
                                      const DtUiProbe *probe, int pause_menu,
                                      Wc3DirectTouchRoute *route_out,
                                      Wc3DirectTouchRoute *physical_out)
{
    if (pause_menu) {
        *route_out = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        *physical_out = WC3_DIRECT_TOUCH_ROUTE_MENU;
        return;
    }
    *route_out = dt_ready_route_from_probe(c, ctx, probe, pause_menu);
    *physical_out = dt_route_snapshot_from_probe(probe, pause_menu);
}

/* One UI probe per pump boundary feeds both the semantic readiness check and
 * the physical route snapshot.  A pause menu short-circuits before the probe,
 * matching the old no-probe path. */
static void dt_pump_routes(CPU *c, DtContext *ctx, int pause_menu,
                           Wc3DirectTouchRoute *route_out,
                           Wc3DirectTouchRoute *physical_out)
{
    if (pause_menu) {
        *route_out = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        *physical_out = WC3_DIRECT_TOUCH_ROUTE_MENU;
        return;
    }
    DtUiProbe probe;
    dt_ui_probe(&probe);
    dt_pump_routes_from_probe(c, ctx, &probe, pause_menu, route_out,
                              physical_out);
}

static void dt_publish_service_route(Wc3DirectTouchRoute route,
                                     Wc3DirectTouchRoute physical)
{
    /* `route` is the semantic readiness for this pump.  The input thread
     * needs the physical owner instead: target/placement and transient panel
     * modes still live over the battlefield and must be recognized as a field
     * gesture, then resolved on release.  Publishing `route` here recreated
     * the split-route defect whenever a command changed the mode between
     * DOWN and UP. */
    (void)route;
    dt_publish_route(physical);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        static int last_published = -1;
        if ((int)physical != last_published) {
            last_published = (int)physical;
            dt_log("publish-service ready=%s physical=%s",
                   dt_route_name(route), dt_route_name(physical));
        }
    }
#endif
}

/*
 * Mirror CWorldFrameWar3::OnSelect's pick-context initialisation.  A tap
 * selects with a left click when the live selection cannot receive an order,
 * and uses the right-click context when it can.  A long press is the
 * left-click analogue and always uses the left-button context.  The button
 * changes the pick filters and the 0x20/0x04 flags, and therefore the object
 * class returned at pick+0x0C.
 */
static int dt_init_pick(CPU *c, const DtContext *ctx, uint32_t pick,
                        uint32_t button)
{
    const uint32_t ui = ctx->ui;
    const uint32_t world = ctx->world;
    const uint32_t select_gate = wc3_rd32g(world + DT_WORLD_SELECT_GATE);
    const uint32_t alt_gate = wc3_rd32g(world + DT_WORLD_ALT_GATE);

    wc3_wr32g(pick + 0x00u, 0);
    wc3_wr32g(pick + 0x04u, 2);

    if (select_gate & button) {
        uint32_t flags = 2u | 0x210u;
        const uint32_t select_mode = ctx->mode;
        const uint32_t drag_mode = wc3_rd32g(ui + DT_UI_DRAG_MODE);
        const uint32_t alt_mode = wc3_rd32g(ui + DT_UI_ALT_MODE);
        const int drag_active = dt_mode_active(c, ui, drag_mode);
        const int alt_active = dt_mode_active(c, ui, alt_mode);
        const int select_active = dt_mode_active(c, ui, select_mode);

        wc3_wr32g(pick + 0x00u, 1);
        if (button != 4u && !drag_active)
            flags |= 0x20u;
        if (alt_active)
            flags |= 0x84u;
        if (button != 4u && select_active)
            flags |= 0x04u;
        wc3_wr32g(pick + 0x04u, flags);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_log("pick-init select button=%u gate=%08X drag=%08X/%d "
               "alt=%08X/%d select=%08X/%d flags=%08X",
               button, select_gate, drag_mode, drag_active, alt_mode,
               alt_active, select_mode, select_active, flags);
#endif
    } else {
#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_log("pick-init select-skip button=%u gate=%08X", button,
               select_gate);
#endif
    }

    const int terrain_gate =
        dt_event_gate(c, world, DT_EVENT_ID_TERRAIN_GATE);
    if (terrain_gate && (alt_gate & button)) {
        wc3_wr32g(pick + 0x00u, wc3_rd32g(pick + 0x00u) | 2u);
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("pick-init terrain button=%u gate=%d alt=%08X pick=%08X "
           "flags=%08X", button, terrain_gate, alt_gate,
           wc3_rd32g(pick + 0x00u), wc3_rd32g(pick + 0x04u));
#endif

    return wc3_rd32g(pick + 0x00u) != 0;
}

/*
 * Pick a world target.  x_bits/y_bits are already in the native pick-event
 * coordinate space (see dt_event_point), not surface-normalised and not
 * client pixels.  Returns 0 when the native path would not pick at all (or
 * when phase 1 cannot represent the active targeting mode), 1 for a
 * unit/sprite and 2 for terrain.  On success the world point is read from the
 * pick context, and object is the raw pick object.  It is borrowed from the
 * pick context: 0x6F395410 reads event+0xC without releasing it, so the
 * executor must not release it either.  0x6F21B730 (ghost) and 0x6F1D73B0
 * (CUnit) create the reference that the executor releases after the action.
 */
static int dt_pick(CPU *c, const DtContext *ctx, uint32_t x_bits,
                   uint32_t y_bits, uint32_t pick, uint32_t button,
                   uint32_t *object, uint32_t *wx_bits, uint32_t *wy_bits,
                   uint32_t *wz_bits)
{
    *object = 0;
    *wx_bits = 0;
    *wy_bits = 0;
    *wz_bits = 0;

    const uint32_t target_mode = wc3_rd32g(ctx->ui + DT_UI_TARGET_MODE);
    if (target_mode && dt_mode_active(c, ctx->ui, target_mode)) {
        dt_trace("targeting-mode", target_mode, 0);
        dt_log("pick blocked target=%08X", target_mode);
        return 0;
    }

    const int init = dt_init_pick(c, ctx, pick, button);
    dt_log("pick init=%d button=%u", init, button);
    if (!init) return 0;

#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* The wrapper rejects before the raycast on its own gates: world+0x108,
     * the viewport rectangle and the pick upper bound at 0x6FABB988.  Dump
     * them so a zero result can be attributed without a second build. */
    if (dt_guest_readable(ctx->world, 0x13Cu) &&
        dt_guest_readable(0x6FABB988u, 4u)) {
        dt_log("pick gates world=%08X +108=%08X +12C=%08X +130=%08X "
               "+134=%08X +138=%08X ny=%.3f max=%.3f",
               ctx->world,
               wc3_rd32g(ctx->world + 0x108u),
               wc3_rd32g(ctx->world + 0x12Cu),
               wc3_rd32g(ctx->world + 0x130u),
               wc3_rd32g(ctx->world + 0x134u),
               wc3_rd32g(ctx->world + 0x138u),
               dt_float(y_bits), dt_float(wc3_rd32g(0x6FABB988u)));
    } else {
        dt_log("pick gates unreadable world=%08X", ctx->world);
    }
#endif

    const uint32_t args[5] = { x_bits, y_bits, pick, 1u, 1u };
    const int r = (int)dt_call_thiscall(c, ctx->world, DT_FN_PICK, 5, args);
    if (r != 1 && r != 2) {
        dt_log("pick result r=%d (no hit)", r);
        return 0;
    }

    *object = wc3_rd32g(pick + 0x0Cu);
    *wx_bits = wc3_rd32g(pick + 0x10u);
    *wy_bits = wc3_rd32g(pick + 0x14u);
    *wz_bits = wc3_rd32g(pick + 0x18u);
    dt_log("pick result r=%d object=%08X world=%.3f,%.3f,%.3f", r, *object,
           dt_float(*wx_bits), dt_float(*wy_bits), dt_float(*wz_bits));
    return r;
}

/* One scratch/point/pick frame shared by tap, smart order and long tap.
 * prepare() owns the scratch and the coordinate conversion; execute() fills
 * the pick result.  They are separate so the tap keeps its selection check
 * between the conversion and the pick, exactly as before. */
typedef struct {
    uint32_t scratch;
    uint32_t pick;
    uint32_t unit_out;
    uint32_t point;
    uint32_t object;
    uint32_t wx;
    uint32_t wy;
    uint32_t wz;
    int result;
} DtPickAt;

static DtPickAtStatus dt_pick_at_prepare(CPU *c,
                                         const Wc3DirectTouchEvent *ev,
                                         uint32_t width, uint32_t height,
                                         DtPickAt *out)
{
    if (!out) return DT_PICK_AT_NO_SCRATCH;
    memset(out, 0, sizeof *out);

    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) return DT_PICK_AT_NO_SCRATCH;
    out->scratch = scratch;
    out->pick = scratch + DT_PICK_OFFSET;
    out->unit_out = scratch + DT_UNIT_OFFSET;
    out->point = scratch + DT_POINT_OFFSET;
    if (!dt_event_point(c, ev->x, ev->y, width, height, out->point)) {
        dt_scratch_free(scratch);
        memset(out, 0, sizeof *out);
        return DT_PICK_AT_NO_POINT;
    }
    return DT_PICK_AT_OK;
}

static int dt_pick_at_execute(CPU *c, const DtContext *ctx, DtPickAt *at,
                              uint32_t button)
{
    if (!at || !at->scratch) return 0;
    at->result = dt_pick(c, ctx, wc3_rd32g(at->point),
                         wc3_rd32g(at->point + 4u), at->pick, button,
                         &at->object, &at->wx, &at->wy, &at->wz);
    return at->result;
}

static void dt_pick_at_free(DtPickAt *at)
{
    if (!at || !at->scratch) return;
    dt_scratch_free(at->scratch);
    at->scratch = 0;
}

/*
 * Pick a world point for the beacon gesture.  Unlike dt_pick(), this does not
 * bail out when a targeting mode is active: the beacon button is a UI action,
 * and the native pick context still resolves the point under the release.
 * The object result is ignored; only the world coordinates matter.
 */
int dt_pick_world(CPU *c, const DtContext *ctx, uint32_t x_bits,
                  uint32_t y_bits, uint32_t pick, uint32_t *wx_bits,
                  uint32_t *wy_bits, uint32_t *wz_bits)
{
    *wx_bits = 0;
    *wy_bits = 0;
    *wz_bits = 0;
    if (!dt_init_pick(c, ctx, pick, 1u)) return 0;

    const uint32_t args[5] = { x_bits, y_bits, pick, 1u, 1u };
    const int r = (int)dt_call_thiscall(c, ctx->world, DT_FN_PICK, 5, args);
    if (r != 1 && r != 2) return 0;

    *wx_bits = wc3_rd32g(pick + 0x10u);
    *wy_bits = wc3_rd32g(pick + 0x14u);
    *wz_bits = wc3_rd32g(pick + 0x18u);
    return r;
}

/*
 * Place a beacon at a surface-normalised battlefield point.  The native pick
 * converts the release point through the same event-coordinate path a mouse
 * click uses, so the beacon lands on the terrain or unit under the finger.
 */
static int dt_beacon_place_field(CPU *c, const DtContext *ctx, float nx,
                                 float ny, uint32_t width, uint32_t height)
{
    const uint32_t minimap = dt_minimap_object();
    if (!minimap || !ctx || !ctx->ui || !ctx->world) return 0;
    if (dt_paused(c)) {
        dt_trace("beacon-field-paused", 0, 0);
        return 0;
    }

    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) return 0;
    const uint32_t pick = scratch + DT_PICK_OFFSET;
    const uint32_t point = scratch + DT_POINT_OFFSET;
    if (!dt_event_point(c, nx, ny, width, height, point)) {
        dt_scratch_free(scratch);
        return 0;
    }

    uint32_t wx = 0;
    uint32_t wy = 0;
    uint32_t wz = 0;
    const int r = dt_pick_world(c, ctx, wc3_rd32g(point),
                                wc3_rd32g(point + 4u), pick, &wx, &wy, &wz);
    dt_scratch_free(scratch);
    if (!r) {
        dt_trace("beacon-field-pick", 0, 0);
        return 0;
    }

    const float fx = dt_float(wx);
    const float fy = dt_float(wy);
    const float fz = dt_float(wz);
    if (!isfinite(fx) || !isfinite(fy) || !isfinite(fz)) return 0;
    if (!dt_add_beacon(c, minimap, fx, fy, fz)) return 0;
    dt_trace("beacon-field", wx, wy);
    return 1;
}

/*
 * 0x6F1D73B0 is the CUnit validator.  It writes a reference-counted CUnit to
 * the guest dword at ecx; the caller releases it after the action.  A pick
 * made with the left-button context returns a CUnit at pick+0x0C, so the
 * selection path must use this validator instead of the CGhostImage one.
 */
static uint32_t dt_validate_unit(CPU *c, uint32_t object, uint32_t out)
{
    if (!object) return 0;
    wc3_wr32g(out, 0);
    (void)dt_call_thiscall(c, out, DT_FN_VALIDATE_UNIT, 1, &object);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("validate unit object=%08X valid=%08X out=%08X", object,
           wc3_rd32g(out), out);
#endif
    return wc3_rd32g(out);
}

/*
 * 0x6F1F1AE0 is the CItem validator.  It shares the CUnit validator's
 * ref-owned out-slot contract: ecx points to the guest dword that receives
 * the referenced CItem, or zero when the object is not an item.  The caller
 * releases the returned item with dt_release_object().
 */
static uint32_t dt_validate_item(CPU *c, uint32_t object, uint32_t out)
{
    if (!object) return 0;
    wc3_wr32g(out, 0);
    (void)dt_call_thiscall(c, out, DT_FN_VALIDATE_ITEM, 1, &object);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("validate item object=%08X valid=%08X out=%08X", object,
           wc3_rd32g(out), out);
#endif
    return wc3_rd32g(out);
}

void dt_release_object(CPU *c, uint32_t object)
{
    if (!object || !dt_guest_readable(object, 8)) return;

    uint32_t refs = wc3_rd32g(object + 4u);
    if (!refs) return;
    refs--;
    wc3_wr32g(object + 4u, refs);
    if (refs) return;

    const uint32_t vtable = wc3_rd32g(object);
    if (!vtable || !dt_guest_readable(vtable, 4)) return;
    const uint32_t destroy = wc3_rd32g(vtable);
    if (!destroy) return;
    (void)dt_call_thiscall(c, object, destroy, 0, NULL);
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/*
 * Debug-only object probe for the direct-touch pick path.  0x6F21B730
 * rejects an object when its vtable class id is not a CGhostImage
 * (0x2B776768); a CUnit uses 0x2B773375 and is rejected by design.  The
 * trace already prints the raw pointer; this dump adds the class-id call,
 * the class comparison, the handle lookup and the world-object validator so
 * a rejection can be attributed without another build.  out is a
 * caller-owned 4-byte guest slot for 0x6F1F2A60; pass 0 to skip it.
 */
static void dt_probe_object(CPU *c, const char *label, uint32_t object,
                            uint32_t out)
{
    if (!object) {
        dt_log("probe %s object=00000000", label);
        return;
    }
    if (!dt_guest_readable(object, 0x30u)) {
        dt_log("probe %s object=%08X unreadable", label, object);
        return;
    }

    const uint32_t vtable = wc3_rd32g(object);
    const uint32_t refs = wc3_rd32g(object + 4u);
    const uint32_t f08 = wc3_rd32g(object + 8u);
    const uint32_t f0c = wc3_rd32g(object + 0x0Cu);
    const uint32_t f10 = wc3_rd32g(object + 0x10u);
    const uint32_t f20 = wc3_rd32g(object + 0x20u);
    const uint32_t f28 = wc3_rd32g(object + 0x28u);
    const uint32_t f2c = wc3_rd32g(object + 0x2Cu);
    uint32_t class_fn = 0;
    uint32_t expected_class = DT_CLASS_GHOST_ID;
    uint32_t class_id = 0;
    uint32_t class_ok = 0;
    int class_call = 0;
    uint32_t holder_a = 0;
    uint32_t holder_a_class = 0;
    uint32_t holder_a_flags = 0;
    uint32_t holder_b = 0;
    uint32_t holder_b_class = 0;
    uint32_t holder_b_flags = 0;
    uint32_t world_object = 0;
    int vtable_ok = 0;

    if (vtable >= 0x6F000000u && vtable < 0x70000000u &&
        dt_guest_readable(vtable, 0x20u)) {
        vtable_ok = 1;
        class_fn = wc3_rd32g(vtable + 0x1Cu);
    }

    /* Write the raw fields before any virtual call: if a corrupt candidate
     * faults inside the class probe, the line still identifies it. */
    dt_log("probe %s raw object=%08X vt=%08X refs=%u f08=%08X f0C=%08X "
           "f10=%08X f20=%08X f28=%08X f2C=%08X class_fn=%08X vtable_ok=%d",
           label, object, vtable, refs, f08, f0c, f10, f20, f28, f2c,
           class_fn, vtable_ok);

    if (vtable_ok &&
        class_fn >= 0x6F000000u && class_fn < 0x70000000u &&
        dt_guest_readable(class_fn, 1u)) {
        class_call = 1;
        expected_class = wc3_hle_call_guest(c, DT_FN_CLASS_GHOST_ID, 0, NULL);
        class_id = dt_call_thiscall(c, object, class_fn, 0, NULL);
        c->ecx = class_id;
        c->edx = expected_class;
        class_ok = wc3_hle_call_guest(c, DT_FN_CLASS_IS, 0, NULL) != 0;
    }

    /* 0x6F054530(handle, type) is the fastcall resolver used by the native
     * unit paths.  Try the two plausible pairs; a CUnit does not carry a
     * handle at +0xC, so this also shows whether the pick object is a
     * handle-holder instead. */
    if (f0c || f10) {
        c->ecx = f0c;
        c->edx = f10;
        holder_a = wc3_hle_call_guest(c, DT_FN_HANDLE_LOOKUP, 0, NULL);
        if (holder_a && dt_guest_readable(holder_a, 0x24u)) {
            holder_a_class = wc3_rd32g(holder_a + 0x0Cu);
            holder_a_flags = wc3_rd32g(holder_a + 0x20u);
        }
    }
    if (f28 || f2c) {
        c->ecx = f28;
        c->edx = f2c;
        holder_b = wc3_hle_call_guest(c, DT_FN_HANDLE_LOOKUP, 0, NULL);
        if (holder_b && dt_guest_readable(holder_b, 0x24u)) {
            holder_b_class = wc3_rd32g(holder_b + 0x0Cu);
            holder_b_flags = wc3_rd32g(holder_b + 0x20u);
        }
    }

    if (out && class_call) {
        wc3_wr32g(out, 0);
        const uint32_t world_arg = object;
        (void)dt_call_thiscall(c, out, DT_FN_VALIDATE_WORLD_OBJECT, 1,
                               &world_arg);
        world_object = wc3_rd32g(out);
        /* The validator took its own reference; the probe is not an action,
         * so balance it instead of leaking the object. */
        if (world_object) dt_release_object(c, world_object);
    }

    dt_log("probe %s object=%08X class_call=%d expect=%08X class=%08X "
           "class_ok=%d holderA=%08X hAclass=%08X hAflags=%08X "
           "holderB=%08X hBclass=%08X hBflags=%08X world=%08X",
           label, object, class_call, expected_class, class_id, class_ok,
           holder_a, holder_a_class, holder_a_flags, holder_b,
           holder_b_class, holder_b_flags, world_object);
}
#endif

uint32_t dt_selection(CPU *c, const DtContext *ctx)
{
    const uint32_t local_id = wc3_rd16g(ctx->manager + 0x28u);
    const uint32_t player = dt_call_thiscall(c, ctx->manager, DT_FN_PLAYER, 1,
                                             &local_id);
    if (!player || !dt_guest_readable(player + 0x34u, 4)) return 0;

    const uint32_t selection = wc3_rd32g(player + 0x34u);
    /* The live selection exposes its count at +0x1F8 through
     * 0x6F290270; 0x6F291240 clears through +0x1AC.  A shorter readable
     * window would let a corrupt pointer pass the guard and fault inside a
     * guest call. */
    if (!selection || !dt_guest_readable(selection, 0x210u)) return 0;
    return selection;
}

/*
 * A grid button and the portrait store a holder, not a CUnit*:
 * [holder+0xC] is the object handle and [holder+0x10] its generation serial.
 * 0x6F054530(handle, serial) is the resolver inside the native 0x6F0549F0
 * holder validation and returns the CUnit.  dt_unit_holder() is the inverse
 * for the camera-follow path; the grid uses the button's holder directly.
 */
uint32_t dt_handle_unit(CPU *c, uint32_t holder)
{
    if (!holder || !dt_guest_readable(holder, 0x14u)) return 0;

    const uint32_t handle = wc3_rd32g(holder + 0x0Cu);
    const uint32_t serial = wc3_rd32g(holder + 0x10u);
    if (!handle) return 0;

    c->ecx = handle;
    c->edx = serial;
    const uint32_t unit = wc3_hle_call_guest(c, DT_FN_HANDLE_LOOKUP, 0, NULL);
    if (!unit || !dt_guest_readable(unit, 0x24u)) return 0;
    if (wc3_rd32g(unit + 0x0Cu) != DT_CLASS_UNIT) return 0;
    if (wc3_rd32g(unit + 0x20u) != 0) return 0;
    return unit;
}

/* The native 0x50065 handler derives the selection holder from a CUnit as
 * [[unit+0x6C]+0x124] and validates it with 0x6F0549F0.  That is the path for
 * the units the grid event carries, not a general CUnit-to-holder inverse:
 * the portrait and the grid button already store the exact holder.  Keep this
 * only for the selection fallback when the portrait has no holder. */
uint32_t dt_unit_holder(CPU *c, uint32_t unit)
{
    if (!c || !unit ||
        !dt_guest_readable(unit + DT_UNIT_HOLDER_SUB + 4u, 4u)) {
        return 0;
    }
    const uint32_t sub = wc3_rd32g(unit + DT_UNIT_HOLDER_SUB);
    if (!sub ||
        !dt_guest_readable(sub + DT_UNIT_HOLDER_REF + 4u, 4u)) {
        return 0;
    }
    const uint32_t holder = wc3_rd32g(sub + DT_UNIT_HOLDER_REF);
    if (!holder || !dt_guest_readable(holder, 0x14u)) return 0;
    if (!dt_call_thiscall(c, holder, DT_FN_HOLDER_ALIVE, 0, NULL)) return 0;
    return holder;
}

/*
 * The portrait stores the holder that camera follow takes.  The native
 * portrait handlers (0x6F3BDB33 / 0x6F3D3570) validate [portrait+0x238] with
 * 0x6F0549F0 and pass that holder on directly; they never rebuild a holder
 * from the CUnit.  Resolve it once so follow keeps the exact portrait holder
 * while position and target mode still get the CUnit.
 */
int dt_portrait_lookup(CPU *c, const DtContext *ctx,
                       uint32_t *holder_out, uint32_t *unit_out)
{
    if (holder_out) *holder_out = 0;
    if (unit_out) *unit_out = 0;
    if (!c || !ctx || !ctx->ui) return DT_PORTRAIT_NONE;
    if (!dt_guest_readable(ctx->ui + DT_UI_PORTRAIT, 4u)) {
        return DT_PORTRAIT_NONE;
    }

    const uint32_t portrait = wc3_rd32g(ctx->ui + DT_UI_PORTRAIT);
    if (!portrait) return DT_PORTRAIT_NONE;
    if (!dt_guest_readable(portrait, DT_PORTRAIT_OFF + 4u) ||
        wc3_rd32g(portrait + DT_PORTRAIT_OFF) != 0) {
        /* The native handler ignores the frame while this flag is set; do
         * not fall back to the selection and pan anyway. */
        return DT_PORTRAIT_BLOCKED;
    }
    if (!dt_guest_readable(portrait, DT_PORTRAIT_UNIT + 4u)) {
        return DT_PORTRAIT_NONE;
    }
    const uint32_t holder = wc3_rd32g(portrait + DT_PORTRAIT_UNIT);
    if (!holder) return DT_PORTRAIT_NONE;

    const uint32_t unit = dt_handle_unit(c, holder);
    if (!unit) return DT_PORTRAIT_BLOCKED;
    if (holder_out) *holder_out = holder;
    if (unit_out) *unit_out = unit;
    return DT_PORTRAIT_READY;
}

/*
 * The CUnit shown by the portrait, or the primary selection when the portrait
 * has no unit.  Unit position and target mode take this CUnit.  A displayed
 * unit that no longer validates is not silently replaced by a different
 * selection: the portrait is the user's target.
 */
uint32_t dt_portrait_unit(CPU *c, const DtContext *ctx)
{
    uint32_t unit = 0;
    const int portrait_state = dt_portrait_lookup(c, ctx, NULL, &unit);
    if (portrait_state == DT_PORTRAIT_READY) return unit;
    if (portrait_state == DT_PORTRAIT_BLOCKED) return 0;

    const uint32_t selection = dt_selection(c, ctx);
    if (!selection) return 0;
    /* 0x6F290240 returns the active subgroup's first CUnit, the same unit the
     * native order paths resolve.  The raw +0x1E4 slot is not the primary. */
    unit = dt_call_thiscall(c, selection, DT_FN_SELECTION_PRIMARY_UNIT, 0,
                            NULL);
    if (!unit || !dt_guest_readable(unit, 0x24u)) return 0;
    if (wc3_rd32g(unit + 0x0Cu) != DT_CLASS_UNIT) return 0;
    if (wc3_rd32g(unit + 0x20u) != 0) return 0;
    return unit;
}

uint32_t dt_camera(uint32_t ui)
{
    if (!ui || !dt_guest_readable(ui + DT_UI_CAMERA, 4u)) return 0;
    const uint32_t camera = wc3_rd32g(ui + DT_UI_CAMERA);
    if (!camera || !dt_guest_readable(camera, DT_CAMERA_READ_SIZE)) return 0;
    return camera;
}

/*
 * CUnit vtable +0xB8 returns the unit's handle-holder subobject (its own
 * vtable is 0x6FAC2F10; handle at +8, type at +0xC).  The native GetUnitX/Y
 * path then calls 0x6F058900(holder, &vec), which resolves the holder and
 * writes the world position as three floats.  Call the virtual instead of
 * reading a fixed offset so a derived unit class keeps its own subobject.
 */
int dt_unit_position(CPU *c, uint32_t unit, float *x, float *y)
{
    if (!unit || !dt_guest_readable(unit, 0x10u)) return 0;
    const uint32_t vtable = wc3_rd32g(unit);
    if (!vtable ||
        !dt_guest_readable(vtable + DT_UNIT_POSITION_SLOT + 4u, 4u)) {
        return 0;
    }
    const uint32_t fn = wc3_rd32g(vtable + DT_UNIT_POSITION_SLOT);
    if (!fn) return 0;
    const uint32_t holder = dt_call_thiscall(c, unit, fn, 0, NULL);
    if (!holder || !dt_guest_readable(holder, 0x14u)) return 0;

    const uint32_t out = dt_scratch_alloc();
    if (!out) return 0;
    const uint32_t args[1] = { out };
    (void)dt_call_thiscall(c, holder, DT_FN_UNIT_POSITION, 1, args);

    const float px = dt_float(wc3_rd32g(out + 0u));
    const float py = dt_float(wc3_rd32g(out + 4u));
    dt_scratch_free(out);
    if (!isfinite(px) || !isfinite(py)) return 0;
    *x = px;
    *y = py;
    return 1;
}

/*
 * Place a beacon on the unit shown by the portrait.  A button-origin drag
 * that ends over the portrait targets the displayed/primary-selected unit,
 * not the terrain under the portrait frame.  The unit position and AddSignal
 * are the same native paths the portrait pan and minimap beacon use.
 */
static int dt_beacon_place_portrait(CPU *c, const DtContext *ctx)
{
    const uint32_t minimap = dt_minimap_object();
    if (!minimap || !ctx || !ctx->ui) return 0;
    if (dt_paused(c)) {
        dt_trace("beacon-portrait-paused", 0, 0);
        return 0;
    }
    const uint32_t unit = dt_portrait_unit(c, ctx);
    if (!unit) {
        dt_trace("beacon-portrait-no-unit", 0, 0);
        return 0;
    }
    float x = 0.0f;
    float y = 0.0f;
    if (!dt_unit_position(c, unit, &x, &y)) {
        dt_trace("beacon-portrait-no-position", unit, 0);
        return 0;
    }
    if (!dt_add_beacon(c, minimap, x, y, 0.0f)) return 0;
    dt_trace("beacon-portrait", unit, 0);
    return 1;
}

static int dt_selection_nonempty(CPU *c, uint32_t selection)
{
    if (!selection) return 0;
    const int count = (int)dt_call_thiscall(c, selection,
                                             DT_FN_SELECTION_COUNT, 0, NULL);
    return count > 0 && count <= 40;
}

#define DT_SELECTION_HEAD       0x000001F4u
#define DT_SELECTION_TOTAL      0x000001F8u
#define DT_SELECTION_LAST_GROUP 0x00000204u
/* CSelectionWar3 leaves +0x1F4 and +0x204 undefined while the selection is
 * empty.  0x6F2928C0, the native path that consumes the selected-unit list,
 * tests +0x1F8 before it reads +0x1F4.  That count is the actual contract;
 * an empty selection has no live head to validate.  Do not turn this into a
 * pointer-range filter: require the native count, then walk the list only
 * when the selection is non-empty. */
static int dt_selection_contains_unit(CPU *c, uint32_t selection,
                                      uint32_t unit)
{
    if (!c || !selection || !unit ||
        !dt_selection_nonempty(c, selection)) {
        return 0;
    }
    uint32_t node = wc3_rd32g(selection + DT_SELECTION_HEAD);
    for (uint32_t i = 0; i < 40u && node; i++) {
        if (!dt_guest_readable(node, 0x0Cu)) return 0;
        if (wc3_rd32g(node + 0x08u) == unit) return 1;
        node = wc3_rd32g(node + 0x04u);
    }
    return 0;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/*
 * Post-tap audit.  A field tap posts a native left click; the guest applies
 * the selection later, on its own input pump.  Sampling the live selection at
 * bounded pump boundaries shows whether the first click was consumed and how
 * long its selection took, without adding a timing threshold to the gesture
 * path.  Only the first few map contacts are audited.
 */
static void dt_map_audit_arm(uint32_t unit)
{
    if (g_map_contacts == 0 || g_map_contacts > DT_MAP_AUDIT_CONTACTS)
        return;
    const uint64_t now = dt_now_ms();
    g_map_audit_remaining = DT_MAP_AUDIT_SAMPLES;
    g_map_audit_samples = 0;
    g_map_audit_seen = 0;
    g_map_audit_contact = g_map_contacts;
    g_map_audit_unit = unit;
    g_map_audit_until = now ? now + DT_MAP_AUDIT_MS : 0;
    g_map_audit_last_ms = 0;
    dt_log("map-audit arm contact=%u unit=%08X until=%llu",
           g_map_audit_contact, g_map_audit_unit,
           (unsigned long long)g_map_audit_until);
}

/* sample=0 is the idle path: it only expires an audit whose deadline passed.
 * The sampling below calls guest code, so it runs only from an active pump
 * that already dispatches guest messages. */
static void dt_map_audit_tick(CPU *c, int sample)
{
    if (!g_map_audit_remaining) return;

    const uint64_t now = dt_now_ms();
    if (g_map_audit_until && now && now >= g_map_audit_until) {
        dt_log("map-audit end contact=%u sample=%d reason=timeout",
               g_map_audit_contact, g_map_audit_samples);
        g_map_audit_remaining = 0;
        return;
    }
    if (!sample) return;
    if (now && g_map_audit_last_ms &&
        now - g_map_audit_last_ms < DT_MAP_AUDIT_EVERY_MS) {
        return;
    }
    g_map_audit_last_ms = now;
    g_map_audit_samples++;
    g_map_audit_remaining--;

    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    const int ctx_ok = dt_context(&ctx);
    uint32_t selection = 0;
    uint32_t primary = 0;
    int has = 0;
    if (ctx_ok) {
        selection = dt_selection(c, &ctx);
        if (selection) {
            primary = dt_call_thiscall(c, selection,
                                       DT_FN_SELECTION_PRIMARY_UNIT, 0,
                                       NULL);
            has = dt_selection_contains_unit(c, selection,
                                             g_map_audit_unit);
        }
    }

    uint32_t qhead = 0;
    uint32_t qtail = 0;
    const int qok = dt_guest_readable(DT_GAME_QUEUE_BASE, 0x148u);
    if (qok) {
        qhead = wc3_rd32g(DT_GAME_QUEUE_HEAD);
        qtail = wc3_rd32g(DT_GAME_QUEUE_TAIL);
    }

    dt_log("map-audit#%u sample=%d left=%d ctx=%d sel=%08X primary=%08X "
           "expected=%08X has=%d q=%u/%u qok=%d native=%d app_active=%u",
           g_map_audit_contact, g_map_audit_samples, g_map_audit_remaining,
           ctx_ok, selection, primary, g_map_audit_unit, has,
           qhead, qtail, qok, hle_android_native_button_pending(),
           dt_app_active_flag());

    if (has) {
        if (++g_map_audit_seen >= DT_MAP_AUDIT_HOLD) {
            dt_log("map-audit end contact=%u sample=%d reason=selected",
                   g_map_audit_contact, g_map_audit_samples);
            g_map_audit_remaining = 0;
        }
    } else {
        g_map_audit_seen = 0;
    }
}
#endif

/* 0x6F293550 sets CSelectionWar3+0x20C from the last subgroup-list node
 * ([+0x204]+8).  A group selection can leave +0x20C zero, empty, or pointing
 * at a subgroup that is no longer part of the selection; the native order
 * paths (0x6F290240) then resolve a wrong or missing primary and silently
 * issue nothing.  Replicate the native write in those cases.  A populated
 * active subgroup whose first unit is still selected is kept: +0x20C is also
 * the user's active grid subgroup, not just the last one. */
static void dt_selection_ensure_active_group(CPU *c, uint32_t selection)
{
    if (!selection ||
        !dt_guest_readable(selection + DT_SELECTION_ACTIVE_GROUP, 4u))
        return;
    const uint32_t active =
        wc3_rd32g(selection + DT_SELECTION_ACTIVE_GROUP);
    if (active && dt_guest_readable(active, 0x14u)) {
        const uint32_t count = wc3_rd32g(active + 0x10u);
        if (count > 0) {
            const uint32_t index = 0;
            const uint32_t first = dt_call_thiscall(c, active, DT_FN_GROUP_AT,
                                                    1, &index);
            if (first &&
                dt_selection_contains_unit(c, selection, first)) {
                return;
            }
            dt_log("selection active-group stale selection=%08X active=%08X "
                   "first=%08X", selection, active, first);
        } else {
            dt_log("selection active-group empty selection=%08X active=%08X",
                   selection, active);
        }
    }
    if (!dt_guest_readable(selection + DT_SELECTION_LAST_GROUP, 4u)) {
        dt_log("selection active-group no-list selection=%08X active=%08X",
               selection, active);
        return;
    }
    const uint32_t last = wc3_rd32g(selection + DT_SELECTION_LAST_GROUP);
    if ((int32_t)last <= 0 || !dt_guest_readable(last, 0x14u)) {
        dt_log("selection active-group bad-tail selection=%08X active=%08X "
               "last=%08X", selection, active, last);
        return;
    }
    const uint32_t group = last + 8u;
    if (!dt_guest_readable(group, 0x14u)) {
        dt_log("selection active-group bad-group selection=%08X active=%08X "
               "last=%08X group=%08X", selection, active, last, group);
        return;
    }
    wc3_wr32g(selection + DT_SELECTION_ACTIVE_GROUP, group);
    dt_log("selection active-group repaired selection=%08X old=%08X "
           "group=%08X count=%u", selection, active, group,
           wc3_rd32g(group + 0x10u));
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
static uint32_t dt_trace_word(uint32_t va, uint32_t off)
{
    if (!dt_guest_readable(va + off, 4u)) return 0xFFFFFFFFu;
    return wc3_rd32g(va + off);
}

/* Dump the live selection before and after the gate.  The fields are the
 * ones the native order paths use: +0x1F8 is the selected-unit count,
 * +0x1F4 is the selected-unit list head, +0x204 is the last subgroup-list
 * node, and +0x20C is the active subgroup.  +0x1F4 is only defined after
 * the count becomes non-zero; 0x6F2928C0 reads it under that condition.
 * The walk uses the same list shape as 0x6F293FB0/0x6F293D30: node+8 is
 * the CUnit, node+4 is next. */
static void dt_trace_selection_impl(CPU *c, const DtContext *ctx,
                                    const char *where)
{
    const uint32_t selection = dt_selection(c, ctx);
    if (!selection) {
        dt_log("sel[%s] none", where);
        return;
    }
    dt_log("sel[%s] obj=%08X +1E0=%08X +1E4=%08X +1F0=%08X +1F4=%08X "
           "+1F8=%08X +200=%08X +204=%08X +208=%08X +20C=%08X",
           where, selection,
           dt_trace_word(selection, 0x1E0u),
           dt_trace_word(selection, 0x1E4u),
           dt_trace_word(selection, 0x1F0u),
           dt_trace_word(selection, 0x1F4u),
           dt_trace_word(selection, 0x1F8u),
           dt_trace_word(selection, 0x200u),
           dt_trace_word(selection, 0x204u),
           dt_trace_word(selection, 0x208u),
           dt_trace_word(selection, 0x20Cu));

    const uint32_t total = dt_trace_word(selection, DT_SELECTION_TOTAL);
    if (!total) {
        /* +0x20C, +0x1F4 and +0x204 are not list state yet.  Reading them
         * here was the first-tap fault: +0x1F4 held reused float bytes while
         * the native count was zero. */
        dt_log("sel[%s] empty count=0", where);
        return;
    }

    const uint32_t active = dt_trace_word(selection, DT_SELECTION_ACTIVE_GROUP);
    const uint32_t primary = dt_call_thiscall(c, selection,
                                              DT_FN_SELECTION_PRIMARY_UNIT, 0,
                                              NULL);
    const uint32_t selected = dt_call_thiscall(c, selection,
                                               DT_FN_SELECTION_PRIMARY_SELECTED,
                                               0, NULL);
    dt_log("sel[%s] primary_unit=%08X primary_selected=%08X active=%08X",
           where, primary, selected, active);

    if (active && dt_guest_readable(active, 0x14u)) {
        const uint32_t index = 0;
        const uint32_t first = dt_call_thiscall(c, active, DT_FN_GROUP_AT, 1,
                                                &index);
        dt_log("sel[%s] active=%08X count=%u first=%08X", where, active,
               wc3_rd32g(active + 0x10u), first);
    }

    uint32_t node = dt_trace_word(selection, DT_SELECTION_HEAD);
    for (uint32_t i = 0; i < 40u && node; i++) {
        if (!dt_guest_readable(node, 0x0Cu)) {
            dt_log("sel[%s] node[%u]=%08X invalid", where, i, node);
            break;
        }
        const uint32_t unit = wc3_rd32g(node + 0x08u);
        if (!unit || !dt_guest_readable(unit, 0x60u)) {
            dt_log("sel[%s] node[%u]=%08X unit=%08X unreadable", where, i,
                   node, unit);
        } else {
            const uint32_t cls = wc3_rd32g(unit + 0x0Cu);
            const uint32_t owner = wc3_rd16g(unit + 0x58u);
            const uint32_t flags = wc3_rd32g(unit + 0x5Cu);
            const int can = dt_call_thiscall(c, unit, DT_FN_UNIT_CONTROLLABLE,
                                             0, NULL) != 0;
            dt_log("sel[%s] unit[%u]=%08X node=%08X cls=%08X owner=%u "
                   "flags=%08X can=%d", where, i, unit, node, cls, owner,
                   flags, can);
        }
        node = wc3_rd32g(node + 0x04u);
    }
}
#define dt_trace_selection(c, ctx, where) \
    dt_trace_selection_impl((c), (ctx), (where))
#else
#define dt_trace_selection(c, ctx, where) ((void)0)
#endif

/*
 * Authority of one CUnit.  The native 0x6F66EC60 predicate is necessary but
 * not sufficient for an order source: on 2026-11-27 a neutral Goblin Ammo
 * Dump (ngad, owner 15) returned native_controllable=1.  Only playable
 * slots 0..11 can issue an order, so the selection gate uses can_order.
 *
 * The target path must not use the owner rule.  A neutral gold mine is a
 * valid order recipient (tap orders, long tap selects), so
 * dt_unit_controlled() returns the native predicate only.  Target ownership
 * is never an input to the two-axis decision.
 */
typedef struct {
    uint32_t owner;
    int native_controllable;
    int can_order;
} DtUnitAuthority;

/* Native 0x6F66EC60 only.  The target path uses this helper: it must not
 * read CUnit+0x58 or apply the playable-slot rule.  The selection gate
 * still uses dt_unit_authority() below. */
static int dt_unit_native_controllable(CPU *c, uint32_t unit)
{
    if (!c || !unit) return 0;
    return dt_call_thiscall(c, unit, DT_FN_UNIT_CONTROLLABLE, 0, NULL) != 0;
}

static int dt_unit_authority(CPU *c, uint32_t unit, DtUnitAuthority *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!c || !unit || !dt_guest_readable(unit, 0x60u)) return 0;

    const uint32_t owner = wc3_rd16g(unit + 0x58u);
    const int native_controllable = dt_unit_native_controllable(c, unit);
    if (out) {
        out->owner = owner;
        out->native_controllable = native_controllable;
        out->can_order =
            wc3_dt_selection_can_order(owner, native_controllable);
    }
    return 1;
}

/* Both native order paths resolve the primary through 0x6F290240 (the
 * active subgroup's first unit), so the selection gate evaluates that same
 * unit.  +0x1E0 is the refcounted primary but neither order path reads it.
 *
 * One snapshot per gesture: the selection, its primary and the authority
 * answer are read once and passed to the target resolver, the smart query
 * and the target probe.  Re-reading the live selection between those steps
 * can mix a primary from one subgroup with an order from another. */
static uint32_t dt_selection_hash_mix(uint32_t hash, uint32_t value)
{
    hash ^= value;
    hash *= 16777619u;
    return hash;
}

/* The equality proof is pointer + primary + controlled + count + hash.
 * There is no native selection-generation call in the already-lifted set, so
 * the generation field stays 0 and count/hash is the discriminator. */
static uint32_t dt_selection_hash(CPU *c, uint32_t selection, uint32_t count)
{
    uint32_t hash = 2166136261u;
    hash = dt_selection_hash_mix(hash, selection);
    hash = dt_selection_hash_mix(hash, count);
    uint32_t node = wc3_rd32g(selection + DT_SELECTION_HEAD);
    for (uint32_t i = 0; i < count && i < 40u; i++) {
        if (!node || !dt_guest_readable(node, 0x0Cu)) {
            hash = dt_selection_hash_mix(hash, 0xFFFFFFFFu);
            break;
        }
        hash = dt_selection_hash_mix(hash, node);
        hash = dt_selection_hash_mix(hash, wc3_rd32g(node + 0x08u));
        node = wc3_rd32g(node + 0x04u);
    }
    return hash ? hash : 1u;
}

int dt_selection_snapshot(CPU *c, const DtContext *ctx,
                                 DtSelectionSnapshot *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!c || !ctx || !out) return 0;

    const uint32_t selection = dt_selection(c, ctx);
    out->selection = selection;
    if (!selection || !dt_selection_nonempty(c, selection)) {
        dt_log("controlled selection=%08X nonempty=0", selection);
        return 0;
    }
    out->nonempty = 1;
    dt_selection_ensure_active_group(c, selection);

    const uint32_t count = dt_call_thiscall(c, selection,
                                            DT_FN_SELECTION_COUNT, 0, NULL);
    out->count = count <= 40u ? count : 0u;
    const uint32_t primary = dt_call_thiscall(c, selection,
                                              DT_FN_SELECTION_PRIMARY_UNIT, 0,
                                              NULL);
    out->primary = primary;
    out->generation = 0u;
    out->hash = dt_selection_hash(c, selection, out->count);
    DtUnitAuthority authority;
    if (!dt_unit_authority(c, primary, &authority)) {
        dt_log("controlled selection=%08X primary=%08X readable=0",
               selection, primary);
        return 0;
    }
    out->controlled = authority.can_order;
    dt_log("controlled selection=%08X primary=%08X owner=%u "
           "native_controllable=%d can_order=%d count=%u hash=%08X",
           selection, primary, authority.owner, authority.native_controllable,
           authority.can_order, out->count, out->hash);
    return 1;
}

/* A left pick is the only pick context that returns a CUnit, so the target
 * gate is possible only after a left pick.  Target ownership is not a
 * decision input: neutral mines, enemy units and allied units are all valid
 * order recipients.  This helper never reads CUnit+0x58 and never applies
 * the playable-slot rule; only the native predicate is kept for the
 * failed-query fallback, while Axis B runs for every validated target. */
static int dt_unit_controlled(CPU *c, uint32_t unit)
{
    if (!c || !unit || !dt_guest_readable(unit, 0x60u)) return 0;
    return dt_unit_native_controllable(c, unit);
}

/*
 * Native GetUnitTypeId 0x6F2040C0 resolves the JASS handle through
 * 0x6F1EEF90 and returns dword [CUnit+0x30].  dt_validate_unit already
 * produced the validated CUnit, so this reads the same rawcode directly.
 * The value is a unit-type rawcode (for example 'ugol'), not a pointer.
 */
static uint32_t dt_unit_type_id(uint32_t unit)
{
    if (!unit || !dt_guest_readable(unit, 0x34u)) return 0;
    return wc3_rd32g(unit + 0x30u);
}

/* Native TOWNHALL classification.  The JASS native resolves the unit's
 * handle through a table and tests [CUnit+0x248] & 0x40.  The validated
 * CUnit is already in hand, so read that same field directly; resolving the
 * handle again is both unnecessary and unreliable for buildings.  This is a
 * native classification bit, not a rawcode list.  It runs only after the
 * native source gate, so the general path pays nothing. */
static int dt_unit_is_townhall(uint32_t unit)
{
    if (!unit || !dt_guest_readable(unit + 0x248u, 4u)) return 0;
    return (wc3_rd32g(unit + 0x248u) & DT_UNIT_FLAG_TOWNHALL) != 0u;
}

/*
 * Ask the game's own ability classifier for the CAbilityGoldMineBase family.
 * The five native gold-mine abilities are subclasses of that base, so this
 * single query replaces the old per-vtable allowlist.  Arguments mirror the
 * game's call at 0x6F3FC7D6: class id, subclass matching on, compare the
 * vtable's class id, include both ability-flag states.  The function returns
 * a borrowed ability pointer and only its presence matters here.  It runs
 * only on the narrow rally gate, so ordinary targets never pay this walk.
 */
static int dt_unit_has_gold_mine(CPU *c, uint32_t unit)
{
    if (!c || !unit) return 0;
    if (!dt_guest_readable(unit + 0x1DCu, 8u)) return 0;
    const uint32_t args[5] = {
        DT_CLASS_ABILITY_GOLD_MINE_BASE,
        1u, /* walk the class registry for subclasses */
        0u, /* compare the vtable +0x1C class id */
        1u, /* include abilities without flag 0x20 */
        1u  /* include abilities with flag 0x20 */
    };
    return dt_call_thiscall(c, unit, DT_FN_UNIT_GET_ABILITY, 5, args) != 0;
}

/*
 * Read [CUnit+0x58] (the native player slot) with an explicit known/unknown
 * result.  The neutral-owner check is only a slot range 12..15; it is not a
 * rawcode or class classification.
 */
static int dt_unit_owner_slot(uint32_t unit, uint32_t *owner)
{
    if (!owner) return 0;
    *owner = 0u;
    if (!unit || !dt_guest_readable(unit + 0x58u, 2u)) return 0;
    *owner = wc3_rd16g(unit + 0x58u);
    return 1;
}

/*
 * Ask CUnit::GetAbilityByClass 0x6F48CB80 for one native ability class.  The
 * query is read-only: it walks the ability list at [CUnit+0x1DC] through the
 * pure iterator 0x6F061320 and class matcher 0x6F04CDD0, or reads the direct
 * slot for a few special classes, and returns a borrowed pointer.  The 0x14
 * readable window covers the list links and the direct Amov slot at +0x1EC.
 * Returns 0 when the answer is unknown (unreadable window); callers must not
 * treat a failed query as "ability absent".
 */
static int dt_unit_ability_class_query(CPU *c, uint32_t unit,
                                       uint32_t class_id, uint32_t subclass,
                                       int *present)
{
    if (present) *present = 0;
    if (!c || !unit || !class_id || !present) return 0;
    if (!dt_guest_readable(unit + 0x1DCu, 0x14u)) return 0;
    const uint32_t args[5] = {
        class_id,
        subclass ? 1u : 0u,
        0u, /* compare the vtable +0x1C class id */
        1u, /* include abilities without flag 0x20 */
        1u  /* include abilities with flag 0x20 */
    };
    *present =
        dt_call_thiscall(c, unit, DT_FN_UNIT_GET_ABILITY, 5, args) != 0;
    return 1;
}

/* Smart-order probe context.  The target descriptor and the two globals are
 * read once per gesture and shared by the native branch query and the
 * ability walk.  The descriptor is guest memory owned by the scratch arena;
 * the caller must pair begin with end. */

#endif /* WC3_HLE_ANDROID_DIRECT_TOUCH_CONTEXT_H */

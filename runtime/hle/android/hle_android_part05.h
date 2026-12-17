static void u_translate_message(CPU *c) { (void)c; c->eax = 0; }
static void u_def_window_proc(CPU *c) { (void)c; c->eax = 0; }
static void u_post_message(CPU *c)
{
    /* The movie event handler posts WM_LBUTTONUP (0x202) to the movie window
     * when DirectShow reports EC_COMPLETE/EC_USERABORT.  This used to return
     * success without enqueueing anything, so the synthetic click that leaves
     * the movie was lost.  Queue only that click: the engine posts other
     * internal messages as well, and returning them through the HLE queue
     * changed message-pump behaviour before the movie path existed. */
    uint32_t msg = arg32(c, 1);
    if (msg == WM_LBUTTONUP)
        u_msg_post(arg32(c, 0), msg, arg32(c, 2), arg32(c, 3));
    c->eax = 1;
}
static void u_send_message(CPU *c) { (void)c; c->eax = 0; }
static void u_get_dc(CPU *c) { c->eax = 0x00030000u + (g_fake_next += 4); }
static void u_release_dc(CPU *c) { (void)c; c->eax = 1; }
/* ---- virtual mouse -------------------------------------------------------
 * The game imports no DirectInput and does not get a real Windows cursor on
 * Android, so touch has to become the polled Win32 state the engine reads:
 * GetCursorPos() for the position and GetKeyState(VK_LBUTTON) for the button.
 * The activity's input thread writes these from AInputQueue.  Coordinates are
 * normalised to the client area, which keeps them independent of the surface
 * size and of letterboxing by the compositor.
 *
 * A tap is usually shorter than one game tick.  The message queue carries
 * the click even if no poll happens in between, so the logical button state
 * follows the finger exactly: it is down while WM_LBUTTONDOWN is dispatched
 * and up when WM_LBUTTONUP is.  A deferred release would make the window
 * procedure see the button still held while handling the release. */
#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_MBUTTON 0x04

/* bit 0=left, bit 1=middle, bit 2=right */
static int mouse_button_bit(int button)
{
    return button == 0 ? 0x1 : button == 1 ? 0x2 : button == 2 ? 0x4 : 0;
}

int hle_android_mouse_is_down(int button)
{
    const int bit = mouse_button_bit(button);
    return bit && (g_mouse_buttons & bit) != 0;
}

int hle_android_native_button_pending(void)
{
    /* A press that must wait for the idle hover pass is not in the queue
     * yet.  It does not close the applied-input barrier: in a modal loop
     * without GetCursorPos the service has to reach the pointer release,
     * which publishes the armed sequence itself.  Once ready, the press is
     * owned by the queue and the barrier applies as before.  Both halves
     * are lock-free snapshots published under their respective mutexes; the
     * barrier runs at every event boundary, where taking g_pending_lock to
     * ask this read-only question was pure guest-thread latency. */
    if (pending_ready()) return 1;
    /* Exact lock-free count maintained by the message queue under g_uq_lock.
     * Scanning the up-to-64-entry ring under that lock was the other half of
     * the same event-boundary cost. */
    return __atomic_load_n(&g_uq_button_count, __ATOMIC_ACQUIRE) != 0u;
}

static uint32_t mouse_button_mk(int button)
{
    return button == 0 ? 0x0001u : button == 1 ? 0x0010u : button == 2 ? 0x0002u : 0u;
}

static uint32_t mouse_mk(void)
{
    uint32_t mk = 0;
    if (g_mouse_buttons & 0x1) mk |= 0x0001u;  /* MK_LBUTTON */
    if (g_mouse_buttons & 0x2) mk |= 0x0010u;  /* MK_MBUTTON */
    if (g_mouse_buttons & 0x4) mk |= 0x0002u;  /* MK_RBUTTON */
    return mk;
}

/* Host input follows the foreground window.  Before the movie path existed
 * every event targeted g_main_hwnd; the campaign cinematic is a separate
 * top-level "BlizPlay" window, and clicks/keys must reach it or the movie
 * cannot be skipped.  A handle only becomes a target once ShowWindow or the
 * guest activated it, and only while its class procedure is known. */
static uint32_t input_target(void)
{
    uint32_t active = g_active_hwnd;
    if (active &&
        (active == g_main_hwnd || hle_window_proc(active)))
        return active;
    return g_main_hwnd;
}

/* A real click on an inactive window activates and focuses it before the
 * button message arrives.  The guest gates some of its input on that state;
 * without it it consumes the first synthetic click after the map window is
 * shown.  Post the activation once per main-window handle, ahead of the first
 * mouse message.  The queue preserves order, so the guest pump dispatches
 * activation before the click without calling guest code from the input
 * thread.  The movie window is not activated here: its own DirectShow path
 * owns the focus. */
static void input_activate_main(void)
{
    uint32_t hwnd = g_main_hwnd;
    if (!hwnd || hwnd != input_target()) return;
    if (g_input_activated_hwnd == hwnd) return;
    g_input_activated_hwnd = hwnd;
    u_msg_post(hwnd, WM_ACTIVATEAPP, 1u, 0u);
    u_msg_post(hwnd, WM_ACTIVATE, 1u, 0u);
    u_msg_post(hwnd, WM_SETFOCUS, 0u, 0u);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr, "[input] activate main hwnd=%08X\n", hwnd);
#endif
}

static void mouse_poll(void)
{
    /* The message queue is authoritative; nothing to expire here.  Kept as a
     * single place for GetCursorPos/GetKeyState to observe the state. */
}

/* nx,ny are surface-normalised touch coordinates.  The game image fills the
 * physical surface (DXVK scales the selected back-buffer mode up to it), so
 * the same fraction maps directly onto the guest client rectangle. */
static void mouse_client_point(float nx, float ny, int32_t *x, int32_t *y,
                               uint32_t *w, uint32_t *h)
{
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    *w = g_win_w > 1 ? g_win_w : 800;
    *h = g_win_h > 1 ? g_win_h : 600;
    *x = (int32_t)(nx * (float)(*w - 1) + 0.5f);
    *y = (int32_t)(ny * (float)(*h - 1) + 0.5f);
}

void hle_android_mouse_position(int *x, int *y, int *w, int *h)
{
    if (x) *x = g_mouse_x;
    if (y) *y = g_mouse_y;
    if (w) *w = (int)g_win_w;
    if (h) *h = (int)g_win_h;
}

void hle_android_mouse_move(float nx, float ny)
{
    input_activate_main();
    int32_t x = 400, y = 300;
    uint32_t w = 800, h = 600;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    g_mouse_x = x;
    g_mouse_y = y;
    uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;
    pending_note_move_post(lp);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe mouse-move %d,%d win=%ux%u mk=%08X buttons=%08X",
            g_mouse_x, g_mouse_y, w, h, mouse_mk(), g_mouse_buttons);
#endif
    u_msg_post(input_target(), WM_MOUSEMOVE, mouse_mk(), lp);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 16)
            fprintf(stderr, "[input] move %.3f,%.3f -> %d,%d win=%ux%u\n",
                    nx, ny, g_mouse_x, g_mouse_y, w, h);
    }
#endif
    RES_LOG("move norm=%.4f,%.4f win=%d,%d %ux%u -> %d,%d buttons=%d",
            nx, ny, g_win_x, g_win_y, w, h, g_mouse_x, g_mouse_y,
            g_mouse_buttons);
}

static uint32_t mouse_button_down_msg(int button)
{
    return button == 0 ? WM_LBUTTONDOWN :
           button == 1 ? WM_MBUTTONDOWN : WM_RBUTTONDOWN;
}

static uint32_t mouse_button_up_msg(int button)
{
    return button == 0 ? WM_LBUTTONUP :
           button == 1 ? WM_MBUTTONUP : WM_RBUTTONUP;
}

/* Menu/HUD press whose DOWN waits for the guest's idle hover pass.  The move
 * is armed before it is posted, so a WM_MOUSEMOVE that is dispatched
 * immediately can mark the press ready instead of racing the arm.  See the
 * pending-down block near u_msg_post for the full contract. */
/* Universal native press.  The caller supplies only the gesture-level fact
 * (button and whether this is a whole click pair).  There is no synchronous
 * path: the move is always posted here first, and the press sequence is
 * published by the idle GetCursorPos pass after that move is dispatched.
 * Consequently no caller can ever produce a press that is hit-tested against
 * a hot control from a previous contact — the ordering is a property of the
 * gateway, not a convention at each call site. */
void hle_android_mouse_press(float nx, float ny, int button, int release)
{
    const int bit = mouse_button_bit(button);
    if (!bit) return;
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;
    const uint32_t down_wp = mouse_mk() | (uint32_t)mouse_button_mk(button);
    const uint32_t up_wp = mouse_mk() & ~(uint32_t)mouse_button_mk(button);

    uint32_t msgs[WC3_PENDING_MSG_MAX];
    uint32_t wps[WC3_PENDING_MSG_MAX];
    int count = 0;
    /* No LEFT UP cleanup here.  Sent at the new cursor position it is read
     * by the menu as the end of a drag, so the button only highlights and
     * the following DOWN is not activated.  The camera triplet keeps its
     * own cleanup; a normal contact already ends with its matching UP. */
    const int raise_index = 0;
    msgs[count] = mouse_button_down_msg(button);
    wps[count++] = down_wp;
    if (release) {
        msgs[count] = mouse_button_up_msg(button);
        wps[count++] = up_wp;
    }

    pthread_mutex_lock(&g_pending_lock);
    /* pending_arm_locked() clears the previous sequence itself; publishing
     * the flags only after arming keeps lock-free readers from seeing an
     * intermediate "no pending sequence" state during replacement. */
    pending_arm_locked(&g_pending_action, WC3_PENDING_PRESS, button,
                       input_target(), lp, msgs, wps, count,
                       (uint32_t)bit, raise_index);
    pthread_mutex_unlock(&g_pending_lock);
    hle_android_mouse_move(nx, ny);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_tracef(
        "probe barrier-defer msg=%04X at=%d,%d lp=%08X",
        msgs[0], x, y, lp);
#endif
}

int hle_android_mouse_cancel_pending_press(void)
{
    int was = 0;
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind == WC3_PENDING_PRESS)
        was = pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);
    return was;
}

/* Guest-thread replay boundary for a click the arbiter has already resolved
 * (field release → target, command-target drag confirmation).  HEAD posted
 * this pair synchronously; routing it through the deferred slot broke
 * building placement because the modal loop stops polling GetCursorPos.  All
 * posting still happens here, so direct touch has no raw button API. */
void hle_android_mouse_press_replay(float nx, float ny, int button)
{
    const int bit = mouse_button_bit(button);
    if (!bit) return;
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;

    pthread_mutex_lock(&g_pending_lock);
    (void)pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);

    hle_android_mouse_move(nx, ny);
    g_mouse_buttons |= (uint32_t)bit;
    if (button == 0) g_mouse_down = 1;
    u_msg_post(input_target(), mouse_button_down_msg(button), mouse_mk(), lp);
    u_msg_post(input_target(), mouse_button_up_msg(button),
               mouse_mk() & ~(uint32_t)mouse_button_mk(button), lp);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_tracef("probe replay-click button=%d at=%d,%d "
                                "lp=%08X", button, x, y, lp);
#endif
}

/* Deferred-click confirmation.  The epoch check and both button messages
 * share one g_uq_lock critical section, so a new input that wins the lock
 * first cancels the click, while a click that wins is queued before that
 * input.  The move is posted before the lock: motion is not a command and
 * must not hold the queue.  The armed native press is cancelled first, as in
 * the ordinary replay, so a stale DOWN cannot precede the confirmation. */
int hle_android_mouse_click_if_epoch(float nx, float ny, int button,
                                     uint32_t expected_epoch)
{
    const int bit = mouse_button_bit(button);
    if (!bit) return 0;
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;

    pthread_mutex_lock(&g_pending_lock);
    (void)pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);

    hle_android_mouse_move(nx, ny);

    pthread_mutex_lock(&g_uq_lock);
    if (__atomic_load_n(&g_input_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
        pthread_mutex_unlock(&g_uq_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_tracef(
            "probe field-click-post-race button=%d at=%d,%d lp=%08X",
            button, x, y, lp);
#endif
        return 0;
    }
    g_mouse_buttons |= (uint32_t)bit;
    if (button == 0) g_mouse_down = 1;
    const int down_status =
        u_msg_push_locked(input_target(), mouse_button_down_msg(button),
                          mouse_mk(), lp);
    const int up_status =
        u_msg_push_locked(input_target(), mouse_button_up_msg(button),
                          mouse_mk() & ~(uint32_t)mouse_button_mk(button), lp);
    pthread_mutex_unlock(&g_uq_lock);
    U_MSG_PROBE_POST(down_status, mouse_button_down_msg(button), lp);
    U_MSG_PROBE_POST(up_status, mouse_button_up_msg(button), lp);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_tracef(
        "probe click-if-epoch button=%d at=%d,%d lp=%08X epoch=%08X",
        button, x, y, lp, expected_epoch);
#endif
    return 1;
}

/* Same contract as the deferred press: arm first, post the move second, so a
 * move dispatched immediately can already mark the sequence ready.  The
 * caller must not post a second move or the old immediate release/down pair. */
void hle_android_mouse_move_defer_camera_begin(float nx, float ny)
{
    input_activate_main();
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    mouse_client_point(nx, ny, &x, &y, &w, &h);
    const uint32_t lp = ((uint32_t)y << 16) | (uint16_t)x;
    const uint32_t hwnd = input_target();
    const uint32_t wp = mouse_mk() | mouse_button_mk(1);
    const uint32_t left_bit = mouse_button_bit(0);
    const uint32_t middle_bit = mouse_button_bit(1);
    const uint32_t msgs[3] = { WM_LBUTTONUP, WM_MBUTTONUP, WM_MBUTTONDOWN };
    const uint32_t wps[3] = { wp & ~left_bit & ~middle_bit,
                              wp & ~middle_bit, wp };
    int replaced;
    pthread_mutex_lock(&g_pending_lock);
    replaced = g_pending_action.kind != WC3_PENDING_NONE;
    /* Arming replaces any previous sequence: a new gesture supersedes it. */
    pending_arm_locked(&g_pending_action, WC3_PENDING_CAMERA, -1, hwnd, lp,
                       msgs, wps, 3, middle_bit, 2);
    pthread_mutex_unlock(&g_pending_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (replaced)
        wc3_hle_direct_touch_tracef(
            "probe camera-start-defer-replaced at=%d,%d lp=%08X", x, y, lp);
    else
        wc3_hle_direct_touch_tracef(
            "probe camera-start-defer at=%d,%d lp=%08X", x, y, lp);
#else
    (void)replaced;
#endif
    hle_android_mouse_move(nx, ny);
}

void hle_android_mouse_flush_pending_down(void)
{
    /* A release arriving before the idle pass must publish the armed press
     * now, or its DOWN would be lost.  A camera triplet is a different
     * gesture in the shared slot and must not be consumed by a LEFT UP. */
    Wc3PendingAction taken;
    memset(&taken, 0, sizeof taken);
    pthread_mutex_lock(&g_pending_lock);
    int have = 0;
    if (g_pending_action.kind == WC3_PENDING_PRESS)
        have = pending_take_locked(&g_pending_action, -1, 0, 0, &taken);
    pthread_mutex_unlock(&g_pending_lock);
    if (have) pending_post(&taken);
}

int hle_android_mouse_cancel_pending_down(void)
{
    /* A context change that drops a menu press must also drop an armed
     * camera start and any universal press sequence waiting for its idle
     * pass. */
    return pending_cancel_active();
}

int hle_android_mouse_cancel_pending_camera(void)
{
    return pending_cancel_active();
}

static void mouse_button_ex(int button, int down, int force)
{
    int bit = mouse_button_bit(button);
    if (!bit) return;
    input_activate_main();

    uint32_t lp = ((uint32_t)g_mouse_y << 16) | (uint16_t)g_mouse_x;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe button pre button=%d down=%d force=%d at=%d,%d "
            "logical=%08X down=%d",
            button, down, force, g_mouse_x, g_mouse_y, g_mouse_buttons,
            g_mouse_down);
#endif
    if (down) {
        const int was_down = (g_mouse_buttons & bit) != 0;
        if (was_down && !force) return;
        /* Logical state is raised at press time so a poll between the press
         * and its dispatch still observes a held button.  The release is
         * different: it must not clear the state until the UP message is
         * actually dispatched, otherwise a short tap can make the window
         * procedure see "button already up" while handling DOWN. */
        g_mouse_buttons |= bit;
        if (button == 0) g_mouse_down = 1;
        /* A real up->down transition starts a command; a forced re-post of an
         * already held button does not.  Synthetic replay does not pass
         * through here, so it never advances the epoch. */
        u_msg_post_input(input_target(), mouse_button_down_msg(button),
                         mouse_mk(), lp, !was_down);
    } else {
        if (!(g_mouse_buttons & bit) && !force) return;
        uint32_t wp = mouse_mk() & ~mouse_button_mk(button);
        u_msg_post_input(input_target(), mouse_button_up_msg(button), wp, lp,
                         0);
    }
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 24)
            fprintf(stderr, "[input] button %d %s at %d,%d\n",
                    button, down ? "down" : "up", g_mouse_x, g_mouse_y);
    }
#endif
    RES_LOG("button %d %s at %d,%d win=%d,%d %ux%u",
            button, down ? "down" : "up", g_mouse_x, g_mouse_y,
            g_win_x, g_win_y, g_win_w, g_win_h);
}

/* Only the legacy guest-import boundary may post a button without the touch
 * barrier: the guest asked for the message itself, so the hot-control hazard
 * belongs to that guest code. */
void hle_android_guest_mouse_button(int button, int down)
{
    mouse_button_ex(button, down, 0);
}

void hle_android_mouse_button_up_force(int button)
{
    mouse_button_ex(button, 0, 1);
}

void hle_android_mouse_button(int down)
{
    mouse_button_ex(0, down, 0);
}

void hle_android_mouse_move_delta(int dx, int dy)
{
    input_activate_main();
    int32_t w = g_win_w > 1 ? (int32_t)g_win_w : 800;
    int32_t h = g_win_h > 1 ? (int32_t)g_win_h : 600;
    int32_t x = g_mouse_x + dx;
    int32_t y = g_mouse_y + dy;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;
    g_mouse_x = x;
    g_mouse_y = y;
    uint32_t lp = ((uint32_t)g_mouse_y << 16) | (uint16_t)g_mouse_x;
    u_msg_post(input_target(), WM_MOUSEMOVE, mouse_mk(), lp);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 16)
            fprintf(stderr, "[input] move delta %d,%d -> %d,%d\n",
                    dx, dy, g_mouse_x, g_mouse_y);
    }
#endif
    RES_LOG("move delta %d,%d -> %d,%d buttons=%d",
            dx, dy, g_mouse_x, g_mouse_y, g_mouse_buttons);
}

void hle_android_mouse_wheel(int delta)
{
    if (delta == 0) return;
    uint32_t wp = ((uint32_t)(uint16_t)delta << 16) | mouse_mk();
    uint32_t lp = ((uint32_t)g_mouse_y << 16) | (uint16_t)g_mouse_x;
    u_msg_post(input_target(), WM_MOUSEWHEEL, wp, lp);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 16)
            fprintf(stderr, "[input] wheel %d at %d,%d\n",
                    delta, g_mouse_x, g_mouse_y);
    }
#endif
    RES_LOG("wheel %d at %d,%d", delta, g_mouse_x, g_mouse_y);
}

static void key_event_post(int vk, int down, int user_input)
{
    if (!vk) return;
    int msg_vk = hle_key_message_vk(vk);
    uint32_t msg = msg_vk == HLE_VK_MENU
        ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP)
        : (down ? WM_KEYDOWN : WM_KEYUP);

    /* A key-down transition of a non-modifier starts a command and advances
     * the input epoch; auto-repeat and key-up do not.  The bitmap is atomic
     * because the legacy overlay and the Android input thread can both post
     * keys.  The epoch itself is advanced inside u_msg_post_input under
     * g_uq_lock, in the same critical section as the message push.  A
     * synthetic key is part of an already-started command: it posts the same
     * messages but must not advance the epoch or the physical bitmap. */
    int new_input = 0;
    if (user_input && vk > 0 && vk < 256) {
        const uint32_t mask = 1u << ((uint32_t)vk & 31u);
        uint32_t *bits = &g_key_down_bits[(uint32_t)vk >> 5];
        if (down) {
            const uint32_t previous =
                __atomic_fetch_or(bits, mask, __ATOMIC_ACQ_REL);
            new_input = (previous & mask) == 0u && !hle_key_is_modifier(vk);
        } else {
            __atomic_fetch_and(bits, ~mask, __ATOMIC_ACQ_REL);
        }
    }
    u_msg_post_input(input_target(), msg, (uint32_t)msg_vk,
                     hle_key_lparam(vk, down), new_input);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 32)
            fprintf(stderr, "[input] key vk=%02X %s%s\n",
                    vk, down ? "down" : "up", user_input ? "" : " synthetic");
    }
#endif
    RES_LOG("key vk=%02X %s%s", vk, down ? "down" : "up",
            user_input ? "" : " synthetic");
}

void hle_android_key_event(int vk, int down)
{
    key_event_post(vk, down, 1);
}

void hle_android_key_event_synthetic(int vk, int down)
{
    key_event_post(vk, down, 0);
}

void wc3_hle_set_modifier_state(int vk, int down)
{
    if (!vk) return;
    hle_key_state_set(&g_key_state, vk, down);
    RES_LOG("modifier-state vk=%02X %s", vk, down ? "down" : "up");
}

static int is_specific_modifier(int vk)
{
    return vk == HLE_VK_LCONTROL || vk == HLE_VK_RCONTROL ||
           vk == HLE_VK_LSHIFT || vk == HLE_VK_RSHIFT ||
           vk == HLE_VK_LMENU || vk == HLE_VK_RMENU;
}

void hle_android_release_all(void)
{
    /* A press that never reached the guest must not survive a surface stop or
     * an overlay release.  The direct-touch layer also cancels it on a context
     * change; this covers the paths that only call the HLE. */
    (void)pending_cancel_active();
    for (int b = 0; b < 3; b++) {
        if (g_mouse_buttons & mouse_button_bit(b))
            mouse_button_ex(b, 0, 0);
    }
    g_mouse_buttons = 0;
    g_mouse_down = 0;
    g_mouse_dispatched_down = 0;
    /* A key-down may have been queued without being dispatched, so the
     * key-state loop below would not send its UP.  Clear the transition
     * bitmap unconditionally; a later key-down must count as new input. */
    for (int i = 0; i < 8; i++)
        __atomic_store_n(&g_key_down_bits[i], 0u, __ATOMIC_RELEASE);

    static const int modifiers[] = {
        HLE_VK_LCONTROL, HLE_VK_RCONTROL,
        HLE_VK_LSHIFT, HLE_VK_RSHIFT,
        HLE_VK_LMENU, HLE_VK_RMENU,
    };
    for (size_t i = 0; i < sizeof(modifiers) / sizeof(modifiers[0]); i++) {
        if (g_key_state.down[modifiers[i]])
            hle_android_key_event(modifiers[i], 0);
    }
    for (int vk = 0; vk < 256; vk++) {
        if (is_specific_modifier(vk)) continue;
        if (vk == HLE_VK_CONTROL || vk == HLE_VK_SHIFT || vk == HLE_VK_MENU)
            continue;
        if (g_key_state.down[vk])
            hle_android_key_event(vk, 0);
    }
    hle_key_state_reset(&g_key_state);
}

/* 10 ms polling is coarse enough to stay off the game thread and fine enough
 * that the tap hook does not add a noticeable delay.  The timeout is a hard
 * cap, not the expected wait: at 60 fps a dispatch normally lands in <20 ms. */
int hle_android_wait_mouse(int down, int timeout_ms)
{
    if (timeout_ms <= 0) timeout_ms = 2000;
    uint32_t start = hle_now_ms();
    int want = down ? 1 : 0;
    while ((g_mouse_dispatched_down ? 1 : 0) != want) {
        if ((uint32_t)(hle_now_ms() - start) >= (uint32_t)timeout_ms)
            return 0;
        usleep(10000);
    }
    return 1;
}

/* ---- soft keyboard messages ---------------------------------------------
 * The Java EditText commits text, not key events.  Translate each edit into
 * the Win32 message the game's edit fields already understand.  WM_CHAR is
 * the one that inserts a character; WM_KEYDOWN/WM_KEYUP are added for the
 * editing keys so the field can also handle Backspace and Return. */
void hle_android_post_char(uint32_t ch)
{
    if (!g_main_hwnd) return;
    u_msg_post(input_target(), WM_CHAR, ch & 0xFFFFu, 1u);
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 32)
            fprintf(stderr, "[input] WM_CHAR %04X\n", ch & 0xFFFFu);
    }
#endif
}

void hle_android_post_backspace(void)
{
    if (!g_main_hwnd) return;
    u_msg_post(input_target(), WM_KEYDOWN, 0x08u, 1u);
    u_msg_post(input_target(), WM_CHAR, 0x08u, 1u);
    u_msg_post(input_target(), WM_KEYUP, 0x08u, 0xC0000001u);
#if WC3_DEBUG
    fprintf(stderr, "[input] WM_CHAR backspace\n");
#endif
}

void hle_android_post_enter(void)
{
    if (!g_main_hwnd) return;
    u_msg_post(input_target(), WM_KEYDOWN, 0x0Du, 1u);
    u_msg_post(input_target(), WM_CHAR, 0x0Du, 1u);
    u_msg_post(input_target(), WM_KEYUP, 0x0Du, 0xC0000001u);
#if WC3_DEBUG
    fprintf(stderr, "[input] WM_CHAR enter\n");
#endif
}

/* SetWindowPos(hwnd, after, x, y, cx, cy, flags) - seven arguments.  The arity
 * matters more than the answer here: registered with argc 0 the stub popped
 * four bytes instead of 28, the caller's frame drifted by 24, and the `ret`
 * after the call jumped to the window handle (`signal 11 at 0x21008`). */
static void u_set_window_pos(CPU *c)
{
    uint32_t x = arg32(c, 2), y = arg32(c, 3), cx = arg32(c, 4), cy = arg32(c, 5);
    RES_LOG("SetWindowPos(%d,%d %ux%u flags=%08x) old=%d,%d %ux%u",
            (int32_t)x, (int32_t)y, cx, cy, arg32(c, 6),
            g_win_x, g_win_y, g_win_w, g_win_h);
    if ((int32_t)cx > 0 && (int32_t)cy > 0) { g_win_w = cx; g_win_h = cy; }
    g_win_x = (int32_t)x;
    g_win_y = (int32_t)y;
    c->eax = 1;
}

static void u_get_client_rect(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 16)) {
        wr32g(p, (uint32_t)g_win_x);
        wr32g(p + 4, (uint32_t)g_win_y);
        wr32g(p + 8, g_win_w);
        wr32g(p + 12, g_win_h);
    }
#if WC3_DEBUG && WC3_DEBUG_RESOLUTION
    {
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        static uint32_t lw, lh;
        if (g_win_x != lx || g_win_y != ly || g_win_w != lw || g_win_h != lh) {
            RES_LOG("GetClientRect -> %d,%d %ux%u", g_win_x, g_win_y,
                    g_win_w, g_win_h);
            lx = g_win_x; ly = g_win_y; lw = g_win_w; lh = g_win_h;
        }
    }
#endif
    c->eax = 1;
}
static void u_get_window_rect(CPU *c) { u_get_client_rect(c); }
static void u_get_sys_color(CPU *c) { c->eax = 0x00FFFFFFu; }
static void u_get_sys_color_brush(CPU *c) { c->eax = 0x00040000u + (g_fake_next += 4); }

/* ---- cursor probes -------------------------------------------------------
 * The UI changes the mouse cursor over a text field to the I-beam.  That is
 * a usable signal for showing the Android soft keyboard, because WC3 does not
 * use Win32 carets or a child edit control: it draws the field itself.  Keep
 * the mapping from the fake handles this HLE returns to the resource id the
 * guest asked for, so SetCursor can be decoded. */
#define U_CURSOR_MAX 32
static struct { uint32_t handle, id; } g_u_cursors[U_CURSOR_MAX];
static int g_u_cursor_count;
static uint32_t g_u_cursor_id;

static uint32_t u_cursor_lookup(uint32_t handle)
{
    for (int i = 0; i < g_u_cursor_count; i++)
        if (g_u_cursors[i].handle == handle)
            return g_u_cursors[i].id;
    return 0;
}

static void u_load_cursor(CPU *c)
{
    uint32_t hinst = arg32(c, 0);
    uint32_t name  = arg32(c, 1);
    uint32_t id    = name < 0x10000u ? name : 0;   /* MAKEINTRESOURCE */
    uint32_t handle = 0x00050000u + (g_fake_next += 4);
    if (g_u_cursor_count < U_CURSOR_MAX) {
        g_u_cursors[g_u_cursor_count].handle = handle;
        g_u_cursors[g_u_cursor_count].id = id;
        g_u_cursor_count++;
    }
#if WC3_DEBUG
    fprintf(stderr, "[input] LoadCursorA(%08X, %08X) id=%u -> %08X\n",
            hinst, name, id, handle);
#endif
    c->eax = handle;
}

static void u_set_cursor(CPU *c)
{
    uint32_t handle = arg32(c, 0);
    uint32_t id = handle < 0x10000u ? handle : u_cursor_lookup(handle);
    if (id != g_u_cursor_id) {
        g_u_cursor_id = id;
#if WC3_DEBUG
        fprintf(stderr, "[input] SetCursor(%08X) id=%u\n", handle, id);
#endif
    }
    c->eax = 0;   /* the previous cursor handle; unused by the menu */
}

/* ---- IME probes ----------------------------------------------------------
 * WC3 imports the IMM32 entry points even though this port answers them with
 * stubs.  The calls still tell us when the game enters or leaves one of its
 * own text fields, which is exactly the point where Android has to show or
 * hide the soft keyboard. */

/* Main vtables of the engine edit-box classes in the frozen 1.27.1.7085
 * image.  CGlueEditBoxWar3 and CSlashChatBox derive from CEditBox;
 * CChatEditBox and CBattleNetChatEditBox derive from CSlashChatBox.  All of
 * them keep the inherited CEditBox fields and the CLayoutFrame subobject at
 * the same offsets, so the rectangle reads below are valid for every entry.
 * The pointer kept by the ImmGetContext wrapper is also used from the message
 * dispatcher, after the dialog may already have destroyed the field; the
 * vtable check rejects a freed or reused object before any CEditBox offset is
 * read. */
#define CEDITBOX_VTABLE                  0x6FA8C62Cu
#define CGLUE_EDITBOX_WAR3_VTABLE        0x6FAA40B4u
#define CSLASH_CHATBOX_VTABLE            0x6FAA5238u
#define CBATTLENET_CHAT_EDITBOX_VTABLE   0x6FAABF88u
#define CCHAT_EDITBOX_VTABLE             0x6FABD4B8u

/* CEditBox::OnClick (0x6F104E80) is the only focus path that asks IMM for a
 * context.  Its call through the IAT thunk at 0x6F104EB3 returns to
 * 0x6F104EB8.  The other ImmGetContext call sites belong to composition and
 * candidate-list handling (return addresses 0x6F1032E7, 0x6F103BAD and
 * 0x6F1044E5); they read an already-associated context and must never open
 * the keyboard.  The return address is exact for this frozen image and does
 * not depend on a time-of-last-click guess. */
#define CEDITBOX_ONCLICK_IMM_RA          0x6F104EB8u

static int keyboard_field_valid(uint32_t field)
{
    if (field < 0x10000u || !wc3_guest_ok_fast(field, 4u))
        return 0;
    switch (rd32g(field)) {
    case CEDITBOX_VTABLE:
    case CGLUE_EDITBOX_WAR3_VTABLE:
    case CSLASH_CHATBOX_VTABLE:
    case CBATTLENET_CHAT_EDITBOX_VTABLE:
    case CCHAT_EDITBOX_VTABLE:
        return 1;
    default:
        return 0;
    }
}

/* CEditBox embeds its CLayoutFrame at +0xB4; the frame's CRect is at +0x44
 * and its valid flag at +0x54, so the field's absolute rectangle is at
 * CEditBox+0xF8 and the flag at CEditBox+0x108.  CLayoutFrame::GetRect
 * (0x6F110B70) copies the 16-byte CRect only after checking the flag, and
 * CFrame::CalculateRect (0x6F0F5360) fills it with the absolute DDC
 * rectangle.  CRect stores minY, minX, maxY, maxX. */
static int keyboard_field_rect(uint32_t field, HleKeyboardRect *out)
{
    if (!out || !keyboard_field_valid(field) ||
        (uint64_t)field + 0x10Cu > 0x100000000ull)
        return 0;
    if (!wc3_guest_ok_fast(field + 0xF8u, 16u) ||
        !wc3_guest_ok_fast(field + 0x108u, 4u))
        return 0;
    if (rd32g(field + 0x108u) == 0)
        return 0;

    float min_y = (float)rdf32(field + 0xF8u);
    float min_x = (float)rdf32(field + 0xFCu);
    float max_y = (float)rdf32(field + 0x100u);
    float max_x = (float)rdf32(field + 0x104u);
    return hle_keyboard_rect_from_ddc(min_y, min_x, max_y, max_x, out);
}

/* `x`/`y` are client pixels, the same space as WM_LBUTTONDOWN.  The field
 * rectangle is in surface fractions, and the client area covers the same
 * viewport, so the hit test is a direct normalization. */
static int keyboard_field_contains(uint32_t field, int x, int y)
{
    /* A blurred field is no longer owned by the guest.  Do not touch its
     * memory: the dialog may already have destroyed it and unmapped the
     * page.  The next ImmGetContext publishes a fresh field. */
    if (!field || g_ime_blurred || g_win_w == 0 || g_win_h == 0)
        return 0;
    if (x < 0 || y < 0 || (uint32_t)x > g_win_w || (uint32_t)y > g_win_h)
        return 0;

    /* CEditBox::OnClick (0x6F104E80) enters its IME wrapper only when
     * 0x6F1120C0(this, 1) reports [field+0x1D4] & 1.  A repeat tap must not
     * revive an input that the guest itself would reject at that entry. */
    if ((uint64_t)field + 0x1D8u > 0x100000000ull ||
        !wc3_guest_ok_fast(field + 0x1D4u, 4u) ||
        (rd32g(field + 0x1D4u) & 1u) == 0)
        return 0;

    HleKeyboardRect rect;
    if (!keyboard_field_rect(field, &rect))
        return 0;
    const float nx = (float)x / (float)g_win_w;
    const float ny = (float)y / (float)g_win_h;
    return nx >= rect.left && nx <= rect.right &&
           ny >= rect.top && ny <= rect.bottom;
}

static void keyboard_show_field(uint32_t field)
{
    HleKeyboardRect rect;
    const int has_rect = keyboard_field_rect(field, &rect);

    if (g_keyboard_show)
        g_keyboard_show(field, has_rect ? &rect : NULL);

    __atomic_store_n(&g_ime_field, field, __ATOMIC_RELEASE);
    g_ime_shown = 1;
    g_ime_blurred = 0;
    g_ime_associate_field = 0;
    g_ime_reopen_pending = 0;

#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr,
            "[input] keyboard show field=%08X rect=%s vtable=%08X\n",
            field, has_rect ? "yes" : "no",
            (field >= 0x10000u && wc3_guest_ok_fast(field, 4u))
                ? rd32g(field) : 0u);
    if (has_rect)
        fprintf(stderr,
                "[input] field %08X surface rect %.4f,%.4f..%.4f,%.4f\n",
                field, rect.left, rect.top, rect.right, rect.bottom);
#endif
}

static void u_imm_get_context(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    const uint32_t ra = rd32g(c->esp);
#if WC3_DEBUG
    fprintf(stderr, "[input] ImmGetContext(%08X) from %08X field=%08X\n",
            hwnd, ra, c->esi);
#endif
    /* The game asks for an IME context when a click focuses one of its edit
     * fields.  It can do that inside the window procedure or immediately
     * after DispatchMessage returns, so accept either the in-dispatch flag or
     * a click from the last second.
     *
     * Request the show once per click instead of latching on g_ime_shown.  A
     * keyboard dismissed with Back does not always produce a visibility
     * callback, so a cached "shown" bit can stay set forever and swallow the
     * next text-field tap.  A repeat tap on the same field is handled by the
     * dispatcher's hit test, because CEditBox does not ask for a new context
     * when focus has not changed.
     *
     * Only the OnClick focus site opens the keyboard.  Composition and
     * candidate-list calls may arrive while a non-text click is pending and
     * must not make that click look like a text-field focus.  The CEditBox
     * `this` pointer is passed in ESI at the OnClick wrapper; the host editor
     * itself starts empty on every show. */
    const uint32_t now = hle_now_ms();
    const int recent_click = g_ime_click_ms != 0 &&
                             (uint32_t)(now - g_ime_click_ms) < 1000u;
    const uint32_t click_seq = g_ime_click_seq;
    const uint32_t field = c->esi;
    const int click_live = g_ime_click_pending || recent_click;
    const int same_click = click_live && click_seq != 0 &&
                           click_seq == g_ime_focus_seq;
    const int same_field = field != 0 && field == g_ime_field;
    const int just_associated = field != 0 && field == g_ime_associate_field;

    if (ra == CEDITBOX_ONCLICK_IMM_RA && keyboard_field_valid(field)) {
        g_ime_click_pending = 0;
        g_ime_hide_pending = 0;
        /* A deferred ImmGetContext can arrive after the dispatcher already
         * showed the repeat-tapped field.  Suppress only that duplicate: a
         * different field, a fresh click, an expired click window, a
         * guest-visible blur (OnKillFocus), or an IME context just associated
         * by OnSetFocus is a real focus acquisition and must show the
         * keyboard.  Without these checks an Enter-opened chat repeats the
         * previous click sequence and field, and the show would be
         * swallowed. */
        if (g_ime_blurred || just_associated ||
            !same_click || !same_field) {
            g_ime_focus_seq = click_seq;
            keyboard_show_field(field);
        }
    }
    c->eax = 0;
}

static void u_imm_associate_context(CPU *c)
{
    uint32_t hwnd = arg32(c, 0), himc = arg32(c, 1);
#if WC3_DEBUG
    fprintf(stderr, "[input] ImmAssociateContext(%08X, %08X)\n", hwnd, himc);
#endif
    /* A non-NULL association installs a context and is followed by the
     * OnClick ImmGetContext that opens the keyboard.  NULL is the guest's
     * blur signal: CEditBox::OnKillFocus (0x6F103900) detaches the context
     * before CControl::SetFocus installs the next control, and field
     * destruction detaches it as well.  Mark the next acquisition as new and
     * request the same deferred hide a non-text click uses, so a focus
     * transfer inside one call stack can show the next field without racing
     * the hide. */
    if (himc == 0) {
        /* NULL is the guest's blur/field-destruction signal.  Drop the cached
         * CEditBox with it: keeping the pointer lets the next click hit-test a
         * freed object, whose heap page may already be unmapped.  A repeat
         * tap on the same still-focused field does not come through here; the
         * next ImmGetContext republishes the field through keyboard_show_field. */
        __atomic_store_n(&g_ime_field, 0u, __ATOMIC_RELEASE);
        g_ime_reopen_pending = 0;
        g_ime_reopen_field = 0;

        g_ime_blurred = 1;
        g_ime_associate_field = 0;
        g_ime_focus_seq = 0;
        g_ime_hide_pending = 1;
    } else if (keyboard_field_valid(c->esi)) {
        /* CEditBox::OnSetFocus (0x6F103880) keeps `this` in ESI across the
         * wrapper call, so this is the field that just gained focus.  The
         * following OnClick ImmGetContext is the show request; remember that
         * this acquisition is new so a stale click cannot suppress it. */
        g_ime_associate_field = c->esi;
    }
    c->eax = 0;
}

static void u_imm_release_context(CPU *c)
{
    uint32_t hwnd = arg32(c, 0), himc = arg32(c, 1);
#if WC3_DEBUG
    fprintf(stderr, "[input] ImmReleaseContext(%08X, %08X)\n", hwnd, himc);
#endif
    /* Called after the game has read a composition string, not when the
     * field loses focus.  The deferred click check hides the keyboard. */
    c->eax = 1;
}
static void u_load_image(CPU *c) { c->eax = 0; }
static void u_get_desktop_window(CPU *c) { c->eax = 0x00010000u; }
/* The first CreateWindowExA handle is g_main_hwnd; acting as if the foreground
 * window were a different constant makes the guest's own focus checks fail,
 * even though mouse messages are delivered to the right procedure. */
static void u_get_foreground_window(CPU *c)
{
    c->eax = g_main_hwnd ? g_main_hwnd : 0x00020000u;
    static uint32_t last;
    if (c->eax != last) {
        RES_LOG("GetForegroundWindow -> %08X (main=%08X)",
                c->eax, g_main_hwnd);
        last = c->eax;
    }
}
static void u_get_active_window(CPU *c)
{
    c->eax = g_active_hwnd ? g_active_hwnd :
             (g_main_hwnd ? g_main_hwnd : 0x00020000u);
    static uint32_t last;
    if (c->eax != last) {
        RES_LOG("GetActiveWindow -> %08X (main=%08X)",
                c->eax, g_main_hwnd);
        last = c->eax;
    }
}
static void u_get_focus(CPU *c)
{
    c->eax = g_focus_hwnd ? g_focus_hwnd :
             (g_main_hwnd ? g_main_hwnd : 0x00020000u);
    static uint32_t last;
    if (c->eax != last) {
        RES_LOG("GetFocus -> %08X (main=%08X)", c->eax, g_main_hwnd);
        last = c->eax;
    }
}
static void u_set_foreground_window(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    if (hwnd) g_active_hwnd = hwnd;
    /* Making a window foreground activates it now.  Deliver the guest's
     * activation state here, not in front of the first synthetic click:
     * the engine treats the click that follows activation in the same input
     * batch as the click that raised the window and does not act on it. */
    input_activate_main();
    c->eax = 1;
}
static void u_set_active_window(CPU *c)
{
    uint32_t old = g_active_hwnd;
    uint32_t hwnd = arg32(c, 0);
    if (hwnd) g_active_hwnd = hwnd;
    c->eax = old ? old : (g_main_hwnd ? g_main_hwnd : 0x00020000u);
}
static void u_set_focus(CPU *c)
{
    uint32_t old = g_focus_hwnd;
    uint32_t hwnd = arg32(c, 0);
    if (hwnd) g_focus_hwnd = hwnd;
    c->eax = old ? old : (g_main_hwnd ? g_main_hwnd : 0x00020000u);
}
static void u_enable_window(CPU *c) { (void)c; c->eax = 1; }
/* DestroyWindow delivers WM_DESTROY synchronously.  The movie window uses it
 * to set the flag its own message pump checks before returning, so a stub here
 * leaves the pump spinning and the graph alive. */
static void u_destroy_window(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    int was_main = hwnd && hwnd == g_main_hwnd;
    uint32_t proc = hle_window_proc(hwnd);
    /* The main window keeps the old procedure-only dispatch path: sending it
     * WM_DESTROY here would add a shutdown notification the previous HLE never
     * delivered.  Secondary windows (the movie) need it to end their pump. */
    if (proc && !was_main) {
        uint32_t args[4] = { hwnd, 2u /* WM_DESTROY */, 0u, 0u };
        u_call_guest(c, proc, 4, args);
    }
    hle_window_unbind(hwnd);
    if (was_main) {
        /* The engine may destroy the old top-level window before it creates
         * the replacement.  Clear the main slot so the next CreateWindowExA
         * of the main class becomes the main window and the input target is
         * never a dead handle. */
        g_main_hwnd = 0;
        g_main_userdata = 0;
        /* Keep g_main_class and g_main_seen: if the engine creates the
         * replacement window after destroying the old one, that window must
         * still receive WM_CREATE (g_main_seen is set) and must be recognized
         * by its class name. */
        if (g_active_hwnd == hwnd) g_active_hwnd = 0;
        if (g_focus_hwnd == hwnd) g_focus_hwnd = 0;
    } else {
        if (g_active_hwnd == hwnd) g_active_hwnd = g_main_hwnd;
        if (g_focus_hwnd == hwnd) g_focus_hwnd = g_main_hwnd;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr, "[ui] DestroyWindow(%08X) was_main=%d main=%08X\n",
            hwnd, was_main, g_main_hwnd);
#endif
    c->eax = 1;
}
/* ShowWindow makes a top-level window the foreground one.  Only windows with a
 * known class procedure can own host input; the main window keeps its existing
 * path. */
static void u_show_window(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    uint32_t cmd = arg32(c, 1);
    if (cmd != 0 /* SW_HIDE */ && hle_window_proc(hwnd)) {
        g_active_hwnd = hwnd;
        /* Win32 activates and focuses a newly shown foreground window before
         * it pumps any input.  The guest uses that state to tell a click that
         * raised the window from a normal click, so post it here instead of
         * lazily ahead of the first synthetic mouse message: otherwise the
         * first menu tap shares a batch with activation and is discarded. */
        input_activate_main();
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    fprintf(stderr, "[ui] ShowWindow(%08X, %u) active=%08X main=%08X\n",
            hwnd, cmd, g_active_hwnd, g_main_hwnd);
#endif
    c->eax = 1;
}
static void u_update_window(CPU *c) { (void)c; c->eax = 1; }
static void u_begin_paint(CPU *c) { c->eax = 0x00030000u + (g_fake_next += 4); }
static void u_end_paint(CPU *c) { (void)c; c->eax = 1; }
static void u_fill_rect(CPU *c) { (void)c; c->eax = 1; }
static void u_draw_text(CPU *c) { (void)c; c->eax = 1; }
static void u_get_text_extent(CPU *c)
{
    uint32_t p = arg32(c, 2);
    if (p && guest_ok(p, 8)) { wr32g(p, 8); wr32g(p + 4, 16); }
    c->eax = 1;
}
static void u_get_key_state(CPU *c)
{
    uint32_t vk = arg32(c, 0) & 0xFF;
    mouse_poll();
    /* Win32 reports a pressed mouse button with the high bit set.  The engine
     * tests it as a signed short, so 0x8000 (not 1) is the value that means
     * "down".  Keyboard state is changed only by dispatched messages, so the
     * window procedure sees DOWN inside WM_KEYDOWN and UP inside WM_KEYUP. */
    uint16_t state;
    switch (vk) {
    case VK_LBUTTON:
        state = (g_mouse_buttons & 0x1) ? 0x8000u : 0u;
        break;
    case VK_RBUTTON:
        state = (g_mouse_buttons & 0x4) ? 0x8000u : 0u;
        break;
    case VK_MBUTTON:
        state = (g_mouse_buttons & 0x2) ? 0x8000u : 0u;
        break;
    default:
        state = hle_key_state_get(&g_key_state, (int)vk);
        break;
    }
    c->eax = state;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (vk == VK_LBUTTON && wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe GetKeyState(VK_LBUTTON) -> %04X logical=%08X down=%d",
            state, g_mouse_buttons, g_mouse_down);
#endif
#if WC3_DEBUG
    if (vk == VK_LBUTTON) {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] GetKeyState(VK_LBUTTON) -> %08X\n", c->eax);
    }
#endif
}
static void u_get_cursor_pos(CPU *c)
{
    uint32_t p = arg32(c, 0);
    mouse_poll();
    if (p && guest_ok(p, 8)) {
        wr32g(p, (uint32_t)g_mouse_x);
        wr32g(p + 4, (uint32_t)g_mouse_y);
    }
    c->eax = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe GetCursorPos -> %d,%d logical=%08X down=%d",
            g_mouse_x, g_mouse_y, g_mouse_buttons, g_mouse_down);
#endif
#if WC3_DEBUG
    {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] GetCursorPos -> %d,%d buttons=%d\n",
                    g_mouse_x, g_mouse_y, g_mouse_buttons);
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_RESOLUTION
    {
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        if (g_mouse_x != lx || g_mouse_y != ly) {
            RES_LOG("GetCursorPos -> %d,%d win=%d,%d %ux%u",
                    g_mouse_x, g_mouse_y, g_win_x, g_win_y, g_win_w, g_win_h);
            lx = g_mouse_x; ly = g_mouse_y;
        }
    }
#endif
    /* The guest refreshes its hot control only in this idle pass.  Only a
     * GetCursorPos after the move has run through the wndproc may arm the
     * sequence; a message-pump fallback would otherwise publish the press
     * before the hot control points at the touched control. */
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind != WC3_PENDING_NONE &&
        g_pending_action.move_dispatched) {
        g_pending_action.move_ready = 1;
        pending_publish_flags_locked(&g_pending_action);
    }
    pthread_mutex_unlock(&g_pending_lock);
    hle_android_mouse_flush_pending_ready();
}
static void u_set_cursor_pos(CPU *c)
{
    int32_t x = (int32_t)arg32(c, 0), y = (int32_t)arg32(c, 1);
    /* Apply the guest's own warps, but never while a finger is down or a
     * native press is still waiting for its idle hover pass: the engine must
     * not pull the cursor back from under a touch drag or a deferred press. */
    if (!g_mouse_buttons && !pending_active() &&
        !hle_android_native_button_pending()) {
        g_mouse_x = x; g_mouse_y = y;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (wc3_hle_direct_touch_probe_active())
        wc3_hle_direct_touch_tracef(
            "probe SetCursorPos %d,%d -> %d,%d logical=%08X down=%d",
            x, y, g_mouse_x, g_mouse_y, g_mouse_buttons, g_mouse_down);
#endif
    c->eax = 1;
}
/* GetCursorPos already answers in client coordinates and Win32
 * ScreenToClient/ClientToScreen are no-ops here, so the pair stays
 * self-consistent.  Log the guest point to show whether that assumption still
 * holds when the window origin is not zero. */
static void u_screen_to_client(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 8)) {
        int32_t x = (int32_t)rd32g(p), y = (int32_t)rd32g(p + 4);
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        if (x != lx || y != ly) {
            RES_LOG("ScreenToClient(%d,%d) -> %d,%d (win origin %d,%d)",
                    x, y, x, y, g_win_x, g_win_y);
            lx = x; ly = y;
        }
    }
    c->eax = 1;
}
static void u_client_to_screen(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 8)) {
        int32_t x = (int32_t)rd32g(p), y = (int32_t)rd32g(p + 4);
        static int32_t lx = -0x7fffffff, ly = -0x7fffffff;
        if (x != lx || y != ly) {
            RES_LOG("ClientToScreen(%d,%d) -> %d,%d (win origin %d,%d)",
                    x, y, x, y, g_win_x, g_win_y);
            lx = x; ly = y;
        }
    }
    c->eax = 1;
}
static void u_get_window_long(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    int32_t index = (int32_t)arg32(c, 1);
    /* GWL_USERDATA / GWLP_USERDATA are -21 (0xFFFFFFEB).  The window
     * procedure reads it on every message to find its UI object.  The engine
     * creates a second main-class window when a campaign mission starts, and
     * that window has its own object; answer from the per-window table, with
     * the process-wide main slot only for hwnd 0. */
    uint32_t value = 0;
    if (index == -21) {
        if (!hwnd) {
            value = g_main_userdata;
        } else if (!hle_window_userdata(hwnd, &value) &&
                   hwnd == g_main_hwnd) {
            value = g_main_userdata;
        }
    }
    c->eax = value;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (index == -21 && hwnd && !value) {
        static unsigned n;
        if (n++ < 8)
            fprintf(stderr, "[ui] GWL_USERDATA(%08X) -> 0 main=%08X\n",
                    hwnd, g_main_hwnd);
    }
#endif
}
static void u_set_window_long(CPU *c)
{
    uint32_t hwnd = arg32(c, 0);
    int32_t index = (int32_t)arg32(c, 1);
    uint32_t value = arg32(c, 2);
    uint32_t old = 0;
    if (index == -21) {
        if (!hwnd) {
            old = g_main_userdata;
            g_main_userdata = value;
        } else {
            uint32_t prev = 0;
            if (hle_window_set_userdata(hwnd, value, &prev)) {
                old = prev;
                if (hwnd == g_main_hwnd) g_main_userdata = value;
            } else if (hwnd == g_main_hwnd) {
                old = g_main_userdata;
                g_main_userdata = value;
            }
        }
    }
    c->eax = old;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (index == -21)
        fprintf(stderr, "[ui] SetWindowLongA(%08X, -21, %08X) old=%08X\n",
                hwnd, value, old);
#endif
}
/* Class-long values belong to the real window class, which this host does not
 * have.  They must not share the window-long path: GWL_USERDATA is index -21,
 * so a SetClassLongA carrying that index would overwrite the object pointer the
 * window procedure reads on every message.  Real Windows rejects the index and
 * leaves the window data alone, and so does this. */
static void u_get_class_long(CPU *c) { (void)c; c->eax = 0; }
static void u_set_class_long(CPU *c) { (void)c; c->eax = 0; }
static void u_get_window_text(CPU *c)
{
    uint32_t buf = arg32(c, 1), n = arg32(c, 2);
    if (buf && n && guest_ok(buf, n)) ((char *)(uintptr_t)guest_host_ptr(buf))[0] = 0;
    c->eax = 0;
}
static void u_get_window_text_length(CPU *c) { (void)c; c->eax = 0; }
static void u_set_window_text(CPU *c) { (void)c; c->eax = 1; }
static void u_message_beep(CPU *c) { (void)c; c->eax = 1; }
static void u_is_window_visible(CPU *c) { (void)c; c->eax = 1; }
static void u_is_window_enabled(CPU *c) { (void)c; c->eax = 1; }

/* --- display modes -------------------------------------------------------
 * The game treats the display as a desktop with a list of modes, while the
 * Android app has one surface whose size is the device screen.  Keep one
 * table, in this file, and let both the USER32 HLE and the D3D9 adapter read
 * it.  The table is deliberately device-relative rather than a list of PC
 * resolutions: heights start at 360 pixels and grow in 180-pixel steps to the
 * native surface height, with the width chosen so the aspect ratio always
 * matches the window.  The native height is always the final entry.
 *
 * Offsets below are those of DEVMODEA on 32-bit Windows: dmSize 36, dmFields
 * 40, dmBitsPerPel 104, dmPelsWidth 108, dmPelsHeight 112,
 * dmDisplayFrequency 120. */
#define DISPLAY_MODE_MIN_HEIGHT 360u
#define DISPLAY_MODE_HEIGHT_STEP 180u
#define DISP_CHANGE_BADMODE 0xFFFFFFFEu

static uint32_t g_screen_w = 800, g_screen_h = 600;
static int      g_screen_known;
static uint32_t g_display_generation = 1;
static uint32_t g_display_w = 800, g_display_h = 600;
static int      g_display_known;
static int      g_guest_started;
/* Half-resolution grid rendering (present_scale = half).  The mode table keeps
 * the full device list plus the exact half extent, because a runtime choice of
 * any other mode is the documented way to leave the grid.  The half flag only
 * changes the default mode and which present path runs. */
static int      g_half_resolution;
/* Set after the guest's first successful Present.  Before that, startup mode
 * requests keep the forced half; after it, a different mode is a user choice. */
static int      g_guest_presented;
#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6 denominator: see wc3_frame_count.h. */
static unsigned long long g_present_frames;
#endif
static hle_android_grid_disabled_fn g_grid_disabled_cb;

/* 1.27-only fixup, implemented by the widescreen wrapper object.  The weak
 * reference stays zero on the 1.26 image, so that build is untouched. */
#if defined(__GNUC__)
extern void hle_widescreen127_client_size_changed(void) __attribute__((weak));
#endif

#define DM_BITSPERPEL        0x00040000u
#define DM_PELSWIDTH         0x00080000u
#define DM_PELSHEIGHT        0x00100000u
#define DM_DISPLAYFREQUENCY  0x00400000u

static void ensure_screen_known(void)
{
    if (!g_screen_known) {
        /* The shell can reach enumeration before native_activity gets a
         * surface; use the same 800x600 the old fixed window used. */
        g_screen_w = 800;
        g_screen_h = 600;
        g_screen_known = 1;
    }
}

static uint32_t display_mode_count_for_screen(void)
{
    uint32_t native = g_screen_h ? g_screen_h : 600u;
    if (native <= DISPLAY_MODE_MIN_HEIGHT) return 1u;
    uint32_t count = 1u + (native - DISPLAY_MODE_MIN_HEIGHT +
                           DISPLAY_MODE_HEIGHT_STEP - 1u) /
                              DISPLAY_MODE_HEIGHT_STEP;
    if (count > HLE_ANDROID_DISPLAY_MODE_MAX)
        count = HLE_ANDROID_DISPLAY_MODE_MAX;
    return count;
}

/* The full device mode table.  Kept separate from the public enumerator so a
 * half-resolution run can append the exact half extent when the step table
 * does not already contain it, without losing the table it was derived from. */
static int display_mode_full_for_index(uint32_t index, uint32_t *w,
                                       uint32_t *h)
{
    ensure_screen_known();
    uint32_t count = display_mode_count_for_screen();
    if (index >= count) return 0;
    uint32_t hh = DISPLAY_MODE_MIN_HEIGHT + index * DISPLAY_MODE_HEIGHT_STEP;
    /* The final entry is the native height even when it is not on the step
     * grid (for example 600 on an 800x600 shell window). */
    if (hh > g_screen_h || index + 1u == count) hh = g_screen_h;
    uint64_t ww = ((uint64_t)hh * (uint64_t)g_screen_w) /
                  (g_screen_h ? (uint64_t)g_screen_h : 1u);
    if (!ww) ww = 1;
    if (w) *w = (uint32_t)ww;
    if (h) *h = hh;
    return 1;
}

static int display_mode_full_has(uint32_t width, uint32_t height)
{
    uint32_t count = display_mode_count_for_screen();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w, h;
        if (display_mode_full_for_index(i, &w, &h) && w == width &&
            h == height)
            return 1;
    }
    return 0;
}

/* The half-resolution grid mode.  Nearest 2x is exact only when the guest
 * extent is exactly half the surface on both axes, so an even surface halves
 * directly: 2400x1080 -> 1200x540, 1600x900 -> 800x450.  That is better than
 * the 180-pixel table step, which would pick 640x360 for a 900-line screen and
 * leave a 2.5x compositor scale.  An odd surface has no exact half; the largest
 * table entry at or below half is used and the present plan sends it to the
 * compositor. */
static int half_display_mode(uint32_t *w, uint32_t *h)
{
    ensure_screen_known();
    if ((g_screen_w % 2u) == 0u && (g_screen_h % 2u) == 0u) {
        uint32_t hw = g_screen_w / 2u;
        uint32_t hh = g_screen_h / 2u;
        if (hh >= DISPLAY_MODE_MIN_HEIGHT) {
            if (w) *w = hw;
            if (h) *h = hh;
            return 1;
        }
    }

    uint32_t count = display_mode_count_for_screen();
    uint32_t target_h = g_screen_h / 2u;
    for (uint32_t i = count; i-- > 0u;) {
        uint32_t mw, mh;
        if (display_mode_full_for_index(i, &mw, &mh) && mh <= target_h) {
            if (w) *w = mw;
            if (h) *h = mh;
            return 1;
        }
    }
    return display_mode_full_for_index(count - 1u, w, h);
}

void hle_android_set_screen_size(uint32_t width, uint32_t height)
{
    if (!width || !height) return;
    int changed = !g_screen_known || width != g_screen_w || height != g_screen_h;
    g_screen_w = width;
    g_screen_h = height;
    g_screen_known = 1;
    if (changed) g_display_generation++;
    if (changed || !g_display_known) {
        uint32_t dw, dh;
        hle_android_default_display_mode(&dw, &dh);
        hle_android_select_display_mode(dw, dh);
    }
    SCALE_LOG("hle: screen=%ux%u gen=%u current=%ux%u half=%d changed=%d",
              g_screen_w, g_screen_h, g_display_generation, g_display_w,
              g_display_h, g_half_resolution, changed);
    RES_LOG("screen %ux%u gen=%u current=%ux%u", g_screen_w, g_screen_h,
            g_display_generation, g_display_w, g_display_h);
}

uint32_t hle_android_display_generation(void) { return g_display_generation; }

uint32_t hle_android_display_mode_count(void)
{
    ensure_screen_known();
    uint32_t full = display_mode_count_for_screen();
    if (!g_half_resolution) return full;
    uint32_t hw = 0, hh = 0;
    if (!half_display_mode(&hw, &hh)) return full;
    if (display_mode_full_has(hw, hh)) return full;
    return full < HLE_ANDROID_DISPLAY_MODE_MAX ? full + 1u : full;
}

uint32_t hle_android_display_refresh_rate(void) { return 60u; }

void hle_android_set_half_resolution(int enabled)
{
    SCALE_LOG("hle: half_resolution=%d screen=%ux%u known=%d presented=%d",
              enabled ? 1 : 0, g_screen_w, g_screen_h, g_screen_known,
              g_guest_presented);
    g_half_resolution = enabled ? 1 : 0;
    /* A new half-resolution launch starts a fresh contract.  Leaving the
     * previous session's "a frame was presented" bit set would let a stale
     * native restart mode win over the forced half before the first frame. */
    if (enabled) g_guest_presented = 0;
}

int hle_android_half_resolution(void) { return g_half_resolution; }

#if WC3_DEBUG && WC3_DEBUG_PERF
/* P0.1: frame-time histogram.  Present is the one frame boundary shared by
 * the device and swapchain paths, so the probe sits beside the existing
 * present counter.  Buckets are 0.1 ms; a pause longer than 1 s drops the
 * partial window, so a level load cannot stretch p99 or FPS.  One line every
 * 512 frames.  Release has neither the state nor the call (BV-5.1). */
#define HLE_PERF_BUCKETS 1000u
#define HLE_PERF_WINDOW  512u

static unsigned long long g_perf_last_ns;
static unsigned long long g_perf_window_ns;
static unsigned long long g_perf_hist[HLE_PERF_BUCKETS];
static unsigned long long g_perf_frames;

static unsigned long long perf_now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (unsigned long long)now.tv_sec * 1000000000ull +
           (unsigned long long)now.tv_nsec;
}

static unsigned perf_bucket(unsigned long long total, unsigned pct)
{
    unsigned long long want = (total * pct + 99ull) / 100ull;
    unsigned long long seen = 0ull;

    if (!want) want = 1ull;
    for (unsigned i = 0; i < HLE_PERF_BUCKETS; ++i) {
        seen += g_perf_hist[i];
        if (seen >= want) return i;
    }
    return HLE_PERF_BUCKETS - 1u;
}

static void perf_dump(unsigned long long now_ns)
{
    unsigned long long elapsed = now_ns - g_perf_window_ns;
    unsigned p50 = perf_bucket(g_perf_frames, 50);
    unsigned p95 = perf_bucket(g_perf_frames, 95);
    unsigned p99 = perf_bucket(g_perf_frames, 99);
    unsigned last = HLE_PERF_BUCKETS - 1u;

    while (last > 0 && g_perf_hist[last] == 0) --last;
    fprintf(stderr,
            "[perf] frames=%llu fps=%.2f p50=%.1f p95=%.1f p99=%.1f "
            "max=%.1f\n",
            g_perf_frames,
            elapsed ? (double)g_perf_frames * 1e9 / (double)elapsed : 0.0,
            (double)p50 * 0.1, (double)p95 * 0.1, (double)p99 * 0.1,
            (double)last * 0.1);

    memset(g_perf_hist, 0, sizeof g_perf_hist);
    g_perf_frames = 0;
    g_perf_window_ns = now_ns;
}

static void perf_note_present(void)
{
    unsigned long long now = perf_now_ns();

    if (g_perf_last_ns && now - g_perf_last_ns < 1000000000ull) {
        unsigned long long dt = now - g_perf_last_ns;
        unsigned idx = (unsigned)(dt / 100000ull);

        if (idx >= HLE_PERF_BUCKETS) idx = HLE_PERF_BUCKETS - 1u;
        if (g_perf_frames == 0) g_perf_window_ns = g_perf_last_ns;
        ++g_perf_hist[idx];
        if (++g_perf_frames >= HLE_PERF_WINDOW) perf_dump(now);
    } else {
        /* Pause: drop the partial window instead of counting the gap. */
        memset(g_perf_hist, 0, sizeof g_perf_hist);
        g_perf_frames = 0;
    }
    g_perf_last_ns = now;
}
#endif

void hle_android_note_present(void)
{
    g_guest_presented = 1;
#if WC3_DEBUG && WC3_DEBUG_PERF
    perf_note_present();
#endif
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++g_present_frames;
#endif
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    /* Sampling on the frame boundary is what makes the heap numbers
     * comparable with the frame counters the other CP probes print. */
    if ((++g_hp_frames & 255ull) == 0ull) hp_report();
#endif
}
int hle_android_guest_presented(void) { return g_guest_presented; }

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6: frames are the denominator of the direct-touch measurement, so the
 * counter lives where Present already reports (device and swapchain both call
 * hle_android_note_present).  Release has neither the counter nor the
 * accessor. */
unsigned long long wc3_present_frames(void) { return g_present_frames; }

void wc3_pump_counts(unsigned long long *get_calls,
                     unsigned long long *peek_calls)
{
    if (get_calls) *get_calls = g_pump_get_calls;
    if (peek_calls) *peek_calls = g_pump_peek_calls;
}
#endif

void hle_android_set_grid_disabled_callback(hle_android_grid_disabled_fn fn)
{
    g_grid_disabled_cb = fn;
}

/* User-visible escape hatch: the game's Video options won a resolution change.
 * Turn the half contract off before the new mode is applied; otherwise the
 * present pass would keep nearest-scaling the old half extent into the new
 * one.  retire() only unpublishes -- DXVK may still own a swap chain on the
 * retired reader -- and DXVK rebuilds its presenter on the real window at the
 * next Present.  The host hides the grid layer and persists the option off. */
static void hle_android_disable_half_resolution(uint32_t width, uint32_t height)
{
    if (!g_half_resolution) return;
    g_half_resolution = 0;
    wc3_present_target_set_half_grid(0);
    wc3_present_target_retire();
    SCALE_LOG("hle: half grid disabled at %ux%u; target retired", width, height);
    RES_LOG("half grid disabled at runtime; returning to system scaling");
    if (g_grid_disabled_cb) g_grid_disabled_cb(width, height);
}

int hle_android_display_mode(uint32_t index, uint32_t *width, uint32_t *height)
{
    ensure_screen_known();
    uint32_t full = display_mode_count_for_screen();
    if (!g_half_resolution)
        return display_mode_full_for_index(index, width, height);

    uint32_t hw = 0, hh = 0;
    if (!half_display_mode(&hw, &hh))
        return display_mode_full_for_index(index, width, height);
    if (display_mode_full_has(hw, hh))
        return display_mode_full_for_index(index, width, height);
    if (index == full && full < HLE_ANDROID_DISPLAY_MODE_MAX) {
        if (width) *width = hw;
        if (height) *height = hh;
        return 1;
    }
    return display_mode_full_for_index(index, width, height);
}

int hle_android_default_display_mode(uint32_t *width, uint32_t *height)
{
    if (g_half_resolution) return half_display_mode(width, height);
    uint32_t count = display_mode_count_for_screen();
    return display_mode_full_for_index(count - 1u, width, height);
}

int hle_android_current_display_mode(uint32_t *width, uint32_t *height)
{
    if (g_display_known) {
        if (width) *width = g_display_w;
        if (height) *height = g_display_h;
        return 1;
    }
    return hle_android_default_display_mode(width, height);
}

int hle_android_display_mode_supported(uint32_t width, uint32_t height)
{
    uint32_t count = hle_android_display_mode_count();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w, h;
        if (hle_android_display_mode(i, &w, &h) && w == width && h == height)
            return 1;
    }
    return 0;
}

int hle_android_select_display_mode(uint32_t width, uint32_t height)
{
    int index = -1;
    uint32_t count = hle_android_display_mode_count();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w, h;
        if (hle_android_display_mode(i, &w, &h) && w == width && h == height) {
            index = (int)i;
            break;
        }
    }
    int changed = !g_display_known || g_display_w != width ||
                  g_display_h != height || g_win_w != width || g_win_h != height;
    if (changed) g_display_generation++;
    g_display_w = width;
    g_display_h = height;
    g_display_known = 1;
    /* The guest-visible client rectangle follows the selected mode even when
     * the game never calls SetWindowPos (the Android window has no real frame).
     * With the present pass active this is also the extent DXVK's producer
     * surface follows, so DXVK's swap chain follows the mode and its blitter
     * copies the back buffer 1:1 instead of rescaling it.  Boot owns the first
     * target (app_boot resolves the launch override before DXVK starts), so
     * only runtime changes are applied here. */
    g_win_w = width;
    g_win_h = height;
    SCALE_LOG("hle: select %ux%u -> %ux%u index=%d changed=%d started=%d "
              "half=%d screen=%ux%u",
              width, height, g_display_w, g_display_h, index, changed,
              g_guest_started, g_half_resolution, g_screen_w, g_screen_h);
    if (g_guest_started)
        wc3_present_target_ensure(width, height, g_screen_w, g_screen_h);
    if (changed && g_guest_started && g_game_module_mapped) {
#if defined(__GNUC__)
        if (hle_widescreen127_client_size_changed)
            hle_widescreen127_client_size_changed();
#endif
    }
    if (index >= 0) {
        RES_LOG("select %ux%u -> mode %d (height %u/%u)", width, height, index,
                height, g_screen_h);
        return 1;
    }
    RES_LOG("select %ux%u -> not in device mode table", width, height);
    return 0;
}

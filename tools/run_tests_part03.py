from __future__ import annotations

def test_direct_touch_live_eaom() -> int:
    """T0: live Tree-of-War tap must not treat Attack as Cargo Hold.

    The 2026-12-01 post-install trace at t=115885535 has a controlled wisp
    selection and an `eaom` target.  The target's generic unit and descriptor
    validators answer 0; the cargo walker finds an ability with vtable
    6FADB5A4 (CAbilityAttack) and validator 6F4965D0, asks the capacity
    helper, gets raw=0/0/0, and the installed build orders on a short tap.
    The required behavior is LOW/SELECT/ORDER.  This gate is intentionally
    separate from the action-contract generator because it is a live
    user-visible failure, not a certified cargo row.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_eaom: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_eaom_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_eaom_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_eaom: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_eaom_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_eaom_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "cargo_facts.raw",
                  "WC3_DT_TARGET_REFUSE"):
        if token not in test_src:
            print(f"direct_touch_live_eaom: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_eaom_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_eaom_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_live_moonwell() -> int:
    """T0: live Moon Well tap must order the selected archer to the well.

    The 2026-12-01 post-install trace shows a controlled archer selection and
    a Moon Well target whose unit and descriptor validators both answer 0.
    The installed build observed LOW/SELECT/ORDER, but the user-visible
    contract is HIGH/ORDER/SELECT.  The Moon Well exposes the named Replenish
    wrapper 0x6F6261F0 on its +0x2FC slot; the policy honors that named
    evidence while the generic 0/0 shape alone remains a refusal.  This
    regression pins the live user-visible contract.
    """
    cc = gcc()
    if not cc:
        print("direct_touch_live_moonwell: unavailable "
              "(no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_live_moonwell_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_live_moonwell_fixture.h"
    if not fixture.is_file():
        print("direct_touch_live_moonwell: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" /
                "direct_touch_live_moonwell_test.c").read_text(
                    encoding="utf-8", errors="replace")
    for token in ("dt_live_moonwell_fixture.h",
                  "wc3_dt_target_verdict(",
                  "wc3_dt_gesture_decision(",
                  "unit_answer",
                  "descriptor_answer",
                  "ACCEPT_EXECUTION"):
        if token not in test_src:
            print(f"direct_touch_live_moonwell: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_live_moonwell_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_live_moonwell_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_direct_touch_action_contract() -> int:
    """T0: tap/long-tap table plus trace-hashed device scenarios."""
    cc = gcc()
    if not cc:
        print("direct_touch_action_contract: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    generator = ROOT / "tools" / "dt_action_fixture.py"
    rc = run([sys.executable, str(generator)])
    if rc != 0:
        return rc
    fixture = BUILD / "dt_action_fixture.h"
    if not fixture.is_file():
        print("direct_touch_action_contract: fixture was not generated",
              file=sys.stderr)
        return 1
    test_src = (ROOT / "tests" / "direct_touch_action_contract_test.c"
                ).read_text(encoding="utf-8", errors="replace")
    for token in ("dt_action_fixture.h", "wc3_dt_cargo_answer_from_facts(",
                  "wc3_dt_cargo_capacity_state(",
                  "wc3_dt_action_for_gesture", "action_fn(",
                  "kDtActionScenarios", "test_action_table(",
                  "test_identifiability(", "BLOCKED"):
        if token not in test_src:
            print(f"direct_touch_action_contract: test lost {token}",
                  file=sys.stderr)
            return 1
    exe = BUILD / "direct_touch_action_contract_test.exe"
    rc = run([
        cc,
        "-std=gnu11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "hle" / "android"),
        "-I" + str(BUILD),
        str(ROOT / "tests" / "direct_touch_action_contract_test.c"),
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_input_adapter() -> int:
    """T0: the input adapter ticks on a batch/fault or a due deadline only."""
    cc = gcc()
    if not cc:
        print("input_adapter: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    exe = BUILD / "input_adapter_test.exe"
    controls = ROOT / "runtime" / "platform" / "android" / "controls"
    rc = run([
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(controls),
        "-I" + str(ROOT / "runtime" / "ipc"),
        "-I" + str(ROOT / "third_party" / "winlator-input"),
        str(controls / "input_ring.c"),
        str(controls / "input_adapter.c"),
        str(ROOT / "tests" / "input_adapter_test.c"),
        "-lpthread",
        "-o",
        str(exe),
    ])
    if rc != 0:
        return rc
    return run([str(exe)])


def test_overlay() -> int:
    """T0: cached overlay compositor has no software-rasteriser fallback."""
    cc = gcc()
    if not cc:
        print("overlay: unavailable (no host C compiler)")
        return 2
    BUILD.mkdir(parents=True, exist_ok=True)
    common = [
        cc,
        "-std=c11",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I" + str(ROOT / "runtime" / "platform" / "android" / "controls"),
        str(ROOT / "runtime" / "platform" / "android" / "controls" / "overlay.c"),
        str(ROOT / "tests" / "overlay_test.c"),
    ]
    for name, debug in (("overlay_test_debug.exe", 1),
                        ("overlay_test_release.exe", 0)):
        exe = BUILD / name
        rc = run([*common, f"-DWC3_DEBUG={debug}", "-o", str(exe)])
        if rc != 0:
            return rc
        rc = run([str(exe)])
        if rc != 0:
            return rc
    return 0


def test_native_press_barrier() -> int:
    """T0: Native Input Gateway is the only way touch code can press a button.

    The gateway has no synchronous press path and no per-call-site DOWN
    defer: a normal press is published from the idle GetCursorPos pass, behind
    the dispatched move.  The one policy bit is the modal fallback for a
    late-resolved native UI release; a field selection must keep it off and
    wait for the idle pass.  The camera triplet keeps its own LEFT UP
    cleanup; a normal press does not.  Direct touch has no raw button-posting
    API at all.  A future fast path or menu-only special case would
    reintroduce the whole "first tap after the panel is idle" class, so that
    shape is part of the contract.
    """
    def strip_comments(text: str) -> str:
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        return re.sub(r"//[^\n]*", "", text)

    dt = strip_comments(read_dt_executor())
    # The host-test hook is compiled only with WC3_DT_TEST_HOOKS.  Keep the
    # production audit on the shipping path so the hook is not mistaken for a
    # second smart-decision entry point.
    dt = re.sub(r"#ifdef WC3_DT_TEST_HOOKS.*?#endif", "", dt, flags=re.S)
    smart_hdr = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_smart_order.h")
        .read_text(encoding="utf-8", errors="replace"))
    ha = strip_comments(read_hle_android())
    hdr = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "hle_android.h")
        .read_text(encoding="utf-8", errors="replace"))
    bridge = strip_comments(
        (ROOT / "runtime" / "hle" / "hle_bridge.c")
        .read_text(encoding="utf-8", errors="replace"))
    gateway_hdr = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "native_input_gateway.h")
        .read_text(encoding="utf-8", errors="replace"))
    private_hdr = (ROOT / "runtime" / "hle" / "android"
                   / "hle_android_mouse_private.h")

    forbidden = (
        "hle_android_mouse_button_ex",
        "hle_android_mouse_button_down_force",
        "hle_android_mouse_button(",
        "hle_android_mouse_move_defer_down",
        "u_msg_post",
    )
    errors: list[str] = []
    for token in forbidden:
        if token in dt:
            errors.append(f"direct-touch core posts a button directly: {token}")
    for token in ("hle_android_mouse_button_ex",
                  "hle_android_mouse_button_down_force",
                  "hle_android_mouse_move_defer_down"):
        if token in hdr:
            errors.append(f"hle_android.h exposes a bypass: {token}")
    for token in ("g_pending_action", "pending_arm_locked(&g_pending_action",
                  "hle_android_mouse_press",
                  "hle_android_guest_mouse_button"):
        if token not in ha:
            errors.append(f"hle_android.c lost gateway primitive: {token}")
    # The architecture has no synchronous press path and no menu/HUD-only
    # special case.  A future "fast path" or a second pending slot would
    # reintroduce the whole class.
    for token in ("g_hot_control_dirty", "g_pending_down", "g_pending_press",
                  "g_pending_camera", "g_native_synthetic",
                  "dt_native_ui_pointer", "dt_native_pointer_impl",
                  "defer_down)"):
        if token in dt or token in ha:
            errors.append(f"gateway bypass reintroduced: {token}")
    if "hle_android_guest_mouse_button" not in bridge:
        errors.append("hle_bridge.c must use the legacy-only button boundary")
    # Compile-time boundary: raw mouse posting is not visible through the
    # public header or the gateway; it lives only in the private header.
    if not private_hdr.is_file():
        errors.append("hle_android_mouse_private.h is missing")
    if "native_input_gateway.h" not in hdr:
        errors.append("hle_android.h must expose only the gateway")
    for token in ("hle_android_mouse_move_delta", "hle_android_mouse_button(",
                  "hle_android_guest_mouse_button", "hle_android_mouse_wheel"):
        if token in hdr or token in gateway_hdr:
            errors.append(f"raw mouse API leaked into public surface: {token}")
    for token in ("hle_android_mouse_press", "hle_android_mouse_press_replay",
                  "hle_android_mouse_move", "hle_android_mouse_button_up_force"):
        if token not in gateway_hdr:
            errors.append(f"gateway header lost primitive: {token}")
    if "hle_android_mouse_private.h" in dt:
        errors.append("direct touch must not include the raw mouse header")
    # A late-deferred field release is an ordinary native UI click unless a
    # live target mode selects the validated replay.  Both names must stay in
    # the source: removing the deferred path reintroduces the pause-menu
    # stale-hot-control bug, and removing the classifier makes every native
    # release a replay again.
    for token in ("dt_native_press_deferred",
                  "wc3_dt_native_release_replay",
                  "dt_pause_menu_active"):
        if token not in dt:
            errors.append(f"late native release bypasses the idle gateway: "
                          f"{token} missing")
    # A touch-originated world selection is not a modal replay.  The
    # select-unit action must arm the idle gateway in the single executor;
    # the synchronous replay is reserved for target/placement confirmation.
    tap_block = dt.split("static void dt_tap(", 1)
    tap_block = tap_block[1].split("\n}\n", 1)[0] if len(tap_block) == 2 else ""
    if "case WC3_DT_ACTION_NATIVE_LEFT:" not in tap_block:
        errors.append("select-unit action case missing")
    elif 'dt_trace("tap-select-unit-native"' not in tap_block:
        errors.append("select-unit action lost its tap trace")
    if "dt_native_left_click" in tap_block:
        errors.append("select-unit tap uses the modal replay")
    exec_fn = dt.split("static DtOrderResult dt_execute_tap_plan(", 1)
    if len(exec_fn) != 2:
        errors.append("tap plan executor missing")
    else:
        block = exec_fn[1].split("\n}\n", 1)[0]
        if "case WC3_DT_ACTION_NATIVE_LEFT:" not in block:
            errors.append("executor lost native-left action")
        if "dt_native_press_deferred(ev, 0)" not in block:
            errors.append("native-left action bypasses the idle gateway")
    # The message-pump fallback is only for a late native UI release whose
    # modal loop may stop polling GetCursorPos.  A field release must not use
    # it: the first world tap would be hit-tested against stale hot control.
    native_case = dt.split("case WC3_DT_FIELD_RELEASE_NATIVE:", 1)
    if len(native_case) != 2:
        errors.append("native field release case missing")
    else:
        block = native_case[1].split("case ", 1)[0]
        if "dt_native_press_deferred(ev, 1)" not in block:
            errors.append("late native release lost its modal fallback")
    if "g_native_up_modal &&" not in dt:
        errors.append("native-up fallback is not gated by the modal policy")
    # A long tap no longer falls back to a release-point click: one
    # NATIVE_LEFT arm in dt_execute_tap_plan is the only field press.  The
    # single ev=1 call belongs to the late native UI release.
    if dt.count("dt_native_press_deferred(ev, 0)") != 1:
        errors.append("field deferred press is not owned by the executor")
    if dt.count("dt_native_press_deferred(ev, 1)") != 1:
        errors.append("modal fallback used outside the native UI release")
    # Pause entry must be detected before the deferred-press branch returns;
    # otherwise an armed field DOWN keeps the service in that branch and the
    # menu entry edge is never observed.
    service = dt.split("void wc3_hle_direct_touch_service", 1)
    if len(service) != 2:
        errors.append("direct-touch service entry missing")
    else:
        body = service[1]
        sync_pos = body.find("dt_pause_menu_sync()")
        pending_pos = body.find("if (g_native_up_pending)")
        if (sync_pos < 0 or pending_pos < 0 or sync_pos > pending_pos):
            errors.append("pause entry is detected after the deferred-press return")
    enter = dt.split("static void dt_pause_menu_enter_state", 1)
    if len(enter) != 2:
        errors.append("pause entry teardown missing")
    else:
        block = enter[1].split("static int dt_pause_menu_sync", 1)[0]
        # Phase 1 moved the teardown into the named DT_RESET_PAUSE policy.
        # Accept either the direct clear or the policy call, but require the
        # policy itself to own the armed-press clear.
        reset_owns_press = False
        pause = dt.split("case DT_RESET_PAUSE:", 1)
        if len(pause) == 2:
            pause_block = pause[1].split("case DT_RESET_STALE:", 1)[0]
            reset_owns_press = ("dt_state_reset(DT_RESET_PAUSE" in block and
                                "g_native_up_pending" in pause_block)
        if "g_native_up_pending" not in block and not reset_owns_press:
            errors.append("pause entry does not clear an armed field press")
    # Deferred field clicks are cancelled by a monotonic input epoch, not by a
    # timeout.  The timeout constants were the crutch: a slow load or a paused
    # guest could expire the click, and a long timeout could confirm a stale
    # target.  The epoch advances in the same queue lock as the new input.
    for token in ("DT_FIELD_CLICK_TIMEOUT_MS", "DT_FIELD_NATIVE_CLICK_TIMEOUT_MS",
                  "g_field_click_ms"):
        if token in dt:
            errors.append(f"field click still uses a timeout: {token}")
    for token in ("g_field_click_input_epoch", "hle_android_input_epoch()",
                  "hle_android_mouse_click_if_epoch("):
        if token not in dt:
            errors.append(f"field click lost its epoch cancellation: {token}")
    if "hle_android_mouse_click_if_epoch" not in gateway_hdr:
        errors.append("gateway header lost the epoch-checked click")
    click_fn = ha.split("int hle_android_mouse_click_if_epoch", 1)
    if len(click_fn) != 2:
        errors.append("hle_android.c lost hle_android_mouse_click_if_epoch")
    else:
        block = click_fn[1].split("\n}\n", 1)[0]
        lock = block.find("pthread_mutex_lock(&g_uq_lock)")
        check = block.find("g_input_epoch")
        down = block.find("u_msg_push_locked(")
        unlock = block.rfind("pthread_mutex_unlock(&g_uq_lock)")
        if min(lock, check, down, unlock) < 0 or not (lock < check < down < unlock):
            errors.append(
                "epoch check and click are not in one queue critical section")
    # A key or button input advances the epoch in the same critical section as
    # its queue push.  A plain u_msg_post here would leave the click race open.
    if "u_msg_post_input(" not in ha:
        errors.append("hle_android.c lost the epoch-advancing input post")
    key_fn = ha.split("static void key_event_post", 1)
    if (len(key_fn) != 2 or
            "u_msg_post_input(" not in key_fn[1].split("\n}\n", 1)[0]):
        errors.append(
            "key events do not advance the input epoch under the queue lock")
    user_key_fn = ha.split("void hle_android_key_event(int vk, int down)", 1)
    if (len(user_key_fn) != 2 or
            "key_event_post(vk, down, 1)" not in
            user_key_fn[1].split("\n}\n", 1)[0]):
        errors.append("user key events bypass the epoch-advancing path")
    btn_fn = ha.split("static void mouse_button_ex", 1)
    if (len(btn_fn) != 2 or
            "u_msg_post_input(" not in btn_fn[1].split("\n}\n", 1)[0]):
        errors.append(
            "mouse buttons do not advance the input epoch under the queue lock")
    if "hle_android_input_epoch_bump" not in dt:
        errors.append("direct-touch enqueue does not advance the input epoch")
    # Read-only gateway state queries are lock-free snapshots.  The applied
    # input barrier asks pending_ready() at every event boundary; taking
    # g_pending_lock there serialized the guest path behind pending-sequence
    # updates.  Every mutation of kind/move_ready must publish the atomic
    # flags once, after the state is final (never an intermediate clear+arm).
    for fn_name, flag in (
            ("static int pending_active(void)", "PENDING_FLAG_ACTIVE"),
            ("static int pending_ready(void)", "PENDING_FLAG_READY"),
            ("int hle_android_mouse_press_pending(void)",
             "PENDING_FLAG_PRESS")):
        fn = ha.split(fn_name, 1)
        if len(fn) != 2:
            errors.append(f"gateway read-only query missing: {fn_name}")
            continue
        body = fn[1].split("\n}\n", 1)[0]
        if "pthread_mutex_lock" in body:
            errors.append(f"gateway read-only query takes pending lock: {fn_name}")
        if ("__atomic_load_n(&g_pending_flags" not in body or
                flag not in body):
            errors.append(f"gateway query is not a lock-free flag read: {fn_name}")
    for fn_name, call in (
            ("static int pending_cancel_locked(",
             "pending_publish_flags_locked(a)"),
            ("static void pending_arm_locked(",
             "pending_publish_flags_locked(a)"),
            ("static int pending_take_locked(",
             "pending_publish_flags_locked(a)"),
            ("static void pending_note_move_post(",
             "pending_publish_flags_locked(&g_pending_action)")):
        fn = ha.split(fn_name, 1)
        if len(fn) != 2:
            errors.append(f"gateway state transition missing: {fn_name}")
        elif call not in fn[1].split("\n}\n", 1)[0]:
            errors.append(
                f"gateway state transition does not publish flags: {fn_name}")
    cursor_fn = ha.split("static void u_get_cursor_pos(", 1)
    if len(cursor_fn) != 2 or "pending_publish_flags_locked(&g_pending_action)" not in (
            cursor_fn[1].split("\n}\n", 1)[0]):
        errors.append("idle cursor pass does not publish the ready flag")
    # Clearing the raw fields must not publish by itself: replacement is one
    # transition, so lock-free readers never see a transient inactive state.
    clear_fn = ha.split("static void pending_clear_locked(", 1)
    if len(clear_fn) != 2 or "pending_publish_flags_locked" in (
            clear_fn[1].split("\n}\n", 1)[0]):
        errors.append("pending_clear_locked publishes an intermediate state")
    press_fn = ha.split("void hle_android_mouse_press(float", 1)
    if len(press_fn) != 2:
        errors.append("universal native press missing")
    else:
        press_body = press_fn[1].split("\n}\n", 1)[0]
        if "pending_arm_locked(&g_pending_action" not in press_body:
            errors.append("universal native press does not arm the sequence")
        if "pending_cancel_locked(" in press_body:
            errors.append("native press publishes two states during replacement")
    # Attack-move is a direct native point order.  The old synthetic A plus
    # deferred click must not survive: it depended on target mode appearing on
    # a later guest update.  Pin the seven-argument wrapper and the live
    # selection guard here.
    if "hle_android_key_event_synthetic(0x41" in dt:
        errors.append("attack-move still synthesizes the A key")
    for forbidden in ("dt_field_attack_move_click_queue_at",
                      "g_field_click_attack_move",
                      "field-attack-move-click",
                      "field-attack-move-superseded"):
        if forbidden in dt:
            errors.append(
                f"attack-move deferred-click path still present: {forbidden}")
    order_fn = dt.split("DtOrderResult dt_execute_plan(", 1)
    if len(order_fn) != 2:
        errors.append("shared plan executor missing")
    else:
        block = order_fn[1].split("\n}\n", 1)[0]
        # The plan already carries the resolved target class.  Execution must
        # dispatch on it rather than pick again, and each class must keep its
        # one native leg.
        unit_case = block.find("case WC3_DT_CACHED_UNIT:")
        ghost_case = block.find("case WC3_DT_CACHED_GHOST:")
        terrain_case = block.find("case WC3_DT_CACHED_TERRAIN:")
        nonunit_case = block.find("case WC3_DT_CACHED_NONUNIT_POINT:")
        fallback = block.find("dt_native_right_fallback(c, ctx, &at)")
        if (min(unit_case, ghost_case, terrain_case, nonunit_case,
                fallback) < 0 or
                not (unit_case < ghost_case < terrain_case <
                     nonunit_case < fallback)):
            errors.append("plan executor target routes are missing or out "
                          "of order")
        for token in (
                "dt_cached_unit_order(c, ctx, target, target->unit, 0u)",
                "dt_execute_terrain_smart(c, ctx, plan, release,",
                "if (target->kind != WC3_DT_CACHED_TERRAIN &&",
                "target->kind != WC3_DT_CACHED_NO_HIT"):
            if token not in block:
                errors.append(f"plan executor lost target leg: {token}")
        terrain = dt.split(
            "static DtOrderResult dt_execute_terrain_smart(", 1)
        if len(terrain) != 2:
            errors.append("terrain smart-order helper missing")
        else:
            helper_block = terrain[1].split("\n}\n", 1)[0]
            for token in ("dt_order_ground(",
                          "dt_native_right_fallback("):
                if token not in helper_block:
                    errors.append(
                        f"terrain smart-order helper lost target leg: {token}")
            if ("dt_order_ground(c, ctx, plan->target.wx, "
                    "plan->target.wy)") not in helper_block:
                errors.append(
                    "terrain smart-order helper lost the plan target")
        attack = block.split("case WC3_DT_ACTION_ATTACK_MOVE:", 1)
        if len(attack) != 2:
            errors.append("attack-move executor branch missing")
        else:
            attack_block = attack[1].split(
                "case WC3_DT_ACTION_NATIVE_RIGHT:", 1)[0]
            plan_guard = attack_block.find(
                "if (!dt_plan_allowed(c, ctx, plan))")
            selection_guard = attack_block.find(
                "if (!dt_attack_selection_allowed(c, ctx, &primary))")
            direct = attack_block.find(
                "dt_order_attack_point(c, ctx, target->wx, target->wy)")
            marker = attack_block.find(
                "dt_order_attack_marker(c, ctx, target->wx, target->wy)")
            feedback = attack_block.find(
                "dt_order_attack_feedback(c, primary)")
            if min(plan_guard, selection_guard, direct, marker,
                   feedback) < 0 or not (
                    plan_guard < selection_guard < direct < marker <
                    feedback):
                errors.append(
                    "attack-move guard/order/marker/feedback order is wrong")
            if "return DT_ORDER_ATTACK_MOVE;" not in attack_block:
                errors.append("attack-move executor lost its result")
            for forbidden in ("hle_android_key_event_synthetic(",
                              "hle_android_input_epoch()",
                              "dt_field_target_click_queue",
                              "dt_native_right_click("):
                if forbidden in attack_block:
                    errors.append(
                        f"attack-move still uses a synthetic/deferred path: "
                        f"{forbidden}")
        for forbidden in ("dt_pick_at_prepare(", "dt_pick_at_execute(",
                          "dt_smart_order_at(", "dt_resolve_target_at("):
            if forbidden in block:
                errors.append(f"plan executor re-picks target: {forbidden}")

    attack_helper = dt.split("static void dt_order_attack_point(", 1)
    if len(attack_helper) != 2:
        errors.append("direct attack point-order helper missing")
    else:
        helper_block = attack_helper[1].split("\n}\n", 1)[0]
        for token in ("DT_ORDER_ATTACK", "DT_POINT_TARGET",
                      "DT_FN_POINT_ORDER", "args[7]",
                      "DT_FN_POINT_ORDER, 7, args"):
            if token not in helper_block:
                errors.append(
                    f"direct attack point-order helper missing: {token}")
        if "0xD000F" in helper_block or "0x6F3CBD70" in helper_block:
            errors.append(
                "direct attack point-order helper duplicates its constants")
    attack_guard = dt.split("static int dt_attack_selection_allowed(", 1)
    if len(attack_guard) != 2:
        errors.append("attack selection guard missing")
    else:
        guard_block = attack_guard[1].split("\n}\n", 1)[0]
        for token in ("dt_selection(c, ctx)", "dt_selection_nonempty(",
                      "DT_FN_SELECTION_PRIMARY_UNIT", "dt_unit_authority(",
                      "authority.can_order"):
            if token not in guard_block:
                errors.append(f"attack selection guard missing: {token}")
    # The tap must ask the game's smart-order query before the single
    # field-tap decision point, not classify the target from a rawcode
    # exception list.  The rawcode helper must be gone from both the
    # executor and the pure header.
    tap_fn = dt.split("static void dt_tap(", 1)
    if len(tap_fn) != 2:
        errors.append("tap executor missing")
    else:
        block = tap_fn[1].split("\n}\n", 1)[0]
        resolve = block.find("dt_resolve_target_at(")
        classify = block.find("dt_decide_target(")
        action = block.find("decision.tap_action")
        plan = block.find("dt_action_plan_from_resolution(")
        execute = block.find("dt_execute_tap_plan(")
        if (min(resolve, classify, action, plan, execute) < 0 or
                not (resolve < classify < action < plan < execute)):
            errors.append("tap executor bypasses the smart-order classifier")
        if "dt_smart_order_at(" in block:
            errors.append("tap executor bypasses the plan executor")
        if ("dt_pick_at_prepare(" in block or
                "dt_pick_at_execute(" in block):
            errors.append("tap executor re-picks the resolved target")
        if ("dt_smart_decide(" in block or
                "dt_native_target_accepts(" in block):
            errors.append("tap executor bypasses the one smart-decision point")
        if "dt_field_target_from_kind(" not in block:
            errors.append("tap executor bypasses the target-kind mapping")
        if "switch (target.kind)" in block:
            errors.append("tap executor duplicates the target-kind mapping")
        if "dt_validate_unit(" in block or "dt_unit_controlled(" in block:
            errors.append("tap executor bypasses the target resolver")
    if "wc3_dt_unit_type_tap_order" in dt:
        errors.append("rawcode tap-order exception still present")

    # The control must not classify the target or enumerate abilities.
    # The game's own query is the only resolver; these legacy probes must
    # stay deleted.
    for token in ("dt_unit_ability_flags(", "dt_smart_source_facts(",
                  "dt_smart_target_facts(", "dt_collect_smart_sources(",
                  "wc3_dt_smart_unit_class(", "manual_low",
                  "transport", "DT_VT_ABILITY_", "DT_ABILITY_"):
        if token in dt:
            errors.append(
                f"legacy target/ability classifier still present: {token}")
    # RALLY_TO_GOLD_MINE is the documented narrow exception: it runs only
    # after the Town Hall source gate and asks the game's own ability
    # classifier.  Remove those known symbols before the blanket scan so any
    # other gold-mine target classifier still fails the gate.
    gold_mine = dt
    for allowed in ("dt_unit_has_gold_mine",
                    "wc3_dt_rally_to_gold_mine_source_ok",
                    "wc3_dt_rally_to_gold_mine_intent",
                    "target.gold_mine", "target_gold_mine",
                    "gold_mine=%d"):
        gold_mine = gold_mine.replace(allowed, "")
    if "gold_mine" in gold_mine:
        errors.append(
            "legacy target/ability classifier still present: gold_mine")

    # Smart probes, target evidence, the one decision point and the long-tap
    # cache are audited by direct_touch_wiring.  Keeping a second rev2 copy
    # here made two gates disagree; this gate stays on the input barrier and
    # grid/selection ownership.

    # A selected neutral unit is not an order source, even though the broad
    # native 0x6F66EC60 predicate accepted it in the 2026-11-27 device log.
    # The selection gate must read the primary owner and apply the pure
    # owner/neutrality rule before any tap can take the order leg.
    selection_fn = dt.split("int dt_selection_snapshot(", 1)
    if len(selection_fn) != 2:
        errors.append("selection controllability gate missing")
    else:
        block = selection_fn[1].split("\n}\n", 1)[0]
        authority = block.find("dt_unit_authority(c, primary, &authority)")
        gate = block.find("out->controlled = authority.can_order;")
        if authority < 0 or gate < 0 or authority > gate:
            errors.append("selection controllability bypasses unit authority")
    # The target path must not use the owner gate.  A neutral gold mine is a
    # valid order recipient: tap orders, long tap selects.  The selection
    # source keeps can_order; the target helper uses the native predicate
    # only.
    unit_fn = dt.split("static int dt_unit_controlled(", 1)
    if len(unit_fn) != 2:
        errors.append("target controllability helper missing")
    else:
        block = unit_fn[1].split("\n}\n", 1)[0]
        if "dt_unit_native_controllable(c, unit)" not in block:
            errors.append("target controllability bypasses the native predicate")
        if ("dt_unit_authority" in block or "can_order" in block or
                "0x58u" in block):
            errors.append("target controllability still uses the owner gate")
    native_fn = dt.split("static int dt_unit_native_controllable(", 1)
    if len(native_fn) != 2:
        errors.append("native target controllability helper missing")
    else:
        block = native_fn[1].split("\n}\n", 1)[0]
        if "DT_FN_UNIT_CONTROLLABLE" not in block:
            errors.append("native target controllability lost 0x6F66EC60")
        if "0x58u" in block or "can_order" in block:
            errors.append("native target controllability reads the owner slot")
    authority_fn = dt.split("static int dt_unit_authority(", 1)
    if len(authority_fn) != 2:
        errors.append("unit authority helper missing")
    else:
        block = authority_fn[1].split("\n}\n", 1)[0]
        owner = block.find("wc3_rd16g(unit + 0x58u)")
        gate = block.find("wc3_dt_selection_can_order(")
        if owner < 0 or gate < 0 or owner > gate:
            errors.append("unit authority ignores neutral owner")
    # The selected-unit grid's buttons use the +0x90 visible flag, not the
    # CFrame +0x54 flag that dt_console_rect_snapshot() checks.  Reading the
    # rect through the snapshot helper silently rejected every cell, so keep
    # the direct rect read and the grid gate/tap rules wired.
    grid_fn = dt.split("static uint32_t dt_grid_button_at", 1)
    if len(grid_fn) != 2:
        errors.append("selected-unit grid hit test missing")
    else:
        block = grid_fn[1].split("\n}\n", 1)[0]
        if "DT_GRID_BUTTON_VISIBLE" not in block:
            errors.append("grid hit test lost the +0x90 visibility check")
        if ("dt_console_rect_read_known(button" not in block or
                "dt_console_rect_read(button" in block):
            errors.append("grid hit test repeats the button range guard")
    for token in ("dt_grid_snapshot(", "wc3_hle_direct_touch_grid_rect",
                  "wc3_dt_grid_release_select("):
        if token not in dt:
            errors.append(f"selected-unit grid tap/gate rule missing: {token}")

    if errors:
        for line in errors:
            print(f"native-press-barrier: {line}", file=sys.stderr)
        return 1
    print("native-press-barrier: single press entry point, no touch-side bypass")
    return 0


def test_direct_touch_wiring() -> int:
    """T0: guest-executor wiring for reset, grid, field, long tap and portrait.

    The pure rules are covered by direct_touch_test.  This gate keeps the
    guest call order that the pure tests cannot see: reset policies must keep
    their exact composition/order, a grid gesture must keep DOWN/MOVE/UP
    ownership, a tap/long tap must resolve their target once and execute the
    resulting plan without a second pick, and portrait follow must take the
    holder published at [portrait+0x238] rather than rebuilding it.
    """
    def strip_comments(text: str) -> str:
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        return re.sub(r"//[^\n]*", "", text)

    dt = strip_comments(read_dt_executor())
    host = strip_comments(
        (ROOT / "runtime" / "platform" / "android" / "controls"
         / "direct_touch.c").read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    controls = strip_comments(
        (ROOT / "runtime" / "platform" / "android" / "controls"
         / "controls.c").read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    intent = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_intent.h")
        .read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    # The smart-order policy now lives in its own pure header; both headers
    # are the same logical rule for the wiring audit.
    intent += "\n" + strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_smart_order.h")
        .read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    camera_math = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_camera_math.h")
        .read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    errors: list[str] = []

    # Camera target math is pure: it may not reach into guest memory or the
    # dispatcher.  The state machine that owns those calls stays in the core.
    if re.search(r"\b0x6[0-9A-Fa-f]{7}\b", camera_math):
        errors.append("pure camera math contains a guest address")
    for token in ("wc3_rd32g(", "wc3_wr32g(", "dt_call_thiscall("):
        if token in camera_math:
            errors.append(
                f"pure camera math depends on guest state: {token}")

    # The rev3 pure rule exposes one selection verdict, one target verdict and
    # one gesture decision.  It must not grow a second tap/long-tap policy or
    # a target-side classifier.
    for token in ("wc3_dt_native_smart_is_low", "wc3_dt_low_order_is_low",
                  "wc3_dt_concrete_move_authoritative",
                  "wc3_dt_concrete_low",
                  "wc3_dt_smart_needs_concrete",
                  "wc3_dt_selection_verdict", "wc3_dt_target_verdict",
                  "wc3_dt_gesture_decision",
                  "WC3_DT_TARGET_ACCEPT_CAPABILITY",
                  "WC3_DT_TARGET_ACCEPT_EXECUTION",
                  "WC3_DT_PRIORITY_NONE", "WC3_DT_PRIORITY_FALLBACK",
                  "WC3_DT_ACTION_SMART_ORDER", "WC3_DT_ACTION_ATTACK_MOVE"):
        if token not in intent:
            errors.append(f"smart-order pure rule missing: {token}")
    if "wc3_dt_tap_action" in intent:
        errors.append("gesture-specific tap override still in the pure header")
    for token in ("wc3_dt_smart_is_target_action", "WC3_DT_SMART_TARGET_ACTION",
                  "wc3_dt_smart_unit_class", "Wc3DtSmartTargetFacts",
                  "Wc3DtSmartSourceFacts",
                  "manual_low", "Wc3DtTapIntent", "Wc3DtSmartPriority",
                  "WC3_DT_ACTION_CLEAR",
                  "wc3_dt_ambiguous_result_is_move",
                  "wc3_dt_selection_verdict_with_target",
                  "target_repairable", "target_damage_known",
                  "target_damaged"):
        if token in intent:
            errors.append(
                f"rejected target classifier or legacy API still in the pure "
                f"header: {token}")
    # The pure header keeps one documented gold-mine exception: the native
    # target fact and the two source/target functions.  Any other classifier
    # spelling still fails the gate.
    gold_mine = intent
    for allowed in ("int gold_mine;",
                    "wc3_dt_rally_to_gold_mine_source_ok",
                    "wc3_dt_rally_to_gold_mine_intent",
                    "target_gold_mine"):
        gold_mine = gold_mine.replace(allowed, "")
    if "gold_mine" in gold_mine:
        errors.append(
            "rejected target classifier or legacy API still in the pure "
            "header: gold_mine")
    if "wc3_dt_unit_type_tap_order" in intent:
        errors.append("rawcode tap-order exception still in the pure header")
    # 0x6F370DA0 maps only 3..0xDB; codes 1 and 2 are no-ability fallbacks
    # and must stay low even when the 0xDC flag is set.
    if "static inline int wc3_dt_native_smart_is_low(" in intent:
        body = intent.split("static inline int wc3_dt_native_smart_is_low(",
                            1)[1].split("}\n", 1)[0]
        if "result < 3u" not in body:
            errors.append("smart branch predicate drops the 1/2 fallback codes")

    def function_body(marker: str) -> str:
        # The split headers carry forward declarations; scan to the definition
        # so a declaration does not truncate the body at the next function.
        pos = 0
        while True:
            start = dt.find(marker, pos)
            if start < 0:
                return ""
            semi = dt.find(";", start)
            brace = dt.find("{", start)
            if brace >= 0 and (semi < 0 or brace < semi):
                end = dt.find("\n}\n", brace)
                return dt[start:end] if end >= 0 else ""
            pos = start + 1

    def require_order(block: str, tokens: tuple[str, ...], label: str) -> None:
        pos = -1
        for token in tokens:
            found = block.find(token, pos + 1)
            if found < 0:
                errors.append(f"{label}: missing {token}")
            else:
                pos = found

    # Phase 1 reset policies.  FULL drops every game-owned gesture, PAUSE
    # keeps the context but cancels an armed press/follow, STALE touches only
    # native owners.  The order is part of the behavior.
    reset = function_body("static void dt_state_reset(")
    if not reset:
        errors.append("dt_state_reset definition missing")
    else:
        full = reset.split("case DT_RESET_FULL:", 1)
        pause = reset.split("case DT_RESET_PAUSE:", 1)
        stale = reset.split("case DT_RESET_STALE:", 1)
        if len(full) != 2 or len(pause) != 2 or len(stale) != 2:
            errors.append("reset policy case missing")
        else:
            require_order(
                full[1].split("case DT_RESET_PAUSE:", 1)[0],
                ("dt_scratch_invalidate", "dt_grid_reset", "dt_hero_reset",
                 "dt_inventory_reset", "dt_command_reset",
                 "dt_command_target_reset", "dt_field_reset",
                 "dt_camera_pan_reset", "dt_field_click_reset",
                 "dt_native_release", "dt_portrait_release",
                 "wc3_direct_touch_clear"),
                "reset FULL")
            require_order(
                pause[1].split("case DT_RESET_STALE:", 1)[0],
                ("dt_grid_reset", "dt_hero_reset", "dt_inventory_reset",
                 "dt_command_reset", "dt_command_target_reset",
                 "dt_field_reset", "dt_camera_pan_reset",
                 "dt_minimap_native_pause",
                 "g_native_up_pending", "dt_native_abort",
                 "g_field_defer_active", "dt_field_click_reset",
                 "dt_beacon_cancel", "dt_portrait_request_release_if_active"),
                "reset PAUSE")
            require_order(
                stale[1],
                ("dt_grid_reset", "dt_hero_reset", "dt_inventory_reset", "dt_command_reset",
                 "dt_command_target_reset", "dt_field_click_reset",
                 "dt_native_release"),
                "reset STALE")

    # A minimap drag is one contact bound to one pointer id.  The dispatch
    # must close a stale drag before any consumer sees the new DOWN, resolve
    # the MINIMAP route before the HUD/tap paths, and end the drag on the
    # pause transition.
    dispatch = function_body("static void dt_dispatch(")
    if not dispatch:
        errors.append("dt_dispatch definition missing")
    else:
        require_order(
            dispatch,
            ("dt_minimap_note_down", "g_pause_menu_active",
             "dt_beacon_pointer", "WC3_DIRECT_TOUCH_ROUTE_MINIMAP",
             "dt_minimap_native_pointer(c, ev, width, height)"),
            "dispatch minimap")
    if "wc3_dt_minimap_contact_ended(" not in dt:
        errors.append("minimap contact lifetime rule is not applied")

    # Phase 1 snapshot: the three pump boundaries must publish the same
    # frames in the same order.
    snapshot = function_body("void dt_snapshot_all(")
    if not snapshot:
        errors.append("dt_snapshot_all definition missing")
    else:
        require_order(
            snapshot,
            ("dt_portrait_snapshot", "dt_minimap_snapshot",
             "dt_minimap_panel_snapshot", "dt_beacon_snapshot",
             "dt_command_snapshot", "dt_grid_snapshot",
             "dt_inventory_snapshot"),
            "snapshot all")

    # Every field dt_snapshot_all() publishes is a dword below
    # DT_UI_MINIMAP_CONTAINER, so one committed-window query proves each
    # per-field guard would pass.  The shortcut must stay a shortcut: exactly
    # one readability query in dt_snapshot_all, and each snapshot keeps the
    # original guard for the partial-object path.
    if snapshot:
        if ("dt_guest_readable(ui, DT_UI_MINIMAP_CONTAINER + 4u)" not in
                snapshot or snapshot.count("dt_guest_readable(") != 1):
            errors.append("dt_snapshot_all does not validate the UI window once")
        if "dt_grid_layout(" in snapshot:
            errors.append("dt_snapshot_all bypasses the in-range grid layout")
    for marker, label, guard in (
        ("static void dt_portrait_snapshot(", "portrait",
         "dt_guest_readable(ui + DT_UI_PORTRAIT, 4u)"),
        ("static void dt_minimap_snapshot(", "minimap",
         "dt_guest_readable(ui + DT_UI_MINIMAP, 4u)"),
        ("static void dt_minimap_panel_snapshot(", "minimap panel",
         "dt_guest_readable(ui + DT_UI_MINIMAP_CONTAINER, 4u)"),
        ("static void dt_command_snapshot(", "command",
         "dt_guest_readable(ui + DT_UI_COMMAND_BAR, 4u)"),
        ("static void dt_inventory_snapshot(", "inventory",
         "dt_guest_readable(ui + DT_UI_INFO_BAR, 4u)"),
        ("static void dt_hero_snapshot(", "hero",
         "dt_guest_readable(ui + DT_UI_HERO_BAR, 4u)"),
        ("static void dt_peon_snapshot(", "peon",
         "dt_guest_readable(ui + DT_UI_PEON_BAR, 4u)"),
    ):
        block = function_body(marker)
        if not block:
            errors.append(f"{label} snapshot definition missing")
        elif ("int ui_ready" not in block or "!ui_ready" not in block or
              guard not in block):
            errors.append(f"{label} snapshot dropped the partial-object guard")
    grid_snapshot = function_body("static void dt_grid_snapshot(")
    if not grid_snapshot:
        errors.append("grid snapshot definition missing")
    elif ("int ui_ready" not in grid_snapshot or
          "dt_grid_layout_impl(ui, &rows, &cols, &row_array, ui_ready)"
          not in grid_snapshot or
          "dt_grid_layout(" in grid_snapshot):
        errors.append("grid snapshot repeats the grid layout range guard")
    grid_impl = function_body("static int dt_grid_layout_impl(")
    grid_public = function_body("int dt_grid_layout(")
    if not grid_impl or not grid_public:
        errors.append("grid layout impl/wrapper missing")
    else:
        if ("!ui_ready" not in grid_impl or
                "dt_guest_readable(ui + DT_UI_INFO_BAR, 4u)" not in grid_impl):
            errors.append("grid layout impl dropped the partial-object guard")
        if ("dt_grid_layout_impl(" not in grid_public or
                "row_array_out, 0)" not in grid_public):
            errors.append("public grid layout lost its own UI guard")

    # The beacon snapshot runs on the same pump boundary and already knows
    # CGameUI and [ui, ui + DT_UI_MINIMAP_CONTAINER + 4) are committed.  Its
    # in-UI helper must not repeat dt_minimap_object()/DT_UI_GLOBAL checks,
    # while the public event-path reader keeps every guard it had.
    beacon_snapshot = function_body("static void dt_beacon_snapshot(")
    beacon_helper = function_body("static int dt_beacon_signal_rect_in_ui(")
    beacon_public = function_body("int dt_beacon_signal_rect(")
    if not (beacon_snapshot and beacon_helper and beacon_public):
        errors.append("beacon signal helpers missing")
    else:
        if ("ui_ready" not in beacon_snapshot or
                "dt_beacon_signal_rect_in_ui(" not in beacon_snapshot or
                "dt_beacon_signal_rect(width" not in beacon_snapshot):
            errors.append("beacon snapshot drops the pre-validated UI shortcut")
        if ("DT_UI_GLOBAL" in beacon_helper or
                "dt_minimap_object(" in beacon_helper or
                "dt_guest_readable(minimap" not in beacon_helper or
                "dt_console_rect_snapshot(button" not in beacon_helper):
            errors.append("beacon in-UI helper revalidates the UI window or drops object guards")
        if ("dt_minimap_object(" not in beacon_public or
                "dt_guest_readable(DT_UI_GLOBAL, 4u)" not in beacon_public or
                "dt_guest_readable(ui + DT_UI_SIGNAL_BUTTON, 4u)" not in
                beacon_public or
                "dt_beacon_signal_rect_in_ui(" not in beacon_public):
            errors.append("public beacon rect lost its UI guards")

    # dt_minimap_camera_apply() resolves the minimap through
    # dt_minimap_object(), which already validates
    # [minimap, DT_MINIMAP_MATRIX + DT_MINIMAP_MATRIX_SIZE).  The move helper
    # must not repeat the nested 0x74C readability query.
    minimap_move = function_body("static int dt_minimap_camera_move(")
    minimap_apply = function_body("void dt_minimap_camera_apply(")
    if not (minimap_move and minimap_apply):
        errors.append("minimap camera helpers missing")
    else:
        if "dt_guest_readable(minimap" in minimap_move:
            errors.append("minimap camera move repeats the validated matrix guard")
        if ("dt_minimap_object()" not in minimap_apply or
                "dt_minimap_camera_move(" not in minimap_apply):
            errors.append("minimap camera apply lost the matrix-validated lookup")

    # Frame snapshots already validated the containing object range must not
    # repeat hle_android_guest_committed() for the +0x44 frame subwindow.  The
    # external readers keep the guard; the in-range helpers only read.
    frame_read = function_body("int dt_frame_rect_read(")
    frame_read_in = function_body("static int dt_frame_rect_read_in_range(")
    frame_snap = function_body("static int dt_frame_rect_snapshot(")
    frame_snap_in = function_body("static int dt_frame_rect_snapshot_in_range(")
    console_read_in = function_body("static int dt_console_rect_read_in_range(")
    console_snap_in = function_body("static int dt_console_rect_snapshot_in_range(")
    if not (frame_read and frame_read_in and frame_snap and frame_snap_in and
            console_read_in and console_snap_in):
        errors.append("in-range HUD frame helpers missing")
    else:
        if ("dt_guest_readable(frame, DT_FRAME_RECT + 20u)" not in frame_read or
                "dt_frame_rect_read_in_range(" not in frame_read):
            errors.append("frame rect reader lost its range guard or delegation")
        if ("dt_guest_readable(frame, DT_FRAME_RECT + 20u)" not in frame_snap or
                "dt_frame_rect_snapshot_in_range(" not in frame_snap or
                "dt_frame_rect_read(" in frame_snap):
            errors.append("frame snapshot repeats the frame range check")
        for block, label in ((frame_read_in, "frame rect read"),
                             (frame_snap_in, "frame snapshot"),
                             (console_read_in, "console rect read"),
                             (console_snap_in, "console snapshot")):
            if "dt_guest_readable(" in block:
                errors.append(f"{label} in-range helper revalidates the range")
        if "dt_frame_rect_read_in_range(" not in frame_snap_in:
            errors.append("frame snapshot in-range helper bypasses the rect body")
        if "dt_frame_rect_read_in_range(" not in console_read_in:
            errors.append("console read in-range helper bypasses the rect body")
        if "dt_frame_rect_snapshot_in_range(" not in console_snap_in:
            errors.append("console snapshot in-range helper bypasses visibility")

    for marker, expected, forbidden, label in (
        ("static void dt_portrait_snapshot(",
         "dt_console_rect_snapshot_in_range(portrait",
         "dt_console_rect_snapshot(portrait", "portrait snapshot"),
        ("static void dt_grid_snapshot(",
         "dt_console_rect_read_in_range(button",
         "dt_console_rect_read(button", "grid snapshot"),
        ("static void dt_inventory_snapshot(",
         "dt_console_rect_read_in_range(button",
         "dt_console_rect_read(button", "inventory snapshot"),
        ("static void dt_hero_snapshot(",
         "dt_console_rect_read_in_range(slot",
         "dt_console_rect_read(slot", "hero snapshot"),
        ("static void dt_peon_snapshot(",
         "dt_console_rect_read_in_range(peon",
         "dt_console_rect_read(peon", "peon snapshot"),
    ):
        block = function_body(marker)
        if not block:
            errors.append(f"{label} definition missing")
        elif expected not in block or forbidden in block:
            errors.append(f"{label} repeats a frame range check")

    # Start/reset clear the same eight frames through one entry point.  Keep
    # the order and count pinned so a future publisher cannot be cleared at
    # only one lifecycle boundary.
    cleared = function_body("void dt_snapshot_clear_all(")
    if not cleared:
        errors.append("dt_snapshot_clear_all definition missing")
    else:
        require_order(
            cleared,
            ("dt_portrait_publish", "dt_minimap_publish",
             "dt_minimap_panel_publish", "dt_beacon_publish",
             "dt_command_publish", "dt_grid_publish",
             "dt_inventory_publish", "dt_hero_publish"),
            "snapshot clear all")
    if dt.count("dt_snapshot_clear_all();") != 2:
        errors.append("start/reset do not share the snapshot clear")

    # Phase 2 grid ownership.  DOWN arms one pointer and resolves target or
    # subgroup once; MOVE switches only after crossing a cell; UP re-tests
    # only a possible tap and always releases the grid state.
    grid = function_body("int dt_grid_pointer(")
    if not grid:
        errors.append("dt_grid_pointer definition missing")
    else:
        down = grid.split("case WC3_DIRECT_TOUCH_POINTER_DOWN:", 1)
        move = grid.split("case WC3_DIRECT_TOUCH_POINTER_MOVE:", 1)
        up = grid.split("case WC3_DIRECT_TOUCH_POINTER_UP:", 1)
        if len(down) != 2 or len(move) != 2 or len(up) != 2:
            errors.append("grid pointer phase case missing")
        else:
            require_order(
                down[1].split("case WC3_DIRECT_TOUCH_POINTER_MOVE:", 1)[0],
                ("g_grid.active = 1", "g_grid.pointer = ev->pointer_id",
                 "g_grid.moved = 0", "g_grid.target = 0",
                 "g_grid.switched = 0", "if (target)", "dt_grid_target",
                 "g_grid.target = 1",
                 "g_grid.switched = (uint8_t)dt_grid_switch"),
                "grid DOWN")
            require_order(
                move[1].split("case WC3_DIRECT_TOUCH_POINTER_UP:", 1)[0],
                ("if (g_grid.target)", "dt_grid_button_at",
                 "g_grid.moved = 1", "dt_grid_switch"),
                "grid MOVE")
            require_order(
                up[1].split("default:", 1)[0],
                ("!g_grid.target && !g_grid.moved && !g_grid.switched",
                 "dt_grid_button_at", "wc3_dt_grid_release_select",
                 "g_grid.switched))", "dt_grid_select_unit",
                 "dt_grid_reset"),
                "grid UP")

    # Phase 2/3 long tap: the deadline owns the single resolve and decision.
    # The release adapter validates the cached context and passes a plan to
    # the shared executor; neither path may pick, resolve or re-decide.
    deadline = function_body("DtLongDecision dt_long_tap_select_ready(")
    if not deadline:
        errors.append("dt_long_tap_select_ready definition missing")
    else:
        if "dt_pick_at_prepare(" in deadline:
            errors.append("long tap bypasses the shared target resolver")
        if "dt_event_point(" in deadline:
            errors.append("long tap repeats coordinate conversion")
        require_order(
            deadline,
            ("dt_resolve_target_at(", "dt_decide_target(",
             "gesture.long_action", "dt_action_plan_from_resolution(",
             "&context_out->plan"),
            "long tap deadline")
        if "dt_execute_action(" in deadline:
            errors.append("long tap executes before the release")
        if "dt_smart_order_at(" in deadline:
            errors.append("long tap bypasses the plan executor")
    executor = function_body("DtOrderResult dt_execute_plan(")
    if not executor:
        errors.append("dt_execute_plan definition missing")
    else:
        for token in ("plan->action", "plan->target", "dt_cached_unit_order(",
                      "dt_native_right_fallback(",
                      "dt_order_attack_point(", "dt_attack_selection_allowed(",
                      "DT_ORDER_ATTACK_MOVE", "WC3_DT_CACHED_GHOST"):
            if token not in executor:
                errors.append(f"plan executor missing: {token}")
        if "hle_android_key_event_synthetic(" in executor:
            errors.append("plan executor still synthesizes a key")
        # The terrain smart-order leg is its own helper because it needs one
        # execution-time right pick.  The executor must call it, and the
        # helper must keep both native legs.
        terrain_smart = function_body(
            "static DtOrderResult dt_execute_terrain_smart(")
        if not terrain_smart:
            errors.append("terrain smart-order helper missing")
        else:
            for token in ("dt_order_ground(",
                          "dt_native_right_fallback(",
                          "DT_ORDER_GROUND", "DT_ORDER_NONE"):
                if token not in terrain_smart:
                    errors.append(
                        f"terrain smart-order helper missing: {token}")
            if ("dt_order_ground(c, ctx, plan->target.wx, "
                    "plan->target.wy)") not in terrain_smart:
                errors.append(
                    "terrain smart-order helper lost the plan target")
        if "dt_execute_terrain_smart(" not in executor:
            errors.append("plan executor lost the terrain smart-order leg")
        cached_unit = function_body(
            "static DtOrderResult dt_cached_unit_order(")
        if not cached_unit:
            errors.append("cached unit-order helper missing")
        else:
            for token in ("dt_scratch_alloc()", "dt_order_unit(",
                          "dt_scratch_free(", "dt_unit_order_result("):
                if token not in cached_unit:
                    errors.append(f"cached unit-order helper missing: {token}")
        fallback = function_body("static int dt_native_right_fallback(")
        if not fallback:
            errors.append("native-right fallback helper missing")
        else:
            for token in ("dt_world_click_allowed(", "dt_native_right_click("):
                if token not in fallback:
                    errors.append(f"native-right fallback missing: {token}")
        for forbidden in ("dt_resolve_target_at(", "dt_decide_target(",
                          "dt_pick_at_prepare(", "dt_pick_at_execute(",
                          "dt_smart_order_at(", "dt_execute_action(",
                          "dt_smart_decide("):
            if forbidden in executor:
                errors.append(
                    f"plan executor re-resolves or re-decides: {forbidden}")
    if "static DtOrderResult dt_execute_cached_order(" in dt:
        errors.append("cached executor adapter must not rebuild the plan")
    if "static DtOrderResult dt_long_tap_at(" in dt:
        errors.append("old re-resolving long-tap path is still present")
    release = function_body("void dt_field_select_end(")
    if not release:
        errors.append("deferred release path missing")
    else:
        require_order(
            release,
            ("wc3_dt_gesture_context_valid(", "dt_execute_plan(",
             "dt_cached_target_release("),
            "deferred release")
        if "deferred.plan.target" not in release:
            errors.append("deferred release does not use the cached plan target")
        for forbidden in ("dt_resolve_target_at(", "dt_decide_target(",
                          "dt_pick_at_prepare(", "dt_smart_order_at("):
            if forbidden in release:
                errors.append(f"deferred release re-resolves: {forbidden}")
    release_tap = function_body("static void dt_field_release_tap(")
    if not release_tap:
        errors.append("tap-release resolver missing")
    else:
        for forbidden in ("dt_ready_route(", "dt_pause_menu_active()"):
            if forbidden in release_tap:
                errors.append(
                    f"tap-release resolver repeats a pump probe: {forbidden}")
        if ("dt_field_target_tap_ready(c, ev->x, ev->y, pause_menu)"
                not in release_tap):
            errors.append("tap-release resolver does not use the pump pause")
    dispatch = function_body("static void dt_dispatch(")
    if not dispatch:
        errors.append("dispatch definition missing")
    elif "dt_field_release_tap(c, ctx, route, pause_menu, ev" not in dispatch:
        errors.append("dispatch does not pass the pump state to tap release")
    if dt.count("static Wc3DtFieldTarget dt_field_target_from_kind(") != 1:
        errors.append("target-kind mapping must have one definition")
    if dt.count("DtOrderResult dt_execute_plan(") != 1:
        errors.append("plan executor must have one definition")
    if "dt_plan_allowed(c, ctx, plan)" not in executor:
        errors.append("plan executor lost its world-order guard")

    # Phase 7 invariants.  A tap resolves at release and decides once.  A
    # long tap resolves and decides once at the deadline.  Both share the
    # resolver and the plan executor, but only the tap executes directly.
    for marker in ("static void dt_tap(",
                   "DtLongDecision dt_long_tap_select_ready("):
        body = function_body(marker)
        if not body:
            errors.append(f"gesture entry point missing: {marker}")
        elif "dt_resolve_target_at(" not in body:
            errors.append(f"gesture entry point bypasses the resolver: {marker}")
    tap = function_body("static void dt_tap(")
    if tap:
        require_order(
            tap,
            ("dt_resolve_target_at(", "dt_decide_target(",
             "dt_action_plan_from_resolution(", "dt_execute_tap_plan("),
            "tap plan")
        for forbidden in ("dt_pick_at_prepare(", "dt_pick_at_execute(",
                          "dt_smart_order_at(", "dt_execute_action("):
            if forbidden in tap:
                errors.append(f"tap re-resolves before execution: {forbidden}")
    if "static DtOrderResult dt_smart_order_at(" in dt:
        errors.append("old second-pick tap executor is still present")
    # The resolver owns the one left-button pick.  The terrain smart-order
    # helper has a separate right pick, so this check stays on the exact
    # left-button call rather than every pick invocation.
    left_pick = "dt_pick_at_execute(c, ctx, &at, 1u)"
    resolver = function_body("DtPickAtStatus dt_resolve_target_at(")
    if not resolver:
        errors.append("target resolver missing")
    elif left_pick not in resolver:
        errors.append("left pick resolver lost its left-button pick")
    if dt.count(left_pick) != 1:
        errors.append("left pick must have one call site in the resolver")
    decide = function_body("static Wc3DtDecision dt_smart_decide(")
    if not decide:
        errors.append("dt_smart_decide definition missing")
    else:
        source_gate = decide.find("wc3_dt_rally_to_gold_mine_source_ok(")
        townhall = decide.find("dt_unit_is_townhall(")
        gold_call = decide.find("dt_unit_has_gold_mine(")
        if (min(source_gate, townhall, gold_call) < 0 or
                not (source_gate < townhall < gold_call)):
            errors.append(
                "gold-mine ability classifier is not behind the Town Hall "
                "source gate")
        if "dt_selection_nonempty(" in decide:
            errors.append("dt_smart_decide re-reads the selection count")
        probe_pos = decide.find("dt_native_target_snapshot(")
        guard_pos = decide.find("if (selection_verdict == WC3_DT_SELECTION_LOW)")
        if probe_pos < 0:
            errors.append("dt_smart_decide lost the native target query")
        elif guard_pos < 0 or guard_pos > probe_pos:
            errors.append(
                "target query is not gated by the LOW selection verdict")
        elif "target_controllable" in decide[guard_pos:probe_pos]:
            errors.append("target query is still gated by target controllability")
        if "target_controllable" in decide:
            errors.append("dt_smart_decide is still gated by target controllability")
        if "wc3_dt_native_smart_is_ambiguous_high(" not in decide:
            errors.append("dt_smart_decide lost the ambiguous-high input")
        for forbidden in ("dt_target_health(", "target_health",
                          "target_repairable", "target_damage_known",
                          "target_damaged",
                          "selection_verdict_with_target",
                          "wc3_rd16g(target_unit + 0x58u)",
                          "dt_unit_authority(", "can_order"):
            if forbidden in decide:
                errors.append(
                    f"dt_smart_decide uses target ownership/health: {forbidden}")
        if "wc3_dt_gesture_decision(" not in decide:
            errors.append("dt_smart_decide lost the one pure gesture decision")
    decide_target = function_body("Wc3DtDecision dt_decide_target(")
    if not decide_target:
        errors.append("dt_decide_target definition missing")
    else:
        for forbidden in ("target->controllable", "target.controllable",
                          "0x58u", "can_order", "dt_unit_authority("):
            if forbidden in decide_target:
                errors.append(
                    f"dt_decide_target uses target ownership/controllability: "
                    f"{forbidden}")
    oracle = function_body("static int dt_native_target_snapshot(")
    if not oracle:
        errors.append("dt_native_target_snapshot definition missing")
    else:
        if "UINT32_MAX" not in oracle:
            errors.append("target oracle lost its failure sentinel")
        if ("const uint32_t args[4] = { order, player_id, 0u, source_unit }"
                not in oracle):
            errors.append("target oracle call shape drifted")
        if "DT_FN_SMART_TARGET_DESC 0x6F69E040u" not in dt:
            errors.append("target descriptor validator missing")
        for token in ("DT_FN_SMART_TARGET_DESC", "DT_FN_SMART_DESC_BUILD_UNIT",
                      "dt_scratch_alloc()", "descriptor_status",
                      "descriptor_answer", "unit_status", "unit_answer",
                      "cargo_status", "cargo_answer", "replenish_status",
                      "replenish_answer"):
            if token not in oracle:
                errors.append(f"target evidence slot missing: {token}")
        for token in ("0x58u", "wc3_rd16g(target_unit", "dt_unit_authority(",
                      "wc3_dt_selection_can_order(", "can_order"):
            if token in oracle:
                errors.append(
                    f"target oracle reads target ownership: {token}")
    probe = function_body("static int dt_smart_probe_begin(")
    if not probe:
        errors.append("smart probe builder definition missing")
    else:
        for token in ("DT_FN_SMART_DESC_BUILD_UNIT", "target_unit",
                      "DT_FN_SMART_TARGET_KIND", "target_kind",
                      "probe->target_unit", "probe->player_id"):
            if token not in probe:
                errors.append(f"smart probe builder lost: {token}")
        for token in ("DT_FN_SMART_DESC_BUILD_CLICK", "desc_source",
                      "target_link", "DT_FN_SMART_TARGET_LINK"):
            if token in probe:
                errors.append(f"smart probe builder still uses: {token}")
    smart_query = function_body("static int dt_native_smart_is_low(")
    if not smart_query:
        errors.append("native smart query definition missing")
    else:
        for token in ("DT_FN_SMART_QUERY_UNIT", "probe->target_unit",
                      "wc3_dt_smart_needs_concrete(", "if (answer->concrete_queried)",
                      "wc3_dt_concrete_low("):
            if token not in smart_query:
                errors.append(f"native smart query lost: {token}")
        for token in ("DT_FN_SMART_QUERY_DESC", "probe->target_link",
                      "DT_FN_SMART_TARGET_LINK"):
            if token in smart_query:
                errors.append(f"native smart query still uses: {token}")
    low_query = function_body("static int dt_native_low_order_query(")
    if not low_query:
        errors.append("concrete low-order query definition missing")
    else:
        for token in ("dt_smart_query_run(", "DT_FN_SMART_QUERY_DESC",
                      "probe->desc"):
            if token not in low_query:
                errors.append(f"concrete low-order query lost: {token}")
        if "DT_FN_SMART_TARGET_UNIT" in low_query:
            errors.append("concrete low-order query absorbed the target oracle")
    guarded_query = function_body("static int dt_smart_query_run_raw(")
    if not guarded_query:
        errors.append("native query lock/flag guard definition missing")
    else:
        for token in ("DT_FN_SMART_LOCK", "DT_FN_SMART_UNLOCK",
                      "DT_SMART_FLAG_GLOBAL"):
            if token not in guarded_query:
                errors.append(f"query guard lost: {token}")
    specific = function_body("static int dt_native_target_specific_answers(")
    if not specific:
        errors.append("dt_native_target_specific_answers definition missing")
    else:
        for token in ("WC3_DT_ADAPTER_NOT_APPLICABLE",
                      "WC3_DT_ADAPTER_FAILED", "WC3_DT_ADAPTER_OK",
                      "dt_cargo_validator_known(",
                      "dt_replenish_validator_known("):
            if token not in specific:
                errors.append(
                    f"target specific applicability status missing: {token}")
    if ("DT_FN_REPLENISH_WRAPPER" not in dt
            or "0x6F6261F0u" not in dt):
        errors.append("named Replenish wrapper allowlist missing")
    if "typedef Wc3DtGestureContext DtDeferredHold;" not in dt:
        errors.append("DtDeferredHold must be the rev3 gesture context")
    context = re.search(r"typedef struct \{([^}]*)\} Wc3DtGestureContext\s*;",
                        intent, re.S)
    if not context:
        errors.append("Wc3DtGestureContext definition missing")
    else:
        for field in ("plan", "selection", "pointer", "active"):
            if not re.search(r"\b" + field + r"\b", context.group(1)):
                errors.append(f"gesture context lost field: {field}")
        for field in ("decision", "target", "hold_x", "hold_y",
                      "selection_verdict", "target_verdict", "priority",
                      "answer", "object"):
            if re.search(r"\b" + field + r"\b", context.group(1)):
                errors.append(f"gesture context leaks stale field: {field}")
    if "void dt_field_deferred_clear(CPU *c)" not in dt:
        errors.append("deferred release does not take a CPU for ref release")
    snapshot = function_body("int dt_selection_snapshot(")
    if not snapshot:
        errors.append("selection snapshot definition missing")
    else:
        for token in ("out->count", "out->hash", "out->generation"):
            if token not in snapshot:
                errors.append(f"selection identity lost {token}")
    if "static inline int wc3_dt_selection_equal(" not in intent:
        errors.append("selection equality helper missing")
    if "static inline int wc3_dt_gesture_context_valid(" not in intent:
        errors.append("gesture context validation helper missing")

    # Tap and long tap are one pure decision.  Both action fields must come
    # from the same priority/verdict computation, and there must be no second
    # gesture-specific wrapper that can drift from it.
    decision_marker = "static inline Wc3DtDecision wc3_dt_gesture_decision("
    start = intent.rfind(decision_marker)
    end = intent.find("\n}\n", start) if start >= 0 else -1
    decision_body = intent[start:end] if start >= 0 and end >= 0 else ""
    if not decision_body:
        errors.append("wc3_dt_gesture_decision definition missing")
    else:
        for token in ("decision.tap_action", "decision.long_action",
                      "WC3_DT_PRIORITY_NONE", "WC3_DT_PRIORITY_FALLBACK",
                      "WC3_DT_TARGET_ACCEPT_EXECUTION"):
            if token not in decision_body:
                errors.append(f"gesture decision bypassed: {token}")
    for stale in ("wc3_dt_tap_unit_intent(", "wc3_dt_long_tap_unit_intent(",
                  "wc3_dt_unit_gesture_policy(", "wc3_dt_gesture_action("):
        if stale in intent:
            errors.append(f"legacy gesture policy still present: {stale}")

    # Phase 2/3 portrait: the published holder is used for follow; the CUnit
    # is resolved separately for position/target mode.
    portrait = function_body("int dt_portrait_lookup(")
    follow = function_body("void dt_portrait_follow_start(")
    if not portrait or not follow:
        errors.append("portrait lookup/follow missing")
    else:
        for token in ("DT_UI_PORTRAIT", "DT_PORTRAIT_UNIT",
                      "dt_handle_unit"):
            if token not in portrait:
                errors.append(f"portrait lookup lost {token}")
        require_order(
            follow,
            ("dt_portrait_lookup(c, ctx, &holder, &unit)",
             "dt_unit_holder", "DT_FN_CAMERA_FOLLOW",
             "g_portrait_follow_active = 1"),
            "portrait follow")

    # Phase 3: one UI probe per pump feeds both decisions, but only the
    # semantic context may require manager+0x60.  The physical route must not.
    route = function_body(
        "static Wc3DirectTouchRoute dt_route_snapshot_from_probe(")
    context = function_body("static int dt_context_from_probe(")
    route_wrapper = function_body(
        "static Wc3DirectTouchRoute dt_route_snapshot(")
    context_wrapper = function_body("static int dt_context_impl(")
    pump = function_body("static void dt_pump_routes(")
    pump_probe = function_body("static void dt_pump_routes_from_probe(")
    if (not route or not context or not route_wrapper or not context_wrapper
            or not pump or not pump_probe):
        errors.append("route/context/pump definition missing")
    else:
        if ("dt_ui_probe_from_known_window(&probe, ui, ui_global_ok,"
                not in route_wrapper):
            errors.append("physical route wrapper does not use the resolved UI probe")
        if "dt_ui_probe(&probe)" in route_wrapper:
            errors.append("physical route wrapper re-probes DT_UI_GLOBAL")
        if "dt_ui_probe(&probe)" not in context_wrapper:
            errors.append("semantic context wrapper does not use dt_ui_probe")
        if "dt_ui_probe(" in route:
            errors.append("physical route probes twice")
        if "dt_ui_probe(" in context:
            errors.append("semantic context probes twice")
        if "probe->manager_ok" in route:
            errors.append("physical route requires manager+0x60")
        if "probe->manager_ok" not in context:
            errors.append("semantic context lost the manager+0x60 gate")
        if "dt_ui_probe(&probe)" not in pump:
            errors.append("pump route does not use one shared UI probe")
        if "dt_pump_routes_from_probe(c, ctx, &probe, pause_menu," not in pump:
            errors.append("pump route bypasses the shared probe helper")
        if "dt_ready_route_from_probe(" not in pump_probe:
            errors.append("pump route bypasses the shared readiness probe")
        if "dt_route_snapshot_from_probe(" not in pump_probe:
            errors.append("pump route bypasses the shared physical probe")

    idle_context = function_body("static void dt_sync_idle_context(")
    if not idle_context:
        errors.append("idle context definition missing")
    else:
        if "dt_world_from_ui(" in idle_context:
            errors.append("idle path re-probes the UI window through the helper")
        require_order(
            idle_context,
            ("dt_guest_readable(DT_UI_GLOBAL, 4)",
             "dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)",
             "wc3_rd32g(ui + DT_UI_WORLD_FRAME)",
             "dt_world_global_fallback()",
             "dt_snapshot_all(ui",
             "dt_route_snapshot(ui, ui_global_ok, ui_window_ok)"),
            "idle context route reuse")
    if "dt_pause_menu_from_ui(ui, ui_window_ok)" not in route_wrapper:
        errors.append("physical route wrapper ignores the resolved pause check")
    if "dt_pause_menu_active(" in route_wrapper:
        errors.append("physical route wrapper re-reads DT_UI_GLOBAL for pause")
    if "dt_ui_probe_from_known_window(" not in route_wrapper:
        errors.append("physical route wrapper bypasses the resolved probe")

    service = function_body("void wc3_hle_direct_touch_service(")
    if not service:
        errors.append("direct-touch service entry missing")
    else:
        if "dt_world_from_ui(cur_ui)" in service:
            errors.append("active service re-probes the UI window through the helper")
        require_order(
            service,
            ("dt_guest_readable(DT_UI_GLOBAL, 4)",
             "dt_guest_readable(cur_ui, DT_UI_WORLD_FRAME + 4u)",
             "wc3_rd32g(cur_ui + DT_UI_WORLD_FRAME)",
             "dt_world_global_fallback()",
             "dt_snapshot_all(cur_ui",
             "dt_ui_probe_from_known_window(&pump_probe, cur_ui,",
             "dt_pump_routes_from_probe(c, &ctx, &pump_probe, 0, &route,"),
            "active service route reuse")
        if "dt_pump_routes(c, &ctx, pause_menu, &route, &physical)" not in service:
            errors.append("active service context-change reset lost fresh probe")
        if "dt_context(&probe)" in service:
            errors.append("event loop re-probes through the context wrapper")
        require_order(
            service,
            ("dt_ui_probe(&event_probe)",
             "dt_context_from_probe(&probe, 1, &event_probe)",
             "pause_menu = dt_pause_menu_sync()",
             "dt_pump_routes_from_probe(c, &next_ctx, &event_probe,"),
            "event probe reuse")

    target_live = function_body("static int dt_target_mode_live(")
    if not target_live:
        errors.append("target-mode live predicate missing")
    else:
        if "ui_window_ok" not in target_live or \
                "DT_UI_CAMERA_MODE + 4u" not in target_live:
            errors.append("target-mode live predicate lost its range guard")
    if "dt_target_mode_live(target_ctx.ui, probe->ui_ok)" not in dt:
        errors.append("target route does not reuse the validated UI probe")
    if "dt_target_mode_live(ctx.ui, 1)" not in dt:
        errors.append("field target tap repeats the validated UI range guard")

    # dt_ui_probe already validated [ui, ui + DT_UI_WORLD_FRAME + 4).  Reading
    # the world through dt_world_from_ui() repeated that host range query on
    # every probe; the probe reads the field directly and keeps the same
    # DT_WORLD_GLOBAL fallback when the field is zero.
    ui_probe = function_body(
        "static void dt_ui_probe_from_known_window(DtUiProbe *probe, uint32_t ui,")
    ui_probe_from_ui = function_body(
        "static void dt_ui_probe_from_ui(DtUiProbe *probe, uint32_t ui,")
    world_ui = function_body("static uint32_t dt_world_from_ui(")
    world_fallback = function_body("static uint32_t dt_world_global_fallback(")
    if not ui_probe or not ui_probe_from_ui or not world_ui or not world_fallback:
        errors.append("UI/world probe helpers missing")
    else:
        probe_body = ui_probe.split("{", 1)[1]
        if ("dt_ui_probe(" in probe_body or
                "dt_world_from_ui(" in probe_body):
            errors.append("UI probe re-enters the world readability helper")
        require_order(
            ui_probe,
            ("if (!ui_global_ok) return;",
             "probe->ui_global_ok = 1;",
             "if (!ui_window_ok &&",
             "dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)",
             "probe->ui_ok = 1;",
             "wc3_rd32g(ui + DT_UI_WORLD_FRAME)",
             "if (!probe->world) probe->world = dt_world_global_fallback()"),
            "UI probe world read")
        if "dt_ui_probe_from_known_window(probe, ui, 1, ui_window_ok)" not in ui_probe_from_ui:
            errors.append("UI probe wrapper bypasses the shared known-window probe")
        if "ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)" not in ui_probe_from_ui:
            errors.append("UI probe wrapper lost the unvalidated window check")
        if "dt_guest_readable(DT_WORLD_GLOBAL, 4u)" not in world_fallback:
            errors.append("world global fallback lost its readability gate")
        require_order(
            world_ui,
            ("dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)",
             "wc3_rd32g(ui + DT_UI_WORLD_FRAME)",
             "dt_world_global_fallback()"),
            "world-from-UI helper")

    # Boundary semantics stay explicit: the field is inclusive, the HUD
    # rectangles are half-open.
    field = function_body("int dt_field_contains(")
    hud = function_body("int dt_field_hud_contains(")
    if "wc3_dt_rect_contains_inclusive" not in field:
        errors.append("field rectangle does not use the inclusive helper")
    if "wc3_dt_point_in_rect" not in hud:
        errors.append("HUD rectangle does not use the half-open helper")

    # A published HUD point must never enter the field tap deferral.  The
    # peon icon sits inside the field rectangle and has no guest pointer
    # handler, so the generic native gateway is its only owner: without this
    # check the raw press is held and replayed as a semantic world tap.
    defer = function_body("static int dt_native_defer_pointer(")
    if not defer:
        errors.append("field tap deferral missing")
    else:
        if "dt_field_hud_contains(" not in defer:
            errors.append("field deferral ignores published HUD rectangles")
        if "wc3_dt_field_defer_allowed(" not in defer:
            errors.append("field deferral bypasses the pure HUD policy")
    if "wc3_hle_direct_touch_peon_rect(" not in hud:
        errors.append("HUD exclusion misses the idle-worker icon")

    # D16: host gates keep the explicit inclusive helper.  D17/D18: pointer
    # activity and surface normalisation have one named host helper.
    if "direct_touch_rect_contains_inclusive" not in controls:
        errors.append("host inclusive rect helper missing")
    if "direct_touch_gate_contains_inclusive" not in controls:
        errors.append("host rect gate helper missing")
    if "direct_touch_rect_contains(" in controls:
        errors.append("host rect gate still uses an unnamed contains helper")
    if "static int dt_pointer_active(" not in host:
        errors.append("host pointer-active helper missing")
    if "event.x = normalized_x(dt, x)" not in host:
        errors.append("host event x is not normalised through the helper")
    if "event.y = normalized_y(dt, y)" not in host:
        errors.append("host event y is not normalised through the helper")

    # Beacon placement must use the native ally-ping sender.  AddSignal only
    # draws the local ring; the network command is what allies receive.  The
    # local fallback stays for a non-network game, where there is no echo.
    beacon = function_body("static int dt_add_beacon(")
    if not beacon:
        errors.append("dt_add_beacon definition missing")
    else:
        if not re.search(r"#define\s+DT_FN_SEND_ALLY_PING\s+0x6F3C4DE0u", dt):
            errors.append("ally-ping sender address changed")
        require_order(
            beacon,
            ("DT_FN_SEND_ALLY_PING", "DT_GAME_FLAG_NETWORK",
             "DT_FN_ADD_SIGNAL"),
            "beacon send/fallback")
    minimap_place = function_body("static int dt_beacon_place_minimap(")
    if "dt_add_beacon(" not in minimap_place:
        errors.append("minimap beacon does not use dt_add_beacon")

    # The field unit owns the selection/target/deferred state.  The core may
    # call its entry points and query ownership, but must not reach into the
    # state or read the native-button globals from the field unit.
    core_file = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch.c").read_text(encoding="utf-8", errors="replace")
        .replace("\r\n", "\n"))
    field_file = strip_comments(
        (ROOT / "runtime" / "hle" / "android" / "direct_touch"
         / "hle_direct_touch_field.c").read_text(
             encoding="utf-8", errors="replace").replace("\r\n", "\n"))
    if "g_field_drag" in core_file:
        errors.append("field gesture state leaked into the routing core")
    if "g_field_drag" not in field_file:
        errors.append("field gesture state missing from the field unit")
    for name in ("dt_field_select_begin", "dt_field_select_drag_begin",
                 "dt_field_select_move", "dt_field_select_end",
                 "dt_field_target_gesture_begin",
                 "dt_field_target_gesture_move",
                 "dt_field_target_gesture_end", "dt_field_reset"):
        if f"void {name}(" not in field_file:
            errors.append(f"field entry point missing: {name}")
    if "dt_field_target_gesture_active()" not in core_file:
        errors.append("core does not query the field target gesture owner")
    if "g_native_down" in field_file or "g_native_release.left" in field_file:
        errors.append("field unit reads native button state directly")

    # The per-unit UI lookups run inside already validated windows.  The
    # window-aware target-mode helper must keep the original range guard on
    # its unproven path; inventory and command reuse the resolved UI pointer
    # instead of re-reading DT_UI_GLOBAL and rechecking the same window.
    mode_window = function_body("uint32_t dt_grid_target_mode_window(")
    mode_wrapper = function_body("uint32_t dt_grid_target_mode(")
    targeting_wrapper = function_body("int dt_grid_targeting(")
    if not mode_window or not mode_wrapper or not targeting_wrapper:
        errors.append("window-aware target-mode helper missing")
    else:
        require_order(
            mode_window,
            ("if (!ui || (!ui_window_ok &&",
             "!dt_guest_readable(ui, DT_UI_TARGET_MODE + 4u)",
             "wc3_rd32g(ui + DT_UI_TARGET_MODE)",
             "wc3_rd32g(ui + DT_UI_ACTIVE_MODE) == target"),
            "target-mode window guard")
        if "dt_grid_target_mode_window(ui, 0)" not in mode_wrapper:
            errors.append("target-mode wrapper bypasses the guarded helper")
        if "dt_grid_target_mode(ui) != 0" not in targeting_wrapper:
            errors.append("target-mode predicate bypasses the guarded helper")

    # A button guarded through a wider committed window can read its rect
    # without repeating the host range query; the unproven paths keep every
    # original guard.  The grid layout window follows the same contract.
    grid_layout_impl = function_body("static int dt_grid_layout_impl(")
    grid_layout_window = function_body("int dt_grid_layout_window(")
    grid_layout_public = function_body("int dt_grid_layout(")
    grid_button = function_body("static uint32_t dt_grid_button_at(")
    grid_hit = function_body("int dt_grid_hit(")
    if not (grid_layout_impl and grid_layout_window and grid_layout_public and
            grid_button and grid_hit):
        errors.append("grid layout window helper or hit-test missing")
    else:
        require_order(
            grid_layout_impl,
            ("if (!ui || (!ui_ready &&",
             "!dt_guest_readable(ui + DT_UI_INFO_BAR, 4u)",
             "wc3_rd32g(ui + DT_UI_INFO_BAR)"),
            "grid layout window guard")
        if ("dt_grid_layout_impl(" not in grid_layout_window or
                "ui_window_ok)" not in grid_layout_window):
            errors.append("grid layout window helper drops the window flag")
        if "row_array_out, 0)" not in grid_layout_public:
            errors.append("public grid layout lost its own UI guard")
        require_order(
            grid_button,
            ("ui_window_ok, uint32_t *holder_out",
             "dt_grid_layout_window(ui, &rows, &cols, &row_array,",
             "ui_window_ok))",
             "dt_guest_readable(button, DT_GRID_BUTTON_UNIT + 4u)",
             "dt_console_rect_read_known(button"),
            "grid button known-window rect read")
        if ("dt_console_rect_read(button" in grid_button or
                "dt_grid_layout(" in grid_button):
            errors.append("grid button repeats a validated range guard")
        require_order(
            grid_hit,
            ("dt_live_ui_ready(&ui)",
             "dt_grid_button_at(c, ui, nx, ny, width, height, 1,"),
            "grid hit validated window")
        if "dt_grid_button_at(" not in grid_hit or "height, 1," not in grid_hit:
            errors.append("grid hit does not pass the validated UI window")

    console_known = function_body("int dt_console_rect_read_known(")
    console_in_range = function_body("static int dt_console_rect_read_in_range(")
    if not console_known or not console_in_range:
        errors.append("console rect known-window helper missing")
    else:
        if "dt_console_rect_read_in_range(" not in console_known:
            errors.append("console known-window helper bypasses the rect body")
        if "dt_guest_readable(" in console_known:
            errors.append("console known-window helper repeats the range guard")
        if "dt_guest_readable(" in console_in_range:
            errors.append("console in-range helper repeats the range guard")

    live_ready = function_body("int dt_live_ui_ready(")
    live_fields = function_body("static int dt_live_ui_fields_live(")
    live_field = function_body("int dt_live_ui_ready_field(")
    if not (live_ready and live_fields and live_field):
        errors.append("live UI window helpers missing")
    else:
        require_order(
            live_field,
            ("dt_guest_readable(DT_UI_GLOBAL, 4u)",
             "dt_guest_readable(ui, wide_end)",
             "dt_live_ui_fields_live(ui)",
             "dt_live_ui_ready(&ready_ui)",
             "dt_guest_readable(ready_ui + field_offset, 4u)",
             "*ui_out = ready_ui"),
            "live UI extended window guard")
        if ("!ui || !dt_guest_readable(ui, DT_UI_INFO_BAR + 4u)" not in
                live_ready or "dt_live_ui_fields_live(ui)" not in live_ready):
            errors.append("live UI readiness lost its primary guard")
        for token in ("DT_UI_WORLD_FRAME", "DT_UI_CLICK_GATE",
                      "DT_UI_SELECT_MODE"):
            if token not in live_fields:
                errors.append(f"live UI fields helper drops {token}")

    cmd_btn = function_body("static uint32_t dt_command_button_at(")
    if not cmd_btn:
        errors.append("command button hit-test missing")
    else:
        require_order(
            cmd_btn,
            ("if (!bar ||",
             "(!bar_window_ok &&",
             "!dt_guest_readable(bar, DT_CMD_ROW_ARRAY + 4u)",
             "wc3_rd32g(bar + DT_CMD_ROWS)",
             "wc3_rd32g(bar + DT_CMD_ROW_ARRAY)",
             "dt_guest_readable(button, DT_CMD_BUTTON_DATA + 4u)",
             "dt_console_rect_read_known(button"),
            "command button bar/data window guard")
        if cmd_btn.count("dt_guest_readable(bar, DT_CMD_ROW_ARRAY + 4u)") != 1:
            errors.append("command button repeats the bar range guard")
        if "dt_console_rect_read(button" in cmd_btn:
            errors.append("command button repeats the button range guard")

    cmd_entry = function_body("static int dt_command_entry(")
    if not cmd_entry:
        errors.append("command entry helper missing")
    else:
        require_order(
            cmd_entry,
            ("int data_window_ok",
             "if (!data ||",
             "(!data_window_ok &&",
             "!dt_guest_readable(data, DT_CMD_DATA_FLAGS + 8u)",
             "wc3_rd32g(data + DT_CMD_DATA_FLAGS + i * 4u)"),
            "command entry data window guard")
        if cmd_entry.count(
                "dt_guest_readable(data, DT_CMD_DATA_FLAGS + 8u)") != 1:
            errors.append("command entry repeats the data range guard")

    for label, marker in (
            ("commit", "static int dt_command_commit("),
            ("autocast", "static int dt_command_try_autocast("),
            ("tap", "static int dt_command_tap_click("),
            ("pointer", "int dt_command_pointer(")):
        block = function_body(marker)
        if not block or "dt_command_button_at(" not in block or \
                "height, 1," not in block:
            errors.append(
                f"command {label} does not reuse the validated bar window")
    if dt.count("dt_command_entry(data, DT_CMD_ENTRY_RIGHT, 1)") != 2:
        errors.append("command right-entry read does not reuse the data window")
    if "dt_command_entry(data, DT_CMD_ENTRY_LEFT, 0)" not in dt:
        errors.append("command diagnostic entry read lost its data guard")

    cmd_finish = function_body("static void dt_command_finish(")
    if not cmd_finish:
        errors.append("command finish missing")
    else:
        require_order(
            cmd_finish,
            ("dt_context(&portrait_ctx)",
             "dt_grid_target_mode_window(portrait_ctx.ui, 1)"),
            "command portrait target-mode window reuse")
        if "dt_grid_target_mode(portrait_ctx.ui)" in cmd_finish:
            errors.append("command finish rechecks the portrait target range")

    inv_slot = function_body("static int dt_inventory_slot_at(")
    inv_finish_known = function_body("static void dt_inventory_finish(")
    if not inv_slot or not inv_finish_known:
        errors.append("inventory slot helper or finish missing")
    else:
        require_order(
            inv_slot,
            ("(!bar_window_ok && !dt_guest_readable(bar, DT_INV_ARRAY + 4u))",
             "dt_guest_readable(button, DT_INV_BUTTON_DATA + 4u)",
             "dt_console_rect_read_known(button"),
            "inventory slot known-window rect read")
        if "dt_console_rect_read(button" in inv_slot:
            errors.append("inventory slot repeats the button range guard")
        require_order(
            inv_finish_known,
            ("dt_inventory_slot_at(bar, ev->x, ev->y, width, height, 0, 0,",
             "dt_console_rect_read_known(dest_button"),
            "inventory finish destination rect reuse")
        if "dt_console_rect_read(dest_button" in inv_finish_known:
            errors.append("inventory finish repeats the destination range guard")

    inv_bar = function_body("static uint32_t dt_inventory_bar_from_ui(")
    inv_ctx = function_body("static int dt_inventory_context(")
    inv_alive = function_body("static int dt_inventory_bar_alive(")
    inv_finish = function_body("static void dt_inventory_finish(")
    if not inv_bar or not inv_ctx or not inv_alive or not inv_finish:
        errors.append("inventory UI-bar helper or caller missing")
    else:
        require_order(
            inv_bar,
            ("if (!ui || (!ui_window_ok &&",
             "!dt_guest_readable(ui, DT_UI_INFO_BAR + 4u)",
             "wc3_rd32g(ui + DT_UI_INFO_BAR)",
             "dt_guest_readable(infobar, DT_INFO_INVENTORY + 4u)",
             "wc3_rd32g(infobar + DT_INFO_INVENTORY)"),
            "inventory bar window guard")
        require_order(
            inv_ctx,
            ("dt_live_ui_ready(&ui)",
             "dt_grid_target_mode_window(ui, 1)",
             "dt_inventory_bar_from_ui(ui, 1)"),
            "inventory context reuse")
        if "dt_grid_targeting(" in inv_ctx:
            errors.append("inventory context rechecks target-mode range")
        require_order(
            inv_alive,
            ("dt_live_ui_ready(&ui)",
             "dt_inventory_bar_from_ui(ui, 1) == bar"),
            "inventory alive reuse")
        if "dt_inventory_bar_from_ui(ui, 1) == bar" not in inv_finish:
            errors.append("inventory finish re-probes the live UI bar")
    if "dt_inventory_live_bar(" in dt:
        errors.append("inventory re-reads DT_UI_GLOBAL for the bar")

    cmd_bar = function_body("static uint32_t dt_command_bar_from_ui(")
    cmd_ctx = function_body("static int dt_command_context(")
    if not cmd_bar or not cmd_ctx:
        errors.append("command UI-bar helper or context missing")
    else:
        require_order(
            cmd_bar,
            ("if (!ui || (!ui_window_ok &&",
             "!dt_guest_readable(ui, DT_UI_COMMAND_BAR + 4u)",
             "wc3_rd32g(ui + DT_UI_COMMAND_BAR)"),
            "command bar window guard")
        require_order(
            cmd_ctx,
            ("dt_guest_readable(DT_UI_GLOBAL, 4u)",
             "wc3_rd32g(DT_UI_GLOBAL)",
             "dt_guest_readable(ui, DT_UI_COMMAND_BAR + 4u)",
             "wc3_rd32g(ui + DT_UI_WORLD_FRAME)",
             "wc3_rd32g(ui + DT_UI_SELECT_MODE)",
             "dt_grid_target_mode_window(ui, 1)",
             "dt_command_bar_from_ui(ui, 1)"),
            "command context window reuse")
        if "dt_grid_targeting(" in cmd_ctx:
            errors.append("command context rechecks target-mode range")
        if "dt_command_live_bar(" in dt:
            errors.append("command re-reads DT_UI_GLOBAL for the bar")

    cmd_modes = function_body("static int dt_command_modes_read(")
    cmd_target = function_body("static int dt_command_targeting(")
    if not cmd_modes or not cmd_target:
        errors.append("command mode-window helper or targeting check missing")
    else:
        require_order(
            cmd_modes,
            ("dt_guest_readable(ui + DT_UI_ACTIVE_MODE,",
             "DT_UI_CAMERA_MODE + 4u - DT_UI_ACTIVE_MODE",
             "wc3_rd32g(ui + DT_UI_ACTIVE_MODE)",
             "wc3_rd32g(ui + DT_UI_SELECT_MODE)",
             "wc3_rd32g(ui + DT_UI_CAMERA_MODE)",
             "dt_ui_mode_read(ui, DT_UI_ACTIVE_MODE)",
             "dt_ui_mode_read(ui, DT_UI_SELECT_MODE)",
             "dt_ui_mode_read(ui, DT_UI_CAMERA_MODE)"),
            "command mode window guard")
        require_order(
            cmd_target,
            ("dt_guest_readable(DT_UI_GLOBAL, 4u)",
             "wc3_rd32g(DT_UI_GLOBAL)",
             "dt_command_modes_read(ui, &active, &select, &camera)"),
            "command targeting mode read")
        if "dt_ui_mode_read(" in cmd_target:
            errors.append("command targeting rechecks each mode field")

    hero_ptr = function_body("int dt_hero_pointer(")
    if hero_ptr:
        if "dt_grid_target_mode_window(ui, 1)" not in hero_ptr:
            errors.append("hero pointer does not reuse the validated UI window")
        if "dt_grid_target_mode(ui)" in hero_ptr:
            errors.append("hero pointer rechecks the target-mode range")

    if errors:
        for line in errors:
            print(f"direct-touch-wiring: {line}", file=sys.stderr)
        return 1
    print("direct-touch-wiring: reset, grid, tap/long plan and portrait order kept")
    return 0


def test_inventory_gesture() -> int:
    """T0: inventory gate and release stay on the exact native click path."""
    errors: list[str] = []
    hle = read_dt_executor()
    hle_h = (ROOT / "runtime/hle/android/direct_touch/hle_direct_touch.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    controls = (ROOT / "runtime/platform/android/controls/controls.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    host = (ROOT / "apps/android_gameactivity/src/main/cpp/host_shell.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")

    # Phase 1 routes all three pump boundaries through dt_snapshot_all(),
    # which owns the inventory snapshot call.  Keep the three call sites plus
    # the definition and verify the inventory snapshot remains inside it.
    if hle.count("dt_snapshot_all(") < 4:
        errors.append("inventory snapshot is not published from idle/service/final")
    else:
        snapshot = hle.split("void dt_snapshot_all(", 1)
        snapshot_body = snapshot[1].split("\n}\n", 1)[0] if len(snapshot) == 2 else ""
        if "dt_inventory_snapshot(" not in snapshot_body:
            errors.append("snapshot_all does not publish the inventory rect")
    if "int wc3_hle_direct_touch_inventory_rect(" not in hle:
        errors.append("inventory rect read function missing")
    if "int wc3_hle_direct_touch_inventory_rect(" not in hle_h:
        errors.append("inventory rect declaration missing")
    if "dt_inventory_publish(0.0f, 0.0f, 0.0f, 0.0f);" not in hle:
        errors.append("inventory snapshot is not cleared")

    finish = hle.split("void dt_inventory_finish(", 1)
    if len(finish) != 2:
        errors.append("inventory finish missing")
    else:
        body = finish[1].split("\n}\n", 1)[0]
        if "wc3_dt_inventory_release(" not in body:
            errors.append("inventory finish bypasses the pure release rule")
        if "dt_inventory_hud_contains(" not in body:
            errors.append("inventory finish has no HUD exclusion")
        # The release posts exactly one confirming click.  The taking right
        # click belongs to the move that leaves the source slot, and the
        # release must not re-read the slot contents or the target mode: a
        # real drag has already emptied the slot and turned the mode on.
        if "dt_native_right_click(" in body:
            errors.append("inventory finish still pairs the clicks on UP")
        if "dt_native_left_click(" not in body:
            errors.append("inventory finish posts no confirming click")
        if "dt_inventory_slot_at(bar, down_x, down_y" in body:
            errors.append("inventory finish re-validates the source slot")

    hud = hle.split("int dt_inventory_hud_contains(", 1)
    if len(hud) != 2:
        errors.append("inventory HUD exclusion missing")
    else:
        block = hud[1].split("\n}\n", 1)[0]
        if "dt_field_hud_contains(nx, ny)" not in block:
            errors.append("inventory HUD exclusion bypasses the gated field HUD rects")
        for name in ("g_command_snapshot", "g_inventory_snapshot",
                     "g_grid_snapshot", "g_minimap_snapshot",
                     "g_minimap_panel_snapshot", "g_portrait_snapshot",
                     "g_beacon_snapshot"):
            if name in block:
                errors.append(f"inventory HUD exclusion reads raw snapshot {name}")

    pointer = hle.split("int dt_inventory_pointer(", 1)
    if len(pointer) != 2:
        errors.append("inventory pointer handler missing")
    else:
        block = pointer[1].split("\n}\n", 1)[0]
        if "WC3_DIRECT_TOUCH_ROUTE_NATIVE" not in block:
            errors.append("inventory pointer does not require the NATIVE route")
        if "height, 1, 1, NULL)" not in block:
            errors.append("inventory press does not require an occupied slot")
        if "dt_native_right_click(" not in block:
            errors.append("inventory pointer never takes the item")
        if "dt_native_move(" not in block:
            errors.append("inventory drag does not follow the finger")
        if "inv-recycle" not in block:
            errors.append("inventory pointer never closes a recycled contact")

    route = controls.split("static Wc3DirectTouchRoute direct_touch_route_for(", 1)
    if len(route) != 2:
        errors.append("controls route resolver missing")
    else:
        block = route[1]
        gate = block.find("direct_touch_inventory_contains(x, y)")
        field = block.find(
            "if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&\n"
            "        direct_touch_field_contains(x, y))")
        if gate < 0:
            errors.append("controls route misses the inventory gate")
        elif field < 0 or gate > field:
            errors.append("inventory gate is not checked before the field")
    if "void controls_set_direct_touch_inventory_gate(" not in controls:
        errors.append("inventory gate setter missing")
    if "controls_set_direct_touch_inventory_gate(" not in host:
        errors.append("host does not wire the inventory gate")

    if errors:
        for line in errors:
            print(f"inventory-gesture: {line}", file=sys.stderr)
        return 1
    print("inventory-gesture: NATIVE gate, occupied source, pure release rule")
    return 0


def test_hero_target() -> int:
    """T0: hero-bar slots are gated natively and target through 0x50065."""
    errors: list[str] = []
    hle = read_dt_executor()
    hle_h = (ROOT / "runtime/hle/android/direct_touch/hle_direct_touch.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    controls = (ROOT / "runtime/platform/android/controls/controls.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    controls_h = (ROOT / "runtime/platform/android/controls/controls.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    host = (ROOT / "apps/android_gameactivity/src/main/cpp/host_shell.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")

    snapshot = hle.split("void dt_snapshot_all(", 1)
    snapshot_body = snapshot[1].split("\n}\n", 1)[0] if len(snapshot) == 2 else ""
    if "dt_hero_snapshot(" not in snapshot_body:
        errors.append("snapshot_all does not publish the hero-bar rect")
    if "int wc3_hle_direct_touch_hero_rect(" not in hle:
        errors.append("hero rect read function missing")
    if "int wc3_hle_direct_touch_hero_rect(" not in hle_h:
        errors.append("hero rect declaration missing")
    if "dt_hero_publish(0.0f, 0.0f, 0.0f, 0.0f);" not in hle:
        errors.append("hero snapshot is not cleared")

    # The hero bar is a HUD frame in the fixed 0.8x0.6 DDC space: its slot
    # rect must use the same console scale as the portrait/minimap/beacon.
    hero_at = hle.split("static uint32_t dt_hero_unit_at(", 1)
    if len(hero_at) != 2:
        errors.append("hero hit-test missing")
    else:
        block = hero_at[1].split("\n}\n", 1)[0]
        if "dt_live_ui_ready_field(&ui, DT_UI_HERO_BAR)" not in block:
            errors.append("hero hit-test does not share the UI window check")
        if "dt_guest_readable(ui + DT_UI_HERO_BAR" in block:
            errors.append("hero hit-test repeats the UI hero-bar guard")
        if "dt_console_rect_read_known(slot" not in block:
            errors.append("hero hit-test does not apply the DDC scale")
        if "dt_console_rect_read(slot" in block:
            errors.append("hero hit-test repeats the slot range guard")
        if "dt_frame_rect_read(" in block:
            errors.append("hero hit-test bypasses the DDC scale")
        if "DT_HERO_SLOT_VISIBLE" not in block:
            errors.append("hero hit-test ignores the slot visibility flag")

    pointer = hle.split("int dt_hero_pointer(", 1)
    if len(pointer) != 2:
        errors.append("hero pointer handler missing")
    else:
        block = pointer[1].split("\n}\n", 1)[0]
        if "WC3_DIRECT_TOUCH_ROUTE_NATIVE" not in block:
            errors.append("hero pointer does not require the NATIVE route")
        if "dt_grid_target_mode_window(ui, 1)" not in block:
            errors.append("hero pointer does not gate on a live target mode")
        if "dt_grid_target_mode(ui)" in block:
            errors.append("hero pointer rechecks the target-mode range")
        if "dt_grid_target(" not in block:
            errors.append("hero pointer bypasses the 0x50065 target path")

    route = controls.split("static Wc3DirectTouchRoute direct_touch_route_for(", 1)
    if len(route) != 2:
        errors.append("controls route resolver missing")
    else:
        block = route[1]
        gate = block.find("direct_touch_hero_contains(x, y)")
        field = block.find(
            "if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&\n"
            "        direct_touch_field_contains(x, y))")
        if gate < 0:
            errors.append("controls route misses the hero gate")
        elif field < 0 or gate > field:
            errors.append("hero gate is not checked before the field")
    if "void controls_set_direct_touch_hero_gate(" not in controls:
        errors.append("hero gate setter missing")
    if "Wc3DirectTouchHeroRectGate" not in controls_h:
        errors.append("hero gate type missing")
    if "controls_set_direct_touch_hero_gate(" not in host:
        errors.append("host does not wire the hero gate")

    for policy in ("DT_RESET_FULL", "DT_RESET_PAUSE", "DT_RESET_STALE"):
        chunk = hle.split(f"case {policy}:", 1)
        if len(chunk) != 2 or "dt_hero_reset();" not in chunk[1].split(
                "break;", 1)[0]:
            errors.append(f"hero gesture is not reset in {policy}")

    if errors:
        for line in errors:
            print(f"hero-target: {line}", file=sys.stderr)
        return 1
    print("hero-target: NATIVE gate, DDC-scaled slots, 0x50065 target")
    return 0


def test_group_chord() -> int:
    """T0: a group-button swipe is add-to-group, never store."""
    errors: list[str] = []
    controls = (ROOT / "runtime/platform/android/controls/controls.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    vendor_lp = (ROOT / "third_party/winlator-input/core/long_press.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    profile = (ROOT / "apps/android_gameactivity/app/src/main/assets/Warcraft 3.icp").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")

    # The adapter must let Shift beat Ctrl when a gesture batch resolves
    # both modifiers; a later Ctrl must not downgrade add to store.
    chunk = controls.split("int chord_action = 0;", 1)
    if len(chunk) != 2:
        errors.append("group chord action resolution missing")
    else:
        block = chunk[1].split("if (has_digit) chord_action = digit_action;", 1)[0]
        if "if (action == 2) digit_action = 2;" not in block:
            errors.append("gesture Shift does not outrank long-press Ctrl")
        if "digit_action != 2" not in block:
            errors.append("Ctrl may downgrade an add-to-group chord")

    if "TOUCH_BIT_LONG_PRESS_DEFERRED" not in vendor_lp:
        errors.append("long press is not deferred for gesture buttons")

    selection = (ROOT / "runtime/features/selection.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    if "#define SEL_STRUCT_CAP 40u" not in selection:
        errors.append("selection profile no longer has a 40-unit structural cap")
    if "sel_refuse_cap" not in selection or "abort();" not in selection:
        errors.append("selection profile no longer fails closed on an unsupported cap")
    parse = selection.split("static uint32_t sel_parse_cap(", 1)
    if len(parse) != 2 or "value[0] == '1'" in parse[1].split("\n}\n", 1)[0]:
        errors.append("selection profile still accepts cap=12")
    if "wc3_selection_boot_check" not in selection:
        errors.append("selection profile boot check missing")

    ws2_hle = (ROOT / "runtime/hle/win32/ws2_32/ws2_32_hle.c").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    ws2_core = (ROOT / "runtime/hle/win32/ws2_32/ws2_32_core.h").read_text(
        encoding="utf-8", errors="replace").replace("\r\n", "\n")
    ws2_all = ws2_hle + "\n" + ws2_core
    if "WC3_SELECTION_PROFILE" not in ws2_all or "WSAEACCES" not in ws2_all:
        errors.append("selection profile network guard missing")
    for call in ("socket", "bind", "connect", "listen", "accept", "sendto",
                 "AcceptEx"):
        if f'WC3_SEL_NET_REFUSE(c, "{call}")' not in ws2_all:
            errors.append(f"selection profile does not refuse {call}")
    if "WC3_SEL_NET_REFUSE(c, is_send ? \"WSASend\" : \"WSARecv\")" not in ws2_all:
        errors.append("selection profile does not refuse WSASend/WSARecv")

    hle = read_dt_executor()
    if "#define DT_GROUP_SET_MAX     40u" not in hle:
        errors.append("group merge still uses the original 12-unit cap")
    merge = hle.split("static void dt_group_merge_set(", 1)
    if len(merge) != 2:
        errors.append("group merge helper missing")
    else:
        block = merge[1].split("\n}\n", 1)[0]
        if "live_count >= DT_GROUP_SET_MAX" not in block:
            errors.append("group merge does not clamp to the structural cap")
        if "live_array = wc3_rd32g(dst + DT_GROUP_SET_ARRAY)" not in block:
            errors.append("group merge reuses a stale vector pointer after grow")
        if "wc3_rd32g(live_array + j * 4u)" not in block:
            errors.append("group merge duplicate check reads the stale array")
        if "src_count && (!src_array" not in block:
            errors.append("group merge rejects an empty selection set")
        if "dst_count && (!dst_array" not in block:
            errors.append("group merge rejects an empty group set")
        if "live_count && (!live_array" not in block:
            errors.append("group merge cannot append to an empty group set")
        if "group-add-bad-count" not in block:
            errors.append("group merge failure is not traced")

    signal = hle.split("} else if (action == 2u)", 1)
    if len(signal) != 2:
        errors.append("Shift group path missing")
    else:
        block = signal[1].split("\n    }\n    dt_scratch_free(set);", 1)[0]
        if "DT_FN_EXPORT_GROUP, 2, group_args" not in block:
            errors.append("Shift does not start the union with the group")
        if "dt_group_merge_set(c, set, selection_set)" not in block:
            errors.append("Shift does not merge the selection into the group")
        if block.find("DT_FN_EXPORT_GROUP") > block.find("DT_FN_EXPORT_SELECT"):
            errors.append("Shift exports the selection before the group")

    for group in range(1, 8):
        if f'"KEY_{group}","MOD_CTRL"' not in profile:
            errors.append(f"group {group} has no Ctrl store long press")
        if f'"KEY_{group}","MOD_SHIFT"' not in profile:
            errors.append(f"group {group} has no Shift add gesture")

    if errors:
        for line in errors:
            print(f"group-chord: {line}", file=sys.stderr)
        return 1
    print("group-chord: swipe adds, long press stores")
    return 0

def test_pass5_build_guards() -> int:
    """O-52/O-55: native TLS, mandatory relift, no SoftFloat, hardening on."""
    cmake = (ROOT / "CMakeLists.txt").read_text(
        encoding="utf-8", errors="replace")
    legacy = (ROOT / "cmake" / "Wc3LegacyBoot.cmake").read_text(
        encoding="utf-8", errors="replace")
    build_app = (ROOT / "tools" / "android" / "build_app.ps1").read_text(
        encoding="utf-8", errors="replace")
    build_apk = (ROOT / "tools" / "android" / "build_apk.ps1").read_text(
        encoding="utf-8", errors="replace")
    thin_gen = ROOT / "runtime" / "hle" / "d3d9" / "d3d9_thin_gen.cpp"
    thin_hw = ROOT / "runtime" / "hle" / "d3d9" / "d3d9_thin_gen_hw.cpp"
    problems: list[str] = []

    if "set(_wc3_native_tls_default ON)" not in cmake:
        problems.append("CMake does not default native TLS ON for products")
    if "WC3_SOFTFLOAT_CONTEXT" in cmake:
        problems.append("CMake still exposes the SoftFloat context option")
    if "wc3_softfloat" in legacy:
        problems.append("Wc3LegacyBoot.cmake still references wc3_softfloat")
    softfloat_gate = ROOT / "cmake" / "CheckNoSoftFloat.cmake"
    if ("CheckNoSoftFloat.cmake" not in cmake or
            not softfloat_gate.is_file() or
            "no_softfloat_symbols" not in softfloat_gate.read_text(
                encoding="utf-8", errors="replace")):
        problems.append("CMake is missing the post-link no_softfloat gate")
    if "SoftFloat was removed from the product" not in legacy:
        problems.append("Wc3LegacyBoot.cmake does not reject the legacy corpus")
    hardening = ('option(WC3_HOST_HARDENING\n'
                 '       "Keep NDK stack-protector and Fortify on non-corpus '
                 'targets" ON)')
    if hardening not in cmake:
        problems.append("CMake does not keep hardening ON by default")
    if "-fno-emulated-tls" not in cmake:
        problems.append("CMake does not wire native ELF TLS")
    if "        -fno-stack-protector\n" not in cmake:
        problems.append("CMake does not wire the O-55 opt-out")

    for needle in (
        "$nativeTlsValue = 'ON'",
        '"-DWC3_NATIVE_TLS=$nativeTlsValue"',
        "$hostHardeningValue = if ($NoHostHardening) { 'OFF' } else { 'ON' }",
        '"-DWC3_HOST_HARDENING=$hostHardeningValue"',
        "$isDebug = $Variant -eq 'debug'",
        'Write-Host "[app] debug $isDebug"',
    ):
        if needle not in build_app:
            problems.append(f"build_app.ps1 missing {needle}")
    if "WC3_SOFTFLOAT_CONTEXT" in build_app:
        problems.append("build_app.ps1 still configures SoftFloat context")
    if "$nativeParams['NoHostHardening'] = $true" not in build_apk:
        problems.append("build_apk.ps1 missing NoHostHardening forwarding")
    if "$nativeParams['NativeTls']" in build_apk:
        problems.append("build_apk.ps1 still requires a NativeTls switch")

    if not thin_hw.is_file():
        problems.append("d3d9_thin_gen_hw.cpp is missing; thin_method_hw split lost")
    else:
        if "int thin_method_hw(" not in thin_hw.read_text(
                encoding="utf-8", errors="replace"):
            problems.append("d3d9_thin_gen_hw.cpp does not define thin_method_hw")
        if "int thin_method_hw(" in thin_gen.read_text(
                encoding="utf-8", errors="replace"):
            problems.append("d3d9_thin_gen.cpp still defines thin_method_hw")
    if ('"${WC3_ROOT}/runtime/hle/d3d9/d3d9_thin_gen_hw.cpp"'
            not in legacy):
        problems.append("Wc3LegacyBoot.cmake does not build the thin split part")

    if problems:
        for problem in problems:
            print(f"pass5_build_guards: {problem}", file=sys.stderr)
        return 1
    print("pass5_build_guards: native TLS, relift required, no SoftFloat")
    return 0

def _format_keys(literal: str) -> list[str]:
    """The `key=` tokens of a printf/regex literal, in order.

    The name class has to include `_`: without it `merge_elems=` reads as
    `elems` on both sides and a drift between `elems` and `merge_elems` would
    still compare equal.
    """
    return re.findall(r"([A-Za-z_][A-Za-z0-9_]*)=", literal)


# Emitters live in C/C++ and the reader in Python, so the only thing that can
# keep them honest is the text of the format string on one side and the named
# fields of the pattern on the other.  Each row is one measurement source:
# without it the capture silently loses a whole family of numbers.
PROBE_CONTRACTS = (
    ("frames", "runtime/hle/android/hle_android_part05.h",
     '"[perf] frames=', "FRAMES = re.compile(", None),
    ("setstream", "runtime/hle/d3d9/d3d9_thin.cpp",
     '"setstream ', "SETSTREAM = re.compile(", "SET_KINDS = ("),
    ("audio", "runtime/platform/android/platform_android_audio.h",
     '"[wc3audio] mix ', "AUDIO = re.compile(", None),
    # The qsort line is the only source of the W1b path split.  It sits last in
    # the dump's format string, so the literal actually ends there and this
    # scanner can bound it; the disp/guest_ok families share the earlier
    # literals and would need a different split to be checked the same way.
    ("qsort", "runtime/diag/wc3_perf_counters.c",
     '"[perf] qsort calls=', "QSORT = re.compile(", None),
)


def _literal_keys(text: str, start_marker: str) -> list[str] | None:
    """`key=` tokens of the C string literal starting at `start_marker`.

    The formats are split over adjacent literals for line width, so the span
    runs to the `",` that closes the argument rather than to the first quote.
    """
    start = text.find(start_marker)
    if start < 0:
        return None
    end = text.find('",', start)
    if end < 0:
        return None
    return _format_keys(text[start:end])


def _check_probe_contracts(script: Path) -> int:
    """Every device probe and the summariser must agree on the field order.

    A renamed or reordered field does not fail loudly on a device: the capture
    simply loses that family and the number reads as "the probe never fired".
    Checking the text costs nothing and runs on every T0 pass.
    """
    parser_src = script.read_text(encoding="utf-8")
    problems = []
    for name, relpath, marker, anchor, tuple_anchor in PROBE_CONTRACTS:
        emitter = ROOT / relpath
        if not emitter.is_file():
            print(f"perf log summary: unavailable ({name} emitter missing)")
            continue
        text = emitter.read_text(encoding="utf-8", errors="replace")
        emitted = _literal_keys(text, marker)
        if emitted is None:
            problems.append(f"{name}: no {marker!r} literal in {relpath}")
            continue
        block = parser_src.find(anchor)
        if block < 0:
            problems.append(f"{name}: parser has no {anchor!r}")
            continue
        stop = parser_src.find(")\n", block)
        parsed = _format_keys(parser_src[block:stop])
        ok = True
        if not emitted:
            problems.append(f"{name}: emitter literal has no fields")
            ok = False
        elif emitted != parsed:
            problems.append(f"{name}: fields drifted, probe {emitted} vs "
                            f"summariser {parsed}")
            ok = False
        if ok and tuple_anchor:
            # The pattern may read a kind whose name the collector does not
            # know: `zip()` would then drop it without a word.
            kinds_block = parser_src.find(tuple_anchor)
            stop = parser_src.find(")\n", kinds_block)
            kinds = re.findall(r'"([A-Za-z0-9_]+)"',
                               parser_src[kinds_block:stop])
            if kinds != parsed:
                problems.append(f"{name}: {tuple_anchor!r} is {kinds}, "
                                f"pattern reads {parsed}")
                ok = False
        if ok:
            print(f"perf log summary: {name} contract {emitted}")
    if problems:
        for line in problems:
            print(f"perf log summary: FAILED {line}")
        return 1
    return 0


def test_thin_split() -> int:
    """The generated D3D9 thin bridge is split for R4 and can be re-split."""
    return run([sys.executable, str(ROOT / "tools" / "split_d3d9_thin_gen.py"),
                "--check", "--self-test"])


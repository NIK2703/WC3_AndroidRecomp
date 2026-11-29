# Direct-touch debugging: state after rev 56

## Failed attempts (do not repeat)

1. rev 52 — read `CGameUI+0x41C` as a `CFrame`; result: `panel=63280A98`, rect unreadable, haptic unchanged.
2. rev 53 — scan global frame registry `[0x6FCE3BA4]/[0x6FCE3B9C]` for id `0x47`; result: SIGSEGV at `0x100FFFF0C` in `dt_frame_by_id` on map start.
3. rev 54 — read panel object's `+0xB4` and search direct children by `+0xC`; result: `frame=none`, `have_button=0`, `minimap-input` unchanged.
4. rev 55 — remove registry scan (crash fixed) but add `wc3_guest_range_ok()` to `hle_android_guest_committed()`; result: `dt_guest_readable(ui,…)` false, gate collapsed to NATIVE, world touches became raw selection.
5. rev 56 — revert that guard; gate is FIELD again. User still reports “not fixed”.

## False assumptions found

- “Quick-swipe selection is a routing bug.” Fresh rev 56 logs show `gate => FIELD`, `FIELD_CAMERA_BEGIN/MOVE/END`, `field-camera-begin/end` with mode-neutral, and no TAP for the swipe. The recognizer does the right thing.
- “`+0xC` of a frame child is a small frame ID.” Fresh `beacon-child` dump shows values `0x418E013C`, `0x41AB017C`, `0x4193013C`, `0x41FF016C` — pointer-like, and one of them is exactly `CMinimap+0xB4`. So `+0xC` is not the ID field.
- “Reading `panel+0xB4` gives the minimap panel frame.” `minimap-input` is still the old `0.0094,0.7817..0.1488,0.9931`; the panel rect never got published.
- “The global registry is an ID index.” `L_6F111410` is a release/destruction loop over a count, not a name→frame lookup.

## Evidence files

- `/data/user/0/com.termux/files/usr/tmp/wc3_rev56_live/touch_trace.txt`
- `/data/user/0/com.termux/files/usr/tmp/wc3_rev56_live/dt_trace.txt`
- `/data/user/0/com.termux/files/usr/tmp/wc3_rev56_live/wc3_log_debug.txt`

Key lines: `beacon-frame id=00000047 ... frame=none`, `beacon-child root=63350B4C ... id=4193013C rect=0`, `rects[idle] minimap-input=1(0.0094,0.7817..0.1488,0.9931)`, `gate => FIELD`, `FIELD_CAMERA_BEGIN/MOVE/END`.

## Static findings after rev 56 (server restart session)

- `0x6F111070` (native frame hit test) proves the `CFrame+0x40` child list is
  a linked list of **nodes**: `node+8` = next, `node+0xC` = child frame
  pointer, `node+0x10` = edge mask.  Rev 54's `dt_frame_find_id` treated the
  node as a frame and its `+0xC` as an ID; that is why the dump showed
  pointer-like values and `rect=0`.
- `0x6F35E01A` stores the result of the `"MinimapSignal"` name lookup in
  `CGameUI+0x484`, **not** `+0x440`.  `0x6F36195F` is the native event case
  that compares the message ID to `[ui+0x484]` and then calls the beacon
  action (`0x6F363BB0`).  The old `+0x440` slot is a different control; the
  previous analysis of `0x6F36F870` as the signal handler was wrong.
- The panel container at `CGameUI+0x41C` embeds its frame at `+0xB4`.  A
  layout container can have a clear visible flag while its rect is live, so
  `dt_minimap_panel_snapshot()` must use `dt_frame_rect_read()` (no visible
  gate) and let `wc3_dt_minimap_panel_plausible()` reject bad rects.

## Edits made (not built, not installed)

`runtime/hle/android/hle_direct_touch.c` only:
- `DT_UI_MINIMAP_SIGNAL` changed from `0x440` to `0x484`.
- Child-list traversal now follows `node+0xC` to the child frame and
  `node+0x8` to the next node; added `DT_FRAME_NODE_*` defines and
  `dt_control_has_id()` bounded ID match.
- Panel rect read without the visibility gate.
- Debug logs now show `id484`, `id440`, node/child frame, rect, and ID match.

`clang -fsyntax-only -DWC3_DEBUG=1 -DWC3_DEBUG_INPUT=1` passes with the
project include paths.  No build was run and no binary was installed.

## User-confirmed symptom (after this session)

"The upper part of the minimap only moves when the finger starts moving after a
long tap; the beacon button only responds to a long tap; dragging the beacon
onto the minimap does not place a signal — world gestures dominate the minimap
and its buttons."

This matches the published gates exactly:
- rev 56 `minimap-input` top is `0.7817` (command-card top), while the
  beacon/button row is around `0.77`.  A touch there routes `FIELD`, so a
  quick swipe pans the **world** camera; a long press becomes a native select
  click, which happens to activate the native signal button on release.
- `have_button=0` on every log line, so `dt_beacon_pointer()` never claims a
  button-origin drag; the gesture is treated as a minimap/native drag.
- `dt_native_defer_pointer()` also excludes only `on_minimap` from the field
  deferral, so the same strip above the published rect becomes a deferred
  field tap.

Fix path (already applied in the working tree, see above):
1. publish the full panel rect with `dt_frame_rect_read()`;
2. resolve `MinimapSignal` at `CGameUI+0x484`, follow `node+0xC` to the child
   frame, and match the ID (plus the constructor name pointer) in the control;
3. union the beacon rect into `minimap-input`;
4. route beacon rect to NATIVE before the minimap gate, so `dt_beacon_pointer`
   sees the DOWN and owns the drag.

## Build/install (rev57)

User explicitly ordered `собери и установи дебаг со всеми изменениями`.
Command:
`bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`

Result: BUILD SUCCESSFUL, `Performing Streamed Install / Success`.
- log: `build/android_app/debug-build-install-20261126-rev57.log`
- apk: `build/android_app/wc3-debug.apk` (178837017 bytes)
- so: `build/android_app/debug/cmake/libwc3gameactivity.so` (160433688 bytes)
- device: `versionCode=2`, `versionName=0.1.1-debug`,
  `lastUpdateTime=2026-11-26 12:18:52`
- distcc stayed enabled (`workers=pc local=8 remote=4 jobs=12`), no
  `WC3_DIST_AUTO=0`.

## Still required

1. Ask which symptom remains: beacon does not fire / minimap haptic /
   camera does not visually move / selection appears.  The rev 56 logs prove
   `FIELD_CAMERA_BEGIN/MOVE/END` are emitted, so if the camera does not move
   the next suspect is `dt_camera_pan_apply()`, not route policy.
2. On explicit user command, build debug and inspect: `beacon-frame
   id484=… frame=<nonzero>`, `beacon-child … frame=<nonzero> id=1`,
   `minimap-input` larger than `0.0094,0.7817..0.1488,0.9931`,
   `beacon-up … from_button=1`, `beacon-place-minimap`, and no haptic on a
   panel-edge tap.
3. If `id484` does not match any child, dump raw dwords of the matched
   control object around the matched offset to pin the ID field.

## Correction after rev57 log review

`CMinimap+0x484` is **not** the signal control: it is `"UnitCenter"` (stored
by `0x6F35E01A`, compared by `0x6F36195F`, acted on by `0x6F363BB0`).  The
work tree now uses `CGameUI+0x440` again.  Native initializer `0x6F367B43`
shows the whole ID table: `+0x42C QuickSave`, `+0x430 QuickLoad`,
`+0x434 QuickHelp`, `+0x438 QuickOptions`, `+0x43C QuickQuit`,
`+0x440 MinimapSignal`, `+0x444 MinimapTerrain`, `+0x448 MinimapColors`,
`+0x44C MinimapCreeps`, `+0x450 FormationToggle`; the strings live at
`0x6FAB9EA8..0x6FAB9F28`.  Runtime ID values (older log): `440=0x47`.

Frame-tree facts confirmed from the lifted code and rev56/rev57 logs:
- A control object embeds its CFrame at `object+0xB4`; the control's child
  list is `[frame+0x40]`, a node list with `node+0x8 = next`,
  `node+0xC = child frame`, `node+0x10 = edge mask`.  `node+0xC` is a pointer,
  never an ID.  The global-frame-registry scan stays removed (it crashed at
  map start).
- `CFrame` ctor `0x6F0EADB0` writes arg2 to `+0x24` and arg3 to `+0xA8`;
  `0x6F110180` initializes the hit-testable control at `+0xB4` with rect
  `+0x44/+0x48/+0x4C/+0x50`, visible `+0x54`, and `+0x40` as its child-list
  sentinel (`~(frame+0x3C)` when empty).
- The panel at `[CGameUI+0x41C]` has exactly four child frames
  (`0x418E013C`, `0x41AB017C`, `0x4193013C` = `CMinimap+0xB4`,
  `0x41FF016C`).  `CMinimap+0xB4` itself has **no** children.  Therefore the
  signal button is either one of those panel children or a CGameUI-level
  frame; the current DFS searches the panel, minimap and UI roots.
- `0x6F3A1C60` is `CTimeOfDayIndicator`, not the minimap image; the earlier
  note that it constructs the minimap image was wrong.  The FDF is loaded
  from `UI\FrameDef\FrameDef.toc`; a read-only MPQ reader was built in
  `/data/user/0/com.termux/files/usr/tmp/opencode/mpqx.py` for further data
  research (not part of the product).

Current work-tree changes (not yet built):
- revert to `DT_UI_MINIMAP_SIGNAL = 0x440`;
- correct node/child traversal in `dt_frame_find_id()` and child logging;
- match the control by constructor name (`MinimapSignal`,
  `MinimapSignalButton`, `MiniMapSignalButton`) at `+0xA8`/`+0x24`, plus the
  numeric ID anywhere in the bounded frame object;
- add the `CGameUI+0xB4` subtree as a third DFS root;
- keep panel rect publication without a visibility gate and union the beacon
  rect into `minimap-input`.

`clang -fsyntax-only -DWC3_DEBUG=1 -DWC3_DEBUG_INPUT=1` passes.

## Build/install (rev58)

User explicitly ordered `собери и установи дебаг со всеми изменениями`.
Command:
`bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`

Result: BUILD SUCCESSFUL, `Performing Streamed Install / Success`.
- so: `build/android_app/debug/cmake/libwc3gameactivity.so` (160432208 bytes)
  SHA-256 `bd66e73f63f0e10055cb812879f2c4efebba558346589dc4a3cf1c1af463020a`
- apk: `build/android_app/wc3-debug.apk` (178835537 bytes), SHA-256
  `686d4cfd11ee8a851050766b808324e55787d93616046624b55b1adff9d0ee36`
- the APK's `lib/arm64-v8a/libwc3gameactivity.so` hashes to the same
  `bd66e73f...` as the built SO, so the installed binary matches the tree.
- device: `versionCode=2`, `versionName=0.1.1-debug`,
  `lastUpdateTime=2026-11-26 14:00:11`
- distcc stayed enabled (`workers=pc local=8 remote=4 jobs=12`,
  `pc target=10.124.100.62:39559`); no `WC3_DIST_AUTO=0`.

Next: pull fresh rev58 logs after the user exercises the minimap/beacon, then
check `beacon-frame ... frame=<nonzero>`, `beacon-child ... match=1`,
`beacon-down ... on_button=1`, `beacon-up ... from_button=1`,
`beacon-place-minimap`, expanded `minimap-input`, no haptic on the panel edge,
and selection only on long tap.

## Rev59 static verification (no build/install)

Native layout proof:
- `0x6F36D890` creates five CFrames at `[CGameUI+0x408..0x418]`; `+0x408` is
  MinimapSignal and gets the `MiniMapSignalButton*` textures at `D9A1..D9EA`.
  They are children of the `+0x3D4` container under `+0x428` SimpleConsole.
- Anchor type 6 = BOTTOMLEFT; signal x=0.154375, y=0.14375, w=0.023125,
  h=0.020625.  Type 8 = BOTTOMRIGHT (command bar: matches the published
  `command=0.7727,0.7817..0.9908,0.9967` exactly after the 0.8/0.6 scale).
- `hle_keyboard_rect_from_ddc()` documents the authoritative transform:
  every UI frame rect is in the fixed 0.8x0.6 DDC space (`0x6F193532`),
  surface x = x/0.8, surface top = 1 - maxY/0.6.
- Consequence: the beacon button is `0.1930,0.7260..0.2219,0.7604`; the map
  image is `0.0118,0.7583..0.1860,0.9885`; the portrait is
  `0.2594,0.8063..0.3719,0.9490`; `minimap-input` becomes
  `0.0118,0.7260..0.2219,0.9885`, with no portrait/button overlap.
- The old unscaled map/portrait published rects were too small and too low;
  the button column fell under the portrait gate and the panel edge leaked to
  FIELD.  Fixed: `dt_minimap_snapshot()`, `dt_portrait_snapshot()` and
  `dt_minimap_panel_snapshot()` now use the console/DDC readers.
- DFS/id-scan removed; no references to `dt_frame_find_id`,
  `dt_control_has_id`, `dt_guest_string_is` or `beacon-child` remain.
- `clang -fsyntax-only -DWC3_DEBUG=1 -DWC3_DEBUG_INPUT=1` passes;
  `git diff --check` clean.  No build/install was run.
- Still needs a user-ordered rev59 debug build + fresh logs to confirm
  `beacon-frame button=<nonzero> rect=1`, `beacon-down ... on_button=1`,
  `beacon-place-minimap`, expanded `minimap-input`, no haptic at the edge,
  and selection only on long tap.

## Build/install (rev59)

User explicitly ordered `собери и установи дебаг со всеми изменениями`.
Command:
`bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`

Result: BUILD SUCCESSFUL (58 s), `Performing Streamed Install / Success`.
- so: `build/android_app/debug/cmake/libwc3gameactivity.so` (160420688 bytes)
  SHA-256 `2c54d6f1a225a1d2a9c06720ffcdae6acb673fbc6a592858e502f65ea7bd3e34`
- apk: `build/android_app/wc3-debug.apk` (178824017 bytes), SHA-256
  `1bcc86af143c1a7ec2b07aab1c9e4403e38cfc30d63f3c233e69e817f919b680`
- APK's `lib/arm64-v8a/libwc3gameactivity.so` hashes to the same
  `2c54d6f1...` as the built SO.
- device: `versionCode=2`, `versionName=0.1.1-debug`,
  `lastUpdateTime=2026-11-26 15:26:05`.
- distcc stayed enabled (`workers=pc local=8 remote=4 jobs=12`,
  `pc target=10.124.100.62:37381 slots=4`); zero `WC3_DIST_AUTO=0` in the log.
- `hle_direct_touch.c` object rebuilt by ccache; manifest audits all CONSISTENT;
  `no_softfloat_symbols: clean`.

Next: pull fresh rev59 logs after exercising the minimap/beacon and check the
signals listed in the previous section.

## Rev59 beacon vertical mirror fix (source only)

User-confirmed: everything works except the beacon signal appears mirrored
about the map's horizontal centre (top release lands at the bottom, and vice
versa).  Native `0x6F3B0A30` AddSignal reads CMinimap+0x644..0x650 as CRect
`{minY, minX, maxY, maxX}` in DDC space (Y grows upward) and clamps `sy` to
`[minY, maxY]`.  `wc3_dt_minimap_local_point()` expects a surface top-left
rect/Y-down fraction, so passing the release fraction straight through mapped
surface top -> minY (bottom) and surface bottom -> maxY (top).

Fix: added `wc3_dt_minimap_ddc_local_point()` in the intent header, which
mirrors the fraction inside the frame (`frame_top + frame_bottom - ny`) and
reuses the same clamp/fraction math; `dt_beacon_place_minimap()` now uses it.
The pointer-phase call site keeps `wc3_dt_minimap_local_point()` unchanged.
Added T0 regression assertions (top -> maxY, bottom -> minY, centre unchanged)
in `tests/direct_touch_test.c`.

`clang -fsyntax-only` passes for both files; `git diff --check` clean.

## Build/install (rev60, vertical-mirror fix)

User explicitly ordered `собери и установи дебаг со всеми изменениями`.
Command:
`bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`

Result: BUILD SUCCESSFUL (1m 7s), `Performing Streamed Install / Success`.
- so: `build/android_app/debug/cmake/libwc3gameactivity.so` (160422864 bytes)
  SHA-256 `0d2b9f86da7937f3fea8ca0c3468b7105623c374c65190224094d3261b1a0611`
- apk: `build/android_app/wc3-debug.apk` (178826193 bytes), SHA-256
  `77cdb54acb152ee86a3c157a236424b368ff9ddc61be013f3804e55701dc312d`
- APK's `lib/arm64-v8a/libwc3gameactivity.so` hashes to the same
  `0d2b9f86...` as the built SO.
- device: `versionCode=2`, `versionName=0.1.1-debug`,
  `lastUpdateTime=2026-11-26 15:38:48`.
- distcc stayed enabled (`workers=pc local=8 remote=4 jobs=12`,
  `pc target=10.124.100.62:39133 slots=4`); zero `WC3_DIST_AUTO=0`.
- manifest audits CONSISTENT; `no_softfloat_symbols: clean`.

Next: user verifies on device that a top release lands at the top of the map
and a bottom release at the bottom.

## Pause-menu native click: gateway at release (source only)

User-confirmed symptom: pause-menu (Esc) buttons need a second tap; if another
button was hovered first, holding the next one presses the previous button.
This is the same stale hot-control class that `810af4e` fixed for the main
menu, but the pause menu did not use that path.

Root cause in code: a pause-menu press is inside the field rectangle, select
mode is inactive, no target mode is live, and the click gate is closed.  The
raw route is NATIVE; `dt_native_defer_pointer()` therefore takes the
`late_defer` branch.  On release `dt_field_release_tap()` sees route LEGACY or
NATIVE with no select, `should_defer` false, UI present, and returns
`WC3_DT_FIELD_RELEASE_NATIVE`.  That branch called `dt_native_click()` ->
`hle_android_mouse_press_replay()` (immediate DOWN+UP), bypassing the Native
Input Gateway's idle hover pass.  The DOWN was hit-tested against the previous
hot control; the next tap saw the refreshed control and activated.

Fix (no menu special case):
- `hle_direct_touch_intent.h`: `wc3_dt_native_release_replay(route,
  target_live)` selects the immediate replay only for a live target/placement
  mode outside LEGACY.  Every other native release is an ordinary UI click.
- `hle_direct_touch.c`: the NATIVE outcome uses `dt_native_press_deferred()`
  when replay is not selected.  It arms the DOWN at the release point through
  the same `dt_press_native()`/gateway used by every normal press.  The
  service publishes the DOWN after the idle `GetCursorPos` pass and posts the
  matching UP one pump later; a one-pump fallback publishes the DOWN for modal
  loops that never poll the cursor.  The guest still sees DOWN and UP in
  separate pumps.  A new pointer event is held while the deferred UP is in
  flight, and a context change/cancel drops the whole sequence.
- `dt_paused(c)` also blocks the replay: a paused game cannot confirm a target,
  so a stale target-mode word under the pause menu cannot select replay.
- `hle_android.c` / `native_input_gateway.h`: added
  `hle_android_mouse_press_pending()` so the release owner can distinguish an
  armed-but-unpublished press from a published/cancelled one.
- The moved late-defer drag path now publishes an armed DOWN before its UP
  (`hle_android_mouse_flush_pending_down()`), so a fast drag cannot queue the
  UP ahead of its DOWN.  The cancel path cancels an armed press, or posts the
  matching UP only when the DOWN was already published; it checks the pending
  kind first so a second finger's camera sequence is not cancelled.
- Deduplicated the native press bookkeeping: `dt_native_begin()` starts every
  press, and `dt_native_end()`, `dt_native_abort()`,
  `dt_native_replay_done()`, `dt_native_cancel_done()` own the release
  variants.  Normal DOWN/UP, field drag, deferred release, replay and cancel
  paths no longer repeat the raw flag assignments.

T0:
- `tests/direct_touch_test.c`: `test_native_release_replay()` asserts replay
  only for `NATIVE + target_live`, never for LEGACY or a non-target release.
- `python3 tools/run_tests.py --test direct_touch --test native_press_barrier`
  passes; `git diff --check` clean.
- NDK `clang -fsyntax-only` passes for `hle_direct_touch.c` and
  `hle_android.c` in both debug and release define sets.

No build/install was run.  Next: explicit user build command, then device
confirmation that the first pause-menu tap activates the intended button and
that holding a different button does not press the previously hovered one.
- Related T0 `controls_mode`, `gesture_lifetime` pass.  `gesture_mode` is red
  on clean HEAD `739069a` with the same two failures ("direct mode lost the
  camera scroll bindings", "two-finger drag did not enter camera scroll
  mode"); verified in a detached worktree, so it is pre-existing and
  unrelated to the pause-menu fix.

## Building placement: tap-tap target confirmation (source only)

User-confirmed symptom: tap a building command on the command card, then tap
the terrain.  The projection follows the tap point but the building is not
placed.  Dragging from the command icon to the terrain and releasing does
place it.

Root cause: the command's target/placement mode closes `CGameUI+0x1AC`
(the click gate).  `dt_context()` requires that gate, so on the world tap
`dt_field_target_tap_ready()` returned false and `dt_ready_route()` returned
LEGACY.  The release then fell into `dt_native_press_deferred()`: the gateway
posted the move (the projection visibly followed) and a deferred DOWN/UP, but
the modal placement loop may never poll `GetCursorPos`, so the confirmation
did not reach it.  The command-card drag worked because
`dt_command_context(..., require_gate = 0)` deliberately resolves a target
release without the gate.

Fix:
- `dt_context_impl(ctx, require_gate)` keeps the strict semantic context and
  adds `dt_target_context()` for target/placement, which does not require the
  gate.
- `dt_target_mode_live(ui)` reads the live active/select/target/camera words
  and uses the pure `wc3_dt_target_mode_live()` rule; camera is never a target.
- `dt_ready_route()` takes the closed-gate target branch only when the game is
  in-game and not paused, so the pause menu keeps the LEGACY/gateway path.
- `dt_field_target_tap_ready()` uses the same rule for a fresh world tap; the
  pause predicate keeps a stale target word under the pause menu out.  The
  field-drag forwarding path passes `NULL` and keeps the strict context.
- The CPU is threaded through `dt_native_pointer()` and
  `dt_native_minimap_pointer()` so the fresh tap can make that exact check.
- `wc3_dt_target_mode_live()` is in `hle_direct_touch_intent.h` and covered by
  `test_target_mode_live()`.

T0: `direct_touch` and `native_press_barrier` pass; NDK `clang -fsyntax-only`
passes debug/release; `git diff --check` clean.  No build/install was run.
Device confirmation pending: tap-tap building placement confirms on the first
terrain tap, drag-from-icon still confirms, pause-menu buttons still work.

## 2026-11-26: attack-move long-tap design

- New design doc: `docs/research/ATTACK_MOVE_LONG_TAP_PLAN_2026-11-26.md`
  (rev 1, `design`, not normative).  It records the current recognizer/HLE
  state, the `FIELD_SELECT_DRAG_BEGIN=18` event, the deferred-LMB condition,
  the `A`+left-click attack path, the release re-check, and the T0/T2 plan.
- No attack-move code was written at that point; no build/install was run.
- Settings finding: the long-press duration is the app setting
  `long_press_timeout_ms` (slider 50..200 ms, step 10, default 120), passed
  through `host_shell.c` -> `controls_init_ex()` ->
  `wc3_profile_apply_gesture_timings(full, ...)` -> `direct_touch_configure()`
  -> `wc3_direct_touch_init()` -> `dt->long_press_ms`.  The timing was applied
  only to the `full` profile; `simple`/`simple_esc` kept the authored value.
  `controls_set_overlay_mode(SIMPLE/SIMPLE_ESC)` and `controls_resize()` could
  therefore reconfigure direct touch with the authored value.

## 2026-11-26: attack-move long-tap implementation (source only)

User command: `реализуй`, then `продолжи`.

Implemented the full plan from the design doc:

- `runtime/ipc/direct_touch_event.h`: `FIELD_SELECT_DRAG_BEGIN = 18`.
- `runtime/platform/android/controls/direct_touch.h/.c`: `hold_x`, `hold_y`,
  `drag_started`; `arm_hold()` records the hold point; `move()` and `up()`
  emit `DRAG_BEGIN` once when the configured drag threshold is crossed.
  `dt_kind_name()` knows the event.  The threshold is `dt->drag_threshold_px`,
  not a constant.
- `runtime/hle/android/hle_direct_touch_intent.h`: `wc3_dt_point_in_rect()`,
  `wc3_dt_attack_candidate()`; `FIELD_SELECT_BEGIN` and `DRAG_BEGIN` cancel a
  pending field click.
- `runtime/hle/android/hle_direct_touch.c`: `select_deferred` /
  `select_deferred_pointer`; `dt_field_hud_contains()` using the published
  minimap-input/beacon/portrait/command rects; `dt_field_attack_ready()` with
  the native left-button pick; `dt_field_select_drag_begin()`; rewritten
  `dt_field_select_begin/end`; dispatch/reset/service handling; attack path
  `hle_android_key_event(0x41, 1/0)` + `dt_native_left_click()`.
  Release policy: reset (`time_ms == 0`) drop, busy drop, HUD drop, paused ->
  `dt_native_press_deferred()`, target -> `dt_native_click()`, otherwise
  attack if the re-check passes, else native left click.
- `runtime/platform/android/controls/controls.c`: timings are now applied to
  `full`, `simple` and `simple_esc`, so pause/cinematic keep the user setting.
  Added debug log `dt configure size=... drag=... long_press_ms=... haptic=...`.
- EN/RU `launch_gesture_hint_direct` updated with attack-move and
  no-selection lines.
- T0: `tests/direct_touch_test.c` event counts updated; added
  `test_configured_long_press_and_threshold` (50/200 ms, 11 px),
  `test_attack_candidate()`, `test_point_in_rect()`.
- `docs/research/ATTACK_MOVE_LONG_TAP_PLAN_2026-11-26.md` updated to the
  implemented behavior (status, §4.4/4.5/4.7/4.8, §7, §8, §9, §10, §11).

Verification done without building the product:

- `python3 tools/run_tests.py --test direct_touch` -> `ok`.
- `python3 tools/run_tests.py --test controls_mode` -> `okay`.
- `python3 tools/run_tests.py --test gesture_mode` -> `FAILED` with exactly
  the two pre-existing failures already verified on clean HEAD `739069a` in a
  detached worktree: "direct mode lost the camera scroll bindings" and
  "two-finger drag did not enter camera scroll mode".  They are unrelated to
  the timing/attack changes.
- `python3 tools/run_tests.py --test release_hygiene` -> `FAILED` only on the
  nine pre-existing ungated `fprintf(stderr, ...)` lines in
  `runtime/platform/android/guest_window_android.c`; none of the attack-move
  files are in the audit list.
- NDK `clang -fsyntax-only` for `hle_direct_touch.c` and `controls.c` in both
  debug and release define sets -> clean.
- `git diff --check` -> clean.

No APK/SO build and no install were run in that implementation step.  A
later explicit user command built and installed rev61 (see below); the T2
input path is confirmed in the rev61 logs, and distcc stayed enabled.

## Build/install (rev61, 2026-11-26 17:21)

User explicitly ordered: "собери и установи дебаг со всеми изменениями".

Command:
`bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`

distcc stayed enabled: `workers=pc local=8 remote=4 jobs=12`; `WC3_DIST_AUTO`
was unset and defaulted to 1.  Build exit 0; Gradle install `Success`.

Artifacts:
- APK: `build/android_app/wc3-debug.apk`
  - size 178852377
  - SHA-256 `f6b4e1e8b7a545124e255ac3a8fd55060a7e7b504df3700fb82734ccf18f6384`
- packaged SO: `lib/arm64-v8a/libwc3gameactivity.so`
  - size 160448776
  - SHA-256 `6d720d3b315044fb779228ee4fa720dc6f1dad1ee6308b126715bcbd9d721d74`
- installed base.apk hash matches the local APK hash.

Installed package:
- `wc3.recomp.debug`, versionCode 2, versionName `0.1.1-debug`
- lastUpdateTime `2026-11-26 17:21:46`
- device `23049PCD8G`, Android 17, physical 1080x2400

Pre-build T0: `direct_touch` and `native_press_barrier` pass.  The test-file
top/bottom half-open assertion fix is included.  NDK `clang -fsyntax-only`
debug/release for `hle_direct_touch.c` and `hle_android.c` passed before the
build.  No commit was made.

Device confirmation pending: pause-menu first tap and no previous-button
press; tap-tap building placement confirms on the first terrain tap;
drag-from-icon still confirms; beacon top/bottom is no longer mirrored.

## T2 attack-move confirmation (rev61, 2026-11-26 17:25)

Pulled the live debug files from the installed `wc3.recomp.debug` at 17:29
(last write 17:25): `dt_trace.txt`, `touch_trace.txt`,
`wc3_log_debug.txt`.  The installed base.apk hash matches the local rev61
APK, and the packaged SO contains `field-attack-move` and
`FIELD_SELECT_DRAG_BEGIN`.

Settings and timing:

- `shared_prefs/wc3_launch.xml` has `long_press_timeout_ms=100`.
- Every `touch_trace` long press shows `down event_t=N` ->
  `hold -> SELECT_BEGIN event_t=N+100` (or +101 on a tick boundary).  The
  recognizer is using the app setting, not the authored 120 ms default.
- The 50..200 ms clamp and the `full`/`simple`/`simple_esc` timing fix are
  in the rev61 SO; T0 `controls_mode` passed.

Attack path:

- 43 `field-select-deferred ptr=...` events, all with `pick=2` (terrain).
- 35 `field-attack-move ptr=...` events, all with `pick=2`.
- 8 `field-select-drag-begin` events.
- 43 = 35 attacks + 8 drags: in this capture every deferred gesture
  resolved as either an attack or a native selection drag; no fallback,
  HUD, paused, target, reset or busy drop occurred.
- Example attack at t=267771200: `pick result r=2`, then the native queue
  contains `msg=0100 wp=00000041` (WM_KEYDOWN A), `msg=0101
  wp=00000041` (WM_KEYUP A), `msg=0200` (move), `msg=0201`
  (WM_LBUTTONDOWN), `msg=0202` (WM_LBUTTONUP); `field-attack-move ptr=1
  pick=2`.  This is the same A+click sequence proven by rev58
  (`cmd=000D000F`).  The current capture does not log the game-side
  command descriptor, so the visual order confirmation remains user-side.

Drag path:

- All 8 drags ended with `field-select-end ... active=1 deferred=0`.
- No `field-attack-move` occurred between a `field-select-drag-begin` and
  its `field-select-end`.
- Example at t=267761516: `field-select-drag-begin`, native move to the
  hold point 1852,472, `msg=0201` down, moves, then `msg=0202` up at
  t=267761808.  The native selection rectangle starts at the hold point,
  not at the release point.
- Non-deferred long presses (no controlled selection / non-terrain) still
  take `active=1` at `FIELD_SELECT_BEGIN` and end with native UP; the
  attack disambiguation adds no latency there.

Minimap/HUD edge:

- No touch inside `minimap-input` in this capture; the edge case was not
  exercised.  The published rect is the expanded panel
  `0.0117,0.7583..0.2219,0.9885`; the route code is unchanged from the
  rev59/60 minimap fix.  Do not count this as a T2 pass.

No code changes were made by this verification and no rebuild was run.
The installed rev61 SO is the 17:17 artifact.  `hle_direct_touch.c` has a
later mtime (17:35) than the build; its attack-path functions and log
strings are present in the SO, but if that late edit is not comment-only it
is not in the verified binary.

## Building placement first-tap fix (source, 2026-11-26)

`rev63` (installed 18:19:43, APK SHA-256
`1e964d77fc80134589520209546d148b26a26962367e30cd1a146aeb75c5badc`)
reproduced the report: selecting a building command and tapping free
terrain moved only the preview; a second tap at almost the same point
confirmed the building.

Trace (`/data/user/0/com.termux/files/usr/tmp/opencode/rev63_logs/`):

- First tap at `1715,660`, DOWN/UP ~36 ms apart, left the active mode
  `42220088` unchanged; the second tap at `1723,689` exited it.
- Guest log shows `PeekMessage -> 0200`, `wndproc 0200 returned`, then
  `PeekMessage -> 0201` / `wndproc 0201`.  The release hover is
  dispatched before DOWN, but the placement preview updates only on the
  next guest frame.
- The first click therefore resolved against the stale preview; the
  second resolved against the first tap's position.

Source fix:

- `runtime/platform/android/controls/direct_touch.c`: emit
  `FIELD_HOVER` on a target/placement DOWN as well as on release/hold,
  so the guest gets the contact point earlier.
- `runtime/hle/android/hle_direct_touch.c`: the live target/placement
  native click now reuses the deferred field-click slot and is held for
  one 30 Hz frame (`DT_FIELD_TARGET_CLICK_DELAY_MS = 33`).  The tick
  revalidates `dt_field_target_tap_ready()` and `!dt_pause_menu_active()`
  before replaying, so a new gesture, a mode exit or an open pause menu
  cancels it.  Map-load replay and the pause-menu gateway are unchanged.
- The early hover is gated on a live target/placement mode; select and
  camera contacts do not move the shared cursor.

T0: `direct_touch`, `native_press_barrier`, `controls_mode`,
`gesture_lifetime` pass.  NDK `clang -fsyntax-only` passes for
`hle_direct_touch.c` and `hle_android.c` in debug and release define
sets.  `git diff --check` clean.

No build/install was run.  Next: explicit build command, install
`rev64`, then device-confirm pause-menu first tap, tap-tap building
placement, drag-from-icon placement, and beacon vertical mirror.

## rev64 build/install (explicit user command, 2026-11-26 19:23)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
(log: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_rev64_20261126.log`).

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 1m 13s`, `Performing Streamed Install` / `Success`.
- Native SO: `libwc3gameactivity.so` 160453424 bytes, `no_softfloat_symbols: clean`,
  manifest audits `CONSISTENT`, `wc3_hle_android/hle_direct_touch.c.o` rebuilt.
- APK: `build/android_app/wc3-debug.apk`, 178857025 bytes, SHA-256
  `a91c3931cca9ff95b59eef4b241a157b3348c8ebd514dfc92b589e2a9173e374`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 19:23:51`.  Pulled installed `base.apk` — hash and
  size match the local APK byte-for-byte.
- Installed SO contains the new trace strings `field-target-hover`,
  `field-tap-release-native-queue` and `field-target-click-deferred`.

Device T2 confirmation still pending: pause-menu first tap, tap-tap building
placement, drag-from-icon placement, beacon vertical mirror.

## Pause menu = main menu route (source, 2026-11-26)

The pause menu now has its own physical route `MENU` and exactly the
main-menu gesture set.  Source only at that step; built and installed as
`rev65` below.

- Exact identity: `[CGameUI+0x228] -> CEscMenu`,
  `[CEscMenu+0x18] -> panel`, `[panel+0x170] != 0`; no paused-flag or
  geometric fallback.
- `WC3_DIRECT_TOUCH_ROUTE_MENU = 5`.  `dt_route_snapshot()` publishes it;
  `direct_touch_route_for()` resolves it to `NATIVE` (`menu-native`)
  before beacon/portrait/minimap/command/field geometry.
- Pause entry resets field/camera/selection/target/grid/inventory/command/
  command-target/beacon and defers the portrait release through
  `g_portrait_release_pending`.  The native press that opened the menu is
  not cancelled.
- `wc3_dt_menu_event_allowed()` accepts key signals, `POINTER_CANCEL` and
  raw native phases except `MINIMAP`; group signals and semantic
  field/portrait events are dropped.
- Controls transition cancel marks FIELD/PORTRAIT/MINIMAP owners
  `IGNORED` (their later phases are swallowed until UP), sends the
  minimap one `POINTER_CANCEL` with route `MINIMAP`, resets the
  recognizer, and leaves an active NATIVE press to finish.
- Minimap raw phases now carry `MINIMAP` via
  `wc3_direct_touch_emit_pointer_route()`; any other route is clamped to
  `NATIVE`.
- `dt_dispatch()` in pause bypasses beacon, command, inventory, grid and
  minimap and calls `dt_native_pointer()` directly.

T0: `direct_touch`, `controls_mode`, `native_press_barrier`,
`controls_idle`, `gesture_lifetime` pass.  Host `-fsyntax-only` with
`-Wall -Wextra -Werror` is clean for `hle_direct_touch.c` in release and
debug define sets.  `git diff --check` clean.

T2 still pending.  An explicit user command built and installed this change
as `rev65` below.

## rev65 build/install (explicit user command, 2026-11-26 20:08)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
(log: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_pause_menu_20261126_200847.log`).
distcc was left at its default auto-worker mode.

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 1m 31s`, streamed install
  `Success`.
- Native SO: `libwc3gameactivity.so` 160461368 bytes, built 20:14:20;
  contains the new `pause-menu` and `menu-native` strings.
- APK: `build/android_app/wc3-debug.apk`, 178864969 bytes, SHA-256
  `e6816728c471e6d88dde25a2ec0d04f520a5ae57d34d05afdc092268f807b793`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 20:15:55`.  Pulled installed `base.apk` —
  SHA-256 and size match the local APK byte-for-byte.
- T0 before build: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; `git diff --check` clean.

T2 found a pause-menu click regression in this build: see the next section.
rev65 must not be treated as the pause-menu result.

## Pause-menu click regression, root cause and source fix (2026-11-26)

rev65 reproduced the report: no pause-menu button responds to touch.
Logs pulled from the installed debug package
(`/data/user/0/com.termux/files/usr/tmp/opencode/pause_fail_logs_202430/`)
show the exact chain:

- `dt_trace.txt`: `snapshot route=MENU reason=pause-menu` is published, so
  the pause identity itself is correct.
- Each touch arrives as `gate => NATIVE (menu-native)` and
  `emit kind=POINTER_DOWN ... route=NATIVE`; the service logs
  `dispatch kind=POINTER_DOWN ... route=NATIVE` and
  `consumed=native-menu ptr=0`.
- `dt_native_pointer()` then logs
  `native-ptr kind=POINTER_DOWN ... down=0 up_pending=1 hw_down=0` and
  `[direct] field-late-defer`: the press is held by the field tap
  resolver even though the pause menu is open.
- On release the pause bypass calls `dt_native_pointer()` directly.  The
  deferred state has no posted DOWN and no movement, so the UP is dropped:
  the trace shows only `probe native-q[0] msg=0200` (a `WM_MOUSEMOVE`) and
  no `WM_LBUTTONDOWN`/`WM_LBUTTONUP`.

Root cause: rev26 kept a pause-specific exception inside
`dt_native_defer_pointer()`:

```c
const int inside_field = !on_minimap &&
                         (dt_field_contains(ev->x, ev->y) ||
                          dt_pause_menu_active());
```

The battlefield rectangle is still live under `CEscMenu`.  The new pause
bypass in `dt_dispatch()` skips the field resolver that was supposed to
turn the deferred UP into a click, so the two pause-specific paths
cancel each other.  The route and subgesture layers were unified, but the
native gateway was not: the main menu never enters this deferral, while
the pause menu did for every point.

Fix:

- `hle_direct_touch_intent.h`: new pure
  `wc3_dt_native_deferral_allowed(pause_menu)`, false while `CEscMenu` is
  open.
- `hle_direct_touch.c`: `dt_native_defer_pointer()` returns early when
  that policy rejects the menu, before the phase switch; `inside_field`
  is geometry-only again.
- Pause DOWN/MOVE/UP now take the same `dt_native_pointer()` gateway as
  the main menu; no field tap, target or late-defer resolver is involved.
- Pause entry also releases a field drag that already published a native
  DOWN (`dt_native_abort()` before `dt_field_click_reset()`), so the
  guest cannot keep the left button held while the menu is open.

Verification: T0 `direct_touch` (policy table +
`wc3_dt_native_deferral_allowed`), `controls_mode`,
`native_press_barrier`, `controls_idle`, `gesture_lifetime` pass.
NDK `clang -fsyntax-only` with `-Wall -Wextra -Werror` passes for
`hle_direct_touch.c` in release and debug define sets.
`git diff --check` clean.

Build/install evidence for rev66 is below.  T2 is still pending: pause
buttons must emit `WM_LBUTTONDOWN/UP` and activate on the first tap.

## rev66 build/install (explicit user command, 2026-11-26 20:40)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
(log: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_pause_fix_20261126_204027.log`).
distcc was left at its default auto-worker mode.

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 1m 1s`, streamed install
  `Success`.
- Native SO: `libwc3gameactivity.so` 160461920 bytes (552 bytes larger than
  the rev65 SO, so the HLE change was recompiled).
- APK: `build/android_app/wc3-debug.apk`, 178865521 bytes, SHA-256
  `71a2c307827aeb1d3522625bdda4e7e0389bb2cbb218f3eb8745d0fbe7824f17`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 20:46:22`.  Installed `base.apk` SHA-256 and
  size match the local APK byte-for-byte.
- T0 before build: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK `clang -fsyntax-only`
  release/debug `hle_direct_touch.c` = 0/0; `git diff --check` clean.

Device T2 found a second failure: the cursor still only hovers, no pause
button clicks.  See the next section.  rev66 must not be treated as the
pause-menu result.

## rev66 T2 failure: pause press canceled by batch context switch

Logs pulled from the installed rev66 debug package
(`/data/user/0/com.termux/files/usr/tmp/opencode/pause_fail_rev66_205544/`)
show the press is now armed, then immediately canceled:

```
event kind=POINTER_DOWN(3) ... event_route=NATIVE service_route=NATIVE
native-ptr kind=POINTER_DOWN ... down=0 up_pending=0 hw_down=0
probe barrier-defer msg=0201 at=1414,359 lp=01670586
[direct] native-down ...
consumed=native-menu ptr=0
[direct] batch-context-change a=00000000 b=00000000
probe native-down-cancel
```

The armed `WM_LBUTTONDOWN` (`0201`) is canceled before the guest can
dispatch it.  The same sequence repeats for every pause tap; the release
posts only `probe native-q[0] msg=0200` (`WM_MOUSEMOVE`), which is exactly
the reported cursor hover with no click.

Root cause: in pause `dt_ready_route()` returns `NATIVE` with a **zeroed
semantic context**.  The batch loop still probes the live UI/world under
the panel:

```c
(void)dt_context(&probe);
const int context_switch =
    probe.ui != ctx.ui || probe.world != ctx.world;
```

`probe` has the live `ui=411C0088`, `world=411F0088`, while `ctx` is zero,
so `context_switch` is true on **every** pause event.  The
`batch-context-change` block calls `dt_native_release()`, which cancels the
just-armed native DOWN.  The XOR printed in the trace is `0/0` because
`next_ctx` is also zeroed by `dt_ready_route()`, which made the log look
like a no-op change.

Fix:

- `hle_direct_touch_intent.h`: new pure
  `wc3_dt_context_switch_relevant(pause_menu)`, false while `CEscMenu` is
  open.
- `hle_direct_touch.c`: `context_switch` is suppressed in pause; the live
  world under the panel is not a new context.  When the menu closes, the
  next normal route/context comparison runs again.
- `tests/direct_touch_test.c`: T0 asserts for the new policy.

Verification: T0 `direct_touch`, `controls_mode`, `native_press_barrier`,
`gesture_lifetime`, `controls_idle` pass; NDK `clang -fsyntax-only`
release/debug `hle_direct_touch.c` = 0/0; `git diff --check` clean.

Build/install evidence for rev67 is below.

## rev67 build/install (explicit user command, 2026-11-26 21:18)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
(log: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_pause_fix2_20261126_211831.log`).
distcc was left at its default auto-worker mode.

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 1m 3s`, streamed install
  `Success`.
- Build log line 599 recompiled
  `CMakeFiles/wc3_hle_android.dir/runtime/hle/android/hle_direct_touch.c.o`;
  the linked SO is `libwc3gameactivity.so` 160466920 bytes.
- APK: `build/android_app/wc3-debug.apk`, 178870621 bytes, SHA-256
  `6eb27d479bb90cc47ecf8f272b8a199c516a42a7fddcb2a3d2feb2b7d91f4f2f`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 21:24:49`.  Installed `base.apk` SHA-256 and
  size match the local APK byte-for-byte.
- T0 before build: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK `clang -fsyntax-only`
  release/debug `hle_direct_touch.c` = 0/0; `git diff --check` clean.

Device T2 pending: pause taps must show `probe barrier-defer msg=0201`,
then `0202` on release, with **no** `batch-context-change`/`native-down-cancel`
in the pause path.  Also check first-tap activation, entering pause with a
live field drag, and the earlier first-tap/placement regressions.

## rev68 build/install (explicit user command, 2026-11-26 21:52)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
(log: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_all_20261126_214520.log`).
distcc stayed at its default auto-worker mode.

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 2m 9s`, streamed install
  `Success`.
- Build log lines 420-428/599-603 recompiled `direct_touch_event.c`,
  `direct_touch.c`, `controls.c`, `hle_direct_touch.c`; linked SO
  `libwc3gameactivity.so` 160467992 bytes.
- APK: `build/android_app/wc3-debug.apk`, 178871925 bytes, SHA-256
  `7c107a3722bec8195eb4446089f98467c3442dd9171483fb9cfcde15cfb7b93d`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 21:52:51`; installed `base.apk` matches the
  local APK byte-for-byte.
- T0 before build: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK `clang -fsyntax-only`
  release/debug `hle_direct_touch.c` = 0/0; `git diff --check` clean.
- T2 traces at 21:53 are in
  `/data/user/0/com.termux/files/usr/tmp/opencode/first_tap_world_rev68/`.
  They expose the two first-tap gaps recorded below; rev68 predates both
  source fixes.

## 2026-11-26: smart-order long-tap plan (documentation only)

- New design doc: `docs/research/SMART_ORDER_LONG_TAP_PLAN_2026-11-26.md`
  (rev 1, `design`, not normative). It records the corrected tap matrix
  (target controllability via `0x6F66EC60`, not selection ownership), the
  long-tap smart order without drag, the native selection rectangle on drag,
  the single `dt_smart_order_at()` path, and the T0/T2 plan.
- `ATTACK_MOVE_LONG_TAP_PLAN_2026-11-26.md` is marked superseded for the
  long-tap action; its `FIELD_SELECT_DRAG_BEGIN` machinery and long-press
  timing remain.
- `docs/README.md` indexes the new plan.
- No code was changed, no T0/T2 was run, and no build/install was performed.

## 2026-11-26: smart-order long-tap implementation (source only)

- `hle_direct_touch_intent.h`: `wc3_dt_tap_unit_intent()` decides a unit tap
  by target controllability (`0x6F66EC60`), not by the live selection;
  `wc3_dt_field_tap_intent()` is the single decision point;
  `wc3_dt_tap_intent()` is narrowed to the non-unit/terrain leg;
  `wc3_dt_smart_order_candidate()` replaces `wc3_dt_attack_candidate()`.
- `hle_direct_touch.c`: `dt_tap()` always left-picks, validates a `CUnit`,
  tests the target with `0x6F66EC60`, and routes `ORDER_UNIT`/`ORDER_GROUND`
  through the shared `dt_smart_order_at()`. A controlled target is selected
  by the native left click; a hostile/neutral/decoration target and terrain
  are smart-ordered. The native right-click fallback is guarded by
  `dt_world_click_allowed()`.
- Long tap: `dt_field_attack_ready()` is replaced by
  `dt_smart_order_ready()`; `dt_field_select_begin()` no longer picks at the
  deadline. A controlled selection in the field defers the native LMB;
  `FIELD_SELECT_DRAG_BEGIN` starts the native selection rectangle, and a
  stationary release calls the same `dt_smart_order_at(attack_move=1)`:
  a unit/decoration gets a smart order, terrain gets the restored
  attack-move (`A`+left click). `S=0`, HUD, target/placement and paused keep
  press-at-BEGIN.
- Comments in `runtime/ipc/direct_touch_event.h`,
  `runtime/platform/android/controls/direct_touch.h/.c` and the EN/RU
  direct-touch hints now describe smart order and the selection box.
- T0 `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK `clang -fsyntax-only`
  release/debug `hle_direct_touch.c` = 0/0; `git diff --check` clean.
- No build/install was run for this source step. The device runs rev68
  (installed 21:52); this smart-order change is in that build, but the T2
  matrix in `docs/research/SMART_ORDER_LONG_TAP_PLAN_2026-11-26.md` §6.4 is
  still pending.

## 2026-11-26: long-tap attack-move restored (source only)

- The rev 2 smart-order change made long tap on terrain a right-click smart
  move and removed the legacy attack-move. The user reported that
  attack-move on terrain with controlled units was broken.
- `dt_smart_order_at()` now takes an `attack_move` flag. Tap passes 0:
  terrain is still a right-click smart move. Long tap passes 1: a unit or
  decoration is a smart order, terrain sends `A` down/up plus the native
  left click (the previous attack-move). The `dt_smart_order_ready()` gate
  and the native right-click fallback for smart orders are unchanged.
- EN/RU hints now distinguish long press on a unit/decoration (smart order)
  from long press on the ground (attack-move).
- T0 `direct_touch`, release/debug `-fsyntax-only`, and `git diff --check`
  pass. No build/install was run; T2 still needs an explicit command.

## 2026-11-26: stable first-tap attack-move confirmation (source only)

- Last-run trace root cause: the long tap on terrain emitted
  `field-attack-move` at t=283857490, then `A` down/up and the native left
  click in the same guest pump. The guest processed `msg=0100/0101` and
  `msg=0201/0202`, but the attack target mode is built on the next update,
  so that click was not a target confirmation. The next contact at
  t=283858446 was handled by the live target path
  (`field-target-hover` -> `field-target-click-deferred`), which is why the
  second tap confirmed the order.
- `dt_smart_order_at(attack_move=1)` now sends `A` down/up and queues the
  confirming left click through the existing field-click slot
  (`dt_field_attack_move_click_queue`). `dt_field_click_tick` waits for
  `DT_FIELD_TARGET_CLICK_DELAY_MS=33`, revalidates
  `dt_field_target_tap_ready()` on every pump, retries until
  `DT_FIELD_CLICK_TIMEOUT_MS`, and cancels on a new gesture or pause menu.
  No new IPC events, timers, ABI fields or constants.
- T0 `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK release/debug
  `-fsyntax-only -Wall -Wextra -Werror` for `hle_direct_touch.c` = 0/0;
  `git diff --check` clean. No build/install was run; T2 needs the explicit
  command and should check `field-attack-move` followed by
  `field-attack-move-click` on the first long tap.

## 2026-11-26: first world tap — unit-selection gateway fix (source only)

- The same last-run trace exposes a second first-tap gap before the
  attack-move contact.  The first field contact at t=283852395 picked unit
  `6387DF14` (`intent=1`, `tap-select-unit-native`), but the map audit
  sampled `primary=00000000 has=0`; the second contact at t=283853403
  selected it (`primary=6387DF14 has=1`).  The first native click was
  dispatched in the same pump as `0200/0201/0202` through
  `hle_android_mouse_press_replay()`.
- Root cause: `dt_tap()`'s select-unit path used the synchronous modal
  replay helper.  The guest refreshes its hot control only in the idle
  `GetCursorPos` pass after the move, so the replay's `DOWN` was hit-tested
  against the previous hot control and swallowed.  The HLE pick was
  correct; the native selection click was stale.  This is the documented
  first-world-tap class, not a map-load or pick failure.
- Fix: the select-unit intent and the deferred field-select fallback now
  call `dt_native_press_deferred()`; `dt_native_left_click()` is reserved
  for a target/placement confirmation in a modal loop, where the guest may
  never call `GetCursorPos`.  The T0 `native_press_barrier` gate checks the
  select-unit case.
- T0 `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK release/debug
  `-fsyntax-only -Wall -Wextra -Werror` for `hle_direct_touch.c` = 0/0;
  `git diff --check` clean.  The attack-move queue fix in the previous
  section was also source-only at that point; rev68 contains neither fix.
  Both fixes are now in the rev69 build/install below.

## rev69 build/install (explicit user command, 2026-11-26 22:27)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
(log: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_all_20261126_2218.log`).
distcc stayed at its default auto-worker mode.

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 1m 13s`, streamed install
  `Success`.
- Build log line 592 recompiled
  `CMakeFiles/wc3_hle_android.dir/runtime/hle/android/hle_direct_touch.c.o`;
  the linked SO is `libwc3gameactivity.so` 160468640 bytes.
- APK: `build/android_app/wc3-debug.apk`, 178872573 bytes, SHA-256
  `f8c3cf3e820f3921e7575175f1fc4d14f32a53f04e568fda0f3578857bd91287`.
  It contains the `field-attack-move-click` and
  `field-attack-move-click-timeout` trace strings, so the attack-move
  queue fix is compiled in; the unit-selection path uses
  `dt_native_press_deferred()`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 22:27:37`; installed `base.apk` size
  `178872573` and SHA-256 match the local APK byte-for-byte.
- T0 before build: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` pass; NDK release/debug
  `clang -fsyntax-only -Wall -Wextra -Werror` for `hle_direct_touch.c` =
  0/0; `git diff --check` clean.

Device T2 pending.  Expected on the first field tap: `tap-select-unit-native`
followed by `probe barrier-defer`/`barrier-flush` and `map-audit ... has=1`
without a second tap.  Expected on the first terrain long tap:
`field-attack-move` followed by `field-attack-move-click` after the target
mode is live.  Pause taps must still show `barrier-defer msg=0201` then
`0202`, with no `batch-context-change`/`native-down-cancel`.

## 2026-11-26: rev69 T2 — first world tap still idle; fallback bypassed idle pass

- rev69 device log (`/data/user/0/com.termux/files/usr/tmp/opencode/first_tap_world_rev69/`):
  the first field tap at `t=286622251` picked unit `63F9E224`
  (`tap-select-unit-native`), but `map-audit#1` at `t=286624582/286624628`
  still reported `primary=00000000 has=0`.  The second tap at
  `t=286624628` selected the same unit; `map-audit#2` at `t=286625125`
  reported `primary=63F9E224 has=1 q=3/3`.
- The first tap's trace armed `0201` (`barrier-defer`), dispatched `0200`
  (`native-down-move`), then forced `0201` from
  `native-up-fallback a=2` and posted `0202` from `native-up-deferred` at
  the same `t=286622251`.  The idle
  `GetCursorPos` pass that refreshes hot control arrived later, at
  `t=286622260`; the fallback had already hit-tested the stale hot control.
  The second tap worked because the first tap's move/idle pass had left the
  hot control on the unit.
- Root cause: the select-unit path entered `dt_native_press_deferred()`, but
  that state was designed for a late-resolved native UI release and its
  message-pump fallback (`g_native_up_wait++ > 0`) forced the DOWN on the
  second service call in the same pump, bypassing `move_ready`.
- Fix: `dt_native_press_deferred(ev, modal_fallback)`.  Field selection and
  the field deferred click pass `0` and wait for the normal idle
  `GetCursorPos` flush; only the two native-UI release paths (paused field
  release and late native UI release) pass `1` and keep the modal fallback.
  Pause-menu entry now clears an armed field press before it can be forced
  into the menu or block the next tap; the service detects the pause edge
  before the deferred-press branch, otherwise that branch would return first
  and the clear would never run.
- T0 `native_press_barrier` now checks the select-unit call uses
  `dt_native_press_deferred(ev, 0)`, the late native release keeps `ev, 1`,
  and the fallback is gated by `g_native_up_modal`.  `direct_touch`,
  `controls_mode`, `gesture_lifetime`, `controls_idle` pass; NDK
  release/debug `clang -fsyntax-only -Wall -Wextra -Werror` for
  `hle_direct_touch.c` = 0/0; `git diff --check` clean.  No build/install was
  run; rev70 must show `barrier-flush` after the idle pass and no
  `native-up-fallback` for the first field tap, with `map-audit ... has=1`
  on that first contact.

## rev70 debug build/install (explicit user command, 2026-11-26 23:44)

- `tools/android/build_apk.sh --variant debug --install --serial emulator-5554`
  used the live adb device and distcc (`ideapad` + `pc`, 24 jobs).
  Native build and Gradle finished with `BUILD SUCCESSFUL in 1m 7s`;
  streamed install returned `Success`.  This is a rebuild of the same
  working tree; the first rev70 attempt at 23:32 was superseded by this
  artifact.
- APK: `build/android_app/wc3-debug.apk`, `178875509` bytes,
  SHA-256 `ce53d7276d1b0c520d478b3478f4edbbc88c43d26f126d4c5fb7b91cf7398d4e`.
  Installed `base.apk` reports the same size and SHA-256, so the device
  package matches the built artifact.
- Package `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-26 23:44:37`.  This build contains the deferred
  field-press modal split and the pause-entry ordering fix.
- Device T2 remains manual.  First field tap must show `barrier-defer` then
  `barrier-flush` after the idle pass, no `native-up-fallback`, and
  `map-audit ... has=1` on that first contact.  Pause-menu first tap and the
  smart-order long-tap matrix still need manual confirmation.

## 2026-11-26: attack-move подтверждается по живому target mode без 33 мс

- T2 предыдущей debug-сборки (fix rev 4, APK `lastUpdateTime=2026-11-26
  22:27:37`) подтвердил механизм: 52 `field-attack-move`, 52
  `field-attack-move-click`, 0 `field-attack-move-click-timeout`,
  release→click 32–45 мс (среднее 36.1 мс). Все 52 клика пришлись на уже
  живой target mode, но каждый ждал `DT_FIELD_TARGET_CLICK_DELAY_MS=33`.
- `dt_field_attack_move_click_queue()` теперь ставит
  `g_field_click_ready_ms=0`. `dt_field_click_tick()` по-прежнему
  проверяет `dt_field_target_tap_ready()` (живой не-select target mode,
  точка в поле, нет pause), поэтому клик уходит на первом service pass
  после guest update, создавшего режим, без слепой задержки. Release
  pump уже содержит `A` down/up и hover, так что режим создаётся с
  курсором в точке.
- Target/placement сохраняет 33 мс: его режим был живым до жеста и
  должен перестроить preview из hover. Таймаут 1000 мс, отмена новым
  жестом/pause и повторная проверка режима не менялись. Новых состояний,
  IPC, таймеров, ABI и констант нет; verify/retry-петля не добавлялась.
- T0 `direct_touch`, `controls_mode`, `native_press_barrier`,
  `gesture_lifetime`, `controls_idle` — зелёные; NDK
  `clang -fsyntax-only -Wall -Wextra -Werror` для
  `hle_direct_touch.c` release/debug = 0/0; `git diff --check` чистый.
  APK не собирался и не устанавливался.
- T2 после явной команды: ожидается `field-attack-move` →
  `field-attack-move-click` без timeout, задержка release→click около
  одного guest update (цель — меньше 36.1 мс), второй tap не нужен;
  `field-target-click-deferred` для target/placement остаётся с 33 мс.

## 2026-11-26: проверка оптимальности и неизбыточности

- Убран повторный `dt_pause_menu_sync()` из `dt_sync_idle_context()`.
  Верхняя проверка `wc3_hle_direct_touch_service()` уже синхронизирует
  pause-entry до deferred-ветки; idle-путь теперь только публикует route.
  На каждом idle service pass стало на одно чтение `CGameUI/CEscMenu`
  меньше; новых guest-вызовов, dispatch, состояний и таймеров нет.
- Удалён устаревший комментарий в service, оставшийся после переноса
  pause-sync наверх. Обновлён контракт raw pointer phases: они несут
  `NATIVE` или `MINIMAP`, а не всегда `NATIVE`; T0-комментарий уточняет,
  что idle-gate относится к обычному press, а modal fallback — отдельная
  политика.
- Два abort-блока в `dt_pause_menu_enter_state()` не дублируются:
  первый снимает armed deferred press (`g_native_up_pending`), второй
  отпускает уже опубликованный field drag (`g_field_defer_down_posted`).
  Это взаимоисключающие состояния; объединение скрыло бы разную очистку.
  `g_native_up_modal` оставлен отдельным битом: инвариант `modal => pending`
  проверяется сбросом только вместе с pending, а смешивание с `wait`
  связало бы таймаут и политику fallback.
- T0 `native_press_barrier`, `direct_touch`, `controls_mode`,
  `gesture_lifetime`, `controls_idle` — зелёные; `git diff --check`
  чистый.  Установленный rev70 APK (`ce53d727...`) собран до этой
  уборки и отличается только удалённым повторным чтением; для переноса
  уборки в устройство нужна отдельная явная команда сборки.

## 2026-11-27: событийная отмена отложенного field-клика

- Удалены `DT_FIELD_CLICK_TIMEOUT_MS=1000`,
  `DT_FIELD_NATIVE_CLICK_TIMEOUT_MS=200` и `g_field_click_ms`. Число
  миллисекунд не выводилось из состояния игры и оставляло клик
  заряженным на чужой target mode; оба предела убраны из слота
  `g_field_click_*`.
- Введён монотонный `g_input_epoch` (`hle_android_input_epoch()` /
  `hle_android_input_epoch_bump()`). Слот хранит
  `g_field_click_input_epoch` и отменяется на любом новом
  пользовательском вводе. Bump и push нового ввода
  (`u_msg_post_input`) и проверка epoch с постановкой DOWN/UP
  (`hle_android_mouse_click_if_epoch`) идут под одним `g_uq_lock`,
  поэтому клик либо уходит раньше нового ввода, либо не уходит вовсе.
- Bump-точки: контакт (`POINTER_DOWN`, `TAP`, `FIELD_HOVER`,
  `FIELD_SELECT_BEGIN`, `FIELD_SELECT_DRAG_BEGIN`, `LONG_PRESS`,
  `FOLLOW_START`, `GROUP_SIGNAL`), key-down не-модификатора только при
  переходе up→down (битовая карта против auto-repeat) и реальный
  button-down. Auto-repeat, key-up, move, wheel, camera begin и
  synthetic replay epoch не меняют. `KEY_SIGNAL` не bump-ит: у него
  нет producer'а и один kind покрывает press/release; при возврате
  пути направление нужно передать явно.
- `A` в `dt_smart_order_at()` переведён на
  `hle_android_key_event_synthetic()`; epoch снимается в начале
  функции, до pick и `A`, поэтому собственный `A` не отменяет свой
  клик, а новый ввод после снимка — отменяет. Подтверждающий клик
  ставится через `hle_android_mouse_click_if_epoch()`.
- Native tick ждёт пустую direct-touch очередь
  (`field-target-click-wait-queue`), чтобы уже стоящий в ней контакт
  разрешился раньше клика. Map-load tap эту проверку не использует: он
  replay-ится раньше нового жеста.
- Map-load/fade-in tap отменяется по `dt_pause_menu_active()` и
  `dt_field_load_context_alive()` (живые UI/world/select-mode), а не по
  несуществующей ветке `MENU` в `dt_ready_route()`; медленная загрузка
  больше не теряет первый tap и не replay-ит его после выхода в меню.
- `DT_FIELD_TARGET_CLICK_DELAY_MS=33` остаётся только у
  target/placement как один кадр на перестройку preview; это не
  retry-окно и не предел жизни. Отмена по epoch работает и в эти 33 мс.
- T0 `direct_touch`, `native_press_barrier`, `controls_mode`,
  `gesture_lifetime`, `controls_idle`, `hle_abi`, `input_adapter` —
  зелёные; NDK `-fsyntax-only` для `hle_direct_touch.c`
  (release/debug, `-Wall -Wextra -Werror`) и `hle_android.c`
  (release/debug, флаги сборки) = 0/0; `git diff --check` чистый.
  APK не собирался и не устанавливался; T2 ждёт явной команды.
  Известные несвязанные падения: `release_hygiene` на
  `guest_window_android.c`, `platform_contract` на `dxvk_trace.cpp`,
  `thread_audit` — `unavailable`.

## 2026-11-27: rev71 debug build/install (явная команда)

- `tools/android/build_apk.sh --variant debug --install --serial emulator-5554`.
  `ideapad` не разрешился по MAC и был пропущен; использованы `pc` и
  локальные 8 воркеров (12 jobs).  distcc не отключался.
- Native `libwc3gameactivity.so` — `160491456` байт; Gradle
  `BUILD SUCCESSFUL in 1m 20s`; streamed install — `Success`.
- APK: `build/android_app/wc3-debug.apk`, `178895389` байт,
  SHA-256 `a9b96264db120d2660164139cadff74491d0f0fd9d779402f876f7319efa62d2`.
  Установленный `base.apk` совпадает по размеру и SHA-256.
- Пакет `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-27 00:30:42`.
- Сборка включает текущие изменения `hle_android.c`, `hle_direct_touch.c`,
  `native_input_gateway.h`, `hle_input_state.h`, controls и T0, а также
  удалённый повторный pause-sync из idle-пути.  T2 остаётся ручным;
  коммит не делался.

## 2026-11-27: long tap по подконтрольной цели (source-only)

- Дефект: при выделенных подконтрольных юнитах long tap без drag по
  другой подконтрольной цели не отдавал приказ. Tap по той же цели
  перевыбирал её, как и задумано.
- Причина: правый pick возвращает подконтрольную цель как `CUnit`
  (class `0x2B773375`), а `0x6F21B730` принимает только `CGhostImage`
  (`0x2B776768`). Ghost-валидация падала, и `dt_smart_order_at()` при
  `attack_move=1` уходил в attack-move по земле: synthetic `A` +
  отложенный left click в дружественного юнита. Игра такой target не
  подтверждает, поэтому приказа не было.
- Исправление: чистый `wc3_dt_order_route()` в
  `hle_direct_touch_intent.h`; любой `r == 1` остаётся unit-целью.
  Валидированный ghost идёт в `dt_order_unit()`, невалидированный
  `CUnit` — в native right click, attack-move остаётся только для земли
  и промаха. Tap и long tap по-прежнему используют один
  `dt_smart_order_at()`.
- T0: `direct_touch` (включая `test_order_route`),
  `native_press_barrier` (включая source audit на `wc3_dt_order_route`),
  `controls_mode`, `gesture_lifetime`, `controls_idle`, `hle_abi`,
  `input_adapter` — зелёные; release/debug
  `-fsyntax-only -Wall -Wextra -Werror` для `hle_direct_touch.c` = 0/0;
  `git diff --check` чистый. APK не собирался и не устанавливался; T2
  ждёт явной команды.

## 2026-11-27: свайп по кнопкам групп 1..8 (source-only)

- Дефект: свайп по кнопке 1..8 в оверлее закреплял выделение как long
  tap (route 1, store), а должен добавлять юнитов (route 2, add).
- Причина: `process_button_long_press()` на дедлайне 150 мс сразу жал
  `KEY_N+MOD_CTRL` и ставил `TOUCH_BIT_GESTURE_LONG_PRESS_TRIGGERED`.
  `handle_gesture_swipe()` не срабатывает при этом бите, поэтому
  медленный свайп (палец стоит дольше 150 мс, затем проходит 20 px)
  отдавал store, а не add.
- Исправление (vendored patch #6): для non-toggle/non-auto-repeat кнопки
  с gesture-пакетом long press откладывается до UP
  (`TOUCH_BIT_LONG_PRESS_DEFERRED`); визуальный long-tap и haptic
  остаются на дедлайне. Если палец пересёк порог, `handle_gesture_swipe()`
  снимает deferred и срабатывает gesture. Если отпустил без порога,
  `button_up_handle_deferred()` жмёт long-press bindings и отпускает их
  в том же батче, поэтому адаптер видит один целый chord. Toggle и
  auto-repeat long press сохраняют немедленную семантику; новый touch,
  multi-touch reset и cleanup-пути снимают deferred без действия.
- T0: `controls_mode` (новый slow-swipe кейс: 200 мс удержания, 80 px,
  ровно один route 2 и ни одного route 1; long-press кейс: на дедлайне
  ни сигнала, ни key, route 1 — на UP), `gesture_button_swipe`, `gesture_lifetime`,
  `direct_touch`, `controls_idle`, `native_press_barrier` — зелёные;
  `git diff --check` чистый. APK не собирался и не устанавливался; T2
  ждёт явной команды. `gesture_mode` падает на
  `caps_has_scroll_bindings`/two-finger scroll и на HEAD (проверено
  сборкой vendor из HEAD) — это pre-existing, не связано с patch #6.

## 2026-11-27: debug build/install со свайпом групп (явная команда)

- `tools/android/build_apk.sh --variant debug --install --serial emulator-5554`.
  `ideapad` не разрешился по MAC и был пропущен; использованы `pc` и
  локальные воркеры (`workers=pc local=5 remote=4 jobs=9`). distcc не
  отключался.
- Native `libwc3gameactivity.so` — `160493848` байт; Gradle
  `BUILD SUCCESSFUL in 1m 16s`; streamed install — `Success`.
- APK: `build/android_app/wc3-debug.apk`, `178897781` байт,
  SHA-256 `05fcdae6b6c768c8ea767d8575bd2590e070469cd0fa39540d045031ecc017c6`.
  Установленный `base.apk` совпадает по размеру и SHA-256.
- Пакет `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-27 06:57:44`.
- Сборка включает vendored patch #6 (deferred long press), smart-order
  fix и все текущие изменения. T2 не запускался: ждёт явной команды.

## 2026-11-27: tap-исключения для рудников и транспортов (source-only)

- Исследование и точная идентичность: `GetUnitTypeId` (`0x6F2040C0`)
  возвращает `[CUnit+0x30]`; `dt_validate_unit()` уже даёт валидированный
  CUnit, поэтому rawcode читается напрямую. Признак приказа остаётся на
  `0x6F66EC60`.
- Из `War3Patch.mpq` подтверждены rawcode и способности:
  `egol`/`ugol` (Haunted/Entangled Gold Mine), `ngol` (нейтральный,
  не входит в исключение), `hbot`/`obot`/`ubot`/`nbot`/`etrs`
  (transport ships), `nzep` (Goblin Zeppelin), `uarb` (Undead air barge).
  Транспорты имеют `Sch5`/`Sch3` (`code=Acar`), загрузка — `Slo3`/`Aloa`.
- Реализация: чистый `wc3_dt_unit_type_tap_order()` и константы в
  `hle_direct_touch_intent.h`; `wc3_dt_tap_unit_intent()` и
  `wc3_dt_field_tap_intent()` получили `target_tap_order`; `dt_tap()`
  читает `dt_unit_type_id(unit)` и при `ORDER_UNIT` использует прежний
  `dt_smart_order_at(..., 0)`. Для подконтрольной цели right pick даёт
  CUnit, ghost-валидация падает, route `NATIVE` вызывает нативный right
  click — без второго order-билдера.
- T0: `direct_touch` (rawcode-список, exception-матрица),
  `native_press_barrier` (source audit на `dt_unit_type_id` →
  `wc3_dt_unit_type_tap_order` → `wc3_dt_field_tap_intent`),
  `controls_mode`, `gesture_lifetime` — зелёные; NDK
  `-fsyntax-only -Wall -Wextra -Werror` для `hle_direct_touch.c`
  release/debug = 0/0; `git diff --check` чистый.
- Документ: `docs/research/CONTROL_EXCEPTIONS_GOLD_MINE_TRANSPORT_2026-11-27.md`.
  APK не собирался и не устанавливался; T2 ждёт явной команды.

## 2026-11-27: debug build/install с tap-исключениями (явная команда)

- `tools/android/build_apk.sh --variant debug --install --serial emulator-5554`.
  `ideapad` worker недоступен; использованы `pc` и локальные воркеры
  (`workers=pc local=5 remote=4 jobs=9`). distcc не отключался.
- Native `libwc3gameactivity.so` — `160496632` байта; Gradle
  `BUILD SUCCESSFUL in 57s`; streamed install — `Success`.
- APK: `build/android_app/wc3-debug.apk`, `178900565` байт,
  SHA-256 `aa6cf076fbd2cb67723c4e44c661b4199646618c3d2d691d8f791ec2cc242048`.
  Установленный `base.apk` совпадает по размеру и SHA-256.
- Пакет `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-27 07:45:31`; устройство `emulator-5554`,
  `arm64-v8a`, Android `17`.
- В собранной `libwc3gameactivity.so` присутствуют новые debug-строки
  `target_type`/`target_tap_order`. Сборка включает все текущие
  изменения: tap-исключения, smart-order fix и deferred long press.
  T2 не запускался: ждёт явной команды.

## 2026-11-27: исправление endianness rawcode (device log + build/install)

- Пользовательский тест: выделены виспы, tap по своему `egol` выбрал
  рудник. `dt_trace.txt` показал
  `target_type=65676F6C target_tap_order=0 intent=1` — то есть
  `egol` в big-endian. `GetUnitTypeId` возвращает FourCC как
  `a<<24 | b<<16 | c<<8 | d`; первая реализация собирала little-endian
  (`0x6C6F6765`), а T0 закреплял те же неверные dwords. Поэтому
  исключение не срабатывало.
- Исправление: `WC3_DT_RAWCODE` переведён на big-endian; numeric-тесты
  обновлены (`egol=0x65676F6C`, `ugol=0x75676F6C`,
  `hbot=0x68626F74`, `obot=0x6F626F74`, `ubot=0x75626F74`,
  `nbot=0x6E626F74`, `etrs=0x65747273`, `uarb=0x75617262`,
  `nzep=0x6E7A6570`); добавлен прямой regression assert на
  `0x65676F6C`. Документ обновлён.
- T0: `direct_touch`, `native_press_barrier` — зелёные;
  `git diff --check` чистый.
- Пересборка/установка:
  `tools/android/build_apk.sh --variant debug --install --serial emulator-5554`.
  `ideapad` worker недоступен; использованы `pc` и локальные воркеры
  (`workers=pc local=8 remote=4 jobs=12`). distcc не отключался.
- Native `libwc3gameactivity.so` — `160495432` байта; Gradle
  `BUILD SUCCESSFUL in 1m 16s`; streamed install — `Success`.
- APK: `build/android_app/wc3-debug.apk`, `178899365` байт,
  SHA-256 `1c24c3be5999437ba6a906000fc79e0346ee322523e322c3638e048fe1ff244c`.
  Установленный `base.apk` совпадает по размеру и SHA-256.
- Пакет `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-27 07:59:40`; устройство `emulator-5554`,
  `arm64-v8a`, Android `17`. T2/повторный пользовательский тест ещё
  не выполнялся.

## Rev 11: long tap по подконтрольной цели

### Симптом

При выделенном подконтрольном юните простой long tap без drag по своему
оплетённому руднику (`egol`) не выделял рудник. Пользователь ожидал
выделение, как при tap по обычному юниту.

### Корень

`dt_field_select_end()` в deferred-ветке безусловно вызывал
`dt_smart_order_at(..., attack_move=1)`. Long-tap путь не проверял
`target_controllable`, поэтому tap-исключение rev 9 (рудник/транспорт →
native right click) автоматически распространялось и на long tap.
План rev 10 фиксировал это как «long tap по подконтрольной цели отдаёт
приказ», но это расходится с ожиданием пользователя: long tap — жест
выбора/осмотра.

### Что изменено

- `wc3_dt_long_tap_unit_intent(selection_controlled, target_controllable)`:
  при `S=1` и `T=1` → `SELECT_UNIT`, при `T=0` → `ORDER_UNIT`; при `S=0`
  → `SELECT_UNIT` (executor в этом случае не откладывает native press).
- `dt_long_tap_at(hold)` в `hle_direct_touch.c`: левый pick в hold point,
  `dt_validate_unit`, `dt_unit_controlled`, затем select через
  `dt_native_press_deferred(hold, 0)` или прежний
  `dt_smart_order_at(hold, attack_move=1)`.
- `dt_field_select_begin()` сохраняет hold point в
  `select_deferred_x/y`; `dt_field_select_end()` разрешает цель в этой
  точке, а не в точке release. Дрейф в пределах 11 px не превращает
  long tap по руднику в приказ по земле.
- Tap-матрица rev 9 не изменилась: tap по своему `egol`/транспорту
  по-прежнему отдаёт native right-click; long tap теперь выбирает.
- Обычный свой юнит/здание по long tap тоже выбирается: это осознанная
  замена rev 10. Приказ по своим рудникам/транспортам остаётся на tap.

### Доказательства и ограничения

- Старый crash-trace (`wc3_crash_20261127_082540/dt_trace.txt`):
  tap по `egol` в pixel `1006,438` → `target_controlled=1`,
  `target_tap_order=1`, `intent=2`, `tap-order-native` — то есть tap
  действительно отдавал приказ.
- Там же long press в pixel `1065,467`: `FIELD_SELECT_BEGIN`, затем
  `FIELD_SELECT_DRAG_BEGIN` после превышения 11 px и большой drag. Это
  был drag, а не простой long tap; прямого лога простого long tap по
  руднику в доступных сессиях нет.
- Свежий `dt_trace.txt` из `wc3_dt_issue_20261127_0850` — menu-only
  (`route=LEGACY`, `in_game=0`); `sel_trace.txt` показывает, что
  выделение осталось на подконтрольном юните. Это согласуется с
  приказом вместо выбора, но не является отдельным логом жеста.
- `dt_trace.txt`/`sel_trace.txt` открываются с `"w"` на процесс, поэтому
  menu-сессия затирает map-сессию. Для T2 нужен запуск с чистым логом.

### Проверки

- `python3 tools/run_tests.py --test direct_touch` — ok, включая новый
  `test_long_tap_unit_intent`.
- `--test native_press_barrier` — ok; source audit проверяет
  `dt_long_tap_at`: `dt_validate_unit` → `dt_unit_controlled` →
  `wc3_dt_long_tap_unit_intent`, select-ветка вызывает
  `dt_native_press_deferred`, order-ветка — `dt_smart_order_at`.
- `--test controls_mode`, `--test gesture_lifetime` — зелёные.
- NDK `clang -fsyntax-only -Wall -Wextra -Werror` для
  `hle_direct_touch.c`: debug `0`, release `0`. В release
  `target_type` теперь под `#if WC3_DEBUG && WC3_DEBUG_INPUT`, иначе
  `-Wunused-variable`.
- `git diff --check` — чисто (только LF/CRLF предупреждения Git).
- Debug APK собран и установлен по явной команде:
  `tools/android/build_apk.sh --variant debug --install --serial emulator-5554`.
  Native `libwc3gameactivity.so` — `160504472` байта; Gradle
  `BUILD SUCCESSFUL in 1m 3s`; streamed install — `Success`.
- APK: `build/android_app/wc3-debug.apk`, `178908405` байт,
  SHA-256 `1ba33220923f0c2ceaab3c92886b02a775b64968ace1c59ab74bd8db7cc23fc7`.
  Установленный `base.apk` совпадает по размеру и SHA-256.
- Пакет `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-27 09:48:23`; устройство `emulator-5554`,
  `arm64-v8a`, Android `17`.
- В установленном APK проверены строки `field-long-tap-select`,
  `long-tap unit ... target_controlled=%d intent=%d` (новый формат без
  `target_tap_order`), `field-smart-order` и `field-attack-move`.

### Отдельный дефект: HLE VirtualAlloc

Падение `error 4096`, `SFile.cpp:4654`, `TerminateProcess code=1` —
не следствие smart-order/long-tap. Лог:
`[va] commit reject 46590000+1000 type=00001000 ra=3502A267`.
Storm `L_3502A21B` зарезервировал `0x46590000`, но следующий
`MEM_COMMIT` отклонён: резервирование отсутствует в `g_va_live`.
Наиболее вероятная причина — `VA_LIVE_MAX=4096` и тихое отбрасывание
записи в `va_live_add()`; отсутствие синхронизации `g_va_live`/
`g_va_free` между гостевыми потоками — вторичная гипотеза. Это
исправляется отдельно: растущая/потокобезопасная таблица, громкий отказ
вместо возврата непроверенного mapping, signal-safe `va_describe()`.
До исправления crash может повторяться независимо от long tap.

### Следующий T2 (после пересборки)

1. Выделен рабочий, tap по своему `egol` → приказ (регрессия rev 9).
2. Выделен рабочий, простой long tap без drag по `egol` → выбран рудник,
   приказа нет; в логе `field-long-tap-select`, `intent=1`.
3. Выделен нейтральный `ngad`, tap по `egol` → выбран рудник, приказа
   нет (`can_order=0`).
4. Выделен юнит, long tap по обычному своему юниту/зданию → выбран.
5. Выделен юнит, long tap по врагу/декорации → smart order; по земле →
   attack-move (`key vk=41`).
6. Проверить, что crash `SFile.cpp:4654` не воспроизводится; отдельно
   проверить VA-фикс.

## 2026-11-27: inventory gate и release rule (source-only)

### Причина

Верхний ряд слотов инвентаря пересекает field-rect: центры кнопок около
`y 0.8355`, поле заканчивается на `0.85`. Без отдельного gate'а нажатие
на слот уходило в FIELD и превращалось в world-click. Кроме того,
отпускание предмета над command card, inventory bar или unit grid
геометрически попадало в field-rect и могло стать world-drop; короткий
дрейф пальца за край слота также ронял предмет.

### Изменения

- HLE публикует объединение rect'ов живых кнопок слотов
  (`dt_inventory_snapshot()` → `wc3_hle_direct_touch_inventory_rect()`)
  в idle/service/final путях; `start/reset` очищают snapshot. Пустые
  слоты входят в объединение, поэтому нажатие на пустой слот остаётся
  HUD-нажатием.
- `dt_inventory_finish()` переведён на чистый helper
  `wc3_dt_inventory_release()` с результатами `CANCEL`, `USE`,
  `MOVE_SLOT`, `DROP_FIELD`. Порядок: stale source → destination slot →
  tap-slop `DT_INV_TAP_SLOP = 0.02` → field вне HUD → отмена. Целевой
  слот имеет приоритет над tap-slop; destination rect читается один раз
  и используется для клика.
- `dt_inventory_hud_contains()` исключает command card, inventory bar,
  unit grid, minimap, minimap panel, portrait и beacon. HUD больше не
  становится world-drop.
- Controls: добавлен inventory gate; порядок маршрутов —
  beacon → portrait → minimap → command → inventory → grid → field →
  NATIVE. Gate и его user очищаются при удалении sink'а.
- `host_shell.c` публикует inventory gate и очищает его вместе с
  остальными gate'ами.
- T0: матрица `wc3_dt_inventory_release()` в `tests/direct_touch_test.c`;
  NATIVE-маршрут инвентаря в `tests/controls_mode_test.c` на
  `(530, 830)`; source-audit `inventory_gesture` в
  `tools/run_tests.py`.

### Проверка

- T0: `direct_touch`, `controls_mode`, `inventory_gesture`,
  `native_press_barrier`, `gesture_lifetime` — проходят.
- NDK `clang -fsyntax-only -Wall -Wextra -Werror` для
  `hle_direct_touch.c`, `controls.c`, `host_shell.c` — debug и release
  проходят.
- `git diff --check` — чисто (только предупреждения CRLF).

### Не сделано

- Пересборка/установка не запускались: нет явной команды.
- T2 с реальным предметом не выполнен. Нужно проверить: tap по
  занятому слоту → использование; drag на другой слот → move/swap;
  drag в поле → drop; drag на HUD → отмена; tap с дрейфом →
  использование.
- Открытые вопросы 15–17: rect'ы пустых слотов, `MK_RBUTTON` в wParam
  следующего left-click, узкий зазор между inventory bar и command
  card (геометрически в field-rect, может дать drop).

## 2026-11-27: debug build/install (grid + inventory)

- Команда: `bash tools/android/build_apk.sh --variant debug --install
  --serial emulator-5554`.
- Native: exit 0; пересобраны `controls.c`, `hle_direct_touch.c`,
  `host_shell.c`; SO `160532992` байт.
- Gradle: `BUILD SUCCESSFUL in 1m 7s`; `Performing Streamed Install` →
  `Success`.
- Установлен `wc3.recomp.debug`: versionCode `2`, versionName
  `0.1.1-debug`, `lastUpdateTime=2026-11-27 10:56:53`.
- APK `build/android_app/wc3-debug.apk`, SHA-256
  `469999e5dc367efa0f0f45ef512d857dde1a0813e85f7e1f92125d0690981c1b`;
  pulled installed `base.apk` совпадает по хэшу.
- В упакованном SO присутствуют строки `grid-down`, `grid-move`,
  `grid-select`, `grid-select-unit`, `grid-switch`, `grid-target`,
  `grid-up`.
- T2 не выполнялся: нужен ручной прогон tap/drag по grid и inventory на
  устройстве.

## 2026-11-27: grid hit-test — диагноз и source-only правки

### Что показали трассы

- `touch_trace.txt`: касания в области сетки идут `gate => NATIVE (grid)`
  и emit'ят `POINTER_DOWN`/`UP`.
- `dt_trace.txt`: те же события имеют `event_route=NATIVE`,
  `service_route=FIELD`; строк `grid-down`/`grid-move`/`grid-select` нет.
  Значит gate работает, а свой жест grid не забирает.
- `rects[idle] grid=1(...)` публикуется, то есть `dt_grid_layout()`,
  видимость `+0x90` и rect'ы кнопок читаются. Разбор нативного
  `0x6F3DA470`/`0x6F3DA4E0`/`0x6F3DA7FA` подтверждает, что
  `button+0x124` — refcounted указатель на юнит ячейки, а
  `[button+0x90]` — её видимость; `dt_handle_unit()` совместим с этим
  полем. То есть отказ идёт внутри `dt_grid_context()` или
  `dt_grid_button_at()`, а не в gate'е и не в геометрии.

### Source-only изменения

- `dt_grid_context()` разделён: `dt_grid_ui()` делает только дешёвые
  проверки UI/gate/select-mode без guest-вызова; разрешение selection
  через `DT_FN_PLAYER` осталось в `dt_grid_context(c, ui, ...)` и теперь
  вызывается только после успешного hit-test'а. Это убирает guest-call
  из каждого DOWN/MOVE/UP и не даёт transient-отказу player lookup
  проглотить нажатие на валидную ячейку.
- `dt_grid_pointer()` DOWN сначала hit-test'ит ячейку, затем (для
  не-target жеста) разрешает selection. При отказе selection жест всё
  равно остаётся за grid: отпускание может выбрать юнит через manager;
  MOVE повторяет разрешение один раз при первом переходе в другую
  ячейку, чтобы временный отказ не отключал switch на весь drag.
- Command→grid target использует `dt_grid_ui()` вместо полного контекста.
- Добавлен debug-only (`WC3_DEBUG && WC3_DEBUG_INPUT`) дамп
  `dt_grid_dump_miss()`: при отказе hit-test'а печатает rows/cols, rect,
  `ref`, флаги `+0x5C` и результат `dt_handle_unit()` по каждой ячейке.
  Это позволит по следующему debug-прогону точно сказать, какая проверка
  отсекает касание.

### Проверка

- T0: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `grid_pattern`, `inventory_gesture` — проходят.
- `gcc -fsyntax-only` для `hle_direct_touch.c`: debug (`WC3_DEBUG=1`,
  `WC3_DEBUG_INPUT=1`) и release (`0/0`) — чисто.
- `git diff --check` — чисто.

### Сборка/установка (по явной команде)

- Команда: `bash tools/android/build_apk.sh --variant debug --install
  --serial emulator-5554`.
- Native/Gradle exit 0; `BUILD SUCCESSFUL in 1m 10s`.
- distcc не отключался: `workers=pc local=7 remote=4 jobs=11 variant=debug`;
  ideapad-worker был недоступен и пропущен скриптом.
- Лог: `/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_grid2.log`.
- Установлен `wc3.recomp.debug`: versionCode `2`, versionName
  `0.1.1-debug`, `lastUpdateTime=2026-11-27 11:55:40`.
- APK `build/android_app/wc3-debug.apk`, SHA-256
  `5facb1753c100a8e1cc69b2e49d6878f0f60aea3206d19b746b17c0777c94aca`;
  pulled installed `base.apk` совпадает по хэшу.
- `lib/arm64-v8a/libwc3gameactivity.so` — `160538384` байт; в нём есть
  `grid-no-selection`, `grid-ui-fail`, `grid-miss-ui`, `grid-miss-cell`,
  `grid-miss-row`, `grid-down`, `grid-move`, `grid-select`, `grid-switch`.
- T2 не выполнялся: нужен ручной прогон tap/drag по grid. После него
  читать `grid-miss-ui`/`grid-miss-cell` в `dt_trace.txt` и устранить
  конкретную проверку, отсекающую ячейку.

## 2026-11-27: свайп по кнопкам 1..8 — add-to-group

### Причина

- В `dt_trace.txt` для Shift+digit видно `group-add-merge a=3 b=13`,
  затем `group-add a=0 b=3`: выборка из 3 юнитов и группа из 13 юнитов
  не слились, в слот записалась только текущая выборка. Это и есть
  поведение «как long tap» (store).
- Граница видна в той же трассе: `group-add-merge a=5 b=11` дал
  `group-add ... b=13`, то есть 13-юнитный слот уже был создан и
  сохранился; следующий merge с `b=13` отвергся, а `a=13 b=3` тоже
  оставил 13. Значит, отказ срабатывает ровно на счётчике 13, а не на
  выборе или модификаторе.
- `dt_group_merge_set()` отвергал `src_count > DT_GROUP_SET_MAX`, а
  `DT_GROUP_SET_MAX` был равен 12. При `WC3_SELECTION_CAP=24/40` слот
  группы законно содержит 13+ юнитов, поэтому merge молча
  превращался в store.
- Вектор set'а в `0x6F268150` динамический: при росте он
  переаллоцируется и меняет указатель `+8`. Старый цикл merge читал
  `dst_array`, снятый до первого `SET_ADD`, поэтому после роста мог
  проверять дубликаты по освобождённому массиву.
- Почему симптом повторялся при выборке до 12: в той же трассе
  `a=3 b=13` — это `selection=3, group=13` (старый порядок трассы).
  Старый `DT_GROUP_SET_MAX=12` проверял **счётчик группы** до merge,
  поэтому 13 > 12 отвергало слияние, и в слот записывалась selection
  из 3 юнитов. Ограничение 12 относилось к группе, а не к выделению;
  после подъёма до 40 этот случай сливается.
- Вторая причина, объясняющая тот же симптом при выборке до 12:
  native `0x6F393D50` строит union **group-first**. Он экспортирует
  группу в `[ebp-0x54]`, выборку в `[ebp-0x44]`, затем добавляет
  сначала юниты группы, а потом выборки в `[ebp-0x34]` и сохраняет
  именно этот union. Старый HLE делал наоборот: добавлял группу в
  экспортированную выборку и сохранял её. Если union упирается в cap
  12, selection-first префикс — это вся выборка, поэтому слот
  выглядит заменённым выборкой, хотя native сохранил бы группу и
  добавил бы выборку в хвост.

### Правки

- `DT_GROUP_SET_MAX` поднят до 40 (структурный cap selection-профиля
  `SEL_STRUCT_CAP`), merge клампится по этому пределу.
- `dt_group_merge_set()` перечитывает `dst + DT_GROUP_SET_ARRAY` на
  каждой итерации; при выходе за предел или нечитаемом массиве пишет
  debug-only `group-add-bad-count`.
- Shift-путь теперь экспортирует группу в `set` как основу union,
  выборку — в отдельный `selection_set`, затем добавляет выборку в
  группу и сохраняет group-first union. Пустые группа/выборка
  обрабатываются без раннего выхода: `src_count`/`dst_count`/`live_count`
  проверяются только при ненулевом счётчике.
- Трасса `group-add-merge` теперь печатает `(group_count,
  selection_count)`; в старой сборке порядок был `(selection, group)`.
- В `controls.c` при неоднозначном батче с Ctrl и Shift приоритет у
  Shift: свайп всегда add-to-group, long tap остаётся store.
- T0 `group_chord` проверяет cap 40, перечитывание указателя,
  group-first порядок экспорта и merge, обработку пустых set'ов,
  трассу отказа, отложенный long press и профильные биндинги 1..8.

### Проверка

- T0: `group_chord`, `controls_mode`, `gesture_button_swipe`,
  `direct_touch`, `native_press_barrier`, `inventory_gesture`,
  `grid_pattern` — проходят.
- `gcc -fsyntax-only` для `hle_direct_touch.c`: debug и release — чисто.
- `git diff --check` — чисто.
- T2 не выполнялся: нужен новый debug APK и ручной свайп по группе с
  13+ юнитами и по группе/выборке в пределах 12, где union превышает
  12. В `dt_trace.txt` ожидается `group-add-merge a=<group>
  b=<selection>` (новый порядок) и `group-add ... b=<union>`; при
  переполнении cap в слоте остаются первые юниты группы, а не вся
  выборка. `group-add-bad-count` не должен появляться.

## 2026-11-27: портрет — CUnit/holder split, grid — CUnit

### Причина

- `dt_handle_unit()` использовал `0x6F1EEF90` и затем проверял класс
  CUnit по `[+0xC]`. `0x6F1EEF90` возвращает **holder** (класс
  `0x2B773375`) с handle в `[+0xC]` и serial в `[+0x10]`, поэтому
  сравнение handle с class id отсекало и портрет, и каждую ячейку
  grid. В результате `dt_portrait_unit()` возвращал 0, а
  `grid_button_at()` не находил ни одной живой ячейки.
- Резервный путь портрета читал `selection+0x1E4`, но это не primary
  CUnit: в трассе `+1E4=0`, при живом `+1E0`. Нативный primary для
  приказов и портрета — `0x6F290240(selection)` (первый CUnit активной
  подгруппы).
- Типы нативных путей разные:
  - `0x6F054530(handle, serial)` возвращает **CUnit** (class
    `0x2B61676C` в `[+0xC]`); его принимает synthetic `0x50065`
    (`dt_grid_target`).
  - `0x6F1EEF90` возвращает **holder** (class `0x2B773375`); его
    принимает `0x6F3635E0` (camera follow) и `0x6F290450` (selection
    add). Портрет хранит готовый holder в `[portrait+0x238]`; grid-
    событие `0x50065` берёт holder из `[[CUnit+0x6C]+0x124]`. Это не
    общий обратный переход: у юнита портрета `+0x124` может быть 0.
  - `dt_unit_position()` берёт **CUnit**, вызывает его vtable `+0xB8`
    (position subobject с handle `+8`/type `+0xC`) и передаёт его в
    `0x6F058900`; это отдельный subobject, не camera-follow holder.

### Правки

- `dt_handle_unit()` резолвит `[holder+0xC]/[holder+0x10]` через
  `0x6F054530` и возвращает CUnit. Прямая ветка «holder уже CUnit»
  удалена: она сравнивала handle с class id.
- Добавлен `dt_unit_holder(CPU*, CUnit*)` — обратный переход
  `[[unit+0x6C]+0x124]` с проверкой `0x6F0549F0`; используется только
  как fallback для selection, когда у портрета нет holder.
- `dt_grid_button_at()` теперь отдаёт CUnit и живой holder ячейки.
  DOWN/MOVE передают holder прямо в `dt_grid_switch`, UP — в
  `dt_grid_select_unit`; target mode берёт CUnit. Round-trip
  CUnit→holder из grid-пути убран: на тап/смену ячейки остаётся один
  guest-вызов `0x6F054530`, а не два.
- `dt_portrait_unit()` остаётся CUnit-функцией:
  - видимый holder портрета `[portrait+0x238]` резолвится
    `dt_handle_unit()`; невалидный/мёртвый holder не подменяется
    другим юнитом;
  - при пустом портрете primary CUnit берётся из `0x6F290240` с
    проверкой class/`[+0x20]`.
- `dt_portrait_follow_start()` получал CUnit из портрета и затем
  восстанавливал holder через `[[CUnit+0x6C]+0x124]`. Это поле —
  путь grid-события `0x50065` (`0x6F393430`), а не общий обратный
  переход: для юнита портрета оно даёт 0, trace
  `portrait-follow-no-holder a=453C1C00`. Нативный портрет
  (`0x6F3D33C0`, `0x6F3D3570`) holder не восстанавливает, а берёт
  `[portrait+0x238]` и валидирует его `0x6F0549F0`.
- `dt_portrait_lookup()` резолвит holder и CUnit за один вызов
  `0x6F054530`. `dt_portrait_follow_start()` передаёт holder портрета
  напрямую в `0x6F3635E0`; `dt_unit_holder()` остаётся только для
  fallback на selection. Trace `portrait-follow` пишет `holder` и
  `unit`, при отказе — `portrait-follow-no-holder`, при
  выключенном/невалидном портрете — `portrait-follow-blocked`.
- `dt_beacon_place_portrait()`, `dt_portrait_tap()` и target mode
  (`cmd-portrait-target`) продолжают работать с CUnit: position и
  synthetic `0x50065` принимают именно его.
- Удалены неиспользуемые `DT_SELECTION_PRIMARY=0x1E4` и
  `DT_FN_HANDLE_TO_UNIT=0x6F1EEF90`.

### Проверка

- T0: `direct_touch`, `controls_mode`, `native_press_barrier`,
  `grid_pattern`, `inventory_gesture`, `group_chord` — проходят.
- NDK `clang -fsyntax-only -Wall -Wextra -Werror` для
  `hle_direct_touch.c`: debug (`WC3_DEBUG=1`, `WC3_DEBUG_INPUT=1`) и
  release (`0/0`) — чисто.
- `git diff --check` — чисто.
- Сборка/установка выполнены: `bash tools/android/build_apk.sh --variant
  debug --install --serial emulator-5554`. Первый линк упал на
  transient abort Termux `ld.lld` 21.1.8 (`Pointer tag ... truncated`);
  повторный `ninja libwc3gameactivity.so` и полный перезапуск скрипта
  прошли.
- APK `build/android_app/wc3-debug.apk`, SHA-256
  `be9b317af62217651771f627692cbbec830e4237262cd4d1c2e196c16350fec0`;
  установленный `base.apk` совпадает по SHA-256. Пакет
  `wc3.recomp.debug`: versionCode `2`, versionName `0.1.1-debug`,
  `lastUpdateTime=2026-11-27 13:46:34`.
- В упакованном `libwc3gameactivity.so` есть `portrait-follow-no-holder`,
  `grid-miss-ui`, `grid-miss-cell`, `grid-select`, `cmd-portrait-target`.
- T2 предыдущего APK: приложение запускалось; удержание портрета дало
  `portrait-follow-no-holder a=453C1C00`, follow не стартовал. Причина
  и исправление — выше. Grid-путь в этой сессии отдельно не подтверждён.
- Повторная сборка/установка после правки holder (по явной команде):
  `bash tools/android/build_apk.sh --variant debug --install --serial
  emulator-5554`, BUILD SUCCESSFUL. APK
  `build/android_app/wc3-debug.apk`, 178945469 байт, SHA-256
  `df1c45fe27bcd25902c5f17842479153a0af11ed93940d8882a06c52beaaee88`;
  установленный `base.apk` совпадает по SHA-256, `lastUpdateTime=2026-11-27
  14:11:49`. В упакованном `.so` есть `portrait-follow` и
  `portrait-follow-blocked`.
- T2 после этой сборки не выполнялся: приложение не запускалось. При
  запуске ждать `portrait-follow holder=<h> unit=<u>`; если снова
  `portrait-follow-no-holder` — значит у портрета нет holder и сработал
  selection fallback.

## rev67 build/install (explicit user command, 2026-11-27 16:17)

Command: `bash tools/android/build_apk.sh --variant debug --install --serial
emulator-5554` (log:
`/data/user/0/com.termux/files/usr/tmp/opencode/build_debug_direct_touch_20261127.log`).
distcc auto: `workers=pc local=7 remote=4 jobs=11`; the unavailable
`ideapad` worker warning did not disable distcc.

- Build exit `0`, Gradle `BUILD SUCCESSFUL in 1m 12s`, streamed install
  `Success`.
- Rebuilt `hle_direct_touch.c`, `controls.c` and `direct_touch.c`; native
  `libwc3gameactivity.so` 160550288 bytes, built 16:13:32.
- APK `build/android_app/wc3-debug.apk`, 178954221 bytes, SHA-256
  `fd27fe878c43bd27206a73cf00feab5427a0b884abcb62a8df7cc3e0af0291eb`.
- Installed `wc3.recomp.debug`, versionCode `2`, versionName
  `0.1.1-debug`, `lastUpdateTime=2026-11-27 16:17:39`.  Installed
  `base.apk` SHA-256 and size match the local APK byte-for-byte.
- T0 before build: `direct_touch`, `direct_touch_wiring`, `controls_mode`,
  `controls_idle`, `native_press_barrier`, `inventory_gesture` pass;
  `git diff --check` clean apart from the pre-existing `controls.c`
  line-ending warning.
- The app was not launched; T2 for grid, target mode, long tap, camera pan
  and portrait follow is still pending.

## 2026-11-27: единая tap/long-tap политика для целей-юнитов (source-only)

- Дефект: при выделенном подконтрольном юните long tap без drag по другому
  обычному подконтрольному юниту (например, лучнику) не отдавал smart
  order: `wc3_dt_long_tap_unit_intent` возвращал `SELECT_UNIT` для любой
  controllable цели.  Tap по той же цели выбирал её — это правильно.  Для
  рудника/транспорта пара обратная: tap order, long select — это тоже
  правильно.
- Второй дефект: для неподконтрольной цели обе ветки возвращали
  `ORDER_UNIT`, поэтому при подконтрольном выделении такую цель нельзя
  было выбрать ни tap'ом, ни long tap'ом.  Исправление: tap остаётся
  smart order, long tap выбирает цель.  Без подконтрольного выделения
  источника приказа нет, поэтому `{select, select}` — это правильно.
- Причина: tap и long tap имели две независимые if-цепочки; long tap не
  знал про `target_tap_order`, поэтому обычный юнит и исключение
  обрабатывались одинаково.
- Решение: `Wc3DtUnitGesturePolicy { tap, long_tap }` и
  `wc3_dt_unit_gesture_policy()` — единственная матрица:
  - нет подконтрольного выделения → `{select, select}`;
  - обычная подконтрольная цель → `{select, order}`;
  - подконтрольное исключение → `{order, select}`;
  - неподконтрольная цель → `{order, select}`.
  При подконтрольном выделении пара всегда содержит ровно один `select`
  и один `order`; меняется только их порядок.  Обе обёртки
  `wc3_dt_tap_unit_intent`/`wc3_dt_long_tap_unit_intent` читают только
  поля политики; статический wiring-тест это фиксирует, а T0 проверяет
  инвариант «ровно один select + один order» для всех комбинаций.
- `dt_unit_controlled()` теперь применяет тот же owner-гейт, что и
  `dt_selection_controlled()`: нативный `0x6F66EC60` плюс owner `0..11`.
  Нейтральная цель (`owner 12..15`) не попадает в «обычную
  подконтрольную» пару, даже если нативный предикат вернул 1; для неё
  tap — smart order, long tap — select.
- `dt_long_tap_at()` теперь читает `target_type` и `target_tap_order` в
  release (раньше чтение типа было debug-only), передаёт признак в
  3-аргументный long intent и логирует `target_tap_order` + `intent`.
  Для обычного `CUnit` приказ идёт через существующий
  `dt_smart_order_at()` (route `NATIVE`/right-click), для
  `egol`/`ugol`/транспорта и неподконтрольного юнита — deferred native
  left click.  Не-юнит объект/декорация не проходит unit-политику и
  остаётся на smart-order.
- Для long tap = select добавлен `dt_long_tap_select_ready()`: на
  `FIELD_SELECT_BEGIN` (момент распознавания) он делает read-only pick,
  проверяет `CUnit` и `wc3_dt_long_tap_unit_intent(...) == SELECT_UNIT`,
  после чего `dt_field_select_begin()` сразу вызывает `dt_native_begin()`.
  Обычный long tap и long-tap drag сливаются в одно native-выделение:
  stationary release выбирает цель, движение сразу расширяет selection
  rectangle, без ожидания drag-threshold квадрата.  Для long tap = order
  отложенный путь сохранён: stationary release — smart order, drag после
  порога — selection rectangle.
- T0: `direct_touch` (матрица политики, инвариант пары и long intent),
  `direct_touch_wiring` (обе обёртки читают только политику),
  `native_press_barrier` (long path классифицирует тип до intent;
  immediate-путь стартует с `dt_long_tap_select_ready`/`dt_native_begin`
  до deferral; unit-политика не применяется к non-unit), `controls_mode`,
  `gesture_lifetime`, `inventory_gesture` — проходят.
  `clang -fsyntax-only -Wall -Wextra -Werror` debug/release = 0/0;
  `git diff --check` чистый, кроме прежних LF/CRLF предупреждений.
- Полный `python3 tools/run_tests.py --unit` после immediate/owner-gate
  правок (лог
  `/data/user/0/com.termux/files/usr/tmp/opencode/t0_unit_after_immediate_20261127.log`)
  завершился exit 1 из-за того же набора прежних/environment-гейтов
  (`docs`, `release_hygiene`, `gesture_mode`, corpus/layout/upstream и
  т.п.), что и предыдущий лог; `direct_touch`, `direct_touch_wiring`,
  `native_press_barrier`, `controls_mode`, `gesture_lifetime`,
  `inventory_gesture` в нём зелёные, новых падений нет.
- APK не пересобирался; установленный debug build содержит старую
  rev11-семантику long tap.  T2 после этой правки не запускался.  При
  следующей сборке проверить: long tap по лучнику → smart order, long tap
  по `egol` → select, tap по лучнику → select, tap по `egol` → order,
  long tap по врагу/нейтралу → select, tap по врагу/нейтралу → smart
  order; long tap + drag по `egol`/врагу → selection rectangle сразу с
  BEGIN, без ожидания drag-квадрата.

## 2026-11-27: настройки запуска разнесены по вкладкам (source-only)

- `activity_launch_settings.xml` больше не один длинный ScrollView: шапка
  (заголовок, Play, баннер ошибки) зафиксирована, ниже — три вкладки
  «Игра / Видео / Управление» и стандартный `ViewPager`
  (`androidx.viewpager.widget`, уже транзитивно доступен через
  AppCompat/fragment; новых зависимостей нет).
- Страницы: `page_launch_game.xml` (каталог игры, звук, скрытие курсора,
  лимит выделения, ядро CPU), `page_launch_video.xml` (разрешение, сетка,
  presentation, Vulkan driver, DXVK), `page_launch_controls.xml`
  (прозрачность оверлея, жесты, задержки). Порядок сохранения и валидация
  не менялись.
- Вкладки — стандартные `LinearLayout`/`TextView` с золотым индикатором;
  переключение тапом и свайпом, состояние вкладки синхронизировано с pager
  через `onPageSelected`.
- Подпись ядра CPU уточнена до «Ядро для выполнения основного потока
  игры»; пояснительный текст под сеткой (`parallel_cpu_hint`) и его строки
  удалены.
- Пункт режима жестов «Прямое касание…» переименован в «Адаптивное
  (по игровым условиям)»; поведение режима не менялось.
- Подсказка адаптивного режима переписана компактно с сохранением
  исходных формулировок: выделение (в т.ч. перетаскиванием), три случая
  цели, drag приказа и предмета.
- «Скрыть игровой курсор» перенесён в «Игру»; заголовок «Отображение» в
  «Видео» убран, сами настройки presentation остались.
- Pager растянут на всю ширину; горизонтальные отступы 24dp оставлены у
  шапки, вкладок и содержимого страниц, чтобы элементы не липли к краям.
- «Непрозрачность элементов управления» поднята в начало «Управления».
- Кнопки «Установить ZIP»/«Удалить»: auto-size 10–13sp, `maxLines=1`,
  padding 10dp — длинная подпись не переносится и не ломает центровку.
- Сборка не запускалась; T2 не проверялся. При следующей сборке проверить
  свайп и тапы вкладок, сохранение настроек на всех трёх страницах,
  видимость grid/gesture-групп и поведение при повороте.

## 2026-11-27: сигнал союзникам через CNetCommandAllyPing (source-only)

- Причина: `dt_add_beacon()` вызывал только `CMinimap::AddSignal`
  (`0x6F3B0A30`) — локальный ринг. Нативный путь кнопки сигнала и клика по
  миникарте/миру (`0x6F3C4DE0`) строит `CNetCommandAllyPing` (ID `0xA0068`,
  тип `0x68`) и отправляет его через `0x6F26FF00` → `0x6F26B5B0`;
  локальный ринг добавляет приёмный путь `0x6F26EE28` при обработке
  команды. Поэтому другие игроки не получали сигнал.
- `dt_add_beacon()` теперь вызывает `DT_FN_SEND_ALLY_PING = 0x6F3C4DE0` с
  указателем на мировую точку `{x, y}`. `AddSignal` оставлен как локальный
  fallback только вне сетевой игры (`[0x6FCE5518] & 0x100 == 0`), чтобы не
  дублировать ринг в сети.
- T0: `direct_touch`, `direct_touch_wiring` проходят; в wiring добавлена
  проверка адреса отправителя и порядка send/fallback. `clang
  -fsyntax-only` debug/release — 0/0. APK не пересобирался, T2 не
  запускался.
- При следующей сборке проверить: сигнал с кнопки и драг на миникарту видны
  союзнику; у отправителя нет двойного ринга; в одиночной игре локальный
  ринг остаётся.
- Остаётся риск: сериализатор `0x6F26B5B0` сам `AddSignal` не вызывает, но
  локальное применение команды может идти через `0x6F26EE28`. Если в
  одиночной игре эхо есть, fallback даст второй ринг; проверить на T2 и при
  дубле либо убрать fallback, либо вызывать его только при отсутствии эха.

## 2026-11-27: P1 дедупликация direct-touch (source-only)

- Основание: `docs/research/DIRECT_TOUCH_DEDUP_REAUDIT_2026-11-27.md`,
  пункты P1-1…P1-6. Поведение не меняется, только общие помощники и
  константы.
- P1-1: прямоугольник поля вынесен в
  `runtime/ipc/direct_touch_event.h` как `WC3_DT_FIELD_*`. HLE
  `dt_field_contains()` и host `direct_touch_field_contains()` плюс debug-лог
  маршрута используют его; локальные `DT_INV_FIELD_*` удалены.
- P1-2: ручные inclusive-проверки заменены на
  `wc3_dt_rect_contains_inclusive()` в beacon DOWN/UP, command portrait
  target и beacon TAP fallback; `wc3_dt_minimap_input_contains()` теперь
  делегирует тому же помощнику.
- P1-3: ручная slop-математика заменена на `wc3_dt_past_slop()` /
  `wc3_dt_command_moved()` в field defer, beacon move и command move.
  Отдельные константы `DT_CMD_TAP_SLOP`, `DT_FIELD_TAP_SLOP`,
  `DT_BEACON_TAP_SLOP`, `DT_INV_TAP_SLOP` оставлены раздельными: это
  независимые политики, общий alias не вводился.
- P1-4: `select_drag_begin_if_needed()` в
  `runtime/platform/android/controls/direct_touch.c` объединяет MOVE/UP
  ветки SELECT drag begin.
- P1-5: `find_role_pointer_id()` объединяет поиск camera/action pointer.
- P1-6: у `dt_command_targeting()` убран неиспользуемый параметр `type`.
- T0: `direct_touch`, `direct_touch_wiring` проходят; `clang
  -fsyntax-only` debug/release — 0/0; `git diff --check` чист. APK не
  пересобирался, T2 не запускался.

## 2026-11-27: crash target-mode grid tap (source-only)

- Симптом: после команды Death Knight's Coil тап по иконке гуля в нижней
  сетке selection падает в гостевом `L_6F3BF055`. Воспроизводится в debug,
  значит это не release-only дефект.
- Трасса: `POINTER_DOWN` на `n=0.4520,0.8627` при `target_active=1`,
  `probe begin#4 ... a=41F2DAF0`; `dt_grid_target()` шлёт synthetic
  `0x50065` в `0x6F3BF010` с `event+0xC = unit`. Нативный обработчик
  читает `[[unit+0x6C]+0x124]`; у выбранного CUnit `[unit+0x6C] == 8`,
  отсюда fault `0x10000012c` (guest VA `0x12C` = `8+0x124`).
- this regression прямой части P1: путь `dt_grid_target()` добавлен коммитом
  `9f06f56` (P1 «grid tap/drag selection»), не унаследован от старого дерева.
  Нативный grid-обработчик `0x6F393430` перед использованием холдера
  проверяет его через `0x6F0549F0`; целевой `0x6F3BF010` такой проверки
  не делает.
- Fix: `dt_grid_target()` перед dispatch вызывает уже существующий
  `dt_unit_holder(c, unit)` — тот же разбор `[[unit+0x6C]+0x124]` и
  валидацию `0x6F0549F0`. При отсутствии живого UI-подобъекта событие не
  шлётся, guest не падает. Матрица select/order, маршруты и жесты не
  изменились.
- T0: `direct_touch`, `direct_touch_wiring`, `inventory_gesture` проходят;
  `git diff --check` чист.
- Собрано и установлено по явной команде: `tools/android/build_apk.sh
  --variant debug --install`, distcc не отключался. APK
  `build/android_app/wc3-debug.apk`, SHA-256
  `ae1a3158722a59314a3373ab0fdb118f557fa3929f1469332cea55dec76ab528`,
  размер `178965621`. Установлен `wc3.recomp.debug` versionName `0.1.1-debug`;
  staged-копия `/storage/emulated/0/1/wc3-debug.apk` обновлена с
  `b25b4cac…` до того же хэша. T2 ещё не прогонялся.

## 2026-11-27: target-режим по иконкам героев (source-only)

- Источник: `CGameUI+0x3DC` → `CHeroBar`; `+0x154` — массив строк
  `CGridPanel`, 7 строк по 0x10 байт, `[row+8]` — массив слотов, `[row_ptr]`
  — единственный слот строки. Видимость слота — `slot+0x90`, её ставят
  show/hide-помощники `0x6F3C7C6B`/`0x6F3C7C2B` из rebuild
  `0x6F3C6E90`. Юнит берётся из health stat bar
  `[[slot+0x1CC]+0x154]`, fallback — mana `[[slot+0x1D0]+0x154]`;
  `slot+0x1D4` — только кэш портрета и очищается, источником не является.
- `dt_hero_snapshot()` публикует union видимых slot-прямоугольников через
  `dt_console_rect_read()`: `CFrame+0x44` у всех HUD-фреймов живёт в
  фиксированном 0.8×0.6 DDC-пространстве, включая hero bar. Getter
  `wc3_hle_direct_touch_hero_rect()`; host-гейт `hero` проверяется до поля,
  чтобы нижние слоты не уходили в FIELD.
- `dt_hero_pointer()` работает только на NATIVE-маршруте. При живом target
  mode (`ui+0x210`/`ui+0x1B4`) DOWN находит видимый слот и вызывает
  `dt_grid_target()` с `0x50065`; MOVE/UP/CANCEL этого pointer
  поглощаются. Без target mode обработчик возвращает 0 — обычный тап
  остаётся нативным и выбирает героя. Жест сбрасывается в FULL/PAUSE/STALE
  и при старте.
- T0: `hero_target`, `direct_touch`, `direct_touch_wiring`,
  `inventory_gesture` проходят; `clang -fsyntax-only` debug/release для
  `hle_direct_touch.c`, `controls.c`, `direct_touch.c` — 0/0;
  `git diff --check` чист. APK не пересобирался, T2 не запускался.
- При следующей сборке проверить: тап по иконке героя в target mode даёт
  приказ именно этому герою (не выделение); обычный тап по иконке
  по-прежнему выбирает героя; нет двойного приказа/двойного клика; сигнал
  союзнику и отсутствие двойного ринга у отправителя — из предыдущего
  пункта.
## 2026-11-27: root cause и исправление target-приказа по иконке сетки (source-only)

- Причина №1 (краш): `dt_grid_target()` клал CUnit в `event+0xC`, но нативный
  обработчик `0x6F3BF010` → `0x6F3BF055` читает `[[event+0xC]+0x6C]+0x124`
  как холдер. У юнита из иконки сетки `[unit+0x6C] == 8`, отсюда fault
  `8+0x124 = 0x12C`. Guard `dt_unit_holder()` убирал краш, но навсегда
  пропускал приказ (`grid-target-skip` на каждом тапе).
- Причина №2 (тихий no-op даже без краша): `0x6F3BF055` передаёт в
  `0x6F3C39B0` пару `(holder, [event+0x10], 0)`. Наш synthetic event оставлял
  `event+0x10 == 0`, а режим `0` в `0x6F3C39B0` — пустой (`0x6F3C3F41`).
  Режим `1` — приказ по юниту, `2` — по точке, `4` — отмена.
- Native-нагрузка `0x50065` — это фрейм (кнопка/портрет), а не CUnit;
  обработчик сам достаёт холдер из `[frame+0x6C]+0x124`. В сетке этот
  холдер уже есть: `dt_grid_button_at()` читает `[button+0x124]` и
  резолвит его через `dt_handle_unit()`.
- Fix: `dt_grid_target()` больше не шлёт synthetic event. Он вызывает
  `0x6F3C39B0` напрямую с живым холдером и режимом 1:
  `args = {holder, 1, 0}`, `ecx = target_mode`. Валидация холдера
  сохранена через `0x6F0549F0` (`DT_FN_HOLDER_ALIVE`) — тот же check,
  что делал старый guard. Маршрут хоста, порядок dispatch и остальные жесты
  не тронуты.
- Вызовы обновлены: сетка и command-drag передают `hit.holder`, портрет —
  `dt_portrait_lookup(..., &holder, ...)`, hero bar — `dt_unit_holder(unit)`
  (герои сохраняют UI-подобъект) с отдельным `hero-target-skip`.
- T0: `direct_touch`, `direct_touch_wiring`, `inventory_gesture`,
  `hero_target` проходят; release source audit `ungated 0`;
  `git diff --check` чист. APK **не** пересобирался и не устанавливался
  после этого исправления — нужна явная команда пользователя.
- При следующей сборке/T2 проверить Death Knight's Coil → иконка гуля:
  приказ применяется (юнит идёт на цель), нет краша и нет
  `grid-target-skip` в `dt_trace`; обычный тап по иконке всё ещё выбирает
  подгруппу.

### Сборка после исправления (по явной команде пользователя)

- `tools/android/build_apk.sh --variant debug --install`: успех, distcc не
  отключался (`workers=pc local=7 remote=4 jobs=11`).
- APK `build/android_app/wc3-debug.apk`, размер `178985509`, SHA-256
  `a66829b9b50c4de651c127899288e915b8244be1b5d303286d55d5cbf89a9251`.
- Установлен `wc3.recomp.debug`, `versionName=0.1.1-debug`;
  `pm path` подтверждает установку. T2 ещё не прогонялся.

## 2026-11-28: тап по неактивной подгруппе в сетке (debug APK)

- Симптом: при выделенном отряде из нескольких типов юнитов тап по ячейке
  неактивной подгруппы в selected-unit grid переключал подгруппу и сразу
  выделял только тапнутый юнит, схлопывая отряд.
- Причина: `dt_grid_pointer()` на DOWN уже вызывал `dt_grid_switch()`, а на
  UP правило `wc3_dt_grid_release_select()` не знало о переключении и для
  любого тапа в той же ячейке вызывало `dt_grid_select_unit()`. То есть
  один и тот же tap выполнял и активацию подгруппы, и одиночное выделение.
- Присланный `dt_trace.txt` содержит только загрузку карты и нажатия до
  появления UI; строк `grid-down`/`grid-switch`/`grid-select` в нём нет,
  поэтому причина определена по коду и покрыта T0.
- Fix: `dt_grid_switch()` теперь возвращает 1, когда активная подгруппа
  действительно сменилась; DOWN сохраняет это в `g_grid.switched`.
  `wc3_dt_grid_release_select()` получил `subgroup_switched` и больше не
  выбирает юнит после активации другой подгруппы. Тап по ячейке уже
  активной подгруппы по-прежнему выбирает этот юнит; drag по ячейкам
  по-прежнему только переключает подгруппы. Добавлена debug-трасса
  `grid-subgroup`.
- T0: `direct_touch` (новый случай матрицы), `direct_touch_wiring`
  (DOWN хранит switched, UP его учитывает), `native_press_barrier`,
  `controls_mode`, `controls_idle`, `gesture_lifetime`,
  `inventory_gesture`, `hero_target`, `grid_pattern`, `group_chord` —
  проходят. `gcc -fsyntax-only` debug — чисто; release проходит с прежним
  предупреждением `unused parameter 'unit'` в `dt_grid_target()` при
  выключенных trace-макросах. `git diff --check` чист.
- Windows build: `esp_local` извлекал basename только после `/`, поэтому
  входные пути вида `E:\...` давали неверный выходной путь и стадия падала
  с `cannot open output`. `path_base()` теперь понимает и `\`, и `/`.
- Debug APK собран и установлен:
  `tools/android/build_apk.ps1 -Variant debug -Install
  -Serial 10.16.32.239:5555`; лог
  `build/logs/apk_grid_subgroup_20261128_relift.log`. APK
  `build/android_app/wc3-debug.apk`, размер `178981189`, SHA-256
  `cf712c49eedc543740b012ee37a1aba05e74feed747c4fdc7c9ed34fb3429d6d`.
  Установлен `wc3.recomp.debug`, versionCode `2`, versionName
  `0.1.1-debug`, `lastUpdateTime=2026-11-28 00:23:46`;
  `[apk] native packaged .so matches debug`, установка `Success`.
- В локальном APK `lib/arm64-v8a/libwc3gameactivity.so` присутствуют
  строки `grid-subgroup` и `grid-switch`, то есть новая ветка попала в
  собранный бинарник.
- T2 ещё не выполнялся. Проверить на устройстве: тап по неактивной
  подгруппе оставляет весь отряд и подсвечивает подгруппу (`grid-switch`
  без `grid-select`); повторный тап по той же ячейке выбирает один юнит
  (`grid-select`); drag по сетке переключает подгруппы.

## 2026-11-28: дизайн политики tap/long-tap по смарт-приказу

- Написан `docs/research/SMART_ORDER_GESTURE_POLICY_2026-11-28.md`
  (rev 1, `proposed`, не норма). Это дизайн, код не менялся.
- Правило: low-priority только move (`0xD0012`) и set rally
  (`0xD000C`). Если смарт-приказ выделения по цели тапа резолвится в
  low — tap select / long order; иначе tap order / long select; без
  подконтрольного выделения оба жеста select/clear.
- Текущее rawcode-исключение `egol/ugol/hbot/obot/ubot/nbot/etrs/nzep/
  uarb` заменяется факт-классификатором: hostile, gold_mine,
  transport, damaged+mechanical, item, tree, а также source-факты
  move/attack/harvest/repair/rally/inventory/building. Агрегат:
  high, если хотя бы один выбранный юнит резолвит high; low только
  если все low; unknown = high.
- Доказательная база: ability-list walk `CUnit+0x1DC`/`0x6F061320`,
  next `+0x24` (тот же walk, что в `0x6F69E040`); vtables
  `CAbilityMove/Attack/Harvest/Repair/Rally/Inventory/GoldMine/
  CargoHold`; mechanical `[CUnit+0x248] & 0x10`; building
  `0x6F68C190(unit, 0)`; life/max life через `0x6F687270`; hostility
  через alliance mask `0x6F25BA40`/`0x6F056A40`; нативный
  selection-wide query `0x6F293FB0` — не Order ID resolver, поэтому
  нужен собственный классификатор.
- Рекомендация: этап 1 — только unit-цели (закрывает текущее
  исключение); этап 2 — ground (буквальное правило меняет tap move →
  select и long attack-move → smart move, нужно отдельное решение);
  этап 3 — non-unit объекты (нужен контракт «select» для item/дерева).
- Fallback при неудачной пробе — `target_controllable` (ordinary/
  uncontrollable), с логом `facts=0`; rawcode-список в продакшн-путь
  не возвращается.
- Документ добавлен в `docs/README.md`. На момент записи T0/T2 не
  запускались, исходники не менялись. Обновление: этап 1 реализован,
  см. следующую запись.

## 2026-11-28: этап 1 политики tap/long-tap по смарт-приказу (source-only)

- Реализован этап 1: для целей-юнитов решение принимается по фактам
  смарт-приказа, rawcode-исключение `egol/ugol/транспорты` удалено из
  продакшн-пути.
- `runtime/hle/android/hle_direct_touch_intent.h`: добавлены
  `Wc3DtSmartTargetKind`, `Wc3DtSmartClass`, `Wc3DtSmartSourceFacts`,
  `Wc3DtSmartTargetFacts`, `wc3_dt_smart_unit_class()`,
  `wc3_dt_smart_is_low()`; политика
  `wc3_dt_unit_gesture_policy(selection_controlled, smart_is_low)`;
  обёртки `wc3_dt_tap_unit_intent()`, `wc3_dt_long_tap_unit_intent()`,
  `wc3_dt_field_tap_intent()` переведены на 5 аргументов. Rawcode-
  макросы и `wc3_dt_unit_type_tap_order()` удалены.
- `runtime/hle/android/hle_direct_touch.c`: добавлены
  `dt_unit_ability_flags()` (walk `CUnit+0x1DC` → `0x6F061320`, next
  `+0x24`, vtable `[ability]`), `dt_player_is_enemy()` (manager →
  local player → `0x6F25BA40` → `0x6F056A40(alliance+0x38)` → bit
  owner slot `CUnit+0x58`), `dt_unit_damaged()` (`0x6F687270`,
  state 0/1), `dt_smart_source_facts()`, `dt_smart_target_facts()`,
  `dt_collect_smart_sources()` (`selection+0x1F4`, unit `+8`, next
  `+4`, cap 40, только `controlled=1`), `dt_smart_is_low()`.
  `dt_tap()`, `dt_long_tap_at()`, `dt_long_tap_select_ready()`
  вызывают `dt_smart_is_low()` и новую политику.
- Gold-harvest отделён от lumber-only: `CAbilityHarvest`,
  `CAbilityAcolyteHarvest`, `CAbilityWispHarvest` дают
  `has_gold_harvest`; `CAbilityHarvestLumber` — только
  `has_harvest`. Ghoul на руднике теперь low.
- Neutral Passive (slot 12) рудник/транспорт обрабатывается до hostile:
  нейтральный `ngol` + рабочий → harvest (high), нейтральный транспорт
  + подвижный → board (high); вражеский (player-owned) остаётся в
  hostile-ветке.
- Tree: рабочий harvest, боец attack; tree без harvest и без attack —
  move (low).
- Нечитаемая ability-цепь или `GetUnitState` — не «нет способностей»,
  а fallback `target_controllable`; добавлен sentinel
  `DT_ABILITY_INVALID`.
- Fallback при нечитаемых фактах — `smart_is_low =
  target_controllable`; rawcode-список не возвращается. Ground и
  non-unit объекты не тронуты (этапы 2/3 остаются отдельными
  решениями).
- Лог: `smart target hostile=… neutral=… gold=… transport=…
  damaged=… mechanical=… sources=… low=…`.
- T0: `direct_touch` — ok; `direct_touch_wiring` — ok;
  `native_press_barrier` — ok; объект `hle_direct_touch.c`
  собирается в debug NDK сборке. Полный `--unit` в этом окружении
  падает на посторонних тестах (`platform_headless` — `ETIMEDOUT` и
  `guest_window.h`, `docs` — старые broken links, `gesture_mode` —
  camera scroll), к этой правке отношения не имеют.
- T2 не прогонялся. Проверить матрицу §12.2 документа: рабочий/
  не-рабочий на `ugol`/`egol`/`ngol`, транспорт, damaged mechanical,
  hostile, item/tree (этап 1 — без изменений), ground (без
  изменений), смешанное выделение, `facts=0`.
- `docs/research/SMART_ORDER_GESTURE_POLICY_2026-11-28.md` переведён
  в rev 2, статус «реализовано, этап 1». `docs/README.md` уже
  содержит документ. `git diff --check` — см. финальную проверку.

## 2026-11-28: T2 fix — повреждённое здание без mechanical-бита

- T2: рабочий + повреждённое custom-здание `eaom` (rawcode `65616F6D`)
  дал `smart target ... damaged=1 mechanical=0 ... low=1`; tap выбрал
  здание вместо repair. Причина: `is_building` не входил в target-факты,
  а repair-ветка требовала `mechanical`.
- Добавлен `Wc3DtSmartTargetFacts.is_building`
  (`0x6F68C190(unit, 0)`); repair-ветка:
  `damaged && !neutral_passive && (mechanical || is_building)`.
  Neutral Passive исключён.
- Лог расширен: `building=…` и per-source
  `smart source[i] move=… attack=… harvest=… gold=… repair=… rally=…
  inventory=… building=…`.
- T0: `direct_touch`, `direct_touch_wiring`, `native_press_barrier` —
  ok; объект собирается. Остальные T2-сценарии ещё не прогонялись.
- Документ переведён в rev 3; §4.2/§5.1/§8.3/§12.1/§12.2.1/§13.6c
  обновлены.

## 2026-11-28: rev 4 — нативный обход способностей вместо ручного классификатора

- Найден read-only путь получить именно ту способность, которую игра
  выберет для смарт-приказа. `0x6F69E040` (внутренний обход
  `0x6F293FB0`) для каждой способности вызывает `vtable+0xA0` (тип цели)
  и `vtable+0x250(order, player_id, desc, 3)` (query-валидатор). Это не
  исполнитель приказа: move/harvest/repair используют общий
  `0x6F43B7A0`, rally — `0x6F43B5F0`, attack — `0x6F49EFC0`; все только
  возвращают `0`/`0xDD`.
- В `hle_direct_touch.c` добавлены `dt_ability_target_type()`,
  `dt_ability_query()`, `dt_native_smart_unit_ability()` и
  `dt_native_smart_ability_low()`. Обход идёт по `CUnit+0x1DC` /
  `ability+0x24`, резолвит через `0x6F061320`, пропускает
  `vtable+0xA0 != 0` и принимает `+0x250 == 0` только когда поля
  способности `+0x40`, `+0x3C`, `+0x44` не положительны (иначе `0`
  превращается в `0xDD`/`0xB9`, как в `0x6F69E040`). Обход ведёт
  минимум кода и логирует каждую способность (`smart ability`).
- Классификация выбранной способности: `CAbilityMove` (`0x6FB62794`) и
  `CAbilityRally` (`0x6FAD71CC`) — low; всё остальное — high. Агрегат:
  low только если все подконтрольные юниты выбрали move/rally; любой
  high или неразрешённый юнит — high.
- `dt_smart_is_low()` теперь: нативный обход способностей → старый
  selection-wide branch query `0x6F293FB0` → `target_controllable`.
  Ручной классификатор только считается для сравнения в логе
  (`manual_low`), но больше не участвует в решении.
- `Wc3DtSmartSourceFacts` получил поле `unit` (guest CUnit), чтобы
  нативный обход использовал тот же юнит, из которого прочитаны факты.
- Документ переведён в rev 4; добавлен §3.1 с описанием нативного
  обхода и таблицей vtable → low/high.
- T0: `direct_touch` — ok; объект `hle_direct_touch.c` собирается.
- Дальше: полная debug-сборка/APK, T2 рабочего на повреждённом `eaom`
  и остальная unit-матрица; проверить в trace `smart native ability[...]`
  и `ability_low`.

## 2026-11-28: rev 5 — один проход обхода, smart-lock и защита указателей

- Rev 4 debug APK падал с SIGSEGV (exit 139) на тапе по зданию при
  выделенном отряде. Trace обрывался после `smart source[7]`: ни
  `smart ability`, ни `smart native branch`, ни `smart target` не
  печатались. Tombstone и `[crash]` handler отсутствуют.
- Найдены две неэффективности rev 4: `dt_smart_is_low()` всегда вызывал
  и обход способностей, и selection-wide branch query `0x6F293FB0`;
  `dt_native_smart_ability_low()` заново собирал источники и строил
  второй target descriptor.
- Rev 5 в `hle_direct_touch.c`:
  - `DtSmartProbe` (`desc`, `order`, `player_id`) строится один раз в
    `dt_smart_probe_begin()` и освобождается в `dt_smart_probe_end()`;
  - `dt_smart_is_low()` собирает источники один раз и передаёт их в
    `dt_native_smart_ability_low(c, selection, sources, count, &probe,
    &low)`;
  - обход способностей — основной путь; `dt_native_smart_is_low()`
    вызывается только если обход вернул 0 (не смог назвать
    способность), а не безусловно;
  - ранний выход на первом high-юните: остальные юниты уже не могут
    сделать агрегат low;
  - обход держит smart-lock `0x6F3774E0` / `0x6F3760D0` на всех путях,
    включая ошибку;
  - `dt_guest_code()` проверяет, что `vtable+0xA0` и `vtable+0x250`
    указывают в `.text` игры (`0x6F001000..0x6FA7B74A`) и страница
    committed; битый handle не может увести исполнение в данные;
  - добавлены пошаговые логи `smart probe desc`, `smart walk`,
    `smart walk resolve`, `smart ability target-call`,
    `smart ability query-call`, чтобы следующее падение точно
    локализовалось.
- Ручной классификатор (`manual_low`) по-прежнему только
  диагностическая строка trace; решение не принимает. Удалить после T2.
- T0: `direct_touch` и `direct_touch_wiring` — ok; объект
  `hle_direct_touch.c.o` собирается. Debug native собран
  (`build_app.sh --variant debug`, distcc по умолчанию, без
  `WC3_DIST_AUTO=0`); APK ставится/запускается.
- Дальше: воспроизвести «выделенный отряд + тап по зданию», проверить
  последнюю строку `smart walk` и отсутствие падения; затем T2:
  рабочий + повреждённый `eaom` (repair, high), целое здание (move, low),
  `ugol`/`egol`/`ngol` рабочий vs не-рабочий, транспорты, враг,
  item/дерево, без выделения, нейтральный `ngol`/`nbot`, вражеский
  рудник/транспорт.

### rev-6: дескриптор без резолвера позиции, устранение SIGSEGV на отряде
- `0x6F6A2C50` валился на здании/руднике: `0x6F058900(target+0x30)` →
  `0x6F05A970` → `0x6F161040(0)`. `dt_smart_probe_begin()` теперь сам
  заполняет 0x18-байтный дескриптор из `[target+0x50/+0x58/+0x5C]`,
  `[target+0x48]&0xFF` и берёт позицию из pick-контекста (`at.wx/at.wy`).
  Обход способностей и `0x6F293FB0` остаются игровыми.
- Пробный вызов `0x6F21B730(handle=pick+0x08)` привёл к SIGSEGV с
  выделенным отрядом (trace обрывался сразу после `smart source[7]`):
  функция читает `[handle]` как vtable и вызывает `[vtable+0x1C]`, а
  `pick+0x08` — непрозрачный указатель. Вызов полностью убран, сборка
  и APK переустановлены.
- Поведение «тап по руднику/зданию выделяет вместо приказа» остаётся:
  валидаторы `vtable+0x250` возвращают `0xDD`, fallback —
  `target_controllable`. Ручной классификатор в решение не допущен.
- Проверять только по логам: тапы на устройство запрещены пользователем.

### rev-7: резолв смарт-приказа только игровым запросом
- Удалён ручной обход vtables способностей из пути решения
  (`dt_native_smart_ability_low` и его хелперы). В реализации остался
  только список низких приказов move `0xD0012` / rally `0xD000C`.
- `dt_smart_is_low()` запрашивает игру через `0x6F293FB0` для двух
  кандидатов дескриптора (pick-юнит и `[pick+0x50]`) и выбирает
  результат, который игра приняла (код < `0xDD`). Логи
  `smart candidate[i]` и `smart native branch` показывают оба вызова.
- Замерено по lifted-коду: `0x6F69E040` берёт минимальный код по
  способностям; `0xDD` = «ни одна способность не приняла» → move;
  `0` = принятый ability order. Вне клик-хендлера валидаторы
  возвращают `0xDD`, поэтому нужен корректный дескриптор цели.
- T0: `direct_touch` — ok; debug native собран. APK перепакован.
  Тапы на устройство не посылались (запрет пользователя); T2
  ожидает проверки пользователем по логам.

### rev-7: диагноз, почему probe не определяет приказ
- Разбор trace: для CUnit-pick `0x6F21B730` отклоняет объект
  (`valid=00000000`), синтетический ghost-хендлер не вызывается
  (`route=2 result=5`), приказ выдаёт только native right-click replay.
  Жест при этом решает отдельный probe — конвейеры не согласованы.
- Probe вручную собирает дескриптор из CUnit: `desc+4=[unit+0x58]` —
  это owner (0), а move-валидатор `0x6F6AF0A0` проверяет
  `byte [desc+4] & 0x1E`; поэтому candidate[0] всегда `0xDD`.
- candidate[1] = `[unit+0x50]` — link/attachment (`vtable=6F6D6355`),
  не юнит; только он даёт коды `< 0xDD` (`0xDC`/`0xB9`/`0x98`), и от
  него зависит решение.
- `0xDC` — не high: `0x6F36D390` для него не выдаёт приказ
  (`0x6F370DA0(0xDC)=0`). Политика `result != 0 && flag == 0`
  считает `0xDC` high, отсюда тапы-приказы по `etol`/`emow`/`eate`.
- Точная причина пяти ошибочных тапов: `0x6F69E089` ставит
  `[0x6FD707E8]=1` только при `eax == 0xDC`. Это маркер
  «цель-юнит, способность не принята», а не «high». `0x6F36D390`
  для `0xDC` приказ не выдаёт (`0x6F370DA0(0xDC)=0`). Граница
  должна быть high ⇔ `result < 0xDC`; текущее
  `result != 0 && flag == 0` считает `0xDC` high. Trace: 8×`0x98`
  (flag=1), 5×`0xDC` (flag=1), 7×`0xDD` (flag=0).
- Решение: сначала поправить границу на `< 0xDC` и проверить те же
  пять тапов плюс `0x98`-кейсы; структурный вариант (нативное
  действие + наблюдение приказа либо нативный запрос по классу
  цели) — только если останутся расхождения. Подробности —
  `docs/research/SMART_ORDER_GESTURE_POLICY_2026-11-28.md`, §12.3.8.

### rev-8: граница `0xDC` и удаление ручного классификатора (реализовано)
- `wc3_dt_native_smart_is_low` теперь
  `result != 0 && (flag == 0 || result >= 0xDC)`. Это сохраняет
  `flag=0` → ground move (low) и делает `0xDC`/flag=1 низким
  (цель-юнит, способность не принята), а `< 0xDC`/flag=1 — высоким.
- В цикле кандидатов `dt_smart_is_low` break при `result < 0xDC`
  (было `< 0xDD`), чтобы `0xDC` не обрывал поиск второго кандидата.
- Удалён ручной классификатор и определение рудника/транспорта:
  `Wc3DtSmartSourceFacts`/`Wc3DtSmartTargetFacts`,
  `wc3_dt_smart_unit_class`/`wc3_dt_smart_is_low`,
  `dt_smart_source_facts`/`dt_smart_target_facts`/
  `dt_collect_smart_sources`/`dt_unit_ability_flags`,
  `dt_unit_damaged`/`dt_player_is_enemy`, `DT_VT_ABILITY_*`,
  `DT_ABILITY_*`, логи `gold=`, `transport=`, `manual_low=`,
  `smart source[...]`.  Решение — только ответ игры
  `0x6F293FB0` + low-list move/rally.
- T0: `test_smart_unit_class`/`test_smart_is_low` удалены;
  `test_native_smart_branch` обновлён (`0xDD`/flag=1 → low,
  `0xDC`/flag=0|1 → low, `0x98`/flag=0|1 → low|high).
  `direct_touch` и `direct_touch_wiring` зелёные; source audit
  теперь запрещает старые fact-probes и `gold_mine`/`transport`.
- Native debug build (distcc) — ok; `hle_direct_touch.c` собран,
  `.so` слинкован, финальный аудит чистый.  APK собран, установлен
  и запущен (`wc3.recomp.debug`).
- Дальше: T2 по логам — пять бывших ошибочных тапов + повреждённое
  здание.  Детали, критерии и откат — §16 документа политики.

### rev-8b: убран link-кандидат `[target_unit+0x50]` (реализовано)
- Свежий trace после rev 8: `0xDC`/flag=1 уже low=1, но `eaom`
  (t=21519930), `egol` (t=21523581), `ewsp` (t=21542256) всё ещё
  tap-order.  У всех target unit = `0xDD` low, `[+0x50]` = `0x98`
  high; минимум выбирал `0x98`.
- `dt_smart_is_low` теперь опрашивает только `target_unit`.
  Link-кандидат удалён: его `0x98` — способность выделенных юнитов
  (harvest), а не резолв цели.  Лог:
  `smart target controllable=... unit=... result=... flag=... low=...`;
  `smart candidate[...]` больше нет.
- Ожидание: `0xDC`/`0xDD` целевого юнита → low/select (пять бывших
  целей, целое здание, рудник); `0x98` целевого юнита → high/repair
  (повреждённое здание); `0`/`<0xDC` → high по правилу.
- T0: `direct_touch`, `direct_touch_wiring` — ok.  Native debug
  собран (`built debug`, SoftFloat audit clean); в `.so` есть
  `smart target controllable=`, строки `smart candidate` нет.
  APK собран, установлен и запущен (`wc3.recomp.debug`, PID 15497).
  T2 — по логам.

### rev-8c (откат): `0` остаётся high; selection — корень
- Попытка трактовать `0` на controllable цели как low ошибочна:
  `0` — принятая ability выделенного юнита (entangle/replenish),
  игра сама говорит high; tap order, long tap select.  Override
  ломал `emow`/ability и противоречил таблице §16.6.
- Trace 19:35: long-tap жест сработал (`long-tap-select-ready`
  t=23993454/23994405), но `controlled selection` — предыдущая
  цель (`egol`/`etol`), не герой.  Tap-select меняет выделение;
  следующий tap/long tap идёт от цели.  Пять бывших багов с
  героем — только первый tap (t=23988929 `0xDD low=1`).
- Правильная проверка: перед каждым target снова выделить
  героя/отряд.  Тогда пять целей `0xDC`/`0xDD` low, long tap
  заказывает от героя.
- Override убран из рабочего дерева; T0 `direct_touch`/
  `direct_touch_wiring` — ok; native debug пересобирается.

### rev-9 (план → реализация): подлинный дескриптор смарт-приказа
- Trace 19:46: виспы на руднике и повреждённое здание дают
  `0xDD low=1` → select; `0x98` в лоте нет.  Причина — ручной
  дескриптор: `+0x10/+0x14` = world-координаты вместо выхода
  `0x6F058900 → 0x6F05A970` (нативный билдер `0x6F6A2C50`).
- План задокументирован в `docs/research/SMART_ORDER_GESTURE_POLICY_2026-11-28.md`
  §16.11.  В `dt_smart_probe_begin` добавлен вызов
  `0x6F6A2C50(desc, target_unit)`; поля читаются обратно в лог
  (`d0/d4/d8/dC/d10/d14`), world-координаты остаются только в
  логе.  При отказе билдера — `smart probe desc-build-failed` и
  fallback `target_controllable`.
- Predicate/политика/аргументы запроса не менялись.  Нет
  классификатора, rawcode/target-class, link-override и
  `0 + controllable`.
- T0 и сборка — после правки.

### rev-9 (откат): `0x6F6A2C50` падает на зданиях/руднике
- Trace 20:07: тап по `egol` с отрядом вызвал SIGSEGV.  `smart probe
  prep` нет — падение внутри `dt_smart_probe_begin` до лога.
  Backtrace: `wc3_hle_direct_touch_service` → `wc3_hle_call_guest`
  → `L_6F6A2C50+A0` → `L_6F058900+88` → `L_6F05A970+F4` →
  `L_6F161040+3C`; signal 11 at `0x100000074`.
- Корень: `0x6F6A2C50` передаёт `ecx=target+0x30` в `0x6F058900`
  → `0x6F05A970`, которая трактует его как живой position-handle.
  У зданий/рудника его нет.  Старый ручной дескриптор обходил этот
  путь; hypothesis «0x6F058900 только zero local» была неполной.
- Вызов `0x6F6A2C50` откачен, восстановлен ручной дескриптор.
  Стабильность возвращена; кейс виспов остаётся нерешённым.
- Дальше: вариант 1 §12.3.7 — native right-click + чтение реального
  приказа + сравнение только с `0xD0012`/`0xD000C`, low → rollback
  в select.  Подробности в §16.12 проекта документа.

### rev-10: дескриптор из ghost-объекта пика
- Корень rev-9 найден: `0x6F6A2C50` ждёт ghost из pick context
  (`pick+0x08`, он же `CUnit+0x28`), а не CUnit.  У CUnit `+0x30`
  — rawcode; у ghost `+0x30` — position handle, а
  `+0x48/+0x50/+0x58/+0x5C` — нужные резолверу поля.
- Trace 20:19: `tap pickctx +08=628E12D4 +0C=64A90634`,
  `probe tap-picked ... f28=628E12D4`; старый probe читал
  `t50=64730198` с CUnit и получал `0xDD low=1`.
- `dt_pick_source(&at)` читает ghost из `pick+0x08`; fallback —
  `[unit+0x28]`.  `dt_smart_probe_begin` берёт
  `+0x00/+0x04/+0x08/+0x0C` у ghost, `+0x10/+0x14` — world из
  pick.  `0x6F058900/0x6F05A970` не вызываются, SIGSEGV-путь
  закрыт.  Три call site передают source.
- Логи: `smart probe prep ... src=... svt=... src_ok=...` и
  `smart probe fields s50=... t50=...`.
- T0 `direct_touch`/`direct_touch_wiring` — ok.  Native debug
  собран (SoftFloat clean), APK установлен и запущен
  (PID 14257).  Ждём T2: виспы→`egol`, повреждённое здание,
  пять целей с повторным выделением героя.

### rev-15: rally отделяется от attack/repair concrete-order запросом
- Корень: `0x6F293FB0` возвращает статус валидатора, а не Order ID.
  `result=0` означает «любая принятая unit-target способность»: rally,
  attack, repair. Rev 14 считал 0 high, поэтому rally не фильтровался.
  Movement даёт `0xDC`/`0xDD` и уже low.
- По `game.dll`: rally vtable `0x6FAD71CC`, `+0x250 = 0x6F43B5F0`
  мапит smart `0xD0003` → `0xD000C` и зовёт `+0x264 = 0x6F43B550`,
  который возвращает 0 при успехе. `CAbilityMove` (`0x6FB62794`)
  `0xD000C` отвергает. Повтор запроса с concrete `0xD000C`
  отделяет rally без перечисления ability/vtable в контроле.
- `dt_native_rally_query_unit()` + чистая `wc3_dt_rally_is_low()`;
  `dt_native_smart_is_low()` комбинирует `branch_low || rally_low`
  и логирует `rally=... rally_low=... low=...`.
- Раскладка меняется только для подконтрольного выделения и юнит-цели
  (уточнение пользователя). Земля не тронута: tap-order и long-tap
  attack-move как были. Repair (`0x98` branch + `0xDD` rally) остаётся high.
- T0 `direct_touch`/`direct_touch_wiring` — ok. Сборка debug через
  дефолтный distcc, APK установлен (lastUpdateTime 23:00:39),
  процесс запущен. T2: проверить здание → юнит (должен быть select на
  тапе и order на long tap), рабочий → повреждённое здание (repair на
  тапе) и обычный movement без регрессии.

### rev-15a: комбинированный low терялся между query и gate
- T2 rev15: rally-запрос вернул 0 и `smart native branch ... low=1`,
  но `smart target ... low=0` и `tap unit ... smart_low=0 intent=2`
  (снова point order). Причина: `dt_smart_query_candidate()` не
  пробрасывал `low_out`, а `dt_smart_is_low()` пересчитывал low из
  `(result, flag)`, где 0 — общий код rally/attack/repair.
- Исправлено: `dt_smart_query_candidate(..., int *low_out)`,
  `dt_smart_is_low()` использует готовый комбинированный ответ;
  T0-аудит запрещает пересчёт.
- T0 ok, debug APK собран и установлен (lastUpdateTime 23:13:26),
  приложение запущено. T2: повторить здание → свой юнит.

### rev-16: patrol в low-list
- По реестру `game.dll`: `patrol = 0xD0016` (не `0xD0019`, это
  holdposition). Low-list: move `0xD0012`, rally `0xD000C`,
  patrol `0xD0016`.
- `dt_native_low_order_query()` запрашивает concrete order для
  rally и patrol; `wc3_dt_low_order_is_low()` — общее чистое правило.
  T0 обновлён, аудит требует оба ID.
- T0 ok, debug APK собран/установлен, приложение запущено.

### rev-17: branch-коды 1/2признаны low
- T2 отряд → свой юнит: result=1 flag=1, branch_low=0, concrete
  rally/patrol=0xDD, low=0 → тап отдал patrol.
- `0x6F370DA0` мапит только коды 3..0xDB; 1/2 идут в default (нет
  ability, fallback-приказ move/patrol). Предикат: result<3 || flag==0
  || result>=0xDC,	result==0 остаётся high.
- T0 ok, debug APK собран/установлен, приложение запущено.

### rev18: полная дедупликация tap/long-tap архитектуры
- P0: единый `dt_smart_query_run()` (lock/flag + восстановление),
  таблица `kDtConcreteLowOrders[]`, `dt_unit_authority()`,
  `dt_field_deferred_clear()` / `dt_field_select_clear()`.
- P1: `DtLongDecision` (SELECT/ORDER/UNKNOWN) и кэш
  `deferred_decision`/`deferred_selection` в `g_field_drag`; END при
  ORDER и неизменившемся selection идёт сразу в `dt_smart_order_at`,
  минуя второй smart-запрос. `selection_controlled` убран из
  `dt_smart_is_low()`; `dt_smart_query_candidate()` поглощён, ответ —
  `DtSmartAnswer`.
- P2: `Wc3DtFieldTarget` вместо `(pick_result, validated_object,
  is_unit)`, `wc3_dt_tap_intent()` удалён, добавлен симметричный
  `wc3_dt_field_long_tap_intent()`. Smart-order policy вынесена в
  `hle_direct_touch_smart_order.h`; `hle_direct_touch_intent.h` включает
  его, аудит читает оба header-а.
- T0 `direct_touch` и `direct_touch_wiring` — ok. Debug APK собран и
  установлен (проверка жестов пользователем).

### rev19: остаточная дедупликация unit tap/long-tap (план)
Источник: `docs/research/DIRECT_TOUCH_UNIT_GESTURE_DEDUP_REVIEW_2026-11-29.md`
(gitignored). План записан до изменений; батч A реализован.

Батч A — безопасная механика, без изменения жестов:
- concrete low-order queries только при `result == 0` (result 0 —
  единственный неоднозначный branch-код; repair остаётся high);
- свернуть `WC3_DT_ORDER_ROUTE_NATIVE/NONE` в один `FALLBACK`;
- `DtDeferredHold` вместо плоских `select_deferred*`/`deferred_*`;
- `dt_field_select_start()` / `dt_field_select_release()` для native
  button ownership;
- release validated CUnit после действия в long tap, как в tap;
- убрать недостижимые unit-case из tap-switch.
- T0: `direct_touch`, `direct_touch_wiring`, `native_press_barrier`,
  `controls_mode`, `gesture_lifetime`, `gesture_button_swipe`,
  `input_adapter`, `inventory_gesture`, `controls_idle`, `overlay` — ok.
  Полный `--unit` в этом окружении падает на несвязанных toolchain-тестах
  (`ETIMEDOUT`, `guest_window.h`, `g_guest_host_base`), а `gesture_mode` —
  на старых camera-scroll expectations.
- Debug APK собран и установлен на `emulator-5554`; ждём логи жестов.

Батч B — унификация потока:
- `DtFieldTargetState` + единый target resolver для tap/long/select-ready;
- `DtLongTapPlan` с target class, чтобы terrain/non-unit long tap не
  делал второй left pick;
- controlled-гейт перенести в long-tap policy;
- tri-state `DtSmartPriority` (`UNKNOWN/HIGH/LOW`) вместо fallback
  `target_controllable`;
- `DtFieldGate` snapshot против повторных проверок.

Батч C — latency/API:
- fast path для уже известного controllable CUnit (native right click
  без второго right pick/ghost validate);
- selection snapshot;
- переименования (`dt_long_tap_plan`, `NON_UNIT`);
- table-driven policy tests и сокращение wiring-аудита.

Порядок: A -> T0 -> debug APK/install -> логи пользователя -> B ->
T0/APK -> C. Статус: батч A реализован, debug APK установлен; ждём
пользовательские жесты и логи.

### rev19 research: target-initiated smart-приказы (код не менялся)
Изучен lifted-код для transport boarding / Moon Well. Найдена game-native
точка перехвата: `0x6F69E040(target_unit, smart, playerId, 0, source_desc)`
— per-unit ability validator, который игра сама вызывает из
`0x6F293FB0`/`0x6F293F10`. Если дескриптор собрать не из цели, а из primary
выделенного юнита через `0x6F6A2CA0`, то `result == 0` означает, что ability
**цели** приняла smart-order над выделенным юнитом (board/replenish). Это не
перечисление ability/rawcode/vtable в контроле.

Отвергнут путь через `[primary+0x1E8]`: это active ability выделенного юнита,
а не цели (`0x6F3930EA` читает `ebx` из `0x6F290240`, а не target).

Риск: target-side query может вернуть 0 и для рудника с не-воркером. Нужно
сначала добавить trace-only лог `target-side ...` рядом с `smart native branch`,
собрать debug APK дефолтным distcc и проверить кейсы transport/Moon Well/gold
mine по пользовательским логам. Только после подтверждения включать override
в политику (совместимо с tri-state `DtSmartPriority` из batch B).

Детали: `docs/research/DIRECT_TOUCH_TARGET_INITIATED_ACTION_RESEARCH_2026-11-29.md`.

### rev19 design (superseded): система target-action жестов
Продумана полная схема смены tap/long-tap для target-initiated smart-приказов.
Детали: `docs/research/DIRECT_TOUCH_TARGET_ACTION_GESTURE_SYSTEM_2026-11-29.md`.

Ключевое решение: four-state `Wc3DtSmartPriority`
(`UNKNOWN/LOW/HIGH/TARGET_ACTION`). `TARGET_ACTION` — подмножество high:
tap order / long tap select. `UNKNOWN` тоже mapped в high; никогда в low.
Target-side `0x6F69E040(target, smart, player, 0, source_desc)` даёт только
**кандидата**; confirmation — concrete move query на цели должен быть
отвергнут. Compile-time `WC3_DT_TARGET_ACTION_ENABLE = 0` в фазе 1: probe и
trace есть, поведение не меняется; включение только после пользовательских
логов. Кэш long tap расширяется полями `target`/`priority`.

Оговорён риск ложных 0 на Priest/shop/gold mine: target-side probe — не
нативный order-loop, поэтому фича не включается без логов и не заменяется
control-side классификатором.

### rev19 implementation: target-action дал ложные срабатывания
Target-side probe `0x6F69E040(target, smart, player, 0, source_desc)` был
включён в политику. Лог 2026-11-29 подтвердил Moon Well (`wome`:
`smart=0`, `move=0xDD`), но те же ответы дали обычные здания `eaom`,
`eate`, `etol` и `emow`. Они получали smart-приказ вместо выбора.
Транспорт `nzep` дал `smart=0xDC`, `move=0` и остался low/select.
Причина ложных срабатываний: smart-запрос цели принимает rally-способность
обычного здания; `move` не отделяет Moon Well от здания, а `smart/move`
не отделяют транспорт от обычного юнита (у дружественного `earc` тоже
`smart=0xDC`, `move=0`).

### rev20: ghost-путь отвергнут
Проверен нативный правый клик `L_6F393058`: он строит target descriptor
через `0x6F6A2C50` и спрашивает selection через `0x6F293FB0`. Но
`0x6F6A2C50` ждёт `CGhostImage`, а right pick по подконтрольному CUnit
возвращает тот же CUnit; `0x6F21B730` даёт `valid=00000000`. Ghost-путь
не покрывает Moon Well, обычные здания и транспорт. Сборка с этим
изменением была остановлена до установки; APK не устанавливался.

### rev21 (текущее): CUnit descriptor + concrete-order gate
Вернулись к CUnit descriptor builder `0x6F6A2CA0` и selection-wide
запросу `0x6F293FB0`. Target-side `0x6F69E040` остаётся
**validation-only**: он спрашивает список способностей цели и не выдаёт
приказ. Контроль не читает rawcode, ability-классы, vtable и не
классифицирует цель.

Три состояния `Wc3DtSmartPriority` (`UNKNOWN/LOW/HIGH`) сохранены;
подтверждённый target action поднимает `LOW` до `HIGH` (tap — приказ,
long tap — выбор). Gate требует подконтрольную цель и один из двух
game-derived наборов ответов:

- Moon Well: `smart == 0`, `move != 0`, `rally != 0`;
  обычное rally-здание отклоняется по concrete `rally` (`0xD000C`);
- транспорт: `smart != 0`, `move == 0`, `board == 0`;
  обычный юнит отклоняется по concrete `board` (`0xD004B`), потому что
  его `move` тоже равен 0. `board` — только запрос к способностям цели,
  control его никогда не выдаёт.

Ошибка запроса (`UINT32_MAX`) не считается подтверждением. Непод-
контрольная цель (рудник и т.п.) не проходит gate по controllability.

Изменены: `runtime/hle/android/hle_direct_touch.c`,
`runtime/hle/android/hle_direct_touch_smart_order.h` (три состояния),
`tests/direct_touch_test.c`, `tools/run_tests.py`, этот файл и
research-документы. Статус: debug APK с rev21 собран дефолтным distcc
и установлен; ждём пользовательские жесты и `dt_trace.txt`.

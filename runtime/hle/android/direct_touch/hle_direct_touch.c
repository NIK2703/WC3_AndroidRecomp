/*
 * hle_direct_touch.c - resolve direct-touch gestures on the guest thread.
 *
 * The overlay layer has already decided that a touch belongs to the
 * battlefield.  This file turns the pointer-free event into the same native
 * calls the game would make for a left click (select) or a right click
 * (smart order).  It runs at the PeekMessageA/GetMessageA boundary, so the
 * nested guest calls are equivalent to the ones the window procedure makes
 * for a real mouse message.
 *
 * The semantic surface is deliberately small:
 *   - tap: select a unit, or smart-order when the selection is controlled;
 *   - long press: native left-button press-and-hold from the deadline to the
 *     finger release; with a controlled selection a stationary release is a
 *     smart order on a unit/decoration or attack-move on terrain, and a drag
 *     selects a box; without it a stationary release clicks one unit;
 *   - portrait: sticky-finger camera follow;
 *   - minimap: cursor-free camera follow from its clamped panel point;
 *   - selected-unit grid: a tap on an inactive subgroup activates it without
 *     collapsing the squad, a tap on the active subgroup selects that unit,
 *     and a drag switches the subgroup under the finger;
 *   - inventory: native click pairs for use/swap/move/drop;
 *   - command card: select on finger-down, targeted drag and autocast.
 * NATIVE-routed UI paths (command card, inventory, grid, menus and targeting)
 * post the same Win32 mouse messages a real mouse produces; the overlay touch
 * engine is not involved.  The minimap gesture reproduces the native camera
 * action directly and posts no mouse message.
 *
 * The guest pointers below are addresses from the fixed 1.27.1.7085 image
 * base.  They are pinned in docs/research/DIRECT_TOUCH_CONTROL_ANALYSIS.md;
 * do not replace them with guessed field offsets.
 */
#include "hle_direct_touch.h"
#include "hle_direct_touch_internal.h"
#include "hle_direct_touch_intent.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "guest_host.h"
#include "guest_memory.h"
#include "hle_android.h"
#include "wc3_debug.h"
#include "wc3_frame_count.h"

/* The live Orc Burrow ability list contains abilities whose +0x2FC slot is
 * not a cargo validator.  Calling such a slot reaches an unknown dispatch
 * target and aborts the process.  The capacity query therefore calls only the
 * named validation-only body that is lifted and known to be safe; every
 * other slot is skipped.  This is a callee safety allowlist, not a target
 * classification: the decision still comes from the native answer code. */

/* HUD offsets shared with the geometry unit live in
 * hle_direct_touch_internal.h; this block keeps only the offsets and native
 * entry points read directly by the routing/gesture core. */
#define DT_WORLD_GLOBAL    0x6FD47818u
/* Game state bitmask.  Bit 0x100 is the network-game flag used by the native
 * network flush guard at 0x6F359350 (test byte [0x6FCE5518], 8 and test
 * dword [0x6FCE5518], 0x100).  Outside a network game there is no command
 * echo, so AddSignal remains the local display. */
#define DT_GAME_FLAGS         0x6FCE5518u
#define DT_GAME_FLAG_NETWORK  0x00000100u

#define DT_UI_MODE_ARRAY   0x000001C0u
#define DT_UI_DRAG_MODE    0x00000218u
#define DT_UI_ALT_MODE     0x00000220u
#define DT_UI_CMD_MODE_228 0x00000228u
#define DT_UI_CMD_MODE_238 0x00000238u
#define DT_UI_CMD_MODE_23C 0x0000023Cu
#define DT_UI_CMD_MODE_240 0x00000240u
#define DT_UI_CAMERA       0x00000254u
/* Pause menu: CGameUI+0x228 -> CEscMenu; main panel at CEscMenu+0x18;
 * pause flag is dword [main panel+0x170].  CEscMenu::Show is the only writer
 * of that flag.  This is distinct from DT_FN_PAUSED: a paused game cannot
 * confirm a target, and an open pause menu must always own native clicks. */
#define DT_UI_ESC_MENU     0x00000228u
#define DT_ESC_MENU_PANEL  0x00000018u
#define DT_ESC_MENU_PAUSED 0x00000170u
/* CFrame's child list is a linked list of nodes at [frame+0x40].  A node's
 * +0x8 is the next node, +0xC is the child CFrame pointer, and +0x10 is an
 * edge mask.  The +0xC field is NOT a frame ID: rev 54 dumped values such as
 * 0x4193013C, which is exactly CMinimap+0xB4.  Native code confirms this in
 * 0x6F111070: it walks [frame+0x40], follows [node+0xC], and tests
 * [node+0x10]. */
#define DT_FRAME_CHILD_LIST  0x00000040u
#define DT_FRAME_NODE_NEXT   0x00000008u
#define DT_FRAME_NODE_FRAME  0x0000000Cu
#define DT_FRAME_NODE_MASK   0x00000010u
#define DT_PORTRAIT_UNIT   0x00000238u
/* CGameUI resolves every HUD control name once, in the initializer at
 * 0x6F367B43, and stores the results in a fixed table:
 *   +0x42C QuickSave   +0x430 QuickLoad   +0x434 QuickHelp
 *   +0x438 QuickOptions +0x43C QuickQuit  +0x440 MinimapSignal
 *   +0x444 MinimapTerrain +0x448 MinimapColors +0x44C MinimapCreeps
 *   +0x450 FormationToggle
 * 0x6F367C08 is the store of the "MinimapSignal" lookup into +0x440.
 * CMinimap+0x484 is a different ID ("UnitCenter", stored by 0x6F35E01A),
 * not the signal button. */
#define DT_UI_MINIMAP_SIGNAL 0x00000440u

/* Inventory bar: CInfoBar+0x148 -> CInventoryBar.  Each slot entry is eight
 * bytes: the item holder at +0 and the CCommandButton* at +4.  The button's
 * command data lives at +0x190; the native 0x30065 handler rejects a button
 * without it.  The data keeps its item holder at +0x5C0. */
#define DT_INV_SIZE          0x00000128u
/* The battlefield rectangle is shared with the host route gate through
 * WC3_DT_FIELD_* in runtime/ipc/direct_touch_event.h.  A release inside it is
 * a battlefield point; everything outside it is native HUD and must not turn
 * an inventory drag into a drop.  The bottom is the console's top edge: the
 * live minimap frame starts at 0.8550 and the command card at 0.8690, so the
 * world extends well below 0.72.  The minimap, portrait and beacon have their
 * own rect gates that run before this rectangle, so the overlap is safe. */
/* A tap that drifts out of its slot still uses the item; a real drag to the
 * field drops it.  The slop matches the command/field tap slop. */

/* Hero bar: CGameUI+0x3DC -> CHeroBar, a CGridPanel like the command bar.
 * A slot's +0x90 visibility flag is set by the hero-bar rebuild at
 * 0x6F3C6E90; the slot's health stat bar (+0x1CC) stores the CUnit at
 * +0x154, with the mana bar (+0x1D0) as fallback. */
/* A live target/placement click is held for one guest frame.  The release
 * hover only moves the native cursor; the mode builds its placement preview
 * on the next frame, so a click posted in the same pump resolves against the
 * previous preview.  One 30 Hz frame is the smallest bound that covers both
 * the common 60 Hz and 30 Hz update rates. */
#define DT_FIELD_TARGET_CLICK_DELAY_MS 33u
#define DT_WORLD_SELECT_GATE 0x000001A4u
#define DT_WORLD_ALT_GATE    0x000001A8u

#define DT_FN_MODE_ACTIVE      0x6F36E330u
#define DT_FN_EVENT_GATE       0x6F072190u
#define DT_FN_PAUSED           0x6F32C110u
#define DT_FN_INPUT_COORDS     0x6F8B38A0u
#define DT_FN_PICK             0x6F3840E0u
#define DT_FN_PLAYER           0x6F1E0EA0u
/* 0x6F1D73B0 is the CUnit counterpart of 0x6F21B730.  It validates a CUnit
 * (class 0x2B773375), takes its own reference and writes it to the guest
 * dword at ecx.  The native unit-at-point helper uses it on pick+0x0C. */
#define DT_FN_VALIDATE_UNIT    0x6F1D73B0u
/* Debug-only counterparts of the validation chain inside 0x6F21B730:
 * 0x6F6DA7D0 returns the expected CGhostImage class id, the vtable slot at
 * +0x1C returns the object's class id, and 0x6F04CDD0 compares the two
 * (walking the class registry for subclasses).  0x6F054530 resolves a
 * handle/type pair. */
#define DT_FN_CLASS_GHOST_ID   0x6F6DA7D0u
#define DT_FN_CLASS_IS         0x6F04CDD0u
#define DT_FN_HANDLE_LOOKUP    0x6F054530u
#define DT_FN_VALIDATE_WORLD_OBJECT 0x6F1F2A60u
#define DT_CLASS_GHOST_ID      0x2B776768u
#define DT_FN_SELECTION_COUNT  0x6F290270u
#define DT_FN_SELECTION_PRIMARY_UNIT 0x6F290240u
/* 0x6F28FFE0 returns CSelectionWar3+0x1E0, the refcounted primary selected
 * CUnit.  Neither native order path reads it; it is only a diagnostic
 * counterpart to the active-subgroup primary below. */
#define DT_FN_SELECTION_PRIMARY_SELECTED 0x6F28FFE0u
/* 0x6F290570 is the active subgroup's vector accessor:
 * (group, index) -> CUnit* or 0.  Used by the debug selection dump. */
#define DT_FN_GROUP_AT         0x6F290570u
/* 0x6F291240 is CSelectionWar3::Realize (mirror update), not a clear.
 * dt_clear_selection() predates this analysis; do not copy the name into new
 * paths.  The grid path uses the explicit DT_FN_SELECTION_REALIZE alias. */
#define DT_FN_CLEAR_SELECTION  0x6F291240u
/* 0x6F66EC60 -> 0x6F66EC70(CUnit*, local_player_id).  It reads CUnit+0x58,
 * CUnit+0x5C and the CUnit vtable, not a CSelectionWar3*.  The native ground
 * order path calls it with the primary selected CUnit, never with the
 * selection object. */
#define DT_FN_UNIT_CONTROLLABLE 0x6F66EC60u
#define DT_FN_GHOST_INIT       0x6F37C550u
#define DT_FN_CLICK_DISPATCH   0x6F392FA0u
/* Native click on a picked CUnit builds 0x1A0064 (CSpriteClickEvent): the
 * ghost validator rejects it and the 0x2B74726B world-object validator does
 * not claim it.  0x6F37C5F0 constructs that event and 0x6F394B90 dispatches
 * by button: +0x28 == 4 issues the smart order, +0x28 == 1 selects.
 * 0x6F394D50 is the 0x1A0066 track handler, not an order route.  The control
 * side only chooses the native event that matches the pick object; the
 * target handler decides whether the order executes. */
#define DT_FN_UNIT_EVENT_INIT  0x6F37C5F0u
#define DT_FN_UNIT_ORDER       0x6F394B90u
#define DT_FN_GROUND_ORDER     0x6F394680u
/* 0x6F3CBD70 is the native point-order wrapper.  It has ret 0x1C (seven
 * stack arguments) and forwards to 0x6F6BD5F0, which builds packet 0xA0012.
 * The native ground path (0x6F394680) and the target-mode point branch
 * (0x6F3C3D62) both use this wrapper.  It does not validate pause, selection
 * or HUD; the caller owns those guards. */
#define DT_FN_POINT_ORDER      0x6F3CBD70u
/* 0x6F380FD0 is the native order marker/preview.  The target-mode point
 * branch (L_6F3A9120) and the ground smart path (L_6F39479F) call it after the
 * point order.  It builds the three offset marker points from the supplied
 * world point and the order id; DT_ORDER_ATTACK selects the red marker. */
#define DT_FN_ORDER_MARKER     0x6F380FD0u
/* 0x6F690D70 is the native move-order acknowledgement.  It takes the primary
 * CUnit in ecx and has no stack arguments.  The ground smart path resolves
 * that unit through 0x6F290240(selection) before calling it; the target-mode
 * point branch does the same when an attack point has no target object, which
 * is the direct attack-move case. */
#define DT_FN_ORDER_FEEDBACK   0x6F690D70u
#define DT_ORDER_ATTACK        0xD000Fu
#define DT_POINT_TARGET        6u
/* Point-order modifier word.  Before 0x6F3CBD70 both native point callers
 * assemble the same flag word the receiver reads back from the packet:
 *   bit 0 - 0x6F0731A0(0) != 0
 *   bit 1 - target-mode descriptor only; the ground path never sets it
 *   bit 2 - 0x6F3B03C0(mode) != 0
 *   bit 3 - selection count > 1 and 0x6F68C190(primary, 1) == 0
 *   bit 4 - bit 3 holds and 0x6F3DC4E0(mode) != 0
 * The ground path builds it in L_6F39469B/0x6F3947B2, the target-mode path in
 * L_6F3C3B27.  Bit 3/bit 4 are the group modifiers: dropping them turns one
 * group point order into independent per-unit orders. */
#define DT_FN_ORDER_PRIMARY_SPECIAL 0x6F68C190u
#define DT_FN_ORDER_GROUP_MODE      0x6F3DC4E0u
#define DT_FN_ORDER_MODE_FLAG       0x6F3B03C0u
#define DT_FN_UNIT_POSITION    0x6F058900u
/* Cursor-free camera drag.  CSimpleMessageFrame at CGameUI+0x250 owns the
 * native drag state; CDragScrollManager at +0x24C only provides the +0xA0
 * gate.  0x6F391170 captures projection/target, 0x6F390DE0 clears +0x84, and
 * 0x6F399CB0 applies one native update using global mouse input. */
/* Native 0x50065 handler for the target-mode frame.  Kept as the documented
 * entry point; direct touch calls DT_FN_APPLY_TARGET below instead, because
 * the handler derives the holder from a frame that the grid does not have. */
#define DT_FN_TARGET_UNIT      0x6F3BF010u
/* The unit-target application reached by the native 0x50065 handler at
 * 0x6F3BF0B1.  this = the live target-mode frame, stack args =
 * (holder, mode, flags).  Mode 1 applies a unit target, 2 a point target,
 * 4 cancels and 0 is a no-op: the native handler forwards event+0x10 as
 * mode, so a synthetic event that leaves +0x10 zero never issues an order.
 * Calling this directly with the live holder also avoids the
 * [[unit+0x6C]+0x124] chain, which is invalid for grid icons whose CUnit has
 * no UI subobject (observed [unit+0x6C] == 8). */
#define DT_FN_APPLY_TARGET     0x6F3C39B0u
#define DT_TARGET_MODE_UNIT    1u
#define DT_FN_HOLDER_ALIVE     0x6F0549F0u
/* CMinimap::AddSignal.  Called with ecx = [CGameUI+0x3C0] and six dwords:
 * {world_x, world_y, 0, world_z, 0, 0}.  The callee overwrites the third
 * dword with 1.0f, applies the world->screen matrix at +0x750 and stores the
 * result in the 16-entry signal ring.  ret 0x18.  This only draws the local
 * ring; the network path below is what makes the ping visible to allies. */
#define DT_FN_ADD_SIGNAL       0x6F3B0A30u
/* Native ally-ping sender.  cdecl, one argument: a pointer to a two-float
 * world point.  It builds CNetCommandAllyPing (id 0xA0068, payload type 0x68)
 * and hands it to the network command serializer.  The native minimap and
 * world-frame click handlers call this function and do not call AddSignal;
 * the local ring is added by the command receive path when the command is
 * processed. */
#define DT_FN_SEND_ALLY_PING   0x6F3C4DE0u
/* CGameUI control-group action handlers.  These are the exact calls the
 * native digit hotkey handler makes in build/corpus-full/game/closed.c:
 *   plain digit: 0x6F3972D0([ui+0x24C], slot).  It rebuilds the group set
 *                from +0xDC+slot*0x14 and applies it to the selection via
 *                0x6F39738E -> 0x6F28FFA0 -> 0x6F3968B0 (0x6F36B880 is a
 *                different seven-slot manager and never recalls a group);
 *   Ctrl digit:  0x6F293B30(selection, &set) exports the current selection,
 *                0x6F293050(selection, slot, &set) assigns it to the slot,
 *                and 0x6F6BCD30(slot, &set) posts the 0x17 command;
 *   Shift digit: 0x6F28FF80(selection, slot, &set) exports the group, its
 *                units are merged into the exported selection, and the
 *                union is assigned through the same two calls as Ctrl.
 * No keyboard message, key state or modifier state is involved. */
#define DT_FN_GROUP_RECALL   0x6F3972D0u
#define DT_UI_GROUP_MANAGER  0x0000024Cu
#define DT_FN_EXPORT_SELECT  0x6F293B30u
#define DT_FN_EXPORT_GROUP   0x6F28FF80u
#define DT_FN_ASSIGN_GROUP   0x6F293050u
#define DT_FN_STORE_GROUP    0x6F6BCD30u
#define DT_FN_SET_ADD        0x6F268150u
#define DT_FN_SET_RETAIN     0x6F1DBB50u
/* DT_PLAYER_MANAGER (+0x28 local player id) -> 0x6F1E0EA0 -> player +0x34
 * is the live selection manager, the same chain the native handler uses. */
#define DT_FN_PLAYER_BY_ID   0x6F1E0EA0u
/* Native unit-smart resolution.  The validated left-pick target is a CUnit,
 * so its descriptor must be built with the CUnit builder 0x6F6A2CA0.  The
 * native left-click path first asks 0x6F6528C0 which query form applies:
 * a nonzero answer uses the selection-wide descriptor query 0x6F293FB0,
 * zero uses the per-unit query 0x6F293F10 with the target CUnit as the
 * fourth argument.  The target-side direction has two native query shapes:
 * the per-unit unit-target validator 0x6F69DF70 (ability vtable +0x260) and
 * the per-unit descriptor validator 0x6F69E040 (ability vtable +0x250).
 * A target-initiated ability can live on either slot, so both are asked and
 * the game's answer code decides.  Every query is validation-only; none
 * issues an order. */
#define DT_FN_SMART_PREP        0x6F0731A0u
#define DT_FN_SMART_DESC_BUILD_UNIT 0x6F6A2CA0u
#define DT_FN_SMART_TARGET_KIND 0x6F6528C0u
#define DT_FN_SMART_QUERY_DESC  0x6F293FB0u
#define DT_FN_SMART_QUERY_UNIT  0x6F293F10u
#define DT_FN_SMART_TARGET_UNIT 0x6F69DF70u
#define DT_FN_SMART_TARGET_DESC 0x6F69E040u
#define DT_FN_ABILITY_ITER      0x6F061320u
/* CUnit::GetAbilityByClass.  The game itself calls 0x6F48CB80 with the
 * CAbilityGoldMineBase class id and the subclass flag set; the helper walks
 * the unit's ability list and 0x6F04CDD0 checks the class registry.  This is
 * the native general classification for every gold-mine variant, not a
 * vtable allowlist.  The return is a borrowed pointer. */
#define DT_FN_UNIT_GET_ABILITY  0x6F48CB80u
/* Validation-only cargo and replenish bodies.  The live ability list also
 * contains abilities whose +0x2FC slot is an unrelated function; calling
 * those reaches an unknown dispatch target and aborts.  The Cargo adapter
 * calls its named capacity body; the Replenish adapter only uses the named
 * wrapper's presence because the generic +0x260 answer already carries the
 * wrapper's decision. */
/* The real CAbilityCargoHold validator is 0x6F5823F0.  The old adapter used
 * 0x6F4965D0, which is CAbilityAttack's +0x2FC body; on a Tree of War that
 * made an Attack ability look like Cargo Hold and produced a false order.
 * Keep the Attack address only as a documented negative marker. */
#define DT_FN_CAPACITY_CARGO     0x6F5823F0u
#define DT_FN_CAPACITY_ATTACK    0x6F4965D0u
#define DT_FN_CAPACITY_CHECK     0x6F4968E0u
#define DT_FN_CAPACITY_REPLENISH 0x6F3FE3F0u
#define DT_FN_REPLENISH_WRAPPER  0x6F6261F0u
/* Native target-side order ids for the target-initiated replenish family.
 * The core 0x6F3FE3F0 validator is generic (Purge exposes it too), so it
 * cannot identify Replenish by itself.  The ability's own +0x308 order is
 * the native identity: replenishon/replenishlifeon/replenishmanaon.  The
 * ManaBattery wrapper is already keyed by 0x6F6261F0; rechargeon is kept
 * here for the equivalent core-bodied variant. */
#define DT_ORDER_REPLENISH       0xD023Fu
#define DT_ORDER_REPLENISH_LIFE  0xD0242u
#define DT_ORDER_REPLENISH_MANA  0xD0245u
#define DT_ORDER_MANA_BATTERY    0xD00BEu
#define DT_FN_SMART_LOCK        0x6F3774E0u
#define DT_FN_SMART_UNLOCK      0x6F3760D0u
#define DT_SMART_FLAG_GLOBAL    0x6FD707E8u
#define DT_SMART_ORDER_GLOBAL   0x6FB77DDCu
/* Low-list order ids.  Control owns only these; the game decides whether
 * the selection can resolve a smart order to any of them.  Verified in
 * game.dll's order registry: "move"=0xD0012, "rally"=0xD000C,
 * "patrol"=0xD0016 (0xD0019 is "holdposition", not patrol). */
#define DT_SMART_ORDER_SMART    0xD0003u
#define DT_SMART_ORDER_MOVE     0xD0012u
#define DT_SMART_ORDER_RALLY    0xD000Cu
#define DT_SMART_ORDER_PATROL   0xD0016u
/* The concrete order the native Cargo Hold handler resolves a smart load
 * into before it executes (0x6F5FC5D5).  The smart order itself is only the
 * input; the target's validator expects this execution order.  This is not a
 * target classification: every Cargo Hold target gets the same resolved
 * order, and the target's own answer decides. */
#define DT_SMART_ORDER_CARGO_LOAD 0xD000Fu
#define DT_SMART_DESC_SIZE         0x18u

/* Native IsUnitType(TOWNHALL) facts.  Type 18 resolves through
 * 0x6FA94214 to mask 0x40 and tests [CUnit+0x248].  This covers Town Hall,
 * Keep, Castle, Great Hall, Stronghold, Fortress, Tree of Life, Ages,
 * Necropolis, Halls and Black Citadel; it is a native class, not a rawcode
 * allowlist.  Mask 0x80 is ANCIENT, not TOWNHALL. */
#define DT_UNIT_FLAG_TOWNHALL       0x00000040u

/* Native class id returned by CAbilityGoldMineBase's vtable +0x1C slot.
 * CAbilityGoldMine, CAbilityBlightedGoldMine, CAbilityEntangledGoldMine and
 * CAbilityPossessedGoldMine all list CAbilityGoldMineBase in their RTTI base
 * arrays, so one subclass query covers the whole native family.  The id is
 * not a rawcode and not an object address. */
#define DT_CLASS_ABILITY_GOLD_MINE_BASE 0x41676D62u

/* Concrete low-list orders.  These are the three outcomes the selection-side
 * smart order may resolve into: move, patrol and rally point.  All three are
 * questions to the game; control never issues them from the gesture path. */
enum {
    DT_LOW_ORDER_MOVE = 0,
    DT_LOW_ORDER_RALLY,
    DT_LOW_ORDER_PATROL,
    DT_LOW_ORDER_COUNT
};

static const uint32_t kDtConcreteLowOrders[DT_LOW_ORDER_COUNT] = {
    DT_SMART_ORDER_MOVE,
    DT_SMART_ORDER_RALLY,
    DT_SMART_ORDER_PATROL,
};

/* Non-group overlay bindings keep the original key-signal path. */
#define DT_FN_KEY_SIGNAL     0x6F358940u
#define DT_FN_SET_KEY_STATE  0x6F35A9F0u
/* set layout used by 0x6F2939F0/0x6F293050: +4 count, +8 unit array.
 * The set owns a dynamically grown vector (0x6F268150 grows it), so the
 * bound below is the selection profile's structural cap, not the original
 * 12-unit gameplay cap.  A group slot can hold 24 or 40 units when the
 * launch setting raises WC3_SELECTION_CAP; rejecting counts above 12 made a
 * Shift+digit merge silently fall back to a plain store. */
#define DT_GROUP_SET_COUNT   0x00000004u
#define DT_GROUP_SET_ARRAY   0x00000008u
#define DT_GROUP_SET_MAX     40u

/* The native 0x50065 handler derives the selection holder from the unit:
 * holder = [[unit+0x6C]+0x124].  The grid button stores a unit holder at
 * +0x124; dt_handle_unit() resolves that to the class instance first. */
#define DT_UNIT_HOLDER_SUB     0x0000006Cu
#define DT_UNIT_HOLDER_REF     0x00000124u
#define DT_UNIT_POSITION_SLOT  0x000000B8u

#define DT_EVENT_ID_TERRAIN_GATE 0x1A0068u
#define DT_EVENT_ID_GHOST        0x1A0065u
#define DT_EVENT_ID_UNIT         0x1A0064u
/* Native grid/panel command id.  The direct target path no longer posts a
 * synthetic event; the id is kept only to document the native route. */
#define DT_EVENT_ID_GRID_TARGET  0x00050065u


#define DT_SCRATCH_SIZE 0x100u
#define DT_UNIT_OFFSET  0x40u
/* Second 4-byte validator slot for debug probes; 0x44..0x4F is otherwise
 * unused before the selection event at 0x50. */
#define DT_PROBE_OFFSET 0x44u
#define DT_EVENT_OFFSET 0x50u
#define DT_EVENT_SIZE   0x40u

#define DT_MAX_EVENTS_PER_PUMP 16u
/* Backstop for a tap that was queued before the game left the map while the
 * guest thread was not pumping.  A normal event is serviced within one pump;
 * anything older than this belongs to a previous map/menu and must not be
 * replayed against the current one. */
#define DT_EVENT_MAX_AGE_MS 2000u

typedef enum {
    DT_RESET_FULL,   /* context change: every game-owned gesture */
    DT_RESET_PAUSE,  /* CEscMenu entry: game gestures, no context loss */
    DT_RESET_STALE,  /* stale native event: native owners only */
} DtResetPolicy;

static pthread_t g_main_thread;
static int g_main_thread_valid;
/* Re-entrancy guard, written only by the main guest thread but read by worker
 * GetMessageA callers through wc3_hle_direct_touch_can_service(). */
static int g_busy;
/* Routing snapshot.  The guest thread writes it at the message-pump boundary;
 * the Android input thread reads it before claiming a pointer.  Atomic so no
 * host lock is shared across those threads. */
static int g_route;
/* Last value written through dt_publish_route().  The input thread observes
 * g_route only; keeping a private mirror here avoids a needless release store
 * every time the pump re-publishes an unchanged route. */
static int g_route_published = -1;
/* Set only while the service has posted a native WM_LBUTTONDOWN and has not
 * yet posted the matching release.  Main guest thread only. */
static int g_native_down;
/* Set after a direct-owned release was posted but before the guest dispatched
 * it.  A second tap can arrive in the same service batch; the HLE still
 * reports the button down, so the next DOWN must bypass that guard while the
 * queued UP is ahead of it in the message queue.  Both physical buttons use
 * the same rule, so they are one small state object.  Main guest thread only. */
typedef struct {
    uint8_t left;
    uint8_t right;
} DtPendingRelease;

static DtPendingRelease g_native_release;
/* A late-resolved native UI click enters the universal gateway at release
 * time, not on the original DOWN: the press was held so the live route could
 * classify it as a world tap.  The gateway arms the DOWN at the release point
 * and publishes it after the idle hover pass; this state posts the matching
 * UP one pump later, exactly like a normal gesture.  The first service call
 * after arming gives the guest its idle pass, the second is the modal-loop
 * fallback.  Main guest thread only. */
static int g_native_up_pending;
static int g_native_up_wait;
/* Only a late-resolved native UI click may be forced out from the message-pump
 * boundary when its guest loop stops polling GetCursorPos.  A field selection
 * must always wait for the idle hover pass; forcing it is the first-world-tap
 * stale-hot-control regression.  Main guest thread only. */
static int g_native_up_modal;
/* Beacon button (MinimapSignal) gesture and armed minimap placement.  A tap
 * on the signal button arms the next minimap tap; a drag from the button
 * places the beacon at the release point.  The native signal mode is bypassed
 * because its two-step click path is not reliable through the HLE message
 * pump.  No native button is posted for this gesture, so there is no latched
 * button to release.  Main guest thread only. */
typedef struct {
    uint8_t armed;
    uint8_t active;
    uint8_t pointer;
    uint8_t moved;
    uint8_t from_button;
    float down_x;
    float down_y;
    /* 8 dp converted with the density at DOWN, stable for the contact. */
    float slop_px;
} DtBeaconGesture;

static DtBeaconGesture g_beacon;

/* Last context the service dispatched against.  A change means the queue may
 * still hold semantic events from the previous map/menu even if the
 * transition itself was never observed (the guest thread was not pumping). */
static uint32_t g_last_ui;
static uint32_t g_last_world;
/* True while the exact CEscMenu pause panel is open.  This is the service's
 * cached copy of dt_pause_menu_active(); the input thread sees the same state
 * as the MENU route in the published snapshot.  Main guest thread only. */
static int g_pause_menu_active;
/* Surface geometry from the current service pump.  dt_native_pointer() is
 * shared by menu/minimap/field paths whose signatures do not carry it; the
 * deferred field tap snapshots this pair at DOWN for its pixel radius. */
static uint32_t g_service_surface_width = 1;
static uint32_t g_service_surface_height = 1;
/* A raw field press that is a tap candidate.  The native DOWN is held only
 * until the release so the gesture can be classified as a tap; the tap is
 * then dispatched immediately with the live route.  A drag falls back to the
 * normal native path.  Main guest thread only. */
static int g_field_defer_active;
static uint32_t g_field_defer_pointer;
static float g_field_defer_x;
static float g_field_defer_y;
/* 8 dp converted with the density at DOWN.  The tap-vs-drag radius must not
 * move under the finger if the display configuration changes mid-contact. */
static float g_field_defer_slop_px;
/* Surface geometry captured with slop_px at DOWN. */
static uint32_t g_field_defer_width;
static uint32_t g_field_defer_height;
static int g_field_defer_moved;
static int g_field_defer_down_posted;
/* Why a raw field press is being deferred.  The four cases are mutually
 * exclusive, so they are one owner tag instead of four booleans that could
 * disagree.  Priority at DOWN: LOAD > LIVE > TARGET > LATE. */
typedef enum {
    WC3_DT_FIELD_DEFER_NONE = 0,
    WC3_DT_FIELD_DEFER_LIVE,    /* live FIELD route, tap resolved on UP */
    WC3_DT_FIELD_DEFER_TARGET,  /* in-game target/transient mode */
    WC3_DT_FIELD_DEFER_LATE,    /* native UI live, semantic route not FIELD */
    WC3_DT_FIELD_DEFER_LOAD     /* map load / input gate closed */
} Wc3DtFieldDefer;

static Wc3DtFieldDefer g_field_defer_kind;

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Trace labels are indexed by the owner tag so a new case cannot silently
 * inherit another case's label through a ternary chain. */
static const char *const g_field_defer_defer_trace[] = {
    "field-none-defer", "field-tap-defer", "field-target-defer",
    "field-late-defer", "field-click-defer"
};
static const char *const g_field_defer_drag_trace[] = {
    "field-none-drag", "field-tap-drag", "field-target-drag",
    "field-late-drag", "field-click-drag"
};
static const char *const g_field_defer_up_miss_trace[] = {
    "field-none-up-miss", "field-tap-up-miss", "field-target-up-miss",
    "field-late-up-miss", "field-load-up-miss"
};
static const char *const g_field_defer_release_trace[] = {
    "field-none-release", "field-tap-release-up", "field-target-release",
    "field-late-release", "field-load-release"
};
#endif
/* Deferred field replay.  Two cases share the slot: a field press held until
 * the map-load/fade-in gate opens, and a live target/placement native click
 * held for one guest frame so the placement preview follows the release
 * hover.  A live select tap is dispatched immediately and never uses it. */
static int g_field_click_pending;
static Wc3DirectTouchEvent g_field_click_event;
/* Input epoch captured when the deferred click was armed.  The click is
 * posted only while the epoch is unchanged, so any newer key/button/touch
 * cancels it deterministically instead of a timeout expiring. */
static uint32_t g_field_click_input_epoch;
/* The same slot carries two kinds of replay: the map-load semantic tap and
 * the live target/placement native click.  The latter is held for one frame
 * so the preview has moved before the mode resolves it. */
static int g_field_click_native;
static uint64_t g_field_click_ready_ms;
/* Exact service route for the current pump.  The input-thread snapshot can
 * already see a live select mode while the guest still reports not-in-game;
 * the field deferral must use this exact route, not the snapshot. */
static int g_service_field_ready;

static void dt_beacon_reset(void)
{
    g_beacon.active = 0;
    g_beacon.pointer = 0;
    g_beacon.moved = 0;
    g_beacon.from_button = 0;
}

static void dt_beacon_cancel(void)
{
    g_beacon.armed = 0;
    dt_beacon_reset();
}

static void dt_field_defer_reset(void)
{
    g_field_defer_active = 0;
    g_field_defer_pointer = 0;
    g_field_defer_moved = 0;
    g_field_defer_down_posted = 0;
    g_field_defer_kind = WC3_DT_FIELD_DEFER_NONE;
}

static void dt_field_click_reset(void)
{
    dt_field_defer_reset();
    g_field_click_pending = 0;
    memset(&g_field_click_event, 0, sizeof g_field_click_event);
    g_field_click_input_epoch = 0;
    g_field_click_native = 0;
    g_field_click_ready_ms = 0;
}

/* A camera gesture owns the world as soon as it begins.  Drop a queued field
 * click so it cannot fire under the pan.  Kept in the core because the click
 * state belongs to the field gesture, not to the camera unit. */
void dt_field_click_cancel_camera(const Wc3DirectTouchEvent *ev)
{
    if (g_field_click_pending &&
        wc3_dt_event_cancels_field_click(
            WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN, 1)) {
        dt_trace("field-click-cancel", dt_bits(ev->x), dt_bits(ev->y));
        g_field_click_pending = 0;
    }
}

/* Defined later; the beacon release path uses the battlefield rectangle
 * before those helpers appear. */
int dt_field_contains(float nx, float ny);
int dt_field_hud_contains(float x, float y);
void dt_native_left_click(float x, float y);
void dt_native_right_click(float x, float y);
static void dt_native_press_deferred(const Wc3DirectTouchEvent *ev,
                                     int modal_fallback);
static void dt_press_native(float x, float y, int button, int release);

/* Start a native left press at a surface point.  The gateway posts the move
 * and arms the DOWN; the idle GetCursorPos pass publishes it.  Keeping the
 * two state updates together stops a call site from arming the HLE press
 * without the direct-touch bookkeeping (or the reverse). */
void dt_native_begin(float x, float y)
{
    dt_press_native(x, y, 0, 0);
    g_native_down = 1;
    g_native_release.left = 0;
}

/* The replay boundary already posted both DOWN and UP; only the direct-touch
 * release bookkeeping remains. */
static void dt_native_replay_done(void)
{
    g_native_down = 0;
    g_native_release.left = 1;
}

/* The armed press never reached the guest; clear both direct-touch flags
 * without posting a lone UP. */
static void dt_native_cancel_done(void)
{
    g_native_down = 0;
    g_native_release.left = 0;
}

/* Post the matching left-button UP and record that a release is in the
 * queue.  Replay paths already posted their own UP and call
 * dt_native_replay_done() instead. */
void dt_native_end(void)
{
    hle_android_mouse_button_up_force(0);
    dt_native_replay_done();
}

int dt_native_is_down(void)
{
    return g_native_down;
}

int dt_native_release_left(void)
{
    return g_native_release.left;
}

/* Drop a native left press that may still be armed.  An armed press is
 * cancelled before it reaches the guest; a press that already reached the
 * queue gets its matching UP.  A camera sequence in the same single pending
 * slot belongs to another gesture and is left alone. */
void dt_native_abort(void)
{
    if (hle_android_mouse_press_pending()) {
        (void)hle_android_mouse_cancel_pending_press();
        dt_native_cancel_done();
        return;
    }
    if (g_native_down) dt_native_end();
}

/* Every caller that asks whether the left button is already owned uses one of
 * these four policies.  Keep the policies named so a shortened check cannot
 * silently become the full one (or the reverse). */
int dt_native_left_busy(Wc3DtNativeBusyMode mode)
{
    return wc3_dt_native_left_busy(mode, g_native_down, g_native_up_pending,
                                   g_native_release.left,
                                   hle_android_mouse_is_down(0));
}

/* Hold a semantic tap for the map-load/fade-in deferral.  This is not used
 * for panel taps: those are dispatched immediately on the same gesture. */
static void dt_field_click_queue(const Wc3DirectTouchEvent *ev)
{
    /* Snapshot before committing the click: every input already queued is
     * part of this gesture's past, and any input that arrives after this
     * point must cancel the click rather than be absorbed into the snapshot. */
    g_field_click_input_epoch = hle_android_input_epoch();
    g_field_click_event = *ev;
    g_field_click_event.kind = WC3_DIRECT_TOUCH_TAP;
    g_field_click_event.route = WC3_DIRECT_TOUCH_ROUTE_FIELD;
    g_field_click_pending = 1;
    g_field_click_native = 0;
    g_field_click_ready_ms = 0;
}

/* A live target/placement confirmation is a native click, but the mode must
 * see the hover first.  The recognizer already publishes the contact point on
 * DOWN and again on UP; hold the click for one frame so the guest can rebuild
 * the placement preview from those moves.  The existing field-click slot is
 * reused, so a new gesture or a context change cancels both kinds.
 *
 * `input_epoch` is captured before any synthetic key or hover move that
 * belongs to this confirmation.  A user input that arrives after that point
 * advances the epoch and cancels the click; the synthetic key itself does
 * not advance it. */
static void dt_field_target_click_queue_at(const Wc3DirectTouchEvent *ev,
                                           uint32_t input_epoch)
{
    g_field_click_input_epoch = input_epoch;
    g_field_click_event = *ev;
    g_field_click_pending = 1;
    g_field_click_native = 1;
    g_field_click_ready_ms = dt_now_ms() +
                             DT_FIELD_TARGET_CLICK_DELAY_MS;
    hle_android_mouse_move(ev->x, ev->y);
}

static void dt_field_target_click_queue(const Wc3DirectTouchEvent *ev)
{
    dt_field_target_click_queue_at(ev, hle_android_input_epoch());
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Map-start contact trace.  The panel probe only starts when a panel gesture
 * begins, which is too late for the first tap after a map load.  Arm this
 * tracker when a new world appears, then start a fresh probe sequence at the
 * first contact and keep the first few contacts bounded.  The audit samples
 * the live selection after a select tap so a late apply is visible even when
 * the guest consumed the native click long after the touch. */
#define DT_MAP_PROBE_CONTACTS 6u
#define DT_MAP_AUDIT_CONTACTS 4u
#define DT_MAP_AUDIT_MS       5000u
#define DT_MAP_AUDIT_EVERY_MS 20u
#define DT_MAP_AUDIT_SAMPLES  300
#define DT_MAP_AUDIT_HOLD     3

static int g_map_probe_armed;
static uint32_t g_map_probe_world;
static uint32_t g_map_contacts;
static int g_map_contact_open;
static int g_map_audit_remaining;
static int g_map_audit_samples;
static int g_map_audit_seen;
static uint32_t g_map_audit_contact;
static uint32_t g_map_audit_unit;
static uint64_t g_map_audit_until;
static uint64_t g_map_audit_last_ms;

static uint32_t dt_app_active_flag(void)
{
    return dt_guest_readable(DT_APP_ACTIVE_GLOBAL, 4u)
        ? wc3_rd32g(DT_APP_ACTIVE_GLOBAL) : 0u;
}

static void dt_map_probe_clear(void)
{
    if (!g_map_probe_world && !g_map_probe_armed) return;
    dt_log("map-probe clear world=%08X contacts=%u",
           g_map_probe_world, g_map_contacts);
    g_map_probe_world = 0;
    g_map_probe_armed = 0;
    g_map_contacts = 0;
    g_map_contact_open = 0;
    g_map_audit_remaining = 0;
    g_map_audit_until = 0;
    g_map_audit_last_ms = 0;
}

static void dt_map_probe_arm(uint32_t ui, uint32_t world, const char *why,
                             int force)
{
    if (!world) return;
    if (!force && g_map_probe_world == world) return;
    g_map_probe_world = world;
    g_map_probe_armed = 1;
    g_map_contacts = 0;
    g_map_contact_open = 0;
    g_map_audit_remaining = 0;
    g_map_audit_until = 0;
    g_map_audit_last_ms = 0;
    dt_log("map-probe arm world=%08X ui=%08X reason=%s force=%d",
           world, ui, why ? why : "?", force);
}

static void dt_map_note_contact(const char *reason, uint32_t kind,
                                uint32_t pointer, float x, float y,
                                uint32_t event_route, uint32_t service_route)
{
    if (g_map_contacts >= DT_MAP_PROBE_CONTACTS) {
        /* Keep the contact open so the rest of this gesture is not counted
         * again; the bounded probe has already captured enough evidence. */
        g_map_contact_open = 1;
        return;
    }
    const int first = g_map_probe_armed;
    g_map_probe_armed = 0;
    g_map_contacts++;
    g_map_contact_open = 1;
    wc3_hle_direct_touch_probe_begin(first ? "map-first-contact"
                                           : "map-contact",
                                     kind, pointer);
    dt_log("map-contact#%u %s kind=%s(%u) ptr=%u n=%.4f,%.4f "
           "event_route=%s service_route=%s field=%d first=%d app_active=%u",
           g_map_contacts, reason ? reason : "?", dt_kind_name(kind), kind,
           pointer, x, y, dt_route_name((int)event_route),
           dt_route_name((int)service_route), dt_field_contains(x, y), first,
           dt_app_active_flag());
}
#endif

/*
 * CGameUI+0x3BC is the live CWorldFrameWar3* for the current map.  The
 * separate 0x6FD47818 global is only populated while a world-frame
 * selection path is active (0x6F0F04B0 writes it from the world frame);
 * during normal play it is zero.  Prefer the UI field, which exists as
 * soon as the map is loaded, and keep the global only as a transition
 * fallback.
 */
static uint32_t dt_world_from_ui(uint32_t ui)
{
    if (ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) {
        const uint32_t world = wc3_rd32g(ui + DT_UI_WORLD_FRAME);
        if (world) return world;
    }
    if (dt_guest_readable(DT_WORLD_GLOBAL, 4u)) {
        const uint32_t world = wc3_rd32g(DT_WORLD_GLOBAL);
        if (world) return world;
    }
    return 0;
}

/* The UI singleton is the live native recipient even when no semantic field
 * context exists (menu, loading, target/transient mode). */
static int dt_ui_present(uint32_t *ui_out)
{
    uint32_t ui = 0;
    if (dt_guest_readable(DT_UI_GLOBAL, 4u)) ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui) return 0;
    if (ui_out) *ui_out = ui;
    return 1;
}

static void dt_publish_route(Wc3DirectTouchRoute route)
{
    const int value = (int)route;
    if (__atomic_load_n(&g_route_published, __ATOMIC_RELAXED) == value) return;
    __atomic_store_n(&g_route_published, value, __ATOMIC_RELAXED);
    __atomic_store_n(&g_route, value, __ATOMIC_RELEASE);
}

/* Defined after the routing snapshot; the pause menu is an exact native UI
 * identity, not a paused-game or geometric guess. */
static int dt_pause_menu_active(void);

/*
 * Pointer-only routing snapshot.  Once the UI singleton is readable the
 * native window exists, so menus, loading screens, HUD and targeting all
 * route to native pointer phases.  Only a missing UI keeps a touch on the
 * legacy overlay path; that is a startup boundary, not a per-feature
 * fallback.  No guest calls.
 */
uint32_t dt_ui_mode_read(uint32_t ui, uint32_t offset)
{
    if (!ui || !dt_guest_readable(ui + offset, 4u)) return 0;
    return wc3_rd32g(ui + offset);
}

/* One pointer-only snapshot of the live UI/world/manager.  The physical route
 * and the semantic context need different readiness gates: the route may
 * accept a manager that is not yet readable to +0x60, while dt_context()
 * must reject it.  Keep those decisions at the call sites and share only the
 * reads. */
typedef struct {
    uint32_t ui;
    uint32_t world;
    uint32_t manager;
    uint32_t select_mode;
    int ui_global_ok;
    int ui_ok;
    int world_ok;
    int manager_global_ok;
    int manager_ok;
    int click_gate;
} DtUiProbe;

static void dt_ui_probe(DtUiProbe *probe)
{
    if (!probe) return;
    memset(probe, 0, sizeof *probe);

    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return;
    probe->ui_global_ok = 1;
    probe->ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!probe->ui ||
        !dt_guest_readable(probe->ui, DT_UI_WORLD_FRAME + 4u)) {
        return;
    }

    probe->ui_ok = 1;
    probe->select_mode = wc3_rd32g(probe->ui + DT_UI_SELECT_MODE);
    probe->click_gate = wc3_rd32g(probe->ui + DT_UI_CLICK_GATE) != 0;
    probe->world = dt_world_from_ui(probe->ui);
    if (probe->world &&
        dt_guest_readable(probe->world, DT_WORLD_ALT_GATE + 4u)) {
        probe->world_ok = 1;
    }

    if (!dt_guest_readable(DT_PLAYER_MANAGER, 4u)) return;
    probe->manager_global_ok = 1;
    probe->manager = wc3_rd32g(DT_PLAYER_MANAGER);
    if (probe->manager && dt_guest_readable(probe->manager, 0x60u)) {
        probe->manager_ok = 1;
    }
}

static Wc3DirectTouchRoute dt_route_snapshot_from_probe(
    const DtUiProbe *probe, int pause_menu)
{
    Wc3DirectTouchRoute route = WC3_DIRECT_TOUCH_ROUTE_LEGACY;
    const char *reason = "no-ui-global";
    uint32_t select_mode = 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Debug-only fields: the snapshot decision itself uses select_mode and
     * the click gate, never the active/target modes. */
    uint32_t active_mode = 0;
    uint32_t target_mode = 0;
#endif
    uint32_t world = 0;
    int world_ready = 0;
    int click_gate = 0;

    if (!probe) return WC3_DIRECT_TOUCH_ROUTE_LEGACY;

    /* CEscMenu is a native menu.  It must override the live battlefield
     * snapshot: a point inside the field, minimap or command card is still a
     * menu click while the pause panel is open. */
    if (pause_menu) {
        route = WC3_DIRECT_TOUCH_ROUTE_MENU;
        reason = "pause-menu";
        goto done;
    }

    if (!probe->ui_global_ok) {
        goto done;
    }
    if (!probe->ui_ok) {
        reason = "no-ui";
        goto done;
    }

    select_mode = probe->select_mode;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    active_mode = wc3_rd32g(probe->ui + DT_UI_ACTIVE_MODE);
    target_mode = wc3_rd32g(probe->ui + DT_UI_TARGET_MODE);
#endif
    world = probe->world;
    click_gate = probe->click_gate;

    /* The physical owner needs a battlefield, not a particular input mode.
     * Target/placement is handled on release.  Without a world or with the
     * click gate closed, native pointer phases are the safe recipient. */
    if (!select_mode || !world || !click_gate) {
        route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        reason = !select_mode ? "no-select-mode"
               : !world ? "no-world-frame"
               : "click-gate-closed";
        goto done;
    }

    /* The semantic executor needs the live world and player manager.  If
     * either is in transition, native pointer phases are still safe; do not
     * claim a field gesture that the executor would have to drop. */
    if (!probe->world_ok || !probe->manager_global_ok ||
        !probe->manager) {
        route = WC3_DIRECT_TOUCH_ROUTE_NATIVE;
        reason = "no-world-or-manager";
        goto done;
    }
    world_ready = 1;

    route = wc3_dt_physical_route(1, world_ready, click_gate);
    reason = route == WC3_DIRECT_TOUCH_ROUTE_FIELD ? "field-ready"
                                                   : "native-recipient";

done:
#if !(WC3_DEBUG && WC3_DEBUG_INPUT)
    (void)reason;
#endif
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        static int last_route = -1;
        if ((int)route != last_route) {
            last_route = (int)route;
            dt_log("snapshot route=%s reason=%s ui=%08X select=%08X "
                   "active=%08X target=%08X world_present=%d click_gate=%d "
                   "world=%08X manager=%08X select_active=%d target_active=%d "
                   "active_eq=%d target_eq=%d",
                   dt_route_name(route), reason, probe->ui, select_mode,
                   active_mode, target_mode, world != 0, click_gate, world,
                   probe->manager,
                   select_mode && active_mode == select_mode,
                   target_mode && active_mode == target_mode,
                   active_mode == select_mode,
                   target_mode && active_mode == target_mode);
        }
    }
#endif
    return route;
}

static Wc3DirectTouchRoute dt_route_snapshot(void)
{
    const int pause_menu = dt_pause_menu_active();
    if (pause_menu) return WC3_DIRECT_TOUCH_ROUTE_MENU;
    DtUiProbe probe;
    dt_ui_probe(&probe);
    return dt_route_snapshot_from_probe(&probe, pause_menu);
}

/* hle_guest_alloc() is 8-byte aligned and the guest mapping may live in a
 * 4 GiB host window, so host access always goes through guest_host_ptr().
 * One guest allocation is kept for the whole lifetime of the direct-touch
 * service and handed out as bump slots; the old code allocated, zeroed and
 * freed a 0x100 block for every pick/order/position.  Slots are released in
 * LIFO order, and the offset is rewound at every pump boundary as a backstop
 * for an error path that forgot to free. */
#define DT_SCRATCH_SLOTS 8u
#define DT_SCRATCH_AREA  (DT_SCRATCH_SIZE * DT_SCRATCH_SLOTS)

static uint32_t g_scratch_area;
static uint32_t g_scratch_used;

static void dt_scratch_reset(void)
{
    g_scratch_used = 0;
}

/* A map load can recycle the guest heap the arena came from.  Drop it on a
 * context change so the next allocation is fresh, as it was when every
 * event called hle_guest_alloc() directly. */
static void dt_scratch_invalidate(void)
{
    g_scratch_area = 0;
    g_scratch_used = 0;
}

uint32_t dt_scratch_alloc(void)
{
    if (!g_scratch_area ||
        !hle_android_guest_ok(g_scratch_area, DT_SCRATCH_AREA)) {
        const uint32_t area = hle_guest_alloc(DT_SCRATCH_AREA);
        if (!area || !hle_android_guest_ok(area, DT_SCRATCH_AREA)) return 0;
        g_scratch_area = area;
        g_scratch_used = 0;
    }
    if (g_scratch_used + DT_SCRATCH_SIZE > DT_SCRATCH_AREA)
        g_scratch_used = 0;

    const uint32_t p = g_scratch_area + g_scratch_used;
    g_scratch_used += DT_SCRATCH_SIZE;
    memset(guest_host_ptr(p), 0, DT_SCRATCH_SIZE);
    return p;
}

void dt_scratch_free(uint32_t p)
{
    if (!p || p < g_scratch_area) return;
    const uint32_t offset = p - g_scratch_area;
    if (offset + DT_SCRATCH_SIZE == g_scratch_used)
        g_scratch_used = offset;
}

uint32_t dt_call_thiscall(CPU *c, uint32_t this_va, uint32_t fn,
                                 int argc, const uint32_t *args)
{
    c->ecx = this_va;
    c->edx = 0;
    return wc3_hle_call_guest(c, fn, argc, args);
}

/* Fire the action the player bound to a key.
 *
 * Control-group digits arrive as GROUP_SIGNAL and resolve through the game's
 * own action handler.  No other overlay key has a verified direct guest
 * action: arrows, Enter, Escape and the standalone Shift button stay on the
 * keyboard path in controls.c and are deliberately ignored here.  The old
 * fallback called 0x6F358940 (the named sound-event dispatcher) and the
 * arrow candidate 0x6F35A9F0 is a global game-flag setter, not key state.
 */
static void dt_key_signal(CPU *c, uint32_t key_code, uint32_t down)
{
    (void)c;
    /* Modifier bindings are not guest actions: the game matches a chord by
     * calling GetKeyState(VK_CONTROL/VK_SHIFT/VK_MENU) inside its hotkey
     * matcher (0x6F08B2E0 -> 0x6F08B2FC/F5/EE).  Feed the HLE key state that
     * matcher reads, without posting any keyboard message. */
    if (key_code == 0x10 || key_code == 0x11 || key_code == 0x12 ||
        (key_code >= 0xA0 && key_code <= 0xA5)) {
        wc3_hle_set_modifier_state((int)key_code, down ? 1 : 0);
        dt_trace("modifier", key_code, down);
        return;
    }

    uint32_t arrow_bit = 0;
    switch (key_code) {
    case 0x25: arrow_bit = 0x08u; break; /* VK_LEFT  -> bit 3 */
    case 0x26: arrow_bit = 0x10u; break; /* VK_UP    -> bit 4 */
    case 0x27: arrow_bit = 0x20u; break; /* VK_RIGHT -> bit 5 */
    case 0x28: arrow_bit = 0x40u; break; /* VK_DOWN  -> bit 6 */
    default: break;
    }
    if (arrow_bit) {
        const uint32_t args[1] = { 0u };
        c->ecx = arrow_bit;
        c->edx = down;
        (void)wc3_hle_call_guest(c, DT_FN_SET_KEY_STATE, 1, args);
        dt_trace("key-state", arrow_bit, down);
        return;
    }

    if (!down) return;

    const uint32_t key_byte = dt_scratch_alloc();
    const uint32_t payload = dt_scratch_alloc();
    if (!key_byte || !payload) return;
    memset(guest_host_ptr(key_byte), 0, 4u);
    memset(guest_host_ptr(payload), 0, 12u);
    ((uint8_t *)(uintptr_t)guest_host_ptr(key_byte))[0] = (uint8_t)key_code;

    const uint32_t args[2] = { 0u, 0u };
    c->ecx = key_byte;
    c->edx = payload;
    (void)wc3_hle_call_guest(c, DT_FN_KEY_SIGNAL, 2, args);
    dt_scratch_free(payload);
    dt_scratch_free(key_byte);
    dt_trace("key-signal", key_code, 0);
}

/* Resolve the live CSelectionManager the same way the native control-group
 * handler does: player manager -> local player -> selection. */
static uint32_t dt_group_selection(CPU *c)
{
    if (!dt_guest_readable(DT_PLAYER_MANAGER, 4u)) return 0;
    const uint32_t manager = wc3_rd32g(DT_PLAYER_MANAGER);
    if (!manager || !dt_guest_readable(manager, 0x30u)) return 0;
    const uint32_t args[1] = { wc3_rd16g(manager + 0x28u) };
    c->ecx = manager;
    const uint32_t player = wc3_hle_call_guest(c, DT_FN_PLAYER_BY_ID, 1, args);
    if (!player || !dt_guest_readable(player, 0x38u)) return 0;
    return wc3_rd32g(player + 0x34u);
}

/* The native group hotkey handler assigns the set to the slot in the live
 * selection and then posts the group command.  Both halves are required:
 * posting the command alone leaves the local selection group untouched. */
static void dt_group_assign(CPU *c, uint32_t sel, uint32_t slot,
                            uint32_t set)
{
    const uint32_t args[2] = { slot, set };
    c->ecx = sel;
    (void)wc3_hle_call_guest(c, DT_FN_ASSIGN_GROUP, 2, args);
    c->ecx = slot;
    c->edx = set;
    (void)wc3_hle_call_guest(c, DT_FN_STORE_GROUP, 0, NULL);
}

/* Shift+digit in the native handler builds the union group-first: it copies
 * the stored group into the union set, then appends the current selection,
 * and stores that union back into the same slot.  The order matters when the
 * runtime cap truncates the union: a selection-first merge would store the
 * selection and drop the group, which looks like a plain store.  0x6F268150
 * appends a unit and returns the new element; 0x6F1DBB50 takes that element
 * in ecx and the unit as its stack argument. */
static void dt_group_merge_set(CPU *c, uint32_t dst, uint32_t src)
{
    if (!dt_guest_readable(src, DT_GROUP_SET_ARRAY + 4u) ||
        !dt_guest_readable(dst, DT_GROUP_SET_ARRAY + 4u)) return;
    const uint32_t src_count = wc3_rd32g(src + DT_GROUP_SET_COUNT);
    const uint32_t src_array = wc3_rd32g(src + DT_GROUP_SET_ARRAY);
    const uint32_t dst_count = wc3_rd32g(dst + DT_GROUP_SET_COUNT);
    const uint32_t dst_array = wc3_rd32g(dst + DT_GROUP_SET_ARRAY);
    if (src_count > DT_GROUP_SET_MAX || dst_count > DT_GROUP_SET_MAX ||
        (src_count && (!src_array ||
                       !dt_guest_readable(src_array, src_count * 4u))) ||
        (dst_count && (!dst_array ||
                       !dt_guest_readable(dst_array, dst_count * 4u)))) {
        dt_trace("group-add-bad-count", src_count, dst_count);
        return;
    }

    for (uint32_t i = 0; i < src_count; i++) {
        const uint32_t unit = wc3_rd32g(src_array + i * 4u);
        if (!unit || !dt_guest_readable(unit, 4u)) continue;
        const uint32_t live_count = wc3_rd32g(dst + DT_GROUP_SET_COUNT);
        /* 0x6F268150 reallocates the vector when it grows past its
         * capacity, so the array pointer must be re-read after every add. */
        const uint32_t live_array = wc3_rd32g(dst + DT_GROUP_SET_ARRAY);
        if (live_count >= DT_GROUP_SET_MAX ||
            (live_count && (!live_array ||
                            !dt_guest_readable(live_array, live_count * 4u))))
            break;
        int present = 0;
        for (uint32_t j = 0; j < live_count; j++) {
            if (wc3_rd32g(live_array + j * 4u) == unit) {
                present = 1;
                break;
            }
        }
        if (present) continue;
        const uint32_t add_arg[1] = { unit };
        c->ecx = dst;
        const uint32_t element =
            wc3_hle_call_guest(c, DT_FN_SET_ADD, 1, add_arg);
        if (!element || !dt_guest_readable(element, 4u)) continue;
        const uint32_t retain_arg[1] = { unit };
        c->ecx = element;
        (void)wc3_hle_call_guest(c, DT_FN_SET_RETAIN, 1, retain_arg);
    }
}

/* Resolve one control-group chord.  group is 1..8, action is 0 recall /
 * 1 store / 2 add-to-selection.  The overlay publishes exactly one event for
 * the chord, so nothing here needs the HLE modifier state or a keyboard
 * message. */
static void dt_group_signal(CPU *c, uint32_t group, uint32_t action)
{
    dt_trace("group-signal-enter", group, action);
    if (!group || group > 8u) return;
    const uint32_t slot = group - 1u;

    if (action == 0u) { /* plain digit: recall the group */
        uint32_t ui = 0;
        if (!dt_ui_present(&ui)) {
            dt_trace("group-recall-no-ui", slot, 0);
            return;
        }
        if (!dt_guest_readable(ui + DT_UI_GROUP_MANAGER, 4u)) {
            dt_trace("group-recall-bad-manager-slot", slot, ui);
            return;
        }
        const uint32_t manager = wc3_rd32g(ui + DT_UI_GROUP_MANAGER);
        if (!manager || !dt_guest_readable(manager, 4u)) {
            dt_trace("group-recall-bad-manager", slot, manager);
            return;
        }
        const uint32_t args[1] = { slot };
        c->ecx = manager;
        (void)wc3_hle_call_guest(c, DT_FN_GROUP_RECALL, 1, args);
        dt_trace("group-recall", slot, manager);
        return;
    }

    const uint32_t sel = dt_group_selection(c);
    if (!sel) {
        dt_trace("group-no-selection", slot, action);
        return;
    }
    const uint32_t set = dt_scratch_alloc();
    if (!set) {
        dt_trace("group-no-scratch", slot, action);
        return;
    }

    if (action == 1u) { /* Ctrl: assign the current selection to the group */
        const uint32_t args[1] = { set };
        c->ecx = sel;
        (void)wc3_hle_call_guest(c, DT_FN_EXPORT_SELECT, 1, args);
        dt_trace("group-store", slot, wc3_rd32g(set + DT_GROUP_SET_COUNT));
        dt_group_assign(c, sel, slot, set);
    } else if (action == 2u) { /* Shift: merge the selection into the group */
        const uint32_t selection_set = dt_scratch_alloc();
        if (!selection_set) {
            dt_scratch_free(set);
            return;
        }
        /* Native 0x6F393D50 exports the group into the union set first and
         * then appends the selection.  Keep that order so a capped store
         * truncates the selection tail, not the group. */
        const uint32_t group_args[2] = { slot, set };
        const uint32_t selection_args[1] = { selection_set };
        c->ecx = sel;
        (void)wc3_hle_call_guest(c, DT_FN_EXPORT_GROUP, 2, group_args);
        c->ecx = sel;
        (void)wc3_hle_call_guest(c, DT_FN_EXPORT_SELECT, 1, selection_args);
        /* Trace order matches the union: group count, then selection. */
        dt_trace("group-add-merge", wc3_rd32g(set + DT_GROUP_SET_COUNT),
                 wc3_rd32g(selection_set + DT_GROUP_SET_COUNT));
        dt_group_merge_set(c, set, selection_set);
        dt_scratch_free(selection_set);
        dt_group_assign(c, sel, slot, set);
        dt_trace("group-add", slot, wc3_rd32g(set + DT_GROUP_SET_COUNT));
    }
    dt_scratch_free(set);
}

/*
 * Place a beacon through the native ally-ping sender.  The native signal
 * button and the minimap/world click handlers all call 0x6F3C4DE0 with a
 * world point; they do not call AddSignal.  The local ring appears when the
 * command is processed by the receive path (0x6F26EE28), with the sender's
 * name and the native ping type.  Calling only AddSignal leaves the command
 * unsent, so allies never see the ping and the local ring uses the generic
 * fallback fields.
 *
 * AddSignal remains as the local fallback outside a network game, where the
 * command has no echo to display.
 */
static int dt_add_beacon(CPU *c, uint32_t minimap, float world_x,
                         float world_y, float world_z)
{
    if (!c || !minimap ||
        !dt_guest_readable(minimap,
                           DT_MINIMAP_MATRIX + DT_MINIMAP_MATRIX_SIZE)) {
        return 0;
    }

    const uint32_t flags = wc3_rd32g(DT_GAME_FLAGS);
    const uint32_t point = dt_scratch_alloc();
    if (point) {
        wc3_wr32g(point, dt_bits(world_x));
        wc3_wr32g(point + 4u, dt_bits(world_y));
        const uint32_t send_args[1] = { point };
        (void)wc3_hle_call_guest(c, DT_FN_SEND_ALLY_PING, 1, send_args);
        dt_scratch_free(point);
        dt_trace("beacon-send", flags, point);
    } else {
        dt_trace("beacon-no-scratch", flags, 0);
    }

    if (!point || (flags & DT_GAME_FLAG_NETWORK) == 0u) {
        const uint32_t args[6] = {
            dt_bits(world_x), dt_bits(world_y), 0u, dt_bits(world_z), 0u, 0u
        };
        (void)dt_call_thiscall(c, minimap, DT_FN_ADD_SIGNAL, 6, args);
        dt_trace("beacon-local", flags, 0);
    }
    return 1;
}

/*
 * Place a beacon at a surface-normalised point on the minimap.  The published
 * minimap rectangle and the local clamp rectangle at +0x644 are both derived
 * from the same CFrame rect, so the release point is mapped fractionally into
 * the local space.  That avoids guessing whether the frame rect is in client
 * pixels or the fixed 800x600 game space.  The minimap's world->screen affine
 * matrix is then inverted; AddSignal re-applies it, so the stored signal
 * lands on the release point (clamped by the game to the minimap rect).
 */
static int dt_beacon_place_minimap(CPU *c, float nx, float ny,
                                   uint32_t width, uint32_t height)
{
    (void)width;
    (void)height;
    const uint32_t minimap = dt_minimap_object();
    if (!minimap) return 0;

    float frame_left = 0.0f;
    float frame_top = 0.0f;
    float frame_right = 0.0f;
    float frame_bottom = 0.0f;
    if (!wc3_hle_direct_touch_minimap_rect(&frame_left, &frame_top, &frame_right,
                                &frame_bottom)) {
        dt_trace("beacon-no-frame", 0, 0);
        return 0;
    }

    /* CRect at +0x644 is {minY, minX, maxY, maxX} in the DDC space whose Y
     * grows upward; AddSignal clamps sy to [minY, maxY].  Map the surface
     * release through the DDC helper so top stays top. */
    const float local_min_y = dt_float(wc3_rd32g(minimap + 0x644u));
    const float local_min_x = dt_float(wc3_rd32g(minimap + 0x648u));
    const float local_max_y = dt_float(wc3_rd32g(minimap + 0x64Cu));
    const float local_max_x = dt_float(wc3_rd32g(minimap + 0x650u));

    float sx = 0.0f;
    float sy = 0.0f;
    if (!wc3_dt_minimap_ddc_local_point(nx, ny, frame_top, frame_left,
                                        frame_bottom, frame_right,
                                        local_min_y, local_min_x,
                                        local_max_y, local_max_x,
                                        &sx, &sy)) {
        dt_trace("beacon-local-rect", 0, 0);
        return 0;
    }

    float m[9];
    for (uint32_t i = 0; i < 9u; i++) {
        m[i] = dt_float(wc3_rd32g(minimap + DT_MINIMAP_MATRIX + i * 4u));
    }

    float wx = 0.0f;
    float wy = 0.0f;
    if (!wc3_dt_minimap_screen_to_world(m, sx, sy, &wx, &wy)) {
        dt_trace("beacon-matrix", dt_bits(sx), dt_bits(sy));
        return 0;
    }
    if (!dt_add_beacon(c, minimap, wx, wy, 0.0f)) return 0;
    dt_trace("beacon-minimap", dt_bits(wx), dt_bits(wy));
    return 1;
}

int dt_call_ui_bool(CPU *c, uint32_t ui, uint32_t fn)
{
    return dt_call_thiscall(c, ui, fn, 0, NULL) != 0;
}

static int dt_mode_active(CPU *c, uint32_t ui, uint32_t mode)
{
    if (!mode) return 0;
    return dt_call_thiscall(c, ui, DT_FN_MODE_ACTIVE, 1, &mode) != 0;
}

static int dt_event_gate(CPU *c, uint32_t world, uint32_t event_id)
{
    return dt_call_thiscall(c, world, DT_FN_EVENT_GATE, 1, &event_id) != 0;
}

int dt_paused(CPU *c)
{
    return wc3_hle_call_guest(c, DT_FN_PAUSED, 0, NULL) != 0;
}

/* Precise CEscMenu visibility flag.  A paused-game predicate is not a
 * substitute for this: the menu can own native clicks independently of a
 * stale target-mode word, and its hot-control state must not leak into a
 * target replay. */
static int dt_pause_menu_active(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_ESC_MENU + 4u)) return 0;
    const uint32_t esc = wc3_rd32g(ui + DT_UI_ESC_MENU);
    if (!esc || !dt_guest_readable(esc, DT_ESC_MENU_PANEL + 4u)) return 0;
    const uint32_t panel = wc3_rd32g(esc + DT_ESC_MENU_PANEL);
    if (!panel || !dt_guest_readable(panel, DT_ESC_MENU_PAUSED + 4u)) return 0;
    return wc3_rd32g(panel + DT_ESC_MENU_PAUSED) != 0;
}

/* Reset helpers defined after the route snapshot; entering the pause menu
 * must tear down every game-owned gesture before any menu event is drained. */
static void dt_state_reset(DtResetPolicy policy, CPU *c);

/*
 * A pause-menu entry ends every game gesture.  The menu itself uses the same
 * raw native pointer path as the main menu, so field/camera/selection,
 * pending target replays, command/inventory/grid state and the beacon
 * one-shot must not survive into it.  The portrait camera follow is released
 * through the existing deferred slot on the next service call.  No guest
 * calls, so the service entry can run this before draining any event.
 */
static void dt_pause_menu_enter_state(void)
{
    dt_trace("pause-menu-enter", 0, 0);
    dt_state_reset(DT_RESET_PAUSE, NULL);
}

/* Exact pause-menu state with a one-time teardown on the false->true edge.
 * The input thread observes the same state as WC3_DIRECT_TOUCH_ROUTE_MENU. */
static int dt_pause_menu_sync(void)
{
    const int active = dt_pause_menu_active();
    if (active && !g_pause_menu_active) dt_pause_menu_enter_state();
    g_pause_menu_active = active;
    return active;
}

/*
 * Reproduce the native input-event conversion.  The overlay reports
 * surface-normalised coordinates with origin top-left; 0x6F074010 copies
 * them into the event and 0x6F8B38A0 scales them by 0.8/0.6 into the
 * pick-event space that 0x6F3840E0 and its viewport gates consume.  The
 * native producer's y origin is bottom-left, so y is inverted here;
 * without the inversion the upper half picks the wrong side of the map.
 */
int dt_event_point(CPU *c, float nx, float ny, uint32_t width,
                   uint32_t height, uint32_t out)
{
    (void)width;
    (void)height;

    const uint32_t args[2] = { dt_bits(nx), dt_bits(1.0f - ny) };
    c->ecx = out;
    c->edx = out + 4u;
    (void)wc3_hle_call_guest(c, DT_FN_INPUT_COORDS, 2, args);
    return dt_guest_readable(out, 8);
}

static int dt_context_from_probe(DtContext *ctx, int require_gate,
                                 const DtUiProbe *probe)
{
    if (!probe || !probe->ui_ok) return 0;
    if (!probe->world) return 0;
    if (require_gate && !probe->click_gate) return 0;
    if (!probe->select_mode) return 0;
    if (!probe->world_ok) return 0;
    if (!probe->manager_ok) return 0;

    ctx->ui = probe->ui;
    ctx->world = probe->world;
    ctx->manager = probe->manager;
    ctx->mode = probe->select_mode;
    return 1;
}

static int dt_context_impl(DtContext *ctx, int require_gate)
{
    DtUiProbe probe;
    dt_ui_probe(&probe);
    return dt_context_from_probe(ctx, require_gate, &probe);
}

/* The semantic field executor needs the click gate.  Target/placement mode
 * may close that gate while it still owns the next world click, so it gets a
 * gate-free context; the target predicate below decides whether it applies. */
int dt_context(DtContext *ctx)
{
    return dt_context_impl(ctx, 1);
}

static int dt_target_context(DtContext *ctx)
{
    return dt_context_impl(ctx, 0);
}

/* A live target/placement mode is the one native context whose click gate can
 * be closed.  The gate is not evidence either way: target mode may close it
 * while the active mode still owns the next world click.  Exclude the camera
 * mode; it is also non-select but never confirms a target. */
static int dt_target_mode_live(uint32_t ui)
{
    if (!ui || !dt_guest_readable(ui, DT_UI_CAMERA_MODE + 4u)) return 0;
    const uint32_t select = wc3_rd32g(ui + DT_UI_SELECT_MODE);
    const uint32_t target = wc3_rd32g(ui + DT_UI_TARGET_MODE);
    const uint32_t active = wc3_rd32g(ui + DT_UI_ACTIVE_MODE);
    const uint32_t camera = wc3_rd32g(ui + DT_UI_CAMERA_MODE);
    return wc3_dt_target_mode_live(active, select, target, camera);
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Explain exactly which dt_context() precondition failed.  This runs only
 * when the readiness check is already failing, so it cannot add cost to the
 * normal field path. */
static void dt_trace_context_failure(void)
{
    const int ui_global_ok = dt_guest_readable(DT_UI_GLOBAL, 4u);
    const uint32_t ui = ui_global_ok ? wc3_rd32g(DT_UI_GLOBAL) : 0;
    const int ui_ok = ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u);
    const uint32_t world_frame =
        ui_ok ? wc3_rd32g(ui + DT_UI_WORLD_FRAME) : 0;
    const uint32_t click_gate =
        ui_ok ? wc3_rd32g(ui + DT_UI_CLICK_GATE) : 0;
    const uint32_t select_mode =
        ui_ok ? wc3_rd32g(ui + DT_UI_SELECT_MODE) : 0;
    const int world_global_ok = dt_guest_readable(DT_WORLD_GLOBAL, 4u);
    const uint32_t world_global =
        world_global_ok ? wc3_rd32g(DT_WORLD_GLOBAL) : 0;
    const uint32_t world = dt_world_from_ui(ui);
    const int world_ok =
        world && dt_guest_readable(world, DT_WORLD_ALT_GATE + 4u);
    const int manager_global_ok = dt_guest_readable(DT_PLAYER_MANAGER, 4u);
    const uint32_t manager =
        manager_global_ok ? wc3_rd32g(DT_PLAYER_MANAGER) : 0;
    const int manager_ok = manager && dt_guest_readable(manager, 0x60u);

    dt_log("ctx-fail ui_global=%d ui=%08X ui_ok=%d world_frame=%08X "
           "click_gate=%08X select_mode=%08X world_global=%d "
           "world_global_val=%08X world=%08X world_ok=%d "
           "manager_global=%d manager=%08X manager_ok=%d",
           ui_global_ok, ui, ui_ok, world_frame, click_gate, select_mode,
           world_global_ok, world_global, world, world_ok, manager_global_ok,
           manager, manager_ok);
}
#endif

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
    if (dt_guest_readable(DT_UI_GLOBAL, 4)) {
        ui = wc3_rd32g(DT_UI_GLOBAL);
        world = dt_world_from_ui(ui);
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
     * has already synchronized the pause-menu edge before this idle path. */
    dt_publish_route(dt_route_snapshot());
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
            dt_target_mode_live(target_ctx.ui) &&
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
    *route_out = dt_ready_route_from_probe(c, ctx, &probe, pause_menu);
    *physical_out = dt_route_snapshot_from_probe(&probe, pause_menu);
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

/* Smart-order probe context.  The target descriptor and the two globals are
 * read once per gesture and shared by the native branch query and the
 * ability walk.  The descriptor is guest memory owned by the scratch arena;
 * the caller must pair begin with end. */
typedef struct {
    uint32_t desc;
    uint32_t order;
    uint32_t player_id;
    uint32_t target_unit;
    uint32_t target_kind;
} DtSmartProbe;

/* Smart descriptors come from the game's own builders.  A left pick on a
 * controllable target returns a CUnit, and the native left-click path builds
 * its descriptor with 0x6F6A2CA0 (L_6F3948B7) before querying the selection.
 * The right-click ghost builder 0x6F6A2C50 needs a CGhostImage, but a right
 * pick on a friendly CUnit returns that same CUnit and 0x6F21B730 rejects it.
 * There is no ghost to build from for these targets, so the CUnit descriptor
 * is the only usable one.
 *
 * The opaque pick wrapper at CUnit+0x28 / pick+0x08 is not a ghost and must
 * never be probed: rev 11 validated an arbitrary wrapper field, passed it to
 * 0x6F21B730, and called through a non-code vtable.
 */

/* Build the target descriptor with the game's own CUnit builder.  The native
 * left-click path calls 0x6F6528C0(target) to choose the query form, then
 * 0x6F6A2CA0 to build the descriptor.  The query's third argument is always
 * zero in that path: it is not the target holder and not a handle pair.
 * Passing the target holder (rev 13) made every selected unit's order owner
 * mismatch and the game returned 0xDD for every target. */
static int dt_smart_probe_begin(CPU *c, uint32_t target_unit,
                                DtSmartProbe *probe)
{
    if (probe) memset(probe, 0, sizeof *probe);
    if (!c || !target_unit || !probe) return 0;
    if (!dt_guest_readable(target_unit, 0x250u)) return 0;
    if (!dt_guest_readable(DT_SMART_ORDER_GLOBAL, 4u) ||
        !dt_guest_readable(DT_PLAYER_MANAGER, 4u)) return 0;
    const uint32_t manager = wc3_rd32g(DT_PLAYER_MANAGER);
    if (!manager || !dt_guest_readable(manager + 0x28u, 2u)) return 0;
    probe->player_id = wc3_rd16g(manager + 0x28u);
    probe->order = wc3_rd32g(DT_SMART_ORDER_GLOBAL);
    probe->target_unit = target_unit;

    /* L_6F3948B7 asks the game which query form applies before it builds
     * the descriptor.  The answer is a game-native 0/1, not a rawcode or
     * ability-class classification. */
    probe->target_kind = dt_call_thiscall(
        c, target_unit, DT_FN_SMART_TARGET_KIND, 0, NULL);

    probe->desc = dt_scratch_alloc();
    if (!probe->desc) return 0;
    /* L_6F393058 runs 0x6F0731A0 before the descriptor builder.  The branch
     * flag is cleared by dt_smart_query_run() immediately before the query,
     * so this probe leaves the game's flag untouched on every failure path. */
    const uint32_t prep = dt_call_thiscall(c, 0u, DT_FN_SMART_PREP, 0, NULL);

    (void)dt_call_thiscall(c, probe->desc, DT_FN_SMART_DESC_BUILD_UNIT, 1,
                           &target_unit);

    dt_log("smart probe prep=%08X target=%08X desc=%08X order=%08X "
           "player=%u kind=%u "
           "fields=%08X,%08X,%08X,%08X,%08X,%08X",
           prep, target_unit, probe->desc, probe->order, probe->player_id,
           probe->target_kind,
           wc3_rd32g(probe->desc + 0x00u), wc3_rd32g(probe->desc + 0x04u),
           wc3_rd32g(probe->desc + 0x08u), wc3_rd32g(probe->desc + 0x0Cu),
           wc3_rd32g(probe->desc + 0x10u), wc3_rd32g(probe->desc + 0x14u));
    if (!dt_guest_readable(probe->desc, DT_SMART_DESC_SIZE)) {
        dt_log("smart probe desc unreadable desc=%08X", probe->desc);
        dt_scratch_free(probe->desc);
        probe->desc = 0;
        return 0;
    }
    return 1;
}

static void dt_smart_probe_end(DtSmartProbe *probe)
{
    if (!probe) return;
    if (probe->desc) dt_scratch_free(probe->desc);
    probe->desc = 0;
}

/*
 * One native query answer.  `result` and `flag` are kept for the trace; `low`
 * is the combined answer after the branch predicate and concrete low orders.
 */
typedef struct {
    uint32_t result;
    uint32_t flag;
    int low;
    int concrete_queried;
    int concrete_ok;
    uint32_t move;
    uint32_t rally;
    uint32_t patrol;
} DtSmartAnswer;

/*
 * Run one native query with the lock/flag pair.  The flag is cleared before
 * the query and restored afterwards, so a read-only probe does not leave game
 * state behind on success or failure.  The lock helpers ignore `this`, so a
 * CUnit target can use the same guard as a selection.
 */
static int dt_smart_query_run_raw(CPU *c, uint32_t this_va, uint32_t query_fn,
                                  const uint32_t args[4],
                                  uint32_t *result_out, uint32_t *flag_out)
{
    if (result_out) *result_out = 0;
    if (flag_out) *flag_out = 0;
    if (!c || !this_va || !args) return 0;
    if (!dt_guest_readable(DT_SMART_FLAG_GLOBAL, 4u)) return 0;

    const uint32_t old_flag = wc3_rd32g(DT_SMART_FLAG_GLOBAL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, 0u);
    (void)dt_call_thiscall(c, this_va, DT_FN_SMART_LOCK, 0, NULL);
    const uint32_t result = dt_call_thiscall(c, this_va, query_fn, 4, args);
    (void)dt_call_thiscall(c, this_va, DT_FN_SMART_UNLOCK, 0, NULL);
    const uint32_t flag = wc3_rd32g(DT_SMART_FLAG_GLOBAL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, old_flag);

    if (result_out) *result_out = result;
    if (flag_out) *flag_out = flag;
    return 1;
}

/* Selection-wide query: +0x1F4 is defined only for a non-empty selection. */
static int dt_smart_query_run(CPU *c, uint32_t selection, uint32_t query_fn,
                              const uint32_t args[4],
                              uint32_t *result_out, uint32_t *flag_out)
{
    if (!c || !selection || !args) return 0;
    if (!dt_guest_readable(selection + DT_SELECTION_HEAD, 4u)) return 0;
    return dt_smart_query_run_raw(c, selection, query_fn, args, result_out,
                                  flag_out);
}

/* Target-side query: the object is a CUnit, not a selection. */
static int dt_smart_query_run_object(CPU *c, uint32_t object,
                                     uint32_t query_fn,
                                     const uint32_t args[4],
                                     uint32_t *result_out,
                                     uint32_t *flag_out)
{
    if (!c || !object || !args) return 0;
    if (!dt_guest_readable(object, 0x250u)) return 0;
    return dt_smart_query_run_raw(c, object, query_fn, args, result_out,
                                  flag_out);
}

/*
 * Ask the game to validate one concrete low-list order against this
 * selection.  The smart query result alone cannot separate a low order from
 * attack/repair: every accepted unit-target ability returns 0.  Re-asking
 * with the concrete order id lets the game decide; result 0 means the
 * selection resolves the smart order to that low order.
 *
 * Control supplies only the low-list order id.  It does not classify the
 * target, its abilities, its vtables or its rawcode.
 */
static int dt_native_low_order_query(CPU *c, uint32_t selection,
                                     uint32_t order,
                                     const DtSmartProbe *probe,
                                     uint32_t *result_out)
{
    if (result_out) *result_out = 0;
    if (!c || !selection || !probe || !probe->desc) return 0;

    const uint32_t args[4] = { order, probe->player_id, 0u, probe->desc };
    uint32_t result = 0;
    if (!dt_smart_query_run(c, selection, DT_FN_SMART_QUERY_DESC, args,
                            &result, NULL))
        return 0;
    dt_log("low-order native branch order=%08X query=%08X arg=%08X "
           "result=%08X", order, DT_FN_SMART_QUERY_DESC, probe->desc, result);
    if (result_out) *result_out = result;
    return 1;
}

/* Native smart-order base query.  The per-unit branch 0x6F293F10
 * (0x6F69DF70, ability +0x260) is the stable base for every target kind.
 * It returns the unit-target marker 0xDC/flag 1 for an ordinary unit, a
 * building and an Orc Burrow.  The right-click descriptor branch
 * 0x6F293FB0 is not used as the base: it accepts ordinary units and
 * buildings alike, so using it alone made every tap on another unit an
 * order.  The target's own descriptor and unit-target answers are asked
 * separately by dt_native_target_accepts() only for a LOW base; they decide
 * whether the target accepts the order (Cargo Hold 0x52, descriptorless
 * empty transport 0, or a 0xDD refusal).  The game's target-kind answer is
 * kept for the trace, not used to choose a query. */
static int dt_native_smart_is_low(CPU *c, uint32_t selection,
                                  const DtSmartProbe *probe,
                                  DtSmartAnswer *answer)
{
    if (answer) memset(answer, 0, sizeof *answer);
    if (!c || !selection || !probe || !probe->desc ||
        !probe->target_unit || !answer)
        return 0;

    /* Base: the native unit-target branch (0x6F293F10 -> 0x6F69DF70,
     * ability +0x260).  It returns the unit-target marker 0xDC/flag 1 for
     * both an ordinary unit and an Orc Burrow, so it is the stable LOW/HIGH
     * answer for ordinary units and keeps the old selection behavior.  It
     * cannot see a target that executes the order over the selected unit. */
    const uint32_t unit_args[4] = { probe->order, probe->player_id,
                                    0u, probe->target_unit };
    if (!dt_smart_query_run(c, selection, DT_FN_SMART_QUERY_UNIT, unit_args,
                            &answer->result, &answer->flag))
        return 0;

    answer->low = wc3_dt_native_smart_is_low(answer->result, answer->flag);
    const int branch_low = answer->low;

    /* Only branch result 0 is ambiguous: the native branch shares that code
     * between low move/rally/patrol and high unit-target abilities.  Every
     * nonzero result is already classified by wc3_dt_native_smart_is_low():
     * <3, flag==0 and >=0xDC are low; 3..0xDB with the flag set is a high
     * ability.  Ask all three concrete low-list orders only for the
     * ambiguous code; each is a question to the game, not an issued order.
     * The move answer is consumed only on the unit path (result != 0 or
     * flag != 0).  Result 0 with the flag clear is the ability path, where
     * a ground-move answer 0 must not demote repair. */
    answer->move = UINT32_MAX;
    answer->rally = UINT32_MAX;
    answer->patrol = UINT32_MAX;
    answer->concrete_ok = 1;
    answer->concrete_queried =
        wc3_dt_smart_needs_concrete(answer->result);
    const int move_authoritative =
        wc3_dt_concrete_move_authoritative(answer->result, answer->flag);
    if (answer->concrete_queried) {
        answer->concrete_ok = 0;
        int all_ok = 1;
        for (uint32_t i = 0; i < DT_LOW_ORDER_COUNT; i++) {
            uint32_t result = UINT32_MAX;
            if (!dt_native_low_order_query(c, selection,
                                           kDtConcreteLowOrders[i], probe,
                                           &result))
                all_ok = 0;
            if (i == DT_LOW_ORDER_MOVE) answer->move = result;
            if (i == DT_LOW_ORDER_RALLY) answer->rally = result;
            if (i == DT_LOW_ORDER_PATROL) answer->patrol = result;
        }
        answer->concrete_ok = all_ok;
        if (all_ok)
            answer->low = wc3_dt_concrete_low(
                answer->result, answer->flag,
                answer->move, answer->rally, answer->patrol);
    }
    dt_log("smart native branch kind=%u query=%08X arg=%08X "
           "result=%08X flag=%u branch_low=%d concrete=%s "
           "concrete_ok=%d move_auth=%d move=%08X rally=%08X "
           "patrol=%08X low=%d",
           probe->target_kind, DT_FN_SMART_QUERY_UNIT, probe->target_unit,
           answer->result, answer->flag, branch_low,
           answer->concrete_queried ? "queried" : "skipped",
           answer->concrete_ok, move_authoritative,
           answer->move, answer->rally, answer->patrol, answer->low);
    /* A failed concrete query is not a "rejected order" answer.  The
     * selection verdict becomes FALLBACK in the pure adapter. */
    if (answer->concrete_queried && !answer->concrete_ok)
        return 0;
    return 1;
}

/* Safety allowlist for the +0x2FC callee.  This is a class check, not a
 * target classification: 0x6F5823F0 belongs to CAbilityCargoHold, while
 * 0x6F4965D0 belongs to CAbilityAttack.  The Attack body is validation-only
 * too, but its capacity answer is not Cargo evidence.  The decision still
 * comes from the answer after this class gate. */
static int dt_cargo_validator_known(uint32_t validator)
{
    return validator == DT_FN_CAPACITY_CARGO;
}

/*
 * Cargo Hold, Bunker and EntangleCargo return 0 from the native +0x308
 * slot.  MeatCargo and DevourCargo share the same +0x2FC validator but
 * return 1: they carry corpses or devoured enemies, not the selected unit.
 * Ask the ability itself instead of classifying by rawcode, vtable or
 * ability-list order.  A missing or failed probe is not unit cargo.
 */
static int dt_cargo_is_unit_cargo(CPU *c, uint32_t ability, uint32_t vt)
{
    if (!c || !ability || !vt) return 0;
    if (!dt_guest_readable(vt, 0x30Cu)) return 0;
    const uint32_t fn = wc3_rd32g(vt + 0x308u);
    if (!fn || !hle_android_guest_ok(fn, 4u)) return 0;
    return dt_call_thiscall(c, ability, fn, 0, NULL) == 0u;
}

/* Safety allowlist for the Replenish ability's +0x2FC slot.  The Moon Well
 * trace exposes 0x6F6261F0, a thin wrapper that resolves the smart order and
 * calls the lifted C0/C1 Replenish validator.  The adapter does not call the
 * wrapper a second time: the target's +0x260 query already ran it, and its
 * answer is the generic unit answer.  This check only proves that the target
 * really has the named Replenish adapter instead of an arbitrary ability. */
static int dt_replenish_validator_known(uint32_t validator)
{
    return validator == DT_FN_REPLENISH_WRAPPER;
}

/* The core validator is shared by the generic target-unit ability family, so
 * it is not a Replenish identity.  The target order id is.  This check is
 * only reached when the generic unit answer is 0 and no wrapper was found;
 * the order getter is never called on the ordinary 0x52/0xDD paths. */
static int dt_replenish_target_order_known(uint32_t order)
{
    return order == DT_ORDER_REPLENISH ||
           order == DT_ORDER_REPLENISH_LIFE ||
           order == DT_ORDER_REPLENISH_MANA ||
           order == DT_ORDER_MANA_BATTERY;
}

/*
 * Run one Cargo Hold capacity query through the validation-only cargo-list
 * helper L_6F4968E0, guarded by the named +0x2FC Cargo Hold validator, with
 * the same lock/flag guard as the other native probes.  The validator itself
 * is not called: it is the class proof, and its execution wrapper can issue
 * an order.  We call the list helper directly with the Cargo Hold ability as
 * `this` and a scratch third argument so the real B80 out value is
 * observable.  One call is enough; a second call would consume the cargo list
 * and can change order refcounts.
 *
 * The returned value is the real 8E0 status.  An empty cargo list reaches
 * 0xDD with out -1 (roomy); a full/refused source reaches 0x36 or 0xBC
 * with out -1, and the unchecked fast path returns 0 with the selected slot
 * value.  The validator's own 0x52/0xDD mapping is not used here because it
 * collapses every nonzero capacity return to 0xDD.  The separate +0x268
 * order gate belongs to the execution wrapper and is not a roomy/full
 * signal: the device trace shows it blocking on a roomy Burrow.
 *
 * The validator entry is the allowlist for the ability slot.  No order is
 * issued by this query; the resolved order is only diagnostic here.
 */
#ifdef WC3_DT_TEST_HOOKS
int wc3_dt_test_cargo_slot_calls;
uint32_t wc3_dt_test_cargo_slot_target;
uint32_t wc3_dt_test_cargo_slot_ret;
uint32_t wc3_dt_test_cargo_slot_out;
int wc3_dt_test_capacity_calls;
uint32_t wc3_dt_test_capacity_order;
uint32_t wc3_dt_test_capacity_source;
uint32_t wc3_dt_test_capacity_this;
uint32_t wc3_dt_test_capacity_ret;
uint32_t wc3_dt_test_capacity_out;
#endif

/*
 * Read the source-side gate L_6F4968E0 calls before B80.  The real CUnit
 * implementation is the vtable +0x13C getter (game VA 0x6F68F6F0), which
 * returns bit 8 of CUnit+0x5C.  Query the virtual slot rather than that
 * field so subclass behavior stays native.  The wrapper still makes the
 * actual call; this read is only the fact that separates its early 0xDD
 * refusal from the checked 0xDD/-1 no-slot result.
 */
static int dt_source_cargo_gate(CPU *c, uint32_t source, uint32_t *answer)
{
    if (!c || !source || !answer) return 0;
    if (!dt_guest_readable(source, 4u)) return 0;
    const uint32_t vt = wc3_rd32g(source);
    if (!dt_guest_readable(vt, 0x140u)) return 0;
    const uint32_t fn = wc3_rd32g(vt + 0x13Cu);
    if (!fn || !hle_android_guest_ok(fn, 4u)) return 0;
    *answer = dt_call_thiscall(c, source, fn, 0, NULL);
    return 1;
}

static int dt_capacity_query_run(CPU *c, uint32_t ability,
                                 uint32_t validator, uint32_t order,
                                 uint32_t source, uint32_t target,
                                 uint32_t *result_out,
                                 Wc3DtCargoFacts *facts_out)
{
    if (result_out) *result_out = UINT32_MAX;
    if (facts_out) memset(facts_out, 0, sizeof *facts_out);
    if (!c || !ability || !validator || !result_out) return 0;
    /* Only the known validation-only Cargo body is safe to call. */
    if (validator != DT_FN_CAPACITY_CARGO) return 0;
    if (!dt_guest_readable(DT_SMART_FLAG_GLOBAL, 4u)) return 0;

    const uint32_t query_order = DT_SMART_ORDER_CARGO_LOAD;
    const uint32_t old_flag = wc3_rd32g(DT_SMART_FLAG_GLOBAL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, 0u);
    (void)dt_call_thiscall(c, ability, DT_FN_SMART_LOCK, 0, NULL);
    /* Run the validation-only cargo-list helper once.  The Cargo Hold
     * ability is the query object; B80 walks its +0x2BC list.  Pass a
     * scratch out pointer so the real slot result is observable without a
     * second call.  Repeated calls would consume the cargo list and can
     * change the order refcounts.
     *
     * B80 has an unchecked 0/0 fast path when the game's source-flag gate
     * 0x6FCD52F0 is clear.  That path is not a capacity answer: both a
     * roomy and a full non-empty cargo list can reach it.  The native order
     * path runs the checked branch, so force the same branch for this one
     * read-only query and restore the game's value immediately.  This is a
     * guard around the single call, not a second query or a fallback. */
    uint32_t slot_ret = UINT32_MAX;
    uint32_t slot_out = UINT32_MAX;
    int slot_queried = 0;
    const int cache_readable = dt_guest_readable(0x6FCD52F0u, 4u);
    const uint32_t pre_cache = cache_readable ? wc3_rd32g(0x6FCD52F0u)
                                              : 0xFFFFFFFFu;
    const uint32_t pre_ability_lo =
        dt_guest_readable(ability + 0x2BCu, 8u) ? wc3_rd32g(ability + 0x2BCu)
                                                : 0xFFFFFFFFu;
    const uint32_t pre_ability_hi =
        dt_guest_readable(ability + 0x2BCu, 8u) ? wc3_rd32g(ability + 0x2C0u)
                                                : 0xFFFFFFFFu;
    const uint32_t pre_ability_mask =
        dt_guest_readable(ability + 0x20u, 4u) ? wc3_rd32g(ability + 0x20u)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_target_lo =
        dt_guest_readable(target + 0x2BCu, 8u) ? wc3_rd32g(target + 0x2BCu)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_target_hi =
        dt_guest_readable(target + 0x2BCu, 8u) ? wc3_rd32g(target + 0x2C0u)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_source_15c =
        dt_guest_readable(source + 0x15Cu, 4u) ? wc3_rd32g(source + 0x15Cu)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_source_158 =
        dt_guest_readable(source + 0x158u, 4u) ? wc3_rd32g(source + 0x158u)
                                               : 0xFFFFFFFFu;
    const uint32_t pre_source_mask =
        dt_guest_readable(source + 0x20u, 4u) ? wc3_rd32g(source + 0x20u)
                                              : 0xFFFFFFFFu;
    /* Capture the source gate before B80.  The wrapper calls the same slot
     * again and collapses this refusal into 0xDD, so the extra read is the
     * only way to keep it distinct from the checked no-slot result. */
    uint32_t source_gate_answer = 0u;
    const int source_gate_known =
        dt_source_cargo_gate(c, source, &source_gate_answer);
    if (cache_readable) wc3_wr32g(0x6FCD52F0u, 1u);
    uint32_t scratch = dt_scratch_alloc();
    if (scratch && hle_android_guest_ok(DT_FN_CAPACITY_CHECK, 4u)) {
        wc3_wr32g(scratch, 0xFFFFFFFFu);
        uint32_t slot_args[3] = { source, 1u, scratch };
        /* The Cargo Hold ability is the query object; the target unit is
         * never the query object.  The ability's +0x2BC list is the cargo
         * list B80 walks. */
        slot_ret = dt_call_thiscall(c, ability, DT_FN_CAPACITY_CHECK, 3,
                                    slot_args);
        slot_out = wc3_rd32g(scratch);
        slot_queried = 1;
        dt_scratch_free(scratch);
    }
    if (cache_readable) wc3_wr32g(0x6FCD52F0u, pre_cache);
#ifdef WC3_DT_TEST_HOOKS
    if (slot_queried) {
        wc3_dt_test_cargo_slot_calls++;
        wc3_dt_test_cargo_slot_target = source;
        wc3_dt_test_cargo_slot_ret = slot_ret;
        wc3_dt_test_cargo_slot_out = slot_out;
        wc3_dt_test_capacity_calls++;
        wc3_dt_test_capacity_order = query_order;
        wc3_dt_test_capacity_source = source;
        wc3_dt_test_capacity_this = ability;
        wc3_dt_test_capacity_ret = slot_ret;
        wc3_dt_test_capacity_out = slot_out;
    }
#endif

    /* This is the actual L_6F4968E0 return.  Keep the real return instead of
     * the validator's 0x52/0xDD mapping; that preserves the checked 0xDD/-1
     * roomy shape and the full 0x36 or 0xBC shapes without inventing a
     * second policy input. */
    const uint32_t raw_result = slot_queried ? slot_ret : 0xDDu;
    uint32_t result = raw_result;

    Wc3DtCargoFacts facts;
    memset(&facts, 0, sizeof facts);
    facts.queried = slot_queried;
    facts.raw = raw_result;
    facts.slot_ret = slot_ret;
    facts.slot_out = slot_out;
    facts.source_gate_known = source_gate_known;
    facts.source_gate_answer = source_gate_answer;
    result = wc3_dt_cargo_answer_from_facts(&facts);
    if (facts_out) *facts_out = facts;

    dt_log("capacity answer ability=%08X validator=%08X "
           "order=%08X smart=%08X source=%08X target=%08X answer=%08X "
           "raw=%08X slot_ret=%08X slot_out=%08X slot_queried=%d "
           "cache52F0=%08X cache_forced=%d ability_list=%08X/%08X "
           "ability_mask=%08X target_list=%08X/%08X source_flags=%08X/%08X "
           "source_mask=%08X source_gate=%d/%08X",
           ability, validator, query_order, order, source, target, result,
           raw_result, slot_ret, slot_out, slot_queried,
           pre_cache, cache_readable ? 1 : 0,
           pre_ability_lo, pre_ability_hi, pre_ability_mask,
           pre_target_lo, pre_target_hi, pre_source_15c, pre_source_158,
           pre_source_mask, source_gate_known, source_gate_answer);

    (void)dt_call_thiscall(c, ability, DT_FN_SMART_UNLOCK, 0, NULL);
    wc3_wr32g(DT_SMART_FLAG_GLOBAL, old_flag);
    *result_out = result;
    return 1;
}

/*
 * Walk the target's ability list once for both named execution adapters.
 *
 * Cargo: the generic +0x250/+0x260 validators answer 0xDD for a
 * target-initiated transport (an Orc Burrow) whether or not it has room; the
 * Cargo answer lives on ability vtable +0x2FC.  The adapter accepts only the
 * real CAbilityCargoHold validator 0x6F5823F0 and asks the validation-only
 * capacity helper.  CAbilityAttack's 0x6F4965D0 is not Cargo evidence.
 * Cargo Hold, Bunker and EntangleCargo answer 0 from +0x308 (unit cargo);
 * MeatCargo and DevourCargo share the validator but answer 1 (corpse/enemy
 * cargo), so the native +0x308 answer gates the capacity query.
 *
 * Replenish: the Moon Well exposes the named wrapper 0x6F6261F0 on its
 * Replenish ability's +0x2FC slot.  The generic +0x260 query already ran that
 * wrapper, so its answer is the target's unit answer.  This walk only proves
 * that the target actually has the named adapter; it does not issue a second
 * query and cannot change the unit answer.
 *
 * The ability list also contains unrelated +0x2FC slots; calling those
 * aborts.  Adapter selection is not made by rawcode, class, vtable id or
 * building-vs-other: the allowlists are callee safety checks, and only the
 * native answer codes decide.  The gold-mine family is classified separately
 * by the game's own CAbilityGoldMineBase query, only after the narrow source
 * gate; this walk no longer records it.
 *
 * The core 0x6F3FE3F0 validator is the generic target-unit body, not a
 * Replenish identity (Purge exposes it too).  When the unit answer is raw 0
 * and no named wrapper was found, the walk may ask the ability's +0x308
 * order getter and accept only the native replenish/recharge order ids.
 * That probe is deliberately limited to the ambiguous raw-zero case; the
 * ordinary 0x52/0xDD paths do not pay for it.
 *
 * The status is part of the contract:
 *   NOT_APPLICABLE - no named validator on this target;
 *   OK             - validator found and its answer is available;
 *   FAILED         - validator found, but the query could not run.
 */
static int dt_native_target_specific_answers(
    CPU *c, uint32_t target_unit, uint32_t source_unit, uint32_t order,
    int probe_replenish_order, Wc3DtNativeTargetSnapshot *out)
{
    if (!c || !target_unit || !source_unit || !out) return 0;
    if (!dt_guest_readable(target_unit + 0x1DCu, 8u)) return 0;

    /* Same empty-list guard as the native target oracle: the two list words
     * AND to -1 when there is nothing to walk. */
    if ((wc3_rd32g(target_unit + 0x1DCu) &
         wc3_rd32g(target_unit + 0x1E0u)) == 0xFFFFFFFFu)
        return 0;

    int found = 0;
    uint32_t ability = dt_call_thiscall(c, target_unit + 0x1DCu,
                                        DT_FN_ABILITY_ITER, 0, NULL);
    for (int guard = 0; ability && guard < 64; guard++) {
        if (!dt_guest_readable(ability, 0x60u)) break;
        const uint32_t vt = wc3_rd32g(ability);
        if (dt_guest_readable(vt, 0x300u)) {
            const uint32_t target_type_fn = wc3_rd32g(vt + 0xA0u);
            const uint32_t validator = wc3_rd32g(vt + 0x2FCu);
            const int cargo_known = dt_cargo_validator_known(validator);
            const int replenish_known = dt_replenish_validator_known(validator);
            const int replenish_core =
                validator == DT_FN_CAPACITY_REPLENISH;
            uint32_t target_type = UINT32_MAX;
            if (target_type_fn && hle_android_guest_ok(target_type_fn, 4u))
                target_type = dt_call_thiscall(c, ability, target_type_fn,
                                               0, NULL);
            if (target_type == 0u && validator) {
                dt_log("cargo ability=%08X vt=%08X validator=%08X "
                       "known=%d replenish=%d replenish_core=%d "
                       "order_probe=%d smart=%08X source=%08X",
                       ability, vt, validator, cargo_known, replenish_known,
                       replenish_core, probe_replenish_order, order,
                       source_unit);
                if (!cargo_known && validator == DT_FN_CAPACITY_ATTACK &&
                    out->cargo_class == WC3_DT_CARGO_CLASS_UNKNOWN) {
                    /* Trace the negative class; the policy never sees a
                     * Cargo answer because cargo_status stays NOT_APPLICABLE. */
                    out->cargo_class = WC3_DT_CARGO_CLASS_OTHER;
                }
                if (cargo_known &&
                    out->cargo_status == WC3_DT_ADAPTER_NOT_APPLICABLE) {
                    if (!hle_android_guest_ok(validator, 4u)) {
                        out->cargo_status = WC3_DT_ADAPTER_FAILED;
                        return 1;
                    }
                    if (!dt_cargo_is_unit_cargo(c, ability, vt)) {
                        /* Same validator, but this is corpse/enemy cargo.
                         * It cannot load the selected living unit. */
                        dt_log("cargo kind ability=%08X validator=%08X "
                               "unit_cargo=0 source=%08X",
                               ability, validator, source_unit);
                    } else {
                        uint32_t answer = UINT32_MAX;
                        Wc3DtCargoFacts facts;
                        if (!dt_capacity_query_run(c, ability, validator,
                                                   order, source_unit,
                                                   target_unit, &answer,
                                                   &facts)) {
                            out->cargo_status = WC3_DT_ADAPTER_FAILED;
                            return 1;
                        }
                        out->cargo_answer = answer;
                        out->cargo_facts = facts;
                        if (facts.queried) out->cargo_facts_present = 1;
                        out->cargo_status = WC3_DT_ADAPTER_OK;
                        out->cargo_class = WC3_DT_CARGO_CLASS_HOLD;
                        found = 1;
                    }
                } else if (replenish_known &&
                           out->replenish_status ==
                               WC3_DT_ADAPTER_NOT_APPLICABLE) {
                    /* The target's +0x260 query already ran this ability's
                     * +0x2FC wrapper.  Use that answer; do not call the
                     * wrapper again.  A failed unit query stays UNKNOWN. */
                    out->replenish_answer = out->unit_answer;
                    out->replenish_status =
                        out->unit_status == WC3_DT_ADAPTER_OK
                            ? WC3_DT_ADAPTER_OK
                            : WC3_DT_ADAPTER_FAILED;
                    dt_log("replenish adapter ability=%08X validator=%08X "
                           "unit_answer=%08X status=%d",
                           ability, validator, out->unit_answer,
                           (int)out->replenish_status);
                    found = 1;
                } else if (replenish_core && probe_replenish_order &&
                           out->replenish_status ==
                               WC3_DT_ADAPTER_NOT_APPLICABLE) {
                    /* The core validator is shared with Purge and the rest
                     * of the generic target-unit family.  Ask the ability's
                     * own target order before treating the raw-zero unit
                     * answer as a replenish execution.  The order getter is
                     * a pure id accessor; the validator/order issuer is not
                     * called again. */
                    uint32_t target_order = 0;
                    if (dt_guest_readable(vt, 0x30Cu)) {
                        const uint32_t order_fn = wc3_rd32g(vt + 0x308u);
                        if (order_fn &&
                            hle_android_guest_ok(order_fn, 4u))
                            target_order = dt_call_thiscall(
                                c, ability, order_fn, 0, NULL);
                    }
                    if (dt_replenish_target_order_known(target_order)) {
                        out->replenish_answer = out->unit_answer;
                        out->replenish_status =
                            out->unit_status == WC3_DT_ADAPTER_OK
                                ? WC3_DT_ADAPTER_OK
                                : WC3_DT_ADAPTER_FAILED;
                        dt_log("replenish order adapter ability=%08X "
                               "validator=%08X target_order=%08X "
                               "unit_answer=%08X status=%d",
                               ability, validator, target_order,
                               out->unit_answer,
                               (int)out->replenish_status);
                        found = 1;
                    } else {
                        dt_log("replenish order probe ability=%08X "
                               "validator=%08X target_order=%08X "
                               "accepted=0",
                               ability, validator, target_order);
                    }
                }
            }
        }
        ability = dt_call_thiscall(c, ability + 0x24u,
                                   DT_FN_ABILITY_ITER, 0, NULL);
    }
    return found;
}

/*
 * Fill one raw target snapshot.  Unit, descriptor, Cargo and Replenish answers
 * are kept in separate fields.  The function never merges an accepted
 * descriptor into the unit answer: descriptor is capability evidence, Cargo
 * and Replenish are named specific execution adapters, and only their
 * execution answers can lift LOW.  A generic unit 0 is never execution
 * proof; it only triggers the narrow core-Replenish order probe when the
 * named wrapper is absent.
 */
static int dt_native_target_snapshot(
    CPU *c, uint32_t target_unit, uint32_t source_unit, uint32_t player_id,
    uint32_t order, uint32_t selection_result,
    Wc3DtNativeTargetSnapshot *out)
{
    if (out) {
        memset(out, 0, sizeof *out);
        out->unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->descriptor_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->cargo_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->replenish_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
        out->unit_answer = UINT32_MAX;
        out->descriptor_answer = UINT32_MAX;
        out->cargo_answer = UINT32_MAX;
        out->replenish_answer = UINT32_MAX;
    }
    if (!c || !target_unit || !source_unit || !out) return 0;
    if (!dt_guest_readable(source_unit, 0x60u)) return 0;
    out->attempted = 1;

    /* Descriptor (+0x250): always capability evidence. */
    uint32_t source_desc = dt_scratch_alloc();
    if (!source_desc) {
        out->descriptor_status = WC3_DT_ADAPTER_FAILED;
    } else {
        (void)dt_call_thiscall(c, source_desc, DT_FN_SMART_DESC_BUILD_UNIT, 1,
                               &source_unit);
        const uint32_t desc_args[4] = { order, player_id, 0u, source_desc };
        uint32_t desc_answer = UINT32_MAX;
        uint32_t desc_flag = 0;
        const int desc_ok = dt_smart_query_run_object(
            c, target_unit, DT_FN_SMART_TARGET_DESC, desc_args, &desc_answer,
            &desc_flag);
        out->descriptor_status =
            desc_ok ? WC3_DT_ADAPTER_OK : WC3_DT_ADAPTER_FAILED;
        out->descriptor_answer = desc_answer;
        dt_log("target-descriptor query=%08X target=%08X source=%08X "
               "source_desc=%08X order=%08X player=%u selection_result=%08X "
               "answer=%08X flag=%u ok=%d",
               DT_FN_SMART_TARGET_DESC, target_unit, source_unit, source_desc,
               order, player_id, selection_result, desc_answer, desc_flag,
               desc_ok);
        dt_scratch_free(source_desc);
    }

    /* Unit-target (+0x260): generic execution evidence. */
    const uint32_t args[4] = { order, player_id, 0u, source_unit };
    uint32_t unit_answer = UINT32_MAX;
    uint32_t unit_flag = 0;
    const int unit_ok = dt_smart_query_run_object(
        c, target_unit, DT_FN_SMART_TARGET_UNIT, args, &unit_answer,
        &unit_flag);
    out->unit_status = unit_ok ? WC3_DT_ADAPTER_OK : WC3_DT_ADAPTER_FAILED;
    out->unit_answer = unit_answer;
    out->unit_flag = unit_flag;

    /* Cargo and Replenish (+0x2FC): specific execution evidence.
     * Applicability is the presence of the named validator, not a pair of
     * generic answers and not capacity_ok.  The optional core-Replenish
     * order probe runs only for the ambiguous raw-zero unit answer; the
     * wrapper path never needs it. */
    const int probe_replenish_order =
        out->unit_status == WC3_DT_ADAPTER_OK && out->unit_answer == 0u;
    (void)dt_native_target_specific_answers(
        c, target_unit, source_unit, order, probe_replenish_order, out);

    const Wc3DtCargoCapacityState cargo_capacity =
        wc3_dt_cargo_capacity_state(&out->cargo_facts);
    dt_log("target-native target=%08X source=%08X order=%08X player=%u "
           "selection_result=%08X unit_status=%d unit_answer=%08X "
           "unit_flag=%u descriptor_status=%d descriptor_answer=%08X "
           "cargo_status=%d cargo_answer=%08X cargo_raw=%08X "
           "cargo_slot_ret=%08X cargo_slot_out=%08X cargo_slot_queried=%d "
           "cargo_source_gate=%d/%08X cargo_capacity=%s "
           "replenish_probe=%d replenish_status=%d replenish_answer=%08X",
           target_unit, source_unit, order, player_id, selection_result,
           (int)out->unit_status, out->unit_answer, out->unit_flag,
           (int)out->descriptor_status, out->descriptor_answer,
           (int)out->cargo_status, out->cargo_answer,
           out->cargo_facts.raw, out->cargo_facts.slot_ret,
           out->cargo_facts.slot_out, out->cargo_facts.queried,
           out->cargo_facts.source_gate_known,
           out->cargo_facts.source_gate_answer,
           dt_cargo_capacity_name(cargo_capacity),
           probe_replenish_order, (int)out->replenish_status,
           out->replenish_answer);
    return 1;
}

/* Resolve one unit target into the single gesture decision.  The selection
 * side is authoritative for LOW/HIGH/FALLBACK; the target snapshot is asked
 * only for LOW.  The normal target verdict is owner-invariant and is not
 * selected by rawcode, class, vtable, ability list or owner.  The decision
 * records one ability-class fact for the narrow RALLY_TO_GOLD_MINE intent
 * below; that intent changes only the tap/long-tap layout, never priority or
 * target verdicts, and only after a native Town Hall + gold-mine proof.  The
 * snapshot owns the selection and primary, so this function never re-reads
 * the live selection. */
static Wc3DtDecision dt_smart_decide(
    CPU *c, const DtSelectionSnapshot *selection, uint32_t target_unit)
{
    const uint32_t selection_id = selection ? selection->selection : 0;
    if (!selection || !selection->nonempty || !selection->controlled ||
        !selection_id || !target_unit) {
        return wc3_dt_gesture_decision(
            0, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
            WC3_DT_FIELD_TARGET_UNIT);
    }

    DtSmartProbe probe;
    if (!dt_smart_probe_begin(c, target_unit, &probe)) {
        return wc3_dt_gesture_decision(
            1, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
            WC3_DT_FIELD_TARGET_UNIT);
    }

    DtSmartAnswer answer;
    const int ok = dt_native_smart_is_low(c, selection_id, &probe, &answer);

    Wc3DtNativeSelectionSnapshot selection_snapshot;
    memset(&selection_snapshot, 0, sizeof selection_snapshot);
    selection_snapshot.query_ok = ok;
    selection_snapshot.result = answer.result;
    selection_snapshot.flag = answer.flag;
    selection_snapshot.concrete_queried = answer.concrete_queried;
    selection_snapshot.concrete_ok = answer.concrete_ok;
    selection_snapshot.move = answer.move;
    selection_snapshot.rally = answer.rally;
    selection_snapshot.patrol = answer.patrol;

    /* The selection answer is final.  Target ownership, target health and
     * target class are not inputs to the HIGH/LOW verdict: a full-health
     * neutral gold mine and a damaged building can both resolve to the
     * native ability path 0/0.  The target snapshot is asked only for LOW. */
    const Wc3DtSelectionVerdict selection_verdict =
        wc3_dt_selection_verdict(&selection_snapshot);

    const int ambiguous_high =
        ok && wc3_dt_native_smart_is_ambiguous_high(answer.result,
                                                    answer.flag);

    Wc3DtNativeTargetSnapshot target;
    memset(&target, 0, sizeof target);
    target.unit_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    target.descriptor_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    target.cargo_status = WC3_DT_ADAPTER_NOT_APPLICABLE;
    target.unit_answer = UINT32_MAX;
    target.descriptor_answer = UINT32_MAX;
    target.cargo_answer = UINT32_MAX;

    /* The target query is asked only for LOW.  HIGH and FALLBACK are final
     * selection verdicts; a target rejection cannot demote an ability path
     * or a failed selection query. */
    if (selection_verdict == WC3_DT_SELECTION_LOW) {
        (void)dt_native_target_snapshot(
            c, target_unit, selection->primary, probe.player_id, probe.order,
            answer.result, &target);
    }
    const Wc3DtTargetVerdict target_verdict =
        target.attempted
            ? wc3_dt_target_verdict(answer.result, &target)
            : WC3_DT_TARGET_UNKNOWN;

    /* Native-fact exception: one controlled Town Hall plus a target in the
     * native CAbilityGoldMineBase family.  The source gate is checked first,
     * so ordinary selections and accepted target orders never pay either
     * object read.  Only the narrow rally shape reads the source TOWNHALL
     * bit, and only a Town Hall asks the game's ability classifier for the
     * gold-mine base class.  That query covers all five native mine variants
     * through the class registry; there is no per-vtable allowlist.  The
     * native rally answer must be the only accepted low order; move and
     * patrol are refused. */
    const int intent_target_fits =
        target_verdict == WC3_DT_TARGET_REFUSE ||
        target_verdict == WC3_DT_TARGET_UNKNOWN;
    const int rally_source_ok =
        intent_target_fits &&
        wc3_dt_rally_to_gold_mine_source_ok(
            selection->controlled, selection->count, selection_verdict,
            answer.concrete_queried, answer.concrete_ok, answer.move,
            answer.rally, answer.patrol);
    int source_townhall = 0;
    int target_gold_mine = 0;
    if (rally_source_ok) {
        source_townhall = dt_unit_is_townhall(selection->primary);
        if (source_townhall) {
            target_gold_mine = dt_unit_has_gold_mine(c, target_unit);
            dt_log("smart mine-class target=%08X base=%08X answer=%d",
                   target_unit, DT_CLASS_ABILITY_GOLD_MINE_BASE,
                   target_gold_mine);
        }
    }
    target.gold_mine = target_gold_mine;
    const Wc3DtGestureIntent intent = wc3_dt_rally_to_gold_mine_intent(
        rally_source_ok, source_townhall, target_gold_mine);
    const Wc3DtDecision decision = wc3_dt_gesture_decision_intent(
        1, selection_verdict, target_verdict, WC3_DT_FIELD_TARGET_UNIT,
        intent);
    const Wc3DtCargoCapacityState cargo_capacity =
        wc3_dt_cargo_capacity_state(&target.cargo_facts);

    if (target_gold_mine) {
        dt_log("smart rally-mine source=%08X townhall=%d target=%08X "
               "gold_mine=%d count=%u concrete=%d/%d move=%08X rally=%08X "
               "patrol=%08X intent=%s",
               selection->primary, source_townhall, target_unit,
               target_gold_mine, selection->count, answer.concrete_queried,
               answer.concrete_ok, answer.move, answer.rally, answer.patrol,
               dt_intent_name(intent));
    }
    dt_log("smart decision selection=%08X primary=%08X target=%08X "
           "query_ok=%d result=%08X flag=%u concrete_ok=%d low=%d "
           "ambiguous=%d selection_verdict=%d target_attempted=%d "
           "unit_status=%d unit_answer=%08X descriptor_status=%d "
           "descriptor_answer=%08X cargo_status=%d cargo_answer=%08X "
           "cargo_raw=%08X cargo_slot_ret=%08X cargo_slot_out=%08X "
           "cargo_slot_queried=%d cargo_source_gate=%d/%08X "
           "cargo_capacity=%s target_verdict=%d priority=%s reason=%s "
           "intent=%s tap=%d long=%d",
           selection_id, selection->primary, target_unit, ok, answer.result,
           answer.flag, answer.concrete_ok, answer.low, ambiguous_high,
           (int)selection_verdict, target.attempted,
           (int)target.unit_status, target.unit_answer,
           (int)target.descriptor_status, target.descriptor_answer,
           (int)target.cargo_status, target.cargo_answer,
           target.cargo_facts.raw, target.cargo_facts.slot_ret,
           target.cargo_facts.slot_out, target.cargo_facts.queried,
           target.cargo_facts.source_gate_known,
           target.cargo_facts.source_gate_answer,
           dt_cargo_capacity_name(cargo_capacity),
           (int)target_verdict, dt_priority_name(decision.priority),
           dt_reason_name(decision.reason), dt_intent_name(intent),
           (int)decision.tap_action, (int)decision.long_action);
    dt_smart_probe_end(&probe);
    return decision;
}

/* One left-pick target resolution for tap and both long-tap paths.  The
 * resolver owns the pick scratch and returns a reference-counted CUnit in
 * `unit`; the caller releases it after the action.  Terrain, non-unit
 * objects and no-hit are distinct only for the pure gesture policy. */
DtPickAtStatus dt_resolve_target_at(
    CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
    uint32_t width, uint32_t height, const char *label,
    DtTargetResolution *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!c || !ctx || !ev || !out) return DT_PICK_AT_NO_POINT;
    const char *tag = label ? label : "target";

    DtPickAt at;
    const DtPickAtStatus status =
        dt_pick_at_prepare(c, ev, width, height, &at);
    if (status != DT_PICK_AT_OK) {
        dt_log("%s %s", tag,
               status == DT_PICK_AT_NO_SCRATCH ? "no-scratch" : "no-point");
        return status;
    }
    dt_log("%s point=%08X,%08X", tag, wc3_rd32g(at.point),
           wc3_rd32g(at.point + 4u));

    /* Always left pick.  Only a left-button pick returns a CUnit; a right
     * pick returns a CGhostImage and cannot feed the selection/order policy. */
    const int r = dt_pick_at_execute(c, ctx, &at, 1u);
    out->object = at.object;
    out->wx = at.wx;
    out->wy = at.wy;
    out->wz = at.wz;
    out->pick_result = r;
    dt_log("%s pickctx +00=%08X +04=%08X +08=%08X +0C=%08X +10=%08X "
           "+14=%08X +18=%08X +1C=%08X +20=%08X +24=%08X +28=%08X "
           "+2C=%08X",
           tag, wc3_rd32g(at.pick), wc3_rd32g(at.pick + 4u),
           wc3_rd32g(at.pick + 8u), wc3_rd32g(at.pick + 0x0Cu),
           wc3_rd32g(at.pick + 0x10u), wc3_rd32g(at.pick + 0x14u),
           wc3_rd32g(at.pick + 0x18u), wc3_rd32g(at.pick + 0x1Cu),
           wc3_rd32g(at.pick + 0x20u), wc3_rd32g(at.pick + 0x24u),
           wc3_rd32g(at.pick + 0x28u), wc3_rd32g(at.pick + 0x2Cu));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Do not probe pick+0x08: it is opaque to the handler and must never be
     * dereferenced through its vtable.  The 20:31 crash was a candidate
     * probe calling 0x6F1A2640 on an arbitrary pointer. */
    dt_probe_object(c, tag, out->object, at.scratch + DT_PROBE_OFFSET);
#endif
    dt_log("%s pick r=%d object=%08X world=%08X,%08X,%08X", tag, r,
           out->object, out->wx, out->wy, out->wz);

    if (r == WC3_DT_PICK_OBJECT) {
        const uint32_t unit = dt_validate_unit(c, out->object, at.unit_out);
        if (unit) {
            out->kind = DT_TARGET_UNIT;
            out->unit = unit;
            out->type = dt_unit_type_id(unit);
        } else {
            /* A decoration/item/destructible is not a selectable CUnit. */
            out->kind = DT_TARGET_NON_UNIT;
        }
    } else if (r == WC3_DT_PICK_TERRAIN) {
        out->kind = DT_TARGET_TERRAIN;
    }

    dt_log("%s target kind=%s object=%08X unit=%08X type=%08X r=%d",
           tag, dt_target_kind_name(out->kind), out->object, out->unit,
           out->type, r);
    dt_pick_at_free(&at);
    return DT_PICK_AT_OK;
}

/* One mapping from the resolver's target kind to the pure field-target enum.
 * The tap and long-tap executors must not grow their own copy of this switch. */
static Wc3DtFieldTarget dt_field_target_from_kind(DtTargetKind kind)
{
    switch (kind) {
    case DT_TARGET_UNIT:
        return WC3_DT_FIELD_TARGET_UNIT;
    case DT_TARGET_TERRAIN:
        return WC3_DT_FIELD_TARGET_TERRAIN;
    case DT_TARGET_NON_UNIT:
        return WC3_DT_FIELD_TARGET_OBJECT_INVALID;
    case DT_TARGET_NONE:
    default:
        return WC3_DT_FIELD_TARGET_NONE;
    }
}

/* The long-tap cache stores the resolver target in a release-safe form.  Keep
 * this mapping next to the resolver contract instead of repeating the switch
 * in the cache construction. */
static Wc3DtCachedTargetKind dt_cached_target_from_kind(DtTargetKind kind)
{
    switch (kind) {
    case DT_TARGET_UNIT:
        return WC3_DT_CACHED_UNIT;
    case DT_TARGET_TERRAIN:
        return WC3_DT_CACHED_TERRAIN;
    case DT_TARGET_NON_UNIT:
        return WC3_DT_CACHED_NONUNIT_POINT;
    case DT_TARGET_NONE:
    default:
        return WC3_DT_CACHED_NO_HIT;
    }
}

/* The resolver target is the only target source for both gestures.  The
 * plan/context owns the CUnit reference supplied here; the cached target
 * never takes a second reference. */
static void dt_cached_target_from_resolution(
    Wc3DtCachedTarget *out, const DtTargetResolution *target)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!target) {
        out->kind = WC3_DT_CACHED_NO_HIT;
        return;
    }
    out->kind = dt_cached_target_from_kind(target->kind);
    out->wx = target->wx;
    out->wy = target->wy;
    out->wz = target->wz;
    if (target->kind == DT_TARGET_UNIT) out->unit = target->unit;
}

/* Build the one executable plan.  The caller keeps ownership of a UNIT
 * reference and releases it after dt_execute_plan(). */
void dt_action_plan_from_resolution(
    Wc3DtActionPlan *plan, Wc3DtGestureAction action,
    const DtTargetResolution *target, float x, float y)
{
    if (!plan) return;
    memset(plan, 0, sizeof *plan);
    plan->action = action;
    plan->x = x;
    plan->y = y;
    dt_cached_target_from_resolution(&plan->target, target);
}

/* The resolver is the only place that validates a target.  This decision is
 * the only place that starts a selection-side smart query for a unit target;
 * terrain, non-unit objects and no-hit do not ask Axis B. */
Wc3DtDecision dt_decide_target(
    CPU *c, const DtSelectionSnapshot *selection,
    const DtTargetResolution *target)
{
    const Wc3DtFieldTarget kind =
        target ? dt_field_target_from_kind(target->kind)
               : WC3_DT_FIELD_TARGET_NONE;
    const int controlled =
        selection && selection->nonempty && selection->controlled;
    if (!target || target->kind != DT_TARGET_UNIT || !controlled) {
        return wc3_dt_gesture_decision(
            controlled, WC3_DT_SELECTION_FALLBACK, WC3_DT_TARGET_UNKNOWN,
            kind);
    }
    return dt_smart_decide(c, selection, target->unit);
}

/*
 * Resolve the live in-game UI for HUD hit tests without a guest call.  A
 * modal menu clears [ui+0x1AC]; in that state the grid, inventory and hero
 * bar are not valid recipients even if their frames are still visible
 * underneath.  Hit-testing a cell only needs this half of the context, so it
 * must not wait on player/selection resolution.
 */
int dt_live_ui_ready(uint32_t *ui_out)
{
    if (!ui_out) return 0;
    *ui_out = 0;

    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_INFO_BAR + 4u)) return 0;
    if (!wc3_rd32g(ui + DT_UI_WORLD_FRAME)) return 0;
    if (!wc3_rd32g(ui + DT_UI_CLICK_GATE)) return 0;
    if (!wc3_rd32g(ui + DT_UI_SELECT_MODE)) return 0;

    *ui_out = ui;
    return 1;
}

uint32_t dt_grid_target_mode(uint32_t ui)
{
    if (!ui || !dt_guest_readable(ui, DT_UI_TARGET_MODE + 4u)) return 0;
    const uint32_t target = wc3_rd32g(ui + DT_UI_TARGET_MODE);
    if (!target) return 0;
    return wc3_rd32g(ui + DT_UI_ACTIVE_MODE) == target ? target : 0;
}

int dt_grid_targeting(uint32_t ui)
{
    return dt_grid_target_mode(ui) != 0;
}

/* Apply a unit target to the live target mode.
 *
 * The native 0x50065 target handler (0x6F3BF055) reaches 0x6F3C39B0 with
 * (holder, [event+0x10], 0) after deriving the holder from the event frame.
 * Two independent reasons made the old synthetic-event path ineffective:
 *   - it put the CUnit at event+0xC, so the handler dereferenced
 *     [[unit+0x6C]+0x124]; a grid icon can have [unit+0x6C] == 8 and fault;
 *   - it left event+0x10 zero, which is the no-op mode of 0x6F3C39B0.
 * The grid button, portrait and inventory-derived holders are already live,
 * so pass the holder straight to the application function with mode 1.  The
 * 0x6F0549F0 check preserves the native holder validation that the old guard
 * provided. */
void dt_grid_target(CPU *c, uint32_t target_mode, uint32_t holder,
                    uint32_t unit)
{
    if (!c || !target_mode || !holder) return;
    if (!dt_guest_readable(holder, 0x60u)) return;
    if (!dt_call_thiscall(c, holder, DT_FN_HOLDER_ALIVE, 0, NULL)) {
        dt_trace("grid-target-skip", unit, holder);
        return;
    }

    const uint32_t args[3] = { holder, DT_TARGET_MODE_UNIT, 0u };
    (void)dt_call_thiscall(c, target_mode, DT_FN_APPLY_TARGET, 3, args);
    dt_trace("grid-target", unit, target_mode);
}

/* Returns the native 0x6F394680 result: 1 when an order was issued, 0 when
 * the native path rejected the selection or the point. */
static uint32_t dt_order_ground(CPU *c, const DtContext *ctx,
                                uint32_t wx_bits, uint32_t wy_bits)
{
    const uint32_t args[2] = { wx_bits, wy_bits };
    return dt_call_thiscall(c, ctx->mode, DT_FN_GROUND_ORDER, 2, args);
}

/*
 * The release already proved that the selection identity is unchanged.  The
 * point-order wrapper has no validation of its own, so re-check the live
 * primary immediately before issuing attack: a selection can become empty or
 * uncontrollable between the deadline and the release.  The owner rule is
 * the same playable-slot rule used by the gesture snapshot; target ownership
 * is not involved.
 */
static int dt_attack_selection_allowed(CPU *c, const DtContext *ctx,
                                       uint32_t *primary_out)
{
    if (!c || !ctx || !ctx->manager) return 0;
    const uint32_t selection = dt_selection(c, ctx);
    if (!selection || !dt_selection_nonempty(c, selection)) return 0;
    const uint32_t primary = dt_call_thiscall(
        c, selection, DT_FN_SELECTION_PRIMARY_UNIT, 0, NULL);
    DtUnitAuthority authority;
    if (!dt_unit_authority(c, primary, &authority)) return 0;
    if (!authority.can_order) return 0;
    if (primary_out) *primary_out = primary;
    return 1;
}

/*
 * Rebuild the native point-order flag word for the live selection.
 *
 * The call order mirrors L_6F39469B exactly: selection count, primary,
 * 0x6F0731A0(0), then the group predicates and 0x6F3B03C0(mode).  Flags are
 * behaviour modifiers, not a validity gate: a zero word still issues the
 * order, but a group point order without bit 3/bit 4 no longer behaves as one
 * group order.  The direct attack path must therefore carry the same word the
 * native ground path would compute for the same selection.
 */
static uint32_t dt_point_order_flags(CPU *c, const DtContext *ctx)
{
    uint32_t flags = 0u;
    uint32_t count = 0u;
    uint32_t primary = 0u;

    if (ctx->manager) {
        const uint32_t selection = dt_selection(c, ctx);
        if (selection && dt_selection_nonempty(c, selection)) {
            count = dt_call_thiscall(c, selection, DT_FN_SELECTION_COUNT, 0,
                                     NULL);
            primary = dt_call_thiscall(c, selection,
                                       DT_FN_SELECTION_PRIMARY_UNIT, 0, NULL);
        }
    }

    if (dt_call_thiscall(c, 0u, DT_FN_SMART_PREP, 0, NULL) != 0u) {
        flags |= 0x1u;
    }

    if (primary && count > 1u) {
        const uint32_t one = 1u;
        const uint32_t special = dt_call_thiscall(
            c, primary, DT_FN_ORDER_PRIMARY_SPECIAL, 1, &one);
        if (special == 0u) {
            flags |= 0x8u;
            if (dt_call_thiscall(c, ctx->mode, DT_FN_ORDER_GROUP_MODE, 0,
                                 NULL) != 0u) {
                flags |= 0x10u;
            }
        }
    }

    if (dt_call_thiscall(c, ctx->mode, DT_FN_ORDER_MODE_FLAG, 0,
                         NULL) != 0u) {
        flags |= 0x4u;
    }

    dt_log("order attack flags=%08X count=%u primary=%08X mode=%08X",
           flags, count, primary, ctx->mode);
    return flags;
}

/*
 * Issue an attack order directly to the selected units at a world point.
 * This is the native point-order call used by the ground path and by the
 * target-mode point branch.  The wrapper does not return a meaningful
 * success flag; after the guards, dispatch is the result.
 */
static void dt_order_attack_point(CPU *c, const DtContext *ctx,
                                  uint32_t wx_bits, uint32_t wy_bits)
{
    const uint32_t flags = dt_point_order_flags(c, ctx);
    const uint32_t args[7] = {
        DT_ORDER_ATTACK, 0u, wx_bits, wy_bits, 0u, DT_POINT_TARGET, flags
    };
    (void)dt_call_thiscall(c, ctx->mode, DT_FN_POINT_ORDER, 7, args);
}

/* The point-order wrapper issues the order but does not draw the target-mode
 * marker.  The native point branch calls 0x6F380FD0 afterwards with the same
 * world point and order id.  Keep that feedback separate from the order so a
 * missing scratch allocation cannot suppress the attack itself. */
static void dt_order_attack_marker(CPU *c, const DtContext *ctx,
                                   uint32_t wx_bits, uint32_t wy_bits)
{
    if (!c || !ctx || !ctx->world) return;
    const uint32_t point = dt_scratch_alloc();
    if (!point) return;

    wc3_wr32g(point + 0u, wx_bits);
    wc3_wr32g(point + 4u, wy_bits);
    wc3_wr32g(point + 8u, 0u);

    const uint32_t args[2] = { point, DT_ORDER_ATTACK };
    (void)dt_call_thiscall(c, ctx->world, DT_FN_ORDER_MARKER, 2, args);
    dt_log("order-attack-marker world=%08X point=%08X order=%08X",
           ctx->world, point, DT_ORDER_ATTACK);
    dt_scratch_free(point);
}

/* The native target-mode point branch calls 0x6F690D70 on the primary CUnit
 * after the marker.  That is the units' acknowledgement response; without it
 * the attack order executes silently.  The caller passes the primary it just
 * validated, so feedback cannot drift to a different unit. */
static void dt_order_attack_feedback(CPU *c, uint32_t primary)
{
    if (!c || !primary) return;
    (void)dt_call_thiscall(c, primary, DT_FN_ORDER_FEEDBACK, 0, NULL);
    dt_log("order-attack-feedback primary=%08X", primary);
}


/*
 * Build the same click event OnSelect builds for a picked unit, then let the
 * native target handler validate the target and issue the smart order.  The
 * event lives only on our guest scratch and is never posted to a queue.
 *
 * A ghost target uses 0x1A0065 and 0x6F392FA0 (event+0x38 = raw ghost).  A
 * controllable target is a CUnit and uses 0x1A0064 and 0x6F394B90 (event+
 * 0x30 = raw CUnit); 0x6F394B90 dispatches by button and +0x28 == 4 is the
 * smart order.  Both handlers validate the raw pick object again and take
 * their own reference, exactly as the native click path does.  Our
 * reference, when the caller holds one for target inspection, only keeps
 * the raw object alive.
 *
 * Returns the native handler result.  This is not a selection verdict:
 * 0x6F394B90 can dispatch the load and still leave eax at 0.  The executor
 * treats the dispatched native event as the execution attempt.  A zero drops
 * the order and must not replay a native right-click, because that replay
 * would select the target instead.
 */
static uint32_t dt_order_unit(CPU *c, const DtContext *ctx, uint32_t scratch,
                              uint32_t object, uint32_t ghost,
                              uint32_t candidate,
                              uint32_t wx_bits, uint32_t wy_bits,
                              uint32_t wz_bits)
{
    const uint32_t event = scratch + DT_EVENT_OFFSET;
    memset(guest_host_ptr(event), 0, DT_EVENT_SIZE);

    if (ghost) {
        const uint32_t event_id = DT_EVENT_ID_GHOST;
        (void)dt_call_thiscall(c, event, DT_FN_GHOST_INIT, 1, &event_id);

        wc3_wr32g(event + 0x1Cu, wx_bits);
        wc3_wr32g(event + 0x20u, wy_bits);
        wc3_wr32g(event + 0x24u, wz_bits);
        wc3_wr32g(event + 0x28u, 4u);          /* right button: smart order */
        wc3_wr32g(event + 0x34u, candidate);
        wc3_wr32g(event + 0x38u, object);

        return dt_call_thiscall(c, ctx->mode, DT_FN_CLICK_DISPATCH, 1,
                                &event);
    }

    if (!object) return 0;

    /* Native sprite click layout for 0x1A0064: position at +0x1C..+0x24,
     * button at +0x28, candidate at +0x2C, picked CUnit at +0x30. */
    const uint32_t event_id = DT_EVENT_ID_UNIT;
    (void)dt_call_thiscall(c, event, DT_FN_UNIT_EVENT_INIT, 1, &event_id);

    wc3_wr32g(event + 0x1Cu, wx_bits);
    wc3_wr32g(event + 0x20u, wy_bits);
    wc3_wr32g(event + 0x24u, wz_bits);
    wc3_wr32g(event + 0x28u, 4u);              /* right button: smart order */
    wc3_wr32g(event + 0x2Cu, candidate);
    wc3_wr32g(event + 0x30u, object);

    return dt_call_thiscall(c, ctx->mode, DT_FN_UNIT_ORDER, 1, &event);
}

/*
 * A native right-click fallback is safe only while the contact still belongs
 * to the battlefield.  A pick or an order can cross a mode change, so the
 * fallback re-checks the live context instead of leaking a click into a menu,
 * a target/placement mode or a HUD panel.
 */
static int dt_world_point_allowed(CPU *c, const DtContext *ctx,
                                  float x, float y)
{
    if (!c || !ctx || !ctx->ui || !ctx->world) return 0;
    if (dt_paused(c)) return 0;
    if (dt_field_target_active(c, ctx)) return 0;
    if (!dt_field_contains(x, y)) return 0;
    if (dt_field_hud_contains(x, y)) return 0;
    return 1;
}

static int dt_world_click_allowed(CPU *c, const DtContext *ctx,
                                  const Wc3DirectTouchEvent *ev)
{
    return dt_world_point_allowed(c, ctx, ev->x, ev->y);
}

/* The plan executor owns the world-order guard.  Callers may still reject an
 * action early for a cheaper trace, but they must not be the only guard: a
 * mode change between decision and execution can invalidate the point. */
static int dt_plan_allowed(CPU *c, const DtContext *ctx,
                           const Wc3DtActionPlan *plan)
{
    if (!plan) return 0;
    if (plan->action != WC3_DT_ACTION_SMART_ORDER &&
        plan->action != WC3_DT_ACTION_ATTACK_MOVE)
        return 0;
    return dt_world_point_allowed(c, ctx, plan->x, plan->y);
}

/* One guarded native right-click fallback for every executor path.  The
 * live-context check is deliberately repeated after a pick or cache lookup:
 * a mode change can invalidate the click between decision and release. */
static int dt_native_right_fallback(CPU *c, const DtContext *ctx,
                                    const Wc3DirectTouchEvent *ev)
{
    if (!dt_world_click_allowed(c, ctx, ev)) return 0;
    dt_log("order fallback native pending=%d down=%d",
           g_native_release.right, hle_android_mouse_is_down(2));
    dt_native_right_click(ev->x, ev->y);
    return 1;
}

/*
 * A unit target has its own native order event.  The handler's eax is not a
 * selection request and not proof that the event was skipped: 0x6F394B90
 * can dispatch the load and leave eax at zero.  Zero therefore drops the
 * order; replaying a native right-click would turn SMART_ORDER into a
 * selection of the same target (an Orc Burrow).  Only a failed pick, which
 * never built a unit event, keeps the native right-click fallback.
 */
static DtOrderResult dt_unit_order_result(uint32_t accepted)
{
    return accepted ? DT_ORDER_UNIT : DT_ORDER_NONE;
}

/* The left pick decides the action.  For a terrain smart order it cannot see
 * a destructible/tree under the same point, so replay the old execution-time
 * right pick.  An object keeps the native right-click route; real terrain
 * keeps the ground smart order.  The plan's action is never re-decided. */
static DtOrderResult dt_execute_terrain_smart(
    CPU *c, const DtContext *ctx, const Wc3DtActionPlan *plan,
    const Wc3DirectTouchEvent *release, uint32_t width, uint32_t height)
{
    Wc3DirectTouchEvent at = *release;
    at.x = plan->x;
    at.y = plan->y;

    DtPickAt pick;
    const DtPickAtStatus status =
        dt_pick_at_prepare(c, &at, width, height, &pick);
    if (status != DT_PICK_AT_OK) {
        dt_log("order right-pick %s",
               status == DT_PICK_AT_NO_SCRATCH ? "no-scratch" : "no-point");
        return dt_order_ground(c, ctx, plan->target.wx, plan->target.wy)
                   ? DT_ORDER_GROUND
                   : DT_ORDER_NONE;
    }

    const int r = dt_pick_at_execute(c, ctx, &pick, 4u);
    dt_log("order right-pick r=%d object=%08X world=%08X,%08X,%08X", r,
           pick.object, pick.wx, pick.wy, pick.wz);

    DtOrderResult result;
    if (r == WC3_DT_PICK_OBJECT) {
        /* A tree/decoration is a pick object, not a terrain point.  Let the
         * native right click resolve the exact smart order (harvest). */
        result = dt_native_right_fallback(c, ctx, &at) ? DT_ORDER_FALLBACK
                                                       : DT_ORDER_NONE;
    } else if (r == WC3_DT_PICK_TERRAIN) {
        result = dt_order_ground(c, ctx, pick.wx, pick.wy) ? DT_ORDER_GROUND
                                                           : DT_ORDER_NONE;
    } else {
        /* A failed right pick keeps the current move behavior instead of
         * posting an empty native click. */
        result = dt_order_ground(c, ctx, plan->target.wx, plan->target.wy)
                     ? DT_ORDER_GROUND
                     : DT_ORDER_NONE;
    }

    dt_pick_at_free(&pick);
    return result;
}

/* The cached UNIT and GHOST legs share the same scratch/order/free lifecycle;
 * only the raw object and the ghost argument differ.  Keep that lifecycle in
 * one place so a new cached kind cannot forget to release the scratch. */
static DtOrderResult dt_cached_unit_order(
    CPU *c, const DtContext *ctx, const Wc3DtCachedTarget *target,
    uint32_t object, uint32_t ghost)
{
    const uint32_t scratch = dt_scratch_alloc();
    if (!scratch) return DT_ORDER_NONE;
    const uint32_t accepted = dt_order_unit(
        c, ctx, scratch, object, ghost, target->candidate,
        target->wx, target->wy, target->wz);
    dt_scratch_free(scratch);
    return dt_unit_order_result(accepted);
}

/*
 * Execute one resolved plan.  Both tap and long tap reach this function;
 * neither path picks or re-decides here.  The plan's UNIT/GHOST handle is
 * borrowed and remains owned by the caller.
 */
DtOrderResult dt_execute_plan(
    CPU *c, const DtContext *ctx, const Wc3DtActionPlan *plan,
    const Wc3DirectTouchEvent *release, uint32_t width, uint32_t height)
{
    if (!c || !ctx || !plan || !release) return DT_ORDER_NONE;

    Wc3DirectTouchEvent at = *release;
    at.x = plan->x;
    at.y = plan->y;
    const Wc3DtCachedTarget *target = &plan->target;

    switch (plan->action) {
    case WC3_DT_ACTION_SMART_ORDER:
        switch (target->kind) {
        case WC3_DT_CACHED_UNIT:
        case WC3_DT_CACHED_GHOST:
        case WC3_DT_CACHED_TERRAIN:
            if (!dt_plan_allowed(c, ctx, plan)) {
                dt_trace("order-guard-drop", dt_bits(plan->x),
                         dt_bits(plan->y));
                return DT_ORDER_NONE;
            }
            if (target->kind == WC3_DT_CACHED_UNIT)
                return dt_cached_unit_order(c, ctx, target, target->unit, 0u);
            if (target->kind == WC3_DT_CACHED_GHOST)
                return dt_cached_unit_order(c, ctx, target, target->ghost,
                                            target->ghost);
            return dt_execute_terrain_smart(c, ctx, plan, release,
                                            width, height);
        case WC3_DT_CACHED_NONUNIT_POINT:
        case WC3_DT_CACHED_NO_HIT:
            return dt_native_right_fallback(c, ctx, &at) ? DT_ORDER_FALLBACK
                                                         : DT_ORDER_NONE;
        case WC3_DT_CACHED_NONE:
        default:
            return DT_ORDER_NONE;
        }
    case WC3_DT_ACTION_ATTACK_MOVE:
        if (target->kind != WC3_DT_CACHED_TERRAIN &&
            target->kind != WC3_DT_CACHED_NO_HIT)
            return DT_ORDER_NONE;
        if (!dt_plan_allowed(c, ctx, plan)) {
            dt_trace("order-guard-drop", dt_bits(plan->x),
                     dt_bits(plan->y));
            return DT_ORDER_NONE;
        }
        uint32_t primary = 0;
        if (!dt_attack_selection_allowed(c, ctx, &primary)) {
            dt_trace("order-attack-selection-drop", dt_bits(plan->x),
                     dt_bits(plan->y));
            return DT_ORDER_NONE;
        }
        dt_log("order attack point order=%08X wx=%08X wy=%08X mode=%08X",
               DT_ORDER_ATTACK, target->wx, target->wy, ctx->mode);
        dt_order_attack_point(c, ctx, target->wx, target->wy);
        dt_order_attack_marker(c, ctx, target->wx, target->wy);
        dt_order_attack_feedback(c, primary);
        dt_trace("order-attack-marker", target->wx, target->wy);
        dt_trace("order-attack-feedback", target->wx, target->wy);
        dt_trace("order-attack-point", target->wx, target->wy);
        return DT_ORDER_ATTACK_MOVE;
    case WC3_DT_ACTION_NATIVE_RIGHT:
        return dt_native_right_fallback(c, ctx, &at) ? DT_ORDER_FALLBACK
                                                     : DT_ORDER_NONE;
    case WC3_DT_ACTION_NONE:
    default:
        return DT_ORDER_NONE;
    }
}

/* Tap keeps its native-left contract and rejects attack-move before any
 * execution.  Smart order and native right go through the shared plan
 * executor, which owns the world-order guard. */
static DtOrderResult dt_execute_tap_plan(
    CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
    const Wc3DtActionPlan *plan, uint32_t width, uint32_t height)
{
    if (!plan) return DT_ORDER_NONE;
    switch (plan->action) {
    case WC3_DT_ACTION_NATIVE_LEFT:
        dt_native_press_deferred(ev, 0);
        return DT_ORDER_SELECT;
    case WC3_DT_ACTION_ATTACK_MOVE:
        return DT_ORDER_NONE;
    case WC3_DT_ACTION_SMART_ORDER:
    case WC3_DT_ACTION_NATIVE_RIGHT:
        return dt_execute_plan(c, ctx, plan, ev, width, height);
    case WC3_DT_ACTION_NONE:
    default:
        return DT_ORDER_NONE;
    }
}

static void dt_tap(CPU *c, const DtContext *ctx, const Wc3DirectTouchEvent *ev,
                   uint32_t width, uint32_t height)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (g_map_contacts > 0 && g_map_contacts <= DT_MAP_AUDIT_CONTACTS) {
        dt_log("map-tap#%u enter ptr=%u n=%.4f,%.4f",
               g_map_contacts, ev->pointer_id, ev->x, ev->y);
    }
#endif
    dt_log("tap enter ptr=%u n=%.4f,%.4f", ev->pointer_id, ev->x, ev->y);
    if (dt_paused(c)) {
        dt_trace("tap-paused", 0, 0);
        dt_log("tap paused");
        return;
    }

    dt_trace_selection(c, ctx, "tap-pre");
    DtSelectionSnapshot selection;
    const int have_selection = dt_selection_snapshot(c, ctx, &selection);
    dt_trace_selection(c, ctx, "tap-post");
    const int controlled = have_selection && selection.controlled;

    DtTargetResolution target;
    const DtPickAtStatus pick_status = dt_resolve_target_at(
        c, ctx, ev, width, height, "tap", &target);
    if (pick_status != DT_PICK_AT_OK) return;
    const int r = target.pick_result;
    const uint32_t object = target.object;
    dt_log("tap pick r=%d object=%08X world=%08X,%08X,%08X controlled=%d",
           r, object, target.wx, target.wy, target.wz, controlled);

    const Wc3DtFieldTarget field_target =
        dt_field_target_from_kind(target.kind);

    const Wc3DtDecision decision = dt_decide_target(
        c, have_selection ? &selection : NULL, &target);
    const Wc3DtGestureAction action = decision.tap_action;
    dt_log("tap target object=%08X unit=%08X is_unit=%d target_type=%08X "
           "controlled=%d field_target=%d priority=%s reason=%s action=%d",
           object, target.unit, target.kind == DT_TARGET_UNIT, target.type,
           controlled, (int)field_target,
           dt_priority_name(decision.priority),
           dt_reason_name(decision.reason), (int)action);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (g_map_contacts > 0 && g_map_contacts <= DT_MAP_AUDIT_CONTACTS) {
        dt_log("map-tap#%u pick object=%08X unit=%08X type=%08X "
               "action=%d controlled=%d priority=%s reason=%s",
               g_map_contacts, object, target.unit, target.type,
               (int)action, controlled, dt_priority_name(decision.priority),
               dt_reason_name(decision.reason));
    }
#endif

    /* The left-pick target is also the execution target.  Build the plan once
     * and let the shared executor issue it; the old path right-picked a second
     * time here, which could resolve a different target after the decision. */
    Wc3DtActionPlan plan;
    dt_action_plan_from_resolution(&plan, action, &target, ev->x, ev->y);
    const DtOrderResult order =
        dt_execute_tap_plan(c, ctx, ev, &plan, width, height);
    dt_log("tap action result=%d", order);

    switch (action) {
    case WC3_DT_ACTION_NATIVE_LEFT:
        /* The game's own left click is the exact select route.  It also
         * selects a controllable target while another controlled selection
         * is live, which is the behavior this path exists for.  A field tap
         * is touch-originated, not a modal placement replay: arm it through
         * the idle gateway so the guest refreshes its hot control after the
         * move before DOWN is hit-tested. */
        dt_trace("tap-select-unit-native", target.unit, 0);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_map_audit_arm(target.unit);
#endif
        break;
    case WC3_DT_ACTION_SMART_ORDER:
        if (field_target == WC3_DT_FIELD_TARGET_TERRAIN) {
            dt_trace(order == DT_ORDER_GROUND ? "tap-order-ground"
                                              : "tap-order-ground-native",
                     target.wx, target.wy);
        } else if (order == DT_ORDER_UNIT) {
            dt_trace("tap-order-unit", target.unit, object);
        } else if (order == DT_ORDER_NONE) {
            /* The native unit handler ran but left eax at zero.  There is
             * no right-click replay; the order is dropped. */
            dt_trace("tap-order-unit-dropped", target.unit, object);
        } else {
            dt_trace("tap-order-native", target.unit, object);
        }
        break;
    case WC3_DT_ACTION_NATIVE_RIGHT:
        dt_trace(order == DT_ORDER_FALLBACK ? "tap-order-native"
                                            : "tap-order-native-dropped",
                 0, 0);
        break;
    case WC3_DT_ACTION_ATTACK_MOVE:
        /* Tap policy never selects attack-move.  Keep a trace marker rather
         * than silently changing the selection on a contract violation. */
        dt_trace("tap-action-contract", (uint32_t)action, target.unit);
        break;
    case WC3_DT_ACTION_NONE:
    default:
        break;
    }

    if (target.unit) dt_release_object(c, target.unit);
    dt_log("tap done");
}

static int dt_is_native_pointer(uint32_t kind)
{
    return kind == WC3_DIRECT_TOUCH_POINTER_DOWN ||
           kind == WC3_DIRECT_TOUCH_POINTER_MOVE ||
           kind == WC3_DIRECT_TOUCH_POINTER_UP ||
           kind == WC3_DIRECT_TOUCH_POINTER_CANCEL;
}

static void dt_native_release(void)
{
    dt_beacon_cancel();
    /* A context change or surface cancel supersedes a late-resolved click:
     * the armed DOWN is cancelled below, and the matching UP must not be
     * posted into the new UI. */
    g_native_up_pending = 0;
    g_native_up_wait = 0;
    g_native_up_modal = 0;
    /* The minimap follow owns no native button, so only the shared native
     * press below needs a matching release.  Drop the follow state and its
     * pending camera update before the new context can consume either. */
    dt_minimap_native_reset();
    const int pressed = g_native_down;
    const int pending_cancelled = hle_android_mouse_cancel_pending_down();
    if (!pressed) return;
    if (pending_cancelled) {
        /* The press never reached the guest, so a lone UP could click the
         * control under the cancelled gesture.  Drop the direct-touch press
         * state without posting it. */
        dt_native_cancel_done();
        return;
    }
    /* The logical bit may already be clear (overlay release_all, surface
     * stop, duplicate cancel).  The guest may still own a native drag, so
     * post the matching UP unconditionally. */
    dt_native_end();
}

/* A deferred field click is valid only while the UI, world and select-mode
 * words it was queued against still exist.  Returning to the main menu or
 * tearing the map down destroys them; waiting through LEGACY/NATIVE is only
 * for a load/fade-in that keeps the same context.  This is the deterministic
 * replacement for the old 1000 ms timeout. */
static int dt_field_load_context_alive(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
    if (!ui || !dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) return 0;
    if (!wc3_rd32g(ui + DT_UI_WORLD_FRAME)) return 0;
    if (!wc3_rd32g(ui + DT_UI_SELECT_MODE)) return 0;
    return 1;
}

/*
 * A field press during the map load/fade-in would be posted as a native click
 * before the game is ready; the guest drops it and the user's first tap is
 * lost.  Hold the press and replay a tap when the exact service route becomes
 * FIELD.  The world and select mode must be present and select must be the
 * active mode, so a menu, a field drag or a command target mode is never
 * deferred.  A drag is not a tap: once the finger leaves the slop, the native
 * press starts and follows it.
 */
static int dt_field_click_should_defer(float x, float y)
{
    const int inside_field = dt_field_contains(x, y);
    int ui_present = 0;
    int world_present = 0;
    int select_present = 0;
    int select_active = 0;
    uint32_t click_gate = 0;
    if (dt_guest_readable(DT_UI_GLOBAL, 4u)) {
        const uint32_t ui = wc3_rd32g(DT_UI_GLOBAL);
        if (ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) {
            ui_present = 1;
            world_present = wc3_rd32g(ui + DT_UI_WORLD_FRAME) != 0;
            const uint32_t select = wc3_rd32g(ui + DT_UI_SELECT_MODE);
            select_present = select != 0;
            select_active =
                select && wc3_rd32g(ui + DT_UI_ACTIVE_MODE) == select;
            click_gate = wc3_rd32g(ui + DT_UI_CLICK_GATE);
        }
    }
    return wc3_dt_field_click_defer(inside_field, ui_present, world_present,
                                    select_present, select_active,
                                    (int)click_gate, g_service_field_ready);
}

/* Any live non-select input mode over the battlefield owns the click as a
 * target/transient resolution.  `CGameUI+0x220` is one observed example; it
 * is not CGameUI+0x210, so the old grid-only predicate missed it.  The caller
 * suppresses the native DOWN, follows the cursor with moves, and posts the
 * native click pair on release.  A fresh tap reads the live active/select
 * words without requiring the click gate; target mode may close it.  The
 * pause predicate keeps a stale target mode under the pause menu out. */
static int dt_field_target_tap_ready(CPU *c, float x, float y,
                                     int pause_menu)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    /* A fresh world tap has a CPU and may use the gate-free target context.
     * The field-drag forwarding path passes NULL; it already owns the native
     * button, so only the strict semantic context applies there. */
    if (!(c ? dt_target_context(&ctx) : dt_context(&ctx))) return 0;
    if (!dt_field_contains(x, y)) return 0;
    if (!dt_target_mode_live(ctx.ui)) return 0;
    /* An open pause menu leaves a stale target mode.  That click belongs to
     * the menu and must take the gateway.  A paused game is not a reason to
     * drop a native target confirmation: dt_tap() already drops semantic
     * orders while paused, and drag-from-icon does not check dt_paused(). */
    return !pause_menu;
}

/* Returns 1 when the event belongs to the deferred field tap. */
static int dt_native_defer_pointer(CPU *c, const Wc3DirectTouchEvent *ev)
{
    /* The pause menu is a native menu, exactly like the main menu.  The
     * battlefield rectangle is still live underneath it, so without this
     * guard every pause press would be held as a field/target tap.  The
     * pause path in dt_dispatch() resolves pointer phases directly, so a
     * held DOWN would never reach the field resolver and the release would
     * be dropped: no button click at all.  Never enter the field tap
     * deferral while CEscMenu is open; dt_native_pointer() posts the same
     * DOWN/MOVE/UP phases it posts for the main menu. */
    if (!wc3_dt_native_deferral_allowed(g_pause_menu_active)) return 0;
    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
        /* The previous tap's UP may still be queued while the logical button
         * is already released.  It is not a held press and must not mask the
         * first field tap after a command-card or menu click: those clicks
         * set g_native_release.left, and the old check turned the next field tap
         * into a native click that the closed gate dropped. */
        if (g_native_release.left && !hle_android_mouse_is_down(0)) {
            g_native_release.left = 0;
        }
        if (g_field_defer_active) {
            /* A second press while the first is held: drop the held gesture
             * and release any native press it started. */
            if (g_field_defer_down_posted) dt_native_abort();
            dt_field_defer_reset();
        }
        if (g_field_click_pending) {
            /* A new gesture supersedes the load-time replay or a deferred
             * target/placement confirmation. */
            dt_trace("field-click-cancel", dt_bits(ev->x), dt_bits(ev->y));
            g_field_click_pending = 0;
        }
        /* A raw field press on the live FIELD route is a tap candidate.  It
         * is recognized on release, so the native DOWN is not posted until a
         * drag proves it is not a tap.  This is the same immediate tap path
         * used for a semantic FIELD event; it does not depend on a preceding
         * panel gesture. */
        float ml = 0.0f;
        float mt = 0.0f;
        float mr = 0.0f;
        float mb = 0.0f;
        /* The minimap owns the whole visible panel, including the strip that
         * overlaps the bottom of the field rectangle.  Using the +0xB4 map
         * frame here let that strip become a deferred field tap as well as a
         * minimap drag.  The published input rect is the authoritative gate:
         * if it claims the point, no field defer may start. */
        const int on_minimap =
            wc3_hle_direct_touch_minimap_input_rect(&ml, &mt, &mr, &mb) &&
            wc3_dt_minimap_input_contains(ev->x, ev->y, ml, mt, mr, mb);
        /* A published HUD rectangle owns its point even when it lies inside
         * the battlefield rectangle.  The idle-worker icon and, on short
         * surfaces, the lower hero slots are exactly that case.  Command,
         * inventory and grid consume their contact in their guest handlers;
         * the hero handler consumes target-mode presses.  The idle-worker
         * icon has no guest handler, so without this check its NATIVE press
         * is held and replayed as a semantic world tap at the icon. */
        const int on_hud = dt_field_hud_contains(ev->x, ev->y);
        const int inside_field =
            !on_minimap &&
            wc3_dt_field_defer_allowed(dt_field_contains(ev->x, ev->y),
                                       on_hud);
        const int load_defer =
            inside_field && !g_native_release.left &&
            !hle_android_mouse_is_down(0) &&
            dt_field_click_should_defer(ev->x, ev->y);
        const int live_defer =
            !load_defer && g_service_field_ready && inside_field;
        const int target_defer =
            !load_defer && !live_defer && inside_field &&
            dt_field_target_tap_ready(c, ev->x, ev->y,
                                      g_pause_menu_active);
        const int late_defer =
            !load_defer && !live_defer && !target_defer && inside_field &&
            dt_ui_present(NULL);
        if (!g_native_down &&
            (live_defer || target_defer || late_defer || load_defer)) {
            g_field_defer_active = 1;
            g_field_defer_pointer = ev->pointer_id;
            g_field_defer_x = ev->x;
            g_field_defer_y = ev->y;
            g_field_defer_slop_px = wc3_dt_dp_to_px(
                WC3_DT_FIELD_GESTURE_DP, wc3_direct_touch_density_milli());
            g_field_defer_width = g_service_surface_width;
            g_field_defer_height = g_service_surface_height;
            g_field_defer_moved = 0;
            g_field_defer_down_posted = 0;
            g_field_defer_kind =
                load_defer ? WC3_DT_FIELD_DEFER_LOAD :
                live_defer ? WC3_DT_FIELD_DEFER_LIVE :
                target_defer ? WC3_DT_FIELD_DEFER_TARGET :
                late_defer ? WC3_DT_FIELD_DEFER_LATE
                           : WC3_DT_FIELD_DEFER_NONE;
            if (g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET) {
                /* Move the target cursor without pressing the button. */
                hle_android_mouse_move(ev->x, ev->y);
            }
            dt_trace(g_field_defer_defer_trace[g_field_defer_kind],
                     dt_bits(ev->x), dt_bits(ev->y));
            return 1;
        }
        return 0;
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        if (!g_field_defer_active || ev->pointer_id != g_field_defer_pointer)
            return 0;
        if (g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET) {
            /* Follow the target cursor without pressing the button. */
            hle_android_mouse_move(ev->x, ev->y);
        }
        if (!g_field_defer_moved) {
            if (wc3_dt_past_slop_px(g_field_defer_x, g_field_defer_y,
                                    ev->x, ev->y, g_field_defer_width,
                                    g_field_defer_height,
                                    g_field_defer_slop_px)) {
                g_field_defer_moved = 1;
                if (g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET) {
                    /* Target/placement owns the release, not the press.
                     * Follow the cursor and confirm once on UP; a native
                     * DOWN here would turn the gesture into a drag that the
                     * target mode may cancel instead of confirm. */
                    dt_trace("field-target-drag", dt_bits(ev->x),
                             dt_bits(ev->y));
                } else {
                    /* The press is a drag, not a tap: start the native press
                     * at the original point and follow the finger. */
                    dt_native_begin(g_field_defer_x, g_field_defer_y);
                    g_field_defer_down_posted = 1;
                    dt_trace(g_field_defer_drag_trace[g_field_defer_kind],
                             dt_bits(ev->x), dt_bits(ev->y));
                }
            }
        }
        if (g_field_defer_moved &&
            g_field_defer_kind != WC3_DT_FIELD_DEFER_TARGET) {
            hle_android_mouse_move(ev->x, ev->y);
        }
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_UP:
        if (!g_field_defer_active || ev->pointer_id != g_field_defer_pointer)
            return 0;
        if (!g_field_defer_moved) {
            /* The matching UP is resolved by dt_dispatch() before this
             * native path, so a no-move candidate reaching here belongs to
             * another pointer or a superseded gesture.  Drop it; there is no
             * native press to release and it must not be queued for a later
             * world tap. */
            dt_trace(g_field_defer_up_miss_trace[g_field_defer_kind],
                     ev->pointer_id, 0);
        } else if (g_field_defer_down_posted) {
            /* The DOWN may still be armed.  Publish it before the UP,
             * exactly like the normal native release path; otherwise the
             * queue would deliver the UP first and leave the armed DOWN to
             * press a button afterwards.  Flush only our press: a second
             * finger may have replaced it with a camera sequence. */
            hle_android_mouse_move(ev->x, ev->y);
            if (hle_android_mouse_press_pending()) {
                hle_android_mouse_flush_pending_down();
            }
            dt_native_end();
            dt_trace("field-click-drag-up", dt_bits(ev->x), dt_bits(ev->y));
        }
        dt_field_defer_reset();
        return 1;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        if (!g_field_defer_active || ev->pointer_id != g_field_defer_pointer)
            return 0;
        if (g_field_defer_down_posted) dt_native_abort();
        dt_trace("field-click-cancel", ev->pointer_id, 0);
        dt_field_defer_reset();
        return 1;
    default:
        return 0;
    }
}

/*
 * Native UI input.  The event coordinates are surface-normalised, exactly
 * what hle_android_mouse_move expects.  Posting WM_MOUSEMOVE/WM_LBUTTONDOWN/
 * WM_LBUTTONUP is the same path a real mouse uses; it does not touch the
 * overlay touch engine.  The guest window procedure then runs the minimap,
 * command card, portrait, resource bar and targeting/placement handlers with
 * their native semantics.
 */
/* Every native pointer phase goes through the same gateway.  There is no
 * menu/HUD-only defer flag: the Native Input Gateway publishes all presses at
 * the idle boundary, so a new gesture cannot introduce a synchronous press
 * path by choosing a different wrapper. */
void dt_native_pointer(CPU *c, const Wc3DirectTouchEvent *ev)
{
    /* A late-resolved click owns the button until its deferred UP is posted.
     * The original contact is already consumed, so any further pointer event
     * is a new gesture; letting it through would either post a second DOWN or
     * release the deferred press before its DOWN.  A cancel still aborts the
     * whole sequence. */
    if (g_native_up_pending) {
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL) {
            dt_native_release();
            dt_trace("native-cancel", ev->pointer_id, 0);
        } else {
            dt_trace("native-up-pending-busy", ev->kind, ev->pointer_id);
        }
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    {
        static uint32_t move_count;
        if (ev->kind != WC3_DIRECT_TOUCH_POINTER_MOVE ||
            (move_count++ & 7u) == 0u) {
            dt_log("native-ptr kind=%s ptr=%u n=%.4f,%.4f down=%d "
                   "up_pending=%d hw_down=%d",
                   dt_kind_name(ev->kind), ev->pointer_id, ev->x, ev->y,
                   g_native_down, g_native_release.left,
                   hle_android_mouse_is_down(0));
        }
    }
#endif
    if (dt_native_defer_pointer(c, ev)) return;
    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
        if (g_native_release.left && !hle_android_mouse_is_down(0)) {
            /* The queued release has been dispatched; a normal DOWN will do. */
            g_native_release.left = 0;
        }
        if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_HARDWARE)) {
            /* The overlay engine already owns the left button, or a previous
             * native press has not been released yet.  Do not post a second
             * DOWN: the matching UP would then cancel the other owner. */
            dt_trace("native-down-busy", ev->pointer_id, 0);
            break;
        }
        /* One universal press path: the HLE posts the move and, when the
         * barrier is armed, holds this DOWN behind the idle hover pass.
         * No extra release is posted at the new position: the menu would
         * consume it before this DOWN. */
        dt_native_begin(ev->x, ev->y);
        dt_trace("native-down", dt_bits(ev->x), dt_bits(ev->y));
        break;
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
        hle_android_mouse_move(ev->x, ev->y);
        break;
    case WC3_DIRECT_TOUCH_POINTER_UP:
        hle_android_mouse_move(ev->x, ev->y);
        /* The idle pass normally releases the press.  If the release arrived
         * first, post it now for both the menu and the universal press slot;
         * otherwise this UP would sit ahead of its DOWN in the queue. */
        hle_android_mouse_flush_pending_down();
        if (g_native_down) {
            /* Force the UP: another release path may have cleared the
             * logical bit while the guest still owns the native press. */
            dt_native_end();
        }
        dt_trace("native-up", dt_bits(ev->x), dt_bits(ev->y));
        break;
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        dt_native_release();
        dt_trace("native-cancel", ev->pointer_id, 0);
        break;
    default:
        break;
    }
}

/*
 * Beacon button gesture.  The signal button and the armed minimap press are
 * claimed here before any native mouse button is posted, so pressing the
 * button or placing the beacon never starts a camera drag or a native click.
 *
 *   DOWN on the signal button          -> start a button-origin drag;
 *   DOWN on the minimap while armed    -> start an armed placement;
 *   MOVE                               -> consume, remember whether it moved;
 *   UP on the minimap                  -> place at the release point;
 *   UP on the portrait                 -> place on the displayed unit;
 *   UP in the field                    -> pick and place at the release point;
 *   UP on the button without movement  -> arm the next minimap press;
 *   UP anywhere else after movement    -> cancel.
 *
 * A button-origin drag is resolved from its DOWN and UP points, not only from
 * the MOVE phases that happened to reach the service: a hold dragged onto the
 * minimap or into the world always drops the beacon where the finger lifted.
 *
 * A press anywhere else disarms the one-shot mode and is handled normally.
 */
static int dt_beacon_pointer(CPU *c, const DtContext *ctx,
                             const Wc3DirectTouchEvent *ev,
                             uint32_t width, uint32_t height)
{
    if (!ev) return 0;

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_DOWN) {
        if (g_beacon.active) {
            /* Native HUD gestures are single-pointer; a second press must not
             * start a second beacon or leak a native click. */
            return 1;
        }

        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        const int have_button =
            dt_beacon_signal_rect(width, height, &left, &top, &right,
                                  &bottom);
        const int on_button =
            have_button &&
            wc3_dt_rect_contains_inclusive(ev->x, ev->y, left, top, right,
                                           bottom);
        dt_log("beacon-down ptr=%u n=%.4f,%.4f active=%d armed=%d "
               "have_button=%d button=%.4f,%.4f..%.4f,%.4f on_button=%d",
               ev->pointer_id, ev->x, ev->y, g_beacon.active, g_beacon.armed,
               have_button, left, top, right, bottom, on_button);
        if (on_button) {
            g_beacon.armed = 0;
            g_beacon.active = 1;
            g_beacon.pointer = ev->pointer_id;
            g_beacon.down_x = ev->x;
            g_beacon.down_y = ev->y;
            g_beacon.slop_px = wc3_dt_dp_to_px(
                WC3_DT_FIELD_GESTURE_DP, wc3_direct_touch_density_milli());
            g_beacon.moved = 0;
            g_beacon.from_button = 1;
            dt_trace("beacon-button-down", dt_bits(ev->x), dt_bits(ev->y));
            return 1;
        }

        if (g_beacon.armed) {
            float ml = 0.0f;
            float mt = 0.0f;
            float mr = 0.0f;
            float mb = 0.0f;
            const int have_minimap =
                wc3_hle_direct_touch_minimap_input_rect(&ml, &mt, &mr, &mb);
            const int on_minimap =
                have_minimap &&
                wc3_dt_rect_contains_inclusive(ev->x, ev->y, ml, mt, mr,
                                               mb);
            dt_log("beacon-armed-down ptr=%u n=%.4f,%.4f have_minimap=%d "
                   "input=%.4f,%.4f..%.4f,%.4f on_minimap=%d",
                   ev->pointer_id, ev->x, ev->y, have_minimap,
                   ml, mt, mr, mb, on_minimap);
            if (on_minimap) {
                g_beacon.active = 1;
                g_beacon.pointer = ev->pointer_id;
                g_beacon.down_x = ev->x;
                g_beacon.down_y = ev->y;
                g_beacon.slop_px = wc3_dt_dp_to_px(
                    WC3_DT_FIELD_GESTURE_DP,
                    wc3_direct_touch_density_milli());
                g_beacon.moved = 0;
                g_beacon.from_button = 0;
                dt_trace("beacon-armed-down", dt_bits(ev->x),
                         dt_bits(ev->y));
                return 1;
            }
            /* One-shot: a press outside the minimap cancels the armed mode
             * and is handled by the normal route. */
            g_beacon.armed = 0;
            dt_trace("beacon-disarm", dt_bits(ev->x), dt_bits(ev->y));
        }
        return 0;
    }

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_CANCEL) {
        if (!g_beacon.active && !g_beacon.armed) return 0;
        const int owned = g_beacon.active;
        dt_beacon_cancel();
        dt_trace("beacon-cancel", ev->pointer_id, 0);
        return owned ? 1 : 0;
    }

    if (!g_beacon.active || ev->pointer_id != g_beacon.pointer) return 0;

    if (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE) {
        if (!g_beacon.moved &&
            wc3_dt_past_slop_px(g_beacon.down_x, g_beacon.down_y, ev->x,
                                ev->y, width, height, g_beacon.slop_px)) {
            g_beacon.moved = 1;
        }
        return 1;
    }

    if (ev->kind != WC3_DIRECT_TOUCH_POINTER_UP) return 0;

    float ml = 0.0f;
    float mt = 0.0f;
    float mr = 0.0f;
    float mb = 0.0f;
    const int inside_minimap =
        wc3_hle_direct_touch_minimap_input_rect(&ml, &mt, &mr, &mb) &&
        wc3_dt_rect_contains_inclusive(ev->x, ev->y, ml, mt, mr, mb);
    float bl = 0.0f;
    float bt = 0.0f;
    float br = 0.0f;
    float bb = 0.0f;
    const int inside_button =
        dt_beacon_signal_rect(width, height, &bl, &bt, &br, &bb) &&
        wc3_dt_rect_contains_inclusive(ev->x, ev->y, bl, bt, br, bb);
    float pl = 0.0f;
    float pt = 0.0f;
    float pr = 0.0f;
    float pb = 0.0f;
    const int have_portrait =
        wc3_hle_direct_touch_portrait_rect(&pl, &pt, &pr, &pb);
    const int inside_portrait =
        have_portrait &&
        wc3_dt_rect_contains_inclusive(ev->x, ev->y, pl, pt, pr, pb);
    const int inside_field = dt_field_contains(ev->x, ev->y);
    /* Resolve from the press/release endpoints.  The service may defer or
     * coalesce MOVE phases, so `g_beacon.moved` alone cannot prove that a
     * hold on the button was dragged onto the map. */
    const Wc3DtBeaconRelease release = wc3_dt_beacon_release_from_points(
        inside_button, inside_minimap, inside_portrait, inside_field,
        g_beacon.down_x, g_beacon.down_y, ev->x, ev->y,
        width, height, g_beacon.slop_px);
    dt_log("beacon-up ptr=%u n=%.4f,%.4f moved=%d from_button=%d button=%d"
           "(%.4f,%.4f..%.4f,%.4f) minimap=%d(%.4f,%.4f..%.4f,%.4f) "
           "portrait=%d(%.4f,%.4f..%.4f,%.4f) field=%d release=%d",
           ev->pointer_id, ev->x, ev->y, g_beacon.moved, g_beacon.from_button,
           inside_button,
           bl, bt, br, bb, inside_minimap, ml, mt, mr, mb,
           inside_portrait, pl, pt, pr, pb, inside_field, (int)release);

    g_beacon.active = 0;
    g_beacon.pointer = 0;
    g_beacon.moved = 0;
    g_beacon.from_button = 0;

    switch (release) {
    case WC3_DT_BEACON_MINIMAP: {
        g_beacon.armed = 0;
        float mx = ev->x;
        float my = ev->y;
        dt_minimap_input_point(mx, my, &mx, &my);
        if (dt_beacon_place_minimap(c, mx, my, width, height)) {
            dt_trace("beacon-place-minimap", dt_bits(mx), dt_bits(my));
        }
        return 1;
    }
    case WC3_DT_BEACON_PORTRAIT:
        g_beacon.armed = 0;
        if (dt_beacon_place_portrait(c, ctx)) {
            dt_trace("beacon-place-portrait", dt_bits(ev->x), dt_bits(ev->y));
        }
        return 1;
    case WC3_DT_BEACON_FIELD:
        g_beacon.armed = 0;
        if (dt_beacon_place_field(c, ctx, ev->x, ev->y, width, height)) {
            dt_trace("beacon-place-field", dt_bits(ev->x),
                     dt_bits(ev->y));
        }
        return 1;
    case WC3_DT_BEACON_ARM:
        g_beacon.armed = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_begin("beacon-arm", dt_bits(ev->x),
                                         dt_bits(ev->y));
#endif
        dt_trace("beacon-arm", dt_bits(ev->x), dt_bits(ev->y));
        return 1;
    default:
        g_beacon.armed = 0;
        dt_trace("beacon-none", dt_bits(ev->x), dt_bits(ev->y));
        return 1;
    }
}

/*
 * True while the live world is not in CSelectMode and a battlefield gesture
 * therefore belongs to target/placement or another transient input mode.
 * Active != select is the authoritative release signal; it includes the
 * observed CGameUI+0x220 object that the +0x210-only grid check missed.
 */
int dt_field_target_active(CPU *c, const DtContext *ctx)
{
    if (!c || !ctx || !ctx->ui || !ctx->world) return 0;
    if (!dt_call_ui_bool(c, ctx->ui, DT_FN_IN_GAME)) return 0;
    const uint32_t select = wc3_rd32g(ctx->ui + DT_UI_SELECT_MODE);
    const uint32_t target = wc3_rd32g(ctx->ui + DT_UI_TARGET_MODE);
    const uint32_t active = wc3_rd32g(ctx->ui + DT_UI_ACTIVE_MODE);
    if (target && dt_mode_active(c, ctx->ui, target)) return 1;
    return wc3_dt_command_target_live(active, select);
}

int dt_camera_conflict_active(void)
{
    /* The minimap follow is a camera owner from DOWN to UP even though it no
     * longer holds a native button; a pan/scroll gesture must not fight it. */
    return dt_portrait_follow_active() || dt_minimap_active();
}

/*
 * Field selection and long-tap order.  Legacy longPressDragAction is
 * MOUSE_LEFT_BUTTON, so the native game draws and commits its own selection
 * rectangle.  The recognizer emits BEGIN at the configured long-press
 * deadline and END on release.
 *
 * If the target's long-tap leg is SELECT_UNIT (the game smart order resolves
 * low, or the CUnit is uncontrollable), the executor starts the native LMB
 * at BEGIN.  A
 * stationary release selects that target; a move extends the native
 * selection rectangle immediately.  Ordinary long tap and long-tap drag are
 * therefore one action with no drag-threshold wait.
 *
 * Every other controlled-selection field hold is deferred: a post-deadline
 * move beyond the configured drag threshold emits DRAG_BEGIN and starts the
 * native selection rectangle at the hold point; a stationary release becomes
 * a smart order (ordinary unit) or attack-move (terrain), not a selection
 * click.  A non-unit decoration stays on the smart-order leg.
 *
 * Every remaining case keeps the native press-at-BEGIN behavior.  MOVE/END
 * reuse the native pointer state machine so a rapid gesture gets the same
 * queued-release handling as a HUD click.
 */

/* True when the point is inside a published HUD rectangle.  These are the
 * same snapshots the controls layer uses for its route priority; no
 * frame-registry scan or DFS is involved.  Hero must be part of this list:
 * controls claims it before the field rectangle, and a tap that starts in
 * the field can release over the hero bar on short surfaces.  The peon icon
 * is the complementary case: its top edge overlaps the field rectangle, so
 * without this entry the field deferral turns its native click into a world
 * order whenever the press lands on the overlapping part. */
int dt_field_hud_contains(float x, float y)
{
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    if (wc3_hle_direct_touch_minimap_input_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_beacon_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_portrait_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_command_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_inventory_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_grid_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    if (wc3_hle_direct_touch_hero_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    /* The idle-worker icon sits inside the battlefield rectangle and has no
     * guest pointer handler of its own.  It has its own controls gate and
     * native CPeonBar owner, so a field tap here must be rejected like any
     * other HUD point. */
    if (wc3_hle_direct_touch_peon_rect(&left, &top, &right, &bottom) &&
        wc3_dt_point_in_rect(x, y, left, top, right, bottom)) {
        return 1;
    }
    return 0;
}

static int dt_is_field_drag_kind(uint32_t kind)
{
    return kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN ||
           kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE ||
           kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN;
}

static int dt_is_field_drag_end(uint32_t kind)
{
    return kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END ||
           kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END;
}

/* Pure motion never changes the game's input mode, so re-running the exact
 * readiness check (three guest dispatches) after every MOVE is wasted work.
 * Everything else - taps, button presses/releases, cancellations and the
 * portrait follow - can post a native click or change the mode and keeps the
 * old, unconditional re-check. */
static int dt_event_can_change_mode(uint32_t kind)
{
    switch (kind) {
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
    case WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE:
    case WC3_DIRECT_TOUCH_FIELD_HOVER:
    case WC3_DIRECT_TOUCH_FOLLOW_START:
        return 0;
    default:
        return 1;
    }
}

/* Post one native press (optionally with its release) through the universal
 * hot-control barrier.  The barrier orders the press behind the idle hover
 * pass; it does not add a LEFT UP release, because a release at the new
 * cursor position would consume the menu click before DOWN is seen.  The HLE
 * posts the move in both paths, so callers must not post a separate move for
 * the press itself. */
static void dt_press_native(float x, float y, int button, int release)
{
    /* A new press supersedes an armed camera start, as the native DOWN path
     * always did.  The hot-control barrier itself is owned by the HLE: no
     * caller here can decide to bypass it. */
    (void)hle_android_mouse_cancel_pending_camera();
    hle_android_mouse_press(x, y, button, release);
}

/*
 * A semantic gesture can be recognized just as the game enters targeting or
 * placement.  The controls layer decided FIELD on DOWN, so the event arrives
 * as TAP/LONG_PRESS, but the native UI now owns the click.  Replay it as a
 * native click instead of dropping the user's target selection.
 */
void dt_native_click(const Wc3DirectTouchEvent *ev)
{
    /* The caller already resolved the route and decided that the game owns
     * this click.  Do not let the raw field deferral re-queue it as a tap:
     * that would replay a target confirmation through the select path. */
    if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_ONLY)) {
        /* Another owner still holds the left button.  Posting only this
         * click's UP would release that owner's press; dropping the click is
         * the safe outcome because the target mode is already changing. */
        dt_trace("native-click-busy", dt_bits(ev->x), dt_bits(ev->y));
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("native-click-down", dt_bits(ev->x),
                                    dt_bits(ev->y));
#endif
    /* Already validated by the resolver: restore HEAD's immediate replay so
     * the placement loop sees the confirmation in this pump. */
    hle_android_mouse_press_replay(ev->x, ev->y, 0);
    dt_native_replay_done();
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("native-click-up", g_native_down, 0);
#endif
}

/*
 * A touch-originated native click (field unit selection or a late-resolved
 * native UI release) enters the universal gateway.  The DOWN is armed at the
 * release point; the gateway publishes it after the idle hover pass, and the
 * service posts this UP one pump later.  The old immediate replay hit-tested
 * the stale hot control, so the first tap only highlighted the previously
 * hovered button or selected nothing in the world.
 *
 * `modal_fallback` is 1 only for a late-resolved native UI click whose guest
 * loop may stop polling GetCursorPos (the pause menu).  A field selection
 * must keep it 0 and wait for the real idle pass: forcing its DOWN from the
 * message-pump boundary is the first-world-tap regression.  Main guest thread
 * only.
 */
static void dt_native_press_deferred(const Wc3DirectTouchEvent *ev,
                                     int modal_fallback)
{
    if (dt_native_left_busy(WC3_DT_NATIVE_BUSY_DOWN_OR_UP)) {
        dt_trace("native-press-deferred-busy", dt_bits(ev->x),
                 dt_bits(ev->y));
        return;
    }
    dt_native_begin(ev->x, ev->y);
    g_native_up_pending = 1;
    g_native_up_wait = 0;
    g_native_up_modal = modal_fallback;
    dt_trace("native-press-deferred", dt_bits(ev->x), dt_bits(ev->y));
}

/* A field contact was held only until this release so it could be classified
 * as a tap.  Resolve it now with the exact route and the live world:
 *
 *   FIELD      semantic select/order (the reason direct touch exists)
 *   target     validated target/placement confirmation, immediate replay
 *   native UI  ordinary menu/HUD click through the idle gateway
 *   loading    the separate map-load replay, not a panel tap
 *   no UI      explicit drop
 *
 * There is no "keep waiting for the next tap" outcome: the user's contact is
 * always consumed exactly once on its own release. */
static void dt_field_release_tap(CPU *c, const DtContext *ctx,
                                 Wc3DirectTouchRoute route, int pause_menu,
                                 const Wc3DirectTouchEvent *ev,
                                 uint32_t width, uint32_t height)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("field-release-enter", dt_bits(ev->x),
                                    dt_bits(ev->y));
#endif
    const int ui_present = dt_ui_present(NULL);
    /* A closed click gate during a target/transient mode is not a map-load
     * deferral.  The game is in control (route NATIVE); the release must be a
     * native click, not a replay queued until select mode returns. */
    const int should_defer =
        route != WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
        dt_field_click_should_defer(ev->x, ev->y);
    const uint32_t outcome =
        (uint32_t)wc3_dt_field_release(route == WC3_DIRECT_TOUCH_ROUTE_FIELD,
                                       should_defer, ui_present);
    /* Only a live target/placement mode may bypass the idle gateway.  A
     * menu, loading screen or stale target word on a LEGACY route is an
     * ordinary native UI click and must wait for the hover pass. */
    const int native_replay =
        wc3_dt_native_release_replay(
            route, dt_field_target_tap_ready(c, ev->x, ev->y, pause_menu));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("field-release-route", (uint32_t)route,
                                    (outcome << 8) |
                                    ((uint32_t)ui_present << 16) |
                                    (uint32_t)should_defer << 24);
    wc3_hle_direct_touch_probe_mark("field-release-native-mode",
                                    (uint32_t)native_replay, 0);
#endif
    switch (outcome) {
    case WC3_DT_FIELD_RELEASE_SEMANTIC: {
        Wc3DirectTouchEvent tap = *ev;
        tap.kind = WC3_DIRECT_TOUCH_TAP;
        tap.route = WC3_DIRECT_TOUCH_ROUTE_FIELD;
        dt_tap(c, ctx, &tap, width, height);
        dt_trace("field-tap-release", dt_bits(ev->x), dt_bits(ev->y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-semantic",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    }
    case WC3_DT_FIELD_RELEASE_DEFER:
        dt_field_click_queue(ev);
        dt_trace("field-tap-load-queue", dt_bits(ev->x), dt_bits(ev->y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-defer",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    case WC3_DT_FIELD_RELEASE_NATIVE:
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-native-pre",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        /* Native target confirmation is not dt_tap(): it must not be blocked
         * by dt_paused().  An open pause menu still owns the click and uses
         * the gateway; `native_replay` already excludes it.  A live target
         * click is queued for one frame so the placement preview catches up
         * with the release hover before the mode resolves the click. */
        if (native_replay && !pause_menu) {
            dt_field_target_click_queue(ev);
            dt_trace("field-tap-release-native-queue", dt_bits(ev->x),
                     dt_bits(ev->y));
        } else {
            if (native_replay) dt_trace("field-release-paused", 0, 0);
            /* A native UI release may sit in a modal menu loop that does not
             * poll GetCursorPos; keep the pump fallback for it. */
            dt_native_press_deferred(ev, 1);
            dt_trace("field-tap-release-deferred", dt_bits(ev->x),
                     dt_bits(ev->y));
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-native-post",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    case WC3_DT_FIELD_RELEASE_DROP:
    default:
        dt_trace("field-tap-release-drop", dt_bits(ev->x), dt_bits(ev->y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("field-release-drop",
                                        dt_bits(ev->x), dt_bits(ev->y));
#endif
        break;
    }
}

int dt_field_contains(float nx, float ny)
{
    return wc3_dt_rect_contains_inclusive(nx, ny, WC3_DT_FIELD_LEFT,
                                          WC3_DT_FIELD_TOP,
                                          WC3_DT_FIELD_RIGHT,
                                          WC3_DT_FIELD_BOTTOM);
}

/* Replay a native left click from a guest-thread modal path.  Use this only
 * for an already-resolved target/placement confirmation: the modal loop may
 * never call GetCursorPos, so the idle gateway slot cannot publish it.  A
 * touch-originated field selection must use dt_native_press_deferred(ev, 0)
 * so its DOWN is hit-tested only after the idle hover pass refreshed hot
 * control. */
void dt_native_left_click(float x, float y)
{
    hle_android_mouse_press_replay(x, y, 0);
    dt_native_replay_done();
}

/* Follow the contact with the native cursor during a drag.  The inventory
 * move mode keeps the taken item under the cursor, so every drag move needs
 * the same WM_MOUSEMOVE the ordinary native path posts.  This must never
 * touch the button state: the taking and confirming clicks are complete
 * clicks of their own. */
void dt_native_move(float x, float y)
{
    hle_android_mouse_move(x, y);
}

/* Replay a deferred field tap.  A map-load tap waits for the exact service
 * route FIELD; the semantic path gives a selected unit a smart order rather
 * than the left-click selection a native replay would do.  A live target
 * click waits for the guest to build its mode, then replays natively;
 * revalidation cancels a stale click when a new gesture or an open pause menu
 * takes over. */
static void dt_field_click_tick(CPU *c, uint32_t width, uint32_t height)
{
    if (!g_field_click_pending) return;
    /* The replay decides select vs. target from the live mode.  Do not read
     * that mode while an earlier native click is still waiting in the Win32
     * queue; the mode belongs to the previous state until it is applied. */
    if (hle_android_native_button_pending()) return;

    /* A newer command-starting input supersedes the deferred click.  This is
     * the cheap early check; the authoritative check happens inside
     * hle_android_mouse_click_if_epoch() under the same g_uq_lock that the
     * input path uses to advance the epoch. */
    if (hle_android_input_epoch() != g_field_click_input_epoch) {
        dt_trace("field-click-superseded",
                 dt_bits(g_field_click_event.x),
                 dt_bits(g_field_click_event.y));
        g_field_click_pending = 0;
        return;
    }

    const uint64_t now = dt_now_ms();
    /* A live target/placement click needs a guest update before the click.
     * The mode builds its target/placement preview from the hover on that
     * update; posting the click in the release pump made the first contact
     * resolve against the stale mode, so the user had to tap twice.
     * Revalidate the mode here: a new gesture, a pause menu, a context loss or
     * a mode exit cancels the queued click. */
    if (g_field_click_native) {
        if (g_field_click_ready_ms && now && now < g_field_click_ready_ms)
            return;
        /* Let an already queued contact resolve first.  A new gesture cancels
         * the click in the event loop; a continuation (move/end) is harmless
         * and the click posts on the next pump.  This closes the window where
         * a contact arrived after the release but before this tick, with the
         * event loop not having reached it yet. */
        if (wc3_direct_touch_pending() != 0) {
            dt_trace("field-target-click-wait-queue",
                     wc3_direct_touch_pending(), 0);
            return;
        }
        const int pause_menu = dt_pause_menu_active();
        if (pause_menu || !dt_field_load_context_alive()) {
            dt_trace("field-target-click-cancel",
                     dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
        if (!dt_field_target_tap_ready(c, g_field_click_event.x,
                                       g_field_click_event.y, pause_menu)) {
            /* Target/placement was already live before the gesture, so a
             * missing mode means the context changed and the click must be
             * dropped. */
            dt_trace("field-target-click-cancel",
                     dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
        if (g_native_down) {
            /* Another direct-touch gesture owns the left button.  Posting only
             * this click's UP would release that gesture's press. */
            dt_trace("native-click-busy", dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("native-click-down",
                                        dt_bits(g_field_click_event.x),
                                        dt_bits(g_field_click_event.y));
#endif
        if (!hle_android_mouse_click_if_epoch(g_field_click_event.x,
                                              g_field_click_event.y, 0,
                                              g_field_click_input_epoch)) {
            /* The mode was live when read, but a new input won the queue lock
             * before the click was posted.  The input owns the next command;
             * drop this click instead of confirming a target for it. */
            dt_trace("field-click-superseded-race",
                     dt_bits(g_field_click_event.x),
                     dt_bits(g_field_click_event.y));
            g_field_click_pending = 0;
            return;
        }
        dt_native_replay_done();
        dt_trace("field-target-click-deferred",
                 dt_bits(g_field_click_event.x),
                 dt_bits(g_field_click_event.y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
        wc3_hle_direct_touch_probe_mark("native-click-up", 0, 0);
#endif
        g_field_click_pending = 0;
        return;
    }

    /* The held map-load tap belongs to the context that deferred it.  A pause
     * menu, a return to the main menu or a map teardown destroys that
     * context; waiting is only for a load/fade-in that keeps it. */
    if (dt_pause_menu_active() || !dt_field_load_context_alive()) {
        dt_trace("field-tap-context-cancel",
                 dt_bits(g_field_click_event.x),
                 dt_bits(g_field_click_event.y));
        g_field_click_pending = 0;
        return;
    }

    /* A held tap happened before any gesture still waiting in the queue.
     * Replay it first: draining the new gesture first would cancel the held
     * tap and lose the first contact after a map load. */
    if (wc3_direct_touch_pending() != 0) {
        dt_trace("field-replay-before-queue", wc3_direct_touch_pending(), 0);
    }

    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    if (dt_ready_route(c, &ctx) != WC3_DIRECT_TOUCH_ROUTE_FIELD) return;

#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* The held map-load tap is a contact of its own even though its DOWN/UP
     * were drained while the world was not ready.  Start the map trace here
     * so the replay's native click and queue entries are captured too. */
    dt_map_note_contact("replay", WC3_DIRECT_TOUCH_TAP, 0,
                        g_field_click_event.x, g_field_click_event.y,
                        WC3_DIRECT_TOUCH_ROUTE_FIELD,
                        WC3_DIRECT_TOUCH_ROUTE_FIELD);
    wc3_hle_direct_touch_probe_mark("field-replay-pre",
                                    dt_bits(g_field_click_event.x),
                                    dt_bits(g_field_click_event.y));
#endif
    dt_tap(c, &ctx, &g_field_click_event, width, height);
    dt_trace("field-tap-replay", dt_bits(g_field_click_event.x),
             dt_bits(g_field_click_event.y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_map_contact_open = 0;
#endif
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("field-replay-post",
                                    dt_bits(g_field_click_event.x),
                                    dt_bits(g_field_click_event.y));
#endif
    g_field_click_pending = 0;
}

/* Replay a native right click.  The inventory uses it to enter move mode; the
 * command card uses it to toggle autocast.  The pending flag is shared because
 * both paths drive the same physical button. */
void dt_native_right_click(float x, float y)
{
    dt_log("native right click x=%.4f y=%.4f pending=%d down=%d",
           x, y, g_native_release.right, hle_android_mouse_is_down(2));
    if (g_native_release.right && !hle_android_mouse_is_down(2)) {
        g_native_release.right = 0;
    }
    hle_android_mouse_press_replay(x, y, 2);
    g_native_release.right = 1;
}

/* One named reset policy per transition.  The order below matches the
 * previous inline sequences; in particular dt_field_reset() may post a native
 * release, so it must run before dt_native_release() clears the bookkeeping. */
static void dt_state_reset(DtResetPolicy policy, CPU *c)
{
    switch (policy) {
    case DT_RESET_FULL:
        dt_scratch_invalidate();
        dt_grid_reset();
        dt_hero_reset();
        dt_inventory_reset();
        dt_command_reset();
        dt_command_target_reset();
        dt_field_reset(c);
        dt_camera_pan_reset();
        /* The map/UI may be recycled; stop a release glide but do not write a
         * stale camera value during teardown. */
        dt_camera_scroll_cancel_glide(c, 0);
        dt_camera_scroll_reset();
        dt_camera_scroll_forget_pinch_height();
        dt_field_click_reset();
        dt_native_release();
        dt_portrait_release(c);
        wc3_direct_touch_clear();
        break;
    case DT_RESET_PAUSE:
        /* The pause transition can clear the UI camera link below, so finish
         * the gesture and stop any release glide while the captured camera is
         * still live.  A glide that outlived its gesture is snapped home. */
        dt_camera_scroll_finish(c, 0);
        dt_grid_reset();
        dt_hero_reset();
        dt_inventory_reset();
        dt_command_reset();
        dt_command_target_reset();
        dt_field_reset(c);
        dt_camera_pan_reset();
        /* A minimap drag is a cursor-free follow.  It must end with the game
         * gesture: keeping it alive would let its recycled pointer id claim
         * the first menu or world contact and apply a stale camera point. */
        dt_minimap_native_pause();
        /* A field release may have armed its DOWN but not yet reached the
         * idle hover pass.  The pause entry supersedes that gesture; cancel
         * it before it can be forced into the menu or block the next tap. */
        if (g_native_up_pending) {
            dt_native_abort();
            g_native_up_pending = 0;
            g_native_up_wait = 0;
            g_native_up_modal = 0;
        }
        /* A field drag may already have published its native DOWN.  Release
         * the press before the defer state is cleared, otherwise the guest
         * keeps the left button down and the first menu tap is read as a
         * second press. */
        if (g_field_defer_active && g_field_defer_down_posted) {
            dt_native_abort();
        }
        dt_field_click_reset();
        dt_beacon_cancel();
        dt_portrait_request_release_if_active();
        break;
    case DT_RESET_STALE:
        dt_grid_reset();
        dt_hero_reset();
        dt_inventory_reset();
        dt_command_reset();
        dt_command_target_reset();
        dt_field_click_reset();
        dt_native_release();
        break;
    }
}

/* The command-card pump tick still owns the field-click replay order: the
 * field tap is resolved first, then the command unit's pending-confirmation
 * and long-press state machine runs.  The command unit owns its own state. */
static void dt_command_tick(CPU *c, uint32_t width, uint32_t height)
{
    dt_field_click_tick(c, width, height);
    dt_command_gesture_tick(c, width, height);
}

static void dt_dispatch(CPU *c, const DtContext *ctx,
                        Wc3DirectTouchRoute route, int pause_menu,
                        const Wc3DirectTouchEvent *ev,
                        uint32_t width, uint32_t height)
{
#if WC3_DEBUG && WC3_DEBUG_INPUT
    dt_log("dispatch kind=%s(%u) ptr=%u n=%.4f,%.4f route=%s",
           dt_kind_name(ev->kind), ev->kind, ev->pointer_id,
           ev->x, ev->y, dt_route_name(ev->route));
    /* The probe dumps the guest's own ring for every discrete event.  Moves
     * only get a light line: a drag can produce dozens, and none of them
     * posts a native message by itself. */
    if (wc3_hle_direct_touch_probe_active()) {
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_MOVE ||
            ev->kind == WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE ||
            ev->kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE) {
            wc3_hle_direct_touch_tracef(
                "probe dispatch-move kind=%u ptr=%u n=%08X,%08X route=%u",
                ev->kind, ev->pointer_id, dt_bits(ev->x), dt_bits(ev->y),
                (uint32_t)ev->route);
        } else {
            wc3_hle_direct_touch_probe_mark("dispatch", ev->kind,
                                            ev->pointer_id);
        }
    }
#endif
    /* A camera gesture never owns the mouse and never enters the target-mode
     * gesture path: the action finger may be targeting at the same time. */
    if (ev->owner_role == WC3_DT_OWNER_CAMERA_SCROLL) {
        switch (ev->kind) {
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
            /* A camera owns the world now.  Do not leave a pending field
             * click or a beacon press armed underneath the two-finger
             * gesture; either could fire on release.  Disarm even if the
             * begin is rejected, because the recognizer has already consumed
             * both FIELD contacts and will not turn them into a tap. */
            g_beacon.armed = 0;
            dt_field_click_cancel_camera(ev);
            (void)dt_camera_scroll_begin(c, ctx, ev, width, height);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
            dt_camera_scroll_move(c, ctx, ev, width, height);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_END:
            dt_camera_scroll_end(ev);
            break;
        default:
            dt_trace("camera-scroll-role-unexpected", ev->kind,
                     ev->pointer_id);
            break;
        }
        return;
    }
    if (ev->owner_role == WC3_DT_OWNER_CAMERA) {
        switch (ev->kind) {
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
            g_beacon.armed = 0;
            (void)dt_camera_pan_begin(c, ctx, ev, width, height);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
            dt_camera_pan_move(ev);
            break;
        case WC3_DIRECT_TOUCH_FIELD_CAMERA_END:
            dt_camera_pan_end(c, ev);
            break;
        default:
            dt_trace("camera-role-unexpected", ev->kind, ev->pointer_id);
            break;
        }
        return;
    }
    switch (ev->kind) {
    case WC3_DIRECT_TOUCH_KEY_SIGNAL:
        /* A D-pad arrow is a direct binding signal, not a touch gesture and
         * not a keyboard message.  It works in every route, including menus. */
        dt_key_signal(c, ev->pointer_id, ev->route ? 1u : 0u);
        break;
    case WC3_DIRECT_TOUCH_GROUP_SIGNAL:
        dt_group_signal(c, ev->pointer_id, ev->route);
        break;
    case WC3_DIRECT_TOUCH_TAP: {
        /* The controls gate normally routes a press on the signal button to
         * NATIVE raw phases.  If the gate missed the frame (stale or empty
         * snapshot), the field recognizer can still deliver the tap here;
         * arm instead of turning a HUD press into a battlefield order. */
        float bl = 0.0f;
        float bt = 0.0f;
        float br = 0.0f;
        float bb = 0.0f;
        const int on_button =
            dt_beacon_signal_rect(width, height, &bl, &bt, &br, &bb) &&
            wc3_dt_rect_contains_inclusive(ev->x, ev->y, bl, bt, br, bb);
        if (on_button) {
            g_beacon.armed = 1;
#if WC3_DEBUG && WC3_DEBUG_INPUT
            wc3_hle_direct_touch_probe_begin("beacon-tap-arm", dt_bits(ev->x),
                                             dt_bits(ev->y));
#endif
            dt_trace("beacon-tap-arm", dt_bits(ev->x), dt_bits(ev->y));
            break;
        }
        if (g_beacon.armed && ev->route != WC3_DIRECT_TOUCH_ROUTE_PORTRAIT &&
            ev->route != WC3_DIRECT_TOUCH_ROUTE_MINIMAP) {
            /* A signal-button tap armed the next battlefield tap.  This is
             * the fallback for a button that the controls layer classified as
             * FIELD; the raw gesture path above normally handles it.  A tap
             * that lands on the minimap still uses the minimap mapping even
             * if the controls gate missed the frame. */
            g_beacon.armed = 0;
            float ml = 0.0f;
            float mt = 0.0f;
            float mr = 0.0f;
            float mb = 0.0f;
            const int on_minimap =
                wc3_hle_direct_touch_minimap_rect(&ml, &mt, &mr, &mb) &&
                wc3_dt_rect_contains_inclusive(ev->x, ev->y, ml, mt, mr,
                                               mb);
            const int on_field = dt_field_contains(ev->x, ev->y);
            int placed = 0;
            if (on_minimap) {
                placed = dt_beacon_place_minimap(c, ev->x, ev->y,
                                                 width, height);
            } else if (on_field) {
                placed = dt_beacon_place_field(c, ctx, ev->x, ev->y,
                                               width, height);
            }
            if (placed) {
                dt_trace(on_minimap ? "beacon-tap-minimap"
                                    : "beacon-tap-field",
                         dt_bits(ev->x), dt_bits(ev->y));
                break;
            }
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            dt_portrait_tap(c, ctx);
        } else {
            dt_tap(c, ctx, ev, width, height);
        }
        break;
    }
    case WC3_DIRECT_TOUCH_LONG_PRESS:
        g_beacon.armed = 0;
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            /* Compatibility for an event queued by an older build.  The
             * current recognizer starts the portrait follow on DOWN. */
            dt_portrait_follow_start(c, ctx);
        } else {
            /* Reserved.  The current field long press is a native
             * left-button press expressed as FIELD_SELECT_BEGIN; do not run
             * the old semantic pick/select action. */
            dt_trace("long-press-ignored", dt_bits(ev->x), dt_bits(ev->y));
        }
        break;
    case WC3_DIRECT_TOUCH_FOLLOW_START:
        g_beacon.armed = 0;
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            dt_portrait_follow_start(c, ctx);
        }
        break;
    case WC3_DIRECT_TOUCH_HOLD_RELEASE:
        dt_portrait_release(c);
        break;
    /* Legacy camera events (role 0) from an older producer: keep them as a
     * cursor-free pan rather than reviving the removed middle-button path. */
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
        g_beacon.armed = 0;
        (void)dt_camera_pan_begin(c, ctx, ev, width, height);
        break;
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_MOVE:
        dt_camera_pan_move(ev);
        break;
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_END:
        dt_camera_pan_end(c, ev);
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN:
        g_beacon.armed = 0;
        if (dt_field_target_active(c, ctx)) {
            dt_field_target_gesture_begin(ev);
        } else {
            dt_field_select_begin(c, ctx, ev, width, height);
        }
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN:
        g_beacon.armed = 0;
        if (!dt_field_target_gesture_active()) {
            dt_field_select_drag_begin(c, ctx, ev);
        }
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_MOVE:
        if (dt_field_target_gesture_active()) {
            dt_field_target_gesture_move(ev);
        } else {
            dt_field_select_move(ev);
        }
        break;
    case WC3_DIRECT_TOUCH_FIELD_SELECT_END:
        if (dt_field_target_gesture_active()) {
            dt_field_target_gesture_end(ev);
        } else {
            dt_field_select_end(c, ctx, ev, width, height);
        }
        break;
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
    case WC3_DIRECT_TOUCH_POINTER_MOVE:
    case WC3_DIRECT_TOUCH_POINTER_UP:
    case WC3_DIRECT_TOUCH_POINTER_CANCEL:
        /* A minimap drag lives exactly one contact.  Android recycles pointer
         * ids, so a DOWN for the tracked id proves the previous contact ended
         * even when its release was lost.  Close it before the pause menu,
         * the beacon or any HUD handler can classify the new contact. */
        dt_minimap_note_down(ev);
        if (g_pause_menu_active) {
            /* Pause menu: the same raw native pointer path as the main menu.
             * No game subgesture (beacon, command card, inventory, grid,
             * minimap backstop or field tap resolver) may claim the contact.
             * dt_native_pointer() posts the DOWN/MOVE/UP phases through the
             * universal gateway exactly like a main-menu click. */
            dt_native_pointer(c, ev);
            dt_log("consumed=native-menu ptr=%u", ev->pointer_id);
            break;
        }
        if (dt_beacon_pointer(c, ctx, ev, width, height)) {
            /* A beacon gesture owns this world touch. */
            dt_log("consumed=beacon ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_MINIMAP) {
            /* The controls layer marked this contact as minimap-owned for its
             * whole lifetime.  It is one camera follow from DOWN to UP, not a
             * tap and not a native click, so no tap/drag classification and
             * no HUD handler may take it.  Resolving it here also keeps a
             * clamped panel phase from leaking into the field, the command
             * card or the field tap deferral. */
            dt_minimap_native_pointer(c, ev, width, height);
            dt_log("consumed=minimap ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->kind == WC3_DIRECT_TOUCH_POINTER_UP &&
            g_field_defer_active &&
            ev->pointer_id == g_field_defer_pointer &&
            (!g_field_defer_moved ||
             g_field_defer_kind == WC3_DT_FIELD_DEFER_TARGET)) {
            /* Every raw field press is held only until this release so it
             * can be classified once, by the live route.  A target gesture
             * follows the cursor and is resolved on release even when the
             * finger moved.  The total resolver decides between semantic
             * tap, map-load replay, native click and explicit drop; this
             * path never queues a live select-mode tap. */
            dt_trace(g_field_defer_release_trace[g_field_defer_kind],
                     dt_bits(ev->x), dt_bits(ev->y));
            dt_field_release_tap(c, ctx, route, pause_menu, ev, width,
                                 height);
            dt_log("consumed=field-tap ptr=%u", ev->pointer_id);
            dt_field_defer_reset();
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_command_pointer(c, ev, width, height)) {
            dt_log("consumed=command ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_inventory_pointer(ev, width, height)) {
            dt_log("consumed=inventory ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_grid_pointer(c, ev, width, height)) {
            dt_log("consumed=grid ptr=%u", ev->pointer_id);
            break;
        }
        if (ev->route == WC3_DIRECT_TOUCH_ROUTE_NATIVE &&
            dt_hero_pointer(c, ev, width, height)) {
            dt_log("consumed=hero ptr=%u", ev->pointer_id);
            break;
        }
        /* A native press outside the battlefield is HUD/menu input.  A press
         * that landed in the minimap panel while the controls snapshot was
         * stale is claimed by the rectangle backstop; everything else is
         * posted as a normal native click.  Minimap-routed contacts were
         * already resolved above. */
        dt_minimap_native_pointer(c, ev, width, height);
        dt_log("consumed=native ptr=%u", ev->pointer_id);
        break;
    default:
        dt_trace("unknown-kind", ev->kind, ev->pointer_id);
        break;
    }
}

static void dt_request_main_thread_wake(void *user)
{
    (void)user;
    wc3_android_request_direct_touch();
}

void wc3_hle_direct_touch_start(void)
{
    g_main_thread = pthread_self();
    g_main_thread_valid = 1;
    dt_scratch_reset();
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    dt_portrait_clear_release_request();
    dt_grid_reset();
    dt_hero_reset();
    dt_inventory_reset();
    dt_command_reset();
    dt_command_target_reset();
    dt_field_reset(NULL);
    dt_camera_pan_reset();
    dt_camera_scroll_cancel_glide(NULL, 0);
    dt_camera_scroll_reset();
    dt_field_click_reset();
    dt_native_release();
    dt_snapshot_clear_all();
    dt_publish_route(WC3_DIRECT_TOUCH_ROUTE_LEGACY);
    dt_portrait_follow_forget();
    g_last_ui = 0;
    g_last_world = 0;
    wc3_direct_touch_clear();
    wc3_direct_touch_set_wake(dt_request_main_thread_wake, NULL);
}

void wc3_hle_direct_touch_enqueue(const Wc3DirectTouchEvent *event, void *user)
{
    (void)user;
    if (!event) return;
    /* Advance the input epoch before publishing the event.  The bump takes
     * g_uq_lock and releases it before the direct-touch push, so a deferred
     * click either loses to this input or is already queued ahead of it; no
     * lock is nested across the two queues. */
    if (wc3_dt_event_bumps_input_epoch(event->kind))
        hle_android_input_epoch_bump();
    const int pushed = wc3_direct_touch_push(event);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (!pushed) {
        dt_log("enqueue DROP kind=%s(%u) ptr=%u n=%.4f,%.4f route=%s",
               dt_kind_name(event->kind), event->kind, event->pointer_id,
               event->x, event->y, dt_route_name(event->route));
    }
#else
    (void)pushed;
#endif
}

void wc3_hle_direct_touch_reset(void)
{
    dt_scratch_invalidate();
    dt_portrait_request_release();
    dt_grid_reset();
    dt_inventory_reset();
    dt_command_reset();
    dt_command_target_reset();
    dt_field_reset(NULL);
    dt_camera_pan_reset();
    dt_camera_scroll_cancel_glide(NULL, 0);
    dt_camera_scroll_reset();
    dt_field_click_reset();
    dt_native_release();
    dt_snapshot_clear_all();
    dt_publish_route(WC3_DIRECT_TOUCH_ROUTE_LEGACY);
    dt_portrait_follow_forget();
    g_pause_menu_active = 0;
    wc3_direct_touch_clear();
}

int wc3_hle_direct_touch_route(void)
{
    return __atomic_load_n(&g_route, __ATOMIC_ACQUIRE);
}

int wc3_hle_direct_touch_can_service(void)
{
    if (!g_main_thread_valid) return 0;
    if (!pthread_equal(pthread_self(), g_main_thread)) return 0;
    return !__atomic_load_n(&g_busy, __ATOMIC_ACQUIRE);
}

/* A new touch supersedes a still-waiting command confirmation from the drag
 * release: the user has moved on to another explicit action.  A pending
 * confirmation is only valid while the game arms its target mode on the next
 * pump; any new gesture must win.  Moves and releases belong to the gesture
 * that is already running and do not cancel it. */
static int dt_event_starts_new_gesture(uint32_t kind)
{
    switch (kind) {
    case WC3_DIRECT_TOUCH_TAP:
    case WC3_DIRECT_TOUCH_LONG_PRESS:
    case WC3_DIRECT_TOUCH_POINTER_DOWN:
    case WC3_DIRECT_TOUCH_FOLLOW_START:
    case WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN:
    case WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN:
    case WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN:
    case WC3_DIRECT_TOUCH_FIELD_HOVER:
        return 1;
    default:
        return 0;
    }
}

void wc3_hle_direct_touch_service(CPU *c, uint32_t width, uint32_t height)
{
    if (!c || !wc3_hle_direct_touch_can_service()) return;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++dt_c6_pumps;
    if ((dt_c6_pumps & 255ull) == 0ull) dt_c6_dump();
#endif
    g_service_surface_width = width > 0 ? width : 1;
    g_service_surface_height = height > 0 ? height : 1;
    dt_scratch_reset();
    /* Detect the pause entry edge before the deferred-press branch below.
     * That branch returns while a field DOWN waits for its idle hover pass,
     * so a pause sync after it would never see the menu open and could leave
     * the armed press stuck or force it into the first menu tap. */
    int pause_menu = dt_pause_menu_sync();
    /* A modal guest loop (building placement) may never poll GetCursorPos, so
     * the gateway's normal flush point does not run.  Flush any armed+ready
     * press here first: otherwise the pending button would keep the input
     * barrier closed and the whole direct-touch service would stall.  Return
     * after a fallback flush so this pump does not also dispatch the matching
     * UP — the guest needs one pump between DOWN and UP to activate a button. */
    if (hle_android_mouse_flush_pending_ready()) return;
    /* A late-resolved native UI click armed its DOWN at release time.  It
     * follows the same idle hover pass as a normal press; this state only
     * supplies the matching UP after the DOWN has been published.  The first
     * service call after arming gives the guest the idle pass.  Only when
     * g_native_up_modal is set (pause menu) may a modal loop with no
     * GetCursorPos pass force the DOWN here.  A field selection never takes
     * this fallback: the idle pass is the whole point of the gateway, and
     * forcing the first field press hit-tests a stale hot control.  Either
     * way the guest sees DOWN and UP in separate pumps. */
    if (g_native_up_pending) {
        if (hle_android_mouse_press_pending()) {
            if (g_native_up_modal && g_native_up_wait++ > 0) {
                hle_android_mouse_flush_pending_down();
                dt_trace("native-up-fallback",
                         (uint32_t)g_native_up_wait, 0);
            }
            return;
        }
        /* The armed press is gone: the DOWN was published or cancelled.
         * Post the UP only while the logical button is still held; a cancel
         * path clears g_native_down and this state together. */
        if (g_native_down && hle_android_mouse_is_down(0)) {
            dt_native_end();
        } else {
            g_native_down = 0;
        }
        g_native_up_pending = 0;
        g_native_up_wait = 0;
        g_native_up_modal = 0;
        dt_trace("native-up-deferred", 0, 0);
        return;
    }
    /* The command-card long press has no semantic event: the recognizer emits
     * only raw phases on the NATIVE route.  Time it at the pump boundary so
     * the right-click autocast toggle fires while the finger is still down.
     * Never tick while touch events are still queued: those events are older
     * than this pass and each one is timed by its own stub, so applying them
     * first is what lets a swipe that crossed the slop before the deadline
     * commit the command instead of losing the race to a slow pump. */
    if (wc3_direct_touch_pending() == 0) {
        dt_command_tick(c, width, height);
    }
    dt_portrait_service_release(c);
    /* Applied-input barrier.  A command-card click selects the command and
     * may change CGameUI's input mode.  The change exists only after the
     * guest wndproc has dispatched that click, so classifying a world release
     * before then reads the previous mode.  Leave the direct events in the
     * SPSC queue and let the Win32 pump apply the queued button messages
     * first; the next service call sees the new mode and the same contact is
     * resolved once, on its own release. */
    if (wc3_direct_touch_pending() != 0 &&
        hle_android_native_button_pending()) {
        dt_trace("input-barrier", wc3_direct_touch_pending(), 0);
        return;
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Sample the post-tap selection even when the direct-event queue is
     * empty: the guest applies a native click on its own input pump.  Do not
     * call guest code while an earlier native button is still queued. */
    if (!hle_android_native_button_pending()) {
        dt_map_audit_tick(NULL, 0);
    }
#endif
    if (wc3_direct_touch_pending() == 0) {
        dt_sync_idle_context(width, height);
        return;
    }

    __atomic_store_n(&g_busy, 1, __ATOMIC_RELEASE);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* An active pump already dispatches guest messages; sample the audit
     * here instead of from the idle pass, where guest calls were an isolated
     * cost on every empty queue. */
    if (!hle_android_native_button_pending())
        dt_map_audit_tick(c, 1);
#endif

    /* Pointer-only markers: dt_context() fails in menus and loading screens,
     * but a native menu click must still be serviced.  Keep the last non-zero
     * UI/world pointers; only a real replacement is a map transition. */
    uint32_t cur_ui = 0;
    uint32_t cur_world = 0;
    if (dt_guest_readable(DT_UI_GLOBAL, 4)) {
        cur_ui = wc3_rd32g(DT_UI_GLOBAL);
        cur_world = dt_world_from_ui(cur_ui);
    }
#if WC3_DEBUG && WC3_DEBUG_INPUT
    const int new_world = cur_world && cur_world != g_last_world;
#endif
    const int context_changed =
        (g_last_ui && cur_ui && g_last_ui != cur_ui) ||
        (g_last_world && cur_world && g_last_world != cur_world);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    /* Arm the map-start trace as soon as a live world exists, before the
     * first touch.  A missing UI/world is a menu or loading transition; the
     * next world is a new map even when the allocator reuses its address. */
    if (!cur_ui || !cur_world) {
        dt_map_probe_clear();
    } else if (new_world || context_changed) {
        dt_map_probe_arm(cur_ui, cur_world,
                         context_changed ? "context" : "world", 1);
    } else {
        dt_map_probe_arm(cur_ui, cur_world, "service", 0);
    }
#endif
    if (cur_ui) g_last_ui = cur_ui;
    if (cur_world) g_last_world = cur_world;

    /* The portrait, minimap, beacon and command-card frames can change with
     * a selection or a UI transition; publish them before resolving the
     * batch so the next touch sees the new UI. */
    dt_snapshot_all(cur_ui, width, height);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    ++dt_c6_snaps;
    dt_trace_snapshots("service");
#endif

    if (context_changed) {
        /* Queued semantic events belong to the previous map.  Native events
         * are cleared too so a stale DOWN cannot leak a held button into the
         * new UI; the age bound below is the backstop when the pointers were
         * reused. */
        dt_trace("context-change", g_last_ui, g_last_world);
        dt_state_reset(DT_RESET_FULL, c);
    }

    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    /* One exact readiness check and one physical snapshot per pump boundary.
     * Both are cached below and refreshed only when an event can change the
     * mode or the context; pure motion then costs neither guest dispatches
     * nor an atomic route store. */
    Wc3DirectTouchRoute route;
    Wc3DirectTouchRoute physical;
    dt_pump_routes(c, &ctx, pause_menu, &route, &physical);
    g_service_field_ready = route == WC3_DIRECT_TOUCH_ROUTE_FIELD;
    dt_publish_service_route(route, physical);
    /* The native press of an owned field drag can make the route read NATIVE
     * on the next pump.  Keep the drag until its END; only an idle field is
     * cancelled by a route change. */
    if (!wc3_dt_field_drag_keep(route, dt_field_drag_active())) {
        dt_field_reset(c);
    }

    uint32_t batch_events = 0;
    for (uint32_t i = 0; i < DT_MAX_EVENTS_PER_PUMP; i++) {
        /* An event handled earlier in this batch may have posted a native
         * button (command select, target confirmation, field drag).  Stop
         * before the next direct contact so the mode read for that contact
         * includes the click.  Remaining events stay queued for the next
         * pump. */
        if (hle_android_native_button_pending()) {
            dt_trace("input-barrier-mid", wc3_direct_touch_pending(), 0);
            break;
        }
        Wc3DirectTouchEvent event;
        if (!wc3_direct_touch_pop(&event)) break;
        batch_events++;

#if WC3_DEBUG && WC3_DEBUG_INPUT
        /* Count contact starts, not the individual hover/tap events of one
         * gesture.  A TAP or LONG_PRESS without a preceding hover still
         * starts a contact, so a fast flick cannot escape the trace. */
        const int contact_start =
            event.kind == WC3_DIRECT_TOUCH_FIELD_HOVER ||
            event.kind == WC3_DIRECT_TOUCH_POINTER_DOWN ||
            event.kind == WC3_DIRECT_TOUCH_FOLLOW_START ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN ||
            event.kind == WC3_DIRECT_TOUCH_TAP ||
            event.kind == WC3_DIRECT_TOUCH_LONG_PRESS;
        const int contact_end =
            event.kind == WC3_DIRECT_TOUCH_TAP ||
            event.kind == WC3_DIRECT_TOUCH_LONG_PRESS ||
            event.kind == WC3_DIRECT_TOUCH_POINTER_UP ||
            event.kind == WC3_DIRECT_TOUCH_POINTER_CANCEL ||
            event.kind == WC3_DIRECT_TOUCH_HOLD_RELEASE ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_END ||
            event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_END;
        if (contact_start && !g_map_contact_open) {
            dt_map_note_contact("event", event.kind, event.pointer_id,
                                event.x, event.y, event.route, route);
        }
        if (contact_end) g_map_contact_open = 0;
#endif

        /* The input thread may have queued this event just before the game
         * left the map.  The context checks catch most transitions; the age
         * bound is the backstop when a map reload reuses the same UI/world
         * objects and the guest thread was blocked through the transition. */
        const uint64_t now_ms = dt_now_ms();
        if (now_ms && event.time_ms && now_ms > event.time_ms &&
            now_ms - event.time_ms > DT_EVENT_MAX_AGE_MS) {
            dt_trace("stale-event", event.kind, event.pointer_id);
            if (event.owner_role == WC3_DT_OWNER_CAMERA) {
                dt_camera_pan_reset();
            } else if (event.owner_role == WC3_DT_OWNER_CAMERA_SCROLL) {
                dt_camera_scroll_finish(c, 0);
            } else if (dt_is_field_drag_kind(event.kind)) {
                dt_field_reset(c);
            } else if (dt_is_native_pointer(event.kind)) {
                dt_state_reset(DT_RESET_STALE, c);
            }
            continue;
        }

        /* While CEscMenu is open the gesture set is exactly the main menu's:
         * key signals and raw native pointer phases.  Drop group chords,
         * semantic field/portrait events and stale minimap drag phases.  A
         * POINTER_CANCEL is still accepted so a gesture that was active when
         * the menu opened can release its native button. */
        if (pause_menu &&
            !wc3_dt_menu_event_allowed(event.kind, event.route)) {
            dt_trace("pause-menu-drop", event.kind, event.pointer_id);
            continue;
        }

        /* A key signal belongs to the binding layer, not to a touch route.
         * Run it before every semantic route gate so the D-pad keeps working
         * in menus and while another finger owns a gesture. */
        if (event.kind == WC3_DIRECT_TOUCH_KEY_SIGNAL) {
            dt_key_signal(c, event.pointer_id, event.route ? 1u : 0u);
            /* Escape or a menu key can open/close CEscMenu.  Refresh before
             * the next queued event so the new gesture set is in effect. */
            pause_menu = dt_pause_menu_sync();
            continue;
        }

        /* A chord is already resolved into one game action by the controls
         * layer.  Run it with the same route-independent priority as a key
         * signal; no modifier state is published for it. */
        if (event.kind == WC3_DIRECT_TOUCH_GROUP_SIGNAL) {
            dt_group_signal(c, event.pointer_id, event.route);
            continue;
        }

        /* A held first tap is only valid until the next gesture starts.
         * The tick above already yields to a non-empty queue, so a new
         * DOWN/TAP/HOVER that arrived while the replay was waiting must
         * cancel the stale tap instead of letting it run after the new
         * gesture.  A camera begin cancels it later, only after the camera
         * accepts the gesture. */
        if (g_field_click_pending &&
            wc3_dt_event_cancels_field_click(event.kind, 0)) {
            dt_trace("field-click-cancel", dt_bits(event.x),
                     dt_bits(event.y));
            g_field_click_pending = 0;
        }

        /* A queued command confirmation is only valid until the next touch
         * starts.  The command-card path resets it in its own DOWN handler;
         * field, minimap, portrait and menu gestures must do the same so a
         * new action cannot be followed by a stale confirmation click. */
        if (dt_command_target_pending() &&
            dt_event_starts_new_gesture(event.kind)) {
            dt_trace("cmd-target-cancel", event.kind, event.pointer_id);
            dt_command_target_reset();
        }

#if WC3_DEBUG && WC3_DEBUG_INPUT
        dt_log("event kind=%s(%u) ptr=%u n=%.4f,%.4f event_route=%s "
               "service_route=%s field=%d",
               dt_kind_name(event.kind), event.kind, event.pointer_id,
               event.x, event.y, dt_route_name(event.route),
               dt_route_name(route), dt_field_contains(event.x, event.y));
#endif

        if (event.kind == WC3_DIRECT_TOUCH_HOLD_RELEASE) {
            /* A portrait hold ends even if the UI moved to a menu: the
             * release only needs the current camera, not the semantic
             * context. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (event.kind == WC3_DIRECT_TOUCH_FIELD_HOVER) {
            /* Give the game's targeting cursor the tap point while the
             * finger is still down.  Earlier traces show the first release
             * after a command card resolving against the card's cursor and
             * only the next contact confirming, so the mode has to see this
             * contact as a hover before its click.  Select mode ignores the
             * event; its semantic path has no native cursor.  When the tap
             * already left the queue, stop here: the click must be a later
             * message than the hover. */
            if (ctx.ui && ctx.world && dt_field_target_active(c, &ctx)) {
#if WC3_DEBUG && WC3_DEBUG_INPUT
                wc3_hle_direct_touch_probe_mark("field-hover-pre",
                                                dt_bits(event.x),
                                                dt_bits(event.y));
#endif
                hle_android_mouse_move(event.x, event.y);
                dt_trace("field-target-hover", dt_bits(event.x),
                         dt_bits(event.y));
#if WC3_DEBUG && WC3_DEBUG_INPUT
                wc3_hle_direct_touch_probe_mark("field-hover-post",
                                                dt_bits(event.x),
                                                dt_bits(event.y));
#endif
                if (wc3_direct_touch_pending() != 0) {
                    dt_trace("field-target-hover-barrier",
                             wc3_direct_touch_pending(), 0);
                    break;
                }
            }
        } else if (event.owner_role == WC3_DT_OWNER_CAMERA ||
                   event.owner_role == WC3_DT_OWNER_CAMERA_SCROLL) {
            /* Camera events are independent of the semantic route and of the
             * target-mode gesture owned by another finger. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (dt_is_field_drag_end(event.kind)) {
            /* The END only releases a native mouse button.  It must run even
             * if the game changed context between BEGIN and END; otherwise
             * the button would stay latched. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (dt_is_field_drag_kind(event.kind)) {
            /* Once BEGIN has pressed the native button, keep feeding MOVE to
             * that drag even if the button changed the active mode and the
             * route now reads NATIVE.  A new field gesture during target or
             * a transient mode is a target gesture, not a camera/selection
             * drag; its END posts the native click pair. */
            const int target_begin =
                !dt_field_drag_active() &&
                event.route == WC3_DIRECT_TOUCH_ROUTE_FIELD &&
                (event.kind == WC3_DIRECT_TOUCH_FIELD_CAMERA_BEGIN ||
                 event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_BEGIN ||
                 event.kind == WC3_DIRECT_TOUCH_FIELD_SELECT_DRAG_BEGIN) &&
                dt_field_target_active(c, &ctx);
            if (target_begin ||
                wc3_dt_field_drag_keep(route, dt_field_drag_active())) {
                dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
            } else {
                dt_trace("field-drag-drop", event.kind, event.pointer_id);
                dt_field_reset(c);
            }
        } else if (dt_is_native_pointer(event.kind)) {
            /* Native UI input is independent of the semantic context: menus,
             * loading screens, HUD and targeting all use it. */
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (event.route == WC3_DIRECT_TOUCH_ROUTE_PORTRAIT) {
            /* Portrait follow/release resolves against the portrait's
             * displayed unit, not the field pick.  It still needs the
             * in-game context; in a menu the event belongs to the previous
             * map. */
            if (ctx.ui && ctx.world) {
                dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
            } else {
                dt_trace("portrait-drop", event.kind, event.pointer_id);
            }
        } else if (route == WC3_DIRECT_TOUCH_ROUTE_FIELD) {
            dt_dispatch(c, &ctx, route, pause_menu, &event, width, height);
        } else if (event.kind == WC3_DIRECT_TOUCH_TAP &&
                   event.route == WC3_DIRECT_TOUCH_ROUTE_FIELD) {
            /* The recognizer classified the contact on the physical FIELD
             * route, but the live semantic route is not select.  Resolve it
             * once, on this release: map-load -> separate replay;
             * target/transient/menu -> native click; no UI -> drop. */
            dt_field_release_tap(c, &ctx, route, pause_menu, &event, width,
                                 height);
        } else if (route == WC3_DIRECT_TOUCH_ROUTE_NATIVE) {
            /* A semantic event that was not a field TAP still has a native
             * recipient (menu/HUD/targeting).  Let the native click handler
             * consume it instead of losing the contact. */
            dt_trace("semantic-native", event.kind, event.pointer_id);
            dt_native_click(&event);
        } else {
            /* Not in game: the controls layer already routes menus as native
             * pointer phases, so a semantic event here belongs to a stale
             * map/menu transition. */
            dt_trace("semantic-drop", event.kind, event.pointer_id);
        }

        /* A context probe is pure guest-memory reads: no dispatch, no
         * readiness guest calls.  Run it for every event so a transition
         * during a long drag still aborts this batch exactly as before. */
        DtContext probe;
        memset(&probe, 0, sizeof probe);
        (void)dt_context(&probe);
        /* In pause dt_ready_route() intentionally returns a zero semantic
         * context, while the live UI/world remains readable under the panel.
         * Comparing the two would report a context switch for every pause
         * event, reset the gesture state and cancel the native DOWN that was
         * just armed: the guest would see the hover move and no click.  The
         * menu is a native overlay, so the live world is not a new context
         * until the menu closes and the normal route returns. */
        const int context_switch =
            wc3_dt_context_switch_relevant(pause_menu) &&
            (probe.ui != ctx.ui || probe.world != ctx.world);

        /* Re-evaluate readiness after events that can post a click or change
         * the input mode.  A semantic action can enter targeting or load a
         * map; a native click can dismiss a modal or start a cinematic.
         * MOVE/HOVER/FOLLOW_START never do, so they keep the cached route. */
        if (context_switch || probe.mode != ctx.mode ||
            dt_event_can_change_mode(event.kind)) {
            /* A native click can open or dismiss the pause menu.  Refresh
             * the gesture set before the next queued contact. */
            pause_menu = dt_pause_menu_sync();
            DtContext next_ctx;
            memset(&next_ctx, 0, sizeof next_ctx);
            dt_pump_routes(c, &next_ctx, pause_menu, &route, &physical);
            g_service_field_ready = route == WC3_DIRECT_TOUCH_ROUTE_FIELD;
            dt_publish_service_route(route, physical);
            /* Do not cancel the drag that the event just started/continued. */
            if (!wc3_dt_field_drag_keep(route, dt_field_drag_active())) {
                dt_field_reset(c);
            }

            if (context_switch) {
                dt_trace("batch-context-change", ctx.ui ^ next_ctx.ui,
                         ctx.world ^ next_ctx.world);
                if (next_ctx.ui) g_last_ui = next_ctx.ui;
                if (next_ctx.world) g_last_world = next_ctx.world;
                dt_state_reset(DT_RESET_FULL, c);
                break;
            }
            ctx = next_ctx;
        } else {
            /* Same UI/world/mode; adopt the cheaply refreshed pointers. */
            ctx = probe;
        }
    }

    /* One native camera update per camera finger with a pending point.  The
     * updates are coalesced per batch, so a 120 Hz touch stream does not
     * become 120 guest dispatches per pump.  No host lock is held and no
     * mouse message is posted. */
    dt_camera_pan_apply(c, &ctx, width, height);
    dt_camera_scroll_apply(c, &ctx, width, height);
    dt_minimap_camera_apply(c, width, height);

    /* A native click can dismiss a modal or open a menu; refresh the frames
     * once at the end of the batch so the input thread sees the new UI.  An
     * empty batch cannot change the frames between the start-of-pump snapshot
     * and this point, so skip the identical second publish. */
    if (batch_events) {
        uint32_t final_ui = 0;
        if (dt_guest_readable(DT_UI_GLOBAL, 4u)) {
            final_ui = wc3_rd32g(DT_UI_GLOBAL);
        }
        dt_snapshot_all(final_ui, width, height);
#if WC3_DEBUG && WC3_DEBUG_INPUT
        ++dt_c6_snaps;
        dt_trace_snapshots("final");
#endif
    }

    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
}

#ifdef WC3_DT_TEST_HOOKS
/*
 * Host-test entry point for the production smart-order decision.  It takes the
 * selection snapshot as plain scalars so the test does not need the private
 * DtSelectionSnapshot layout, then runs the same dt_smart_decide() the tap and
 * long-tap executors call.  Compiled only into the host test.
 */
Wc3DtDecision wc3_dt_test_smart_decide_count(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t count, uint32_t target_unit)
{
    /* Each host scenario resets the guest bump allocator, so a scratch area
     * cached by an earlier scenario can overlap the new scene.  Drop it here;
     * the next allocation is placed after the scene's own objects. */
    dt_scratch_invalidate();
    DtSelectionSnapshot selection;
    memset(&selection, 0, sizeof selection);
    selection.selection = selection_id;
    selection.primary = primary;
    selection.nonempty = nonempty;
    selection.controlled = controlled;
    selection.count = count;
    return dt_smart_decide(c, &selection, target_unit);
}

Wc3DtDecision wc3_dt_test_smart_decide(
    CPU *c, uint32_t selection_id, uint32_t primary,
    int nonempty, int controlled, uint32_t target_unit)
{
    return wc3_dt_test_smart_decide_count(
        c, selection_id, primary, nonempty, controlled, 1u, target_unit);
}

/*
 * Host-test entry point for the unit-order leg.  The target is the raw CUnit
 * the tap resolver picked; the native event init and 0x6F394B90 are supplied
 * by the host stubs.  This returns exactly what dt_execute_plan() sees, so a
 * test can pin the executor's interpretation of the native handler return.
 */
uint32_t wc3_dt_test_tap_unit_order(CPU *c, uint32_t mode, uint32_t scratch,
                                    uint32_t object, uint32_t candidate)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mode = mode;
    return dt_order_unit(c, &ctx, scratch, object, 0u, candidate,
                         0u, 0u, 0u);
}

int wc3_dt_test_tap_unit_uses_native_fallback(uint32_t accepted)
{
    return dt_unit_order_result(accepted) == DT_ORDER_FALLBACK;
}

/*
 * Host-test entry points for the direct attack point order.  The first calls
 * the same seven-argument wrapper the executor uses; the second exercises the
 * final controlled-selection guard with a live manager/player/selection scene.
 */
void wc3_dt_test_order_attack_point(CPU *c, uint32_t mode,
                                    uint32_t wx_bits, uint32_t wy_bits)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mode = mode;
    dt_order_attack_point(c, &ctx, wx_bits, wy_bits);
}

/* Host-test entry point for the native point-order flag word.  The scenario
 * drives the selection/primary/group predicates through the lifted-stub
 * knobs and pins the exact bits the direct attack call must carry. */
uint32_t wc3_dt_test_point_order_flags(CPU *c, uint32_t mode, uint32_t manager)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.mode = mode;
    ctx.manager = manager;
    return dt_point_order_flags(c, &ctx);
}

int wc3_dt_test_attack_selection_allowed(CPU *c, uint32_t manager)
{
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.manager = manager;
    return dt_attack_selection_allowed(c, &ctx, NULL);
}

/*
 * Host-test entry point for the shared plan executor.  The caller supplies a
 * live UI/world scene and the plan fields; the native pick, order and marker
 * calls are supplied by the host stubs.  This is the same dt_execute_plan()
 * used by tap and long tap, including the execution-time right pick for a
 * terrain smart order.
 */
int wc3_dt_test_execute_plan(
    CPU *c, uint32_t ui, uint32_t world, uint32_t manager, uint32_t mode,
    int action, int target_kind, uint32_t target_wx, uint32_t target_wy,
    float x, float y, uint32_t width, uint32_t height)
{
    dt_scratch_invalidate();
    DtContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ui = ui;
    ctx.world = world;
    ctx.manager = manager;
    ctx.mode = mode;

    Wc3DtActionPlan plan;
    memset(&plan, 0, sizeof plan);
    plan.action = (Wc3DtGestureAction)action;
    plan.target.kind = (Wc3DtCachedTargetKind)target_kind;
    plan.target.wx = target_wx;
    plan.target.wy = target_wy;
    plan.x = x;
    plan.y = y;

    Wc3DirectTouchEvent release;
    memset(&release, 0, sizeof release);
    release.pointer_id = 1;
    release.x = x;
    release.y = y;
    return (int)dt_execute_plan(c, &ctx, &plan, &release, width, height);
}
#endif

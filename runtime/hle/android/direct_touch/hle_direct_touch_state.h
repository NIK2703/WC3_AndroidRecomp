/* State, native-click and map-probe helpers for hle_direct_touch.c.
 * Moved verbatim out of hle_direct_touch.c to keep its source under R4;
 * include it where the block used to sit, in the original order. */
#ifndef WC3_HLE_ANDROID_DIRECT_TOUCH_STATE_H
#define WC3_HLE_ANDROID_DIRECT_TOUCH_STATE_H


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
/* 0x6F1F1AE0 is the CItem validator (class 0x6974656D): same ref-owned
 * out-slot contract as the CUnit validator.  It takes its own reference and
 * writes the raw CItem to the guest dword at ecx, or zero on refusal. */
#define DT_FN_VALIDATE_ITEM    0x6F1F1AE0u
/* 0x6F394840 is the native object-order handler.  It takes ecx = CSelectMode*,
 * stack arguments (object, event), returns eax (0/1) and uses ret 8.  The
 * event is only read for its world point at +0x1C/+0x20/+0x24. */
#define DT_FN_OBJECT_ORDER     0x6F394840u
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
/* Native ability class ids queried through the same GetAbilityByClass walk.
 * Amov is the direct move-ability slot [CUnit+0x1EC].  Avul is the
 * invulnerability ability.  ASbs is the base class of the whole native
 * selling family: only Asei and Asel are registered below it, and their
 * descendants (Amai, Asid, Asud) are the item/hero/unit sell abilities. */
#define DT_CLASS_ABILITY_MOVE          0x416D6F76u /* Amov */
#define DT_CLASS_ABILITY_INVULNERABLE  0x4176756Cu /* Avul */
#define DT_CLASS_ABILITY_SELL_BASE     0x41536273u /* ASbs */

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
 * 12-unit gameplay cap.  A group slot can hold 24 or 40 units in the explicit
 * debug-only selection lab build (WC3_SELECTION_CAP=24|40); the product
 * selection=off build never produces more than 12 members, and rejecting
 * counts above 12 in the lab profile made a Shift+digit merge silently fall
 * back to a plain store. */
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
/* Validator out-slots: CUnit at 0x40, debug probe at 0x44, CItem at 0x48.
 * 0x4C..0x4F stays unused before the selection event at 0x50. */
#define DT_PROBE_OFFSET 0x44u
#define DT_ITEM_OFFSET  0x48u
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
static uint32_t dt_world_global_fallback(void)
{
    if (dt_guest_readable(DT_WORLD_GLOBAL, 4u)) {
        const uint32_t world = wc3_rd32g(DT_WORLD_GLOBAL);
        if (world) return world;
    }
    return 0;
}

static uint32_t dt_world_from_ui(uint32_t ui)
{
    if (ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) {
        const uint32_t world = wc3_rd32g(ui + DT_UI_WORLD_FRAME);
        if (world) return world;
    }
    return dt_world_global_fallback();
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
static int dt_pause_menu_from_ui(uint32_t ui, int ui_window_ok);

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

/* Fill a probe from the caller's resolved UI facts.  ui_global_ok is
 * whether DT_UI_GLOBAL was readable and ui_window_ok says whether
 * [ui, DT_UI_WORLD_FRAME + 4) was already committed; a true window result is
 * monotone and skips the repeated host range query, while a false result is
 * revalidated exactly as before. */
static void dt_ui_probe_from_known_window(DtUiProbe *probe, uint32_t ui,
                                          int ui_global_ok, int ui_window_ok)
{
    if (!probe) return;
    memset(probe, 0, sizeof *probe);
    if (!ui_global_ok) return;
    probe->ui_global_ok = 1;
    probe->ui = ui;
    if (!ui) return;
    if (!ui_window_ok &&
        !dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u)) {
        return;
    }

    probe->ui_ok = 1;
    probe->select_mode = wc3_rd32g(ui + DT_UI_SELECT_MODE);
    probe->click_gate = wc3_rd32g(ui + DT_UI_CLICK_GATE) != 0;
    /* The range check above already covers CGameUI+0x3BC; revalidating it
     * through dt_world_from_ui() repeated the same host query. */
    probe->world = wc3_rd32g(ui + DT_UI_WORLD_FRAME);
    if (!probe->world) probe->world = dt_world_global_fallback();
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

static void dt_ui_probe_from_ui(DtUiProbe *probe, uint32_t ui,
                                int ui_window_ok)
{
    if (!probe) return;
    if (!ui_window_ok) {
        ui_window_ok = ui && dt_guest_readable(ui, DT_UI_WORLD_FRAME + 4u);
    }
    dt_ui_probe_from_known_window(probe, ui, 1, ui_window_ok);
}

static void dt_ui_probe(DtUiProbe *probe)
{
    if (!probe) return;
    memset(probe, 0, sizeof *probe);
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return;
    dt_ui_probe_from_ui(probe, wc3_rd32g(DT_UI_GLOBAL), 0);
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

/* Physical route snapshot reusing the caller's DT_UI_GLOBAL read.  The idle
 * pump already resolved ui, whether the global was readable, and whether
 * [ui, DT_UI_WORLD_FRAME + 4) is committed for its world lookup; passing them
 * avoids repeating the same g_va_lock queries in the pause check and probe. */
static Wc3DirectTouchRoute dt_route_snapshot(uint32_t ui, int ui_global_ok,
                                             int ui_window_ok)
{
    if (ui_global_ok && dt_pause_menu_from_ui(ui, ui_window_ok))
        return WC3_DIRECT_TOUCH_ROUTE_MENU;
    DtUiProbe probe;
    dt_ui_probe_from_known_window(&probe, ui, ui_global_ok, ui_window_ok);
    return dt_route_snapshot_from_probe(&probe, 0);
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
        !wc3_guest_ok_fast(g_scratch_area, DT_SCRATCH_AREA)) {
        const uint32_t area = hle_guest_alloc(DT_SCRATCH_AREA);
        if (!area || !wc3_guest_ok_fast(area, DT_SCRATCH_AREA)) return 0;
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
static int dt_pause_menu_from_ui(uint32_t ui, int ui_window_ok)
{
    if (!ui ||
        (!ui_window_ok &&
         !dt_guest_readable(ui, DT_UI_ESC_MENU + 4u))) {
        return 0;
    }
    const uint32_t esc = wc3_rd32g(ui + DT_UI_ESC_MENU);
    if (!esc || !dt_guest_readable(esc, DT_ESC_MENU_PANEL + 4u)) return 0;
    const uint32_t panel = wc3_rd32g(esc + DT_ESC_MENU_PANEL);
    if (!panel || !dt_guest_readable(panel, DT_ESC_MENU_PAUSED + 4u)) return 0;
    return wc3_rd32g(panel + DT_ESC_MENU_PAUSED) != 0;
}

static int dt_pause_menu_active(void)
{
    if (!dt_guest_readable(DT_UI_GLOBAL, 4u)) return 0;
    return dt_pause_menu_from_ui(wc3_rd32g(DT_UI_GLOBAL), 0);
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
static int dt_target_mode_live(uint32_t ui, int ui_window_ok)
{
    if (!ui ||
        (!ui_window_ok &&
         !dt_guest_readable(ui, DT_UI_CAMERA_MODE + 4u))) {
        return 0;
    }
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


#endif /* WC3_HLE_ANDROID_DIRECT_TOUCH_STATE_H */

# Tap / long-tap action evidence

This directory holds the scenario manifests for the tap/long-tap action
contract.  The action table itself is pure C in
`runtime/hle/android/direct_touch/hle_direct_touch_smart_order.h`.  The contract test is
`tests/direct_touch_action_contract_test.c`; `tools/run_tests.py` exposes it as
`direct_touch_action_contract`.

## Burrow fullness scope

By explicit user decision on 2026-12-01, accounting for whether an Orc Burrow
is full or roomy is no longer a requirement of this gate.  The old
`burrow_peon_full_tap` and `burrow_peon_room_tap` manifests are retained under
`retired/` as historical evidence, but they are not loaded by the generator
and are not counted as passing or blocked scenarios.

The action-contract gate therefore covers the pure policy matrix and the
native Cargo fact mapping.  The separate production and lifted tests still
exercise the capacity path as a best-effort implementation; that path is not
a prerequisite for this contract.

## Trace-only capacity state

New traces also print `cargo_capacity=full|roomy|unknown` on the
`target-native` and `smart decision` lines.  It is a diagnostic classification
of the raw Cargo facts, not a policy input: `full` means the checked `0x36`
or `0xBC` shape, `roomy` means an accepted selected-slot or zero-gated
`0xDD/-1` shape, and everything else is `unknown`.  The action decision still
comes only from the mapped `cargo_answer`.

## Live empty-Burrow regression

The 2026-12-01 post-install trace at
`traces/burrow_peon_empty_live_20261201.txt` captures a selected-worker tap on
an empty Orc Burrow.  The Cargo query returned `raw=0`, `slot_ret=0`,
`slot_out=0`, `queried=1`; the installed build consequently observed
LOW/SELECT/ORDER instead of the required HIGH/ORDER/SELECT.

That evidence is stored under `regressions/`, not `scenarios/`, because the
action-contract guard correctly refuses to certify raw-zero evidence as
roomy.  `tools/dt_live_empty_burrow_fixture.py` verifies the trace hash,
evidence and observed action, then emits a one-row regression fixture.
`tests/direct_touch_live_empty_burrow_test.c` asserts the required
HIGH/ORDER/SELECT behavior.  The implementation accepts the queried raw-zero
fast path because the user retired separate fullness accounting; checked
full results still refuse.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_live_empty_burrow
```

It is not counted as a passing action-contract scenario.

## Live Cargo-Hold Burrow regression

The 2026-12-02 device trace at
`build/device_dt_trace_burrow_20261202.txt` captures two taps on the same Orc
Burrow (`otrb`, target type `6F747262`) with five and then four peons
selected.  The Burrow's real Cargo Hold validator `6F5823F0` returns the
empty-hold shape `raw=0xDD`, `slot_ret=0xDD`, `slot_out=-1`, `queried=1`,
with `source_gate=1/0` and `source_mask=00149646`.  The target's `+0x260`
unit query answers `0xDD` for this source, the native ground/building branch.
The installed build incorrectly treated every nonzero answer as an airship
source refusal and observed LOW/SELECT/ORDER.  The required behavior is
HIGH/ORDER/SELECT: a short tap loads the selected peons, a long tap selects
the Burrow.

This is separate from the historical raw-zero Burrow row above.  The current
Cargo Hold path uses the empty-candidate `0xDD/-1` shape, not raw zero.  Both
captured taps are stored under `regressions/`;
`tools/dt_live_burrow_cargohold_fixture.py` verifies the selected unit
identities, classes, flags, nodes, the named Cargo Hold ability, target type,
native answers and the observed LOW/SELECT/ORDER decision.  The test
`tests/direct_touch_live_burrow_cargohold_test.c` requires
HIGH/ORDER/SELECT.  The policy now accepts `0xDD` as the native
ground/building branch while keeping `0xDC` as the airship invalid-source
marker, so a valid Burrow load is not rejected as an invalid airship source.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_live_burrow_cargohold
```

## Live Moon Well regression

The 2026-12-01 post-install trace at
`traces/moonwell_archer_heal_live_20261201.txt` captures a tap by a selected
archer on an allied Moon Well.  The user reports that the archer was damaged;
the trace does not record HP, so the damage itself is not claimed as a trace
fact.  The excerpt does prove one controlled selection, target kind UNIT with
rawcode `656D6F77` (`emow`, Moon Well), target unit answer `0`, descriptor
answer `0`, no Cargo query, and the named Replenish validator `0x6F6261F0`
on the Moon Well ability's `+0x2FC` slot.  The installed build observed
LOW/SELECT/ORDER instead of the required HIGH/ORDER/SELECT.

The required behavior is that a short tap sends the selected archer to the
Moon Well and a long tap selects the well.  `tools/dt_live_moonwell_fixture.py`
verifies the trace hash, the Moon Well rawcode, the selected/target identity,
the native answers, the named Replenish validator, and the observed action
before emitting the one-row fixture.  It requires `replenish_status=OK` and
`replenish_answer=0`.  `tests/direct_touch_live_moonwell_test.c` asserts the
required contract.

The production policy allowlists only the named wrapper `0x6F6261F0`; it does
not treat the generic `0xDC + unit 0 + descriptor 0` shape as executable.
That generic shape is shared by ordinary-unit and building taps and stays
`LOW/SELECT/ORDER`.  The target's `+0x260` query already ran the wrapper, so
the ability walk only proves applicability and copies the captured answer
into the Replenish evidence instead of calling the wrapper twice.  The
production test also covers the wrapper's accept and `0xDD` refusal paths.

It remains under `regressions/`, not `scenarios/`, because it is a live user
failure and the action-contract generator must not certify the generic shape
as roomy or executable.  The regression now passes.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_live_moonwell
```

## Live Tree of War regression

The 2026-12-01 post-install trace at
`traces/eaom_wisps_undamaged_live_20261201.txt` captures a controlled wisp
selection tapping an `eaom` Tree of War.  The user reports the target is
undamaged; the excerpt does not record HP, so the regression does not claim a
health fact.  It pins the device-proven failure: the target's smart query
returns `0xDC/1`, the generic unit and descriptor validators answer `0`, and
the installed build observed HIGH/ORDER/SELECT.

The cargo line identifies the false accept:

```text
cargo ability=6486D354 vt=6FADB5A4 validator=6F4965D0 known=1
```

`6FADB5A4` is the `CAbilityAttack` vtable.  The real `CAbilityCargoHold`
vtable is `6FAE2D68`; its `+0x2FC` validator is `6F5823F0`, while
`6F4965D0` is the Attack validator.  The installed build matched the Attack
address and lifted the tap to an order.  The required action is
LOW/SELECT/ORDER.

`tools/dt_live_eaom_fixture.py` verifies the excerpt, source trace hash,
parsed facts and observed action, then emits a one-row regression fixture.
The fixture records `cargo_class=OTHER` from the captured Attack ability.
`tests/direct_touch_live_eaom_test.c` asserts that the policy ignores that
non-Cargo answer and refuses the target.  It failed before the class gate and
now guards the fix; the old device trace remains the `observed` evidence.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_live_eaom
```

## Live airship boarding regression

The 2026-12-01 over-permissive trace at
`build/device_dt_trace_airship_invalid_20261201.txt` captures four
controlled, LOW-selection taps on the same `nzep` airship.  The sources are
`64DC3394` (A), `64DC1804` (B), `64DC70D4` (C) and `64DB6354` (D).  A and C
answer the target's `+0x260` unit query with `unit_answer=0` and
`unit_flag=0`; B and D answer `0xDC` and `unit_flag=1`.  The selected unit
flags are pinned too: A `0x1240`, B `0x1001`, C `0x0201`, D `0x11201`.

In every row the named Cargo Hold validator `0x6F5823F0` was asked once and
`L_6F4968E0` returned the empty-candidate B80 shape `raw=0xDD`,
`slot_ret=0xDD`, `slot_out=-1` with `queried=1`, `source_gate=1/0` and a
distinct source mask.  The installed build ignored the unit answer and
observed HIGH/ORDER/SELECT for all four, so invalid units and buildings also
ordered boarding.  The required contract is per row:

- valid A/C: HIGH/ORDER/SELECT (tap orders boarding, long tap selects);
- invalid B/D: LOW/SELECT/ORDER (tap selects, long tap orders).

`L_6F4968E0` returns the same `0xDD/-1` shape from its source-gate early
refusal, before B80 runs.  The empty-hold accept is therefore conditional:
it requires a queried `raw=0xDD`, `slot_ret=0xDD`, `slot_out=-1` result, a
captured source gate that is known zero, and a target unit answer that
accepts the selected source: `0` is the ability path and `0xDD` is the
ground/building path (the Orc Burrow row); `0xDC` is the captured airship
invalid-source marker.  An unknown or nonzero gate stays a refusal, and so
does a refused source.  A failed native unit query
also refuses: the raw query wrapper leaves its result at 0 on failure, so
the adapter's FAILED status, not the zero answer, is authoritative there.
The separate raw-zero accept
remains the queried `raw=0`, `slot_ret=0`, `slot_out=0` or `1` result, which
keeps the empty-Burrow boarding path working; the raw-zero shape is not
gated by the airship's ambiguous empty-hold rule.

`tools/dt_live_airship_fixture.py` verifies all four excerpts, their source
trace hashes, the selected source rawcodes/classes/flags/masks, the airship
rawcode, the Cargo facts and the captured over-permissive action, then emits
a four-row fixture.  `tests/direct_touch_live_airship_test.c` asserts the
per-row behavior: A/C must be an execution accept with HIGH/ORDER/SELECT,
B/D must be REFUSE with LOW/SELECT/ORDER, and the observed HIGH/ORDER/SELECT
bug stays visible.  D's captured `selection_result=0` is accepted alongside
the `0xDC` marker used by the other rows.

It stays separate from the action-contract generator because it is a live
user failure, not a certified policy row.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_live_airship
```

## Live neutral mine regression

The 2026-12-02 trace at
`traces/neutral_mine_worker_tap_20261202.txt` captures a worker tap on a
neutral `ngol`.  The selection query returned `0/0` with `move=0` and
`rally/patrol=0xDD`; the target was a full-health repairable structure with
unit/descriptor answers `0xDD`.  The installed build observed LOW/SELECT/ORDER
because a target-health heuristic demoted the ability path.  The required
contract is HIGH/ORDER/SELECT.

The trace excerpt is evidence only, not an action-contract manifest: the
generic action fixture cannot model target health, and inventing a selection
override would falsify the observed row.  The production test reproduces the
exact shape and varies target owner across all 16 slots; it also checks that
the target query and target health are never called on HIGH.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_production
```

## Target-order inventory and cargo-kind gate

The lifted fixture now executes the native ability `+0x308` getters and
pins the target-initiated order ids (CargoLoad, CargoDrop, ManaBattery,
Couple, Replenish, MeatLoad, Possession and the rest).  The production
Cargo adapter still asks the resolved smart order `0xD000F`; those ids are
inventory and test evidence, not decision inputs.

CargoHold, Bunker and EntangleCargo share `+0x2FC=0x6F5823F0` and answer
`0` from `+0x308` (unit cargo).  MeatCargo and DevourCargo share the same
validator but answer `1` (corpse/enemy cargo).  The adapter now requires
the native `+0x308` answer `0` before the capacity helper, so a living
selected unit cannot board a Meat Wagon.  This is a behavioral probe, not
a rawcode, vtable, class or owner list.  Couple and Sacrifice stay
source-initiated and are covered as refusals.

The production tests now use the real `+0x308` getters, not a test stub:
CargoHold/Bunker/EntangleCargo answer `0`, MeatCargo/DevourCargo answer
`1`, and a missing or unreadable getter is a refusal.  The foreign-validator negatives
put the real unit-cargo getter in the `+0x308` slot on purpose, so a
future validator-whitelist regression cannot hide behind a missing probe.
A three-ability scene puts non-cargo abilities before and after CargoHold,
matching the real Burrow shape where CargoHold is in the middle of the list.
`CargoLoad`'s `0xD004E` is still inventory-only: it is target-lift for the
order table, but its `0x6F582560` validator is not Cargo Hold evidence.
The `Slo2`-only refusal is a conservative boundary, not a claim that any
shipped unit has only that ability.  Garbage target and source rawcodes
must leave the same CargoHold decision, so a hidden rawcode whitelist is
caught.  The tap executor test also pins the native unit-event target and
right-button value, not just the call count.

These host tests prove the decision and native getter/validator contract.
The target unit, selected source and ability objects deliberately use
separate vtables; a wrong-object read (target instead of source, unit instead
of ability) changes behavior and fails the row.  They are not current device
evidence.  The stored live traces were
captured from the installed build and preserve its observed answer; a
fresh `files/dt_trace.txt` still requires an approved debug build and
manual taps.

Run it separately:

```sh
python3 tools/run_tests.py --test direct_touch_lifted
python3 tools/run_tests.py --test direct_touch_production
```

## Scenario rules

Each `scenarios/*.json` file is either `device` or `policy` provenance.

A `device` scenario must contain:

- `trace_excerpt`: a path under this directory, checked by SHA-256;
- `source_trace` and `source_sha256`: the original trace identity;
- `source_lines`: the excerpted line numbers;
- `app_sha256`: the installed APK hash for a complete trace;
- `evidence`: facts that must agree with the excerpt.

The generator does not trust the manifest blindly.  It parses the excerpt and
checks `controlled`, `selection`, `selection_result`, `target_kind`, adapter
statuses and answers, Cargo raw/slot facts, and the observed priority/actions.
A complete device scenario whose evidence disagrees with the excerpt fails
before the C test runs.

A scenario with `complete: false` is reported as `BLOCKED`.  It never counts
as a pass; the reason is written to `provenance.blocked_reason`.

## Identifiability

Two complete device scenarios with different expected actions may not have the
same semantic evidence vector.  If they do, the generator fails with an
"unidentifiable" error.  The fix is a better device fact or a changed game
requirement, not another hand-written answer.

The old full/roomy Burrow pair is retired under `retired/` because the user
removed the fullness requirement from this gate.  No complete device scenario
is currently loaded by the action-contract generator; the live empty-Burrow,
Moon Well, Tree of War and airship regressions are separate gates.  The
empty-Burrow regression passes with the accepted raw-zero fast path; the Moon
Well regression passes via the named Replenish adapter; the Tree of War
regression passes by ignoring an Attack ability that is not Cargo Hold; the
airship regression passes by accepting a zero-gated empty Cargo hold.  These
regressions do not change the generic `0xDC + unit 0 + descriptor 0` policy
rows.  If a future device Burrow requirement is added back, it must come with
a fresh checked trace and a real semantic discriminator.

## Commands

```sh
python3 tools/dt_action_fixture.py
python3 tools/dt_action_fixture.py --check
python3 tools/run_tests.py --test direct_touch_action_contract
```

The first command writes `build/host/dt_action_fixture.h`; the second runs the
generator, compiles the test, and executes it.

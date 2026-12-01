# Tap / long-tap action evidence

This directory holds the scenario manifests for the tap/long-tap action
contract.  The action table itself is pure C in
`runtime/hle/android/hle_direct_touch_smart_order.h`.  The contract test is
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
is currently loaded by the action-contract generator; the live empty-Burrow
and Moon Well regressions are separate.  The empty-Burrow regression passes
with the accepted raw-zero fast path; the Moon Well regression passes via the
named Replenish adapter.  Neither regression changes the generic
`0xDC + unit 0 + descriptor 0` policy rows.  If a future device Burrow
requirement is added back, it must come with a fresh checked trace and a real
semantic discriminator.

## Commands

```sh
python3 tools/dt_action_fixture.py
python3 tools/dt_action_fixture.py --check
python3 tools/run_tests.py --test direct_touch_action_contract
```

The first command writes `build/host/dt_action_fixture.h`; the second runs the
generator, compiles the test, and executes it.

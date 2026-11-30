# Tap / long-tap action evidence

This directory holds the device evidence and scenario manifests for the
tap/long-tap action contract.  The contract is:

- a roomy Orc Burrow tap issues a smart order;
- a full Orc Burrow tap selects the Burrow;
- the long tap uses the complementary action.

The action table itself is pure C in
`runtime/hle/android/hle_direct_touch_smart_order.h`.  The contract test is
`tests/direct_touch_action_contract_test.c`; `tools/run_tests.py` exposes it as
`direct_touch_action_contract`.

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

Currently the full-Burrow trace is complete.  The retained roomy trace predates
raw/slot logging and is blocked, so the full/roomy pair cannot be proven
distinguishable yet.  The contract test therefore stays red on the full row:

```
actual=HIGH/ORDER/SELECT expected=LOW/SELECT/ORDER observed=HIGH/ORDER/SELECT
```

That is the intended state until a genuine native roomy/full discriminator is
captured.

## Commands

```sh
python3 tools/dt_action_fixture.py
python3 tools/dt_action_fixture.py --check
python3 tools/run_tests.py --test direct_touch_action_contract
```

The first command writes `build/host/dt_action_fixture.h`; the second runs the
generator, compiles the test, and executes it.

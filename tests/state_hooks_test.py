#!/usr/bin/env python3
"""T0: pinned state-hook table, lifter emission and generated C header."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools" / "lift"))

from capstone import CS_ARCH_X86, CS_MODE_32, Cs  # noqa: E402
import check_upstream  # noqa: E402

EXPECTED_NAMES = [
    "cgameui_created", "cgameui_seen", "cgameui_destroyed",
    "pause", "gameover", "gameover_cleared",
    "cinematic_enter_timed", "cinematic_enter_instant",
    "cinematic_leave_timed", "cinematic_leave_instant",
    "interface_timed_complete",
]


def host_tool() -> Path:
    base = Path(os.environ.get("WC3_LIFT_TOOLS",
                               ROOT / "build" / "lift-tools"))
    suffix = ".exe" if os.name == "nt" else ""
    return base / f"gen_state_hooks{suffix}"


def main() -> int:
    tool = host_tool()
    if not tool.is_file():
        print("state_hooks: unavailable (gen_state_hooks tool missing)")
        return 2
    game_dir = os.environ.get("WC3_GAME_DIR", r"E:\Games\Warcraft III")
    game_dll = Path(game_dir) / "game.dll"
    if not game_dll.exists():
        print("state_hooks: unavailable (game.dll fixture missing)")
        return 2
    table = ROOT / "config" / "state_hooks.1.27b.json"

    dump = subprocess.run(
        [str(tool), "--table", str(table), "--dump-json"],
        capture_output=True, text=True,
    )
    if dump.returncode != 0:
        print((dump.stderr or dump.stdout).strip())
        return 1
    hooks = json.loads(dump.stdout)
    if [h["name"] for h in hooks] != EXPECTED_NAMES:
        print("state_hooks: unexpected hook names")
        return 1

    verify = subprocess.run(
        [str(tool), "--table", str(table), "--verify-image", str(game_dll)],
        capture_output=True, text=True,
    )
    if verify.returncode != 0:
        print((verify.stderr or verify.stdout).strip() or
              "state_hooks: image verification failed")
        return 1

    # The generated header must be a pure function of the JSON table.
    with tempfile.TemporaryDirectory(prefix="state_hooks_") as tmp:
        header = Path(tmp) / "state_hooks_gen.h"
        gen = subprocess.run(
            [str(tool), "--table", str(table), "--out", str(header)],
            capture_output=True, text=True,
        )
        if gen.returncode != 0 or not header.is_file():
            print((gen.stderr or gen.stdout).strip() or
                  "state_hooks: header generation failed")
            return 1
        text = header.read_text(encoding="utf-8")
    for hook in hooks:
        expected = (f'0x{hook["store_va"]:08x}u, {hook["kind"]}u, '
                    f'"{hook["value"]}"')
        if expected not in text:
            print(f'state_hooks: generated header misses {hook["name"]}')
            return 1

    # Every pinned store must decode to exactly one instruction of the pinned
    # length, and the C lifter must append the hook after that store (never
    # replace it).  The Python lifter is gone; the C emitter is the product.
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    for hook in hooks:
        raw = bytes.fromhex(hook["bytes"])
        insn = list(md.disasm(raw, hook["store_va"]))
        if len(insn) != 1 or insn[0].size != len(raw):
            print(f'state_hooks: cannot decode {hook["name"]}')
            return 1

    csrc_dir = ROOT / "tools" / "lift" / "csrc"
    try:
        parts = check_upstream.load_splits().get("liftcore.c")
        if parts:
            csrc = "".join(
                (csrc_dir / part).read_text(encoding="utf-8")
                for part in parts)
        else:
            csrc = (csrc_dir / "liftcore.c").read_text(encoding="utf-8")
    except (OSError, ValueError) as exc:
        print(f"state_hooks: cannot read liftcore source: {exc}")
        return 1
    for needle in ("lf_state_hook_after(&e, insn);",
                   "wc3_game_state_hook("):
        if needle not in csrc:
            print(f"state_hooks: C lifter misses {needle}")
            return 1

    print("state_hooks: okay")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

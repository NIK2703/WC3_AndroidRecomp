#!/usr/bin/env python3
"""T0: pinned state-hook table, lifter emission and generated C header."""

from __future__ import annotations

import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools" / "lift"))

from capstone import CS_ARCH_X86, CS_MODE_32, Cs  # noqa: E402
import check_upstream  # noqa: E402
import state_hooks  # noqa: E402
import gen_state_hooks  # noqa: E402



class Pe32:
    """Minimal PE32 VA reader: the hook table pins VAs, not file offsets."""

    def __init__(self, path: Path) -> None:
        self.data = path.read_bytes()
        d = self.data
        pe = int.from_bytes(d[0x3C:0x40], "little")
        if d[pe:pe + 4] != b"PE\0\0":
            raise ValueError(f"{path}: not a PE image")
        nsect = int.from_bytes(d[pe + 6:pe + 8], "little")
        optsz = int.from_bytes(d[pe + 20:pe + 22], "little")
        opt = pe + 24
        if int.from_bytes(d[opt:opt + 2], "little") != 0x10B:
            raise ValueError(f"{path}: not PE32")
        self.base = int.from_bytes(d[opt + 28:opt + 32], "little")
        self.size_of_headers = int.from_bytes(d[opt + 60:opt + 64], "little")
        self.sections = []
        sec = opt + optsz
        for i in range(nsect):
            raw = d[sec + i * 40: sec + (i + 1) * 40]
            self.sections.append((
                int.from_bytes(raw[12:16], "little"),
                max(int.from_bytes(raw[8:12], "little"),
                    int.from_bytes(raw[16:20], "little")),
                int.from_bytes(raw[20:24], "little"),
            ))

    def read_va(self, va: int, size: int) -> bytes:
        rva = va - self.base
        if rva < 0:
            raise ValueError(f"VA {va:#x} below the image base")
        if rva < self.size_of_headers:
            off = rva
        else:
            for vaddr, vsize, raw in self.sections:
                if vaddr <= rva < vaddr + vsize:
                    off = raw + (rva - vaddr)
                    break
            else:
                raise ValueError(f"VA {va:#x} is not in a section")
        return self.data[off:off + size]


def main() -> int:
    game_dir = os.environ.get("WC3_GAME_DIR", r"E:\Games\Warcraft III")
    game_dll = Path(game_dir) / "game.dll"
    if not game_dll.exists():
        print("state_hooks: unavailable (game.dll fixture missing)")
        return 2

    hooks = state_hooks.load_hooks()
    if [h.name for h in hooks] != [
            "cgameui_created", "cgameui_seen", "cgameui_destroyed",
            "pause", "gameover", "gameover_cleared",
            "cinematic_enter_timed", "cinematic_enter_instant",
            "cinematic_leave_timed", "cinematic_leave_instant",
            "interface_timed_complete"]:
        print("state_hooks: unexpected hook names")
        return 1

    pe = Pe32(game_dll)
    try:
        state_hooks.verify_image(pe, hooks)
    except state_hooks.StateHookError as exc:
        print(f"state_hooks: {exc}")
        return 1

    # The generated header must be a pure function of the JSON table.
    text = gen_state_hooks.render(hooks)
    for hook in hooks:
        expected = f'{hook.store_va:#010x}u, {hook.kind}u, "{hook.value}"'
        if expected not in text:
            print(f"state_hooks: generated header misses {hook.name}")
            return 1

    # Every pinned store must decode to exactly one instruction of the pinned
    # length, and the C lifter must append the hook after that store (never
    # replace it).  The Python lifter is gone; the C emitter is the product.
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    for hook in hooks:
        insn = list(md.disasm(
            pe.read_va(hook.store_va, len(hook.instruction)),
            hook.store_va))
        if len(insn) != 1 or insn[0].size != len(hook.instruction):
            print(f"state_hooks: cannot decode {hook.name}")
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

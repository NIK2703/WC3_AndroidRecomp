#!/usr/bin/env python3
"""Report-only exit-flag liveness for generated direct calls.

This is the first state-side producer slice for Wc3CallEffects.exit_flags_needed.
It answers one question per function:

    Does any direct caller read guest flags after the call before a flag write,
    a nested call, control flow, or return?

If no direct caller does, a function's epilogue stack-adjust flags are dead at
the return boundary and may become a candidate for the same rewrite that
state_boundary_flags already applies safely before calls.

The analysis is deliberately conservative:
  * any flag read, indirect call, tail caller, address-taken reference or
    non-direct reference marks exit_flags_needed = ALL;
  * a function with no known direct caller is marked ALL;
  * only a clean direct-call postlude (stack cleanup, pops, return) yields 0.

It does not rewrite generated C.  It is not wired into the build.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter, defaultdict, deque
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/analysis"))
import state_boundary_flags as sbf  # noqa: E402

GAME_DIR = ROOT / "build/android_app/debug/cmake/patch-overlay/game"
TARGET_RE = re.compile(r"\b(L_[0-9A-Fa-f]+)\b")
TAIL_RE = re.compile(r"\bWC3_DIRECT_TAIL(?:_[A-Z0-9_]+)?\b")
DIRECT_MACRO_RE = re.compile(
    r"\bWC3_(?:DIRECT_CALL|DIRECT_TAIL|CLEAN_CALL)[A-Z0-9_]*\b"
)
DISPATCH_TARGET_RE = re.compile(
    r"\bdispatch\s*\(\s*c\s*,\s*(0x[0-9A-Fa-f]+|\d+)"
)
ADDRESS_TAKEN_RE = re.compile(r"&\s*(L_[0-9A-Fa-f]+)\b")
UNKNOWN_CALL_RE = re.compile(
    r"\bdispatch(?:_jmp)?\s*\(|"
    r"\bhle_call\s*\(|"
    r"\bwc3_clean_call\s*\(|"
    r"\bWC3_CLEAN_CALL_GENERIC\s*\("
)
ALL = 0x3F


def _entry_flag_read_mask(text: str) -> int:
    """Conservative guest-flag reads in one code fragment (no writes)."""
    no_writes = sbf.FLAG_WRITE_BIT_RE.sub("", text)
    mask = 0
    for m in sbf.DIRECT_FLAG_READ_RE.finditer(no_writes):
        mask |= sbf.FLAG_BITS[m.group(1)]
    if sbf.PF_READ_RE.search(no_writes):
        mask |= sbf.FLAG_BITS["pf"]
    if sbf.AF_READ_RE.search(no_writes):
        mask |= sbf.FLAG_BITS["af"]
    # LAHF/pushfd/eflags_pack and SETcc/cmov observe several flags.  Be
    # deliberately coarse here: this helper only proves the easy zero case.
    if sbf.LAHF_READ_RE.search(no_writes):
        mask |= ALL
    if re.search(r"\bset[a-z]{1,3}\s*\(|\bcmov[a-z]{1,3}\b", no_writes):
        mask |= ALL
    if sbf.FLAG_READ_RE.search(no_writes):
        mask |= ALL
    return mask


def _find_matching(text: str, start: int, open_ch: str, close_ch: str) -> int:
    """Index after the matching close_ch, or -1."""
    depth = 0
    for i in range(start, len(text)):
        if text[i] == open_ch:
            depth += 1
        elif text[i] == close_ch:
            depth -= 1
            if depth == 0:
                return i + 1
    return -1


def _split_inline_if(code: str) -> tuple[str, str] | None:
    """Split one-line `if (cond) { body }` with no else.

    This intentionally handles only the mechanically common shape emitted by
    the lifter.  Anything else (else/multiline/nested braces) is returned as
    None and keeps the old conservative barrier.
    """
    m = re.match(r"\s*if\s*\(", code)
    if not m:
        return None
    open_i = m.end() - 1
    cond_end = _find_matching(code, open_i, "(", ")")
    if cond_end < 0:
        return None
    cond = code[open_i + 1:cond_end - 1]
    rest = code[cond_end:]
    if not rest.lstrip().startswith("{"):
        return None
    brace_i = cond_end + (len(rest) - len(rest.lstrip()))
    body_end = _find_matching(code, brace_i, "{", "}")
    if body_end < 0:
        return None
    body = code[brace_i + 1:body_end - 1]
    if "{" in body or "}" in body:
        return None
    if code[body_end:].strip():
        return None
    return cond, body


def _split_top_semicolons(text: str) -> list[str]:
    out: list[str] = []
    start = 0
    paren = 0
    for i, ch in enumerate(text):
        if ch == "(":
            paren += 1
        elif ch == ")":
            paren = max(0, paren - 1)
        elif ch == ";" and paren == 0:
            out.append(text[start:i])
            start = i + 1
    tail = text[start:]
    if tail.strip():
        out.append(tail)
    return out


def _safe_inline_if_entry(code: str, written: int) -> bool:
    """True when a one-line if cannot observe an entry flag.

    The branch body may read only flags already written on every path, or it
    may perform no reads/calls before a full flag write.  Its writes are not
    merged into the fall-through state: the false edge is unchanged.
    """
    parts = _split_inline_if(code)
    if parts is None:
        return False
    cond, body = parts
    # A condition call/helper could read flags in ways not visible here.
    if (sbf.CALL_RE.search(cond) or sbf.HELPER_RE.search(cond)
            or sbf.OTHER_FLAGS_RE.search(cond)):
        return False
    if _entry_flag_read_mask(cond) & ~written:
        return False

    body_written = 0
    full = False
    for stmt in _split_top_semicolons(body):
        stmt = stmt.strip()
        if not stmt:
            continue
        if full:
            # Entry flags are already dead on this path; later calls/reads
            # observe the new values, not the caller's entry values.
            continue
        if "asm" in stmt or stmt.startswith("#"):
            return False
        if sbf.CONTROL_RE.search(stmt) or sbf.LABEL_RE.match(stmt):
            return False
        if sbf.CALL_RE.search(stmt):
            return False
        if sbf.FLAG_READING_HELPER_RE.search(stmt):
            return False
        if sbf.OTHER_FLAGS_RE.search(stmt):
            return False
        if _entry_flag_read_mask(stmt):
            return False
        if re.search(r"\b(?:return|ret)\b", stmt):
            break

        local = 0
        for m in sbf.FLAG_WRITE_BIT_RE.finditer(stmt):
            local |= sbf.FLAG_BITS[m.group(1)]
        if "WC3_SET_PF" in stmt:
            local |= sbf.FLAG_BITS["pf"]
        if "WC3_SET_AF" in stmt:
            local |= sbf.FLAG_BITS["af"]
        if re.search(r"\bsse_compare\s*\(", stmt):
            # COMISS/UCOMISS clears OF/SF/AF and writes ZF/PF/CF.
            local |= ALL
        helper = sbf.HELPER_RE.search(stmt)
        if helper is not None:
            op = helper.group("op")
            if helper.group("mask"):
                return False
            if op in {"adc", "sbb", "incs", "decs",
                      "adc32", "sbb32", "inc32", "dec32"}:
                return False
            local |= sbf.HELPER_WRITE_MASK.get(op, 0)
        body_written |= local
        if body_written == ALL:
            full = True
    return True


def _entry_reads(codes: list[str], start: int, end: int) -> int:
    """Flags observable on entry before the function overwrites them.

    Coarse and deliberately conservative: any read, control-flow merge,
    unknown/masked helper or call before a complete flag write returns ALL.
    A helper or explicit write kills only the fields it actually writes;
    logical helpers leave AF alone, and INC/DEC leave CF alone.
    """
    written = 0
    for i in range(start, end):
        code = codes[i].strip()
        if not code:
            continue
        if code.startswith("#") or "asm" in code:
            return ALL
        if written == ALL:
            return 0
        if _safe_inline_if_entry(code, written):
            continue
        if sbf.LABEL_RE.match(code) or sbf.CONTROL_RE.search(code):
            return ALL
        if sbf.FLAG_READING_HELPER_RE.search(code):
            return ALL

        code_no_writes = sbf.FLAG_WRITE_BIT_RE.sub("", code)
        write_matches = list(sbf.FLAG_WRITE_BIT_RE.finditer(code))
        set_pf = "WC3_SET_PF" in code
        set_af = "WC3_SET_AF" in code
        if sbf.FLAG_READ_RE.search(code_no_writes):
            return ALL
        if write_matches or set_pf or set_af:
            for m in write_matches:
                written |= sbf.FLAG_BITS[m.group(1)]
            if set_pf:
                written |= 0x20
            if set_af:
                written |= 0x10
            if written == ALL:
                return 0

        if re.search(r"\bsse_compare\s*\(", code):
            # COMISS/UCOMISS is a full guest-flag write (OF/SF/AF cleared).
            written |= ALL
            return 0

        helper = sbf.HELPER_RE.search(code)
        if helper is not None:
            if helper.group("mask"):
                return ALL
            hop = helper.group("op")
            # inc/dec read/preserve CF; adc/sbb consume it.  Treat all of
            # them as observing entry flags rather than guessing.
            if hop in {"incs", "decs", "inc32", "dec32",
                       "adc", "sbb", "adc32", "sbb32"}:
                return ALL
            h_writes = sbf.HELPER_WRITE_MASK.get(hop, ALL)
            written |= h_writes
            if written == ALL:
                return 0
            # Logical helpers leave AF alone; keep looking for a later read.
            continue
        if sbf.OTHER_FLAGS_RE.search(code):
            # Unknown flags_* helper: do not guess its write mask.
            return ALL
        if UNKNOWN_CALL_RE.search(code) or sbf.CALL_RE.search(code):
            return ALL
        if re.search(r"\b(?:return|ret)\b", code):
            return 0
    return 0


def _direct_targets(code: str) -> list[str]:
    return TARGET_RE.findall(code)


def _dispatch_targets(code: str) -> list[str]:
    out = []
    for raw in DISPATCH_TARGET_RE.findall(code):
        try:
            va = int(raw, 0)
        except ValueError:
            continue
        out.append(f"L_{va:X}")
    return out


def load_entry_overrides(path: Path) -> dict[str, int]:
    """Load the C scanner's first-compare TSV.

    The C scanner proves that an inline cmp/test is the first flag-relevant
    operation and that no control flow, call, helper or guest-flag read occurs
    before it.  Such a compare/test writes every guest flag, so entry_reads is
    zero even though the Python state machine cannot see the original opcode.
    """
    out: dict[str, int] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if not line or line.startswith("file\t"):
            continue
        parts = line.split("\t")
        if len(parts) < 4:
            continue
        out[parts[1]] = 0
    return out


def analyze_texts(
    paths: list[Path],
    entry_overrides: dict[str, int] | None = None,
) -> tuple[dict, dict[str, list[dict]], dict[str, int], dict[str, int]]:
    functions: dict[str, tuple[Path, int, int, int]] = {}
    codes_by_file: dict[Path, list[str]] = {}
    lines_by_file: dict[Path, list[str]] = {}

    for path in paths:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines(keepends=True)
        lines_by_file[path] = lines
        codes_by_file[path] = sbf._code_lines(lines)
        for name, start, body_start, body_end in sbf._functions(lines):
            functions.setdefault(name, (path, start, body_start, body_end))

    overrides = entry_overrides or {}
    entry_reads: dict[str, int] = {}
    for name, (path, _start, body_start, body_end) in functions.items():
        if name in overrides:
            entry_reads[name] = overrides[name]
        else:
            entry_reads[name] = _entry_reads(
                codes_by_file[path], body_start, body_end,
            )

    edges: list[tuple[str, str, bool, int]] = []
    direct_called: set[str] = set()
    tail_targets: set[str] = set()
    indirect_targets: set[str] = set()
    address_taken: set[str] = set()
    call_sites = 0
    computed_dispatch_sites = 0

    for name, (path, start, body_start, body_end) in functions.items():
        codes = codes_by_file[path]
        for i in range(body_start, body_end):
            code = codes[i].strip()
            if not code:
                continue
            address_refs = ADDRESS_TAKEN_RE.findall(code)
            for ref in address_refs:
                address_taken.add(ref)
            targets_from_dispatch = _dispatch_targets(code)
            if re.search(r"\bdispatch(?:_jmp)?\s*\(", code) and not targets_from_dispatch:
                computed_dispatch_sites += 1
            for ref in targets_from_dispatch:
                indirect_targets.add(ref)
            if address_refs:
                continue
            targets = _direct_targets(code)
            if not targets:
                continue
            if (not DIRECT_MACRO_RE.search(code)
                    and not re.search(r"\bL_[0-9A-Fa-f]+\s*\(", code)):
                address_taken.update(targets)
                continue
            if TAIL_RE.search(code):
                for target in targets:
                    direct_called.add(target)
                    tail_targets.add(target)
                    # A tail target's exit flags become the caller's exit
                    # flags; propagate the caller's exit mask through it.
                    edges.append((name, target, False, ALL))
                continue
            call_sites += 1
            for target in targets:
                direct_called.add(target)
                read_all, residual = sbf.post_call_effect(
                    codes, i + 1, body_end, entry_reads,
                )
                edges.append((name, target, read_all, residual))

    # Exit-flag liveness is a max-fixpoint over the direct call graph.  A
    # function with only direct callers starts at zero; a read_all edge gives
    # ALL; a residual edge carries the caller's own exit_flags_needed.
    unknown = set(indirect_targets) | set(address_taken)
    unknown |= {fn for fn in functions if fn not in direct_called}
    needed: dict[str, int] = {
        fn: (ALL if fn in unknown else 0)
        for fn in functions
    }
    outgoing: dict[str, list[tuple[str, bool, int]]] = defaultdict(list)
    for caller, callee, read_all, residual in edges:
        if callee not in functions:
            continue
        outgoing[caller].append((callee, read_all, residual))

    queue: deque[str] = deque()
    queued: set[str] = set()

    def enqueue(fn: str) -> None:
        if fn in functions and fn not in queued:
            queued.add(fn)
            queue.append(fn)

    for _caller, callee, read_all, _residual in edges:
        if read_all and callee in functions and needed[callee] != ALL:
            needed[callee] = ALL
            enqueue(callee)
    for fn, mask in needed.items():
        if mask != 0:
            enqueue(fn)

    while queue:
        caller = queue.popleft()
        queued.discard(caller)
        base = needed[caller]
        for callee, read_all, residual in outgoing.get(caller, []):
            add = ALL if read_all else (residual & base)
            new = needed[callee] | add
            if new != needed[callee]:
                needed[callee] = new
                enqueue(callee)

    epilogue: dict[str, list[dict]] = defaultdict(list)
    epilogue_candidates = 0
    unlockable = 0
    skipped = 0
    for name, (path, start, body_start, body_end) in functions.items():
        lines = lines_by_file[path]
        codes = codes_by_file[path]
        mask = needed.get(name, ALL)
        for i in range(body_start, body_end):
            if not sbf.CAND_RE.match(lines[i].rstrip("\r\n")):
                continue
            status, reason = sbf._barrier(lines, i + 1, body_end, codes)
            if reason != "function-end":
                continue
            epilogue_candidates += 1
            if mask == 0:
                unlockable += 1
                epilogue[name].append({
                    "file": str(path), "function": name, "line": i + 1,
                    "status": "would-rewrite-epilogue", "reason": "exit-flags-dead",
                })
            else:
                skipped += 1
                epilogue[name].append({
                    "file": str(path), "function": name, "line": i + 1,
                    "status": "skip-exit-flags", "reason": "exit-flags-needed",
                })

    summary = {
        "files": len(paths),
        "functions": len(functions),
        "direct_call_sites": call_sites,
        "direct_called_functions": len(direct_called),
        "functions_with_zero_needed": sum(1 for fn in functions if needed.get(fn, ALL) == 0),
        "functions_with_all_needed": sum(1 for fn in functions if needed.get(fn, ALL) == ALL),
        "functions_with_zero_entry_reads": sum(
            1 for mask in entry_reads.values() if mask == 0
        ),
        "functions_with_entry_reads": sum(
            1 for mask in entry_reads.values() if mask != 0
        ),
        "epilogue_candidates": epilogue_candidates,
        "epilogue_unlockable": unlockable,
        "epilogue_skipped": skipped,
        "tail_targets": len(tail_targets),
        "indirect_targets": len(indirect_targets),
        "address_taken": len(address_taken),
        "computed_dispatch_sites": computed_dispatch_sites,
        "indirect_unknown": computed_dispatch_sites != 0,
    }
    return summary, epilogue, dict(needed), dict(entry_reads)


def _self_test() -> int:
    src = """\
void L_0000000A(CPU *restrict c)
{
    WC3_DIRECT_CALL_BARE(L_0000000B, c);
    flags_logicz(c, c->eax, 4);
    c->esp += 4; return;
}
void L_0000000B(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);
    c->esp = esp;
    return;
}
void L_0000000C(CPU *restrict c)
{
    WC3_DIRECT_CALL_BARE(L_0000000D, c);
    if (c->zf) { return; }
}
void L_0000000D(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);
    c->esp = esp;
    return;
}
void L_0000000E(CPU *restrict c)
{
    WC3_DIRECT_CALL_BARE(L_0000000F, c);
    flags_logicz(c, c->eax, 4);
    return;
}
void L_0000000F(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);
    c->esp = esp;
    return;
}
void L_00000010(CPU *restrict c)
{
    WC3_DIRECT_TAIL(L_00000011, c); return;
}
void L_00000011(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);
    c->esp = esp;
    return;
}
void L_00000012(CPU *restrict c)
{
    (void)&L_00000013;
    return;
}
void L_00000013(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);
    c->esp = esp;
    return;
}
"""
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "game_closed_test.c"
        p.write_text(src, encoding="utf-8")
        summary, epi, needed, entry = analyze_texts([p])
    prop_src = """\
void L_00000020(CPU *restrict c)
{
    WC3_DIRECT_CALL_BARE(L_00000021, c);
    return;
}
void L_00000021(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);
    c->esp = esp;
    return;
}
"""
    with tempfile.TemporaryDirectory() as td:
        p2 = Path(td) / "game_closed_prop.c"
        p2.write_text(prop_src, encoding="utf-8")
        prop_summary, prop_epi, prop_needed, _ = analyze_texts([p2])
    checks = [
        ("functions==10", summary["functions"] == 10),
        ("direct sites==3", summary["direct_call_sites"] == 3),
        ("zero needed==0", summary["functions_with_zero_needed"] == 0),
        ("all needed", summary["functions_with_all_needed"] >= 1),
        ("epilogue candidates==5", summary["epilogue_candidates"] == 5),
        ("unlock B/F blocked by AF", summary["epilogue_unlockable"] == 0),
        ("skip D", any(x["function"] == "L_0000000D" and x["status"] == "skip-exit-flags" for x in epi.get("L_0000000D", []))),
        ("skip tail H", any(x["function"] == "L_00000011" and x["status"] == "skip-exit-flags" for x in epi.get("L_00000011", []))),
        ("skip address-taken", any(x["function"] == "L_00000013" and x["status"] == "skip-exit-flags" for x in epi.get("L_00000013", []))),
        ("entry zero for prologue", entry.get("L_0000000B") == 0),
        ("entry reads for call-first", entry.get("L_0000000A") == ALL),
        ("entry zero for flag-write-first", entry.get("L_0000000F") == 0),
        ("post partial write residual", sbf.post_call_flags(["c->cf = 1;", "return;"], 0, 2) == (ALL & ~0x01)),
        ("post full write dead", sbf.post_call_flags(["flags_add(c, c->eax, 1u, 4);", "return;"], 0, 2) is None),
        ("post logic preserves AF", sbf.post_call_flags(["flags_logicz(c, c->eax, 4);", "return;"], 0, 2) == sbf.FLAG_BITS["af"]),
        ("post partial write then zf read", sbf.post_call_flags(["c->cf = 1;", "if (c->zf) return;"], 0, 2) == ALL),
        ("post flag-to-flag", sbf.post_call_flags(["c->cf = c->zf;"], 0, 1) == ALL),
        ("entry flag-to-flag", _entry_reads(["c->cf = c->zf;"], 0, 1) == ALL),
        ("entry cfg full-write branch", _entry_reads([
            "uint32_t esp = c->esp;",
            "if ((c->eax > 0u)) { sse_compare(c, 1.0, 2.0); return; }",
            "sse_compare(c, 3.0, 4.0);",
            "if (c->cf) { return; }",
            "return;",
        ], 0, 5) == 0),
        ("entry cfg condition read", _entry_reads([
            "if (c->cf) { sse_compare(c, 1.0, 2.0); return; }",
            "sse_compare(c, 3.0, 4.0);",
            "return;",
        ], 0, 3) == ALL),
        ("entry cfg read before write", _entry_reads([
            "if ((c->eax)) { c->edx = c->cf; sse_compare(c, 1.0, 2.0); return; }",
            "sse_compare(c, 3.0, 4.0);",
            "return;",
        ], 0, 3) == ALL),
        ("entry cfg call before write", _entry_reads([
            "if ((c->eax)) { WC3_DIRECT_CALL_BARE(L_00000001, c); return; }",
            "sse_compare(c, 3.0, 4.0);",
            "return;",
        ], 0, 3) == ALL),
        ("entry cfg control before write", _entry_reads([
            "if ((c->eax)) { if (c->cf) return; sse_compare(c, 1.0, 2.0); return; }",
            "sse_compare(c, 3.0, 4.0);",
            "return;",
        ], 0, 3) == ALL),
        ("entry cfg bare tail before write", _entry_reads([
            "if ((c->eax)) { WC3_DIRECT_TAIL_BARE(L_00000001, c); return; }",
            "sse_compare(c, 3.0, 4.0);",
            "return;",
        ], 0, 3) == ALL),
        ("exit residual propagates", prop_needed.get("L_00000021") == ALL),
        ("propagation blocks epilogue", prop_summary["epilogue_unlockable"] == 0),
        ("propagation counts skip", prop_summary["epilogue_skipped"] == 1),
    ]
    failed = [name for name, ok in checks if not ok]
    if failed:
        print("call_exit_flags self-test: FAIL: " + ", ".join(failed), file=sys.stderr)
        print(json.dumps(summary, indent=2), file=sys.stderr)
        for fn, xs in epi.items():
            print(fn, xs, file=sys.stderr)
        return 1
    print("call_exit_flags self-test: OK")
    return 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--file", action="append", default=[],
                    help="generated C file; repeatable; default all closed chunks")
    ap.add_argument("--report", help="write JSON report")
    ap.add_argument("--entry-overrides",
                    help="C scanner TSV: proven first cmp/test -> entry_reads=0")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)

    if args.self_test:
        return _self_test()

    overrides = None
    if args.entry_overrides:
        op = Path(args.entry_overrides)
        if not op.is_file():
            ap.error(f"entry override file not found: {op}")
        overrides = load_entry_overrides(op)

    if args.file:
        paths = [Path(p) for p in args.file]
        for p in paths:
            if not p.is_file():
                ap.error(f"not a file: {p}")
    else:
        paths = sorted(GAME_DIR.glob("game_closed_*.c"))
    if not paths:
        ap.error("no generated C files found")

    summary, epi, needed, entry_reads = analyze_texts(paths, overrides)
    summary["entry_overrides_loaded"] = len(overrides) if overrides is not None else 0
    summary["entry_overrides_applied"] = sum(
        1 for fn in entry_reads if overrides and fn in overrides
    )
    rows = []
    for fn, xs in epi.items():
        unlock = sum(1 for x in xs if x["status"] == "would-rewrite-epilogue")
        if unlock:
            rows.append({"function": fn, "unlockable": unlock,
                         "skipped": len(xs) - unlock})
    rows.sort(key=lambda r: (r["unlockable"], r["function"]), reverse=True)
    out = {
        "tool": "call_exit_flags",
        "mode": "report-only",
        "files": [str(p) for p in paths],
        "summary": summary,
        "exit_flags_needed": dict(sorted(needed.items())),
        "exit_zero_functions": sorted(fn for fn, mask in needed.items() if mask == 0),
        "entry_reads": dict(sorted(entry_reads.items())),
        "top_functions": rows[:args.top],
        "findings": [x for xs in epi.values() for x in xs],
    }
    if args.report:
        Path(args.report).parent.mkdir(parents=True, exist_ok=True)
        Path(args.report).write_text(
            json.dumps(out, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    print(json.dumps(summary, ensure_ascii=False))
    for r in rows[:args.top]:
        print(f"{r['function']:<16} unlock={r['unlockable']:4d} skip={r['skipped']:4d}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

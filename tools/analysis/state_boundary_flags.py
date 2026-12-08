#!/usr/bin/env python3
"""state_boundary_flags.py - conservative report/apply pass for stack-adjust flags.

This is a non-conflicting first slice of the call-boundary state work:

    esp = flags_sub(c, esp, IMM, 4);   ->  esp -= IMM;
    esp = flags_add(c, esp, IMM, 4);   ->  esp += IMM;

only when the flags produced by the helper are proven dead before the next
observed flag read.  "Proven" here is deliberately local and conservative:
a known call, a dispatcher call or a direct lifted call is treated as a
flag-clobbering barrier.  Control flow, labels, other flag helpers, any
c->cf/... access and function return/end are barriers that prevent the rewrite
for now.

This call-clobber rule is a prototype assumption, not an x86 proof: a call
does not itself modify EFLAGS, and a callee may read flags on entry.  Before
this pass is wired into the product, the call target must be gated on
Wc3CallEffects.entry_reads (and the transition summary) and the proof must be
recorded.  --out writes a separate copy for prototype review only.

The tool is standalone and is NOT wired into Wc3ReliftedCorpus.cmake or
build_tools.ps1.  Default mode is report-only; --out writes a separate copy.
No generated C is modified in place.

Usage:
  python tools/analysis/state_boundary_flags.py --lift FILE [--report JSON]
  python tools/analysis/state_boundary_flags.py --lift FILE --out FILE [--report JSON]
  python tools/analysis/state_boundary_flags.py --lift FILE --scan-helpers [--report JSON]
  python tools/analysis/state_boundary_flags.py --lift FILE --exit-map CEF.json [--report JSON]
  python tools/analysis/state_boundary_flags.py --lift FILE --call-effects CEF.json [--report JSON]
  python tools/analysis/state_boundary_flags.py --self-test

--exit-map consumes the output of call_exit_flags.py.  Only functions with
exit_flags_needed == 0 may rewrite an epilogue stack adjust; all other
function-end candidates stay skipped with reason exit-flags-needed.

--call-effects also consumes entry_reads and exit_flags_needed.  A stack
adjust before a direct call is rewritten only when:
  * the target's entry_reads is exactly zero;
  * the local post-call effect has no direct flag read; and
  * its residual flags (if any) do not intersect the caller's own
    exit_flags_needed.
Dispatcher, HLE, missing/reading targets and live residual exit flags stay
skipped with call-entry-unknown, call-entry-flag-read,
call-post-flags-live or call-exit-flags-live.  This is a direct-call-closure
proof; computed dispatch still needs a separate closure check.

--scan-helpers finds non-stack flag helpers.  Without --call-effects it keeps
the old report-only call-clobber prototype.  With --call-effects it uses the
same entry/post/exit proof as the stack path, but only for the flag fields the
helper itself writes; a safe flagless replacement is reported as
helper-would-rewrite.  --out plus --apply-helpers writes those replacements to
a separate copy.  Standalone memory-operand cmp/test helpers are left alone so
the guest load/fault still happens.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

FUNC_RE = re.compile(r"^\s*void\s+(L_[0-9A-Fa-f]+)\s*\(CPU\s*\*.*\)\s*$")
CAND_RE = re.compile(
    # The transition lowering writes the guest stack as `c->esp`; older
    # generated C used a local `esp` alias.  Accept both forms, but keep the
    # replacement identical to the left-hand side.
    r"^(?P<indent>\s*)(?P<ptr>c->)?esp\s*=\s*flags_(?P<op>sub|add)\s*"
    r"\(\s*c\s*,\s*(?:c->)?esp\s*,\s*(?P<imm>0x[0-9A-Fa-f]+u?|\d+u?)\s*,\s*4u?\s*\)\s*;"
    r"(?P<tail>\s*(?:/\*.*\*/\s*)?)$"
)
FLAG_READ_RE = re.compile(
    r"\bc->(?:cf|zf|sf|of|af|pf)\b|\bc->flags\b|"
    r"\beflags_pack\s*\(|\blahf\b|\bpushfd\b|\bpopfd\b|"
    r"\bset[a-z]{1,3}\s*\(|\bcmov[a-z]{1,3}\b|"
    r"\b(?:adc|sbb|daa|das|aaa|aas|into)\b"
)
DIRECT_FLAG_READ_RE = re.compile(r"\bc->(cf|zf|sf|of|af|pf)\b")
PF_READ_RE = re.compile(r"\bWC3_PF_VALUE\s*\(")
AF_READ_RE = re.compile(r"\bWC3_AF_VALUE\s*\(")
LAHF_READ_RE = re.compile(r"\b(?:sse_compare_lahf|lahf|pushfd|popfd|eflags_pack)\b")
CONTROL_RE = re.compile(r"\b(?:if|else|for|while|switch|case|goto|do|break|continue)\b")
LABEL_RE = re.compile(r"^\s*[A-Za-z_]\w*\s*:")
CALL_RE = re.compile(
    # Include the _BARE tail/call variants; a word boundary after TAIL does
    # not fire before the underscore in WC3_DIRECT_TAIL_BARE.
    r"\bWC3_[A-Z0-9_]*(?:CALL|TAIL)[A-Z0-9_]*\b|"
    r"\bdispatch(?:_jmp)?\s*\(|"
    r"\bhle_call\s*\(|"
    r"\bwc3_clean_call\s*\(|"
    r"\bL_[0-9A-Fa-f]+\s*\("
)
OTHER_FLAGS_RE = re.compile(r"\bflags_[a-z0-9_]+\s*\(")
MEMORY_READ_RE = re.compile(r"\brd[a-z0-9_]*\s*\(|\bSTACK_BASE\s*\(")
HELPER_RE = re.compile(
    r"\bflags_(?P<op>add|sub|logicz|adc|sbb|incs|decs|"
    r"logic32|logic8|add32|sub32|inc32|dec32|neg32|adc32|sbb32)"
    r"(?P<mask>_mask)?\s*\("
)
FLAG_READING_HELPER_RE = re.compile(
    r"\bflags_(?:adc|sbb|incs|decs)(?:32)?(?:_mask)?\s*\("
)
FLAG_WRITE_BIT_RE = re.compile(r"\bc->(cf|zf|sf|of|af|pf)\s*=(?!=)")
FLAG_BITS = {
    "cf": 0x01, "zf": 0x02, "sf": 0x04,
    "of": 0x08, "af": 0x10, "pf": 0x20,
}
FLAG_ALL = 0x3F

HELPER_PROPOSAL = {
    "add": "add32(a, b, sz)",
    "sub": "sub32(a, b, sz)",
    "logicz": "masked result / and32(r, 0xFFFFFFFFu, sz)",
    "adc": "adc32(c, a, b, sz) (still reads CF)",
    "sbb": "sbb32(c, a, b, sz) (still reads CF)",
    "incs": "inc32(a, sz)",
    "decs": "dec32(a, sz)",
    "logic32": "(void)(expr)",
    "logic8": "(void)(expr)",
    "add32": "add32(a, b, 4)",
    "sub32": "sub32(a, b, 4)",
    "inc32": "inc32(a, 4)",
    "dec32": "dec32(a, 4)",
    "neg32": "neg32(a, 4)",
    "adc32": "adc32(c, a, b, 4) (still reads CF)",
    "sbb32": "sbb32(c, a, b, 4) (still reads CF)",
}

HELPER_WRITE_MASK = {
    "add": FLAG_ALL,
    "sub": FLAG_ALL,
    "logicz": 0x2F,
    "adc": FLAG_ALL,
    "sbb": FLAG_ALL,
    "incs": 0x3E,
    "decs": 0x3E,
    "logic32": 0x2F,
    "logic8": 0x2F,
    "add32": FLAG_ALL,
    "sub32": FLAG_ALL,
    "inc32": 0x3E,
    "dec32": 0x3E,
    "neg32": FLAG_ALL,
    "adc32": FLAG_ALL,
    "sbb32": FLAG_ALL,
}


def _split_helper_args(text: str) -> list[str] | None:
    """Split a call argument list at top-level commas."""
    args: list[str] = []
    start = 0
    depth = 0
    quote = ""
    i = 0
    while i < len(text):
        ch = text[i]
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = ""
            i += 1
            continue
        if ch in "\"'":
            quote = ch
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                return None
            depth -= 1
        elif ch == "," and depth == 0:
            args.append(text[start:i].strip())
            start = i + 1
        i += 1
    if quote or depth != 0:
        return None
    args.append(text[start:].strip())
    return args


MASK_HELPER = {
    "add": "flags_add_mask", "sub": "flags_sub_mask",
    "logicz": "flags_logicz_mask", "adc": "flags_adc_mask",
    "sbb": "flags_sbb_mask", "incs": "flags_incs_mask",
    "decs": "flags_decs_mask", "logic32": "flags_logicz_mask",
    "logic8": "flags_logicz_mask", "add32": "flags_add_mask",
    "sub32": "flags_sub_mask", "inc32": "flags_incs_mask",
    "dec32": "flags_decs_mask", "neg32": "flags_sub_mask",
    "adc32": "flags_adc_mask", "sbb32": "flags_sbb_mask",
}


def _mask_helper_repl(op: str, args: list[str], mask: int) -> str | None:
    fn = MASK_HELPER.get(op)
    if fn is None:
        return None
    if op in {"add", "sub", "adc", "sbb"} and len(args) == 4:
        return f"{fn}({args[0]}, {args[1]}, {args[2]}, {args[3]}, 0x{mask:02X}u)"
    if op == "logicz" and len(args) == 3:
        return f"{fn}({args[0]}, {args[1]}, {args[2]}, 0x{mask:02X}u)"
    if op in {"incs", "decs"} and len(args) == 3:
        return f"{fn}({args[0]}, {args[1]}, {args[2]}, 0x{mask:02X}u)"
    if op == "logic32" and len(args) == 2:
        return f"{fn}({args[0]}, {args[1]}, 4, 0x{mask:02X}u)"
    if op == "logic8" and len(args) == 2:
        return f"{fn}({args[0]}, {args[1]}, 1, 0x{mask:02X}u)"
    if op in {"add32", "sub32"} and len(args) == 3:
        return f"{fn}({args[0]}, {args[1]}, {args[2]}, 4, 0x{mask:02X}u)"
    if op in {"inc32", "dec32"} and len(args) == 2:
        return f"{fn}({args[0]}, {args[1]}, 4, 0x{mask:02X}u)"
    if op == "neg32" and len(args) == 2:
        return f"{fn}({args[0]}, 0, {args[1]}, 4, 0x{mask:02X}u)"
    if op in {"adc32", "sbb32"} and len(args) == 3:
        return f"{fn}({args[0]}, {args[1]}, {args[2]}, 4, 0x{mask:02X}u)"
    return None


def _parse_helper_call(line: str,
                       match: re.Match[str]) -> tuple[int, int, list[str]] | None:
    """Return (start, close_paren, args) for the helper call."""
    open_i = line.find("(", match.end() - 1)
    if open_i < 0:
        return None
    depth = 0
    quote = ""
    close_i = -1
    i = open_i
    while i < len(line):
        ch = line[i]
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = ""
            i += 1
            continue
        if ch in "\"'":
            quote = ch
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                close_i = i
                break
        i += 1
    if close_i < 0:
        return None
    args = _split_helper_args(line[open_i + 1:close_i])
    if args is None:
        return None
    return match.start(), close_i, args


def _flagless_helper_repl(op: str, args: list[str]) -> str | None:
    if op in {"add", "sub"} and len(args) == 4:
        return f"{op}32({args[1]}, {args[2]}, {args[3]})"
    if op in {"adc", "sbb"} and len(args) == 4:
        return f"{op}32({args[0]}, {args[1]}, {args[2]}, {args[3]})"
    if op == "logicz" and len(args) == 3:
        return f"and32({args[1]}, mask_sz({args[2]}), {args[2]})"
    if op in {"incs", "decs"} and len(args) == 3:
        return f"{'inc32' if op == 'incs' else 'dec32'}({args[1]}, {args[2]})"
    if op in {"logic32", "logic8"} and len(args) == 2:
        width = "0xFFFFFFFFu, 4" if op == "logic32" else "0xFFu, 1"
        return f"and32({args[1]}, {width})"
    if op in {"add32", "sub32"} and len(args) == 3:
        return f"{op}({args[1]}, {args[2]}, 4)"
    if op in {"inc32", "dec32", "neg32"} and len(args) == 2:
        return f"{op}({args[1]}, 4)"
    if op in {"adc32", "sbb32"} and len(args) == 3:
        return f"{op}({args[0]}, {args[1]}, {args[2]}, 4)"
    return None


def _rewrite_helper_text(line: str, match: re.Match[str],
                         mask: int | None = None) -> tuple[str, str] | None:
    """Return (replacement_line, proposal) for one full flag helper.

    mask is None for a flagless replacement, otherwise the exact live mask.
    A zero mask is handled as flagless; a full write mask means no change.
    """
    op = match.group("op")
    if match.group("mask"):
        return None
    writes = HELPER_WRITE_MASK.get(op)
    if writes is None:
        return None
    if mask is not None:
        mask &= writes
        if mask == 0:
            mask = None
        elif mask == writes:
            return None
    parsed = _parse_helper_call(line, match)
    if parsed is None:
        return None
    start, close_i, args = parsed

    if mask is not None:
        repl = _mask_helper_repl(op, args, mask)
    else:
        repl = _flagless_helper_repl(op, args)
    if repl is None:
        return None
    return line[:start] + repl + line[close_i + 1:], repl


def _parse_mask_literal(text: str) -> int | None:
    """Parse generated mask literals such as 0x3Fu and 0x3F."""
    text = text.strip()
    m = re.fullmatch(r"0[xX][0-9A-Fa-f]+[uUlL]*", text)
    if m is None:
        return None
    digits = re.sub(r"[uUlL]+$", "", text)
    try:
        return int(digits, 16)
    except ValueError:
        return None


def _rewrite_mask_helper_text(line: str, match: re.Match[str],
                              new_mask: int) -> tuple[str, str] | None:
    """Shrink an existing flags_*_mask call to new_mask (0 = flagless)."""
    op = match.group("op")
    if not match.group("mask"):
        return None
    writes = HELPER_WRITE_MASK.get(op)
    if writes is None:
        return None
    parsed = _parse_helper_call(line, match)
    if parsed is None:
        return None
    start, close_i, args = parsed
    if len(args) < 2:
        return None
    old_mask = _parse_mask_literal(args[-1])
    if old_mask is None:
        return None
    old_effective = old_mask & writes
    new_effective = new_mask & writes
    if new_effective == old_effective:
        return None
    base = args[:-1]
    if new_effective == 0:
        repl = _flagless_helper_repl(op, base)
    else:
        repl = _mask_helper_repl(op, base, new_effective)
    if repl is None:
        return None
    return line[:start] + repl + line[close_i + 1:], repl


@dataclass
class Finding:
    file: str
    function: str
    line: int
    kind: str
    imm: str
    status: str
    reason: str = ""
    replacement: str = ""
    proposal: str = ""


@dataclass
class Analysis:
    path: str
    functions: int = 0
    candidates: int = 0
    rewrites: int = 0
    skipped: int = 0
    helper_candidates: int = 0
    helper_rewrites: int = 0
    helper_mask_shrinks: int = 0
    helper_skipped: int = 0
    helper_skip_reasons: dict[str, int] = field(default_factory=dict)
    findings: list[Finding] = field(default_factory=list)


def _strip_comments_and_strings(line: str, in_block: bool) -> tuple[str, bool]:
    """Return code-only text for one line; preserve line structure."""
    out: list[str] = []
    i = 0
    quote = ""
    while i < len(line):
        ch = line[i]
        if in_block:
            close = line.find("*/", i)
            if close < 0:
                return "".join(out), True
            i = close + 2
            in_block = False
            continue
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = ""
            i += 1
            continue
        if ch == "/" and i + 1 < len(line) and line[i + 1] == "/":
            break
        if ch == "/" and i + 1 < len(line) and line[i + 1] == "*":
            in_block = True
            i += 2
            continue
        if ch in "\"'":
            quote = ch
            i += 1
            continue
        out.append(ch)
        i += 1
    return "".join(out), in_block


def _code_lines(lines: list[str]) -> list[str]:
    out: list[str] = []
    in_block = False
    for line in lines:
        code, in_block = _strip_comments_and_strings(line, in_block)
        out.append(code)
    return out


def _functions(lines: list[str]) -> list[tuple[str, int, int, int]]:
    """Return (name, start_line, body_start, body_end) with 0-based indexes.

    body_end is exclusive; the final function brace is not part of the body.
    """
    codes = _code_lines(lines)
    funcs: list[tuple[str, int, int, int]] = []
    i = 0
    while i < len(lines):
        m = FUNC_RE.match(lines[i])
        if not m or lines[i].rstrip().endswith(";"):
            i += 1
            continue
        name = m.group(1)
        j = i + 1
        body_start = None
        depth = 0
        end = None
        while j < len(lines):
            code = codes[j]
            if body_start is None:
                if "{" in code:
                    body_start = j + 1
                    depth = code.count("{") - code.count("}")
            else:
                depth += code.count("{") - code.count("}")
                if depth <= 0:
                    end = j
                    break
            j += 1
        if body_start is not None and end is not None:
            funcs.append((name, i, body_start, end))
        i = max(j + 1, i + 1)
    return funcs


def _line_barrier(code: str) -> tuple[str, str] | None:
    """Classify one code-only line as a flag-liveness barrier, if any."""
    code = code.strip()
    if not code:
        return None
    if code.startswith("#") or "asm" in code:
        return "skip", "preprocessor-or-asm"
    if LABEL_RE.match(code):
        return "skip", "label"
    if CONTROL_RE.search(code):
        return "skip", "control-flow"
    if FLAG_READ_RE.search(code):
        return "skip", "flag-read"
    if OTHER_FLAGS_RE.search(code):
        return "skip", "other-flags-helper"
    if code.startswith("}"):
        return "skip", "inner-block-end"
    if re.search(r"\b(?:return|ret)\b", code):
        return "skip", "function-end"
    if CALL_RE.search(code):
        return "kill", "call"
    return None


def _barrier(lines: list[str], start: int, end: int,
             codes: list[str] | None = None) -> tuple[str, str]:
    """Scan after a stack-adjust candidate.

    Return ('kill', 'call') when a known flag-clobbering call is reached before
    any flag observation/control-flow barrier; ('skip', reason) otherwise.
    """
    if codes is None:
        codes = _code_lines(lines)
    for i in range(start, end):
        b = _line_barrier(codes[i])
        if b is not None:
            return b
    return "skip", "function-end"


def post_call_effect(codes: list[str], start: int, end: int,
                     entry_reads: dict[str, int] | None = None,
                     depth: int = 0,
                     track_mask: int = FLAG_ALL) -> tuple[bool, int]:
    """Describe flag liveness after a call.

    Return (read_all, residual).  read_all means the callee's flags are
    observed directly (or the path is unknown/indirect), so the caller needs
    every flag.  Otherwise residual is the mask still live when the function
    returns/falls through; it must be intersected with the caller's own
    exit_flags_needed.  A full overwrite is (False, 0).

    Partial c->flag writes do not kill the bits they do not write.  A nested
    direct call is traversed when its entry_reads does not intersect
    track_mask; otherwise it is read_all.  The traversal is bounded to avoid
    cycles.  track_mask lets a helper rewrite ask only about the fields that
    helper writes, while stack/exit callers keep the default ALL.

    This is shared with the corpus exit-flag analyzer.
    """
    if depth > 8:
        return True, 0
    track_mask &= FLAG_ALL
    if track_mask == 0:
        return False, 0
    written = 0
    for i in range(start, end):
        code = codes[i].strip()
        if not code:
            continue
        if code.startswith("#") or "asm" in code:
            return True, 0
        if LABEL_RE.match(code) or CONTROL_RE.search(code):
            return True, 0
        if FLAG_READING_HELPER_RE.search(code):
            return True, 0

        code_no_writes = FLAG_WRITE_BIT_RE.sub("", code)
        write_matches = list(FLAG_WRITE_BIT_RE.finditer(code))
        set_pf = "WC3_SET_PF" in code
        set_af = "WC3_SET_AF" in code
        if write_matches or set_pf or set_af:
            if FLAG_READ_RE.search(code_no_writes):
                return True, 0
            for m in write_matches:
                written |= FLAG_BITS[m.group(1)]
            if set_pf:
                written |= 0x20
            if set_af:
                written |= 0x10
            if written & track_mask == track_mask:
                return False, 0
            code = code_no_writes.strip()
            if not code:
                continue

        helper = HELPER_RE.search(code)
        if helper is not None:
            if helper.group("mask"):
                return True, 0
            hop = helper.group("op")
            h_writes = HELPER_WRITE_MASK.get(hop, FLAG_ALL)
            # Logical helpers leave AF alone; INC/DEC leave CF alone.  Only
            # a helper that overwrites every tracked field kills the trail.
            if h_writes & track_mask == track_mask:
                return False, 0
            written |= h_writes
            continue
        if OTHER_FLAGS_RE.search(code):
            return True, 0
        if FLAG_READ_RE.search(code):
            return True, 0
        if re.search(r"\b(?:return|ret)\b", code):
            return False, track_mask & ~written
        if CALL_RE.search(code):
            m = re.search(r"\bL_[0-9A-Fa-f]+\b", code)
            target = m.group(0) if m else None
            if entry_reads is None or target is None:
                return True, 0
            if entry_reads.get(target, FLAG_ALL) & track_mask:
                return True, 0
            # This nested callee does not observe the tracked flags on entry.
            # They may still survive its body, so keep scanning after it; a
            # later full overwrite/return decides their fate.
            return post_call_effect(
                codes, i + 1, end, entry_reads, depth + 1, track_mask,
            )
    return False, track_mask & ~written


def post_call_flags(codes: list[str], start: int, end: int,
                    entry_reads: dict[str, int] | None = None) -> int | None:
    """Compatibility wrapper: None if dead, FLAG_ALL if read, else residual."""
    read_all, residual = post_call_effect(codes, start, end, entry_reads)
    if read_all:
        return FLAG_ALL
    return residual or None


def helper_live_mask(codes: list[str], start: int, end: int, fn_name: str,
                     write_mask: int,
                     entry_reads: dict[str, int] | None,
                     exit_needed: dict[str, int] | None) -> int:
    """Conservative mask of helper-written flags observed after the helper.

    This is a forward scan, not a CFG proof.  Control flow, labels, unknown
    flag readers and unknown calls return the full write mask.  A later
    helper kills only the fields it actually writes: logical helpers leave AF
    alone, and INC/DEC leave CF alone.  A direct call contributes its
    entry_reads mask; a return contributes the caller's exit_flags_needed.
    The result is intersected with write_mask by the caller.
    """
    live = 0
    written = 0
    for i in range(start, end):
        code = codes[i].strip()
        if not code:
            continue
        if code.startswith("#") or "asm" in code:
            return write_mask
        if LABEL_RE.match(code) or CONTROL_RE.search(code):
            return write_mask
        if LAHF_READ_RE.search(code) or re.search(
                r"\bset[a-z]{1,3}\s*\(|\bcmov[a-z]{1,3}\b|"
                r"\b(?:daa|das|aaa|aas|into)\b", code):
            return write_mask

        if FLAG_READING_HELPER_RE.search(code):
            live |= FLAG_BITS["cf"]

        code_no_writes = FLAG_WRITE_BIT_RE.sub("", code)
        for m in DIRECT_FLAG_READ_RE.finditer(code_no_writes):
            live |= FLAG_BITS[m.group(1)]
        if PF_READ_RE.search(code_no_writes):
            live |= FLAG_BITS["pf"]
        if AF_READ_RE.search(code_no_writes):
            live |= FLAG_BITS["af"]
        rest = DIRECT_FLAG_READ_RE.sub("", code_no_writes)
        rest = PF_READ_RE.sub("", rest)
        rest = AF_READ_RE.sub("", rest)
        if FLAG_READ_RE.search(rest):
            return write_mask

        for m in FLAG_WRITE_BIT_RE.finditer(code):
            written |= FLAG_BITS[m.group(1)]
        if "WC3_SET_PF" in code:
            written |= FLAG_BITS["pf"]
        if "WC3_SET_AF" in code:
            written |= FLAG_BITS["af"]
        if written & write_mask == write_mask:
            return live & write_mask

        helper = HELPER_RE.search(code_no_writes)
        if helper is not None:
            hop = helper.group("op")
            h_writes = HELPER_WRITE_MASK.get(hop, FLAG_ALL)
            if helper.group("mask"):
                hparsed = _parse_helper_call(code_no_writes, helper)
                if hparsed is not None and hparsed[2]:
                    hmask = _parse_mask_literal(hparsed[2][-1])
                    if hmask is None:
                        return write_mask
                    h_writes &= hmask
            if hop in {"adc", "sbb", "incs", "decs",
                       "adc32", "sbb32", "inc32", "dec32"}:
                live |= FLAG_BITS["cf"]
            # Logical helpers leave AF alone; INC/DEC leave CF alone.  Only
            # return when this later helper actually overwrites every field
            # the first helper writes.  Otherwise keep scanning: continuing is
            # conservative because later reads may be of the newer value.
            if h_writes & write_mask == write_mask:
                return live & write_mask

        if helper is None and OTHER_FLAGS_RE.search(code_no_writes):
            return write_mask
        if re.search(r"\b(?:return|ret)\b", code):
            if exit_needed is None:
                return write_mask
            live |= exit_needed.get(fn_name, FLAG_ALL) & write_mask
            return live & write_mask
        if CALL_RE.search(code):
            m = re.search(r"\bL_[0-9A-Fa-f]+\b", code)
            target = m.group(0) if m else None
            if entry_reads is None or target is None:
                return write_mask
            entry = entry_reads.get(target, FLAG_ALL) & write_mask
            live |= entry
            if entry == write_mask:
                return live & write_mask
            # A callee may preserve or overwrite the remaining bits.  Keep
            # scanning and over-approximate reads after it; conservative.
    if exit_needed is None:
        return write_mask
    live |= exit_needed.get(fn_name, FLAG_ALL) & write_mask
    return live & write_mask


def _next_call(codes: list[str], start: int, end: int
               ) -> tuple[int, str | None] | None:
    """Return (line index, direct lifted target) of the first call after start.

    A None target means a dispatcher/HLE/unknown call.  Used to look up
    Wc3CallEffects.entry_reads and to scan the local post-call flag liveness.
    """
    for i in range(start, end):
        code = codes[i]
        if not CALL_RE.search(code):
            continue
        m = re.search(r"\bL_[0-9A-Fa-f]+\b", code)
        return i, (m.group(0) if m else None)
    return None


def _barrier_suffix(codes: list[str], start: int, end: int) -> list[tuple[str, str]]:
    """First barrier at or after each line; suffix[end] is function-end."""
    suffix: list[tuple[str, str]] = [("skip", "function-end")] * (end + 1)
    for i in range(end - 1, start - 1, -1):
        own = _line_barrier(codes[i])
        suffix[i] = own if own is not None else suffix[i + 1]
    return suffix


def analyze_text(text: str, path: str, scan_helpers: bool = False,
                 exit_zero: set[str] | None = None,
                 trust_exit_map: bool = False,
                 entry_reads: dict[str, int] | None = None,
                 exit_needed: dict[str, int] | None = None,
                 apply_helpers: bool = False,
                 ) -> tuple[Analysis, list[str]]:
    lines = text.splitlines(keepends=True)
    funcs = _functions(lines)
    codes = _code_lines(lines)
    rep = Analysis(path=path, functions=len(funcs))
    replacements: dict[int, str] = {}

    def helper_skip(li: int, fn_name: str, kind: str, reason: str) -> None:
        rep.helper_skipped += 1
        rep.helper_skip_reasons[reason] = (
            rep.helper_skip_reasons.get(reason, 0) + 1
        )
        rep.findings.append(Finding(
            file=path, function=fn_name, line=li + 1, kind=kind,
            imm="", status="helper-skip", reason=reason,
        ))

    for name, start, body_start, body_end in funcs:
        suffix = _barrier_suffix(codes, body_start, body_end)
        for i in range(body_start, body_end):
            m = CAND_RE.match(lines[i].rstrip("\r\n"))
            if not m:
                continue
            rep.candidates += 1
            kind = "flags_" + m.group("op")
            status, reason = suffix[i + 1]
            if (status == "skip" and reason == "function-end"
                    and exit_zero is not None):
                if not trust_exit_map:
                    reason = "exit-map-untrusted"
                elif name in exit_zero:
                    status, reason = "kill", "exit-flags-dead"
                else:
                    reason = "exit-flags-needed"
            if status == "kill" and reason == "call" and entry_reads is not None:
                call = _next_call(codes, i + 1, body_end)
                if call is None:
                    status, reason = "skip", "call-entry-unknown"
                else:
                    call_i, target = call
                    read_all, residual = post_call_effect(
                        codes, call_i + 1, body_end, entry_reads,
                    )
                    if target is None:
                        status, reason = "skip", "call-entry-unknown"
                    elif entry_reads.get(target, FLAG_ALL) != 0:
                        status, reason = "skip", "call-entry-flag-read"
                    elif read_all:
                        status, reason = "skip", "call-post-flags-live"
                    elif exit_needed is None:
                        if residual:
                            status, reason = "skip", "call-exit-flags-unknown"
                    elif residual & exit_needed.get(name, FLAG_ALL):
                        status, reason = "skip", "call-exit-flags-live"
            if status == "kill":
                indent = m.group("indent")
                ptr = m.group("ptr") or ""
                imm = m.group("imm")
                op = "-" if m.group("op") == "sub" else "+"
                tail = m.group("tail")
                repl = f"{indent}{ptr}esp {op}= {imm};"
                if tail:
                    repl += "  " + tail.strip()
                rep.rewrites += 1
                rep.findings.append(Finding(
                    file=path, function=name, line=i + 1, kind=kind,
                    imm=imm, status="would-rewrite", reason=reason,
                    replacement=repl,
                ))
                replacements[i] = repl + ("\n" if lines[i].endswith("\n") else "")
            else:
                rep.skipped += 1
                rep.findings.append(Finding(
                    file=path, function=name, line=i + 1, kind=kind,
                    imm=m.group("imm"), status="skip", reason=reason,
                ))

        if not scan_helpers:
            continue
        for i in range(body_start, body_end):
            if CAND_RE.match(lines[i].rstrip("\r\n")):
                continue
            code = codes[i]
            matches = list(HELPER_RE.finditer(code))
            if not matches:
                continue
            if len(matches) != 1:
                rep.helper_skipped += 1
                rep.helper_skip_reasons["multiple-helpers"] = (
                    rep.helper_skip_reasons.get("multiple-helpers", 0) + 1
                )
                continue
            if len(OTHER_FLAGS_RE.findall(code)) != len(matches):
                rep.helper_skipped += 1
                rep.helper_skip_reasons["unknown-or-multiple-flags-helper"] = (
                    rep.helper_skip_reasons.get("unknown-or-multiple-flags-helper", 0) + 1
                )
                continue
            if CONTROL_RE.search(code):
                rep.helper_skipped += 1
                rep.helper_skip_reasons["control-flow"] = (
                    rep.helper_skip_reasons.get("control-flow", 0) + 1
                )
                continue
            if CALL_RE.search(code):
                rep.helper_skipped += 1
                rep.helper_skip_reasons["same-line-call"] = (
                    rep.helper_skip_reasons.get("same-line-call", 0) + 1
                )
                continue
            if FLAG_READ_RE.search(code):
                rep.helper_skipped += 1
                rep.helper_skip_reasons["same-line-flag-read"] = (
                    rep.helper_skip_reasons.get("same-line-flag-read", 0) + 1
                )
                continue
            if re.search(r"\b(?:return|ret)\b", code):
                rep.helper_skipped += 1
                rep.helper_skip_reasons["function-end"] = (
                    rep.helper_skip_reasons.get("function-end", 0) + 1
                )
                continue

            m = matches[0]
            op = m.group("op")
            mask = m.group("mask") or ""

            # Without a call-effect summary this stays the old report-only
            # call-clobber prototype.  With summaries, scan the suffix for the
            # exact fields observed at direct calls and returns.  A zero mask
            # becomes a flagless helper; a partial mask becomes the existing
            # *_mask helper; a full mask means there is nothing to remove.
            if entry_reads is None and exit_needed is None:
                status, reason = suffix[i + 1]
                if status != "kill":
                    rep.helper_skipped += 1
                    rep.helper_skip_reasons[reason] = (
                        rep.helper_skip_reasons.get(reason, 0) + 1
                    )
                    continue
                rep.helper_candidates += 1
                rep.findings.append(Finding(
                    file=path, function=name, line=i + 1,
                    kind="flags_" + op + mask, imm="",
                    status="helper-report-only", reason="call",
                    proposal=HELPER_PROPOSAL.get(op, "flagless helper"),
                ))
                continue

            write_mask = HELPER_WRITE_MASK.get(op)
            if write_mask is None:
                helper_skip(i, name, "flags_" + op + mask, "unknown-write-mask")
                continue
            standalone = bool(re.match(
                r"^\s*flags_[a-z0-9_]+\s*\(", code
            )) and code.rstrip().endswith(";")
            original = lines[i].rstrip("\r\n")
            orig_match = HELPER_RE.search(original)
            if orig_match is None or orig_match.group("op") != op:
                helper_skip(i, name, "flags_" + op + mask,
                            "helper-rewrite-failed")
                continue

            if mask:
                parsed = _parse_helper_call(original, orig_match)
                if parsed is None or len(parsed[2]) < 2:
                    helper_skip(i, name, "flags_" + op + mask,
                                "nonliteral-mask")
                    continue
                old_mask = _parse_mask_literal(parsed[2][-1])
                if old_mask is None:
                    helper_skip(i, name, "flags_" + op + mask,
                                "nonliteral-mask")
                    continue
                write_mask &= old_mask
                if write_mask == 0:
                    helper_skip(i, name, "flags_" + op + mask,
                                "mask-writes-no-flag")
                    continue
                live = helper_live_mask(
                    codes, i + 1, body_end, name, write_mask,
                    entry_reads, exit_needed,
                ) & write_mask
                if live == write_mask:
                    helper_skip(i, name, "flags_" + op + mask,
                                "helper-mask-all-live")
                    continue
                if live == 0 and standalone and MEMORY_READ_RE.search(code):
                    helper_skip(i, name, "flags_" + op + mask,
                                "unused-memory-load")
                    continue
                rewritten = _rewrite_mask_helper_text(
                    original, orig_match, live,
                )
                status = ("helper-would-rewrite" if live == 0
                          else "helper-mask-would-shrink")
            else:
                live = helper_live_mask(
                    codes, i + 1, body_end, name, write_mask,
                    entry_reads, exit_needed,
                ) & write_mask
                if live == write_mask:
                    helper_skip(i, name, "flags_" + op + mask,
                                "helper-all-flags-live")
                    continue
                if live == 0 and standalone and MEMORY_READ_RE.search(code):
                    helper_skip(i, name, "flags_" + op + mask,
                                "unused-memory-load")
                    continue
                rewritten = _rewrite_helper_text(
                    original, orig_match, None if live == 0 else live,
                )
                status = "helper-would-rewrite"

            if rewritten is None:
                helper_skip(i, name, "flags_" + op + mask,
                            "helper-rewrite-failed")
                continue
            repl, proposal = rewritten
            rep.helper_candidates += 1
            rep.helper_rewrites += 1
            if status == "helper-mask-would-shrink":
                rep.helper_mask_shrinks += 1
            reason = ("dead-after-call-effects" if live == 0
                      else "mask-after-call-effects")
            rep.findings.append(Finding(
                file=path, function=name, line=i + 1,
                kind="flags_" + op + mask, imm="",
                status=status, reason=reason,
                replacement=repl, proposal=proposal,
            ))
            if apply_helpers:
                replacements[i] = repl + ("\n" if lines[i].endswith("\n") else "")

    out_lines = list(lines)
    for idx, repl in replacements.items():
        out_lines[idx] = repl
    return rep, out_lines


def _self_test() -> int:
    src = """\
void L_00000001(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 0x1Cu, 4);  /* safe before call */
    c->esp = esp;
    WC3_DIRECT_CALL_BARE(L_00000002, c);
}

void L_00000002(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 8, 4);
    if (c->cf) { return; }
}

void L_00000003(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 4, 4);
    flags_logicz(c, c->eax & c->eax, 4);
    WC3_DIRECT_CALL_BARE(L_00000004, c);
}

void L_00000004(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 4, 4);
    return;
}

void L_00000005(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_add(c, esp, 0x10u, 4);  /* add */
    dispatch(c, 0x12345678u);
}

void L_00000006(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 0xCu, 4);
    c->esp = esp;
    L_00000005(c);
}

void L_00000007(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 0xCu, 4);
L_00000007_local:
    WC3_DIRECT_CALL_BARE(L_00000008, c);
}

void L_00000008(CPU *restrict c)
{
    c->eax = flags_add(c, c->eax, 1u, 4);
    WC3_DIRECT_CALL_BARE(L_00000009, c);
}

void L_00000009(CPU *restrict c)
{
    c->eax = flags_sub(c, c->eax, 1u, 4);
    if (c->zf) { return; }
}
"""
    rep, out = analyze_text(src, "<self-test>", scan_helpers=True)
    checks = [
        ("rewrites==3", rep.rewrites == 3),
        ("skipped==4", rep.skipped == 4),
        ("candidates==7", rep.candidates == 7),
        ("comment preserved", any("/* safe before call */" in x for x in out)),
        ("sub rewrite", any("esp -= 0x1Cu;" in x for x in out)),
        ("add rewrite", any("esp += 0x10u;" in x for x in out)),
        ("direct call rewrite", any("esp -= 0xCu;" in x for x in out)),
        ("if skipped", any(f.function == "L_00000002" and f.status == "skip" and f.reason == "control-flow" for f in rep.findings)),
        ("flags skipped", any(f.function == "L_00000003" and f.reason == "other-flags-helper" for f in rep.findings)),
        ("return skipped", any(f.function == "L_00000004" and f.reason == "function-end" for f in rep.findings)),
        ("label skipped", any(f.function == "L_00000007" and f.reason == "label" for f in rep.findings)),
        ("helper candidates==2", rep.helper_candidates == 2),
        ("helper skipped==1", rep.helper_skipped == 1),
        ("helper finding", any(f.function == "L_00000008" and f.status == "helper-report-only" for f in rep.findings)),
        ("helper skip reason", rep.helper_skip_reasons.get("control-flow", 0) == 1),
    ]
    rep2, out2 = analyze_text(src, "<self-test-exit>",
                              exit_zero={"L_00000004"},
                              trust_exit_map=True)
    checks += [
        ("exit-map rewrites==4", rep2.rewrites == 4),
        ("exit-map skipped==3", rep2.skipped == 3),
        ("exit-map epilogue rewrite", any("esp -= 4;" in x for x in out2)),
        ("exit-map reason", any(f.function == "L_00000004"
                               and f.status == "would-rewrite"
                               and f.reason == "exit-flags-dead"
                               for f in rep2.findings)),
    ]
    rep3, _ = analyze_text(
        src, "<self-test-entry>",
        entry_reads={"L_00000002": 0, "L_00000005": 0},
        exit_needed={"L_00000001": 0, "L_00000003": 0,
                     "L_00000006": 0},
    )
    checks += [
        ("entry-gate rewrites==2", rep3.rewrites == 2),
        ("entry-gate unknown dispatch", any(
            f.function == "L_00000005" and f.status == "skip"
            and f.reason == "call-entry-unknown" for f in rep3.findings)),
        ("entry-gate known target", any(
            f.function == "L_00000006" and f.status == "would-rewrite"
            for f in rep3.findings)),
    ]
    rep4, _ = analyze_text(
        src, "<self-test-entry-read>",
        entry_reads={"L_00000002": 0, "L_00000005": 0x3F},
        exit_needed={"L_00000001": 0, "L_00000003": 0,
                     "L_00000006": 0},
    )
    checks += [
        ("entry-read blocks call", any(
            f.function == "L_00000006" and f.status == "skip"
            and f.reason == "call-entry-flag-read" for f in rep4.findings)),
        ("entry-read keeps safe call", any(
            f.function == "L_00000001" and f.status == "would-rewrite"
            for f in rep4.findings)),
    ]
    post_src = """\
void L_0000000A(CPU *restrict c)
{
    uint32_t esp = c->esp;
    esp = flags_sub(c, esp, 4, 4);
    WC3_DIRECT_CALL_BARE(L_0000000B, c);
    if (c->zf) { return; }
}
void L_0000000B(CPU *restrict c)
{
    c->eax = flags_add(c, c->eax, 1u, 4);
    return;
}
"""
    rep5, _ = analyze_text(
        post_src, "<self-test-post>",
        entry_reads={"L_0000000B": 0},
        exit_needed={"L_0000000A": 0},
    )
    checks += [
        ("post flags block call", any(
            f.function == "L_0000000A" and f.status == "skip"
            and f.reason == "call-post-flags-live" for f in rep5.findings)),
    ]
    rep6, _ = analyze_text(
        src, "<self-test-exit-live>",
        entry_reads={"L_00000002": 0},
        exit_needed={"L_00000001": FLAG_ALL},
    )
    checks += [
        ("exit-live blocks call", any(
            f.function == "L_00000001" and f.status == "skip"
            and f.reason == "call-exit-flags-live" for f in rep6.findings)),
    ]

    helper_src = """\
void L_00000100(CPU *restrict c)
{
    c->eax = flags_add(c, c->eax, 1u, 4);
    WC3_DIRECT_CALL_BARE(L_00000101, c);
    return;
}

void L_00000101(CPU *restrict c)
{
    return;
}

void L_00000102(CPU *restrict c)
{
    c->eax = flags_add(c, c->eax, 1u, 4);
    WC3_DIRECT_CALL_BARE(L_00000104, c);
    return;
}

void L_00000103(CPU *restrict c)
{
    c->eax = flags_incs(c, c->eax, 4);
    WC3_DIRECT_CALL_BARE(L_00000104, c);
    return;
}

void L_00000104(CPU *restrict c)
{
    return;
}

void L_00000105(CPU *restrict c)
{
    c->eax = flags_add(c, c->eax, 1u, 4);
    return;
}

void L_00000106(CPU *restrict c)
{
    flags_sub(c, c->ecx, rdss((c->ebp + 4u)), 4);
    return;
}

void L_00000107(CPU *restrict c)
{
    c->eax = flags_adc(c, c->eax, 1u, 4);
    return;
}

void L_00000108(CPU *restrict c)
{
    c->eax = flags_logic32(c, c->eax);
    return;
}

void L_00000109(CPU *restrict c)
{
    c->eax = flags_logic32(c, c->eax);
    WC3_DIRECT_CALL_BARE(L_00000110, c);
    return;
}

void L_00000110(CPU *restrict c)
{
    return;
}

void L_00000111(CPU *restrict c)
{
    c->eax = flags_incs(c, c->eax, 4);
    WC3_DIRECT_CALL_BARE(L_00000112, c);
    return;
}

void L_00000112(CPU *restrict c)
{
    return;
}

void L_00000113(CPU *restrict c)
{
    c->eax = flags_add_mask(c, c->eax, 1u, 4, 0x3Fu);
    WC3_DIRECT_CALL_BARE(L_00000114, c);
    return;
}

void L_00000114(CPU *restrict c)
{
    return;
}

void L_00000115(CPU *restrict c)
{
    c->eax = flags_add_mask(c, c->eax, 1u, 4, 0x3Fu);
    return;
}

void L_00000116(CPU *restrict c)
{
    c->eax = flags_incs_mask(c, c->eax, 4, 0x3Fu);
    WC3_DIRECT_CALL_BARE(L_00000114, c);
    return;
}

void L_00000117(CPU *restrict c)
{
    c->eax = flags_add_mask(c, c->eax, 1u, 4, 0x3Fu);
    c->eax = flags_logicz(c, c->eax, 4);
    return;
}

void L_00000118(CPU *restrict c)
{
    c->eax = flags_add_mask(c, c->eax, 1u, 4, 0x3Fu);
    c->eax = flags_incs(c, c->eax, 4);
    return;
}

void L_00000119(CPU *restrict c)
{
    c->eax = flags_sub(c, c->eax, 1u, 4);
    SET8L(c->edx, ((c->sf == c->of) ? 1 : 0));
    return;
}
"""
    rep7, out7 = analyze_text(
        helper_src, "<self-test-helper-safe>", scan_helpers=True,
        entry_reads={"L_00000101": 0, "L_00000104": 0x01,
                     "L_00000110": 0x02, "L_00000112": 0x02,
                     "L_00000114": 0x02},
        exit_needed={"L_00000100": 0, "L_00000102": 0,
                     "L_00000103": 0, "L_00000105": FLAG_ALL,
                     "L_00000106": 0, "L_00000107": 0,
                     "L_00000108": 0, "L_00000109": 0,
                     "L_00000111": 0, "L_00000113": 0,
                     "L_00000115": 0, "L_00000116": 0,
                     "L_00000117": 0x10, "L_00000118": 0x01,
                     "L_00000119": 0},
        apply_helpers=True,
    )
    helper_findings = {
        (f.function, f.status, f.reason): f
        for f in rep7.findings if f.kind.startswith("flags_")
    }
    checks += [
        ("helper safe rewrite", any(
            f.function == "L_00000100"
            and f.status == "helper-would-rewrite"
            and "add32(c->eax, 1u, 4)" in f.replacement
            for f in rep7.findings)),
        ("helper applied to copy", any(
            "c->eax = add32(c->eax, 1u, 4);" in line for line in out7)),
        ("helper entry mask used", any(
            f.function == "L_00000102"
            and f.status == "helper-would-rewrite"
            and "flags_add_mask(c, c->eax, 1u, 4, 0x01u)" in f.replacement
            for f in rep7.findings)),
        ("helper disjoint entry allowed", any(
            f.function == "L_00000103"
            and f.status == "helper-would-rewrite"
            and "inc32(c->eax, 4)" in f.replacement
            for f in rep7.findings)),
        ("helper full exit mask is left alone", any(
            f.function == "L_00000105" and f.status == "helper-skip"
            and f.reason == "helper-all-flags-live"
            for f in rep7.findings)),
        ("helper memory load preserved", any(
            f.function == "L_00000106" and f.status == "helper-skip"
            and f.reason == "unused-memory-load"
            for f in rep7.findings)),
        ("helper adc keeps carry input", any(
            f.function == "L_00000107"
            and f.status == "helper-would-rewrite"
            and "adc32(c, c->eax, 1u, 4)" in f.replacement
            for f in rep7.findings)),
        ("helper logic32 rewrite", any(
            f.function == "L_00000108"
            and f.status == "helper-would-rewrite"
            and "and32(c->eax, 0xFFFFFFFFu, 4)" in f.replacement
            for f in rep7.findings)),
        ("helper logic mask rewrite", any(
            f.function == "L_00000109"
            and f.status == "helper-would-rewrite"
            and "flags_logicz_mask(c, c->eax, 4, 0x02u)" in f.replacement
            for f in rep7.findings)),
        ("helper inc mask rewrite", any(
            f.function == "L_00000111"
            and f.status == "helper-would-rewrite"
            and "flags_incs_mask(c, c->eax, 4, 0x02u)" in f.replacement
            for f in rep7.findings)),
        ("existing mask shrinks", any(
            f.function == "L_00000113"
            and f.status == "helper-mask-would-shrink"
            and "flags_add_mask(c, c->eax, 1u, 4, 0x02u)" in f.replacement
            for f in rep7.findings)),
        ("existing mask can become flagless", any(
            f.function == "L_00000115"
            and f.status == "helper-would-rewrite"
            and "add32(c->eax, 1u, 4)" in f.replacement
            for f in rep7.findings)),
        ("inc mask shrink drops carry", any(
            f.function == "L_00000116"
            and f.status == "helper-mask-would-shrink"
            and "flags_incs_mask(c, c->eax, 4, 0x02u)" in f.replacement
            for f in rep7.findings)),
        ("logic preserves live AF", any(
            f.function == "L_00000117"
            and f.status == "helper-mask-would-shrink"
            and "flags_add_mask(c, c->eax, 1u, 4, 0x10u)" in f.replacement
            for f in rep7.findings)),
        ("inc preserves live CF", any(
            f.function == "L_00000118"
            and f.status == "helper-mask-would-shrink"
            and "flags_add_mask(c, c->eax, 1u, 4, 0x01u)" in f.replacement
            for f in rep7.findings)),
        ("SETcc comparison reads flags", any(
            f.function == "L_00000119"
            and f.status == "helper-would-rewrite"
            and "flags_sub_mask(c, c->eax, 1u, 4, 0x0Cu)" in f.replacement
            for f in rep7.findings)),
        ("mask shrink count", rep7.helper_mask_shrinks == 4),
    ]
    rep8, _ = analyze_text(
        helper_src, "<self-test-helper-old>", scan_helpers=True,
    )
    checks += [
        ("helper old report-only still works", any(
            f.status == "helper-report-only" for f in rep8.findings)),
        ("helper old candidate count", rep8.helper_candidates == 7),
    ]
    failed = [name for name, ok in checks if not ok]
    if failed:
        print("state_boundary_flags self-test: FAIL: " + ", ".join(failed), file=sys.stderr)
        for f in rep.findings:
            print(f"{f.function} {f.line} {f.status} {f.reason}", file=sys.stderr)
        return 1
    print("state_boundary_flags self-test: OK")
    return 0


def _report_dict(rep: Analysis, mode: str) -> dict:
    return {
        "tool": "state_boundary_flags",
        "mode": mode,
        "assumption": (
            "direct-call closure: gate on Wc3CallEffects.entry_reads and "
            "exit_flags_needed; computed-dispatch/indirect closure is separate"
        ),
        "path": rep.path,
        "summary": {
            "functions": rep.functions,
            "candidates": rep.candidates,
            "rewrites": rep.rewrites,
            "skipped": rep.skipped,
            "helper_candidates": rep.helper_candidates,
            "helper_rewrites": rep.helper_rewrites,
            "helper_mask_shrinks": rep.helper_mask_shrinks,
            "helper_skipped": rep.helper_skipped,
            "helper_skip_reasons": rep.helper_skip_reasons,
        },
        "findings": [f.__dict__ for f in rep.findings],
    }


def _load_exit_zero(path: Path) -> set[str]:
    data = json.loads(path.read_text(encoding="utf-8"))
    zero = set(data.get("exit_zero_functions", []))
    for fn, mask in data.get("exit_flags_needed", {}).items():
        if mask == 0:
            zero.add(fn)
    return zero


def _load_call_effects(
    path: Path,
) -> tuple[set[str], dict[str, int], dict[str, int]]:
    data = json.loads(path.read_text(encoding="utf-8"))
    needed = {
        fn: int(mask)
        for fn, mask in data.get("exit_flags_needed", {}).items()
    }
    zero = set(data.get("exit_zero_functions", []))
    zero.update(fn for fn, mask in needed.items() if mask == 0)
    entry = {
        fn: int(mask)
        for fn, mask in data.get("entry_reads", {}).items()
    }
    return zero, needed, entry


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--lift", help="generated C file to inspect")
    ap.add_argument("--out", help="write a rewritten copy; omit for report-only")
    ap.add_argument("--report", help="write JSON report")
    ap.add_argument("--scan-helpers", action="store_true",
                    help="scan non-stack flag helpers; with --call-effects use the "
                         "entry/post/exit proof and report safe flagless rewrites")
    ap.add_argument("--apply-helpers", action="store_true",
                    help="with --out, also apply safe helper rewrites to the copy")
    ap.add_argument("--exit-map",
                    help="call_exit_flags.py JSON; annotates epilogue candidates")
    ap.add_argument("--call-effects",
                    help="call_exit_flags.py JSON with entry_reads; gates stack rewrites before direct calls")
    ap.add_argument("--trust-exit-map", action="store_true",
                    help="allow epilogue rewrites from --exit-map; requires a proven indirect/export closure")
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)

    if args.self_test:
        return _self_test()
    if not args.lift:
        ap.error("--lift is required unless --self-test is used")

    src_path = Path(args.lift)
    if not src_path.is_file():
        ap.error(f"not a file: {src_path}")
    if args.out and Path(args.out).resolve() == src_path.resolve():
        ap.error("--out must differ from --lift; generated C is not edited in place")

    exit_zero = None
    entry_reads = None
    exit_needed = None
    if args.exit_map:
        exit_map_path = Path(args.exit_map)
        if not exit_map_path.is_file():
            ap.error(f"exit map not found: {exit_map_path}")
        exit_zero = _load_exit_zero(exit_map_path)
    if args.call_effects:
        ce_path = Path(args.call_effects)
        if not ce_path.is_file():
            ap.error(f"call-effects map not found: {ce_path}")
        zero, exit_needed, entry_reads = _load_call_effects(ce_path)
        exit_zero = zero if exit_zero is None else (exit_zero | zero)

    text = src_path.read_text(encoding="utf-8", errors="replace")
    rep, out_lines = analyze_text(
        text, str(src_path), scan_helpers=args.scan_helpers,
        exit_zero=exit_zero, trust_exit_map=args.trust_exit_map,
        entry_reads=entry_reads, exit_needed=exit_needed,
        apply_helpers=args.apply_helpers,
    )
    mode = "apply-to-copy" if args.out else "report-only"
    if args.scan_helpers:
        mode += "+helper-scan"
    if args.apply_helpers:
        mode += "+helper-apply"
    if exit_zero is not None:
        mode += "+exit-map" + ("-trusted" if args.trust_exit_map else "-untrusted")
    if entry_reads is not None:
        mode += "+entry-gate"

    if args.out:
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.out).write_text("".join(out_lines), encoding="utf-8", newline="")
        for f in rep.findings:
            if f.status == "would-rewrite":
                f.status = "rewritten"
            elif f.status == "helper-would-rewrite" and args.apply_helpers:
                f.status = "helper-rewritten"

    if args.report:
        Path(args.report).parent.mkdir(parents=True, exist_ok=True)
        Path(args.report).write_text(
            json.dumps(_report_dict(rep, mode), indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )

    if not args.quiet:
        print(
            f"{mode}: {rep.path}: functions={rep.functions} "
            f"candidates={rep.candidates} rewrites={rep.rewrites} skipped={rep.skipped}"
        )
        if args.scan_helpers:
            print(
                f"helper-scan: candidates={rep.helper_candidates} "
                f"rewrites={rep.helper_rewrites} "
                f"mask_shrinks={rep.helper_mask_shrinks} "
                f"skipped={rep.helper_skipped} reasons={rep.helper_skip_reasons}"
            )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

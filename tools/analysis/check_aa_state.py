#!/usr/bin/env python3
"""T0: the render-state shadow, the restore and the read-back are one set.

The layer-mask protocol rewrites render state the guest set.  For that to be
invisible it needs four things to agree, and nothing in the language makes them
agree:

  * `state_call` keeps a shadow of every state it rewrites;
  * `restore_guest` writes every shadowed state back, from that state's own
    shadow field;
  * `shadow_get` answers `GetRenderState` from the shadow for the same states,
    or an engine that saves and restores state by reading it sees our values;
  * `guest_defaults` resets every shadowed field to the D3D9 default, because a
    `Reset` puts the device back to those defaults - a stale shadow would be
    pushed into the freshly reset device on the next restore.

A state added to one of the four lists and forgotten in another is silent: the
device keeps our blend equation after `Present` (colour divergence for the rest
of the session), or the guest reads `DESTALPHA` where it asked for
`DESTALPHA` but had set `INVDESTALPHA`, or a restore after `Reset` writes a
value from before the reset.  `aa_keys` covers only which *keys* reach the
protocol; it cannot see inside these lists.

The last checks here cover AA-10: a device is given the guest's state back
before this module forgets it, both on `Present` and when the device is
dropped - a failed `Reset` can leave the guest drawing on the same device.

Usage:
    python3 tools/analysis/check_aa_state.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / "runtime/hle/d3d9/layer_aa.cpp"

RS = "D3DRS_"
CASE_TSS = re.compile(r"case\s+(D3DRS_\w+)\s*:")


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def func_body(text, name):
    match = re.search(r"\b%s\s*\(" % re.escape(name), text)
    if not match:
        return None
    start = text.find("{", match.end())
    if start < 0:
        return None
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
    return None


def case_blocks(body):
    """{D3DRS_X: chunk} for the `case D3DRS_X:` labels in a switch body."""
    out = {}
    marks = list(CASE_TSS.finditer(body))
    for i, mark in enumerate(marks):
        end = marks[i + 1].start() if i + 1 < len(marks) else len(body)
        out[mark.group(1)] = body[mark.end():end]
    return out


def shadowed_states(body):
    """{state: field} for every case that assigns a `g.guest.<field>`."""
    out = {}
    for state, chunk in case_blocks(body).items():
        field = re.search(r"g\.guest\.(\w+)\s*=", chunk)
        if field:
            out[state] = field.group(1)
    return out


def restored_states(body):
    """{state: field} for every SetRenderState that restores from the shadow."""
    out = {}
    for m in re.finditer(r"SetRenderState\(\s*(D3DRS_\w+)\s*,\s*([^;]+?)\)\s*;",
                         body):
        fields = re.findall(r"g\.guest\.(\w+)", m.group(2))
        if fields:
            out[m.group(1)] = fields[-1]
    return out


def read_back_states(body):
    out = {}
    for state, chunk in case_blocks(body).items():
        field = re.search(r"g\.guest\.(\w+)", chunk)
        if field:
            out[state] = field.group(1)
    return out


def default_fields(body):
    return {m.group(1) for m in re.finditer(r"->(\w+)\s*=", body)}


def present_chunk(text):
    """The Present case body of layer_aa_call (0x0111 / 0x0303).

    Present is a fall-through pair: `case 0x0111:` is immediately followed by
    `case 0x0303:` and the body belongs to both.  Jump over label-only
    fall-throughs when looking for the end of the body.
    """
    marks = list(re.finditer(r"\n    case (0x[0-9a-f]{4}):", text))
    idx = next((i for i, m in enumerate(marks)
                if m.group(1) == "0x0111"), None)
    if idx is None:
        return None
    end_idx = idx + 1
    while (end_idx < len(marks)
           and marks[end_idx].start() - marks[end_idx - 1].end() < 40):
        end_idx += 1
    end = marks[end_idx].start() if end_idx < len(marks) else len(text)
    return text[marks[idx].start():end]


def analyse(text):
    fails = []
    text = strip_comments(text)

    call = func_body(text, "state_call")
    restore = func_body(text, "restore_guest")
    get = func_body(text, "shadow_get")
    defaults = func_body(text, "guest_defaults")
    drop = func_body(text, "layer_aa_drop_device")
    for name, body in (("state_call", call), ("restore_guest", restore),
                       ("shadow_get", get), ("guest_defaults", defaults),
                       ("layer_aa_drop_device", drop)):
        if body is None:
            fails.append("%s not found" % name)
    if fails:
        return fails

    shadow = shadowed_states(call)
    back = restored_states(restore)
    read = read_back_states(get)
    dflt = default_fields(defaults)

    if not shadow:
        fails.append("state_call shadows no render state at all")

    missing = sorted(set(shadow) - set(back))
    extra = sorted(set(back) - set(shadow))
    if missing:
        fails.append("shadowed but never restored (the device keeps our value "
                     "after Present): %s" % ", ".join(missing))
    if extra:
        fails.append("restored but not shadowed (restores a value nobody "
                     "tracks): %s" % ", ".join(extra))

    for state in sorted(set(shadow) & set(back)):
        if shadow[state] != back[state]:
            fails.append("restore of %s reads g.guest.%s, but the shadow "
                         "stores it in g.guest.%s" %
                         (state, back[state], shadow[state]))

    missing = sorted(set(shadow) - set(read))
    if missing:
        fails.append("shadowed but not answered by GetRenderState (the guest "
                     "would read our substituted value): %s"
                     % ", ".join(missing))
    for state in sorted(set(shadow) & set(read)):
        if shadow[state] != read[state]:
            fails.append("GetRenderState for %s answers from g.guest.%s, the "
                         "shadow keeps g.guest.%s" %
                         (state, read[state], shadow[state]))

    want_fields = set(shadow.values())
    missing = sorted(want_fields - dflt)
    if missing:
        fails.append("guest_defaults does not reset %s; after a Reset the "
                     "shadow would push pre-Reset values into a device that "
                     "is back at the D3D9 defaults" % ", ".join(missing))

    # AA-10: the guest's state goes back before the pointer is forgotten, and
    # on Present, which is where a frame's takeover ends.
    if "restore_guest" not in drop:
        fails.append("layer_aa_drop_device does not restore the guest's state "
                     "before forgetting the device (a failed Reset leaves the "
                     "guest drawing with our blend equation)")
    else:
        first_restore = drop.find("restore_guest")
        nulls = drop.find("g.dev = NULL")
        if 0 <= nulls < first_restore:
            fails.append("layer_aa_drop_device clears g.dev before "
                         "restore_guest(), so the restore is a no-op")

    present = present_chunk(text)
    if present is None:
        fails.append("the Present case (0x0111) is not in layer_aa_call")
    elif "restore_guest" not in present:
        fails.append("Present does not restore the guest's state")

    return fails


def self_test():
    original = SOURCE.read_text(encoding="utf-8")
    bad = 0

    def drop_line(text, needle, after=None, last=False):
        """Remove one occurrence, anchored so the mutation hits its target.

        Several call sites share the same text (both `apply_color_op` and
        `restore_guest` write D3DRS_BLENDOP from the shadow), so an unanchored
        replace silently mutates the wrong function and the self-test then
        "passes" for the wrong reason.
        """
        if last:
            index = text.rfind(needle)
        else:
            base = text.find(after) if after else 0
            index = text.find(needle, base if base >= 0 else 0)
        if index < 0:
            return text
        return text[:index] + text[index + len(needle):]

    def case(label, want_ok, mutate=None):
        nonlocal bad
        text = mutate(original) if mutate else original
        if mutate and text == original:
            bad += 1
            print("  %s %-46s mutation did not apply" % ("FAIL", label))
            return
        fails = analyse(text)
        good = (not fails) == want_ok
        if not good:
            bad += 1
        print("  %s %-46s %s" % ("ok  " if good else "FAIL", label,
                                 "clean" if not fails else fails[0][:64]))

    case("unchanged source passes", True)

    case("a state dropped from restore_guest", False,
         lambda t: drop_line(
             t, "    g.dev->SetRenderState(D3DRS_BLENDOP, g.guest.op);\n",
             after="void restore_guest"))

    case("a state restored from the wrong shadow field", False,
         lambda t: t.replace(
             "g.dev->SetRenderState(D3DRS_DESTBLENDALPHA, g.guest.dst_a);",
             "g.dev->SetRenderState(D3DRS_DESTBLENDALPHA, g.guest.src_a);", 1))

    case("a state shadowed but not answered by GetRenderState", False,
         lambda t: t.replace(
             "    case D3DRS_BLENDOPALPHA:             v = g.guest.op_a;  break;\n",
             "", 1))

    case("a new shadowed state nobody restores", False,
         lambda t: t.replace(
             "    case D3DRS_ALPHABLENDENABLE:",
             "    case D3DRS_ZWRITEENABLE:\n        g.guest.zw = v;\n"
             "        break;\n    case D3DRS_ALPHABLENDENABLE:", 1))

    case("guest_defaults forgets a field", False,
         lambda t: t.replace("    s->op_a  = D3DBLENDOP_ADD;\n", "", 1))

    case("drop_device no longer restores", False,
         lambda t: t.replace(
             "    restore_guest();\n    g.dev = NULL;", "    g.dev = NULL;", 1))

    case("drop_device restores after clearing the pointer", False,
         lambda t: t.replace(
             "    restore_guest();\n    g.dev = NULL;",
             "    g.dev = NULL;\n    restore_guest();", 1))

    case("Present no longer restores", False,
         lambda t: drop_line(
             t, "            restore_guest();\n", last=True))

    total = 9
    print("self-test: %s (%d case(s))" % ("FAILED" if bad else "passed", total))
    return 1 if bad else 0


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)

    if a.self_test:
        return self_test()

    text = SOURCE.read_text(encoding="utf-8")
    fails = analyse(text)
    body = strip_comments(text)

    shadow = shadowed_states(func_body(body, "state_call") or "")
    for state in sorted(shadow):
        print("  ok   %-34s g.guest.%s (shadow, restore, read-back, default)"
              % (state, shadow[state]))
    if fails:
        for line in fails:
            print("  FAIL " + line)
        print("render-state shadow: FAILED (%d)" % len(fails))
        return 1
    print("render-state shadow: ok (%d state(s), restore before drop, Present "
          "restores)" % len(shadow))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

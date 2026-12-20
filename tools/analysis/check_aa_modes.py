#!/usr/bin/env python3
"""T0: one AA mode string, from the spinner to the shaders.

`WC3_AA_MODE` is the only thing that decides whether FXAA/SMAA runs, and it is
set in four languages that no compiler checks against each other:

    LaunchContract.AA_MODES      ordered list, index == the int that crosses JNI
    Wc3GameActivity.java         AA_MODES.indexOf(<stored string>) -> int
    host_shell.c                 `aa_mode == 5 ? "layer-fxaa" : ...` -> env
    layer_aa.cpp                 strcmp(m, "layer-fxaa") -> the mask protocol
    present_aa.cpp               strcmp(mode, "layer-fxaa") -> AA_FXAA + mask

Every link is silent when it breaks: reorder one entry and the spinner selects
a different filter, spell a string differently and the mode falls back to
`off` after the guest is already running, drop `layer-smaa` from
`layer_aa_mode_wanted` and the filter runs without a mask, map the layer mode to
the wrong filter in the present pass and the bridge writes a mask nobody reads.
None of that fails a build, and the only other detector is P7/P8 on a device,
which needs a build command and a person at the controls.

This check pins the whole chain, including the JNI parameter order (`host_shell.c`
warns in a comment that C cannot type-check it): a mode int landing in the
`pan_speed_percent` slot is exactly the kind of break that leaves the feature
inert.  It reads Kotlin, Java, C and C++ source, so it needs no compiler.

Usage:
    python3 tools/analysis/check_aa_modes.py [--self-test]
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
CONTRACT = ROOT / "apps/android_gameactivity/app/src/main/java/wc3/recomp/launch/LaunchContract.kt"
ACTIVITY = ROOT / "apps/android_gameactivity/app/src/main/java/wc3/recomp/LaunchSettingsActivity.kt"
JAVA = ROOT / "apps/android_gameactivity/app/src/main/java/wc3/recomp/Wc3GameActivity.java"
SHELL = (ROOT / "apps/android_gameactivity/src/main/cpp/host_shell.c",
         ROOT / "apps/android_gameactivity/src/main/cpp/host_shell_cpu.h",
         ROOT / "apps/android_gameactivity/src/main/cpp/host_shell_overlay.h")
BRIDGE = ROOT / "runtime/hle/d3d9/layer_aa.cpp"
PRESENT = ROOT / "runtime/gfx/android/present_aa.cpp"

# The order is the wire format: the index of an entry is the int that crosses
# JNI and is turned back into a string by host_shell.c.  Inserting a mode in the
# middle is a protocol change, not a list edit.
EXPECTED = [
    ("AA_MODE_OFF", "off"),
    ("AA_MODE_LAYER_FXAA", "layer-fxaa"),
    ("AA_MODE_LAYER_SMAA", "layer-smaa"),
    ("AA_MODE_MSAA2", "msaa2"),
    ("AA_MODE_MSAA4", "msaa4"),
]
LAYER = {"layer-fxaa", "layer-smaa"}
# The post-process has no full-frame variant: both filters are layer-masked.
FXAA_MODES = {"layer-fxaa"}
SMAA_MODES = {"layer-smaa"}
# msaa2/msaa4 are D3D9 multisample counts: the present pass must not run a
# filter for them, or MSAA and FXAA/SMAA would both be on.
MSAA = {"msaa2", "msaa4"}
# The removed full-frame spellings.  They may survive only as input aliases for
# a preference saved by an older build, never as an AA_MODES entry.
RETIRED_AA_MODES = {"fxaa", "smaa"}

JNI_TYPES = {"jint": "int", "jboolean": "boolean", "jstring": "String",
             "jfloat": "float", "jlong": "long", "jdouble": "double"}


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r"/\*.*?\*/", " ", text, flags=re.S)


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


def balanced(text, start, open_ch="(", close_ch=")"):
    """The text between `start` (at the opening brace) and its partner."""
    depth = 0
    for i in range(start, len(text)):
        if text[i] == open_ch:
            depth += 1
        elif text[i] == close_ch:
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
    return None


def snake(name):
    return re.sub(r"(?<!^)(?=[A-Z])", "_", name).lower()


def kotlin_constants(text):
    return {m.group(1): m.group(2) for m in
            re.finditer(r'const\s+val\s+(AA_MODE_\w+)\s*=\s*"([^"]*)"', text)}


def kotlin_order(text):
    index = text.find("val AA_MODES = listOf(")
    if index < 0:
        return None
    body = balanced(text, text.find("(", index))
    return re.findall(r"\bAA_MODE_\w+", body) if body is not None else None


def activity_modes(text):
    index = text.find("aaModeOptions = listOf(")
    if index < 0:
        return None
    body = balanced(text, text.find("(", index))
    return re.findall(r"LaunchContract\.(AA_MODE_\w+)", body) if body is not None else None


def jni_java(text):
    index = text.find("nativeApplyLaunchSettings(")
    if index < 0:
        return None
    body = balanced(text, text.find("(", index))
    if body is None:
        return None
    out = []
    for part in body.split(","):
        words = part.split()
        if len(words) < 2:
            continue
        out.append((words[0], snake(words[-1])))
    return out


def jni_c(text):
    index = text.find("Java_wc3_recomp_Wc3GameActivity_nativeApplyLaunchSettings(")
    if index < 0:
        return None
    body = balanced(text, text.find("(", index))
    if body is None:
        return None
    out = []
    for part in body.split(",")[2:]:           # drop JNIEnv and jclass
        words = part.split()
        if len(words) < 2:
            continue
        ctype = words[0]
        if ctype not in JNI_TYPES:
            return None
        out.append((JNI_TYPES[ctype], words[-1]))
    return out


def shell_map(text):
    match = re.search(r"const char \*mode = ([^;]+);", text)
    if not match:
        return None, None
    expr = match.group(1)
    mapping = {int(i): s for i, s in
               re.findall(r'aa_mode == (\d+) \? "([^"]*)"', expr)}
    default = re.findall(r':\s*"([^"]*)"', expr)
    return mapping, (default[-1] if default else None)


def bridge_modes(text):
    body = func_body(text, "layer_aa_mode_wanted")
    if body is None:
        return None
    return set(re.findall(r'strcmp\(\s*m\s*,\s*"([^"]*)"\s*\)', body))


def migration_map(text):
    """{retired spelling: AA_MODE_* constant} from normalizeAaMode."""
    body = func_body(text, "normalizeAaMode")
    if body is None:
        return None
    return dict(re.findall(r'"([^"]*)"\s*->\s*(AA_MODE_\w+)', body))


def present_modes(text):
    """{AA_TOKEN: {mode strings that select it}} from aa_load_mode's ternary."""
    body = func_body(text, "aa_load_mode")
    if body is None:
        return None
    start = body.find("g_modeRequested =")
    if start < 0:
        return None
    expr = body[start:body.find(";", start)]
    groups = {}
    cursor = 0
    for match in re.finditer(r"\?\s*(AA_\w+)", expr):
        literals = set(re.findall(r'"([^"]*)"', expr[cursor:match.start()]))
        groups.setdefault(match.group(1), set()).update(literals)
        cursor = match.end()
    rest = set(re.findall(r'"([^"]*)"', expr[cursor:]))
    return groups, rest


def analyse(texts):
    fails = []
    contract, activity, java, shell, bridge, present = texts

    # --- 1. the Kotlin list is the wire format ---------------------------
    consts = kotlin_constants(contract)
    order = kotlin_order(contract)
    if order is None:
        fails.append("LaunchContract.AA_MODES not found")
    else:
        want = [name for name, _ in EXPECTED]
        if order != want:
            fails.append("AA_MODES order is %s, expected %s: the index is the "
                         "int that crosses JNI, so a reordering silently picks "
                         "a different filter" % (order, want))
    for name, value in EXPECTED:
        if consts.get(name) != value:
            fails.append("%s is %r, expected %r" % (name, consts.get(name),
                                                    value))
    for name, value in sorted(consts.items()):
        if value in RETIRED_AA_MODES:
            fails.append("%s is %r: the full-frame modes were removed, the "
                         "UI offers only the layer-masked filters"
                         % (name, value))

    # --- 1b. a saved full-frame choice keeps its meaning ------------------
    migrated = migration_map(contract)
    want_migrated = {"fxaa": "AA_MODE_LAYER_FXAA",
                     "smaa": "AA_MODE_LAYER_SMAA"}
    if migrated is None:
        fails.append("LaunchContract.normalizeAaMode not found: a preference "
                     "saved as 'fxaa'/'smaa' would silently turn AA off")
    elif migrated != want_migrated:
        fails.append("normalizeAaMode maps %s, expected %s"
                     % (sorted(migrated.items()), sorted(want_migrated.items())))

    # --- 2. the spinner offers every mode -------------------------------
    offered = activity_modes(activity)
    if offered is None:
        fails.append("aaModeOptions not found in LaunchSettingsActivity")
    else:
        missing = [n for n, _ in EXPECTED if n not in offered]
        if missing:
            fails.append("the AA spinner cannot select %s: the mode exists in "
                         "AA_MODES but no label maps to it"
                         % ", ".join(missing))
        extra = [n for n in offered if n not in dict(EXPECTED)]
        if extra:
            fails.append("the AA spinner offers %s, which is not in AA_MODES"
                         % ", ".join(extra))

    # --- 3. the mode crosses JNI by index -------------------------------
    if "AA_MODES.indexOf(" not in java:
        fails.append("Wc3GameActivity does not derive the mode with "
                     "AA_MODES.indexOf(<stored string>): a hardcoded index "
                     "drifts from the list")
    jp, cp = jni_java(java), jni_c(shell)
    if jp is None:
        fails.append("the Java native declaration of "
                     "nativeApplyLaunchSettings was not found")
    if cp is None:
        fails.append("the JNI entry point in host_shell.c was not found")
    if jp is not None and cp is not None:
        if len(jp) != len(cp):
            fails.append("nativeApplyLaunchSettings has %d parameters in Java "
                         "and %d in host_shell.c" % (len(jp), len(cp)))
        for i, (a, b) in enumerate(zip(jp, cp), 1):
            if a != b:
                fails.append("JNI parameter %d is %s %s in Java and %s %s in "
                             "host_shell.c" % (i, a[0], a[1], b[0], b[1]))
                break
        else:
            if jp[-1][1] != "aa_mode":
                fails.append("the AA mode is not the last JNI parameter any "
                             "more (it is %r): update this gate deliberately"
                             % (jp[-1],))

    # --- 4. the int becomes the same strings ----------------------------
    mapping, default = shell_map(shell)
    if mapping is None:
        fails.append("host_shell.c does not build WC3_AA_MODE from aa_mode")
    else:
        for index, (_, value) in enumerate(EXPECTED):
            if index == 0:
                continue
            if mapping.get(index) != value:
                fails.append("aa_mode == %d sets %r, but AA_MODES[%d] is %r"
                             % (index, mapping.get(index), index, value))
        if default != "off":
            fails.append("an unknown aa_mode falls through to %r, not 'off'"
                         % default)
        stray = sorted(set(mapping.values()) - {v for _, v in EXPECTED})
        if stray:
            fails.append("host_shell.c maps an index to %s, which is not an "
                         "AA_MODES value" % ", ".join(map(repr, stray)))

    # --- 5. the bridge and the present pass agree on the layer modes -----
    wanted = bridge_modes(bridge)
    if wanted is None:
        fails.append("layer_aa_mode_wanted not found")
    elif wanted != LAYER:
        fails.append("layer_aa_mode_wanted treats %s as layer modes, expected "
                     "%s: a mode missing here runs the filter with no mask, an "
                     "extra one writes a mask nothing reads"
                     % (sorted(wanted), sorted(LAYER)))

    groups = present_modes(present)
    if groups is None:
        fails.append("aa_load_mode not found")
    else:
        table, rest = groups
        if table.get("AA_FXAA") != FXAA_MODES:
            fails.append("aa_load_mode maps %s to AA_FXAA, expected %s"
                         % (sorted(table.get("AA_FXAA", [])),
                            sorted(FXAA_MODES)))
        if table.get("AA_SMAA") != SMAA_MODES:
            fails.append("aa_load_mode maps %s to AA_SMAA, expected %s"
                         % (sorted(table.get("AA_SMAA", [])),
                            sorted(SMAA_MODES)))
        unread = rest - MSAA - {"off"}
        if unread:
            fails.append("aa_load_mode reads %s but never selects a filter for "
                         "it" % ", ".join(sorted(unread)))
        msaa_in_pass = {v for v in MSAA if v in rest}
        if msaa_in_pass:
            fails.append("aa_load_mode mentions %s: MSAA is a D3D9 multisample "
                         "mode and must stay exclusive with the post-process"
                         % ", ".join(sorted(msaa_in_pass)))

    return fails


def read(path):
    parts = path if isinstance(path, (tuple, list)) else (path,)
    texts = []
    for part in parts:
        if part.is_file():
            texts.append(strip_comments(part.read_text(encoding="utf-8",
                                                       errors="replace")))
    return "\n".join(texts)


def self_test():
    originals = [read(p) for p in (CONTRACT, ACTIVITY, JAVA, SHELL, BRIDGE,
                                   PRESENT)]
    bad = 0
    total = 0

    def case(label, index, old, new):
        nonlocal bad, total
        total += 1
        texts = list(originals)
        if old not in texts[index]:
            bad += 1
            print("  %s %-54s mutation did not apply" % ("FAIL", label))
            return
        texts[index] = texts[index].replace(old, new, 1)
        fails = analyse(texts)
        if not fails:
            bad += 1
        print("  %s %-54s %s" % ("ok  " if fails else "FAIL", label,
                                 fails[0] if fails else "not detected"))

    good = analyse(originals)
    if good:
        bad += 1
        print("  FAIL %-54s %s" % ("unmodified tree", good[0]))
    else:
        print("  ok   %-54s no findings" % "unmodified tree")

    case("shell maps index 1 to a retired mode", 3,
         'aa_mode == 1 ? "layer-fxaa"', 'aa_mode == 1 ? "fxaa"')
    case("shell drops the layer-smaa mapping", 3,
         'aa_mode == 2 ? "layer-smaa"', 'aa_mode == 2 ? "smaa"')
    case("kotlin constant respelled", 0,
         'AA_MODE_LAYER_SMAA = "layer-smaa"', 'AA_MODE_LAYER_SMAA = "layersmaa"')
    case("AA_MODES reordered", 0,
         "        AA_MODE_LAYER_FXAA,\n        AA_MODE_LAYER_SMAA,",
         "        AA_MODE_LAYER_SMAA,\n        AA_MODE_LAYER_FXAA,")
    case("retired mode returns as a constant", 0,
         'const val AA_MODE_MSAA2 = "msaa2"',
         'const val AA_MODE_FXAA = "fxaa"\n    const val AA_MODE_MSAA2 = "msaa2"')
    case("migration drops the saved fxaa alias", 0,
         '"fxaa" -> AA_MODE_LAYER_FXAA', '"fxaa" -> AA_MODE_OFF')
    case("bridge drops a layer mode", 4,
         'strcmp(m, "layer-fxaa") == 0 ||\n                     '
         'strcmp(m, "layer-smaa") == 0',
         'strcmp(m, "layer-fxaa") == 0')
    case("present maps layers to the wrong filter", 5,
         "? AA_SMAA", "? AA_FXAA")
    case("present reads the retired full-frame mode", 5,
         'std::strcmp(mode, "layer-fxaa") == 0',
         'std::strcmp(mode, "fxaa") == 0')
    case("spinner loses a mode", 1,
         "                LaunchContract.AA_MODE_LAYER_SMAA,\n", "")
    case("mode computed from a literal", 2,
         "LaunchContract.AA_MODES.indexOf(", "1 + (")
    case("JNI parameters swapped", 3,
         "jint max_fps, jint menu_max_fps,\n"
         "    jboolean menu_max_fps_enabled, jint background_max_fps,\n"
         "    jint aa_mode",
         "jint max_fps, jint background_max_fps,\n"
         "    jboolean menu_max_fps_enabled, jint menu_max_fps,\n"
         "    jint aa_mode")

    print("self-test: %s (%d/%d)" %
          ("FAILED" if bad else "passed", total - bad, total))
    return 1 if bad else 0


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args(argv)

    if a.self_test:
        return self_test()

    texts = [read(p) for p in (CONTRACT, ACTIVITY, JAVA, SHELL, BRIDGE,
                               PRESENT)]
    for path, text in zip((CONTRACT, ACTIVITY, JAVA, SHELL, BRIDGE, PRESENT),
                          texts):
        if not text:
            name = (path.relative_to(ROOT) if isinstance(path, pathlib.Path)
                    else ", ".join(str(p.relative_to(ROOT)) for p in path))
            print("  FAIL %s: missing" % name)
            return 1
    fails = analyse(texts)
    for f in fails:
        print("  FAIL %s" % f)
    if fails:
        print("AA mode chain: FAILED (%d)" % len(fails))
        return 1
    print("AA mode chain: ok (5 modes: Kotlin list, spinner, JNI order, "
          "host_shell, bridge, present)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

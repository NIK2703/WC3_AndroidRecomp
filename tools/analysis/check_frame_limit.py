#!/usr/bin/env python3
"""T0: the guest frame-rate cap crosses settings, JNI and the D3D9 bridge.

The product default is 60 FPS, enforced by the HLE D3D9 Present pacer rather
than by DXVK.  The contract spans files no compiler checks against each other:

    LaunchContract.kt        KEY_MAX_FPS / DEFAULT_MAX_FPS / DXVK keys
    LaunchSettings*.kt       persist, migrate, bundle and save maxFps
    LaunchSettingsActivity   frame-rate slider and save
    Wc3GameActivity.java     read maxFps, pass before aaMode, writeDxvkConfig
    host_shell_overlay.h     max_fps -> WC3_MAX_FPS, unsetenv DXVK_FRAME_RATE
    runtime/hle/d3d9/...     frame_pacer on both Present entry points
    cmake/Wc3LegacyBoot.cmake compiles frame_pacer.cpp into wc3_hle_d3d9

Reads source text only; needs no compiler or device.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "apps" / "android_gameactivity"
JAVA_DIR = APP / "app" / "src" / "main" / "java" / "wc3" / "recomp"
RES = APP / "app" / "src" / "main" / "res"
CPP = APP / "src" / "main" / "cpp"

CONTRACT = JAVA_DIR / "launch" / "LaunchContract.kt"
SETTINGS = JAVA_DIR / "launch" / "LaunchSettings.kt"
STORE = JAVA_DIR / "launch" / "LaunchSettingsStore.kt"
DXVK_OPTIONS = JAVA_DIR / "launch" / "DxvkConfigOptions.kt"
ACTIVITY = JAVA_DIR / "LaunchSettingsActivity.kt"
GAME = JAVA_DIR / "Wc3GameActivity.java"
SHELL = CPP / "host_shell_overlay.h"
THIN = ROOT / "runtime" / "hle" / "d3d9" / "d3d9_thin.cpp"
PACER_H = ROOT / "runtime" / "hle" / "d3d9" / "frame_pacer.h"
PACER_CPP = ROOT / "runtime" / "hle" / "d3d9" / "frame_pacer.cpp"
CMAKE = ROOT / "cmake" / "Wc3LegacyBoot.cmake"
LAYOUT = RES / "layout" / "page_launch_video.xml"
STRINGS = RES / "values" / "strings.xml"
TEST = ROOT / "tests" / "frame_pacer_test.c"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def main() -> int:
    fails: list[str] = []
    texts = {p: read(p) for p in (
        CONTRACT, SETTINGS, STORE, DXVK_OPTIONS, ACTIVITY, GAME, SHELL,
        THIN, PACER_H, PACER_CPP, CMAKE, LAYOUT, STRINGS, TEST,
    )}
    contract = texts[CONTRACT]
    settings = texts[SETTINGS]
    store = texts[STORE]
    activity = texts[ACTIVITY]
    game = texts[GAME]
    shell = texts[SHELL]
    thin = texts[THIN]
    pacer_h = texts[PACER_H]
    pacer_cpp = texts[PACER_CPP]
    cmake = texts[CMAKE]
    layout = texts[LAYOUT]
    strings = texts[STRINGS]
    test = texts[TEST]

    # 1. Contract constants and DXVK key filter.
    if not re.search(r'const val KEY_MAX_FPS\s*=\s*"max_fps"', contract):
        fails.append("LaunchContract.KEY_MAX_FPS is not \"max_fps\"")
    if not re.search(r'const val DEFAULT_MAX_FPS\s*=\s*60\b', contract):
        fails.append("DEFAULT_MAX_FPS is not 60")
    if not re.search(r'const val MIN_MAX_FPS\s*=\s*20\b', contract):
        fails.append("MIN_MAX_FPS is not 20")
    if not re.search(r'const val MAX_MAX_FPS\s*=\s*240\b', contract):
        fails.append("MAX_MAX_FPS is not 240")
    for needle in ("normalizeMaxFps", "isDxvkFrameRateKey",
                   "stripDxvkFrameRateOptions", "legacyDxvkMaxFps",
                   '"d3d9.maxFrameRate"', '"dxvk.maxFrameRate"'):
        if needle not in contract:
            fails.append(f"LaunchContract is missing {needle}")
    m = re.search(r'const val DEFAULT_DXVK_CONFIG\s*=\s*"([^"]*)"', contract)
    if not m:
        fails.append("DEFAULT_DXVK_CONFIG declaration not found")
    elif "maxFrameRate" in m.group(1):
        fails.append("DEFAULT_DXVK_CONFIG still contains maxFrameRate")
    if "MAX_FPS_OPTIONS" in contract:
        fails.append("removed MAX_FPS_OPTIONS dropdown list is still present")

    # 2. Settings, store and migration.
    if not re.search(r'val maxFps\s*:\s*Int\s*=\s*LaunchContract\.DEFAULT_MAX_FPS',
                     settings):
        fails.append("LaunchSettings.maxFps default is not DEFAULT_MAX_FPS")
    if not re.search(r'putInt\(\s*LaunchContract\.KEY_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeMaxFps\(\s*maxFps\s*\)\s*\)',
                     settings):
        fails.append("LaunchSettings.toBundle does not persist normalized maxFps")
    if "KEY_MAX_FPS" not in store:
        fails.append("LaunchSettingsStore does not use KEY_MAX_FPS")
    if "legacyDxvkMaxFps" not in store:
        fails.append("LaunchSettingsStore does not migrate the legacy DXVK cap")
    if "stripDxvkFrameRateOptions" not in store:
        fails.append("LaunchSettingsStore does not strip DXVK frame-rate rows")
    if not re.search(r'\.putInt\(\s*KEY_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeMaxFps\(\s*settings\.maxFps\s*\)',
                     store):
        fails.append("LaunchSettingsStore.save does not persist normalized maxFps")

    # 3. Settings UI: one 20..240 slider named "Ограничение частоты кадров".
    if "@+id/max_fps_slider" not in layout:
        fails.append("page_launch_video.xml has no max_fps_slider")
    if "@+id/max_fps_value" not in layout:
        fails.append("page_launch_video.xml has no max_fps_value")
    if "max_fps_spinner" in layout:
        fails.append("page_launch_video.xml still has a max FPS spinner")
    if "max_fps_spinner" in activity or "maxFpsSpinner" in activity:
        fails.append("LaunchSettingsActivity still binds max_fps_spinner")
    if "max_fps_slider" not in activity or "bindMaxFpsSlider" not in activity:
        fails.append("LaunchSettingsActivity does not bind max_fps_slider")
    if "settings.maxFps" not in activity or "maxFps =" not in activity:
        fails.append("LaunchSettingsActivity does not load/save maxFps")
    if "launch_max_fps_label" not in strings:
        fails.append("strings.xml has no launch_max_fps_label")
    if "Ограничение частоты кадров" not in strings:
        fails.append("strings.xml label is not «Ограничение частоты кадров»")
    if "launch_max_fps_value" not in strings:
        fails.append("strings.xml has no launch_max_fps_value")
    if "d3d9.maxFrameRate" in strings:
        fails.append("strings.xml still suggests the forced-off DXVK key")

    # 4. DXVK option catalogue no longer offers the forced-off keys.
    dxvk_options = texts[DXVK_OPTIONS]
    for key in ("d3d9.maxFrameRate", "dxvk.maxFrameRate"):
        if f'"{key}"' in dxvk_options:
            fails.append(f"DxvkConfigOptions still offers {key}")

    # 5. Java JNI order, read and dxvk.conf contents.
    jni = re.search(r'nativeApplyLaunchSettings\s*\((.*?)\);', game, re.S)
    if not jni:
        fails.append("Wc3GameActivity nativeApplyLaunchSettings declaration "
                     "not found")
    else:
        params = [p.strip() for p in jni.group(1).split(",") if p.strip()]
        if len(params) < 2 or "maxFps" not in params[-2] or "aaMode" not in params[-1]:
            fails.append("Java nativeApplyLaunchSettings must end "
                         "with maxFps, aaMode")
    if not re.search(r'KEY_MAX_FPS,\s*LaunchContract\.DEFAULT_MAX_FPS', game):
        fails.append("Wc3GameActivity does not read KEY_MAX_FPS with the "
                     "60 FPS default")
    if "normalizeMaxFps" not in game:
        fails.append("Wc3GameActivity does not normalize maxFps")
    if not re.search(r'Intent\.putExtra\(|nativeApplyLaunchSettings\(', game):
        fails.append("Wc3GameActivity native call not found")
    if not re.search(r'stripDxvkFrameRateOptions\(\s*config\s*\)', game):
        fails.append("writeDxvkConfig does not strip frame-rate rows")
    for row in ("d3d9.maxFrameRate = -1", "dxvk.maxFrameRate = -1"):
        if row not in game:
            fails.append(f"writeDxvkConfig does not append `{row}`")
    # The append must come after the strip and before the file write.
    m_strip = re.search(r'stripDxvkFrameRateOptions\(\s*config\s*\)', game)
    m_append = re.search(r'd3d9\.maxFrameRate = -1', game)
    m_write = re.search(r'FileOutputStream', game[m_append.start():]) \
        if m_append else None
    if m_strip and m_append and not (m_strip.start() < m_append.start()):
        fails.append("writeDxvkConfig strips after appending -1 rows")
    if m_append and not m_write:
        fails.append("writeDxvkConfig writes dxvk.conf before the -1 rows")

    # 6. Host JNI signature, env and DXVK env cleanup.
    cjni = re.search(
        r'Java_wc3_recomp_Wc3GameActivity_nativeApplyLaunchSettings\s*\((.*?)\)\s*\{',
        shell, re.S)
    if not cjni:
        fails.append("host_shell_overlay.h JNI entry not found")
    else:
        params = [p.strip() for p in cjni.group(1).split(",") if p.strip()]
        # Drop JNIEnv and jclass from the C parameter list.
        cparams = params[2:]
        if len(cparams) < 2 or "max_fps" not in cparams[-2] or \
                "aa_mode" not in cparams[-1]:
            fails.append("host JNI signature must end with max_fps, aa_mode")
    if not re.search(r'setenv\(\s*"WC3_MAX_FPS"', shell):
        fails.append('host does not setenv("WC3_MAX_FPS")')
    if not re.search(r'unsetenv\(\s*"DXVK_FRAME_RATE"\s*\)', shell):
        fails.append('host does not unsetenv("DXVK_FRAME_RATE")')
    if "max_fps" not in shell or "fps < 20 || fps > 240" not in shell:
        fails.append("host does not normalize max_fps to 20..240")

    # 7. Present integration, in both Present cases and before the native call.
    for case, call in (("0x0111", "g_dev->Present"),
                       ("0x0303", "((IDirect3DSwapChain9 *)o->host)->Present")):
        start = thin.find(f"case {case}:")
        if start < 0:
            fails.append(f"d3d9_thin.cpp has no case {case}")
            continue
        call_at = thin.find(call, start)
        pace_at = thin.find("wc3_frame_pace_present()", start)
        if pace_at < 0:
            fails.append(f"case {case} does not call wc3_frame_pace_present")
        elif call_at < 0:
            fails.append(f"case {case} native Present call not found")
        elif pace_at > call_at:
            fails.append(f"case {case} paces after the native Present")
    if "#include \"frame_pacer.h\"" not in thin:
        fails.append("d3d9_thin.cpp does not include frame_pacer.h")
    if "frame_pacer.cpp" not in cmake or "wc3_hle_d3d9 OBJECT" not in cmake:
        fails.append("cmake does not compile frame_pacer.cpp into wc3_hle_d3d9")
    if "wc3_frame_pace_present" not in pacer_h:
        fails.append("frame_pacer.h does not declare wc3_frame_pace_present")
    if (ROOT / "runtime" / "hle" / "d3d9" / "frame_pacer.cpp").stat().st_size == 0:
        fails.append("frame_pacer.cpp is empty")

    # 8. Pacing core invariants: one clock/sleep source, no host locks.
    if re.search(r'\b_Thread_local\b|\bthread_local\b', pacer_h):
        fails.append("frame_pacer.h declares thread-local state (forbidden)")
    for api in ("pthread_mutex", "pthread_cond", "std::mutex",
                "pthread_spin", "EnterCriticalSection"):
        if api in pacer_cpp or api in pacer_h:
            fails.append(f"frame pacer uses host lock API {api}")
    if "atomic" in pacer_cpp:
        fails.append("frame pacer unexpectedly uses atomics")
    if "WC3_MAX_FPS" not in pacer_cpp or "monotonic_ns" not in pacer_cpp \
            or "sleep_ns" not in pacer_cpp:
        fails.append("runtime pacer is not wired to WC3_MAX_FPS/Wc3TimeApi/"
                     "Wc3ThreadApi")
    if "static _Thread_local Wc3FramePacer" not in pacer_cpp:
        fails.append("runtime pacer does not hold per-thread state in .cpp")
    if "frame_pacer.h" not in test or "wc3_frame_pace_parse_fps" not in test:
        fails.append("tests/frame_pacer_test.c does not cover the pacer parser")

    if fails:
        for f in fails:
            print(f"frame_limit: FAIL: {f}", file=sys.stderr)
        return 1
    print("frame_limit: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

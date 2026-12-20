#!/usr/bin/env python3
"""T0: the guest frame-rate cap crosses settings, JNI and the D3D9 bridge.

The product default is 60 FPS, enforced by the HLE D3D9 Present pacer rather
than by DXVK.  The contract spans files no compiler checks against each other:

    LaunchContract.kt        gameplay + menu + background FPS keys, defaults/ranges
    LaunchSettings*.kt       persist, migrate, bundle and save all caps
    LaunchSettingsActivity   gameplay, menu and background frame-rate sliders
    Wc3GameActivity.java     read all caps, pass before aaMode, publish visibility
    host_shell_overlay.h     caps -> WC3_*_MAX_FPS, visibility bridge, DXVK off
    overlay_mode.h           gameplay state policy shared with the overlay
    runtime/ipc/game_state   guest state bits + separate lock-free background flag
    runtime/hle/d3d9/...     Present pacer (ordinary cap, 1..30 in background)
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
THIN_PRESENT = (ROOT / "runtime" / "hle" / "d3d9" /
                "d3d9_thin_present.h")
PACER_H = ROOT / "runtime" / "hle" / "d3d9" / "frame_pacer.h"
PACER_CPP = ROOT / "runtime" / "hle" / "d3d9" / "frame_pacer.cpp"
GAME_STATE_H = ROOT / "runtime" / "ipc" / "game_state.h"
GAME_STATE_C = ROOT / "runtime" / "ipc" / "game_state.c"
CMAKE = ROOT / "cmake" / "Wc3LegacyBoot.cmake"
LAYOUT = RES / "layout" / "page_launch_video.xml"
STRINGS = RES / "values" / "strings.xml"
STRINGS_RU = RES / "values-ru" / "strings.xml"
TEST = ROOT / "tests" / "frame_pacer_test.c"
BRIDGE_H = ROOT / "runtime" / "hle" / "hle_bridge.h"
BRIDGE_C = ROOT / "runtime" / "hle" / "hle_bridge.c"
BRIDGE_TEST = ROOT / "tests" / "hle_bridge_test.c"
HLE_MAIN = ROOT / "runtime" / "hle" / "android" / "hle_android.c"
HLE_H = ROOT / "runtime" / "hle" / "android" / "hle_android.h"
HLE_PART04 = ROOT / "runtime" / "hle" / "android" / "hle_android_part04.h"
HLE_PART05 = ROOT / "runtime" / "hle" / "android" / "hle_android_part05.h"
OVERLAY = (ROOT / "runtime" / "platform" / "android" / "controls" /
           "overlay_mode.h")
OVERLAY_TEST = ROOT / "tests" / "overlay_mode_test.c"
RUN_PART01 = ROOT / "tools" / "run_tests_part01.py"


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def main() -> int:
    fails: list[str] = []
    texts = {p: read(p) for p in (
        CONTRACT, SETTINGS, STORE, DXVK_OPTIONS, ACTIVITY, GAME, SHELL,
        THIN, THIN_PRESENT, PACER_H, PACER_CPP, GAME_STATE_H, GAME_STATE_C,
        CMAKE, LAYOUT, STRINGS, STRINGS_RU, TEST, BRIDGE_H, BRIDGE_C,
        BRIDGE_TEST, HLE_MAIN, HLE_H, HLE_PART04, HLE_PART05, OVERLAY,
        OVERLAY_TEST, RUN_PART01,
    )}
    contract = texts[CONTRACT]
    settings = texts[SETTINGS]
    store = texts[STORE]
    activity = texts[ACTIVITY]
    game = texts[GAME]
    shell = texts[SHELL]
    thin = texts[THIN]
    thin_present = texts[THIN_PRESENT]
    pacer_h = texts[PACER_H]
    pacer_cpp = texts[PACER_CPP]
    game_state_h = texts[GAME_STATE_H]
    game_state_c = texts[GAME_STATE_C]
    cmake = texts[CMAKE]
    layout = texts[LAYOUT]
    strings = texts[STRINGS]
    strings_ru = texts[STRINGS_RU]
    test = texts[TEST]
    bridge_h = texts[BRIDGE_H]
    bridge_c = texts[BRIDGE_C]
    bridge_test = texts[BRIDGE_TEST]
    hle_h = texts[HLE_H]
    hle_part04 = texts[HLE_PART04]
    hle_part05 = texts[HLE_PART05]
    overlay = texts[OVERLAY]
    overlay_test = texts[OVERLAY_TEST]
    run_part01 = texts[RUN_PART01]

    # 1. Contract constants and DXVK key filter.
    for key, default, low, high in (
            ("MAX_FPS", 60, 20, 240),
            ("MENU_MAX_FPS", 60, 20, 240),
            ("BACKGROUND_MAX_FPS", 1, 1, 30)):
        if not re.search(rf'const val KEY_{key}\s*=\s*"[a-z_]+"', contract):
            fails.append(f"LaunchContract.KEY_{key} is missing")
        if not re.search(rf'const val DEFAULT_{key}\s*=\s*{default}\b',
                         contract):
            fails.append(f"DEFAULT_{key} is not {default}")
        if not re.search(rf'const val MIN_{key}\s*=\s*{low}\b', contract):
            fails.append(f"MIN_{key} is not {low}")
        if not re.search(rf'const val MAX_{key}\s*=\s*{high}\b', contract):
            fails.append(f"MAX_{key} is not {high}")
    for key, raw in (
            ("MAX_FPS", "max_fps"),
            ("MENU_MAX_FPS", "menu_max_fps"),
            ("BACKGROUND_MAX_FPS", "background_max_fps")):
        if not re.search(rf'const val KEY_{key}\s*=\s*"{raw}"', contract):
            fails.append(f"LaunchContract.KEY_{key} is not \"{raw}\"")
    if not re.search(
            r'const val KEY_MENU_MAX_FPS_ENABLED\s*=\s*'
            r'"menu_max_fps_enabled"', contract):
        fails.append("LaunchContract.KEY_MENU_MAX_FPS_ENABLED is not "
                     "\"menu_max_fps_enabled\"")
    if not re.search(
            r'const val DEFAULT_MENU_MAX_FPS_ENABLED\s*=\s*false\b',
            contract):
        fails.append("DEFAULT_MENU_MAX_FPS_ENABLED is not false (default off)")
    for needle in ("normalizeMaxFps", "normalizeMenuMaxFps",
                   "normalizeBackgroundMaxFps",
                   "isDxvkFrameRateKey", "stripDxvkFrameRateOptions",
                   "legacyDxvkMaxFps", '"d3d9.maxFrameRate"',
                   '"dxvk.maxFrameRate"'):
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
    if not re.search(
            r'val menuMaxFpsEnabled\s*:\s*Boolean\s*=\s*'
            r'LaunchContract\.DEFAULT_MENU_MAX_FPS_ENABLED', settings):
        fails.append("LaunchSettings.menuMaxFpsEnabled default is not "
                     "DEFAULT_MENU_MAX_FPS_ENABLED")
    if not re.search(
            r'val menuMaxFps\s*:\s*Int\s*=\s*'
            r'LaunchContract\.DEFAULT_MENU_MAX_FPS', settings):
        fails.append("LaunchSettings.menuMaxFps default is not "
                     "DEFAULT_MENU_MAX_FPS")
    if not re.search(
            r'val backgroundMaxFps\s*:\s*Int\s*=\s*'
            r'LaunchContract\.DEFAULT_BACKGROUND_MAX_FPS', settings):
        fails.append("LaunchSettings.backgroundMaxFps default is not "
                     "DEFAULT_BACKGROUND_MAX_FPS")
    if not re.search(r'putInt\(\s*LaunchContract\.KEY_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeMaxFps\(\s*maxFps\s*\)\s*\)',
                     settings):
        fails.append("LaunchSettings.toBundle does not persist normalized maxFps")
    if not re.search(r'putBoolean\(\s*LaunchContract\.'
                     r'KEY_MENU_MAX_FPS_ENABLED,\s*menuMaxFpsEnabled\s*\)',
                     settings):
        fails.append("LaunchSettings.toBundle does not persist "
                     "menuMaxFpsEnabled")
    if not re.search(r'putInt\(\s*LaunchContract\.KEY_MENU_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeMenuMaxFps\(\s*menuMaxFps\s*\)'
                     r'\s*\)', settings):
        fails.append("LaunchSettings.toBundle does not persist normalized "
                     "menuMaxFps")
    if not re.search(r'putInt\(\s*LaunchContract\.KEY_BACKGROUND_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeBackgroundMaxFps\(\s*'
                     r'backgroundMaxFps\s*\)\s*\)', settings):
        fails.append("LaunchSettings.toBundle does not persist normalized "
                     "backgroundMaxFps")
    if "KEY_MAX_FPS" not in store or "KEY_MENU_MAX_FPS" not in store:
        fails.append("LaunchSettingsStore does not use both FPS keys")
    if "KEY_MENU_MAX_FPS_ENABLED" not in store or \
            "DEFAULT_MENU_MAX_FPS_ENABLED" not in store:
        fails.append("LaunchSettingsStore does not load/default "
                     "menuMaxFpsEnabled")
    if "KEY_MENU_MAX_FPS" not in store or "DEFAULT_MENU_MAX_FPS" not in store:
        fails.append("LaunchSettingsStore.load does not default menuMaxFps")
    if "KEY_BACKGROUND_MAX_FPS" not in store or \
            "DEFAULT_BACKGROUND_MAX_FPS" not in store:
        fails.append("LaunchSettingsStore.load does not default "
                     "backgroundMaxFps")
    if "legacyDxvkMaxFps" not in store:
        fails.append("LaunchSettingsStore does not migrate the legacy DXVK cap")
    if "stripDxvkFrameRateOptions" not in store:
        fails.append("LaunchSettingsStore does not strip DXVK frame-rate rows")
    if not re.search(r'\.putInt\(\s*KEY_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeMaxFps\(\s*settings\.maxFps\s*\)',
                     store):
        fails.append("LaunchSettingsStore.save does not persist normalized maxFps")
    if not re.search(r'\.putBoolean\(\s*KEY_MENU_MAX_FPS_ENABLED,\s*'
                     r'settings\.menuMaxFpsEnabled\s*\)', store):
        fails.append("LaunchSettingsStore.save does not persist "
                     "menuMaxFpsEnabled")
    if not re.search(r'\.putInt\(\s*KEY_MENU_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeMenuMaxFps\(\s*'
                     r'settings\.menuMaxFps\s*\)', store):
        fails.append("LaunchSettingsStore.save does not persist normalized "
                     "menuMaxFps")
    if not re.search(r'\.putInt\(\s*KEY_BACKGROUND_MAX_FPS,\s*'
                     r'LaunchContract\.normalizeBackgroundMaxFps\(\s*'
                     r'settings\.backgroundMaxFps', store):
        fails.append("LaunchSettingsStore.save does not persist normalized "
                     "backgroundMaxFps")

    # 3. Settings UI: gameplay, menu and background frame-rate sliders.
    if "@+id/max_fps_slider" not in layout:
        fails.append("page_launch_video.xml has no max_fps_slider")
    if "@+id/max_fps_value" not in layout:
        fails.append("page_launch_video.xml has no max_fps_value")
    if "@+id/menu_max_fps_slider" not in layout:
        fails.append("page_launch_video.xml has no menu_max_fps_slider")
    if "@+id/menu_max_fps_value" not in layout:
        fails.append("page_launch_video.xml has no menu_max_fps_value")
    if "@+id/menu_max_fps_enabled_switch" not in layout:
        fails.append("page_launch_video.xml has no menu_max_fps_enabled_switch")
    elif layout.find("@+id/menu_max_fps_enabled_switch") > \
            layout.find("@+id/menu_max_fps_slider"):
        fails.append("menu_max_fps_enabled_switch is not above the menu "
                     "frame-rate slider")
    if "launch_menu_max_fps_enabled_label" not in layout:
        fails.append("page_launch_video.xml does not label the menu cap switch")
    if "@+id/background_max_fps_slider" not in layout:
        fails.append("page_launch_video.xml has no background_max_fps_slider")
    if "@+id/background_max_fps_value" not in layout:
        fails.append("page_launch_video.xml has no background_max_fps_value")
    if "launch_background_max_fps_label" not in layout:
        fails.append("page_launch_video.xml does not label the background "
                     "frame-rate slider")
    if not re.search(
            r'android:id="@\+id/background_max_fps_slider".*?'
            r'android:max="29"', layout, re.S):
        fails.append("background_max_fps_slider range is not 1..30 (max 29)")
    if "max_fps_spinner" in layout:
        fails.append("page_launch_video.xml still has a max FPS spinner")
    if "max_fps_spinner" in activity or "maxFpsSpinner" in activity:
        fails.append("LaunchSettingsActivity still binds max_fps_spinner")
    if "max_fps_slider" not in activity or "bindMaxFpsSlider" not in activity:
        fails.append("LaunchSettingsActivity does not bind max_fps_slider")
    if "menu_max_fps_slider" not in activity or \
            "bindMenuMaxFpsSlider" not in activity:
        fails.append("LaunchSettingsActivity does not bind menu_max_fps_slider")
    if "wireMenuMaxFpsSlider" not in activity:
        fails.append("LaunchSettingsActivity does not wire menu_max_fps_slider")
    if "menu_max_fps_enabled_switch" not in activity or \
            "bindMenuMaxFpsEnabled" not in activity:
        fails.append("LaunchSettingsActivity does not bind the menu cap switch")
    if "setMenuMaxFpsControlsEnabled" not in activity:
        fails.append("LaunchSettingsActivity does not toggle the menu cap "
                     "slider")
    if "background_max_fps_slider" not in activity or \
            "bindBackgroundMaxFpsSlider" not in activity:
        fails.append("LaunchSettingsActivity does not bind "
                     "background_max_fps_slider")
    if "wireBackgroundMaxFpsSlider" not in activity:
        fails.append("LaunchSettingsActivity does not wire "
                     "background_max_fps_slider")
    if "settings.maxFps" not in activity or "maxFps =" not in activity:
        fails.append("LaunchSettingsActivity does not load/save maxFps")
    if "settings.menuMaxFps" not in activity or "menuMaxFps =" not in activity:
        fails.append("LaunchSettingsActivity does not load/save menuMaxFps")
    if "settings.menuMaxFpsEnabled" not in activity or \
            "menuMaxFpsEnabled =" not in activity:
        fails.append("LaunchSettingsActivity does not load/save "
                     "menuMaxFpsEnabled")
    if "settings.backgroundMaxFps" not in activity or \
            "backgroundMaxFps =" not in activity:
        fails.append("LaunchSettingsActivity does not load/save "
                     "backgroundMaxFps")
    if "launch_max_fps_label" not in strings:
        fails.append("strings.xml has no launch_max_fps_label")
    if "Ограничение частоты кадров" not in strings:
        fails.append("strings.xml game label is not "
                     "«Ограничение частоты кадров»")
    if "launch_max_fps_value" not in strings:
        fails.append("strings.xml has no launch_max_fps_value")
    if "launch_menu_max_fps_label" not in strings:
        fails.append("strings.xml has no launch_menu_max_fps_label")
    if "Частота кадров меню" not in strings:
        fails.append("strings.xml menu label is not «Частота кадров меню»")
    if "launch_menu_max_fps_enabled_label" not in strings:
        fails.append("strings.xml has no launch_menu_max_fps_enabled_label")
    if "Отдельная частота кадров меню" not in strings:
        fails.append("strings.xml menu cap switch label is not "
                     "«Отдельная частота кадров меню»")
    if "launch_menu_max_fps_value" not in strings:
        fails.append("strings.xml has no launch_menu_max_fps_value")
    for name, text in (("strings.xml", strings),
                       ("strings-ru/strings.xml", strings_ru)):
        if "launch_menu_max_fps_enabled_label" not in text:
            fails.append(f"{name} has no launch_menu_max_fps_enabled_label")
        if "Отдельная частота кадров меню" not in text:
            fails.append(f"{name} menu cap switch label is not "
                         "«Отдельная частота кадров меню»")
    for name, text in (("strings.xml", strings),
                       ("strings-ru/strings.xml", strings_ru)):
        if "launch_background_max_fps_label" not in text:
            fails.append(f"{name} has no launch_background_max_fps_label")
        if "Ограничение частоты кадров в фоне" not in text:
            fails.append(f"{name} background label is not "
                         "«Ограничение частоты кадров в фоне»")
        if "launch_background_max_fps_value" not in text:
            fails.append(f"{name} has no launch_background_max_fps_value")
    if 'name="launch_background_max_fps_value">%1$d FPS<' not in strings:
        fails.append("strings.xml background value is not %1$d FPS")
    if 'name="launch_background_max_fps_value">%1$d к/с<' not in strings_ru:
        fails.append("strings-ru/strings.xml background value is not "
                     "%1$d к/с")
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
        if len(params) < 5 or "maxFps" not in params[-5] or \
                "menuMaxFps" not in params[-4] or \
                "menuMaxFpsEnabled" not in params[-3] or \
                "backgroundMaxFps" not in params[-2] or \
                "aaMode" not in params[-1]:
            fails.append("Java nativeApplyLaunchSettings must end with "
                         "maxFps, menuMaxFps, menuMaxFpsEnabled, "
                         "backgroundMaxFps, aaMode")
    if not re.search(r'KEY_MAX_FPS,\s*LaunchContract\.DEFAULT_MAX_FPS', game):
        fails.append("Wc3GameActivity does not read KEY_MAX_FPS with the "
                     "60 FPS default")
    if not re.search(r'KEY_MENU_MAX_FPS,\s*'
                     r'LaunchContract\.DEFAULT_MENU_MAX_FPS', game):
        fails.append("Wc3GameActivity does not read KEY_MENU_MAX_FPS with the "
                     "60 FPS default")
    if not re.search(r'KEY_MENU_MAX_FPS_ENABLED,\s*'
                     r'LaunchContract\.DEFAULT_MENU_MAX_FPS_ENABLED', game):
        fails.append("Wc3GameActivity does not read KEY_MENU_MAX_FPS_ENABLED "
                     "with the disabled default")
    if not re.search(r'KEY_BACKGROUND_MAX_FPS,\s*'
                     r'LaunchContract\.DEFAULT_BACKGROUND_MAX_FPS', game):
        fails.append("Wc3GameActivity does not read KEY_BACKGROUND_MAX_FPS "
                     "with the 1 FPS default")
    if "normalizeMaxFps" not in game:
        fails.append("Wc3GameActivity does not normalize maxFps")
    if "normalizeMenuMaxFps" not in game:
        fails.append("Wc3GameActivity does not normalize menuMaxFps")
    if "normalizeBackgroundMaxFps" not in game:
        fails.append("Wc3GameActivity does not normalize backgroundMaxFps")
    if not re.search(
            r'maxFps\s*,\s*menuMaxFps\s*,\s*menuMaxFpsEnabled\s*,\s*'
            r'backgroundMaxFps\s*,\s*aaMode', game):
        fails.append("Wc3GameActivity does not pass maxFps, menuMaxFps, "
                     "menuMaxFpsEnabled, backgroundMaxFps, aaMode to "
                     "nativeApplyLaunchSettings")
    if "nativeSetAppVisible(true)" not in game or \
            "nativeSetAppVisible(false)" not in game:
        fails.append("Wc3GameActivity onStart/onStop do not publish visibility")
    on_start = re.search(
        r'protected void onStart\(\)\s*\{(.*?)\n    \}', game, re.S)
    on_stop = re.search(
        r'protected void onStop\(\)\s*\{(.*?)\n    \}', game, re.S)
    if not on_start or \
            "nativeSetAppVisible(true)" not in on_start.group(1):
        fails.append("onStart does not call nativeSetAppVisible(true)")
    if not on_stop or \
            "nativeSetAppVisible(false)" not in on_stop.group(1):
        fails.append("onStop does not call nativeSetAppVisible(false)")
    if not re.search(r'private native void nativeSetAppVisible\(boolean',
                     game):
        fails.append("Wc3GameActivity has no nativeSetAppVisible declaration")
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
        if len(cparams) < 5 or "max_fps" not in cparams[-5] or \
                "menu_max_fps" not in cparams[-4] or \
                "menu_max_fps_enabled" not in cparams[-3] or \
                "background_max_fps" not in cparams[-2] or \
                "aa_mode" not in cparams[-1]:
            fails.append("host JNI signature must end with max_fps, "
                         "menu_max_fps, menu_max_fps_enabled, "
                         "background_max_fps, aa_mode")
    if not re.search(r'setenv\(\s*"WC3_MAX_FPS"', shell):
        fails.append('host does not setenv("WC3_MAX_FPS")')
    if not re.search(r'setenv\(\s*"WC3_MENU_MAX_FPS"', shell):
        fails.append('host does not setenv("WC3_MENU_MAX_FPS")')
    if not re.search(r'if\s*\(\s*menu_max_fps_enabled\s*\)', shell):
        fails.append("host does not gate WC3_MENU_MAX_FPS on "
                     "menu_max_fps_enabled")
    if not re.search(r'unsetenv\(\s*"WC3_MENU_MAX_FPS"\s*\)', shell):
        fails.append('host does not unsetenv("WC3_MENU_MAX_FPS") when the '
                     "menu cap is disabled")
    if not re.search(r'setenv\(\s*"WC3_BACKGROUND_MAX_FPS"', shell):
        fails.append('host does not setenv("WC3_BACKGROUND_MAX_FPS")')
    if not re.search(r'unsetenv\(\s*"DXVK_FRAME_RATE"\s*\)', shell):
        fails.append('host does not unsetenv("DXVK_FRAME_RATE")')
    if "max_fps" not in shell or "fps < 20 || fps > 240" not in shell:
        fails.append("host does not normalize max_fps to 20..240")
    if "menu_max_fps" not in shell or "menu_fps < 20 || menu_fps > 240" \
            not in shell:
        fails.append("host does not normalize menu_max_fps to 20..240")
    if "background_max_fps" not in shell or \
            "background_fps < 1 || background_fps > 30" not in shell:
        fails.append("host does not normalize background_max_fps to 1..30")
    if not re.search(
            r'Java_wc3_recomp_Wc3GameActivity_nativeSetAppVisible\s*\(', shell):
        fails.append("host has no nativeSetAppVisible JNI bridge")
    vis = re.search(
        r'Java_wc3_recomp_Wc3GameActivity_nativeSetAppVisible\s*\(.*?\)\s*\{'
        r'(.*?)\n\}', shell, re.S)
    if not vis:
        fails.append("nativeSetAppVisible body not found")
    else:
        body = vis.group(1)
        if "wc3_game_state_set_background" not in body:
            fails.append("nativeSetAppVisible does not publish visibility")
    if "hle_android_key_tap_synthetic_present();" in thin_present:
        fails.append("Present path still wires the retired synthetic tap "
                     "release")
    for stale in ("wc3_legacy_key_tap_synthetic",
                  "hle_android_key_tap_synthetic",
                  "g_synthetic_tap_state",
                  "HLE_SYNTH_TAP_DISPATCHED"):
        for name, text in (
                ("host_shell_overlay.h", shell),
                ("hle_bridge.h", bridge_h),
                ("hle_bridge.c", bridge_c),
                ("hle_android.h", hle_h),
                ("hle_android_part04.h", hle_part04),
                ("hle_android_part05.h", hle_part05),
                ("d3d9_thin_present.h", thin_present),
                ("hle_bridge_test.c", bridge_test)):
            if stale in text:
                fails.append(f"{name} still references retired synthetic "
                             f"tap symbol {stale}")
    if not re.search(r'wc3_game_state_set_background\s*\(', game_state_h) or \
            not re.search(r'wc3_game_state_is_background\s*\(', game_state_h):
        fails.append("game_state.h lacks the host visibility accessors")
    if "_Atomic int g_background" not in game_state_c:
        fails.append("game_state.c background flag is not atomic")

    # 7. Present integration: both Present cases call the pacer before the
    # native Present.  In the background the same pacer applies the configured
    # 1..30 FPS cap; the native Present is never skipped.
    for case, call in (("0x0111", "g_dev->Present"),
                       ("0x0303", "((IDirect3DSwapChain9 *)o->host)->Present")):
        start = thin.find(f"case {case}:")
        if start < 0:
            fails.append(f"d3d9_thin.cpp has no case {case}")
            continue
        call_at = thin.find(call, start)
        pace_at = thin.find("wc3_frame_pace_present();", start)
        if pace_at < 0:
            fails.append(f"case {case} does not call wc3_frame_pace_present")
        elif call_at < 0:
            fails.append(f"case {case} native Present call not found")
        elif pace_at > call_at:
            fails.append(f"case {case} paces after the native Present")
        if "if (!wc3_frame_pace_present())" in thin[start:]:
            fails.append(f"case {case} still skips the native Present")
    if "#include \"frame_pacer.h\"" not in thin:
        fails.append("d3d9_thin.cpp does not include frame_pacer.h")
    if "frame_pacer.cpp" not in cmake or "wc3_hle_d3d9 OBJECT" not in cmake:
        fails.append("cmake does not compile frame_pacer.cpp into wc3_hle_d3d9")
    if '"${WC3_ROOT}/runtime/ipc"' not in cmake or \
            '"${WC3_ROOT}/runtime/platform/android/controls"' not in cmake:
        fails.append("framepacer target lacks the game_state/overlay include "
                     "paths")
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
    for needle in ("WC3_MAX_FPS", "WC3_MENU_MAX_FPS",
                   "WC3_BACKGROUND_MAX_FPS", "background_fps",
                   "wc3_frame_pace_parse_background_fps",
                   "monotonic_ns",
                   "sleep_ns", '"game_state.h"', '"overlay_mode.h"',
                   "wc3_game_state_get", "wc3_game_state_is_background",
                   "wc3_overlay_mode_is_gameplay",
                   "wc3_frame_pace_fps_for_state",
                   "wc3_frame_pace_set_fps",
                   "wc3_frame_pace_reset",
                   "WC3_FRAME_PACE_BACKGROUND_DEFAULT_FPS",
                   "WC3_FRAME_PACE_BACKGROUND_MIN_FPS",
                   "WC3_FRAME_PACE_BACKGROUND_MAX_FPS"):
        if needle not in pacer_cpp:
            fails.append(f"runtime pacer is not wired to {needle}")
    if not re.search(
            r'uint32_t fps = wc3_game_state_is_background\(\)\s*\?\s*'
            r'background_fps\s*:\s*'
            r'wc3_frame_pace_fps_for_state\(',
            pacer_cpp):
        fails.append("runtime pacer does not select the configured background "
                     "cap through the ordinary Present pacing path")
    if not re.search(
            r'menu_fps\s*=\s*menu_value\s*\?\s*'
            r'wc3_frame_pace_parse_fps\(\s*menu_value\s*\)\s*:\s*'
            r'gameplay_fps', pacer_cpp):
        fails.append("runtime pacer does not make an unset WC3_MENU_MAX_FPS "
                     "inherit WC3_MAX_FPS")
    for name in ("WC3_FRAME_PACE_BACKGROUND_DEFAULT_FPS 1u",
                 "WC3_FRAME_PACE_BACKGROUND_MIN_FPS 1u",
                 "WC3_FRAME_PACE_BACKGROUND_MAX_FPS 30u"):
        if not re.search(rf'#define {name}', pacer_h):
            fails.append(f"frame_pacer.h background constant is not {name}")
    if re.search(r'while \(\s*wc3_game_state_is_background\(\)\s*\)',
                 pacer_cpp):
        fails.append("runtime pacer blocks in a visibility wait loop; it must "
                     "use the ordinary per-Present wait")
    for stale in ("WC3_FRAME_PACE_BACKGROUND_SIM_FPS",
                  "WC3_FRAME_PACE_BACKGROUND_PRESENT_INTERVAL_NS",
                  "background_next_ns",
                  "last_background",
                  "WC3_FRAME_PACE_BACKGROUND_FPS",
                  "wc3_frame_pace_fps_for_policy",
                  "WC3_FRAME_PACE_BACKGROUND_WAIT_NS",
                  "WC3_FRAME_PACE_BACKGROUND_INTERVAL_NS",
                  "WC3_FRAME_PACE_BACKGROUND_POLL_NS",
                  "background_wait",
                  "wc3_frame_pace_wait_fixed"):
        for name, text in (("frame_pacer.cpp", pacer_cpp),
                           ("frame_pacer.h", pacer_h)):
            if stale in text:
                fails.append(f"{name} still has removed background cap "
                             f"symbol {stale}")
    if "wc3_overlay_mode_is_gameplay" not in overlay:
        fails.append("overlay_mode.h does not expose the gameplay state policy")
    if "static _Thread_local Wc3FramePacer" not in pacer_cpp:
        fails.append("runtime pacer does not hold per-thread state in .cpp")
    for needle in ("frame_pacer.h", "wc3_frame_pace_parse_fps",
                   "wc3_frame_pace_parse_background_fps",
                   "wc3_frame_pace_set_fps", "wc3_frame_pace_fps_for_state",
                   "test_background_cap",
                   "test_background_parser",
                   "WC3_FRAME_PACE_BACKGROUND_DEFAULT_FPS == 1u",
                   "WC3_FRAME_PACE_BACKGROUND_MIN_FPS == 1u",
                   "WC3_FRAME_PACE_BACKGROUND_MAX_FPS == 30u",
                   "first background Present does not sleep",
                   "second background Present sleeps",
                   "background Present sleeps to the configured slot",
                   "background cadence matches the configured cap",
                   "foreground 30 FPS cadence restarts from the transition",
                   "re-entered background paces at the configured cap",
                   "re-entered background waits one configured slot",
                   "wc3_frame_pace_present();"):
        if needle not in test:
            fails.append("tests/frame_pacer_test.c does not cover "
                         f"{needle}")
    for stale in ("wc3_frame_pace_fps_for_policy",
                  "foreground_after_sleeps",
                  "test_background_1fps",
                  "WC3_FRAME_PACE_BACKGROUND_FPS == 1u",
                  "background Present sleeps to the 1 FPS slot",
                  "background cadence stays exactly 1 FPS",
                  "re-entered background paces at 1 FPS",
                  "re-entered background waits one 1 FPS slot",
                  "test_background_zero_fps",
                  "test_background_low_fps",
                  "release_background_after",
                  "test_background_render_cap",
                  "wc3_frame_pace_present() ==",
                  "WC3_FRAME_PACE_BACKGROUND_SIM_FPS",
                  "WC3_FRAME_PACE_BACKGROUND_PRESENT_INTERVAL_NS"):
        if stale in test:
            fails.append("tests/frame_pacer_test.c still tests the removed "
                         "skip/0.1 FPS background behavior")
    for needle in ("game_state.c",
                   'runtime" / "ipc"',
                   'runtime" / "platform" / "android" / "controls"'):
        if needle not in run_part01:
            fails.append("tests/run_tests_part01.py frame_pacer build does "
                         f"not include {needle}")

    if fails:
        for f in fails:
            print(f"frame_limit: FAIL: {f}", file=sys.stderr)
        return 1
    print("frame_limit: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

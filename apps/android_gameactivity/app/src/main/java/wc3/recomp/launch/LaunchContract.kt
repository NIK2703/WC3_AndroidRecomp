package wc3.recomp.launch

/**
 * Intent protocol shared by the launcher/settings layer and the Java
 * GameActivity host.  These are protocol constants, not user-facing strings.
 */
object LaunchContract {
    const val ACTION_OPEN_SETTINGS = "wc3.recomp.action.OPEN_SETTINGS"

    const val EXTRA_MODE = "wc3.recomp.extra.MODE"
    const val EXTRA_LAUNCH = "wc3.recomp.extra.LAUNCH"

    const val KEY_GAME_DIR = "game_dir"
    const val KEY_WIDTH = "width"
    const val KEY_HEIGHT = "height"
    const val KEY_SOUND = "sound"
    /* Always empty in the product bundle.  Kept so a diagnostic launch can
     * still pass guest command-line arguments through the same key. */
    const val KEY_EXTRA_ARGS = "args"
    const val KEY_DRIVER_ID = "vulkan_driver_id"
    const val KEY_DXVK_VERSION = "dxvk_version"
    const val KEY_DXVK_CONFIG = "dxvk_config"
    /* Optional antialiasing.  "off" keeps the exact copy/blit path;
     * "layer-fxaa"/"layer-smaa" run the post-process restricted to the three
     * 3D layers: the D3D9 bridge keeps a coverage mask in the alpha channel and
     * the present shader skips every pixel whose kernel touches the 2D UI.
     * "msaa2"/"msaa4" are native D3D9 multisample modes and do not run the
     * post-process.  There is no full-frame mode: the UI is never filtered. */
    const val KEY_AA_MODE = "aa_mode"
    const val AA_MODE_OFF = "off"
    const val AA_MODE_MSAA2 = "msaa2"
    const val AA_MODE_MSAA4 = "msaa4"
    const val AA_MODE_LAYER_FXAA = "layer-fxaa"
    const val AA_MODE_LAYER_SMAA = "layer-smaa"
    @JvmField
    val AA_MODES = listOf(
        AA_MODE_OFF,
        AA_MODE_LAYER_FXAA,
        AA_MODE_LAYER_SMAA,
        AA_MODE_MSAA2,
        AA_MODE_MSAA4
    )
    const val DEFAULT_AA_MODE = AA_MODE_OFF

    /* A build that still offered the removed full-frame modes stored "fxaa" or
     * "smaa".  Those are the same two filters, now masked to the 3D layers, so
     * the saved choice keeps its meaning instead of silently turning AA off.
     * Everything else unknown falls back to off. */
    @JvmStatic
    fun normalizeAaMode(saved: String?): String {
        if (saved == null) return DEFAULT_AA_MODE
        return when (saved) {
            "fxaa" -> AA_MODE_LAYER_FXAA
            "smaa" -> AA_MODE_LAYER_SMAA
            else -> if (saved in AA_MODES) saved else DEFAULT_AA_MODE
        }
    }
    const val KEY_DOUBLE_TAP_GESTURES = "double_tap_gestures"
    /* The adaptive variant and the product default.  False keeps the authored
     * overlay path; true also requires the native guest sink, otherwise the
     * controls layer cannot use the semantic field path. */
    const val KEY_DIRECT_TOUCH_ENABLED = "direct_touch_enabled"
    const val DEFAULT_DIRECT_TOUCH_ENABLED = true
    /* Explicit discriminator for the four product schemes.  The two legacy
     * booleans above cannot distinguish "single tap" from the hardware-only
     * scheme, so new bundles carry this string as well. */
    const val KEY_GESTURE_MODE = "gesture_mode"
    const val GESTURE_MODE_KEYBOARD_MOUSE = "keyboard_mouse"
    const val KEY_DOUBLE_TAP_TIMEOUT_MS = "double_tap_timeout_ms"
    const val KEY_LONG_PRESS_TIMEOUT_MS = "long_press_timeout_ms"
    const val KEY_TAP_CLICK_DELAY_MS = "tap_click_delay_ms"
    /* Unit-selection runtime cap: 12, 24 or 40.  The adaptive corpus carries
     * the 40-unit structure; this key selects the cap and the panel grid
     * (6x2, 8x3 or 10x4).  The value 12 keeps the original behavior.  The old
     * boolean key "selection_24" is migrated by LaunchSettingsStore. */
    const val KEY_SELECTION_CAP = "selection_cap"
    const val KEY_HIDE_CURSOR = "hide_cursor"
    const val KEY_OVERLAY_OPACITY_PERCENT = "overlay_opacity_percent"
    const val KEY_SHOW_DPAD = "show_dpad"
    /* Derived from the selected CPU cores: two or more cores enable the
     * deterministic parallel guest paths for the next launch. */
    const val KEY_PARALLEL_EXECUTION = "parallel_execution"
    /* Comma-separated CPU ids selected for the parallel worker pool.  The
     * worker count equals the number of ids.  An empty value means no pool;
     * the product settings screen always keeps at least one core selected. */
    const val KEY_WORKER_CPUS = "worker_cpus"
    /* Derived best selected core for the game's main thread.  -1 means no
     * selected core; if the topology is hidden, the highest requested id is
     * the fallback pin. */
    const val KEY_MAIN_CPU = "main_cpu"
    const val KEY_GRID_ENABLED = "grid_enabled"
    const val KEY_GRID_DARKEN_PERCENT = "grid_darken_percent"
    const val KEY_GRID_CYCLE_SECONDS = "grid_cycle_seconds"
    const val KEY_PRESENT_SCALE = "present_scale"
    const val KEY_PRESENT_MODE = "present_mode"
    const val KEY_PRESENT_BUFFERS = "present_buffers"
    /* Guest frame-rate cap enforced by the HLE D3D9 Present boundary, not by
     * DXVK.  The settings slider exposes 20..240 FPS with 60 as the default;
     * the native parser also accepts 0 as "no cap" and 0..1000, falling back
     * to 60 for anything else.  Applied on the next game launch. */
    const val KEY_MAX_FPS = "max_fps"
    const val DEFAULT_MAX_FPS = 60
    const val MIN_MAX_FPS = 20
    const val MAX_MAX_FPS = 240

    /** Clamp a persisted or intent-supplied frame cap to the slider range. */
    @JvmStatic
    fun normalizeMaxFps(value: Int): Int =
        if (value in MIN_MAX_FPS..MAX_MAX_FPS) value else DEFAULT_MAX_FPS

    /* Menus, pause/game-over and other non-gameplay screens (the same states
     * that use the simplified controls overlay, including cinematics) can use
     * a separate cap when this toggle is on.  It is off by default, in which
     * case WC3_MENU_MAX_FPS is not published and menus fall back to the
     * gameplay cap.  The slider keeps the same range and 60 FPS default. */
    const val KEY_MENU_MAX_FPS_ENABLED = "menu_max_fps_enabled"
    const val DEFAULT_MENU_MAX_FPS_ENABLED = false
    const val KEY_MENU_MAX_FPS = "menu_max_fps"
    const val DEFAULT_MENU_MAX_FPS = 60
    const val MIN_MENU_MAX_FPS = 20
    const val MAX_MENU_MAX_FPS = 240

    /** Clamp a persisted or intent-supplied menu frame cap to its range. */
    @JvmStatic
    fun normalizeMenuMaxFps(value: Int): Int =
        if (value in MIN_MENU_MAX_FPS..MAX_MENU_MAX_FPS) {
            value
        } else {
            DEFAULT_MENU_MAX_FPS
        }

    /* Background frame-rate cap while the Activity is stopped/minimized,
     * enforced by the same HLE Present pacer as the foreground caps.  The
     * settings slider exposes 1..30 FPS with 1 FPS as the product default. */
    const val KEY_BACKGROUND_MAX_FPS = "background_max_fps"
    const val DEFAULT_BACKGROUND_MAX_FPS = 1
    const val MIN_BACKGROUND_MAX_FPS = 1
    const val MAX_BACKGROUND_MAX_FPS = 30

    /** Clamp a persisted or intent-supplied background cap to 1..30 FPS. */
    @JvmStatic
    fun normalizeBackgroundMaxFps(value: Int): Int =
        if (value in MIN_BACKGROUND_MAX_FPS..MAX_BACKGROUND_MAX_FPS) {
            value
        } else {
            DEFAULT_BACKGROUND_MAX_FPS
        }

    /* DXVK's frame-rate limiter is forced off: the HLE Present pacer owns the
     * cadence.  These are the two keys that can still enable a DXVK limiter
     * across the vendored versions (`dxvk.maxFrameRate` takes priority over
     * `d3d9.maxFrameRate` in 3.1.1/low-latency). */
    @JvmStatic
    fun isDxvkFrameRateKey(key: String): Boolean =
        key.equals("d3d9.maxFrameRate", ignoreCase = true) ||
            key.equals("dxvk.maxFrameRate", ignoreCase = true)

    /** Remove active DXVK frame-rate rows from a dxvk.conf-syntax string. */
    @JvmStatic
    fun stripDxvkFrameRateOptions(config: String?): String {
        if (config == null || config.isEmpty()) return ""
        return config.lines().filterNot { line ->
            val equals = line.indexOf('=')
            if (equals <= 0) false
            else isDxvkFrameRateKey(line.substring(0, equals).trim())
        }.joinToString("\n")
    }

    /* A preference saved by a build that still wrote the DXVK limiter row is
     * migrated once into KEY_MAX_FPS: the last matching active row wins. */
    @JvmStatic
    fun legacyDxvkMaxFps(config: String?): Int? {
        if (config == null) return null
        var result: Int? = null
        for (line in config.lines()) {
            val equals = line.indexOf('=')
            if (equals <= 0) continue
            if (!isDxvkFrameRateKey(line.substring(0, equals).trim())) continue
            val raw = line.substring(equals + 1).trim().trim('"')
            result = raw.toIntOrNull()?.takeIf { it in MIN_MAX_FPS..MAX_MAX_FPS }
        }
        return result
    }

    /* The authored .icp profile uses 120 ms for both gesture timers.  The
     * settings screen exposes only the product range 50..200 ms, step 10. */
    const val DEFAULT_DOUBLE_TAP_TIMEOUT_MS = 120
    const val DEFAULT_LONG_PRESS_TIMEOUT_MS = 120

    /* Wall-clock delay between a pointer move and the LMB press in the
     * simplified overlay.  There is no settings control and no per-launch
     * override: this constant is the single source for every launch bundle. */
    const val TAP_CLICK_DELAY_MS = 40

    /* 12 is the original product default (exact OFF path, 6x2 grid).  The
     * settings dropdown offers 24 (8x3) and 40 (10x4) as explicit opt-ins;
     * the adaptive corpus switches only when the selected cap differs. */
    const val DEFAULT_SELECTION_CAP = 12
    const val SELECTION_CAP_12 = 12
    const val SELECTION_CAP_24 = 24
    const val SELECTION_CAP_40 = 40
    const val MIN_SELECTION_CAP = 12
    const val MAX_SELECTION_CAP = 40

    /** Clamp a persisted or intent-supplied cap to the three supported modes. */
    fun normalizeSelectionCap(value: Int): Int = when (value) {
        SELECTION_CAP_24, SELECTION_CAP_40 -> value
        else -> DEFAULT_SELECTION_CAP
    }

    /* The guest draws its own CCursorFrame sprite.  The product default skips
     * that render; touch input is unchanged. */
    const val DEFAULT_HIDE_CURSOR = true

    /* Opacity of the on-screen control overlay, in percent of the alpha
     * channel.  10 is nearly invisible, 50 is half solid; the value replaces
     * the authored per-element opacity of the .icp profile.  The native
     * controls layer clamps the same range. */
    const val DEFAULT_OVERLAY_OPACITY_PERCENT = 30
    const val MIN_OVERLAY_OPACITY_PERCENT = 10
    const val MAX_OVERLAY_OPACITY_PERCENT = 50

    /* Direct-touch one-finger camera drag speed, in percent of the native 1:1
     * drag.  100 keeps the terrain under the finger; 400 moves the map four
     * times as far for the same finger travel.  The slider steps by 10
     * (1.0x..4.0x) and the native camera unit clamps the same range. */
    const val KEY_PAN_SPEED_PERCENT = "pan_speed_percent"
    const val DEFAULT_PAN_SPEED_PERCENT = 100
    const val MIN_PAN_SPEED_PERCENT = 100
    const val MAX_PAN_SPEED_PERCENT = 400
    const val PAN_SPEED_STEP_PERCENT = 10

    /** Clamp a persisted or intent-supplied pan speed to the slider grid. */
    fun normalizePanSpeedPercent(value: Int): Int =
        (value.coerceIn(MIN_PAN_SPEED_PERCENT, MAX_PAN_SPEED_PERCENT) /
            PAN_SPEED_STEP_PERCENT) * PAN_SPEED_STEP_PERCENT

    /* The authored profile's D-pad.  The product default keeps it visible;
     * hiding it removes both the visual and its touch region for the next
     * launch. */
    const val DEFAULT_SHOW_DPAD = true

    /* Half-resolution grid presentation: one pixel of every 2x2 screen cell
     * stays untouched and the other three are dimmed by the darken percent.
     * Off by default; the native grid layer is created only when enabled, so
     * a disabled build composites the game surface exactly as before.  The
     * product default dims the three grid pixels to one third (33 percent). */
    const val DEFAULT_GRID_ENABLED = false
    const val DEFAULT_GRID_DARKEN_PERCENT = 33
    const val MIN_GRID_DARKEN_PERCENT = 0
    const val MAX_GRID_DARKEN_PERCENT = 100

    /* Seconds between phase rotations.  0 keeps one static phase.  The
     * special -1 means "auto": 60 s on an OLED panel and off on other
     * displays.  LaunchSettingsStore resolves it before the intent bundle is
     * built and the slider only writes 0..60. */
    const val DEFAULT_GRID_CYCLE_SECONDS = -1
    const val MIN_GRID_CYCLE_SECONDS = 0
    const val MAX_GRID_CYCLE_SECONDS = 60

    /* Presentation scaling is derived, not selected.  "system" keeps the guest
     * at the display's own mode and hands any lower in-game mode to the Android
     * compositor, which stretches the layer.  "half" renders the guest at half
     * the surface and upscales it 2x with nearest sampling - the grid path,
     * where every grid cell must be an exact 2x2 block of the guest image. */
    const val PRESENT_SCALE_SYSTEM = "system"
    const val PRESENT_SCALE_HALF = "half"

    /* The final screen swap chain, not DXVK's guest swap chain.  FIFO is the
     * default and the safe fallback.  The native pass checks the surface's
     * supported modes before creating the swap chain and substitutes FIFO for
     * an unsupported choice.  These are the four modes an ordinary Android
     * SurfaceView can use; shared-present modes are extension-only and are not
     * offered here. */
    const val PRESENT_MODE_FIFO = "fifo"
    const val PRESENT_MODE_FIFO_RELAXED = "fifo_relaxed"
    const val PRESENT_MODE_MAILBOX = "mailbox"
    const val PRESENT_MODE_IMMEDIATE = "immediate"
    val PRESENT_MODES = listOf(
        PRESENT_MODE_FIFO,
        PRESENT_MODE_FIFO_RELAXED,
        PRESENT_MODE_MAILBOX,
        PRESENT_MODE_IMMEDIATE
    )
    const val DEFAULT_PRESENT_MODE = PRESENT_MODE_FIFO

    /* Extra screen swap-chain images above the surface's reported
     * minImageCount.  0 keeps the previous behaviour (the minimum) and is the
     * product default; 1 and 2 add one or two images, clamped by
     * maxImageCount in the native pass.  This is not a request to force the
     * presentation engine to queue that many frames. */
    const val DEFAULT_PRESENT_BUFFERS = 0
    const val MIN_PRESENT_BUFFERS = 0
    const val MAX_PRESENT_BUFFERS = 2

    /* Direct guest uploads.  On places DXVK's host-visible memory inside the
     * guest window and hands the guest the driver pointer, so a lock writes
     * straight into the buffer DXVK reads.  Off keeps the ordinary high
     * mapping and copies through the staging arena, the pre-placement
     * behavior.  On is the product default; staging is an explicit opt-out.
     * Applied on the next game launch. */
    const val KEY_DIRECT_UPLOAD = "direct_upload"
    const val DEFAULT_DIRECT_UPLOAD = true

    /* Parallel guest gameplay loops are derived from the CPU-core table, not
     * a separate switch: two or more selected cores enable the deterministic
     * multi-core paths for the next launch; one core keeps every wrapper on
     * the original sequential function (WC3_PARALLEL_GAMEPLAY=0).  The
     * product default is one core, the most performant available CPU. */
    const val DEFAULT_PARALLEL_EXECUTION = false

    /* The product default is DXVK 1.10.3 ("1").  An empty version is the
     * explicit "Auto" choice and keeps the driver-based compatibility gate.
     * The low-latency 3.1.1 build ("ll") is opt-in. */
    const val DEFAULT_DXVK_VERSION = "1"
    const val DXVK_VERSION_LOW_LATENCY = "ll"

    /* No DXVK overrides by default.  The 60 FPS product default belongs to
     * the HLE Present frame pacer (KEY_MAX_FPS), and the host writes
     * `d3d9.maxFrameRate = -1`/`dxvk.maxFrameRate = -1` to keep DXVK's own
     * limiter off for every backend. */
    const val DEFAULT_DXVK_CONFIG = ""
}

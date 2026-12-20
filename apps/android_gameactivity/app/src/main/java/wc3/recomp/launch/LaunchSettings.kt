package wc3.recomp.launch

import android.os.Bundle

/**
 * The launch overrides owned by the product settings screen.  An empty game
 * directory means "use the native auto-detection"; zero width/height means
 * "keep the physical surface size".
 */
data class LaunchSettings(
    val mode: GameMode,
    val gameDir: String = "",
    val width: Int = 0,
    val height: Int = 0,
    val sound: Boolean = true,
    /* Empty means the system Vulkan loader.  A non-empty value is a 16-hex
     * ADPkg id under filesDir/drivers (ADR-036). */
    val driverId: String = "",
    /* "1" forces DXVK 1.10.3 and is the product default; "3" forces DXVK
     * 3.1.1.  Empty is the explicit "Auto" choice and keeps the driver-based
     * compatibility gate.  A forced backend bypasses the gate and is not
     * replaced by the other version on failure. */
    val dxvkVersion: String = LaunchContract.DEFAULT_DXVK_VERSION,
    /* Key-value DXVK options in dxvk.conf syntax.  The host writes this text
     * to an app-private file and points DXVK_CONFIG_FILE at it before
     * android_main; both 1.10.3 and 3.1.1 read that contract.  The default is
     * empty; active frame-rate rows are stripped by the store and the host
     * (the HLE Present pacer owns the 60 FPS default). */
    val dxvkConfig: String = LaunchContract.DEFAULT_DXVK_CONFIG,
    /* Depth-gated AA mode: off (default, exact copy/blit), fxaa or smaa. */
    val aaMode: String = LaunchContract.DEFAULT_AA_MODE,
    /* One of the four product schemes: adaptive semantic direct touch (the
     * product default), hardware keyboard/mouse with touch disabled, authored
     * double tap, or single tap with no double-tap wait.  The enum is the
     * single discriminator; the bundle publishes the explicit mode string and
     * the two legacy booleans for older native builds. */
    val gestureMode: GestureMode = GestureMode.DIRECT_TOUCH,
    /* Gesture timers in milliseconds.  The settings UI clamps them to
     * 50..200 in 10 ms steps; the native product helper repeats the clamp. */
    val doubleTapTimeoutMs: Int = LaunchContract.DEFAULT_DOUBLE_TAP_TIMEOUT_MS,
    val longPressTimeoutMs: Int = LaunchContract.DEFAULT_LONG_PRESS_TIMEOUT_MS,
    /* Unit-selection runtime cap: 12 (the original product default), 24 or
     * 40.  The 6x2 panel is used up to 12 units, 8x3 for 13..24 and 10x4 for
     * 25..40.  The adaptive corpus switches only when the cap differs from
     * 12; otherwise every wrapper stays on the exact original path.  Applied
     * on the next game launch, not to an already running host. */
    val selectionCap: Int = LaunchContract.DEFAULT_SELECTION_CAP,
    /* True suppresses CCursorFrame::Render in the guest.  Touch input still
     * works; only the game-drawn cursor sprite is skipped.  Applied on the
     * next game launch. */
    val hideCursor: Boolean = LaunchContract.DEFAULT_HIDE_CURSOR,
    /* Opacity of the on-screen control overlay in percent.  The settings UI
     * exposes 10..50; the native controls layer clamps the same range and
     * replaces the authored per-element opacity. */
    val overlayOpacityPercent: Int = LaunchContract.DEFAULT_OVERLAY_OPACITY_PERCENT,
    /* One-finger direct-touch camera drag speed in percent of the native 1:1
     * drag.  100..400 in steps of 10: the same finger travel pans the map by
     * that factor.  Applied on the next game launch. */
    val panSpeedPercent: Int = LaunchContract.DEFAULT_PAN_SPEED_PERCENT,
    /* Show the authored D-pad in the on-screen overlay.  Off removes its
     * visual and touch region from the engine layout for the next launch. */
    val showDpad: Boolean = LaunchContract.DEFAULT_SHOW_DPAD,
    /* Derived from workerCpus: two or more selected cores enable the
     * deterministic chunked raycast/vertex/triangle paths, one core keeps
     * every wrapper on the original sequential guest function.  There is no
     * separate switch in the product settings screen.  Applied on the next
     * game launch. */
    val parallelExecution: Boolean = LaunchContract.DEFAULT_PARALLEL_EXECUTION,
    /* CPU ids selected for the parallel worker pool.  The pool creates one
     * worker per id and pins that worker to the same core.  Empty disables
     * the pool; the product settings screen always keeps at least one core
     * selected.  Applied on the next game launch. */
    val workerCpus: List<Int> = emptyList(),
    /* Half-resolution grid presentation.  Off creates no extra SurfaceView
     * and no native renderer.  The darken percent follows the source slider
     * (0..100); the cycle moves the transparent pixel of every 2x2 cell and
     * is resolved from -1 "auto" to a concrete interval before launch. */
    val gridEnabled: Boolean = LaunchContract.DEFAULT_GRID_ENABLED,
    val gridDarkenPercent: Int = LaunchContract.DEFAULT_GRID_DARKEN_PERCENT,
    val gridCycleSeconds: Int = LaunchContract.DEFAULT_GRID_CYCLE_SECONDS,
    /* The final screen swap chain.  FIFO is the product default; the swap-chain
     * wrapper applies these values to the final real-window swap chain,
     * including the native direct path, and falls back to FIFO when a mode is
     * unsupported.  Buffering is the number of extra images above the surface
     * minimum (0..2). */
    val presentMode: String = LaunchContract.DEFAULT_PRESENT_MODE,
    val presentBuffers: Int = LaunchContract.DEFAULT_PRESENT_BUFFERS,
    /* Direct guest uploads.  On (the product default) is the placed-mapping
     * path; off copies through the staging arena.  Applied on the next game
     * launch. */
    val directUpload: Boolean = LaunchContract.DEFAULT_DIRECT_UPLOAD,
    /* Guest frame-rate cap owned by the HLE Present pacer: 60 by default, 0
     * disables it in gameplay.  Applied on the next game launch; DXVK's
     * limiter is always off. */
    val maxFps: Int = LaunchContract.DEFAULT_MAX_FPS,
    /* Whether menus use their own frame-rate cap.  Off (the default) leaves
     * `WC3_MENU_MAX_FPS` unset so the Present pacer inherits the gameplay cap;
     * on publishes the menu slider value.  Applied on the next game launch. */
    val menuMaxFpsEnabled: Boolean = LaunchContract.DEFAULT_MENU_MAX_FPS_ENABLED,
    /* Frame-rate cap for menus and other non-gameplay screens, selected by the
     * same published game state as the simplified controls overlay when
     * `menuMaxFpsEnabled` is on.  Applied on the next game launch. */
    val menuMaxFps: Int = LaunchContract.DEFAULT_MENU_MAX_FPS,
    /* Frame-rate cap while the Activity is not visible (backgrounded).  The
     * setting slider exposes 1..30 FPS with 1 as the default; the same HLE
     * Present pacer applies it in the background without skipping Present.
     * Applied on the next game launch. */
    val backgroundMaxFps: Int = LaunchContract.DEFAULT_BACKGROUND_MAX_FPS,
    /* Presentation scaling is not a setting.  The grid needs the exact-2x
     * half-surface path; every other case stays on the compositor. */
) {
    fun toBundle(): Bundle = Bundle().apply {
        /* The core table is the only parallel control: two or more selected
         * cores enable the pool, one core keeps every guest path sequential.
         * Normalise here as well as in the settings screen so every launch
         * path, including a caller that constructs LaunchSettings directly,
         * gets the same rule. */
        val requestedCpus = workerCpus
            .filter { it in 0..CpuTopology.MAX_CPU_ID }
            .distinct()
            .sorted()
        /* The settings store and the core table already drop CPUs outside the
         * online device set.  Repeat the live cpuset filter for the worker
         * list because a caller can construct LaunchSettings directly or the
         * cpuset can change between the settings screen and the launch.  The
         * desired MAIN core is chosen before that filter: a temporarily
         * unavailable selected core stays requested in WC3_MAIN_CPU and the
         * native supervisor pins it once the cpuset allows it. */
        val availableCores: List<CpuCore> = if (requestedCpus.isEmpty()) {
            emptyList()
        } else {
            CpuTopology.availableCores()
        }
        val selectedCores = availableCores.filter { it.id in requestedCpus }
        /* The native pool runs the active prefix of this list and keeps the
         * last slot outside the active set for the caller's last chunk.  Order
         * the pool from the most to the least performant core so the prefix
         * contains the fastest cores; appending the caller's core last then
         * leaves the caller on the best core and the critical path on the
         * slowest *active* core, not on the slowest selected core.  The order
         * is topology data, not a predictive cost model. */
        val useCapacity = selectedCores.all { (it.capacity ?: 0) > 0 }
        val performanceOrder = if (useCapacity) {
            compareByDescending<CpuCore> { it.capacity ?: 0 }
                .thenByDescending { it.maxFrequencyMhz ?: -1 }
                .thenBy { it.id }
        } else {
            compareByDescending<CpuCore> { it.maxFrequencyMhz ?: -1 }
                .thenBy { it.id }
        }
        val orderedCores = selectedCores.sortedWith(performanceOrder)
        /* The game's main thread always runs on the most performant selected
         * core.  Capacity/frequency come from sysfs; if topology is hidden,
         * the highest selected id is the big-core fallback.  When the selected
         * core is temporarily outside the live cpuset, keep it as the desired
         * MAIN core instead of silently downgrading to a slow available core:
         * the native side validates the cpuset and its supervisor retries the
         * pin once the foreground cpuset includes the requested core. */
        val mainCpu = if (requestedCpus.isEmpty()) {
            -1
        } else {
            val requestedOnline = CpuTopology.onlineCores()
                .filter { it.id in requestedCpus }
            CpuTopology.pickBest(requestedOnline)?.id ?: requestedCpus.last()
        }
        val launchCores = buildList {
            for (core in orderedCores) {
                if (core.id != mainCpu) add(core)
            }
            if (mainCpu >= 0 && selectedCores.any { it.id == mainCpu }) {
                add(orderedCores.first { it.id == mainCpu })
            }
        }
        val launchCpus = launchCores.map { it.id }
        val effectiveParallel = launchCpus.size >= 2
        putString(LaunchContract.KEY_GAME_DIR, gameDir)
        putInt(LaunchContract.KEY_WIDTH, width)
        putInt(LaunchContract.KEY_HEIGHT, height)
        putBoolean(LaunchContract.KEY_SOUND, sound)
        putString(LaunchContract.KEY_EXTRA_ARGS, "")
        putString(LaunchContract.KEY_DRIVER_ID, driverId)
        putString(LaunchContract.KEY_DXVK_VERSION, dxvkVersion)
        putString(
            LaunchContract.KEY_DXVK_CONFIG,
            LaunchContract.stripDxvkFrameRateOptions(dxvkConfig)
        )
        putString(
            LaunchContract.KEY_AA_MODE,
            LaunchContract.normalizeAaMode(aaMode)
        )
        putString(LaunchContract.KEY_GESTURE_MODE, gestureMode.id)
        putBoolean(
            LaunchContract.KEY_DOUBLE_TAP_GESTURES,
            gestureMode.doubleTapGestures
        )
        putBoolean(
            LaunchContract.KEY_DIRECT_TOUCH_ENABLED,
            gestureMode.directTouch
        )
        putInt(LaunchContract.KEY_DOUBLE_TAP_TIMEOUT_MS, doubleTapTimeoutMs)
        putInt(LaunchContract.KEY_LONG_PRESS_TIMEOUT_MS, longPressTimeoutMs)
        putInt(LaunchContract.KEY_TAP_CLICK_DELAY_MS, LaunchContract.TAP_CLICK_DELAY_MS)
        putInt(
            LaunchContract.KEY_SELECTION_CAP,
            LaunchContract.normalizeSelectionCap(selectionCap)
        )
        putBoolean(
            LaunchContract.KEY_HIDE_CURSOR,
            hideCursor && gestureMode.touchEnabled
        )
        putInt(LaunchContract.KEY_OVERLAY_OPACITY_PERCENT, overlayOpacityPercent)
        putInt(
            LaunchContract.KEY_PAN_SPEED_PERCENT,
            LaunchContract.normalizePanSpeedPercent(panSpeedPercent)
        )
        putBoolean(LaunchContract.KEY_SHOW_DPAD, showDpad)
        putBoolean(LaunchContract.KEY_PARALLEL_EXECUTION, effectiveParallel)
        /* One core is the sequential product path: publish no worker list,
         * so the native side cannot mistake the caller's core for a pool. */
        putString(
            LaunchContract.KEY_WORKER_CPUS,
            if (effectiveParallel) launchCpus.joinToString(",") else ""
        )
        putInt(LaunchContract.KEY_MAIN_CPU, mainCpu)
        putBoolean(LaunchContract.KEY_GRID_ENABLED, gridEnabled)
        putInt(LaunchContract.KEY_GRID_DARKEN_PERCENT, gridDarkenPercent)
        putInt(LaunchContract.KEY_GRID_CYCLE_SECONDS, gridCycleSeconds)
        putString(LaunchContract.KEY_PRESENT_MODE, presentMode)
        putInt(LaunchContract.KEY_PRESENT_BUFFERS, presentBuffers)
        putBoolean(LaunchContract.KEY_DIRECT_UPLOAD, directUpload)
        putInt(
            LaunchContract.KEY_MAX_FPS,
            LaunchContract.normalizeMaxFps(maxFps)
        )
        putBoolean(
            LaunchContract.KEY_MENU_MAX_FPS_ENABLED,
            menuMaxFpsEnabled
        )
        putInt(
            LaunchContract.KEY_MENU_MAX_FPS,
            LaunchContract.normalizeMenuMaxFps(menuMaxFps)
        )
        putInt(
            LaunchContract.KEY_BACKGROUND_MAX_FPS,
            LaunchContract.normalizeBackgroundMaxFps(backgroundMaxFps)
        )
        putString(
            LaunchContract.KEY_PRESENT_SCALE,
            if (gridEnabled) {
                LaunchContract.PRESENT_SCALE_HALF
            } else {
                LaunchContract.PRESENT_SCALE_SYSTEM
            }
        )
    }
}

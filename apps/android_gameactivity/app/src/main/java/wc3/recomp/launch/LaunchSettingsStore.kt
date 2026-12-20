package wc3.recomp.launch

import android.content.Context

/**
 * SharedPreferences is owned by the default process.  The RoC host lives in
 * :roc and therefore never reads this file: the gate passes the same values to
 * both hosts through the launch intent instead.
 */
class LaunchSettingsStore(context: Context) {
    private val appContext = context.applicationContext
    private val prefs = appContext
        .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    fun load(mode: GameMode): LaunchSettings {
        /* The grid masks the exact 2x source; a saved "system" value from an
         * older build must not leave the game at native while the mask is on. */
        val gridEnabled = prefs.getBoolean(
            KEY_GRID_ENABLED, LaunchContract.DEFAULT_GRID_ENABLED
        )
        /* The product default is the most performant online device core: one
         * core keeps the guest sequential, and the main thread is pinned to it
         * once the process cpuset allows it.  Saved choices are filtered
         * against online CPUs, not the transient current cpuset, so a short
         * narrow-cpuset window cannot permanently rewrite the preference.  An
         * absent, empty or fully invalid saved list falls back to the default. */
        val onlineCores = CpuTopology.onlineCores()
        val availableCores = CpuTopology.availableCores()
        val onlineIds = onlineCores.map { it.id }.toSet()
        val savedWorkerCpus = parseWorkerCpus(
            prefs.getString(KEY_WORKER_CPUS, null)
        ).filter { it in onlineIds }
        val workerCpus = savedWorkerCpus.ifEmpty {
            (CpuTopology.pickBest(onlineCores)
                ?.let { listOf(it.id) }
                ?: CpuTopology.pickBest(availableCores)
                    ?.let { listOf(it.id) })
                .orEmpty()
        }
        /* The new key is an integer 12/24/40.  A preference saved by a build
         * that only had the boolean switch is migrated once: true was the
         * 24-unit mode, false was the original 12.  An unknown integer falls
         * back to 12. */
        val selectionCap = if (prefs.contains(KEY_SELECTION_CAP)) {
            LaunchContract.normalizeSelectionCap(
                prefs.getInt(
                    KEY_SELECTION_CAP,
                    LaunchContract.DEFAULT_SELECTION_CAP
                )
            )
        } else if (prefs.getBoolean(LEGACY_KEY_SELECTION_24, false)) {
            LaunchContract.SELECTION_CAP_24
        } else {
            LaunchContract.DEFAULT_SELECTION_CAP
        }
        /* The explicit mode string is authoritative when present.  A file
         * written by a build that predates it is migrated from the two legacy
         * booleans; keyboard/mouse did not exist there, so both false is
         * single tap, not the hardware-only scheme. */
        val gestureMode = GestureMode.fromId(
            prefs.getString(KEY_GESTURE_MODE, null)
        ) ?: when {
            prefs.contains(KEY_DIRECT_TOUCH_ENABLED) -> when {
                prefs.getBoolean(KEY_DIRECT_TOUCH_ENABLED, false) ->
                    GestureMode.DIRECT_TOUCH
                prefs.getBoolean(KEY_DOUBLE_TAP_GESTURES, true) ->
                    GestureMode.DOUBLE_TAP
                else -> GestureMode.SINGLE_TAP
            }
            !prefs.getBoolean(KEY_DOUBLE_TAP_GESTURES, true) ->
                GestureMode.SINGLE_TAP
            else -> GestureMode.DIRECT_TOUCH
        }
        val savedDxvkConfig = prefs.getString(KEY_DXVK_CONFIG, null)
        /* The old default stored `d3d9.maxFrameRate = 60` in the DXVK config.
         * Migrate that row into the HLE Present frame cap once when the new
         * key is absent, and always strip it from the returned DXVK text. */
        val dxvkConfig = LaunchContract.stripDxvkFrameRateOptions(
            savedDxvkConfig ?: LaunchContract.DEFAULT_DXVK_CONFIG
        )
        val maxFps = if (prefs.contains(KEY_MAX_FPS)) {
            LaunchContract.normalizeMaxFps(
                prefs.getInt(KEY_MAX_FPS, LaunchContract.DEFAULT_MAX_FPS)
            )
        } else {
            LaunchContract.legacyDxvkMaxFps(savedDxvkConfig)
                ?: LaunchContract.DEFAULT_MAX_FPS
        }
        val menuMaxFpsEnabled = prefs.getBoolean(
            KEY_MENU_MAX_FPS_ENABLED,
            LaunchContract.DEFAULT_MENU_MAX_FPS_ENABLED
        )
        val menuMaxFps = LaunchContract.normalizeMenuMaxFps(
            prefs.getInt(
                KEY_MENU_MAX_FPS,
                LaunchContract.DEFAULT_MENU_MAX_FPS
            )
        )
        val backgroundMaxFps = LaunchContract.normalizeBackgroundMaxFps(
            prefs.getInt(
                KEY_BACKGROUND_MAX_FPS,
                LaunchContract.DEFAULT_BACKGROUND_MAX_FPS
            )
        )
        return LaunchSettings(
            mode = mode,
            gameDir = prefs.getString(KEY_GAME_DIR, "").orEmpty().trim(),
            width = prefs.getInt(KEY_WIDTH, 0),
            height = prefs.getInt(KEY_HEIGHT, 0),
            sound = prefs.getBoolean(KEY_SOUND, true),
            driverId = prefs.getString(KEY_DRIVER_ID, "").orEmpty().trim(),
            /* An absent preference is the first launch and gets DXVK 1.10.3.  A
             * present empty string is the explicit "Auto" choice and stays auto. */
            dxvkVersion = prefs.getString(
                KEY_DXVK_VERSION, LaunchContract.DEFAULT_DXVK_VERSION
            ).orEmpty().trim(),
            /* The frame-rate rows are stripped and migrated above; the cap
             * belongs to the HLE Present pacer from the next launch. */
            dxvkConfig = dxvkConfig,
            aaMode = LaunchContract.normalizeAaMode(
                prefs.getString(KEY_AA_MODE, null)
            ),
            /* A file that predates both gesture keys gets the adaptive
             * direct-touch scheme. */
            gestureMode = gestureMode,
            doubleTapTimeoutMs = prefs.getInt(
                KEY_DOUBLE_TAP_TIMEOUT_MS,
                LaunchContract.DEFAULT_DOUBLE_TAP_TIMEOUT_MS
            ),
            longPressTimeoutMs = prefs.getInt(
                KEY_LONG_PRESS_TIMEOUT_MS,
                LaunchContract.DEFAULT_LONG_PRESS_TIMEOUT_MS
            ),
            /* An absent preference keeps the original 12-unit cap; 24 and 40
             * are opt-in through the settings dropdown. */
            selectionCap = selectionCap,
            hideCursor = prefs.getBoolean(
                KEY_HIDE_CURSOR, LaunchContract.DEFAULT_HIDE_CURSOR
            ),
            /* An absent or out-of-range preference falls back to the product
             * default; the slider range is 10..50 percent. */
            overlayOpacityPercent = prefs.getInt(
                KEY_OVERLAY_OPACITY_PERCENT,
                LaunchContract.DEFAULT_OVERLAY_OPACITY_PERCENT
            ).let {
                if (it >= LaunchContract.MIN_OVERLAY_OPACITY_PERCENT &&
                    it <= LaunchContract.MAX_OVERLAY_OPACITY_PERCENT
                ) {
                    it
                } else {
                    LaunchContract.DEFAULT_OVERLAY_OPACITY_PERCENT
                }
            },
            /* An absent or out-of-range preference falls back to the native
             * 1:1 drag; the slider range is 100..400 percent. */
            panSpeedPercent = LaunchContract.normalizePanSpeedPercent(
                prefs.getInt(
                    KEY_PAN_SPEED_PERCENT,
                    LaunchContract.DEFAULT_PAN_SPEED_PERCENT
                )
            ),
            showDpad = prefs.getBoolean(
                KEY_SHOW_DPAD, LaunchContract.DEFAULT_SHOW_DPAD
            ),
            /* There is no separate switch: two or more selected cores enable
             * the parallel paths, one core keeps them sequential.  This also
             * overrides an old preference that still contains the removed
             * switch value. */
            parallelExecution = workerCpus.size >= 2,
            /* The default is the most performant allowed core.  A saved list
             * is intersected with the CPUs this process is allowed to use;
             * the settings screen repeats the intersection when it builds the
             * table. */
            workerCpus = workerCpus,
            /* The grid layer is opt-in.  The darken percent is clamped to the
             * slider range; an absent or negative cycle is the OLED-aware auto
             * default, resolved once here so the intent bundle carries a concrete
             * interval. */
            gridEnabled = gridEnabled,
            gridDarkenPercent = prefs.getInt(
                KEY_GRID_DARKEN_PERCENT,
                LaunchContract.DEFAULT_GRID_DARKEN_PERCENT
            ).coerceIn(
                LaunchContract.MIN_GRID_DARKEN_PERCENT,
                LaunchContract.MAX_GRID_DARKEN_PERCENT
            ),
            gridCycleSeconds = DisplayCapabilities.gridCycleSeconds(
                appContext,
                prefs.getInt(
                    KEY_GRID_CYCLE_SECONDS,
                    LaunchContract.DEFAULT_GRID_CYCLE_SECONDS
                )
            ),
            /* An absent, unknown or stale mode falls back to FIFO.  The
             * native pass repeats the supported-mode check on the device. */
            presentMode = prefs.getString(
                KEY_PRESENT_MODE, LaunchContract.DEFAULT_PRESENT_MODE
            ).orEmpty().trim().let {
                if (it in LaunchContract.PRESENT_MODES) it
                else LaunchContract.DEFAULT_PRESENT_MODE
            },
            presentBuffers = prefs.getInt(
                KEY_PRESENT_BUFFERS,
                LaunchContract.DEFAULT_PRESENT_BUFFERS
            ).coerceIn(
                LaunchContract.MIN_PRESENT_BUFFERS,
                LaunchContract.MAX_PRESENT_BUFFERS
            ),
            /* An absent preference keeps the placement path, the product
             * default; the staging fallback is an explicit opt-out. */
            directUpload = prefs.getBoolean(
                KEY_DIRECT_UPLOAD, LaunchContract.DEFAULT_DIRECT_UPLOAD
            ),
            /* An absent preference is the 60 FPS default; the legacy DXVK row
             * was already migrated above when present. */
            maxFps = maxFps,
            /* Menus inherit the gameplay cap by default; the separate cap is
             * opt-in. */
            menuMaxFpsEnabled = menuMaxFpsEnabled,
            menuMaxFps = menuMaxFps,
            /* Background pacing defaults to 1 FPS and accepts 1..30 FPS. */
            backgroundMaxFps = backgroundMaxFps
        )
    }

    /**
     * Called when the guest's own Video options changed resolution while the
     * half-resolution grid was active.  The grid and the exact-2x scaling are
     * gone for this session; persist the grid off and remember the new mode so
     * the next launch does not reapply the old launch override.
     */
    fun disableHalfGrid(mode: GameMode, width: Int, height: Int) {
        val current = load(mode)
        save(
            current.copy(
                gridEnabled = false,
                width = if (width > 0) width else current.width,
                height = if (height > 0) height else current.height
            )
        )
    }

    fun save(settings: LaunchSettings): Boolean {
        val workerCpus = normalizedWorkerCpus(settings.workerCpus)
        val selectionCap =
            LaunchContract.normalizeSelectionCap(settings.selectionCap)
        return prefs.edit()
            .putString(KEY_GAME_DIR, settings.gameDir)
            .putInt(KEY_WIDTH, settings.width)
            .putInt(KEY_HEIGHT, settings.height)
            .putBoolean(KEY_SOUND, settings.sound)
            .remove(LEGACY_KEY_EXTRA_ARGS)
            .putString(KEY_DRIVER_ID, settings.driverId)
            .putString(KEY_DXVK_VERSION, settings.dxvkVersion)
            .putString(
                KEY_DXVK_CONFIG,
                LaunchContract.stripDxvkFrameRateOptions(settings.dxvkConfig)
            )
            .putInt(
                KEY_MAX_FPS,
                LaunchContract.normalizeMaxFps(settings.maxFps)
            )
            .putBoolean(
                KEY_MENU_MAX_FPS_ENABLED,
                settings.menuMaxFpsEnabled
            )
            .putInt(
                KEY_MENU_MAX_FPS,
                LaunchContract.normalizeMenuMaxFps(settings.menuMaxFps)
            )
            .putInt(
                KEY_BACKGROUND_MAX_FPS,
                LaunchContract.normalizeBackgroundMaxFps(
                    settings.backgroundMaxFps
                )
            )
            .putString(KEY_AA_MODE, settings.aaMode)
            .putString(KEY_GESTURE_MODE, settings.gestureMode.id)
            .putBoolean(
                KEY_DOUBLE_TAP_GESTURES,
                settings.gestureMode.doubleTapGestures
            )
            .putBoolean(
                KEY_DIRECT_TOUCH_ENABLED,
                settings.gestureMode.directTouch
            )
            .putInt(KEY_DOUBLE_TAP_TIMEOUT_MS, settings.doubleTapTimeoutMs)
            .putInt(KEY_LONG_PRESS_TIMEOUT_MS, settings.longPressTimeoutMs)
            .putInt(KEY_SELECTION_CAP, selectionCap)
            .remove(LEGACY_KEY_SELECTION_24)
            .putBoolean(KEY_HIDE_CURSOR, settings.hideCursor)
            .putBoolean(KEY_SHOW_DPAD, settings.showDpad)
            .putBoolean(KEY_PARALLEL_EXECUTION, workerCpus.size >= 2)
            .putString(KEY_WORKER_CPUS, workerCpus.joinToString(","))
            .putBoolean(KEY_GRID_ENABLED, settings.gridEnabled)
            .putInt(
                KEY_GRID_DARKEN_PERCENT,
                settings.gridDarkenPercent.coerceIn(
                    LaunchContract.MIN_GRID_DARKEN_PERCENT,
                    LaunchContract.MAX_GRID_DARKEN_PERCENT
                )
            )
            .putInt(
                KEY_GRID_CYCLE_SECONDS,
                settings.gridCycleSeconds.coerceIn(
                    LaunchContract.MIN_GRID_CYCLE_SECONDS,
                    LaunchContract.MAX_GRID_CYCLE_SECONDS
                )
            )
            .putString(
                KEY_PRESENT_MODE,
                if (settings.presentMode in LaunchContract.PRESENT_MODES)
                    settings.presentMode
                else
                    LaunchContract.DEFAULT_PRESENT_MODE
            )
            .putInt(
                KEY_PRESENT_BUFFERS,
                settings.presentBuffers.coerceIn(
                    LaunchContract.MIN_PRESENT_BUFFERS,
                    LaunchContract.MAX_PRESENT_BUFFERS
                )
            )
            .putBoolean(KEY_DIRECT_UPLOAD, settings.directUpload)
            .putInt(
                KEY_OVERLAY_OPACITY_PERCENT,
                settings.overlayOpacityPercent.coerceIn(
                    LaunchContract.MIN_OVERLAY_OPACITY_PERCENT,
                    LaunchContract.MAX_OVERLAY_OPACITY_PERCENT
                )
            )
            .putInt(
                KEY_PAN_SPEED_PERCENT,
                LaunchContract.normalizePanSpeedPercent(
                    settings.panSpeedPercent
                )
            )
            .commit()
    }

    private companion object {
        const val PREFS_NAME = "wc3_launch"
        const val KEY_GAME_DIR = "game_dir"
        const val KEY_WIDTH = "width"
        const val KEY_HEIGHT = "height"
        const val KEY_SOUND = "sound"
        const val LEGACY_KEY_EXTRA_ARGS = "args"
        const val KEY_DRIVER_ID = "vulkan_driver_id"
        const val KEY_DXVK_VERSION = "dxvk_version"
        const val KEY_DXVK_CONFIG = "dxvk_config"
        const val KEY_MAX_FPS = "max_fps"
        const val KEY_MENU_MAX_FPS_ENABLED = "menu_max_fps_enabled"
        const val KEY_MENU_MAX_FPS = "menu_max_fps"
        const val KEY_BACKGROUND_MAX_FPS = "background_max_fps"
        private const val KEY_AA_MODE = "aa_mode"
        const val KEY_DOUBLE_TAP_GESTURES = "double_tap_gestures"
        const val KEY_DIRECT_TOUCH_ENABLED = "direct_touch_enabled"
        const val KEY_GESTURE_MODE = "gesture_mode"
        const val KEY_DOUBLE_TAP_TIMEOUT_MS = "double_tap_timeout_ms"
        const val KEY_LONG_PRESS_TIMEOUT_MS = "long_press_timeout_ms"
        const val KEY_SELECTION_CAP = "selection_cap"
        const val LEGACY_KEY_SELECTION_24 = "selection_24"
        const val KEY_HIDE_CURSOR = "hide_cursor"
        const val KEY_OVERLAY_OPACITY_PERCENT = "overlay_opacity_percent"
        const val KEY_PAN_SPEED_PERCENT = "pan_speed_percent"
        const val KEY_SHOW_DPAD = "show_dpad"
        const val KEY_PARALLEL_EXECUTION = "parallel_execution"
        const val KEY_WORKER_CPUS = "worker_cpus"
        const val KEY_GRID_ENABLED = "grid_enabled"
        const val KEY_GRID_DARKEN_PERCENT = "grid_darken_percent"
        const val KEY_GRID_CYCLE_SECONDS = "grid_cycle_seconds"
        const val KEY_PRESENT_MODE = "present_mode"
        const val KEY_PRESENT_BUFFERS = "present_buffers"
        const val KEY_DIRECT_UPLOAD = "direct_upload"

        private fun parseWorkerCpus(raw: String?): List<Int> =
            normalizedWorkerCpus(
                raw.orEmpty()
                    .split(',')
                    .mapNotNull { it.trim().toIntOrNull() }
            )

        private fun normalizedWorkerCpus(cpus: List<Int>): List<Int> =
            cpus.filter { it in 0..CpuTopology.MAX_CPU_ID }
                .distinct()
                .sorted()
    }
}

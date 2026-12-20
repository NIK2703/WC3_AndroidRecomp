package wc3.recomp;

import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.text.InputType;
import android.view.KeyEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;

import androidx.core.view.WindowCompat;
import androidx.core.view.WindowInsetsCompat;
import androidx.core.view.WindowInsetsControllerCompat;

import com.google.androidgamesdk.GameActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

import wc3.recomp.launch.DisplayCapabilities;
import wc3.recomp.launch.GameMode;
import wc3.recomp.launch.LaunchContract;
import wc3.recomp.launch.LaunchCoordinator;
import wc3.recomp.launch.LaunchSettingsStore;

/**
 * Android host entry point.  GameActivity owns the game SurfaceView and native
 * window; this activity adds transparent SurfaceViews above it: one for the
 * optional half-resolution grid and one for the touch-control overlay.
 *
 * <p>Both overlays are separate hardware surfaces: DXVK still owns the game
 * surface, the native grid layer fills only its own buffer, and the native
 * overlay renderer locks only the control surface.  The Java side passes the
 * surfaces to native code and never parses the .icp profile or injects input
 * itself.</p>
 */
public class Wc3GameActivity extends GameActivity {
    static {
        // Load before GameActivity.onCreate starts android_main.  The
        // mode-specific activities call nativeSetGameMode() in their own
        // onCreate, before super.onCreate(), so the native boot path sees the
        // selected game before it builds the guest command line.
        System.loadLibrary("wc3gameactivity");
    }

    private SurfaceView overlayView;
    private SurfaceView gridView;
    /* The grid mask can live in the present pass instead of this layer (K-7).
     * The decision needs one presented frame, so the layer is installed from a
     * short UI-thread watch rather than in onCreate. */
    private boolean gridInstalled;
    private final Handler gridHandler = new Handler(Looper.getMainLooper());
    private boolean gridRuntimeDisabled;
    private boolean keyboardMouseMode;
    private MoviePlayer moviePlayer;

    /* True once this process has started android_main.  The launch overrides
     * are process environment variables, so applying a second bundle while the
     * guest is already running would only desynchronize the intent from the
     * environment.  Settings are documented as applying on the next start. */
    private static boolean sNativeStarted;

    private static native void nativeSetGameMode(String mode);

    /* JNI matches by name only; host_shell.c must keep the same parameter
     * order (driver id before driver root, DXVK version and config path, then
     * the two gesture flags, the hardware-only flag and timers, the SIMPLE tap
     * delay, the selection cap (12/24/40), the hideCursor toggle, the derived
     * parallelExecution flag, the overlay opacity percent, the grid toggle,
     * darken percent and cycle seconds, the presentation scale string, the
     * screen present mode string and buffering count, the comma-separated
     * worker CPU list, the main-thread CPU id, the direct-upload toggle, the
     * D-pad visibility toggle, the direct-touch pan speed percent, the gameplay
     * frame-rate cap (0..1000, 0 = off), the menu frame-rate cap (same
     * contract), whether that separate menu cap is enabled, the background
     * frame-rate cap (1..30), and finally the AA mode. */
    private static native void nativeApplyLaunchSettings(
            String gameDir, int width, int height, boolean sound,
            String extraArgs, String driverId, String driverRoot,
            String hookDir, String dxvkVersion, String dxvkConfigPath,
            boolean doubleTapGestures, boolean directTouchEnabled,
            boolean keyboardMouseEnabled,
            int doubleTapTimeoutMs,
            int longPressTimeoutMs, int tapClickDelayMs,
            int selectionCap, boolean hideCursor, boolean parallelExecution,
            int overlayOpacityPercent, boolean gridEnabled,
            int gridDarkenPercent, int gridCycleSeconds, String presentScale,
            String presentMode, int presentBuffers, String workerCpus,
            int mainCpu, boolean directUpload, boolean showDpad,
            int panSpeedPercent, int maxFps, int menuMaxFps,
            boolean menuMaxFpsEnabled, int backgroundMaxFps, int aaMode);

    private native void nativeSetOverlaySurface(Surface surface, int width,
                                                int height);
    private native void nativeClearOverlaySurface(Surface surface);

    /*
     * Half-resolution grid layer.  The activity only owns the SurfaceView
     * lifecycle; the native module rasterises the pattern once per phase and
     * SurfaceFlinger composites the buffer, so no Java code runs while the
     * game presents frames.
     */
    private native void nativeSetGridSurface(Surface surface, int width,
                                             int height);
    private native void nativeClearGridSurface(Surface surface);
    private native void nativeSetGridActive(boolean active);
    /* Activity visibility for the Present frame-rate policy: onStart passes
     * true, onStop false.  Independent of the optional grid layer. */
    private native void nativeSetAppVisible(boolean visible);
    /* Present-path probe (K-7): whether the last presented frame carried the
     * mask in the pass, and how many frames the pass has presented. */
    private native boolean nativeGridInPassActive();
    private native int nativePresentFrames();

    /*
     * Copy the app-private boot log to Download from the activity teardown.
     * android_main exports the log when its loop exits, but a recents swipe
     * can kill the process before that thread runs again; onDestroy with
     * isFinishing() is the last synchronous point on that path.
     */
    private static native void nativeExportLog();

    private static native void nativeMovieFinished(int status);

    /* Current host-side IME translation in physical pixels.  The native input
     * path adds it back before hit-testing, so this getter must return exactly
     * the value that requestImePan() applies. */
    private native float nativeImePan();

    /* Rebind the IME callbacks after GameActivity's native init has copied
     * its default onTextInputEvent into GameTextInput.  See ime_install(). */
    private native void nativeImeInstall();

    /* Backspace forwarding for the empty-editor case.  Returns false when no
     * guest text field is active, so the key keeps its normal GameActivity
     * handling. */
    private native boolean nativeImeBackspace(boolean down);

    /* Direct guest key event for keys that must not reach AppCompatActivity.
     * In the hardware-only scheme Back is mapped to Escape because the default
     * Back handling finishes the game before GameActivity can hand it to the
     * guest. */
    private static native void nativeKeyEvent(int vk, boolean down);

    /* Focus loss can swallow the key-up.  Native code raises a release flag
     * and wakes the input drain, which releases the guest on its own thread. */
    private static native void nativeReleaseInput();

    private static final int VK_ESCAPE = 0x1B;

    /**
     * Applies the host-side IME pan on the UI thread.  All full-screen
     * SurfaceViews move together: the game surface, the grid layer and the
     * touch overlay.  Reading the value inside the runnable makes the newest
     * pan win even when a guest-thread show races an inset update from the UI
     * thread.
     */
    public void requestImePan() {
        runOnUiThread(() -> {
            final float pan = nativeImePan();
            final float offset = pan > 0.0f ? -pan : 0.0f;
            if (mSurfaceView != null) {
                mSurfaceView.setTranslationY(offset);
            }
            if (overlayView != null) {
                overlayView.setTranslationY(offset);
            }
            if (gridView != null) {
                gridView.setTranslationY(offset);
            }
        });
    }

    /*
     * In the hardware-only scheme Android treats Back as "finish the
     * activity".  Warcraft 3 uses Escape for its menu, so intercept Back
     * before the activity hierarchy and post Escape to the guest directly.
     * Returning true keeps the game alive and also covers the key-up.  Touch
     * schemes keep the normal Back/IME behavior.
     */
    @Override
    public boolean dispatchKeyEvent(final KeyEvent event) {
        if (keyboardMouseMode &&
                event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            final int action = event.getAction();
            if (action == KeyEvent.ACTION_DOWN) {
                if (event.getRepeatCount() == 0) {
                    nativeKeyEvent(VK_ESCAPE, true);
                }
            } else if (action == KeyEvent.ACTION_UP) {
                nativeKeyEvent(VK_ESCAPE, false);
            }
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    /*
     * The GameActivity input connection consumes Backspace while its editor
     * has text and reports the edit through the text-state callback.  When the
     * editor is empty the key reaches the activity instead; native code then
     * forwards it to the focused guest field.  The matching key-up is consumed
     * so it is not delivered as an independent game key.
     */
    @Override
    public boolean onKeyDown(final int keyCode, final KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_DEL && nativeImeBackspace(true)) {
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(final int keyCode, final KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_DEL && nativeImeBackspace(false)) {
            return true;
        }
        return super.onKeyUp(keyCode, event);
    }

    protected static void setGameMode(final String mode) {
        nativeSetGameMode(mode);
    }

    /**
     * Called from android_main through JNI after platform/memory/PE checks.
     * The text is already written to the native run log; rendering a second
     * in-game panel would cover the game surface, so this hook is intentionally
     * silent in the product activity.
     */
    public static void setDiagnostics(final String text) {
    }

    protected GameMode hostGameMode() {
        return GameMode.TFT;
    }

    @Override
    protected void onCreate(final Bundle savedInstanceState) {
        // Install before GameActivity starts android_main: a Java crash or
        // ANR before the native boot log opens still needs a report path.
        CrashDiagnostics.install(this, null);
        final Bundle launch = resolveLaunchBundle(getIntent());
        /* This is derived before super.onCreate so the overlay SurfaceView is
         * never installed in the hardware-only scheme.  The native side sees
         * the same value through applyLaunchSettings. */
        keyboardMouseMode = isKeyboardMouseMode(launch);
        if (!sNativeStarted) {
            applyLaunchSettings(launch);
        }
        super.onCreate(savedInstanceState);
        /* initializeNativeCode has finished by now; bind the project's text
         * callback deterministically instead of racing android_main.  Do not
         * use getGameActivityNativeHandle(): game-activity 4.4.2 returns 0
         * from it while the native handle is alive. */
        nativeImeInstall();
        sNativeStarted = true;
        applyDisplayCutoutMode();
        applyImmersiveMode();
        ensureSharedDataAccess(launch);

        // Visible-password commits every key instead of leaving a composing
        // word in the IME strip.  The guest owns the real field and receives
        // only forward/backspace edits through the native text bridge.
        setImeEditorInfoFields(
                InputType.TYPE_CLASS_TEXT
                        | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD,
                EditorInfo.IME_ACTION_DONE,
                EditorInfo.IME_ACTION_DONE
                        | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                        | EditorInfo.IME_FLAG_NO_FULLSCREEN);

        scheduleGridInstall(launch);
        /* The hardware-only scheme has no touch overlay at all: no extra
         * SurfaceView, no native controls engine and no touch routing. */
        if (!keyboardMouseMode) installOverlaySurface();
        installMoviePlayer();
    }

    @Override
    protected void onResume() {
        super.onResume();
        applyImmersiveMode();
        if (hasWindowFocus()) setPointerCapture(true);
    }

    @Override
    protected void onPause() {
        setPointerCapture(false);
        super.onPause();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        setPointerCapture(hasFocus);
        if (!hasFocus) nativeReleaseInput();
        if (hasFocus) {
            applyImmersiveMode();
        }
    }

    /**
     * Pointer capture turns the hardware mouse into a relative device: the
     * system cursor is hidden and every movement is delivered to GameActivity
     * as SOURCE_MOUSE_RELATIVE.  Native code feeds those deltas straight to
     * the guest cursor, so the game pointer is the physical mouse with no
     * touch recognizer or deferred click in between.
     */
    private void setPointerCapture(final boolean capture) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O ||
                mSurfaceView == null || !mSurfaceView.isAttachedToWindow()) {
            return;
        }
        if (capture) {
            mSurfaceView.requestPointerCapture();
        } else {
            mSurfaceView.releasePointerCapture();
        }
    }

    private void applyImmersiveMode() {
        final Window window = getWindow();
        WindowCompat.setDecorFitsSystemWindows(window, false);
        final WindowInsetsControllerCompat controller =
                WindowCompat.getInsetsController(window, window.getDecorView());
        controller.hide(WindowInsetsCompat.Type.systemBars());
        controller.setSystemBarsBehavior(
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
    }

    /**
     * The grid cycle is meaningful only while the grid is visible.  A native
     * Surface producer that keeps posting to a background window can fill the
     * BufferQueue; stopping the worker here keeps the UI-thread join bounded.
     */
    @Override
    protected void onStart() {
        super.onStart();
        nativeSetAppVisible(true);
        if (gridView != null && !gridRuntimeDisabled) nativeSetGridActive(true);
    }

    @Override
    protected void onStop() {
        nativeSetAppVisible(false);
        if (gridView != null) nativeSetGridActive(false);
        super.onStop();
    }

    /**
     * Called through JNI from the guest thread when the game's own Video options
     * changed the resolution while the half-resolution grid was active.  Native
     * has already retired the half present target and switched the new mode to
     * the normal compositor path, so this hides the mask and persists the
     * option off for the next launch.  The actual view and preference work runs
     * on the UI thread.
     */
    public void onGridRuntimeDisabled(int width, int height) {
        runOnUiThread(() -> {
            gridRuntimeDisabled = true;
            if (gridView != null) {
                nativeSetGridActive(false);
                gridView.setVisibility(View.GONE);
            }
            new LaunchSettingsStore(this).disableHalfGrid(
                    hostGameMode(), width, height);
        });
    }

    /**
     * Called through JNI from the ole32/DirectShow facade.  The method is
     * public because JNI lookup uses the activity class; it is not part of the
     * guest ABI.
     */
    public boolean playMovie(final String path) {
        final MoviePlayer player = moviePlayer;
        if (player == null || path == null || path.isEmpty()) return false;
        player.play(path);
        return true;
    }

    public void stopMovie() {
        final MoviePlayer player = moviePlayer;
        if (player != null) player.stop();
    }

    private void installMoviePlayer() {
        moviePlayer = new MoviePlayer(this, new MoviePlayer.Host() {
            @Override
            public void setOverlayVisible(final boolean visible) {
                if (overlayView == null) return;
                overlayView.setVisibility(visible
                        ? View.VISIBLE : View.INVISIBLE);
            }

            @Override
            public void onFinished(final int status) {
                nativeMovieFinished(status);
            }
        });
    }

    private Bundle resolveLaunchBundle(final Intent intent) {
        if (intent != null) {
            final Bundle explicit = intent.getBundleExtra(
                    LaunchContract.EXTRA_LAUNCH);
            if (explicit != null) return explicit;
        }
        return LaunchCoordinator.resolveForHost(this, hostGameMode());
    }

    private static boolean isKeyboardMouseMode(final Bundle settings) {
        return settings != null && LaunchContract.GESTURE_MODE_KEYBOARD_MOUSE
                .equals(settings.getString(
                        LaunchContract.KEY_GESTURE_MODE, ""));
    }

    /**
     * Applies only the environment variables the settings screen owns.  The
     * explicit launch bundle wins; a direct host launch gets the saved values
     * from LaunchCoordinator.resolveForHost, so the CPU selection is applied
     * on that path too.  A null bundle is the only case that leaves the native
     * defaults and any diagnostic shell environment untouched.
     */
    private void applyLaunchSettings(final Bundle settings) {
        if (settings == null) return;
        final String driverId = settings.getString(LaunchContract.KEY_DRIVER_ID, "");
        final String dxvkVersion = settings.getString(
                LaunchContract.KEY_DXVK_VERSION,
                LaunchContract.DEFAULT_DXVK_VERSION);
        final String dxvkConfig = settings.getString(
                LaunchContract.KEY_DXVK_CONFIG,
                LaunchContract.DEFAULT_DXVK_CONFIG);
        final int aaMode = LaunchContract.AA_MODES.indexOf(
                settings.getString(LaunchContract.KEY_AA_MODE,
                        LaunchContract.DEFAULT_AA_MODE));
        final int maxFps = LaunchContract.normalizeMaxFps(
                settings.getInt(LaunchContract.KEY_MAX_FPS,
                        LaunchContract.DEFAULT_MAX_FPS));
        final int menuMaxFps = LaunchContract.normalizeMenuMaxFps(
                settings.getInt(LaunchContract.KEY_MENU_MAX_FPS,
                        LaunchContract.DEFAULT_MENU_MAX_FPS));
        final boolean menuMaxFpsEnabled = settings.getBoolean(
                LaunchContract.KEY_MENU_MAX_FPS_ENABLED,
                LaunchContract.DEFAULT_MENU_MAX_FPS_ENABLED);
        final int backgroundMaxFps = LaunchContract.normalizeBackgroundMaxFps(
                settings.getInt(LaunchContract.KEY_BACKGROUND_MAX_FPS,
                        LaunchContract.DEFAULT_BACKGROUND_MAX_FPS));
        /* A negative preference is the "auto" OLED default; resolve it once
         * here so the native grid layer only sees a concrete interval. */
        final int gridCycleSeconds = DisplayCapabilities.gridCycleSeconds(
                this,
                settings.getInt(
                        LaunchContract.KEY_GRID_CYCLE_SECONDS,
                        LaunchContract.DEFAULT_GRID_CYCLE_SECONDS));
        final String driverRoot = new java.io.File(getFilesDir(), "drivers")
                .getAbsolutePath();
        final String hookDir = driverId == null || driverId.isEmpty()
                ? "" : wc3.recomp.launch.VulkanDriverStore.ensureHookDir(this);
        final String dxvkConfigPath = writeDxvkConfig(dxvkConfig);
        final boolean gridEnabled = settings.getBoolean(
                LaunchContract.KEY_GRID_ENABLED,
                LaunchContract.DEFAULT_GRID_ENABLED);
        /* Scaling is derived, never chosen: the grid masks the exact 2x source,
         * so it implies the half-surface nearest path; without the grid the
         * compositor gets the guest mode.  Deriving it here keeps every launch
         * path, including old shortcuts, on the same rule. */
        final String presentScale = gridEnabled
                ? LaunchContract.PRESENT_SCALE_HALF
                : LaunchContract.PRESENT_SCALE_SYSTEM;
        String presentMode = settings.getString(
                LaunchContract.KEY_PRESENT_MODE,
                LaunchContract.DEFAULT_PRESENT_MODE);
        if (presentMode == null || presentMode.isEmpty()) {
            presentMode = LaunchContract.DEFAULT_PRESENT_MODE;
        }
        final int presentBuffers = Math.max(
                LaunchContract.MIN_PRESENT_BUFFERS,
                Math.min(
                        LaunchContract.MAX_PRESENT_BUFFERS,
                        settings.getInt(
                                LaunchContract.KEY_PRESENT_BUFFERS,
                                LaunchContract.DEFAULT_PRESENT_BUFFERS)));
        nativeApplyLaunchSettings(
                settings.getString(LaunchContract.KEY_GAME_DIR),
                settings.getInt(LaunchContract.KEY_WIDTH, 0),
                settings.getInt(LaunchContract.KEY_HEIGHT, 0),
                settings.getBoolean(LaunchContract.KEY_SOUND, true),
                settings.getString(LaunchContract.KEY_EXTRA_ARGS),
                driverId, driverRoot, hookDir, dxvkVersion, dxvkConfigPath,
                settings.getBoolean(
                        LaunchContract.KEY_DOUBLE_TAP_GESTURES,
                        !LaunchContract.DEFAULT_DIRECT_TOUCH_ENABLED),
                settings.getBoolean(
                        LaunchContract.KEY_DIRECT_TOUCH_ENABLED,
                        LaunchContract.DEFAULT_DIRECT_TOUCH_ENABLED),
                isKeyboardMouseMode(settings),
                settings.getInt(
                        LaunchContract.KEY_DOUBLE_TAP_TIMEOUT_MS,
                        LaunchContract.DEFAULT_DOUBLE_TAP_TIMEOUT_MS),
                settings.getInt(
                        LaunchContract.KEY_LONG_PRESS_TIMEOUT_MS,
                        LaunchContract.DEFAULT_LONG_PRESS_TIMEOUT_MS),
                settings.getInt(
                        LaunchContract.KEY_TAP_CLICK_DELAY_MS,
                        LaunchContract.TAP_CLICK_DELAY_MS),
                settings.getInt(
                        LaunchContract.KEY_SELECTION_CAP,
                        LaunchContract.DEFAULT_SELECTION_CAP),
                settings.getBoolean(
                        LaunchContract.KEY_HIDE_CURSOR,
                        LaunchContract.DEFAULT_HIDE_CURSOR),
                settings.getBoolean(
                        LaunchContract.KEY_PARALLEL_EXECUTION,
                        LaunchContract.DEFAULT_PARALLEL_EXECUTION),
                settings.getInt(
                        LaunchContract.KEY_OVERLAY_OPACITY_PERCENT,
                        LaunchContract.DEFAULT_OVERLAY_OPACITY_PERCENT),
                gridEnabled,
                settings.getInt(
                        LaunchContract.KEY_GRID_DARKEN_PERCENT,
                        LaunchContract.DEFAULT_GRID_DARKEN_PERCENT),
                gridCycleSeconds,
                presentScale,
                presentMode,
                presentBuffers,
                settings.getString(LaunchContract.KEY_WORKER_CPUS, ""),
                settings.getInt(LaunchContract.KEY_MAIN_CPU, -1),
                settings.getBoolean(
                        LaunchContract.KEY_DIRECT_UPLOAD,
                        LaunchContract.DEFAULT_DIRECT_UPLOAD),
                settings.getBoolean(
                        LaunchContract.KEY_SHOW_DPAD,
                        LaunchContract.DEFAULT_SHOW_DPAD),
                settings.getInt(
                        LaunchContract.KEY_PAN_SPEED_PERCENT,
                        LaunchContract.DEFAULT_PAN_SPEED_PERCENT),
                maxFps,
                menuMaxFps,
                menuMaxFpsEnabled,
                backgroundMaxFps,
                aaMode);
    }

    /**
     * DXVK 1.10.3 only reads {@code DXVK_CONFIG_FILE}; 3.1.1 additionally
     * accepts the shorter {@code DXVK_CONFIG} environment form.  Writing the
     * same file gives both backends one contract and avoids the semicolon
     * escaping rules of the environment form.
     *
     * <p>The empty string is written as an empty file on purpose: it prevents
     * DXVK from falling back to an unrelated {@code dxvk.conf} in the current
     * working directory.  The temporary file and rename keep a failed write
     * from leaving half a config for the loader.</p>
     *
     * <p>No antialiasing option adds a line here any more.  The filter used to
     * run inside the 3D phase, and on tiling drivers DXVK 3.1.1 records each
     * render pass into a secondary command buffer, which hid the per-draw
     * boundary that layer relied on; {@code dxvk.tilerMode = False} restored
     * it.  The filter now runs once, on the finished frame, at Present: it
     * reads the swap-chain image and never hooks DXVK's command stream, so the
     * tiler path is harmless.  The line also used to be written for
     * {@code msaa2}/{@code msaa4}, which are D3D9 multisample modes and never
     * involved that layer at all.  AA off already ran with tiler mode on, so
     * removing the override gives antialiased runs the same DXVK behaviour as
     * the default run instead of a mode nobody else exercises.</p>
     */
    private String writeDxvkConfig(final String config) {
        final File target = new File(getFilesDir(), "dxvk.conf");
        final File temporary = new File(getFilesDir(), "dxvk.conf.tmp");
        /* The frame-rate cap belongs to the HLE Present pacer.  Drop any
         * active frame-rate row and force both keys off: 1.10.3 limits only
         * when maxFrameRate > 0, while 3.1.1/low-latency would engage their
         * own limiter for 0 (auto refresh) and rank dxvk.maxFrameRate above
         * d3d9.maxFrameRate; -1 disables both versions. */
        final StringBuilder text = new StringBuilder(
                LaunchContract.stripDxvkFrameRateOptions(config));
        if (text.length() > 0 && text.charAt(text.length() - 1) != '\n')
            text.append('\n');
        text.append("d3d9.maxFrameRate = -1\n");
        text.append("dxvk.maxFrameRate = -1\n");

        try (FileOutputStream out = new FileOutputStream(temporary)) {
            out.write(text.toString().getBytes(StandardCharsets.UTF_8));
            out.flush();
            out.getFD().sync();
        } catch (IOException ignored) {
            temporary.delete();
            return "";
        }

        if (target.exists() && !target.delete()) {
            temporary.delete();
            return "";
        }
        if (!temporary.renameTo(target)) {
            temporary.delete();
            return "";
        }
        return target.getAbsolutePath();
    }

    @Override
    protected void onDestroy() {
        final boolean finishing = isFinishing();
        /* The recents swipe destroys the activity without the guest's quit
         * path; export first, before any teardown work, so the log is not
         * lost when GameActivity terminates the native thread. */
        if (finishing) nativeExportLog();
        if (moviePlayer != null) moviePlayer.stop();
        gridHandler.removeCallbacksAndMessages(null);
        /* The source cancels the grid cycle callback in onDestroy.  The native
         * side owns the cycle worker, so stop it here as well; the later
         * surfaceDestroyed callback then only clears the surface and never
         * leaves a worker running against a torn-down window. */
        if (gridView != null) nativeClearGridSurface(null);
        if (finishing) {
            sNativeStarted = false;
        }
        super.onDestroy();
    }

    /**
     * A landscape game should use the whole panel, including the notch strip.
     * Without short-edge cutout mode Android shrinks the window by the cutout
     * inset, which leaves a black band beside the game surface.  The window
     * theme sets the same mode before the first layout; this call also covers
     * GameActivity versions that replace the window attributes in onCreate.
     */
    private void applyDisplayCutoutMode() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) return;
        final WindowManager.LayoutParams attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams
                        .LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(attrs);
    }

    /**
     * The native host reads the licensed game files with POSIX calls from the
     * shared {@code Warcraft 3} directory, so scoped-storage media permissions
     * are not enough on API 30+.  The user grants All files access once; the
     * native side falls back to the package directory until then.
     */
    private void ensureSharedDataAccess(final Bundle launch) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return;
        if (Environment.isExternalStorageManager()) return;

        // A game directory inside the app sandbox needs no All files access.
        // The settings screen accepts that fallback; do not interrupt the game
        // with a permission screen it does not need.
        if (launch != null && isAppPrivatePath(
                launch.getString(LaunchContract.KEY_GAME_DIR))) {
            return;
        }

        final Intent appIntent = new Intent(
                Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Uri.parse("package:" + getPackageName()));
        try {
            startActivity(appIntent);
        } catch (Exception ignored) {
            startActivity(new Intent(
                    Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    private boolean isAppPrivatePath(final String path) {
        if (path == null || path.isEmpty()) return false;
        final String candidate;
        try {
            candidate = new File(path).getCanonicalPath();
        } catch (Exception ignored) {
            return false;
        }
        final File[] roots = {
                getDataDir(),
                getFilesDir(),
                getCacheDir(),
                getExternalFilesDir(null),
                getExternalCacheDir()
        };
        for (final File root : roots) {
            if (root == null) continue;
            final String rootPath;
            try {
                rootPath = root.getCanonicalPath();
            } catch (Exception ignored) {
                continue;
            }
            if (candidate.equals(rootPath)
                    || candidate.startsWith(rootPath + File.separator)) {
                return true;
            }
        }
        return false;
    }

    /**
     * Debug-only T2 A/B.  The release resource is false, so this method is a
     * no-op in the product; DebugOverlayReceiver only exists in the debug APK.
     */
    private boolean isOverlayExperimentHidden() {
        if (!getResources().getBoolean(R.bool.overlay_experiment_supported))
            return false;
        return getSharedPreferences("wc3_debug", MODE_PRIVATE)
                .getBoolean("overlay_hidden", false);
    }

    /**
     * The grid mask has two possible owners (K-7).  The present pass draws it
     * when it already fills the screen at exactly twice the guest size, which
     * removes one full-screen compositor layer; otherwise the SurfaceView
     * layer draws it as before.  Only one may own it, so the layer is not
     * created until a presented frame proves the pass is not drawing the mask.
     *
     * The wait is bounded and runs entirely on the UI thread.  If the pass
     * runs but carries no mask (AA is on, a different scale, or the mask is
     * off), the layer is installed immediately; if no frame reached the pass
     * within the timeout, the layer is installed anyway.  Once the pass owns
     * the mask, a slow watch restores the layer if the pass stops drawing it.
     */
    private void scheduleGridInstall(final Bundle launch) {
        if (launch == null) return;
        if (!launch.getBoolean(LaunchContract.KEY_GRID_ENABLED,
                LaunchContract.DEFAULT_GRID_ENABLED)) return;
        if (launch.getInt(LaunchContract.KEY_GRID_DARKEN_PERCENT,
                LaunchContract.DEFAULT_GRID_DARKEN_PERCENT) <= 0) return;

        final long start = SystemClock.uptimeMillis();
        gridHandler.postDelayed(new Runnable() {
            @Override
            public void run() {
                if (isFinishing() || isDestroyed() || gridInstalled) return;
                if (gridRuntimeDisabled) return;
                if (nativeGridInPassActive()) {
                    /* The pass owns the mask; keep watching for a pass that
                     * retires later (mode change, device loss). */
                    gridHandler.postDelayed(this, 3000);
                    return;
                }
                /* A few frames, not one: the first presents can still see a
                 * surface extent that is not final, and installing the layer
                 * then would give up the in-pass mask for the session. */
                final boolean presented = nativePresentFrames() >= 4;
                if (presented || SystemClock.uptimeMillis() - start >= 3000) {
                    installGridSurface(launch);
                    gridInstalled = true;
                    return;
                }
                gridHandler.postDelayed(this, 100);
            }
        }, 100);
    }

    /**
     * Adds the half-resolution grid below the touch overlay.  The layer has no
     * Java draw path: the native grid module rasterises the 2x2 pattern into
     * this SurfaceView buffer once per phase, and only the OLED cycle posts a
     * new buffer.  Called only when the present pass does not already draw the
     * mask (see {@link #scheduleGridInstall(Bundle)}).
     */
    private void installGridSurface(final Bundle launch) {
        if (launch == null) return;
        if (!launch.getBoolean(LaunchContract.KEY_GRID_ENABLED,
                LaunchContract.DEFAULT_GRID_ENABLED)) return;
        final int darken = launch.getInt(
                LaunchContract.KEY_GRID_DARKEN_PERCENT,
                LaunchContract.DEFAULT_GRID_DARKEN_PERCENT);
        if (darken <= 0) return;

        final SurfaceView view = new SurfaceView(this);
        view.setZOrderMediaOverlay(true);
        view.setFocusable(false);
        view.setFocusableInTouchMode(false);
        view.setClickable(false);
        view.setBackgroundColor(Color.TRANSPARENT);
        view.getHolder().setFormat(PixelFormat.TRANSLUCENT);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override
            public void surfaceCreated(final SurfaceHolder holder) {
                nativeSetGridSurface(holder.getSurface(), 0, 0);
            }

            @Override
            public void surfaceChanged(final SurfaceHolder holder, final int format,
                                       final int width, final int height) {
                nativeSetGridSurface(holder.getSurface(), width, height);
            }

            @Override
            public void surfaceDestroyed(final SurfaceHolder holder) {
                nativeClearGridSurface(holder.getSurface());
            }
        });
        addContentView(view, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        gridView = view;
    }

    private void installOverlaySurface() {
        if (isOverlayExperimentHidden()) return;
        final SurfaceView view = new SurfaceView(this);
        view.setZOrderMediaOverlay(true);
        view.setFocusable(false);
        view.setFocusableInTouchMode(false);
        view.setClickable(false);
        view.setBackgroundColor(Color.TRANSPARENT);
        view.getHolder().setFormat(PixelFormat.TRANSLUCENT);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override
            public void surfaceCreated(final SurfaceHolder holder) {
                nativeSetOverlaySurface(holder.getSurface(), 0, 0);
            }

            @Override
            public void surfaceChanged(final SurfaceHolder holder, final int format,
                                       final int width, final int height) {
                nativeSetOverlaySurface(holder.getSurface(), width, height);
            }

            @Override
            public void surfaceDestroyed(final SurfaceHolder holder) {
                nativeClearOverlaySurface(holder.getSurface());
            }
        });
        addContentView(view, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        overlayView = view;
    }
}

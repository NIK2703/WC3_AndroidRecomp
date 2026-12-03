package wc3.recomp;

import android.content.Context;
import android.content.SharedPreferences;

/**
 * Debug-only bridge between the DXVK diagnostics screen and the native tracer.
 *
 * <p>The class lives only in the debug source set.  Release builds have no
 * Java caller; the native JNI entry point is a no-op stub there.  The native
 * setters are idempotent and may be called before or after the game thread
 * starts; the tracer reads the override on each use.</p>
 */
public final class DxvkDebugBridge {
    public static final String PREFERENCES = "wc3_debug";
    public static final String KEY_VERBOSE_TRACE = "dxvk_verbose_trace";
    public static final String KEY_PIPELINE_FALLBACK = "dxvk_pipeline_fallback";

    /* GRAPHICS debug builds keep the boundary trace on by default.  The
     * fallback remains an explicit experiment. */
    public static final boolean DEFAULT_VERBOSE_TRACE = true;
    public static final boolean DEFAULT_PIPELINE_FALLBACK = false;

    static {
        System.loadLibrary("wc3gameactivity");
    }

    private DxvkDebugBridge() {
    }

    public static void apply(final Context context) {
        if (context == null) return;
        final SharedPreferences prefs = prefs(context);
        apply(
                prefs.getBoolean(KEY_VERBOSE_TRACE, DEFAULT_VERBOSE_TRACE),
                prefs.getBoolean(KEY_PIPELINE_FALLBACK, DEFAULT_PIPELINE_FALLBACK));
    }

    public static void apply(final boolean verboseTrace,
                             final boolean pipelineFallback) {
        nativeApply(verboseTrace, pipelineFallback);
    }

    public static void save(final Context context, final boolean verboseTrace,
                            final boolean pipelineFallback) {
        if (context == null) return;
        prefs(context).edit()
                .putBoolean(KEY_VERBOSE_TRACE, verboseTrace)
                .putBoolean(KEY_PIPELINE_FALLBACK, pipelineFallback)
                .commit();
        /* The TFT host shares this process with the settings screen, so apply
         * the new values immediately.  The :roc host reads the same file when
         * its process starts and refreshes again in onActivityPreCreated. */
        apply(verboseTrace, pipelineFallback);
    }

    public static boolean verboseTrace(final Context context) {
        return prefs(context).getBoolean(KEY_VERBOSE_TRACE, DEFAULT_VERBOSE_TRACE);
    }

    public static boolean pipelineFallback(final Context context) {
        return prefs(context).getBoolean(
                KEY_PIPELINE_FALLBACK, DEFAULT_PIPELINE_FALLBACK);
    }

    private static SharedPreferences prefs(final Context context) {
        return context.getSharedPreferences(PREFERENCES, Context.MODE_PRIVATE);
    }

    private static native void nativeApply(
            boolean verboseTrace, boolean pipelineFallback);
}

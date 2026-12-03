package wc3.recomp;

import android.app.Activity;
import android.app.Application;
import android.os.Bundle;

/**
 * Debug-only process hook for the DXVK diagnostics.
 *
 * <p>{@link #onCreate()} applies the persisted values before any activity can
 * start {@code android_main}.  The lifecycle callback refreshes them when the
 * TFT settings screen and the host share an already-running process, and when
 * the :roc process receives a new launch on API 29+.  The class and the
 * preference keys exist only in the debug source set.</p>
 */
public final class DebugApplication extends Application {
    @Override
    public void onCreate() {
        super.onCreate();
        DxvkDebugBridge.apply(this);
        registerActivityLifecycleCallbacks(new ActivityLifecycleCallbacks() {
            @Override
            public void onActivityPreCreated(final Activity activity,
                                             final Bundle savedInstanceState) {
                applyToHost(activity);
            }

            @Override
            public void onActivityCreated(final Activity activity,
                                          final Bundle savedInstanceState) {
                /* API 26-28 fallback: Application.onCreate already applied the
                 * file values, so this only matters when the same process
                 * changed them after it started. */
                applyToHost(activity);
            }

            @Override
            public void onActivityStarted(final Activity activity) {
            }

            @Override
            public void onActivityResumed(final Activity activity) {
            }

            @Override
            public void onActivityPaused(final Activity activity) {
            }

            @Override
            public void onActivityStopped(final Activity activity) {
            }

            @Override
            public void onActivitySaveInstanceState(final Activity activity,
                                                    final Bundle outState) {
            }

            @Override
            public void onActivityDestroyed(final Activity activity) {
            }
        });
    }

    private static void applyToHost(final Activity activity) {
        if (activity instanceof Wc3GameActivity) {
            DxvkDebugBridge.apply(activity);
        }
    }
}

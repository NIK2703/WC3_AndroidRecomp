package wc3.recomp;

import androidx.annotation.RequiresApi;
import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Map;

/**
 * Fills the gaps the native signal handler cannot see.
 *
 * <p>The native crash report contains registers, both stacks and the dispatch
 * ring, but not logcat-only diagnostics, Java stack traces, ANR dumps or
 * tombstones.  This class installs an uncaught exception handler, an ANR
 * watchdog and a next-launch collector for {@link ApplicationExitInfo} traces.
 * Everything is appended to {@code wc3_diag_extra.txt} next to the native boot
 * log; wc3_crash.c includes that file in every Download export.  A direct
 * append to the Download file also makes the report available immediately for
 * Java crashes and ANRs, where the native exporter never runs.</p>
 */
public final class CrashDiagnostics {
    private static final String TAG = "wc3crash";
    private static final String EXTRA_FILE = "wc3_diag_extra.txt";
    private static final String PREFS = "wc3_crash_diag";
    private static final String KEY_LAST_EXIT = "last_exit_ts";
    private static final String DOWNLOAD_DIR = "/storage/emulated/0/Download";
    private static final long MAX_EXTRA_BYTES = 4L * 1024L * 1024L;
    private static final long MAX_DOWNLOAD_BYTES = 16L * 1024L * 1024L;
    private static final long ANR_THRESHOLD_MS = 15000L;
    private static final long ANR_COOLDOWN_MS = 60000L;

    private static final Object LOCK = new Object();
    private static volatile boolean sInstalled;
    private static Context sContext;
    private static File sExtraFile;
    private static String sDownloadName;
    private static boolean sWroteDeviceInfo;

    private CrashDiagnostics() {}

    /**
     * Called from the game activity before GameActivity starts android_main.
     * {@code stateSubdir} is "roc" in the RoC process and null in the TFT
     * process, matching the native boot log location.
     */
    public static synchronized void install(Context context, String stateSubdir) {
        if (sInstalled || context == null)
            return;
        sContext = context.getApplicationContext();
        final boolean debuggable =
                (sContext.getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        /* Release keeps only the native fatal report it already had: no logcat
         * tee, no Java stacks, no ANR/watchdog and no ApplicationExitInfo. */
        if (!debuggable)
            return;
        sInstalled = true;

        File dir = sContext.getFilesDir();
        if (stateSubdir != null && !stateSubdir.isEmpty()) {
            dir = new File(dir, stateSubdir);
            if (!dir.exists())
                dir.mkdirs();
        }
        sExtraFile = new File(dir, EXTRA_FILE);

        sDownloadName = "wc3_log_debug.txt";

        final Thread.UncaughtExceptionHandler previous =
                Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new JavaCrashHandler(previous));

        final boolean watchdog = debuggable;
        new Thread(() -> {
            try {
                collectPreviousExits();
            } catch (Throwable ignored) {
                // Diagnostics must never change application behaviour.
            }
            if (watchdog)
                startAnrWatchdog();
        }, "wc3-crash-diag").start();
    }

    private static String deviceInfo(Context context) {
        StringBuilder b = new StringBuilder();
        b.append("===== device =====\n");
        b.append("time: ").append(new Date()).append('\n');
        b.append("package: ").append(context.getPackageName()).append('\n');
        try {
            PackageInfo info = context.getPackageManager()
                    .getPackageInfo(context.getPackageName(), 0);
            b.append("versionName: ").append(info.versionName).append('\n');
            b.append("versionCode: ").append(info.versionCode).append('\n');
        } catch (Throwable ignored) {
            // Package metadata is optional in a diagnostic report.
        }
        b.append("brand: ").append(Build.BRAND).append('\n');
        b.append("manufacturer: ").append(Build.MANUFACTURER).append('\n');
        b.append("model: ").append(Build.MODEL).append('\n');
        b.append("device: ").append(Build.DEVICE).append('\n');
        b.append("product: ").append(Build.PRODUCT).append('\n');
        b.append("hardware: ").append(Build.HARDWARE).append('\n');
        b.append("release: ").append(Build.VERSION.RELEASE).append('\n');
        b.append("sdk: ").append(Build.VERSION.SDK_INT).append('\n');
        b.append("display: ").append(Build.DISPLAY).append('\n');
        b.append("fingerprint: ").append(Build.FINGERPRINT).append('\n');
        b.append("abis: ").append(Arrays.toString(Build.SUPPORTED_ABIS)).append('\n');
        ActivityManager am =
                (ActivityManager) context.getSystemService(Context.ACTIVITY_SERVICE);
        if (am != null) {
            ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
            am.getMemoryInfo(memory);
            b.append("totalMem: ").append(memory.totalMem).append('\n');
            b.append("availMem: ").append(memory.availMem).append('\n');
            b.append("lowMemory: ").append(memory.lowMemory).append('\n');
        }
        b.append("===== end device =====\n");
        return b.toString();
    }

    private static void writeAppend(File file, String text) throws IOException {
        try (FileOutputStream out = new FileOutputStream(file, true)) {
            out.write(text.getBytes(StandardCharsets.UTF_8));
            out.flush();
        }
    }

    /** App-private copy: the native exporter folds this into the Download log. */
    private static void appendExtra(String text) {
        synchronized (LOCK) {
            try {
                if (!sWroteDeviceInfo) {
                    writeAppend(sExtraFile, deviceInfo(sContext));
                    sWroteDeviceInfo = true;
                }
                if (sExtraFile.length() > MAX_EXTRA_BYTES) {
                    File old = new File(sExtraFile.getPath() + ".old");
                    old.delete();
                    sExtraFile.renameTo(old);
                }
                writeAppend(sExtraFile, text);
            } catch (Throwable ignored) {
                // No storage access: the native exporter will retry next time.
            }
        }
    }

    /** Immediate copy for paths where the native exporter will not run. */
    private static void appendDownload(String text) {
        synchronized (LOCK) {
            try {
                File file = new File(DOWNLOAD_DIR, sDownloadName);
                if (file.exists() && file.length() > MAX_DOWNLOAD_BYTES)
                    return;
                writeAppend(file, text);
            } catch (Throwable ignored) {
                // MANAGE_EXTERNAL_STORAGE may not have been granted yet.
            }
        }
    }

    private static String format(String kind, Thread thread, Throwable error) {
        StringWriter sw = new StringWriter();
        PrintWriter pw = new PrintWriter(sw);
        pw.println("===== " + kind + " =====");
        pw.println("time: " + new Date());
        pw.println("thread: " + thread.getName()
                + " id=" + thread.getId()
                + " priority=" + thread.getPriority());
        pw.println("exception: " + error);
        error.printStackTrace(pw);
        pw.println("===== end " + kind + " =====");
        pw.flush();
        return sw.toString();
    }

    private static final class JavaCrashHandler
            implements Thread.UncaughtExceptionHandler {
        private final Thread.UncaughtExceptionHandler previous;

        JavaCrashHandler(Thread.UncaughtExceptionHandler p) {
            previous = p;
        }

        @Override
        public void uncaughtException(Thread thread, Throwable error) {
            try {
                String text = format("Java crash", thread, error);
                appendExtra(text);
                appendDownload(text);
            } catch (Throwable ignored) {
                // Keep the original failure as the process exit cause.
            }
            if (previous != null) {
                try {
                    previous.uncaughtException(thread, error);
                    return;
                } catch (Throwable ignored) {
                    // Fall through to the explicit kill below.
                }
            }
            Process.killProcess(Process.myPid());
            System.exit(10);
        }
    }

    private static void startAnrWatchdog() {
        final Handler main = new Handler(Looper.getMainLooper());
        final long[] lastPong = { SystemClock.uptimeMillis() };
        final Runnable ping = new Runnable() {
            @Override
            public void run() {
                lastPong[0] = SystemClock.uptimeMillis();
                main.postDelayed(this, 1000L);
            }
        };
        main.post(ping);

        Thread watchdog = new Thread(() -> {
            long lastDump = 0L;
            for (;;) {
                try {
                    Thread.sleep(2000L);
                } catch (InterruptedException e) {
                    return;
                }
                long now = SystemClock.uptimeMillis();
                long blocked = now - lastPong[0];
                if (blocked >= ANR_THRESHOLD_MS
                        && now - lastDump >= ANR_COOLDOWN_MS) {
                    lastDump = now;
                    String text = dumpThreads(
                            "ANR watchdog (main blocked " + blocked + "ms)");
                    appendExtra(text);
                    appendDownload(text);
                }
            }
        }, "wc3-anr-watchdog");
        watchdog.setDaemon(true);
        watchdog.start();
    }

    private static String dumpThreads(String title) {
        StringWriter sw = new StringWriter();
        PrintWriter pw = new PrintWriter(sw);
        pw.println("===== " + title + " =====");
        pw.println("time: " + new Date());
        Map<Thread, StackTraceElement[]> threads = Thread.getAllStackTraces();
        for (Map.Entry<Thread, StackTraceElement[]> entry : threads.entrySet()) {
            Thread thread = entry.getKey();
            pw.println("--- " + thread.getName()
                    + " id=" + thread.getId()
                    + " state=" + thread.getState() + " ---");
            for (StackTraceElement frame : entry.getValue())
                pw.println("    " + frame);
        }
        pw.println("===== end " + title + " =====");
        pw.flush();
        return sw.toString();
    }

    private static void collectPreviousExits() {
        if (Build.VERSION.SDK_INT < 30)
            return;
        try {
            collectPreviousExitsApi30();
        } catch (Throwable ignored) {
            // Historical exit data is best-effort.
        }
    }

    @RequiresApi(30)
    private static void collectPreviousExitsApi30() {
        ActivityManager am =
                (ActivityManager) sContext.getSystemService(Context.ACTIVITY_SERVICE);
        if (am == null)
            return;
        SharedPreferences prefs =
                sContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        long last = prefs.getLong(KEY_LAST_EXIT, 0L);
        List<ApplicationExitInfo> exits;
        try {
            exits = am.getHistoricalProcessExitReasons(
                    sContext.getPackageName(), 0, 10);
        } catch (Throwable t) {
            return;
        }
        if (exits == null || exits.isEmpty())
            return;

        StringBuilder out = new StringBuilder();
        long newest = last;
        int count = 0;
        for (ApplicationExitInfo info : exits) {
            long timestamp = info.getTimestamp();
            if (timestamp <= last || !interesting(info.getReason()))
                continue;
            if (count++ >= 5)
                break;
            out.append(formatExit(info));
            newest = Math.max(newest, timestamp);
        }
        if (count == 0)
            return;

        String text = out.toString();
        appendExtra(text);
        appendDownload(text);
        prefs.edit().putLong(KEY_LAST_EXIT, newest).apply();
    }

    private static boolean interesting(int reason) {
        return reason == ApplicationExitInfo.REASON_CRASH
                || reason == ApplicationExitInfo.REASON_CRASH_NATIVE
                || reason == ApplicationExitInfo.REASON_ANR
                || reason == ApplicationExitInfo.REASON_LOW_MEMORY
                || reason == ApplicationExitInfo.REASON_SIGNALED
                || reason == ApplicationExitInfo.REASON_INITIALIZATION_FAILURE
                || reason == ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE
                || reason == ApplicationExitInfo.REASON_DEPENDENCY_DIED;
    }

    @RequiresApi(30)
    private static String formatExit(ApplicationExitInfo info) {
        StringBuilder b = new StringBuilder();
        b.append("===== previous process exit =====\n");
        b.append("time: ").append(new Date(info.getTimestamp())).append('\n');
        b.append("reason: ").append(info.getReason())
                .append(" (").append(reasonName(info.getReason())).append(")\n");
        b.append("description: ").append(info.getDescription()).append('\n');
        b.append("status: ").append(info.getStatus()).append('\n');
        b.append("importance: ").append(info.getImportance()).append('\n');
        b.append("rss: ").append(info.getRss())
                .append(" pss: ").append(info.getPss()).append('\n');

        InputStream in = null;
        try {
            in = info.getTraceInputStream();
            if (in == null) {
                b.append("trace: (not available)\n");
            } else {
                b.append("trace:\n");
                byte[] buffer = new byte[8192];
                int total = 0;
                int n;
                while (total < 1024 * 1024 && (n = in.read(buffer)) != -1) {
                    b.append(new String(buffer, 0, n, StandardCharsets.UTF_8));
                    total += n;
                }
                b.append('\n');
            }
        } catch (Throwable t) {
            b.append("trace error: ").append(t).append('\n');
        } finally {
            if (in != null) {
                try {
                    in.close();
                } catch (IOException ignored) {
                    // Nothing else can be done for a diagnostic stream.
                }
            }
        }
        b.append("===== end previous process exit =====\n");
        return b.toString();
    }

    private static String reasonName(int reason) {
        switch (reason) {
            case ApplicationExitInfo.REASON_CRASH: return "CRASH";
            case ApplicationExitInfo.REASON_CRASH_NATIVE: return "CRASH_NATIVE";
            case ApplicationExitInfo.REASON_ANR: return "ANR";
            case ApplicationExitInfo.REASON_LOW_MEMORY: return "LOW_MEMORY";
            case ApplicationExitInfo.REASON_SIGNALED: return "SIGNALED";
            case ApplicationExitInfo.REASON_INITIALIZATION_FAILURE:
                return "INITIALIZATION_FAILURE";
            case ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE:
                return "EXCESSIVE_RESOURCE_USAGE";
            case ApplicationExitInfo.REASON_DEPENDENCY_DIED:
                return "DEPENDENCY_DIED";
            default: return "OTHER";
        }
    }
}

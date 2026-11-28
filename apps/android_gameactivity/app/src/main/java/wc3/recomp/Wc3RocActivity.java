package wc3.recomp;

import android.os.Bundle;

import wc3.recomp.launch.GameMode;

/**
 * Reign of Chaos launcher.
 *
 * <p>The Windows Reign of Chaos launcher starts {@code war3.exe} with
 * {@code -classic}; this activity selects that mode before GameActivity starts
 * the native thread.  It runs in its own Android process so it never shares a
 * live guest with the Frozen Throne activity.</p>
 */
public final class Wc3RocActivity extends Wc3GameActivity {
    @Override
    protected GameMode hostGameMode() {
        return GameMode.ROC;
    }

    @Override
    protected void onCreate(final Bundle savedInstanceState) {
        // RoC uses <state>/roc as its state dir; the native exporter reads
        // wc3_diag_extra.txt from that same directory.
        CrashDiagnostics.install(this, "roc");
        setGameMode("roc");
        super.onCreate(savedInstanceState);
    }
}

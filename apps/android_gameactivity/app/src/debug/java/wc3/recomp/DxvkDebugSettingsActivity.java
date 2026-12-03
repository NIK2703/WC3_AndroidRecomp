package wc3.recomp;

import android.os.Bundle;
import android.widget.Button;
import android.widget.Toast;

import androidx.appcompat.app.AppCompatActivity;
import androidx.appcompat.widget.SwitchCompat;

/**
 * Debug-only DXVK diagnostics screen.
 *
 * <p>Reached from the static shortcut on either game icon.  The values are
 * written to the app-private {@code wc3_debug} preferences and applied by
 * {@link DxvkDebugBridge}; the release APK contains neither this screen nor
 * the preference keys.</p>
 */
public final class DxvkDebugSettingsActivity extends AppCompatActivity {
    private SwitchCompat verboseTraceSwitch;
    private SwitchCompat pipelineFallbackSwitch;
    private boolean binding;

    @Override
    protected void onCreate(final Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_dxvk_debug_settings);

        verboseTraceSwitch = findViewById(R.id.dxvk_verbose_trace_switch);
        pipelineFallbackSwitch =
                findViewById(R.id.dxvk_pipeline_fallback_switch);
        final Button resetButton = findViewById(R.id.dxvk_debug_reset);

        bind();
        verboseTraceSwitch.setOnCheckedChangeListener(
                (buttonView, isChecked) -> save());
        pipelineFallbackSwitch.setOnCheckedChangeListener(
                (buttonView, isChecked) -> save());
        resetButton.setOnClickListener(view -> {
            binding = true;
            verboseTraceSwitch.setChecked(
                    DxvkDebugBridge.DEFAULT_VERBOSE_TRACE);
            pipelineFallbackSwitch.setChecked(
                    DxvkDebugBridge.DEFAULT_PIPELINE_FALLBACK);
            binding = false;
            save();
        });
    }

    private void bind() {
        binding = true;
        verboseTraceSwitch.setChecked(DxvkDebugBridge.verboseTrace(this));
        pipelineFallbackSwitch.setChecked(
                DxvkDebugBridge.pipelineFallback(this));
        binding = false;
    }

    private void save() {
        if (binding) return;
        DxvkDebugBridge.save(
                this,
                verboseTraceSwitch.isChecked(),
                pipelineFallbackSwitch.isChecked());
        Toast.makeText(this, R.string.dxvk_debug_applied,
                Toast.LENGTH_SHORT).show();
    }
}

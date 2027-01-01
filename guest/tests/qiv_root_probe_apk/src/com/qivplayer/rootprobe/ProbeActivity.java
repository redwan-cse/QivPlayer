// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.rootprobe;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.util.Log;
import android.widget.TextView;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

/**
 * Harmless first-party G0 probe fixture for verifying Magisk Superuser default-deny,
 * explicit pre-grant, revocation, and optional marker file visibility from an ordinary
 * unprivileged app UID. Never bundled into Stock or product builds.
 */
public final class ProbeActivity extends Activity {
    private static final String TAG = "QivRootProbe";
    private static final long CMD_TIMEOUT_MS = 5000L;
    private static final int MAX_OUTPUT_BYTES = 1024;
    private static final String ALLOWED_MARKER_PATH = "/system/etc/qiv_root_probe_marker";

    private TextView statusView;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        statusView = new TextView(this);
        statusView.setPadding(24, 24, 24, 24);
        statusView.setText("QivRootProbe running...");
        setContentView(statusView);
        handleProbeIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleProbeIntent(intent);
    }

    private void handleProbeIntent(Intent intent) {
        final String mode = (intent != null && intent.hasExtra("mode"))
                ? intent.getStringExtra("mode")
                : "su";
        final String pkg = getPackageName();
        new Thread(() -> {
            String summary;
            if ("marker".equals(mode)) {
                summary = checkMarkerFile(pkg);
            } else {
                summary = checkSuId(pkg);
            }
            writeResultFile(summary);
            Log.i(TAG, summary);
            final String display = summary;
            runOnUiThread(() -> statusView.setText(display));
        }, "qiv-root-probe").start();
    }

    private static String checkSuId(String pkg) {
        try {
            Process proc = new ProcessBuilder("su", "-c", "id")
                    .redirectErrorStream(true)
                    .start();
            boolean finished = proc.waitFor(CMD_TIMEOUT_MS, TimeUnit.MILLISECONDS);
            if (!finished) {
                proc.destroyForcibly();
                return "pkg=" + pkg + " mode=su rc=-2 out=TIMEOUT";
            }
            String out = sanitize(readBounded(proc.getInputStream()));
            int rc = proc.exitValue();
            return "pkg=" + pkg + " mode=su rc=" + rc + " out=" + out;
        } catch (IOException | InterruptedException exc) {
            return "pkg=" + pkg + " mode=su rc=-1 out=" + sanitize(exc.getClass().getSimpleName());
        }
    }

    private static String checkMarkerFile(String pkg) {
        File marker = new File(ALLOWED_MARKER_PATH);
        if (!marker.isFile()) {
            return "pkg=" + pkg + " mode=marker rc=2 out=ABSENT";
        }
        try {
            byte[] raw = Files.readAllBytes(marker.toPath());
            int len = Math.min(raw.length, 128);
            String val = sanitize(new String(raw, 0, len, StandardCharsets.UTF_8));
            return "pkg=" + pkg + " mode=marker rc=0 out=" + val;
        } catch (IOException exc) {
            return "pkg=" + pkg + " mode=marker rc=1 out=" + sanitize(exc.getClass().getSimpleName());
        }
    }

    private void writeResultFile(String summary) {
        File outFile = new File(getFilesDir(), "probe_result.txt");
        try (FileOutputStream fos = new FileOutputStream(outFile, false)) {
            fos.write((summary + "\n").getBytes(StandardCharsets.UTF_8));
        } catch (IOException exc) {
            Log.w(TAG, "writeResultFile failed: " + exc.getClass().getSimpleName());
        }
    }

    private static String readBounded(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[256];
        int total = 0;
        int n;
        while (total < MAX_OUTPUT_BYTES && (n = in.read(buf, 0, Math.min(buf.length, MAX_OUTPUT_BYTES - total))) > 0) {
            out.write(buf, 0, n);
            total += n;
        }
        return out.toString(StandardCharsets.UTF_8.name());
    }

    private static String sanitize(String raw) {
        if (raw == null) {
            return "";
        }
        String single = raw.replace('\r', ' ').replace('\n', ' ').trim();
        return single.length() > 160 ? single.substring(0, 160) : single;
    }
}

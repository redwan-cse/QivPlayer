// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.halprobe;

import android.app.Activity;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.MediaRecorder;
import android.os.Bundle;
import android.os.PerformanceHintManager;
import android.os.PowerManager;
import android.os.Process;
import android.util.Log;
import android.view.Display;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

public final class MainActivity extends Activity {
    private static final String TAG = "QivHalProbe";

    static {
        System.loadLibrary("qiv_hal_probe_jni");
    }

    private static native String nativeProbeAaudioFast();
    private static native String nativeProbeRawAudioDenied();
    private static native String nativeProbeAsgVblank();
    private static native String nativeProbeMemtrackDenied();

    private volatile boolean mStopped = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        final String mode = getIntent() != null && getIntent().getStringExtra("mode") != null
                ? getIntent().getStringExtra("mode")
                : "all";
        new Thread(() -> {
            if ("sensors".equals(mode) || "all".equals(mode)) {
                runSensorsProbe();
            }
            if ("audio".equals(mode) || "all".equals(mode)) {
                runAudioProbe();
            }
            if ("mic_hold".equals(mode)) {
                runMicHoldProbe();
            }
            if ("display_thermal_power".equals(mode) || "display_hold".equals(mode)) {
                runDisplayThermalPowerProbe();
            }
            if ("vblank_only".equals(mode)) {
                nativeProbeAsgVblank();
            }
            if ("memtrack_denied".equals(mode)) {
                nativeProbeMemtrackDenied();
            }
            if ("display_hold".equals(mode)) {
                Log.i(TAG, "QIV_HAL_PROBE_HOLD_READY pid=" + Process.myPid());
                final long endMs = System.currentTimeMillis() + 30000L;
                while (!mStopped && System.currentTimeMillis() < endMs) {
                    try {
                        Thread.sleep(100L);
                    } catch (InterruptedException ignored) {
                        break;
                    }
                }
            }
            Log.i(TAG, "QIV_HAL_PROBE_DONE mode=" + mode);
            runOnUiThread(this::finish);
        }, "QivHalProbeWorker").start();
    }

    @Override
    protected void onDestroy() {
        mStopped = true;
        super.onDestroy();
    }

    private static double computeStddev(List<Float> vals) {
        if (vals.size() < 2) {
            return 0.0;
        }
        double sum = 0.0;
        for (float v : vals) {
            sum += v;
        }
        final double mean = sum / vals.size();
        double acc = 0.0;
        for (float v : vals) {
            final double d = v - mean;
            acc += d * d;
        }
        return Math.sqrt(acc / vals.size());
    }

    private void runSensorsProbe() {
        final SensorManager sm = (SensorManager) getSystemService(SENSOR_SERVICE);
        if (sm == null) {
            Log.e(TAG, "QIV_HAL_PROBE_SENSORS error=no_sensor_manager");
            return;
        }

        final Sensor accel = sm.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
        final Sensor gyro = sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        final Sensor mag = sm.getDefaultSensor(Sensor.TYPE_MAGNETIC_FIELD);
        final Sensor prox = sm.getDefaultSensor(Sensor.TYPE_PROXIMITY);
        final int fusedCount =
                (sm.getDefaultSensor(Sensor.TYPE_GRAVITY) != null ? 1 : 0)
                + (sm.getDefaultSensor(Sensor.TYPE_LINEAR_ACCELERATION) != null ? 1 : 0)
                + (sm.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR) != null ? 1 : 0);

        final List<Float> accelX = new ArrayList<>();
        final List<Float> accelMag = new ArrayList<>();
        final List<Float> gyroX = new ArrayList<>();
        final List<Float> magMag = new ArrayList<>();
        final float[] proxVal = new float[] { -1.0f };

        final SensorEventListener listener = new SensorEventListener() {
            @Override
            public void onSensorChanged(SensorEvent event) {
                if (event == null || event.values == null) return;
                synchronized (accelX) {
                    switch (event.sensor.getType()) {
                        case Sensor.TYPE_ACCELEROMETER:
                            if (event.values.length >= 3 && accelX.size() < 64) {
                                accelX.add(event.values[0]);
                                final float m = (float) Math.sqrt(
                                        event.values[0] * event.values[0]
                                        + event.values[1] * event.values[1]
                                        + event.values[2] * event.values[2]);
                                accelMag.add(m);
                            }
                            break;
                        case Sensor.TYPE_GYROSCOPE:
                            if (event.values.length >= 3 && gyroX.size() < 64) {
                                gyroX.add(event.values[0]);
                            }
                            break;
                        case Sensor.TYPE_MAGNETIC_FIELD:
                            if (event.values.length >= 3 && magMag.size() < 64) {
                                final float m = (float) Math.sqrt(
                                        event.values[0] * event.values[0]
                                        + event.values[1] * event.values[1]
                                        + event.values[2] * event.values[2]);
                                magMag.add(m);
                            }
                            break;
                        case Sensor.TYPE_PROXIMITY:
                            if (event.values.length >= 1) {
                                proxVal[0] = event.values[0];
                            }
                            break;
                        default:
                            break;
                    }
                }
            }

            @Override
            public void onAccuracyChanged(Sensor sensor, int accuracy) {}
        };

        if (accel != null) sm.registerListener(listener, accel, SensorManager.SENSOR_DELAY_GAME);
        if (gyro != null) sm.registerListener(listener, gyro, SensorManager.SENSOR_DELAY_GAME);
        if (mag != null) sm.registerListener(listener, mag, SensorManager.SENSOR_DELAY_GAME);
        if (prox != null) sm.registerListener(listener, prox, SensorManager.SENSOR_DELAY_NORMAL);

        final long deadline = System.currentTimeMillis() + 3000L;
        while (System.currentTimeMillis() < deadline) {
            synchronized (accelX) {
                if (accelX.size() >= 30 && gyroX.size() >= 30 && magMag.size() >= 25 && proxVal[0] >= 0.0f) {
                    break;
                }
            }
            try {
                Thread.sleep(25L);
            } catch (InterruptedException ignored) {
                break;
            }
        }
        sm.unregisterListener(listener);

        double aStd, gStd, mMean = 0.0, aMean = 0.0;
        int aN, gN, mN;
        float pOut;
        synchronized (accelX) {
            aN = accelX.size();
            gN = gyroX.size();
            mN = magMag.size();
            aStd = computeStddev(accelX);
            gStd = computeStddev(gyroX);
            for (float v : accelMag) aMean += v;
            if (!accelMag.isEmpty()) aMean /= accelMag.size();
            for (float v : magMag) mMean += v;
            if (!magMag.isEmpty()) mMean /= magMag.size();
            pOut = proxVal[0];
        }

        Log.i(TAG, String.format(Locale.US,
                "QIV_HAL_PROBE_SENSORS accel_n=%d accel_mag=%.3f accel_std=%.6f gyro_n=%d gyro_std=%.6f mag_n=%d mag_mag=%.2f prox=%.2f fused=%d",
                aN, aMean, aStd, gN, gStd, mN, mMean, pOut, fusedCount));
    }

    private void runAudioProbe() {
        nativeProbeRawAudioDenied();
        nativeProbeAaudioFast();

        final int sr = 48000;
        final int minBuf = AudioRecord.getMinBufferSize(
                sr, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        final int bufBytes = Math.max(minBuf, sr / 5 * 2);
        AudioRecord rec = null;
        try {
            rec = new AudioRecord(
                    MediaRecorder.AudioSource.MIC,
                    sr,
                    AudioFormat.CHANNEL_IN_MONO,
                    AudioFormat.ENCODING_PCM_16BIT,
                    bufBytes);
            if (rec.getState() != AudioRecord.STATE_INITIALIZED) {
                Log.e(TAG, "QIV_HAL_PROBE_MIC_CAPTURE error=not_initialized");
                return;
            }
            rec.startRecording();
            final short[] samples = new short[14400]; // 300 ms @ 48 kHz mono
            int total = 0;
            final long deadline = System.currentTimeMillis() + 3000L;
            while (total < samples.length && System.currentTimeMillis() < deadline) {
                final int n = rec.read(samples, total, samples.length - total);
                if (n > 0) {
                    total += n;
                } else {
                    break;
                }
            }
            rec.stop();

            // Skip first 480 samples (10 ms startup ramp) when computing RMS and zero-crossing rate.
            final int startIdx = Math.min(480, total);
            double sumSq = 0.0;
            int peak = 0;
            int zeroCrossings = 0;
            int prevSign = 0;
            final int used = Math.max(1, total - startIdx);
            for (int i = startIdx; i < total; ++i) {
                final int v = samples[i];
                final double norm = v / 32768.0;
                sumSq += norm * norm;
                final int av = Math.abs(v);
                if (av > peak) peak = av;
                final int sign = v > 128 ? 1 : (v < -128 ? -1 : 0);
                if (sign != 0) {
                    if (prevSign != 0 && sign != prevSign) {
                        ++zeroCrossings;
                    }
                    prevSign = sign;
                }
            }
            final double rms = Math.sqrt(sumSq / used);
            final double durationSec = used / (double) sr;
            final double zcHz = durationSec > 0.0 ? (zeroCrossings / (2.0 * durationSec)) : 0.0;
            Log.i(TAG, String.format(Locale.US,
                    "QIV_HAL_PROBE_MIC_CAPTURE frames=%d rms=%.4f peak=%d zc_hz=%.1f",
                    total, rms, peak, zcHz));
        } catch (Throwable t) {
            Log.e(TAG, "QIV_HAL_PROBE_MIC_CAPTURE error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        } finally {
            if (rec != null) {
                try { rec.release(); } catch (Throwable ignored) {}
            }
        }
    }

    private void runMicHoldProbe() {
        final int sr = 48000;
        final int minBuf = AudioRecord.getMinBufferSize(
                sr, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        final int bufBytes = Math.max(minBuf, 4800 * 2);
        AudioRecord rec = null;
        try {
            rec = new AudioRecord(
                    MediaRecorder.AudioSource.MIC,
                    sr,
                    AudioFormat.CHANNEL_IN_MONO,
                    AudioFormat.ENCODING_PCM_16BIT,
                    bufBytes);
            if (rec.getState() != AudioRecord.STATE_INITIALIZED) {
                Log.e(TAG, "QIV_HAL_PROBE_MIC_HOLD error=not_initialized");
                return;
            }
            rec.startRecording();
            Log.i(TAG, "QIV_HAL_PROBE_MIC_HOLD_STARTED");
            final short[] buf = new short[960];
            final long endMs = System.currentTimeMillis() + 8000L;
            while (System.currentTimeMillis() < endMs) {
                final int n = rec.read(buf, 0, buf.length);
                if (n <= 0) {
                    break;
                }
            }
            rec.stop();
        } catch (Throwable ignored) {
        } finally {
            if (rec != null) {
                try { rec.release(); } catch (Throwable ignored) {}
            }
        }
    }

    private void runDisplayThermalPowerProbe() {
        try {
            final Display display = getDisplay();
            if (display != null) {
                final Display.Mode active = display.getMode();
                final Display.Mode[] modes = display.getSupportedModes();
                final StringBuilder sb = new StringBuilder();
                for (int i = 0; i < modes.length; ++i) {
                    if (i > 0) sb.append(',');
                    sb.append(modes[i].getPhysicalWidth())
                      .append('x')
                      .append(modes[i].getPhysicalHeight())
                      .append('@')
                      .append(Math.round(modes[i].getRefreshRate()));
                }
                Log.i(TAG, String.format(Locale.US,
                        "QIV_HAL_PROBE_DISPLAY active=%dx%d@%d count=%d modes=%s",
                        active.getPhysicalWidth(), active.getPhysicalHeight(),
                        Math.round(active.getRefreshRate()), modes.length, sb.toString()));
            } else {
                Log.e(TAG, "QIV_HAL_PROBE_DISPLAY error=null_display");
            }
        } catch (Throwable t) {
            Log.e(TAG, "QIV_HAL_PROBE_DISPLAY error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        }

        try {
            final PowerManager pm = (PowerManager) getSystemService(POWER_SERVICE);
            if (pm != null) {
                final float headroom = pm.getThermalHeadroom(10);
                final int status = pm.getCurrentThermalStatus();
                Log.i(TAG, String.format(Locale.US,
                        "QIV_HAL_PROBE_THERMAL headroom=%s status=%d",
                        Float.isNaN(headroom) ? "NaN" : String.format(Locale.US, "%.4f", headroom),
                        status));
            } else {
                Log.e(TAG, "QIV_HAL_PROBE_THERMAL error=null_power_manager");
            }
        } catch (Throwable t) {
            Log.e(TAG, "QIV_HAL_PROBE_THERMAL error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        }

        try {
            final PerformanceHintManager phm = getSystemService(PerformanceHintManager.class);
            if (phm != null) {
                final long prefNs = phm.getPreferredUpdateRateNanos();
                int okCycles = 0;
                for (int i = 0; i < 16; ++i) {
                    final PerformanceHintManager.Session s = phm.createHintSession(
                            new int[]{Process.myTid()}, 16666666L);
                    if (s != null) {
                        s.updateTargetWorkDuration(8333333L);
                        s.reportActualWorkDuration(7000000L);
                        s.close();
                        ++okCycles;
                    }
                }
                Log.i(TAG, String.format(Locale.US,
                        "QIV_HAL_PROBE_ADPF preferred_ns=%d session_ok=%d cycles=%d",
                        prefNs, okCycles == 16 ? 1 : 0, okCycles));
            } else {
                Log.e(TAG, "QIV_HAL_PROBE_ADPF error=null_phm");
            }
        } catch (Throwable t) {
            Log.e(TAG, "QIV_HAL_PROBE_ADPF error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        }

        nativeProbeAsgVblank();
    }
}

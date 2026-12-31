// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.halprobe;

import android.app.Activity;
import android.graphics.ImageFormat;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaRecorder;
import android.media.audiofx.AcousticEchoCanceler;
import android.media.audiofx.NoiseSuppressor;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.PerformanceHintManager;
import android.os.PowerManager;
import android.os.Process;
import android.util.Log;
import android.view.Display;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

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
            if ("camera".equals(mode)) {
                runCameraProbe();
            }
            if ("voice_comm".equals(mode)) {
                runVoiceCommProbe();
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

    private void runCameraProbe() {
        final CameraManager cm = (CameraManager) getSystemService(CAMERA_SERVICE);
        if (cm == null) {
            Log.e(TAG, "QIV_HAL_PROBE_CAMERA_CAPS error=no_camera_manager");
            return;
        }
        try {
            final String[] ids = cm.getCameraIdList();
            String backId = "";
            String frontId = "";
            float backMinFocus = 0.0f;
            int backAfModesCount = 0;
            int backOrient = -1;
            int frontOrient = -1;
            for (String id : ids) {
                final CameraCharacteristics ch = cm.getCameraCharacteristics(id);
                final Integer facing = ch.get(CameraCharacteristics.LENS_FACING);
                final Integer orient = ch.get(CameraCharacteristics.SENSOR_ORIENTATION);
                if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK && backId.isEmpty()) {
                    backId = id;
                    final Float mf = ch.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                    backMinFocus = mf != null ? mf : 0.0f;
                    final int[] afm = ch.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
                    backAfModesCount = afm != null ? afm.length : 0;
                    backOrient = orient != null ? orient : -1;
                } else if (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT && frontId.isEmpty()) {
                    frontId = id;
                    frontOrient = orient != null ? orient : -1;
                }
            }
            Log.i(TAG, String.format(Locale.US,
                    "QIV_HAL_PROBE_CAMERA_CAPS count=%d back_id=%s front_id=%s back_min_focus=%.2f back_af_modes=%d back_orient=%d front_orient=%d",
                    ids.length,
                    backId.isEmpty() ? "none" : backId,
                    frontId.isEmpty() ? "none" : frontId,
                    backMinFocus,
                    backAfModesCount,
                    backOrient,
                    frontOrient));
            if (!backId.isEmpty()) {
                probeSingleCamera(cm, backId, "QIV_HAL_PROBE_CAMERA_BACK", true);
            } else {
                Log.e(TAG, "QIV_HAL_PROBE_CAMERA_BACK ok=0 error=no_back_camera");
            }
            if (!frontId.isEmpty()) {
                probeSingleCamera(cm, frontId, "QIV_HAL_PROBE_CAMERA_FRONT", false);
            } else {
                Log.e(TAG, "QIV_HAL_PROBE_CAMERA_FRONT ok=0 error=no_front_camera");
            }
        } catch (Throwable t) {
            Log.e(TAG, "QIV_HAL_PROBE_CAMERA_CAPS error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        }
    }

    private void probeSingleCamera(
            CameraManager cm,
            String cameraId,
            String logPrefix,
            boolean triggerAutofocus) {
        HandlerThread thread = new HandlerThread("QivCamProbe_" + cameraId);
        thread.start();
        Handler handler = new Handler(thread.getLooper());

        final AtomicReference<CameraDevice> devRef = new AtomicReference<>(null);
        final AtomicReference<CameraCaptureSession> sessRef = new AtomicReference<>(null);
        final AtomicInteger frameCount = new AtomicInteger(0);
        final AtomicInteger lastAfState = new AtomicInteger(-1);
        final AtomicBoolean afLocked = new AtomicBoolean(false);
        final double[] lumaStats = new double[]{0.0, 0.0};
        final int[] frameDims = new int[]{0, 0};

        final CountDownLatch openLatch = new CountDownLatch(1);
        final CountDownLatch sessLatch = new CountDownLatch(1);
        final CountDownLatch frameLatch = new CountDownLatch(3);
        final CountDownLatch afLatch = new CountDownLatch(1);

        ImageReader reader = null;
        float minFocus = 0.0f;
        try {
            final CameraCharacteristics ch = cm.getCameraCharacteristics(cameraId);
            final Float mf = ch.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
            minFocus = mf != null ? mf : 0.0f;

            reader = ImageReader.newInstance(640, 480, ImageFormat.YUV_420_888, 3);
            reader.setOnImageAvailableListener(r -> {
                Image img = null;
                try {
                    img = r.acquireLatestImage();
                    if (img != null) {
                        final int w = img.getWidth();
                        final int h = img.getHeight();
                        final Image.Plane yPlane = img.getPlanes()[0];
                        final ByteBuffer buf = yPlane.getBuffer();
                        final int rowStride = yPlane.getRowStride();
                        final int pixelStride = yPlane.getPixelStride();
                        double sum = 0.0;
                        double sumSq = 0.0;
                        long n = 0L;
                        for (int y = 0; y < h; y += 2) {
                            final int rowOff = y * rowStride;
                            for (int x = 0; x < w; x += 2) {
                                final int idx = rowOff + x * pixelStride;
                                if (idx >= 0 && idx < buf.limit()) {
                                    final int v = buf.get(idx) & 0xFF;
                                    sum += v;
                                    sumSq += (double) v * (double) v;
                                    ++n;
                                }
                            }
                        }
                        if (n > 0L) {
                            final double mean = sum / n;
                            final double var = Math.max(0.0, (sumSq / n) - (mean * mean));
                            synchronized (lumaStats) {
                                lumaStats[0] = mean;
                                lumaStats[1] = Math.sqrt(var);
                                frameDims[0] = w;
                                frameDims[1] = h;
                            }
                        }
                        frameCount.incrementAndGet();
                        frameLatch.countDown();
                    }
                } catch (Throwable ignored) {
                } finally {
                    if (img != null) {
                        try { img.close(); } catch (Throwable ignored) {}
                    }
                }
            }, handler);

            cm.openCamera(cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    devRef.set(camera);
                    openLatch.countDown();
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    camera.close();
                    openLatch.countDown();
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    camera.close();
                    openLatch.countDown();
                }
            }, handler);

            if (!openLatch.await(5, TimeUnit.SECONDS) || devRef.get() == null) {
                Log.e(TAG, logPrefix + " ok=0 error=open_timeout");
                return;
            }

            final CameraDevice cam = devRef.get();
            final ImageReader finalReader = reader;
            cam.createCaptureSession(
                    Collections.singletonList(finalReader.getSurface()),
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession session) {
                            sessRef.set(session);
                            sessLatch.countDown();
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession session) {
                            sessLatch.countDown();
                        }
                    },
                    handler);

            if (!sessLatch.await(5, TimeUnit.SECONDS) || sessRef.get() == null) {
                Log.e(TAG, logPrefix + " ok=0 error=session_failed");
                return;
            }

            final CameraCaptureSession sess = sessRef.get();
            final AtomicInteger afRetries = new AtomicInteger(0);
            final CaptureRequest.Builder previewReq = cam.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            previewReq.addTarget(finalReader.getSurface());
            previewReq.set(
                    CaptureRequest.CONTROL_AF_MODE,
                    triggerAutofocus
                            ? CaptureRequest.CONTROL_AF_MODE_AUTO
                            : CaptureRequest.CONTROL_AF_MODE_OFF);
            previewReq.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);

            final CaptureRequest.Builder afReq = cam.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            afReq.addTarget(finalReader.getSurface());
            afReq.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO);
            afReq.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
            final CaptureRequest afTriggerRequest = afReq.build();

            final CameraCaptureSession.CaptureCallback cb = new CameraCaptureSession.CaptureCallback() {
                @Override
                public void onCaptureCompleted(
                        CameraCaptureSession session,
                        CaptureRequest request,
                        TotalCaptureResult result) {
                    final Integer af = result.get(CaptureResult.CONTROL_AF_STATE);
                    if (af != null) {
                        lastAfState.set(af);
                        if (af == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED ||
                                af == CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED) {
                            afLocked.set(true);
                            afLatch.countDown();
                        } else if (triggerAutofocus &&
                                af == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED &&
                                !afLocked.get() &&
                                afRetries.incrementAndGet() <= 16) {
                            try {
                                session.capture(afTriggerRequest, this, handler);
                            } catch (Throwable ignored) {}
                        }
                    }
                }
            };

            sess.setRepeatingRequest(previewReq.build(), cb, handler);

            if (triggerAutofocus) {
                sess.capture(afTriggerRequest, cb, handler);
                afLatch.await(4, TimeUnit.SECONDS);
            }
            frameLatch.await(4, TimeUnit.SECONDS);

            double mean;
            double std;
            int w;
            int h;
            synchronized (lumaStats) {
                mean = lumaStats[0];
                std = lumaStats[1];
                w = frameDims[0];
                h = frameDims[1];
            }
            final int fc = frameCount.get();
            Log.i(TAG, String.format(Locale.US,
                    "%s ok=%d af_state=%d af_locked=%d min_focus=%.2f frames=%d w=%d h=%d luma_mean=%.2f luma_std=%.2f",
                    logPrefix,
                    fc > 0 ? 1 : 0,
                    lastAfState.get(),
                    afLocked.get() ? 1 : 0,
                    minFocus,
                    fc,
                    w,
                    h,
                    mean,
                    std));
        } catch (Throwable t) {
            Log.e(TAG, logPrefix + " ok=0 error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        } finally {
            final CameraCaptureSession sess = sessRef.getAndSet(null);
            if (sess != null) {
                try { sess.stopRepeating(); } catch (Throwable ignored) {}
                try { sess.close(); } catch (Throwable ignored) {}
            }
            final CameraDevice cam = devRef.getAndSet(null);
            if (cam != null) {
                try { cam.close(); } catch (Throwable ignored) {}
            }
            if (reader != null) {
                try { reader.close(); } catch (Throwable ignored) {}
            }
            thread.quitSafely();
            try { thread.join(1000L); } catch (InterruptedException ignored) {}
        }
    }

    private void runVoiceCommProbe() {
        final int sr = 48000;
        final int minBuf = AudioRecord.getMinBufferSize(
                sr, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        final int bufBytes = Math.max(minBuf, sr / 5 * 2);
        AudioRecord rec = null;
        AcousticEchoCanceler aec = null;
        NoiseSuppressor ns = null;
        final boolean aecAvail = AcousticEchoCanceler.isAvailable();
        final boolean nsAvail = NoiseSuppressor.isAvailable();
        boolean aecOn = false;
        boolean nsOn = false;
        try {
            rec = new AudioRecord(
                    MediaRecorder.AudioSource.VOICE_COMMUNICATION,
                    sr,
                    AudioFormat.CHANNEL_IN_MONO,
                    AudioFormat.ENCODING_PCM_16BIT,
                    bufBytes);
            if (rec.getState() != AudioRecord.STATE_INITIALIZED) {
                Log.e(TAG, "QIV_HAL_PROBE_VOICE_COMM error=not_initialized");
                return;
            }
            final int sessionId = rec.getAudioSessionId();
            if (aecAvail) {
                aec = AcousticEchoCanceler.create(sessionId);
                if (aec != null) {
                    aec.setEnabled(true);
                    aecOn = aec.getEnabled();
                }
            }
            if (nsAvail) {
                ns = NoiseSuppressor.create(sessionId);
                if (ns != null) {
                    ns.setEnabled(true);
                    nsOn = ns.getEnabled();
                }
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

            final int startIdx = Math.min(480, total);
            double sumSq = 0.0;
            int peak = 0;
            final int used = Math.max(1, total - startIdx);
            for (int i = startIdx; i < total; ++i) {
                final int v = samples[i];
                final double norm = v / 32768.0;
                sumSq += norm * norm;
                final int av = Math.abs(v);
                if (av > peak) peak = av;
            }
            final double rms = Math.sqrt(sumSq / used);
            Log.i(TAG, String.format(Locale.US,
                    "QIV_HAL_PROBE_VOICE_COMM aec_avail=%d aec_on=%d ns_avail=%d ns_on=%d samples=%d rms=%.4f peak=%d",
                    aecAvail ? 1 : 0,
                    aecOn ? 1 : 0,
                    nsAvail ? 1 : 0,
                    nsOn ? 1 : 0,
                    total,
                    rms,
                    peak));
        } catch (Throwable t) {
            Log.e(TAG, "QIV_HAL_PROBE_VOICE_COMM error=" + t.getClass().getSimpleName() + ":" + t.getMessage());
        } finally {
            if (aec != null) {
                try { aec.release(); } catch (Throwable ignored) {}
            }
            if (ns != null) {
                try { ns.release(); } catch (Throwable ignored) {}
            }
            if (rec != null) {
                try { rec.release(); } catch (Throwable ignored) {}
            }
        }
    }
}

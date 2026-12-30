// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.videotest;

import android.app.Activity;
import android.content.Intent;
import android.graphics.ImageFormat;
import android.graphics.SurfaceTexture;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.os.Bundle;
import android.util.Log;
import android.view.Surface;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * End-to-end Android 16 MediaCodec verification APK for Phase 7B.5 (/dev/qiv_video).
 * Staged strictly outside system.erofs.img (installed via adb during live WHPX tests).
 */
public final class MainActivity extends Activity {
    private static final String TAG = "QIV_VIDEO_TEST";
    private static final long TIMEOUT_US = 50_000L;

    private static final class EncodedPacket {
        final byte[] data;
        final long ptsUs;
        final int flags;

        EncodedPacket(byte[] data, long ptsUs, int flags) {
            this.data = data;
            this.ptsUs = ptsUs;
            this.flags = flags;
        }
    }

    private static final class EncodedStream {
        final List<EncodedPacket> packets = new ArrayList<>();
        byte[] csd0;
        byte[] csd1;
        long totalBytes;
    }

    private static final class EglSurfaceHelper {
        EGLDisplay display = EGL14.EGL_NO_DISPLAY;
        EGLContext context = EGL14.EGL_NO_CONTEXT;
        EGLSurface surface = EGL14.EGL_NO_SURFACE;

        void init(Surface outSurface) {
            display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
            if (display == EGL14.EGL_NO_DISPLAY) {
                throw new RuntimeException("eglGetDisplay failed");
            }
            int[] ver = new int[2];
            if (!EGL14.eglInitialize(display, ver, 0, ver, 1)) {
                throw new RuntimeException("eglInitialize failed");
            }
            int[] attribs = new int[] {
                EGL14.EGL_RED_SIZE, 8,
                EGL14.EGL_GREEN_SIZE, 8,
                EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                EGL14.EGL_SURFACE_TYPE, outSurface != null ? EGL14.EGL_WINDOW_BIT : EGL14.EGL_PBUFFER_BIT,
                EGL14.EGL_NONE
            };
            EGLConfig[] configs = new EGLConfig[1];
            int[] numCfg = new int[1];
            if (!EGL14.eglChooseConfig(display, attribs, 0, configs, 0, 1, numCfg, 0) || numCfg[0] < 1) {
                throw new RuntimeException("eglChooseConfig failed");
            }
            int[] ctxAttribs = new int[] {
                EGL14.EGL_CONTEXT_CLIENT_VERSION, 2,
                EGL14.EGL_NONE
            };
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT, ctxAttribs, 0);
            if (context == EGL14.EGL_NO_CONTEXT) {
                throw new RuntimeException("eglCreateContext failed");
            }
            if (outSurface != null) {
                surface = EGL14.eglCreateWindowSurface(display, configs[0], outSurface, new int[] {EGL14.EGL_NONE}, 0);
            } else {
                int[] pbufAttribs = new int[] {
                    EGL14.EGL_WIDTH, 16,
                    EGL14.EGL_HEIGHT, 16,
                    EGL14.EGL_NONE
                };
                surface = EGL14.eglCreatePbufferSurface(display, configs[0], pbufAttribs, 0);
            }
            if (surface == EGL14.EGL_NO_SURFACE) {
                throw new RuntimeException("eglCreateSurface failed");
            }
            if (!EGL14.eglMakeCurrent(display, surface, surface, context)) {
                throw new RuntimeException("eglMakeCurrent failed");
            }
        }

        void drawFrame(int idx, int width, int height) {
            GLES20.glViewport(0, 0, width, height);
            GLES20.glDisable(GLES20.GL_SCISSOR_TEST);
            float r = ((idx * 17) % 256) / 255.0f;
            float g = (64 + ((idx * 29) % 192)) / 255.0f;
            float b = (128 + ((idx * 13) % 128)) / 255.0f;
            GLES20.glClearColor(r, g, b, 1.0f);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);

            // Draw a moving animated bar so inter-frame motion stresses encoder & decoder.
            GLES20.glEnable(GLES20.GL_SCISSOR_TEST);
            int barW = Math.max(64, width / 8);
            int barX = (idx * 32) % Math.max(1, width - barW);
            GLES20.glScissor(barX, height / 4, barW, height / 2);
            GLES20.glClearColor(1.0f - r, 1.0f - g, 0.25f, 1.0f);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            GLES20.glDisable(GLES20.GL_SCISSOR_TEST);
            GLES20.glFinish();
            EGL14.eglSwapBuffers(display, surface);
        }

        int createOesTexture() {
            int[] tex = new int[1];
            GLES20.glGenTextures(1, tex, 0);
            GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, tex[0]);
            GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
            GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
            return tex[0];
        }

        int sampleNonBlackOesPixels(int oesTexId) {
            final String vsrc =
                "attribute vec2 aPos;\n" +
                "varying vec2 vUv;\n" +
                "void main() {\n" +
                "  vUv = aPos * 0.5 + 0.5;\n" +
                "  gl_Position = vec4(aPos, 0.0, 1.0);\n" +
                "}\n";
            final String fsrc =
                "#extension GL_OES_EGL_image_external : require\n" +
                "precision mediump float;\n" +
                "uniform samplerExternalOES uTex;\n" +
                "varying vec2 vUv;\n" +
                "void main() {\n" +
                "  gl_FragColor = texture2D(uTex, vUv);\n" +
                "}\n";
            int vs = GLES20.glCreateShader(GLES20.GL_VERTEX_SHADER);
            GLES20.glShaderSource(vs, vsrc);
            GLES20.glCompileShader(vs);
            int fs = GLES20.glCreateShader(GLES20.GL_FRAGMENT_SHADER);
            GLES20.glShaderSource(fs, fsrc);
            GLES20.glCompileShader(fs);
            int prog = GLES20.glCreateProgram();
            GLES20.glAttachShader(prog, vs);
            GLES20.glAttachShader(prog, fs);
            GLES20.glLinkProgram(prog);
            GLES20.glUseProgram(prog);

            GLES20.glViewport(0, 0, 16, 16);
            GLES20.glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
            GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, oesTexId);
            GLES20.glUniform1i(GLES20.glGetUniformLocation(prog, "uTex"), 0);

            float[] quad = new float[] { -1f, -1f, 1f, -1f, -1f, 1f, 1f, 1f };
            java.nio.FloatBuffer vb = java.nio.ByteBuffer.allocateDirect(quad.length * 4)
                .order(java.nio.ByteOrder.nativeOrder()).asFloatBuffer();
            vb.put(quad).position(0);
            int loc = GLES20.glGetAttribLocation(prog, "aPos");
            GLES20.glEnableVertexAttribArray(loc);
            GLES20.glVertexAttribPointer(loc, 2, GLES20.GL_FLOAT, false, 0, vb);
            GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            GLES20.glFinish();

            ByteBuffer pixels = ByteBuffer.allocateDirect(16 * 16 * 4);
            GLES20.glReadPixels(0, 0, 16, 16, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, pixels);
            int nonBlack = 0;
            for (int i = 0; i < 16 * 16; i++) {
                int r = pixels.get(i * 4) & 0xFF;
                int g = pixels.get(i * 4 + 1) & 0xFF;
                int b = pixels.get(i * 4 + 2) & 0xFF;
                if (r > 8 || g > 8 || b > 8) {
                    nonBlack++;
                }
            }
            GLES20.glDisableVertexAttribArray(loc);
            GLES20.glDeleteProgram(prog);
            GLES20.glDeleteShader(vs);
            GLES20.glDeleteShader(fs);
            return nonBlack;
        }

        void release() {
            if (display != EGL14.EGL_NO_DISPLAY) {
                EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                if (surface != EGL14.EGL_NO_SURFACE) {
                    EGL14.eglDestroySurface(display, surface);
                }
                if (context != EGL14.EGL_NO_CONTEXT) {
                    EGL14.eglDestroyContext(display, context);
                }
                EGL14.eglTerminate(display);
            }
            surface = EGL14.EGL_NO_SURFACE;
            context = EGL14.EGL_NO_CONTEXT;
            display = EGL14.EGL_NO_DISPLAY;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent intent = getIntent();
        final String mode = intent != null && intent.getStringExtra("mode") != null
            ? intent.getStringExtra("mode") : "list";
        final String codec = intent != null && intent.getStringExtra("codec") != null
            ? intent.getStringExtra("codec") : "avc";
        final int width = intent != null ? intent.getIntExtra("width", 1920) : 1920;
        final int height = intent != null ? intent.getIntExtra("height", 1080) : 1080;
        final int frames = intent != null ? intent.getIntExtra("frames", 60) : 60;

        new Thread(() -> {
            try {
                switch (mode) {
                    case "list":
                        runListMode();
                        break;
                    case "encode_decode":
                        runEncodeDecodeMode(codec, width, height, frames);
                        break;
                    case "stress_hold":
                        runStressHoldMode(width, height);
                        break;
                    case "sw_fallback":
                        runSwFallbackMode();
                        break;
                    default:
                        Log.e(TAG, "FAIL unknown mode=" + mode);
                        break;
                }
            } catch (Throwable t) {
                Log.e(TAG, "FAIL mode=" + mode + " err=" + t.getClass().getSimpleName() + ": " + t.getMessage(), t);
            }
        }, "QivVideoTestWorker").start();
    }

    private static boolean hasCodec(String exactName) {
        MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        for (MediaCodecInfo info : list.getCodecInfos()) {
            if (exactName.equals(info.getName())) {
                return true;
            }
        }
        return false;
    }

    private static String defaultCodecForMime(String mime, boolean encoder) {
        MediaCodec c = null;
        try {
            c = encoder ? MediaCodec.createEncoderByType(mime) : MediaCodec.createDecoderByType(mime);
            return c.getName();
        } catch (Throwable t) {
            return "NONE";
        } finally {
            if (c != null) {
                try {
                    c.release();
                } catch (Throwable ignored) {}
            }
        }
    }

    private void runListMode() {
        MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        StringBuilder hw = new StringBuilder();
        for (MediaCodecInfo info : list.getCodecInfos()) {
            String name = info.getName();
            if (name.startsWith("c2.qiv.")) {
                if (hw.length() > 0) hw.append(',');
                hw.append(name)
                  .append("(hw=").append(info.isHardwareAccelerated())
                  .append(",vendor=").append(info.isVendor())
                  .append(",enc=").append(info.isEncoder())
                  .append(")");
            }
        }
        String dAvcDec = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_AVC, false);
        String dHevcDec = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_HEVC, false);
        String dVp9Dec = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_VP9, false);
        String dAv1Dec = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_AV1, false);
        String dAvcEnc = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_AVC, true);
        String dHevcEnc = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_HEVC, true);

        Log.i(TAG, "CODECS default_avc_dec=" + dAvcDec
            + " default_hevc_dec=" + dHevcDec
            + " default_vp9_dec=" + dVp9Dec
            + " default_av1_dec=" + dAv1Dec
            + " default_avc_enc=" + dAvcEnc
            + " default_hevc_enc=" + dHevcEnc
            + " hw_list=[" + hw + "]");
    }

    private static EncodedStream encodeWithSurface(
            String codecName, String mime, int width, int height, int fps, int frameCount) throws Exception {
        EncodedStream stream = new EncodedStream();
        MediaCodec enc = MediaCodec.createByCodecName(codecName);
        EglSurfaceHelper egl = new EglSurfaceHelper();
        Surface inSurface = null;
        try {
            MediaFormat fmt = MediaFormat.createVideoFormat(mime, width, height);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, 6_000_000);
            fmt.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
            fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
            enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            inSurface = enc.createInputSurface();
            enc.start();
            egl.init(inSurface);

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long startNs = System.nanoTime();
            for (int i = 0; i < frameCount; i++) {
                egl.drawFrame(i, width, height);
                drainEncoder(enc, info, stream, false);
            }
            enc.signalEndOfInputStream();
            drainEncoder(enc, info, stream, true);
            double elapsedSec = Math.max(0.001, (System.nanoTime() - startNs) / 1e9);
            Log.i(TAG, "ENCODE_OK codec=" + codecName + " size=" + width + "x" + height
                + " packets=" + stream.packets.size() + " bytes=" + stream.totalBytes
                + " fps=" + String.format("%.1f", stream.packets.size() / elapsedSec));
        } finally {
            egl.release();
            if (inSurface != null) {
                inSurface.release();
            }
            try {
                enc.stop();
            } catch (Throwable ignored) {}
            enc.release();
        }
        return stream;
    }

    private static EncodedStream encodeWithByteBufferYuv(
            String codecName, String mime, int width, int height, int fps, int frameCount) throws Exception {
        EncodedStream stream = new EncodedStream();
        MediaCodec enc = MediaCodec.createByCodecName(codecName);
        try {
            MediaFormat fmt = MediaFormat.createVideoFormat(mime, width, height);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, 3_000_000);
            fmt.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
            fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
            enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            enc.start();

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            for (int i = 0; i < frameCount; i++) {
                int inIdx = enc.dequeueInputBuffer(TIMEOUT_US);
                if (inIdx >= 0) {
                    Image img = enc.getInputImage(inIdx);
                    if (img != null) {
                        fillYuvImage(img, i);
                        img.close();
                    }
                    int sz = (width * height * 3) / 2;
                    long pts = i * (1_000_000L / Math.max(1, fps));
                    enc.queueInputBuffer(inIdx, 0, sz, pts, 0);
                }
                drainEncoder(enc, info, stream, false);
            }
            int eosIdx = enc.dequeueInputBuffer(TIMEOUT_US);
            if (eosIdx >= 0) {
                enc.queueInputBuffer(eosIdx, 0, 0, frameCount * 33_333L, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
            }
            drainEncoder(enc, info, stream, true);
            Log.i(TAG, "ENCODE_BB_OK codec=" + codecName + " size=" + width + "x" + height
                + " packets=" + stream.packets.size() + " bytes=" + stream.totalBytes);
        } finally {
            try {
                enc.stop();
            } catch (Throwable ignored) {}
            enc.release();
        }
        return stream;
    }

    private static void fillYuvImage(Image img, int frameIdx) {
        Image.Plane[] planes = img.getPlanes();
        int w = img.getWidth();
        int h = img.getHeight();
        ByteBuffer yBuf = planes[0].getBuffer();
        int yRow = planes[0].getRowStride();
        byte yVal = (byte) (40 + ((frameIdx * 23) % 180));
        byte[] rowBytes = new byte[w];
        for (int x = 0; x < w; x++) {
            rowBytes[x] = (byte) ((yVal + (x / 16)) & 0xFF);
        }
        for (int r = 0; r < h; r++) {
            yBuf.position(r * yRow);
            yBuf.put(rowBytes);
        }
        for (int p = 1; p <= 2; p++) {
            ByteBuffer cBuf = planes[p].getBuffer();
            int cRow = planes[p].getRowStride();
            int cPix = planes[p].getPixelStride();
            byte cVal = (byte) (p == 1 ? (96 + ((frameIdx * 11) % 64)) : (160 - ((frameIdx * 11) % 64)));
            for (int r = 0; r < h / 2; r++) {
                for (int c = 0; c < w / 2; c++) {
                    cBuf.put(r * cRow + c * cPix, cVal);
                }
            }
        }
    }

    private static void drainEncoder(
            MediaCodec enc, MediaCodec.BufferInfo info, EncodedStream stream, boolean endOfStream) {
        int emptyTries = 0;
        while (true) {
            int outIdx = enc.dequeueOutputBuffer(info, endOfStream ? TIMEOUT_US : 10_000L);
            if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (!endOfStream || ++emptyTries >= 40) {
                    break;
                }
            } else if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                MediaFormat ofmt = enc.getOutputFormat();
                ByteBuffer b0 = ofmt.getByteBuffer("csd-0");
                if (b0 != null && b0.remaining() > 0) {
                    stream.csd0 = new byte[b0.remaining()];
                    b0.duplicate().get(stream.csd0);
                }
                ByteBuffer b1 = ofmt.getByteBuffer("csd-1");
                if (b1 != null && b1.remaining() > 0) {
                    stream.csd1 = new byte[b1.remaining()];
                    b1.duplicate().get(stream.csd1);
                }
            } else if (outIdx >= 0) {
                ByteBuffer buf = enc.getOutputBuffer(outIdx);
                if (buf != null && info.size > 0) {
                    byte[] copy = new byte[info.size];
                    buf.position(info.offset);
                    buf.limit(info.offset + info.size);
                    buf.get(copy);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                        if (stream.csd0 == null) {
                            stream.csd0 = copy;
                        }
                    } else {
                        stream.packets.add(new EncodedPacket(copy, info.presentationTimeUs, info.flags));
                        stream.totalBytes += info.size;
                    }
                }
                boolean sawEos = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                enc.releaseOutputBuffer(outIdx, false);
                if (sawEos) {
                    break;
                }
            }
        }
    }

    private static int decodeToSurface(
            String codecName, String mime, int width, int height, EncodedStream stream, int targetFrames) throws Exception {
        if (stream.packets.isEmpty()) {
            throw new RuntimeException("No packets to decode for " + codecName);
        }
        EglSurfaceHelper egl = new EglSurfaceHelper();
        egl.init(null);
        int texId = egl.createOesTexture();
        SurfaceTexture st = new SurfaceTexture(texId);
        st.setDefaultBufferSize(width, height);
        Surface outSurface = new Surface(st);
        MediaCodec dec = MediaCodec.createByCodecName(codecName);
        int decodedCount = 0;
        try {
            MediaFormat fmt = MediaFormat.createVideoFormat(mime, width, height);
            if (stream.csd0 != null) {
                fmt.setByteBuffer("csd-0", ByteBuffer.wrap(stream.csd0));
            }
            if (stream.csd1 != null) {
                fmt.setByteBuffer("csd-1", ByteBuffer.wrap(stream.csd1));
            }
            dec.configure(fmt, outSurface, null, 0);
            dec.start();

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long startNs = System.nanoTime();
            int fed = 0;
            boolean inputDone = false;
            boolean outputDone = false;
            int stallCount = 0;
            while (!outputDone && stallCount < 200) {
                if (!inputDone) {
                    int inIdx = dec.dequeueInputBuffer(10_000L);
                    if (inIdx >= 0) {
                        if (fed < targetFrames) {
                            EncodedPacket pkt = stream.packets.get(fed % stream.packets.size());
                            ByteBuffer inBuf = dec.getInputBuffer(inIdx);
                            inBuf.clear();
                            inBuf.put(pkt.data);
                            long ptsUs = fed * 16_666L; // 60 fps pacing timestamps
                            dec.queueInputBuffer(inIdx, 0, pkt.data.length, ptsUs, pkt.flags & ~MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            fed++;
                        } else {
                            dec.queueInputBuffer(inIdx, 0, 0, fed * 16_666L, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            inputDone = true;
                        }
                    }
                }
                int outIdx = dec.dequeueOutputBuffer(info, 10_000L);
                if (outIdx >= 0) {
                    stallCount = 0;
                    boolean doRender = info.size > 0 || (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) == 0;
                    dec.releaseOutputBuffer(outIdx, doRender);
                    if (doRender) {
                        st.updateTexImage();
                        decodedCount++;
                    }
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                        outputDone = true;
                    }
                } else if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                    if (inputDone) {
                        stallCount++;
                    }
                }
            }
            double elapsedSec = Math.max(0.001, (System.nanoTime() - startNs) / 1e9);
            int nonBlackPx = decodedCount > 0 ? egl.sampleNonBlackOesPixels(texId) : 0;
            Log.i(TAG, "DECODE_SURFACE_OK codec=" + codecName + " size=" + width + "x" + height
                + " decoded=" + decodedCount + " fps=" + String.format("%.1f", decodedCount / elapsedSec)
                + " nonzero_px=" + nonBlackPx);
            if (nonBlackPx <= 0) {
                throw new RuntimeException("Decoded SurfaceTexture was all-black for " + codecName);
            }
        } finally {
            try {
                dec.stop();
            } catch (Throwable ignored) {}
            dec.release();
            outSurface.release();
            st.release();
            egl.release();
        }
        return decodedCount;
    }

    private static int decodeToByteBuffer(
            String codecName, String mime, int width, int height, EncodedStream stream) throws Exception {
        MediaCodec dec = MediaCodec.createByCodecName(codecName);
        int decodedCount = 0;
        int nonZeroLuma = 0;
        try {
            MediaFormat fmt = MediaFormat.createVideoFormat(mime, width, height);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
            if (stream.csd0 != null) {
                fmt.setByteBuffer("csd-0", ByteBuffer.wrap(stream.csd0));
            }
            if (stream.csd1 != null) {
                fmt.setByteBuffer("csd-1", ByteBuffer.wrap(stream.csd1));
            }
            dec.configure(fmt, null, null, 0);
            dec.start();

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            int fed = 0;
            boolean inputDone = false;
            boolean outputDone = false;
            int stalls = 0;
            while (!outputDone && stalls < 150) {
                if (!inputDone) {
                    int inIdx = dec.dequeueInputBuffer(10_000L);
                    if (inIdx >= 0) {
                        if (fed < stream.packets.size()) {
                            EncodedPacket pkt = stream.packets.get(fed);
                            ByteBuffer inBuf = dec.getInputBuffer(inIdx);
                            inBuf.clear();
                            inBuf.put(pkt.data);
                            dec.queueInputBuffer(inIdx, 0, pkt.data.length, fed * 33_333L, 0);
                            fed++;
                        } else {
                            dec.queueInputBuffer(inIdx, 0, 0, fed * 33_333L, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                            inputDone = true;
                        }
                    }
                }
                int outIdx = dec.dequeueOutputBuffer(info, 10_000L);
                if (outIdx >= 0) {
                    stalls = 0;
                    if (info.size > 0) {
                        Image img = dec.getOutputImage(outIdx);
                        if (img != null) {
                            if (img.getFormat() == ImageFormat.YUV_420_888) {
                                ByteBuffer y = img.getPlanes()[0].getBuffer();
                                int sample = Math.min(256, y.remaining());
                                for (int k = 0; k < sample; k++) {
                                    if ((y.get(k) & 0xFF) > 0) {
                                        nonZeroLuma++;
                                    }
                                }
                            }
                            img.close();
                        }
                        decodedCount++;
                    }
                    dec.releaseOutputBuffer(outIdx, false);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                        outputDone = true;
                    }
                } else if (outIdx == MediaCodec.INFO_TRY_AGAIN_LATER && inputDone) {
                    stalls++;
                }
            }
            Log.i(TAG, "DECODE_BB_OK codec=" + codecName + " decoded=" + decodedCount + " nonzero_y=" + nonZeroLuma);
            if (nonZeroLuma <= 0) {
                throw new RuntimeException("Decoded ByteBuffer luma was all-zero for " + codecName);
            }
        } finally {
            try {
                dec.stop();
            } catch (Throwable ignored) {}
            dec.release();
        }
        return decodedCount;
    }

    private void runEncodeDecodeMode(String codec, int width, int height, int frames) throws Exception {
        // 1. H.264 1080p30 Surface GPU encode + 1080p60 Surface GPU decode + ByteBuffer round-trip
        if ("all".equals(codec) || "avc".equals(codec)) {
            EncodedStream avcStream = encodeWithSurface(
                "c2.qiv.avc.encoder", MediaFormat.MIMETYPE_VIDEO_AVC, width, height, 30, 30);
            int avcDecoded = decodeToSurface(
                "c2.qiv.avc.decoder", MediaFormat.MIMETYPE_VIDEO_AVC, width, height, avcStream, frames);
            if (avcStream.packets.size() < 20 || avcDecoded < Math.min(frames, 50)) {
                throw new RuntimeException("AVC round-trip short: enc=" + avcStream.packets.size() + " dec=" + avcDecoded);
            }
            EncodedStream bbStream = encodeWithByteBufferYuv(
                "c2.qiv.avc.encoder", MediaFormat.MIMETYPE_VIDEO_AVC, 640, 360, 30, 6);
            int bbDecoded = decodeToByteBuffer(
                "c2.qiv.avc.decoder", MediaFormat.MIMETYPE_VIDEO_AVC, 640, 360, bbStream);
            if (bbDecoded < 3) {
                throw new RuntimeException("AVC ByteBuffer decode short: " + bbDecoded);
            }
        }

        // 2. HEVC 1080p Surface encode + 1080p60 Surface decode (when host supports HEVC)
        if (("all".equals(codec) || "hevc".equals(codec)) && hasCodec("c2.qiv.hevc.decoder")) {
            String hevcEncName = hasCodec("c2.qiv.hevc.encoder")
                ? "c2.qiv.hevc.encoder" : "c2.android.hevc.encoder";
            int ew = "c2.qiv.hevc.encoder".equals(hevcEncName) ? width : 512;
            int eh = "c2.qiv.hevc.encoder".equals(hevcEncName) ? height : 288;
            EncodedStream hevcStream = "c2.qiv.hevc.encoder".equals(hevcEncName)
                ? encodeWithSurface(hevcEncName, MediaFormat.MIMETYPE_VIDEO_HEVC, ew, eh, 30, 20)
                : encodeWithByteBufferYuv(hevcEncName, MediaFormat.MIMETYPE_VIDEO_HEVC, ew, eh, 30, 8);
            int hevcDecoded = decodeToSurface(
                "c2.qiv.hevc.decoder", MediaFormat.MIMETYPE_VIDEO_HEVC, ew, eh, hevcStream, frames);
            if (hevcDecoded < Math.min(frames, 45)) {
                throw new RuntimeException("HEVC decode short: " + hevcDecoded);
            }
        }

        // 3. VP9 1080p60 Surface hardware decode (encoded cleanly via AOSP c2.android.vp9.encoder)
        if (("all".equals(codec) || "vp9".equals(codec)) && hasCodec("c2.qiv.vp9.decoder")) {
            EncodedStream vp9Stream = encodeWithByteBufferYuv(
                "c2.android.vp9.encoder", MediaFormat.MIMETYPE_VIDEO_VP9, width, height, 30, 6);
            int vp9Decoded = decodeToSurface(
                "c2.qiv.vp9.decoder", MediaFormat.MIMETYPE_VIDEO_VP9, width, height, vp9Stream, frames);
            if (vp9Decoded < Math.min(frames, 45)) {
                throw new RuntimeException("VP9 decode short: " + vp9Decoded);
            }
        }

        // 4. AV1 Surface hardware decode (when host GPU advertises D3D11VA AV1 profile & c2.android.av1.encoder exists)
        if (("all".equals(codec) || "av1".equals(codec)) &&
            hasCodec("c2.qiv.av1.decoder") && hasCodec("c2.android.av1.encoder")) {
            EncodedStream av1Stream = encodeWithByteBufferYuv(
                "c2.android.av1.encoder", MediaFormat.MIMETYPE_VIDEO_AV1, 640, 360, 30, 4);
            int av1Decoded = decodeToSurface(
                "c2.qiv.av1.decoder", MediaFormat.MIMETYPE_VIDEO_AV1, 640, 360, av1Stream, 15);
            if (av1Decoded < 10) {
                throw new RuntimeException("AV1 decode short: " + av1Decoded);
            }
        }

        Log.i(TAG, "ENCODE_DECODE_PASS codec=" + codec + " size=" + width + "x" + height + " frames=" + frames);
    }

    private void runStressHoldMode(int width, int height) throws Exception {
        // Hold active hardware encoder + decoder sessions open until killed by SIGKILL test.
        EncodedStream avcStream = encodeWithSurface(
            "c2.qiv.avc.encoder", MediaFormat.MIMETYPE_VIDEO_AVC, width, height, 30, 6);

        MediaCodec holdEnc = MediaCodec.createByCodecName("c2.qiv.avc.encoder");
        MediaFormat encFmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
        encFmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        encFmt.setInteger(MediaFormat.KEY_BIT_RATE, 4_000_000);
        encFmt.setInteger(MediaFormat.KEY_FRAME_RATE, 30);
        encFmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        holdEnc.configure(encFmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        Surface encSurf = holdEnc.createInputSurface();
        holdEnc.start();
        EglSurfaceHelper encEgl = new EglSurfaceHelper();
        encEgl.init(encSurf);
        encEgl.drawFrame(0, width, height);

        EglSurfaceHelper decEgl = new EglSurfaceHelper();
        decEgl.init(null);
        SurfaceTexture st = new SurfaceTexture(decEgl.createOesTexture());
        st.setDefaultBufferSize(width, height);
        Surface decSurf = new Surface(st);
        MediaCodec holdDec = MediaCodec.createByCodecName("c2.qiv.avc.decoder");
        MediaFormat decFmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
        if (avcStream.csd0 != null) {
            decFmt.setByteBuffer("csd-0", ByteBuffer.wrap(avcStream.csd0));
        }
        holdDec.configure(decFmt, decSurf, null, 0);
        holdDec.start();

        // Feed 5 frames so both host sessions & D3D11 surfaces are actively allocated.
        MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
        for (int i = 0; i < Math.min(5, avcStream.packets.size()); i++) {
            int inIdx = holdDec.dequeueInputBuffer(TIMEOUT_US);
            if (inIdx >= 0) {
                EncodedPacket p = avcStream.packets.get(i);
                ByteBuffer b = holdDec.getInputBuffer(inIdx);
                b.clear();
                b.put(p.data);
                holdDec.queueInputBuffer(inIdx, 0, p.data.length, i * 33_333L, 0);
            }
            int outIdx = holdDec.dequeueOutputBuffer(bi, 10_000L);
            if (outIdx >= 0) {
                holdDec.releaseOutputBuffer(outIdx, true);
            }
        }

        Log.i(TAG, "HOLDING pid=" + android.os.Process.myPid());
        Thread.sleep(60_000L);
    }

    private void runSwFallbackMode() throws Exception {
        String defaultAvcDec = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_AVC, false);
        String defaultAvcEnc = defaultCodecForMime(MediaFormat.MIMETYPE_VIDEO_AVC, true);
        if (defaultAvcDec.startsWith("c2.qiv.") || defaultAvcEnc.startsWith("c2.qiv.")) {
            throw new RuntimeException("Expected software fallback, got dec=" + defaultAvcDec + " enc=" + defaultAvcEnc);
        }
        EncodedStream swStream = encodeWithByteBufferYuv(
            defaultAvcEnc, MediaFormat.MIMETYPE_VIDEO_AVC, 640, 360, 30, 8);
        int swDec = decodeToSurface(
            defaultAvcDec, MediaFormat.MIMETYPE_VIDEO_AVC, 640, 360, swStream, 10);
        if (swDec < 5) {
            throw new RuntimeException("SW fallback decode short: " + swDec);
        }
        Log.i(TAG, "SW_FALLBACK_PASS dec=" + defaultAvcDec + " enc=" + defaultAvcEnc + " decoded=" + swDec);
    }
}

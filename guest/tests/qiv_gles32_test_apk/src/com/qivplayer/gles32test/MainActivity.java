// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.gles32test;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;

/**
 * End-to-end OpenGL ES 3.1/3.2 + MSAA verification APK (Phase 7B.6B).
 * Repackaged strictly as x86_64-only and arm64-v8a-only APKs outside system.erofs.img.
 */
public final class MainActivity extends Activity {
    private static final String TAG = "QivGles32Test";

    static {
        System.loadLibrary("qiv_gles32_test");
    }

    private static native String nativeRunGles32Suite();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        new Thread(() -> {
            try {
                final String result = nativeRunGles32Suite();
                Log.i(TAG, result != null ? result : "QIV_GLES32_FAIL detail=null_result");
            } catch (Throwable t) {
                Log.e(TAG, "QIV_GLES32_FAIL detail=exception_" + t.getClass().getSimpleName()
                        + ":" + t.getMessage(), t);
            }
        }, "QivGles32Worker").start();
    }
}

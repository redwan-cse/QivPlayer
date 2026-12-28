// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
package com.qivplayer.pagesize.arm64;

import android.app.NativeActivity;

/**
 * Loads both the 4 KB-aligned and 16 KB-aligned arm64-v8a test libraries through
 * ART's System.loadLibrary() -> NdktNativeBridge::LoadGuestLibrary() path before
 * NativeActivity starts libqiv_ps_runner.so, exercising app-private qiv_pcache
 * registration and warm Gear-2 promotion on both ELF alignments.
 */
public final class PageSizeActivity extends NativeActivity {
    static {
        System.loadLibrary("qiv_ps_4k");
        System.loadLibrary("qiv_ps_16k");
    }
}

<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.1 — Digitalis ARM64 Completeness, 4 KB / 16 KB Page-Size Gate & WebView Audit

- **Date:** 2026-12-28
- **Branch:** `feat/phase-7b1-digitalis-pagesize-webview`
- **Candidate AOSP 16 Image:** `..\qiv-deps\stage\aosp16-7b1` (built at commit `3585a46a24479f575711e94df0bcdfe1fb86647b`, `repo_dirty=false`, `out=/mnt/wsl/aosp-out` ext4; `dump.erofs` verified zero `/system/app/QivPageSizeArm64Apk` or `/system/lib64{,/arm64}/libqiv_ps_*.so` inside `system.erofs.img`; live `..\qiv-deps\stage\aosp16` verified byte-identical before and after)
- **Digitalis Pin:** `66b3fa60c507b98b226593b18c94787859d77de3` (`DigitalisX64/platform_frameworks_libs_binary_translation`, Apache-2.0) + AOSP 16 `frameworks/libs/native_bridge_support`

---

## 1. Digitalis ARM64 NDK Proxy Completeness Audit (`tools/audit_digitalis_proxies.py`)

Executed directly against `/mnt/wsl/aosp/src/frameworks/libs/binary_translation` (`66b3fa60c507b98b226593b18c94787859d77de3`) and companion `/mnt/wsl/aosp/src/frameworks/libs/native_bridge_support`:

- **Result:** **PASS** — `declared_libs=52`, `tier1_verified=19/19`, `symbol_rules=9/9`, `unsupported_family_members=0`.
- **Self-Test (CI Step 1/8):** `python3 tools/audit_digitalis_proxies.py --self-test` — **9/9 fixtures PASS** (positive JSON, missing lib, commented lib, missing symbol, JSON `do_not_call`, nonexistent dir, `native_bridge_support` `DoBadTrampoline` reject, `digitalis_extra_proxy` override pass, and `libm`/`libmediandk` + `libc`/`libcamera2ndk` filename substring-collision rejection).

### 1.1 Tier-1 NDK Library Coverage (`19 / 19`)

| Library | Delivery Path in AOSP 16 Digitalis | Supported ARM64 Trampolines | Remaining `DoBadTrampoline` (non-overridden) | Notes |
|---|---|---|---|---|
| `libEGL` | `libberberis_proxy_libEGL` | `207` | `8` (internal C++ `android::egl_display_t` only) | `eglGetProcAddress` custom trampoline present |
| `libGLESv1_CM` | `libberberis_proxy_libGLESv1_CM` | `278` | `0` | Complete |
| `libGLESv2` | `libberberis_proxy_libGLESv2` | `846` | `0` | Complete (`digitalis_extra_libglesv2_trampolines.cc`) |
| `libGLESv3` | `libberberis_proxy_libGLESv3` | `845` | `1` (`glGetVkProcAddrNV`, vendor-private) | All standard GLES 3.0–3.2 symbols covered |
| `libvulkan` | `libberberis_proxy_libvulkan` | `540` | `0` | Includes Vulkan 1.0–1.3 + `digitalis_extra_libvulkan_trampolines.cc` |
| `libandroid` | `libberberis_proxy_libandroid` | `433` | `0` | `AChoreographer_*`, `AHardwareBuffer_*`, `ANativeWindow_*` covered |
| `libnativewindow` | `libberberis_proxy_libnativewindow` | `73` | `0` | `ANativeWindow_setPerformInterceptor` overridden in `digitalis_extra_libnativewindow_trampolines.cc` |
| `libjnigraphics` | `libberberis_proxy_libjnigraphics` | `39` | `0` | Complete |
| `libmediandk` | `libberberis_proxy_libmediandk` | `369` | `0` | `AMediaCodec_*` (33), `AMediaExtractor_*` (21) covered |
| `libaaudio` | `libberberis_proxy_libaaudio` | `83` | `0` | `AAudioStreamBuilder_*` (28) covered |
| `libOpenSLES` | `libberberis_proxy_libOpenSLES` | `72` | `0` | Complete |
| `libcamera2ndk` | `libberberis_proxy_libcamera2ndk` | `77` | `0` | `ACameraCaptureSessionShared_*` overridden in `digitalis_extra_libcamera2ndk_trampolines.cc` |
| `libbinder_ndk` | `libberberis_proxy_libbinder_ndk` | `199` | `0` | `AServiceManager_*` notification hooks overridden in `digitalis_extra_libbinder_ndk_trampolines.cc` |
| `libc` | `libberberis_proxy_libc` | `1,566` | `1` | Extended by `digitalis_extra_libc_trampolines.cc` |
| `libm` | `libberberis_proxy_libm` | `299` | `0` | Extended by `digitalis_extra_libm_trampolines.cc` |
| `liblog`, `libz`, `libsync`, `libdl` | `NATIVE_BRIDGE_ORIG_GUEST_LIBS` (`*.native_bridge`) | Native ARM64 guest builds | `0` | Compiled natively for ARM64 guest linker; zero proxy stub gaps |

### 1.2 Flagship App/Engine Symbol Families (`9 / 9`)

| Symbol Family / Exact Symbol | Matched Supported Symbols | Status |
|---|---|---|
| `AAudioStreamBuilder_*` | `28` (`libaaudio`) | **PASS** |
| `AMediaCodec_*` | `33` (`libmediandk`) | **PASS** |
| `AMediaExtractor_*` | `21` (`libmediandk`) | **PASS** |
| `AChoreographer_*` | `8` (`libandroid`) | **PASS** |
| `AHardwareBuffer_*` | `34` (`libnativewindow` + `libandroid`) | **PASS** |
| `ANativeWindow_*` | `51` (`libnativewindow` + `libandroid`) | **PASS** |
| `vkGetInstanceProcAddr` | `1` (`libvulkan`) | **PASS** |
| `vkGetDeviceProcAddr` | `1` (`libvulkan`) | **PASS** |
| `eglGetProcAddress` | `1` (`libEGL`) | **PASS** |

**Conclusion:** Pinned Digitalis `66b3fa60...` already satisfies 100% of QivPlayer's mandatory Tier-1 NDK libraries and flagship symbol families; zero speculative upstream proxy patches were needed.

---

## 2. 4 KB & 16 KB `arm64-v8a` ELF Alignment Proof

### 2.1 Static ELF64 Validator (`qiv_elf_page_audit.hpp`)
- Pure zero-Win32 C++23 little-endian ELF64 AArch64 `PT_LOAD` parser with overflow-checked header/program-header parsing, power-of-two `p_align`, and ELF `p_offset ≡ p_vaddr (mod p_align)` congruence checks.
- Verified on Windows Catch2 (`[hal][digitalis][pagesize]`, 75 assertions across 2 test cases) and WSL2 Clang ASan + UBSan (`guest/tests/linux_vk_pcache_test.cpp` including 5,000-iteration byte-mutation fuzzing and 16 KB `qiv_pcache` span checks).

### 2.2 Build-Time `readelf -lW` Verification (`stage/aosp16-7b1/qiv_pagesize_arm64.apk`)
Built strictly as `arm64-v8a`-only (`unzip -l` confirmed `classes.dex`, `lib/arm64-v8a/{libqiv_ps_runner.so,libqiv_ps_4k.so,libqiv_ps_16k.so}`, `META-INF/PLATFORM.{SF,RSA}`, and **0** `lib/x86_64/` entries):

- **`libqiv_ps_4k.so`** (`-Wl,-z,max-page-size=4096 -Wl,-z,common-page-size=4096`):
  - `LOAD 0x000000 ... R   Align 0x1000`
  - `LOAD 0x001000 ... R E Align 0x1000`
  - `LOAD 0x002000 ... RW  Align 0x1000`
- **`libqiv_ps_16k.so`** (`-Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384`):
  - `LOAD 0x000000 ... R   Align 0x4000`
  - `LOAD 0x004000 ... R E Align 0x4000`
  - `LOAD 0x008000 ... RW  Align 0x4000`
- **`libqiv_ps_runner.so`** (AOSP 16 default arm64 alignment):
  - All 4 `LOAD` segments `Align 0x4000`.

### 2.3 Candidate Image Hashes (`stage/aosp16-7b1` @ `3585a46`, `repo_dirty=false`)

| Artifact | SHA-256 |
|---|---|
| `system.erofs.img` | `0a7ec470452c5b16cd48d399131fe2ed88e8fce2e854d84ac7d202a330fb1c0b` |
| `vendor.erofs.img` | `d9a8d5520e006a43fe58ab08cc9f949e52e6084edce0c8092f9c46209563d6b2` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `bzImage` (dev 6.1.193) | `498ee6401b7792853e34ce551ba81b7804199899a04879a767746949e052ebf6` |

`dump.erofs` on `stage/aosp16-7b1/system.erofs.img` confirmed `QivPageSizeArm64Apk` is absent from `/system/app` and `libqiv_ps_*.so` is absent from `/system/lib64` and `/system/lib64/arm64` (staged strictly as `<STAGE_DIR>/qiv_pagesize_arm64.apk`, matching `QivArm64GameApk` and `QivVk3DTestApk`). Live `..\qiv-deps\stage\aosp16` SHA-256 hashes were checked before and after the build and remained byte-identical (`system.erofs.img` `a1497ad3...500`, `vendor.erofs.img` `eb9a518c...7e`, `android-ramdisk.cpio.gz` `fdae1690...53`, `userdata.ext4.img` `9ea9cce1...35`).

### 2.4 Live WHPX Hardware Gates on `QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b1`

Machine state: `RUNNING_QIV=0`, `free_ram_gb=23.48`, `cpu_load_pct=3%`, `vmmem_mb=13186.3`.

| Filter | Result | Assertions | Duration | Key Measured Telemetry |
|---|---|---:|---:|---|
| `[phase7b][hw][pagesize]` | **PASS** (`0` skip) | `49` | `59.6 s` | `pm path` confirms zero `/system/app/QivPageSizeArm64Apk` stub; `page_size=4096`, `palign_4k=4096`, `palign_16k=16384`, `neon_4k=00022728`, `neon_16k=30003078` (cold == warm), `pcache_files=3` (`0700` dir, per-lib `QIV_PCACHE_HIT` `entries > 0` on both `libqiv_ps_4k.so` & `libqiv_ps_16k.so`, `QIV_PCACHE_WARM_PROMOTED`), `0` hot-path `berberis` logs, active `Current WebView package (name, version): (com.android.webview, ...)`, `idle_cpu=0.194%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=33.8 ms` |
| `[phase7b][hw][ipv6]` | **PASS** (`0` skip) | `27` | `59.8 s` | `ping6_ms=84.3 ms`, `rejected_delta=1`, `v4_ping=ok`, `idle_cpu=0.663%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=13.8 ms` |
| `[phase7a][hw]` | **PASS** (`0` skip) | `33,811` (`11` cases) | `85.0 s` | `gpu=NVIDIA GeForce RTX 3060`, `submissions=267`, `transcoded=4`, `x86_diff=921600`, `arm_diff=921560`, `idle_cpu=0.859%`, `hlt=0`, `readbacks=0/0`, `leaked_vk=0`, `avcs=0`, `zero_gpu_degrade=1` |
| `[phase5][hw]` | **PASS** (`0` skip) | `71` | `94.0 s` | Digitalis ARM64 + `pcache` hit & corrupt recovery, Vulkan 1.2 + ASTC->BC7, WASD/360 touch, AAudio, NAT SSRF, Balloon, ANGLE fallback (ran with `ADB_LOCAL_TRANSPORT_MAX_PORT=5554`; pre-existing port-`5555` `emulator-5554` scanner race logged in `FOLLOW-UPS.md` item 25) |
| `[phase6h][compat][hw]` | **PASS** (`0` skip) | `61` | `111.9 s` | `idle_cpu=0.625%`, `hlt_delta=0`, `gpuservice_pid=479`, `avcs=0` |

### 2.5 Runtime Discovery Logged as Follow-Up (#24)
During initial live WHPX testing of `[phase7b][hw][pagesize]`, calling guest-to-guest `dlopen("libqiv_ps_4k.so")` directly from native ARM64 code bypassed ART's `NdktNativeBridge::LoadGuestLibrary()`, so only `libqiv_ps_runner.so` registered in `HotPcRegistry` (`PCACHE_CNT=1`). Routing library loading through `PageSizeActivity`'s `System.loadLibrary("qiv_ps_4k")` and `System.loadLibrary("qiv_ps_16k")` exercises `LoadGuestLibrary()` for all three libraries (`PCACHE_CNT=3`, warm Gear-2 hits on both 4 KB and 16 KB `.so`s). Lazy `/proc/self/maps` registration for guest-`dlopen`'d secondary libraries (such as Unity `libil2cpp.so`) is recorded in `docs/plans/phase-7a5/FOLLOW-UPS.md` item 24.

---

## 3. WebView Provider Overlay & `com.android.chrome` 64-Bit Delivery Audit

### 3.1 Android 16 `WebViewUpdateServiceImpl2` Finding & Overlay Design
Inspection of AOSP 16 `frameworks/base/services/core/java/com/android/server/webkit/WebViewUpdateService.java:73` and `WebViewUpdateServiceImpl2.java:113-125,503-518` proved that Android 16 replaced Android <=14's multi-candidate fallback loop with `WebViewUpdateServiceImpl2`, where `mDefaultProvider` is strictly the **first** `availableByDefault="true"` element in `config_webview_packages.xml` and throws `WebViewPackageMissingException` if that first package is not installed.

Therefore `guest/android/device/qiv/qivplayer/overlay/frameworks/base/core/res/res/xml/config_webview_packages.xml` (wired via `PRODUCT_PACKAGE_OVERLAYS += device/qiv/qivplayer/overlay`) registers:
1. `com.android.webview` (`availableByDefault="true"`, `isFallback="true"`) — preinstalled GMS-free AOSP WebView (`134.0.6998.135`, `targetSdkVersion=35`, `1/1` RELROs verified live in `dumpsys webviewupdate`).
2. `com.google.android.webview` (`availableByDefault="false"`) — pinned to Google's OpenSSL-verified X.509 DER release signing certificate (`CN=webview, O=Google Inc.`, SHA-256 `6F:AF:3C:41:40:40:74:73:40:09:34:D1:17:81:5A:21:AF:1C:FE:FC:5C:0B:EE:61:C8:58:BC:3D:72:BA:6F:E5`).
3. `com.android.chrome` (`availableByDefault="false"`) — pinned to Google's OpenSSL-verified X.509 DER release signing certificate (`CN=Android, O=Google Inc.`, SHA-256 `F0:FD:6C:5B:41:0F:25:CB:25:C3:B5:33:46:C8:97:2F:AE:30:F8:EE:74:11:DF:91:04:80:AD:6B:2D:60:DB:83`).

Live `dumpsys webviewupdate` on `stage/aosp16-7b1`:
```text
Current WebView package (name, version): (com.android.webview, 134.0.6998.135)
Number of relros started: 1
Number of relros finished: 1
WebView package dirty: false
Any WebView package installed: true
Preferred WebView package (name, version): (com.android.webview, 134.0.6998.135)
WebView packages:
  Valid package com.android.webview (versionName: 134.0.6998.135, versionCode: 699813507, targetSdkVersion: 35) is installed/enabled for all users
  com.google.android.webview is NOT installed.
  com.android.chrome is NOT installed.
```

### 3.2 `gms_overlay.ext4.img` & `com.android.chrome` 64-Bit Delivery Diagnosis (Input to Phase `7B.7`)
- Read-only `debugfs` inspection of the optional local `gms_overlay.ext4.img` confirmed it bundles strictly the 6 core GMS packages (`Phonesky`, `PrebuiltGmsCore`, `GoogleOneTimeInitializer`, `ConfigUpdater`, `GoogleServicesFramework`, `GoogleFeedback`) and does **not** bundle `com.google.android.webview`, `com.android.chrome`, or `TrichromeLibrary`.
- Combined with the Phase `7B.0` live triage (`docs/plans/phase-7b/7B0-TRIAGE-REPORT.md` Section 4.1), the `com.android.chrome` `crbug.com/1303857` crash on Play Store installs is caused by Play Store matching primary ABI `x86_64` (ahead of `arm64-v8a` in `ro.product.cpu.abilist=x86_64,arm64-v8a`) to Google's obsolete 2022 `x86_64` Monochrome `101.0.4951.61` package (which embeds a 32-bit `x86` browser process unsupported on 64-bit-only AOSP 16).
- **Phase `7B.7` Action Plan:**
  1. Do **not** demote `x86_64` behind `arm64-v8a` globally (that would force native `x86_64` games/apps onto binary translation).
  2. Keep native `x86_64` Chromium + AOSP WebView (`com.android.webview`, upgradeable to `141.0.7366.2` already present in AOSP `external/chromium-webview/141.0.7366.2/`) as the default fast WebView.
  3. Validate 64-bit `arm64-v8a` `TrichromeLibrary` + `TrichromeChrome` (`adb install-multiple --abi arm64-v8a`) and Play Store `com.google.android.webview` provider switching cleanly in Phase `7B.7`.

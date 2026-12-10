# QivPlayer Phase 6H Design Specification: Rock-Solid 4-Tier Virtual GPUs, Play Store App Compatibility, Chrome/Firefox Runtime Stability & Host Webcam Passthrough

> **Date:** 2026-12-09
> **Status:** Implemented (Phase 6H Complete + Post-6H Fixes on `main`; Remaining App Parity Tracked in [BETA_STATUS_AND_BACKLOG.md](../BETA_STATUS_AND_BACKLOG.md))
> **Prerequisite:** Phase 6G ([2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md](2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md)) complete and verified on `main` (`5503aa1`).

---

## 1. Intent & Why

Live testing on QivPlayer (`default` QivPlayer and `Samsung Galaxy S26 Ultra` / `Adreno 840`) compared side-by-side against MuMu Player 12 confirmed that AOSP Gallery2 and AOSP Camera2 work cleanly, but exposed **four major capability gaps** that prevent QivPlayer from running the full catalog of everyday Play Store apps and games seamlessly:

1. **Virtual GPU tiers still have subtle edge cases under real apps:** Even after focusing the GPU catalog in Phase 6G on **Default (Native QivPlayer)** + 4 canonical Adreno tiers (**Low: Adreno 540**, **Medium: Adreno 640**, **High: Adreno 740**, **Ultra: Adreno 840**), codebase inspection revealed three concrete hazards:
   - `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp` currently advertises unimplemented Vulkan extensions (`VK_KHR_SYNCHRONIZATION_2`, `VK_KHR_DYNAMIC_RENDERING`, `VK_KHR_TIMELINE_SEMAPHORE` features without full command-buffer/pipeline/renderpass forwarding) and overwrites `vendorID = 0x5143` (Qualcomm) in Adreno modes while keeping `deviceID = 0xC0DE`, contradicting `resource_tracker_qiv.hpp:22-28`'s warning and risking Chromium/Skia/game Vulkan crashes.
   - `guest/android/hardware/qiv/gl/gles2_android.cpp:1122-1149` overrides `GL_VENDOR`/`GL_RENDERER` to `Qualcomm` / `Adreno (TM) ...` while forwarding ANGLE's raw `GL_VERSION` string (`OpenGL ES 3.0.0 (ANGLE ...)`) verbatim, confusing Chromium/Gecko/Skia driver-version parsers.
   - `guest/android/hardware/qiv/gl/egl_android.cpp` omits `EGL_KHR_no_config_context` (`config == EGL_NO_CONFIG_KHR`), `EGL_EXT_buffer_age`, and accurate per-context `EGL_CONTEXT_CLIENT_VERSION` tracking used heavily by Chromium/Chrome (`GLSurfaceEGL`) and Firefox (`GLContextProviderEGL`).
2. **Play Store marks major apps like Facebook as *"Your device isn't compatible with this version"*:** Direct inspection of the AOSP 16 device tree uncovered the exact root causes:
   - **Android Go inheritance (`qivplayer_x86_64.mk:9`):** Inheriting `$(SRC_TARGET_DIR)/product/go_defaults_common.mk` bakes `ro.config.low_ram=true` into `/vendor/build.prop`, copies `go_handheld_core_hardware.xml` (omitting `android.software.picture_in_picture`, `android.software.credentials`, `android.software.app_widgets`, `android.software.controls`, `android.hardware.sensor.*`), and caps Dalvik heaps to Android Go limits via `go_defaults_common.prop` (`dalvik.vm.heapgrowthlimit=128m`, `dalvik.vm.heapsize=256m`, `pm.dexopt.shared=quicken`).
   - **Write-once `ro.config.low_ram` conflict (`init.qivplayer.system_ext.rc:20`):** Unconditionally sets `ro.config.low_ram true` in `on early-init` before conditional triggers, breaking non-Go fallback boots.
   - **Missing standard handheld feature XMLs & Sensors HAL:** Missing `android.hardware.touchscreen.multitouch.jazzhand.xml`, `android.hardware.location.gps.xml`, `android.hardware.sensor.{gyroscope,light,proximity}.xml`, `android.software.webview.xml`, and an active AIDL `ISensors` HAL (`com.android.hardware.sensors`).
3. **Play Store Google Chrome (`com.android.chrome`) and Mozilla Firefox (`org.mozilla.firefox`) install cleanly but close immediately on open:** Both browsers spawn sandboxed `isolated_app` / `webview_zygote` / GPU processes, exchange `memfd` shared-memory descriptors under Linux 6.1 (`sys.use_memfd=true`), exercise Chromium/Gecko EGL/GLES/Gralloc5/Vulkan probing, and rely on Digitalis Berberis `arm64-v8a` native libraries where applicable. Their exact crash signatures must be captured live via `adb logcat`, `dmesg` AVCs, and `/data/tombstones/` and fixed at the root cause.
4. **Camera only renders AOSP's synthetic test house instead of the user's real PC webcam or live screen region:** In MuMu Player, Android Camera2 streams directly from the user's physical Windows webcam (or a live draggable host screen-capture frame), enabling real video calls, selfies, and document/QR code scanning in WhatsApp, Facebook, and utility apps.

---

## 2. Goals, Non-Goals & Anti-Goals

### Goals
- **Pillar 1 — Play Store Compatibility & Standard Handheld Android 16 Profile:**
  - Remove `go_defaults_common.mk` inheritance from `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` while explicitly retaining `speed-profile`, `PRODUCT_ART_TARGET_INCLUDE_DEBUG_BUILD := false`, `PRODUCT_MINIMIZE_JAVA_DEBUG_INFO := true`, ZRAM, balloon reclaim, and PSI LMKD.
  - Ship verified AOSP 16 standard handheld feature XMLs (`handheld_core_hardware.xml`, `android.hardware.touchscreen.multitouch.jazzhand.xml`, `android.hardware.location.gps.xml`, `android.hardware.sensor.{gyroscope,light,proximity}.xml`, `android.software.webview.xml`), standard handheld Dalvik heaps (`dalvik.vm.heapstartsize=16m`, `dalvik.vm.heapgrowthlimit=256m`, `dalvik.vm.heapsize=512m`), and single-write `ro.config.low_ram` (`false` on `>= 3 GB` RAM -> dynamic `android.hardware.ram.normal`; `true` only when host passes `androidboot.qiv_low_ram=1` on `<= 2 GB` instances).
  - Include AOSP 16's built-in Apache-2.0 AIDL Sensors vendor APEX (`com.android.hardware.sensors` from `hardware/interfaces/sensors/aidl/default/`), whose `Sensor.cpp` blocks on `std::condition_variable` (`0.0%` idle CPU when no listeners are registered), paired with `hal_sensors_default_tmpfs` SELinux rules for `sys.use_memfd=true`.
- **Pillar 2 — Rock-Solid 4-Tier Virtual GPU Stack (`Default`, `Adreno 540`, `Adreno 640`, `Adreno 740`, `Adreno 840`):**
  - Define a single canonical 4-tier Adreno metadata table in `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp` mapping `adreno_540`, `adreno_640`, `adreno_740`, and `adreno_840` to consistent GLES + Vulkan identities (`vendorID = 0x5143`, distinct tier `deviceID`s, clean `GL_VENDOR` / `GL_RENDERER` / `GL_VERSION` without hybrid `(ANGLE ...)` parser confusion).
  - Keep advertised capabilities 100% honest: stay on proven OpenGL ES 3.0 (`ro.opengles.version=196608`, matching all 184 verified `common/gfx_proto/gles2_qiv.in` functions), remove unimplemented Vulkan device extensions (`VK_KHR_SYNCHRONIZATION_2`, `VK_KHR_DYNAMIC_RENDERING`) from `vulkan_qiv_icd.cpp`, and ensure `android.hardware.opengles.aep.xml` is only advertised if genuinely backed (remove dishonest AEP advertisement under ES 3.0!).
  - Harden `guest/android/hardware/qiv/gl/egl_android.cpp` and `gles2_android.cpp` with `EGL_KHR_no_config_context`, `EGL_EXT_buffer_age`, accurate per-context `EGL_CONTEXT_CLIENT_VERSION`, and thread-safe multi-context lifecycle verified across all 5 GPU modes (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`).
- **Pillar 3 — Evidence-First Crash Elimination for Google Chrome, Firefox & Facebook:**
  - Boot rebuilt AOSP 16 + optional GMS overlay on an isolated temporary userdata copy (both `default` and `Galaxy S26 Ultra / Adreno 840`), capture exact `adb logcat -b all`, `dmesg` SELinux AVCs, and `/data/tombstones/` for **Google Chrome (`com.android.chrome`)**, **Mozilla Firefox (`org.mozilla.firefox`)**, and **Facebook (`com.facebook.katana`)**.
  - Pin every captured root cause (SELinux Enforcing CTS-clean rules for `isolated_app` / `webview_zygote` / `appdomain_tmpfs`, EGL/GLES/Gralloc5/Vulkan probing, seccomp/memfd, or Digitalis Berberis `arm64-v8a` gaps) with TDD regression tests and fix them cleanly while keeping `org.chromium.chrome`'s no-signin policy intact.
- **Pillar 4 — Host Physical Webcam Passthrough & Screen-Region Virtual Camera:**
  - Add a paravirtual camera channel (`QIV_DEV_CAMERA = 7` on QivBus, `common/include/qiv/abi/qiv_camera_abi.h`, Linux 6.1 driver `guest/kernel/drivers/qiv/qiv_camera.c` exposing `/dev/qiv_camera`), expanding `QivBus::kRingsLimitGpa` from `0xFE400000` to `0xFEB80000` (`11.4 MiB`, safely below `QIV_GPA_IOAPIC = 0xFEC00000`) to hold a lock-free triple-buffered `1280x720` NV12 frame ring (`3 * 1,384,448 = 3.96 MiB`) + `4 KiB` control page.
  - Hook `/dev/qiv_camera` directly into AOSP 16's existing `EmulatedCamera` HWL (`EmulatedSensor::{StartUp,CaptureYUV420,CaptureRGB,ShutDown}`) via an idempotent patch (`guest/android/patches/camera/apply_camera_patch.sh`), preserving full Camera2 preview, JPEG photo, EXIF, autofocus, and MediaRecorder video support with automatic fallback to `EmulatedScene`.
  - Implement runtime-loaded **Windows Media Foundation (`mfplat.dll` + `mfreadwrite.dll`)** webcam capture (`host/devices/webcam_capture.{hpp,cpp}`), a MuMu-style draggable translucent **Screen-Region Capture** source (`host/devices/screen_camera_capture.{hpp,cpp}` using `WDA_EXCLUDEFROMCAPTURE`), and `QivCameraDevice` (`host/devices/qiv_camera.{hpp,cpp}`).
  - **Strict On-Demand Privacy & Idle Guarantee:** The physical Windows webcam is opened **ONLY** on `QIV_CAMERA_IOC_START` (when Android `Camera2` starts a capture session) and released immediately on `QIV_CAMERA_IOC_STOP`, fd `release()` (including `hal_camera_default` crash), or `~QivCameraDevice()` (`<= 250 ms`, physical webcam LED off, `0.0%` idle CPU).
  - Expose a live-switchable **Camera Source** selector (`Auto Physical Webcam`, detected Windows webcams, `Screen Region Capture`, `Virtual Scene`) persisted in `instance.json` (`camera_source`) inside the independent Device Settings window and emulator `...` menu.

### Non-Goals
- Play Integrity `STRONG_INTEGRITY` / hardware-backed Play Protect attestation spoofing or root hiding (QivPlayer stays an honest, unrooted `user`/`release-keys` AOSP 16 emulator).
- 32-bit `armeabi-v7a` binary translation (64-bit `x86_64,arm64-v8a` covers modern Play Store apps without 32-bit Zygote overhead).
- Full Vulkan 1.3 command-buffer/pipeline/renderpass guest-to-host forwarding (reserved for a dedicated future phase; Phase 6H keeps Vulkan honest and rock-solid alongside hardware-accelerated ANGLE D3D11 GLES 3.0).

### Anti-Goals
- Never advertise unsupported OpenGL ES or Vulkan extensions (no fake ES 3.1, no fake AEP, no fake Vulkan `synchronization2`/`dynamicRendering`).
- Never keep the host Windows webcam open when no Android app is actively capturing.
- Never regress `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `androidboot.selinux=enforcing`, `ro.adb.secure=1` on `127.0.0.1`, or clean GPLv3-free/GMS-free base AOSP image invariants.
- Never mutate `%LOCALAPPDATA%\QivPlayer\instances\default` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`.

---

## 3. Constraints & Hard Invariants

- **Zero GMS & Zero GPLv3 in Base System Image:** Base `system.erofs.img` remains 100% Apache-2.0 AOSP + BSD-3-Clause Chromium M153; Google Play Store stays strictly in the optional user-consented read-only overlay.
- **SELinux Enforcing (`0` AVCs, `0` CTS `neverallow` violations):** `/dev/qiv_camera` (`qiv_camera_device`) is accessible **strictly** by `hal_camera_default` (never `appdomain`/`isolated_app`); `hal_sensors_default_tmpfs` is labeled `mlstrustedobject` for `sys.use_memfd=true`; all policy edits compile cleanly through AOSP 16's full `neverallow` verifier.
- **Idle & Privacy Budgets:**
  - Host webcam handle count == `0` when Android Camera is closed; teardown releases hardware within `<= 250 ms`; `0.0%` camera thread CPU at idle.
  - AOSP `com.android.hardware.sensors` blocks on `mWaitCV` when inactive (`0.0%` idle CPU).
  - Overall AOSP 16 idle host CPU `< 1.0%` across all 5 GPU modes (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`), `0` HLT exits, `0` presentation CPU readbacks.
- **Host Windows Compatibility:** Dynamic `LoadLibraryW(L"mfplat.dll")` / `LoadLibraryW(L"mfreadwrite.dll")` degrades cleanly to Virtual Scene on headless Windows Server or machines with `0` webcams / busy webcams.
- **Build, Hygiene & CI:** C++23 `/W4 /WX` (`0` warnings), `clang-tidy` (`0` warnings), `0` CodeQL alerts, Linux CI `5/5 PASS` (including C11/C++23 ASan+UBSan checks for `common/include/qiv/abi/qiv_camera_abi.h`), `100%` CTests PASS, pure LF on `common/`, `guest/`, and `.sh` files, SPDX headers on all new/modified files.

---

## 4. Technical Architecture Summary

### 4.1 Paravirtual Camera Dataflow (`QIV_DEV_CAMERA = 7`)

```
Windows Webcam (Media Foundation)  OR  Host Screen Region (BitBlt, WDA_EXCLUDEFROMCAPTURE)
        │ (strictly opened on QIV_CAMERA_STATE_RUNNING, closed immediately on STOPPED)
        ▼
host/devices/qiv_camera.{hpp,cpp}  ──►  QivBus shmem (3 x 1280x720 NV12 slots + 4 KiB CtrlPage)
                                                │ (lock-free frame_seq seqlock + doorbell)
                                                ▼
guest/kernel/drivers/qiv/qiv_camera.c  ──►  /dev/qiv_camera (0660, qiv_camera_device, mmap + ioctl)
                                                │ (auto-STOP on release() even if HAL crashes!)
                                                ▼
EmulatedSensor::{StartUp, CaptureYUV420, CaptureRGB, ShutDown} (hardware/google/camera/.../EmulatedCamera)
        │ (falls back seamlessly to EmulatedScene if USE_VIRTUAL_SCENE or /dev/qiv_camera absent)
        ▼
Android Camera2 API / Camera2 App / WhatsApp / Facebook / QR Scanners (Preview + JPEG + Video)
```

### 4.2 QivBus Physical Memory Budget (`0xFE010000 .. 0xFEB80000`)

| Region | GPA Range | Size | Notes |
|---|---|---|---|
| Existing non-graphics rings (`blk0..3`, `adb`, `touch`, `audio`, `balloon`, `net`) | `0xFE010000 .. ~0xFE2C0000` | `~2.7 MiB` | Unchanged |
| New `QIV_DEV_CAMERA` ring (`3` page-aligned `1280x720` NV12 slots) + `4 KiB` control page | `~0xFE2C0000 .. ~0xFE6B7000` | `3.96 MiB` | Zero-copy `mmap` into `hal_camera_default` |
| Headroom before `QivBus::kRingsLimitGpa` | `~0xFE6B7000 .. 0xFEB80000` | `~4.8 MiB` | Safely `512 KiB` below `QIV_GPA_IOAPIC` (`0xFEC00000`) |

---

## 5. Verification Done Gate

Phase 6H is complete ONLY when **every single gate passes** with fresh post-final-edit evidence:

1. **Static & CI Gate (`.\tools\ci-check.ps1`):** Linux CI `5/5 PASS` (including `qiv_camera_abi.h` C11/C++23 ASan/UBSan + ShellCheck on `apply_camera_patch.sh`), Windows RelWithDebInfo + ASan `/W4 /WX` `0` warnings, `clang-tidy` `0` warnings, `100%` CTests PASS.
2. **5-Mode Virtual GPU Matrix Gate (`[phase6h][gpu][hw]`):** Live AOSP 16 boot across `default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840` verifying GLES vendor/renderer/version parity, Vulkan vendor/device parity, Skia text ink (`>= 1500` px), `Gallery2`, `Chromium`, `QivTestApk`, `QivVkTestApk`, `< 1.0%` idle CPU, `0` HLT exits, `0` readbacks, `0` AVCs.
3. **Play Store Compatibility & Handheld Profile Gate (`[phase6h][compat][hw]`):** Verifies `ro.config.low_ram=false` + `android.hardware.ram.normal` + `dalvik.vm.heapsize=512m` on `4 GB` boot, `ro.config.low_ram=true` on `2 GB` boot, complete `pm list features` (`jazzhand`, `location.gps`, `sensor.{accelerometer,compass,gyroscope,light,proximity}`, `camera.any`, `webview`, `picture_in_picture`), active `dumpsys sensorservice` with `0%` idle CPU, `0` AVCs.
4. **Live Play Store Chrome / Firefox / Facebook Gate (isolated temporary userdata + GMS overlay):** Confirms Facebook (`com.facebook.katana`) is installable on Play Store (no *"Your device isn't compatible"*), and Google Chrome (`com.android.chrome`), Firefox (`org.mozilla.firefox`), and Facebook launch, stay alive `>= 30 s` without crash/ANR, render UI/webpages, and produce `0` SELinux AVCs on both `default` and `Galaxy S26 Ultra (Adreno 840)`.
5. **Paravirtual Host Camera End-to-End Gate (`[phase6h][camera][hw]`):** Streams a deterministic bright-color NV12 frame via `QivCameraDevice::set_synthetic_test_frame(...)` into `/dev/qiv_camera`, captures a real JPEG in `com.android.camera2`, pulls & decodes the JPEG via WIC confirming pixel RGB matches the injected host frame, closes `Camera2`, and asserts `is_capture_active() == false` within `<= 250 ms`, `< 1.0%` idle CPU, `0` AVCs.
6. **Protected Data:** `%LOCALAPPDATA%\QivPlayer\instances\default` and `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` untouched; `0` stray `qivplayer` processes.

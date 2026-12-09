# QivPlayer Phase 6H Implementation Plan: Rock-Solid 4-Tier GPUs, Play Store Compatibility, Chrome/Firefox Stability & Host Webcam Passthrough

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Eliminate Google Play Store Android Go incompatibility (making Facebook and mainstream apps installable), harden all 5 virtual GPU modes (`default` + `adreno_540`/`640`/`740`/`840`) with honest GLES 3.0 / EGL 1.5 / Vulkan metadata, resolve live Play Store Chrome/Firefox/Facebook crash root causes under SELinux Enforcing, and ship on-demand Windows Media Foundation webcam + screen-region virtual camera passthrough over QivBus `/dev/qiv_camera`.

**Architecture:** Replace `go_defaults_common.mk` with AOSP 16's standard handheld profile (`handheld_core_hardware.xml`, verified feature XMLs, `256m/512m` Dalvik heaps, single-write `ro.config.low_ram`) plus AOSP's idle-free `com.android.hardware.sensors` vendor APEX; harden `qiv_gpu_identity.hpp`, `egl_android.cpp`, `gles2_android.cpp`, and `vulkan_qiv_icd.cpp` without faking unimplemented extensions; diagnose and fix live Chrome/Firefox/Facebook crash traces on an isolated test userdata copy; and add `QIV_DEV_CAMERA = 7` on QivBus (`common/include/qiv/abi/qiv_camera_abi.h` + Linux 6.1 `qiv_camera.c` + `EmulatedSensor` frame hook + host Media Foundation / screen-region `QivCameraDevice` + live Settings UI switcher).

**Tech Stack:** C++23 (`clang-cl` `/W4 /WX`, `clang-tidy`), C11 Linux 6.1 LTS guest kernel driver, AOSP 16 Android HALs (EGL/GLES/Vulkan/EmulatedCamera/Sensors/SELinux), Windows Media Foundation (`mfplat.dll` / `mfreadwrite.dll`), Win32 GDI/DXGI (`WDA_EXCLUDEFROMCAPTURE`), Digitalis Berberis `arm64-v8a`, Catch2 v3.7.1.

**Spec:** [2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md](../design/2026-12-09-phase-6h-gpu-hardening-app-compat-webcam-design.md)

## Global Constraints

- Base AOSP 16 `system.erofs.img` remains 100% Apache-2.0 + BSD-3-Clause Chromium M153 (zero GMS baked in, zero GPLv3).
- `androidboot.selinux=enforcing` with `0` AVCs and `0` AOSP 16 CTS `neverallow` violations; `ro.adb.secure=1` on `127.0.0.1` loopback only.
- Never advertise unsupported OpenGL ES or Vulkan extensions — every exposed extension/version must be backed by real implementation.
- Strict webcam privacy & idle budget: host webcam is opened ONLY while Android `Camera2` streams (`QIV_CAMERA_STATE_RUNNING`) and released within `<= 250 ms` on `STOP`, fd close/crash, or VM teardown (`0` handles, LED off, `0.0%` idle CPU); overall AOSP 16 idle host CPU `< 1.0%`, `0` HLT exits, `0` presentation CPU readbacks.
- C++23 `/W4 /WX` (`0` warnings), `clang-tidy` (`0` warnings), `0` CodeQL alerts, Linux CI `5/5 PASS`, `100%` CTests PASS, pure LF on `common/`, `guest/`, and `.sh` files, SPDX headers on all new/modified files.
- Never mutate `%LOCALAPPDATA%\QivPlayer\instances\default` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` during automated or diagnostic tests.
- Build host targets with `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo [-Target <t>] -WarningsAsErrors` (never bare `cmake` in Windows PowerShell 5.1); use `;` and `$LASTEXITCODE` (never `&&`/`||`).

## Review Focus

1. **Write-once `ro.config.low_ram` and `go_defaults_common.mk` removal:** Leaving `go_defaults_common.mk` or an unconditional `setprop ro.config.low_ram true` in `init.qivplayer.system_ext.rc` silently locks even 8–12 GB instances into Android Go mode (`128m/256m` heap, Play Store rejects Facebook). Both `4 GB` (`ro.config.low_ram=false`, `android.hardware.ram.normal`) and `2 GB` (`ro.config.low_ram=true`) boots MUST be verified live. *(Pinned in Task 1 & Task 7)*
2. **Honest Vulkan / GLES capabilities across all 5 GPU modes (`default`, `adreno_540`, `640`, `740`, `840`):** Advertising fake `VK_KHR_SYNCHRONIZATION_2` / `VK_KHR_DYNAMIC_RENDERING` / `opengles.aep` or hybrid `(ANGLE ...)` `GL_VERSION` strings under `Qualcomm` / `Adreno (TM) ...` breaks Skia, Chrome, Firefox, and games. All 5 modes MUST report consistent, truthful metadata and render real UI/apps with `0` blank text or crashes. *(Pinned in Task 2 & Task 7)*
3. **AOSP 16 CTS `neverallow` & `sys.use_memfd=true` SELinux compliance:** `com.android.hardware.sensors` (`hal_sensors_default_tmpfs`), `/dev/qiv_camera` (`qiv_camera_device` restricted strictly to `hal_camera_default`), and any `isolated_app` / `webview_zygote` fixes discovered for Chrome/Firefox MUST pass full AOSP 16 `sepolicy` compilation (`0` neverallow failures) and boot in `Enforcing` mode with `0` AVCs. *(Pinned in Task 1, Task 3 & Task 4)*
4. **Zero-webcam, busy-webcam, and Media-Feature-Pack-absent Windows hosts:** Calling `enumerate_host_webcams()` or `QivCameraDevice` `START_STREAM` when `mfplat.dll` is missing, `0` cameras exist, or the webcam returns `E_ACCESSDENIED` / `MF_E_HW_MFT_FAILED_START_STREAMING` (busy in Zoom/Teams) MUST never crash or stall Android `Camera2` — it MUST set `QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE` cleanly with zero COM/MF handle leaks. *(Pinned in Task 5)*
5. **Instant webcam release on `Camera2` crash, `hal_camera_default` kill, or VM reset:** If Android crashes or the user kills/restarts QivPlayer mid-stream, Linux `qiv_camera_release()` AND `QivCameraDevice::~QivCameraDevice()` MUST transition to `STOPPED` and release `IMFSourceReader` within `<= 250 ms` so the physical webcam LED turns off immediately. *(Pinned in Task 4, Task 5 & Task 7)*

---

### Task 1: Replace Android Go Profile with Standard Handheld Features, Single-Write `ro.config.low_ram` & Idle-Free AOSP Sensors HAL

**Files:**
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:1-157`
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc:18-27`
- Modify: `guest/android/patches/init/apply_init_patch.sh:67-76` (default `ro.config.low_ram` to `"false"` unless `ro.boot.qiv_low_ram == "1"`)
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te:34-46` (add `hal_sensors_default_tmpfs` `mlstrustedobject` for `sys.use_memfd=true`)
- Modify: `host/tests/test_android_hal_logic.cpp`
- Modify: `host/tests/test_instance_manager.cpp`

**Interfaces:**
- Produces:
  - Guest boot property invariant: `ro.config.low_ram` is written strictly once per boot (`false` when `ram_mb >= 3072` -> dynamic `android.hardware.ram.normal`; `true` only when `ram_mb <= 2048` passes `androidboot.qiv_low_ram=1`).
  - Guest standard Dalvik heaps: `dalvik.vm.heapstartsize=16m`, `dalvik.vm.heapgrowthlimit=256m`, `dalvik.vm.heapsize=512m`, `dalvik.vm.heaptargetutilization=0.75`.
  - Guest AIDL Sensors APEX `com.android.hardware.sensors` (AOSP `hardware/interfaces/sensors/aidl/default/`, `0.0%` idle CPU via `Sensor.cpp` `mWaitCV.wait`) + verified feature XMLs (`handheld_core_hardware.xml`, `android.hardware.touchscreen.multitouch.jazzhand.xml`, `android.hardware.location.gps.xml`, `android.hardware.sensor.{gyroscope,light,proximity}.xml`, `android.software.webview.xml`).

- [ ] **Step 1: Write failing host unit tests for non-Go handheld config, verified feature XMLs, Sensors HAL SELinux rule, and `androidboot.qiv_low_ram`**

In `host/tests/test_android_hal_logic.cpp`, add `TEST_CASE("Phase 6H Compat: standard handheld profile, single-write low_ram, and idle-free AOSP Sensors HAL", "[phase6h][compat]")` reading the repo files under `QIV_SOURCE_DIR` and asserting:
- `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` does NOT contain `go_defaults_common.mk` and DOES contain `handheld_core_hardware.xml`, `android.hardware.touchscreen.multitouch.jazzhand.xml`, `android.hardware.location.gps.xml`, `android.hardware.sensor.gyroscope.xml`, `android.hardware.sensor.light.xml`, `android.hardware.sensor.proximity.xml`, `android.software.webview.xml`, `com.android.hardware.sensors`, `dalvik.vm.heapgrowthlimit=256m`, and `dalvik.vm.heapsize=512m`.
- `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc` does NOT contain an unconditional `setprop ro.config.low_ram true` line inside `on early-init` *(Review Focus #1)*.
- `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te` defines `hal_sensors_default_tmpfs` with `mlstrustedobject` and grants `system_server` `{ read write map getattr }` *(Review Focus #3)*.
- In `host/tests/test_instance_manager.cpp`, assert `build_android_launch_plan` emits `androidboot.qiv_low_ram=0` for `ram_mb = 4096` and `androidboot.qiv_low_ram=1` for `ram_mb = 2048`.

- [ ] **Step 2: Run test to verify failure**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][compat]" }
```
Expected: FAIL (`go_defaults_common.mk` still present, `com.android.hardware.sensors` missing, unconditional `setprop ro.config.low_ram true` present).

- [ ] **Step 3: Implement standard handheld profile, single-write `ro.config.low_ram`, and `com.android.hardware.sensors` integration**

- In `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`:
  - Remove `$(call inherit-product, $(SRC_TARGET_DIR)/product/go_defaults_common.mk)`.
  - Explicitly keep `PRODUCT_SYSTEM_SERVER_COMPILER_FILTER := speed-profile`, `PRODUCT_ART_TARGET_INCLUDE_DEBUG_BUILD := false`, `PRODUCT_MINIMIZE_JAVA_DEBUG_INFO := true`.
  - Add `PRODUCT_COPY_FILES` entries for `handheld_core_hardware.xml`, `android.hardware.touchscreen.multitouch.jazzhand.xml`, `android.hardware.location.gps.xml`, `android.hardware.sensor.gyroscope.xml`, `android.hardware.sensor.light.xml`, `android.hardware.sensor.proximity.xml`, and `android.software.webview.xml` (removing duplicate `android.software.app_widgets.xml` since `handheld_core_hardware.xml` already declares it).
  - Add `com.android.hardware.sensors` to `PRODUCT_PACKAGES`.
  - Add standard handheld Dalvik heap properties (`dalvik.vm.heapstartsize=16m`, `dalvik.vm.heapgrowthlimit=256m`, `dalvik.vm.heapsize=512m`, `dalvik.vm.heaptargetutilization=0.75`, `dalvik.vm.heapminfree=2m`, `dalvik.vm.heapmaxfree=8m`) to `PRODUCT_SYSTEM_DEFAULT_PROPERTIES`.
- In `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc`: remove unconditional `setprop ro.config.low_ram true` (line 20) and redundant `on early-init && property:ro.boot.qiv_low_ram=*` overrides (handled strictly once in `property_service.cpp`).
- In `guest/android/patches/init/apply_init_patch.sh`: bump `PATCH_TAG` to `QIV_BOOT_PRODUCT_PROPS_PATCH_V6` and set `properties["ro.config.low_ram"] = (qiv_low_ram == "1") ? "true" : "false";` so every boot writes `ro.config.low_ram` strictly once.
- In `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te`: add `type hal_sensors_default_tmpfs, file_type, mlstrustedobject; tmpfs_domain(hal_sensors_default); allow system_server hal_sensors_default_tmpfs:file { read write map getattr };`.

- [ ] **Step 4: Run host unit tests and rebuild AOSP 16 to verify `0` SELinux neverallow errors**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][compat],[instances]" }
```
Then run `wsl -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh"` and verify `system.erofs.img` + `vendor.erofs.img` build cleanly with `0` SELinux `neverallow` failures.

- [ ] **Step 5: Commit**

```powershell
git add guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te guest/android/patches/init/apply_init_patch.sh host/tests/test_android_hal_logic.cpp host/tests/test_instance_manager.cpp
git commit -m "fix(phase6h): replace Android Go profile with standard handheld features, single-write low_ram, and idle-free Sensors HAL"
```

---

### Task 2: Harden 4-Tier Adreno Virtual GPU Stack (Canonical GL/Vulkan Metadata, Honest Extensions & EGL 1.5 Completeness)

**Files:**
- Modify: `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp:1-85`
- Modify: `guest/android/hardware/qiv/gl/egl_android.cpp:367-407, 763-916, 1214-1297`
- Modify: `guest/android/hardware/qiv/gl/gles2_android.cpp:35-53, 1073-1164`
- Modify: `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp:79-89, 186-285`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:60` (remove dishonest `android.hardware.opengles.aep.xml` under ES 3.0)
- Modify: `host/tests/test_phase6f_unit.cpp`

**Interfaces:**
- Produces (`guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp`, namespace `qiv::gfx`):
  - `struct QivAdrenoTierMetadata { uint32_t vulkan_vendor_id; uint32_t vulkan_device_id; uint32_t vulkan_driver_version; const char* gl_vendor; const char* gl_renderer; const char* gl_version_string; };`
  - `[[nodiscard]] std::optional<QivAdrenoTierMetadata> lookup_adreno_tier_metadata(std::string_view renderer) noexcept;`
  - Exact tier IDs: `Adreno (TM) 540` -> `0x05040001u`, `Adreno (TM) 640` -> `0x06040001u`, `Adreno (TM) 740` -> `0x07040001u`, `Adreno (TM) 840` -> `0x08040001u` (all `vulkan_vendor_id = 0x5143u`, `gl_version_string = "OpenGL ES 3.0 QivPlayer"` — zero `(ANGLE ...)` hybrid parser collision!).
  - `egl_android.cpp`: exports `EGL_KHR_no_config_context` (`config == EGL_NO_CONFIG_KHR`), `EGL_EXT_buffer_age` (`eglQuerySurface(EGL_BUFFER_AGE_EXT)` returning `0`), parses `EGL_CONTEXT_MAJOR_VERSION` (`0x3098`), and tracks per-context GL major version accurately in `eglQueryContext`.
  - `vulkan_qiv_icd.cpp`: removes unimplemented `VK_KHR_SYNCHRONIZATION_2` and `VK_KHR_DYNAMIC_RENDERING` extensions/feature bits *(Review Focus #2)*, populates tier-accurate `vendorID`/`deviceID`/`driverVersion`/`deviceName`, and fills `VkPhysicalDeviceDriverProperties` cleanly inside `qiv_vkGetPhysicalDeviceProperties2`.

- [ ] **Step 1: Write failing unit tests for canonical 4-tier Adreno metadata, honest Vulkan extensions, and EGL 1.5 contracts**

In `host/tests/test_phase6f_unit.cpp`, add `TEST_CASE("Phase 6H GPU: 4-tier Adreno GL/Vulkan metadata parity, honest extensions, and EGL completeness", "[phase6h][gpu]")` asserting:
- `lookup_adreno_tier_metadata("Adreno (TM) 540")`, `640`, `740`, `840` all return `has_value() == true`, `vulkan_vendor_id == 0x5143u`, 4 distinct non-zero `vulkan_device_id` values, and `gl_version_string` starting with `"OpenGL ES 3.0"` with zero `"ANGLE"` substring *(Review Focus #2)*.
- `lookup_adreno_tier_metadata("QivPlayer ANGLE D3D11")` returns `std::nullopt`.
- Source assertions on `vulkan_qiv_icd.cpp`, `egl_android.cpp`, and `qivplayer_x86_64.mk`:
  - `vulkan_qiv_icd.cpp` does NOT advertise `VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME` or `VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME`, and handles `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES` in `qiv_vkGetPhysicalDeviceProperties2`.
  - `egl_android.cpp` advertises `EGL_KHR_no_config_context` and `EGL_EXT_buffer_age`, handles `EGL_BUFFER_AGE_EXT` in `eglQuerySurface`, and tracks per-context client version.
  - `qivplayer_x86_64.mk` does NOT copy dishonest `android.hardware.opengles.aep.xml` while running OpenGL ES 3.0 (`ro.opengles.version=196608`).

- [ ] **Step 2: Run test to verify failure**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][gpu]" }
```
Expected: FAIL (`lookup_adreno_tier_metadata` undefined).

- [ ] **Step 3: Implement canonical Adreno metadata, honest Vulkan ICD properties, and EGL 1.5 / GLES 3.0 hardening**

- Update `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp` with `QivAdrenoTierMetadata` and `lookup_adreno_tier_metadata`.
- Update `guest/android/hardware/qiv/gl/gles2_android.cpp`: when `GL_VERSION` is queried under an active Adreno preset, return `meta->gl_version_string` (`"OpenGL ES 3.0 QivPlayer"`) instead of ANGLE's raw `(ANGLE 2.1...)` string so Chromium/Gecko/Skia never enter broken hybrid Adreno+ANGLE code paths.
- Update `guest/android/hardware/qiv/gl/egl_android.cpp`:
  - Advertise `EGL_KHR_no_config_context` and `EGL_EXT_buffer_age` in `eglQueryString(dpy, EGL_EXTENSIONS)`.
  - Handle `EGL_BUFFER_AGE_EXT` (`0x313D`) in `eglQuerySurface` (returning `0` = full redraw).
  - Track `std::unordered_map<uint32_t, EGLint> g_context_versions` (protected by mutex) on `eglCreateContext` / `eglDestroyContext` so `eglQueryContext(EGL_CONTEXT_CLIENT_VERSION)` returns the exact requested version (`2` or `3`).
- Update `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp`:
  - Remove `VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME`, `VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME`, and `VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME` (and their unbacked `VkPhysicalDeviceVulkan12/13Features` bits) from `kDeviceExtensions` / `qiv_vkGetPhysicalDeviceFeatures2`.
  - Apply `lookup_adreno_tier_metadata(gpu_renderer)` in `qiv_vkGetPhysicalDeviceProperties` for tier-accurate `vendorID`, `deviceID`, `driverVersion`, and `deviceName`.
  - Fill `VkPhysicalDeviceDriverProperties` (`driverName`, `driverInfo`, `driverID`, `conformanceVersion`) in `qiv_vkGetPhysicalDeviceProperties2`.
- Remove `android.hardware.opengles.aep.xml` from `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`.

- [ ] **Step 4: Build host tests, run Linux CI (`tools/ci_linux_check.sh`), rebuild AOSP 16, and run `[phase6f][gpu_text][hw]`**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][gpu],[phase6f][catalog]" }
```
Rebuild AOSP 16 (`wsl -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh"`) and run `$env:QIV_REQUIRE_PHASE6F_HW='1'; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6f][gpu_text][hw]" -d yes`.
Expected: All 4 Adreno tiers (`540`, `640`, `740`, `840`) pass Skia text + Vulkan identity checks with `0` AVCs and `0` readbacks.

- [ ] **Step 5: Commit**

```powershell
git add guest/android/hardware/qiv/gl/ guest/android/hardware/qiv/vulkan/ guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk host/tests/test_phase6f_unit.cpp
git commit -m "fix(phase6h): harden 4-tier Adreno GLES/EGL/Vulkan metadata and remove unbacked extensions"
```

---

### Task 3: Live Root-Cause Triage & Fix for Play Store Google Chrome, Mozilla Firefox & Facebook

**Files:**
- Modify (strictly driven by live captured `logcat` + `dmesg` AVCs + `/data/tombstones/`):
  - `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te`
  - `guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/*.te`
  - `guest/android/hardware/qiv/gl/{egl_android.cpp,gles2_android.cpp}` and/or `guest/android/hardware/qiv/gralloc/{allocator.cpp,mapper.cpp}`
  - `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp`
  - `guest/android/patches/digitalis/apply_digitalis_patches.sh` (only if ARM64 Berberis tombstone shows a missing proxy/runtime issue)
  - `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: Standard handheld AOSP 16 image (Task 1) + hardened 4-tier GPU stack (Task 2).
- Produces:
  - Verified runtime stability for `com.android.chrome` (Google Chrome), `org.mozilla.firefox` (Mozilla Firefox), and `com.facebook.katana` (Facebook) under `androidboot.selinux=enforcing` across both `default` and `Galaxy S26 Ultra (Adreno 840)`, while keeping preinstalled `org.chromium.chrome` no-signin policy intact.

- [ ] **Step 1: Capture exact crash stacks & SELinux AVCs from Chrome, Firefox, and Facebook on an isolated `$env:TEMP` test instance**

Boot the rebuilt Task 1+2 AOSP 16 image with the read-only GMS overlay (`qiv_gms_overlay.ext4.img`) using an isolated temporary userdata copy in `$env:TEMP` (NEVER touching `%LOCALAPPDATA%\QivPlayer\instances\default`!) in both `default` and `Galaxy S26 Ultra (Adreno 840)` modes:
1. Check Play Store listing for **Facebook (`com.facebook.katana`)** (verify `"Your device isn't compatible"` is gone) and install/launch **Google Chrome (`com.android.chrome`)**, **Mozilla Firefox (`org.mozilla.firefox`)**, and **Facebook (`com.facebook.katana`)**.
2. Capture `adb logcat -b all -d`, `adb shell dmesg | grep 'avc: denied'`, and `adb shell ls -la /data/tombstones` + tombstone stack headers into the conversation scratch directory.
3. Catalog every distinct failure signature (e.g., `isolated_app` / `webview_zygote` `memfd` `appdomain_tmpfs` AVC, `EGL`/`GLES`/`Gralloc5`/`Vulkan` call failure, `seccomp` `SIGSYS`, or Berberis ARM64 native-bridge error).

- [ ] **Step 2: Write failing TDD regression tests pinning every discovered root cause**

In `host/tests/test_android_hal_logic.cpp` (and `host/tests/test_angle_backend.cpp` / `test_phase6f_unit.cpp` for any GL/EGL/Gralloc bug), add `TEST_CASE("Phase 6H Apps: Chrome, Firefox, and Facebook runtime compatibility invariants", "[phase6h][apps]")` asserting every concrete fix required by the Step 1 traces. Run `qiv_host_tests.exe "[phase6h][apps]"` and confirm RED.

- [ ] **Step 3: Implement minimal, CTS-clean fixes for every captured root cause**

- Apply least-privilege SELinux Enforcing rules *(Review Focus #3)*, EGL/GLES/Gralloc5/Vulkan fixes, and any Berberis `arm64-v8a` fixes directly tied to Step 1 traces.
- Verify `guest/android/device/qiv/qivplayer/qiv_chromium_policy.xml` stays scoped strictly to `org.chromium.chrome` (never restricting `com.android.chrome`).

- [ ] **Step 4: Rebuild AOSP 16 and live-verify Chrome, Firefox, and Facebook across `default` and `Galaxy S26 Ultra (Adreno 840)`**

Run `wsl -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh"` (`0` SELinux neverallow errors), run `qiv_host_tests.exe "[phase6h][apps]"` (GREEN), and live-verify on the isolated `$env:TEMP` GMS instance:
- Play Store offers **Install** for Facebook (`com.facebook.katana`).
- `com.android.chrome` opens, stays alive `>= 30 s`, renders a webpage, `0` crashes, `0` AVCs.
- `org.mozilla.firefox` opens, stays alive `>= 30 s`, renders a webpage, `0` crashes, `0` AVCs.
- `com.facebook.katana` launches past splash screen, `0` crashes, `0` AVCs.

- [ ] **Step 5: Commit**

```powershell
git add guest/ host/
git commit -m "fix(phase6h): resolve Play Store Chrome, Firefox, and Facebook runtime crash root causes"
```

---

### Task 4: Paravirtual Camera ABI (`QIV_DEV_CAMERA`), QivBus Aperture, Linux 6.1 `/dev/qiv_camera` Driver & `EmulatedSensor` Frame Hook

**Files:**
- Modify: `common/include/qiv/abi/qiv_bus_abi.h:53-62` (add `QIV_DEV_CAMERA = 7`)
- Create: `common/include/qiv/abi/qiv_camera_abi.h` (dual-licensed `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only` C11/C++23 ABI)
- Modify: `host/vmm/qiv_bus.hpp:35` (raise `kRingsLimitGpa` from `0xFE400000ULL` to `0xFEB80000ULL`, `512 KiB` below `QIV_GPA_IOAPIC`)
- Modify: `host/tests/test_qiv_bus.cpp:59, 91` (reference `QivBus::kRingsLimitGpa` dynamically)
- Create: `guest/kernel/drivers/qiv/qiv_camera.c` (QivBus misc char device `/dev/qiv_camera`: `open`, `release` auto-stop, `mmap` read-only frame ring, `ioctl` START/STOP/GET_INFO)
- Modify: `guest/kernel/drivers/qiv/Kconfig`, `guest/kernel/drivers/qiv/Makefile`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment` (`CONFIG_QIV_CAMERA=y`)
- Create: `guest/android/patches/camera/qiv_camera_client.hpp` (lock-free `frame_seq` seqlock reader + NV12 -> `YCbCrPlanes` / RGBA scaler with rotation/mirror support)
- Create: `guest/android/patches/camera/apply_camera_patch.sh` (idempotent patch hooking `EmulatedSensor::{StartUp,CaptureYUV420,CaptureRGB,ShutDown}`)
- Modify: `tools/build_aosp16.sh` (invoke `guest/android/patches/camera/apply_camera_patch.sh`)
- Modify: `guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc` & `guest/android/device/qiv/qivplayer/sepolicy/{device.te,file_contexts,qiv_hal.te}`
- Modify: `host/tests/test_abi_c11.c`, `guest/tests/linux_abi_spsc_test.cpp`, `tools/ci_linux_check.sh` (include `guest/android/patches/camera/*.sh` in ShellCheck)
- Create: `host/tests/test_phase6h_camera.cpp` (registered in `host/tests/CMakeLists.txt`)

**Interfaces:**
- Produces (`common/include/qiv/abi/qiv_camera_abi.h`):
  - `QIV_CAMERA_MAGIC = 0x5143414Du` (`"QCAM"`), `QIV_CAMERA_VERSION = 1u`, `QIV_CAMERA_NUM_SLOTS = 3u`, `QIV_CAMERA_MAX_WIDTH = 1280u`, `QIV_CAMERA_MAX_HEIGHT = 720u`, `QIV_CAMERA_FMT_NV12 = 1u`.
  - `QIV_CAMERA_SLOT_SIZE = 1384448u` (page-aligned `1280 * 720 * 3 / 2 = 1,382,400`), `QIV_CAMERA_RING_TOTAL_SIZE = (QIV_CAMERA_NUM_SLOTS * QIV_CAMERA_SLOT_SIZE)` (`4,153,344u`), `QIV_CAMERA_AUX_SIZE = 4096u`.
  - `QIV_CAMERA_STATE_STOPPED = 0u`, `QIV_CAMERA_STATE_RUNNING = 1u`.
  - `QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE = (1u << 0)`, `QIV_CAMERA_STATUS_FRAME_READY = (1u << 1)`.
  - `QIV_CAMERA_IOC_START = 0x51430001u`, `QIV_CAMERA_IOC_STOP = 0x51430002u`, `QIV_CAMERA_IOC_GET_INFO = 0x51430003u`.
  - `struct QivCameraStartParams { uint32_t camera_id; uint32_t width; uint32_t height; uint32_t fps; };` (`16` bytes).
  - `struct QivCameraFrameInfo { uint32_t status_flags; uint32_t active_slot; uint32_t frame_seq; uint32_t width; uint32_t height; uint32_t stride; uint32_t format; uint32_t reserved0; uint64_t timestamp_ns; };` (`40` bytes).
  - `struct QivCameraControlPage` (`4096` bytes at `aux_gpa`, `_Static_assert` / `static_assert` verified in C11 & C++23): `magic`, `version`, `num_slots`, `slot_size`, `stream_state`, `host_ready`, `guest_ready`, `camera_id`, `req_width`, `req_height`, `req_fps`, `status_flags`, `active_slot`, `frame_seq`, `frame_width`, `frame_height`, `frame_stride`, `frame_format`, `frame_timestamp_ns`, `_pad[...]`.

- [ ] **Step 1: Write failing C11/C++23 ABI, QivBus aperture, and `qiv_camera_client.hpp` scaler unit tests**

In `host/tests/test_phase6h_camera.cpp` (registered in `host/tests/CMakeLists.txt`), `host/tests/test_abi_c11.c`, and `guest/tests/linux_abi_spsc_test.cpp`, add `TEST_CASE("Phase 6H Camera ABI: QivCameraControlPage layout, slot alignment, and NV12 frame scaling", "[phase6h][camera]")` asserting:
- `QIV_DEV_CAMERA == 7`, `sizeof(QivCameraControlPage) == 4096u`, `sizeof(QivCameraStartParams) == 16u`, `sizeof(QivCameraFrameInfo) == 40u`.
- `QIV_CAMERA_SLOT_SIZE % 4096u == 0u` and `QIV_CAMERA_SLOT_SIZE >= (QIV_CAMERA_MAX_WIDTH * QIV_CAMERA_MAX_HEIGHT * 3u) / 2u`.
- `QivBus::kRingsLimitGpa <= QIV_GPA_IOAPIC - 0x80000ULL` and fits existing rings + `QIV_CAMERA_RING_TOTAL_SIZE + QIV_CAMERA_AUX_SIZE`.
- Pure NV12 -> `YCbCrPlanes` copy/scale helper in `qiv_camera_client.hpp` accurately scales a `1280x720` NV12 solid-color/quadrant frame into `640x480` NV21 (`cbcr_step == 2`) and `640x480` I420 (`cbcr_step == 1`) with rotation & mirror flags and rejects invalid strides/zero dimensions cleanly.

- [ ] **Step 2: Run test to verify failure**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
```
Expected: FAIL (`qiv/abi/qiv_camera_abi.h` missing).

- [ ] **Step 3: Implement `qiv_camera_abi.h`, QivBus aperture bump, Linux `qiv_camera.c`, SELinux/ueventd rules, and `EmulatedSensor` patch**

- Create `common/include/qiv/abi/qiv_camera_abi.h` and add `QIV_DEV_CAMERA = 7` to `common/include/qiv/abi/qiv_bus_abi.h`.
- Raise `QivBus::kRingsLimitGpa` to `0xFEB80000ULL` in `host/vmm/qiv_bus.hpp` and update `host/tests/test_qiv_bus.cpp:59,91` to use `QivBus::kRingsLimitGpa`.
- Implement `guest/kernel/drivers/qiv/qiv_camera.c` following `qiv_audio.c`:
  - `qiv_camera_mmap`: allows read-only `VM_READ` mapping of `[0, qdev->ring_size)` via `remap_pfn_range` (`VM_WRITE` rejected with `-EPERM` so guest HAL can never corrupt host write pointers!).
  - `qiv_camera_release`: when `atomic_dec_and_test(&cdev->open_count)`, immediately stores `QIV_CAMERA_STATE_STOPPED` and rings doorbell *(Review Focus #5)*.
- Add `qiv_camera_device` to `sepolicy/device.te`, `/dev/qiv_camera` to `sepolicy/file_contexts` and `ueventd.qivplayer.rc` (`0660 system system`, matching `vendor.camera-provider-2-7-google`'s `user system / group system`), and grant ONLY `hal_camera_default` `{ open read write ioctl map getattr }` in `sepolicy/qiv_hal.te` *(Review Focus #3)*.
- Implement `guest/android/patches/camera/qiv_camera_client.hpp` and `apply_camera_patch.sh`, hooking `EmulatedSensor::{StartUp,CaptureYUV420,CaptureRGB,ShutDown}` in `tools/build_aosp16.sh` and adding `guest/android/patches/camera/*.sh` to `tools/ci_linux_check.sh`.

- [ ] **Step 4: Run host unit tests, Linux CI (`tools/ci_linux_check.sh`), rebuild Linux kernel (`tools/wsl-kernel.ps1`) and AOSP 16**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][camera],[qiv_bus]" }
wsl -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh"
.\tools\wsl-kernel.ps1
wsl -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh"
```
Expected: All unit tests, Linux CI `5/5`, kernel `bzImage`, and AOSP 16 images build cleanly with `0` warnings and `0` SELinux `neverallow` errors.

- [ ] **Step 5: Commit**

```powershell
git add common/include/qiv/abi/ guest/kernel/ guest/android/patches/camera/ guest/android/device/qiv/qivplayer/ guest/tests/linux_abi_spsc_test.cpp host/vmm/qiv_bus.hpp host/tests/ tools/build_aosp16.sh tools/ci_linux_check.sh
git commit -m "feat(phase6h): add /dev/qiv_camera paravirtual ABI, kernel driver, and EmulatedCamera frame hook"
```

---

### Task 5: Host Windows Media Foundation Webcam Capture, Screen-Region Virtual Camera & `QivCameraDevice`

**Files:**
- Create: `host/devices/webcam_capture.hpp`
- Create: `host/devices/webcam_capture.cpp` (dynamic `mfplat.dll`/`mfreadwrite.dll` loader, webcam enumeration, on-demand `IMFSourceReader`, BT.601 NV12 conversion & aspect-fit scaling)
- Create: `host/devices/screen_camera_capture.hpp`
- Create: `host/devices/screen_camera_capture.cpp` (translucent borderless draggable capture frame using `WDA_EXCLUDEFROMCAPTURE` + `30 fps` `BitBlt` -> NV12 capture)
- Create: `host/devices/qiv_camera.hpp`
- Create: `host/devices/qiv_camera.cpp` (`QivCameraDevice` on `QivBus`, strict on-demand open/close lifecycle, thread-safe hot-switching, deterministic synthetic test frame injection)
- Modify: `host/devices/CMakeLists.txt`
- Modify: `host/devices/device_set.hpp` & `host/devices/device_set.cpp`
- Modify: `host/tests/test_phase6h_camera.cpp`

**Interfaces:**
- Consumes: `common/include/qiv/abi/qiv_camera_abi.h` (Task 4), `qiv::vmm::QivBus`.
- Produces (`namespace qiv::devices`):
  - `struct WebcamDeviceInfo { std::string id; std::string friendly_name; };`
  - `[[nodiscard]] std::vector<WebcamDeviceInfo> enumerate_host_webcams() noexcept;`
  - `void convert_bgra32_to_nv12(const uint8_t* bgra, uint32_t bgra_stride, uint32_t src_w, uint32_t src_h, uint8_t* dst_y, uint8_t* dst_uv, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride) noexcept;`
  - `void convert_yuy2_to_nv12(const uint8_t* yuy2, uint32_t yuy2_stride, uint32_t src_w, uint32_t src_h, uint8_t* dst_y, uint8_t* dst_uv, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride) noexcept;`
  - `struct QivCameraConfig { std::string initial_source = "auto_webcam"; };`
  - `class QivCameraDevice`:
    - `[[nodiscard]] static std::expected<std::unique_ptr<QivCameraDevice>, std::string> create(qiv::vmm::QivBus& bus, const QivCameraConfig& cfg = {});`
    - `void start();` / `void stop();`
    - `void set_source(std::string source_id);` (`"auto_webcam"`, `"virtual"`, `"screen_region"`, or `"webcam:<id>"`)
    - `void set_synthetic_test_frame(std::span<const uint8_t> nv12_bytes, uint32_t width, uint32_t height);`
    - `void clear_synthetic_test_frame();`
    - `[[nodiscard]] bool is_capture_active() const noexcept;`
    - `[[nodiscard]] uint64_t frames_published() const noexcept;`

- [ ] **Step 1: Write failing host unit tests for color conversion, zero/missing webcam fallback, and strict on-demand capture teardown**

In `host/tests/test_phase6h_camera.cpp`, add tests verifying:
- `convert_bgra32_to_nv12` and `convert_yuy2_to_nv12` accurately convert pure Red, Green, Blue, White, and Black frames within `±2` Y/U/V tolerance (including scaling `640x480` -> `320x240` and non-multiple-of-16 strides).
- `enumerate_host_webcams()` never crashes regardless of whether `0` or `N` physical cameras exist *(Review Focus #4)*.
- Attach `QivCameraDevice` to a real WHPX `QivBus` (`[phase6h][camera][hw]` or unit test):
  - Starts with `is_capture_active() == false` and `0` frames published.
  - Simulating guest `stream_state = QIV_CAMERA_STATE_RUNNING` with `"webcam:nonexistent_device"` falls back cleanly to `QIV_CAMERA_STATUS_USE_VIRTUAL_SCENE` without hanging *(Review Focus #4)*.
  - With `set_synthetic_test_frame(...)` and `stream_state = RUNNING`, `frames_published() > 0` and `status_flags & QIV_CAMERA_STATUS_FRAME_READY`; setting `stream_state = STOPPED` (or calling `stop()` / destroying `QivCameraDevice`) drops `is_capture_active()` to `false` within `<= 250 ms` *(Review Focus #5)*.

- [ ] **Step 2: Run test to verify failure**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
```
Expected: FAIL (`devices/webcam_capture.hpp` / `devices/qiv_camera.hpp` missing).

- [ ] **Step 3: Implement `webcam_capture`, `screen_camera_capture`, and `QivCameraDevice`, and wire into `DeviceSet`**

- Runtime-load `mfplat.dll` / `mfreadwrite.dll` via `LoadLibraryW` with RAII COM (`COINIT_MULTITHREADED`) + `MFStartup`/`MFShutdown` scoped strictly to active capture sessions and `enumerate_host_webcams()`.
- In `screen_camera_capture.cpp`, create the draggable borderless capture frame window on its capture thread only while `source == "screen_region"` AND `stream_state == RUNNING`, applying `SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)` so the overlay border never appears inside captured frames, and destroying the overlay window immediately on `STOP` or source change.
- In `QivCameraDevice::worker_loop()`: sleep on `WaitForMultipleObjects({stop_event_, bus_alloc_.doorbell_event}, FALSE, INFINITE)` when `stream_state == STOPPED` (`0.0%` idle CPU!), publish frames via seqlock (`++frame_seq` odd -> write inactive slot -> update metadata -> `++frame_seq` even + `QIV_CAMERA_STATUS_FRAME_READY`), and release all capture handles immediately upon `STOPPED` or `stop_flag_`.
- Add `enable_camera`, `camera_initial_source`, and `DeviceSet::camera_device()` to `host/devices/device_set.{hpp,cpp}` (stopping/destroying `camera_device_` before `Vm`).

- [ ] **Step 4: Build and run unit tests**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][camera]" }
```
Expected: 100% PASS, `0` `/W4 /WX` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/devices/ host/tests/test_phase6h_camera.cpp
git commit -m "feat(phase6h): add on-demand Windows Media Foundation webcam and screen-region virtual camera backends"
```

---

### Task 6: Live-Switchable Camera Source Selector in Independent Settings Window & Emulator Toolbar

**Files:**
- Modify: `host/app/instance_manager.hpp` & `host/app/instance_manager.cpp` (persist `camera_source = "auto_webcam"` in `InstanceConfig` / `instance.json` with strict sanitizer)
- Modify: `host/app/instance_ipc.cpp` (mark `camera_source` as a live-safe `Reload` field in `classify_settings_diff`)
- Modify: `host/shell/imgui_overlay.hpp` & `host/shell/imgui_overlay.cpp` (add **Camera Source** selector in independent Device Settings under Sound & Camera + quick Camera Source selector in emulator `...` dropdown)
- Modify: `host/app/main.cpp` (pass `camera_source` to `DeviceSetConfig` on boot and call `devices->camera_device()->set_source(...)` on live `Reload` IPC or quick toolbar switch)
- Modify: `host/tests/test_instance_manager.cpp` & `host/tests/test_phase6g_unit.cpp`

**Interfaces:**
- Consumes: `qiv::devices::enumerate_host_webcams()`, `qiv::devices::QivCameraDevice::set_source(...)` (Task 5), `qiv::app::classify_settings_diff` (Phase 6G).
- Produces:
  - `InstanceConfig::camera_source` (`std::string`, default `"auto_webcam"`, validated to `"auto_webcam"`, `"virtual"`, `"screen_region"`, or `"webcam:<alnum_hash_or_token>"`).
  - `HudUiActionKind::SetCameraSource` (live hot-switch from emulator toolbar without VM restart).

- [ ] **Step 1: Write failing unit tests for `camera_source` persistence, sanitization, and live-safe diff classification**

In `host/tests/test_instance_manager.cpp` and `host/tests/test_phase6g_unit.cpp`, assert:
- New instances default `camera_source == "auto_webcam"` and round-trip `"virtual"`, `"screen_region"`, and `"webcam:usb0"` through `save_instance`/`load_instance`.
- Changing `camera_source` produces `classify_settings_diff`: `live_changed == true`, `boot_only_changed == false`.

- [ ] **Step 2: Run test to verify failure**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
```
Expected: FAIL (`camera_source` member missing).

- [ ] **Step 3: Wire `camera_source` persistence, Settings UI dropdown, and live `QivCameraDevice::set_source` reload**

- Add `camera_source` serialization/deserialization to `InstanceManager`, `HudInstanceCard`, and `HudSettingsDraft`.
- Enumerate host webcams once when Settings opens (with a **Refresh Cameras** button so plugging in a USB webcam updates the list without polling at idle!).
- Apply `camera_source` live in `main.cpp` inside `apply_live_reload_to_emulator()` and `HudUiActionKind::SetCameraSource` (also saving to `instance.json` and pulsing `ipc_settings_reload_event_name` / `ipc_manager_refresh_event_name`).

- [ ] **Step 4: Build and run unit tests**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instances],[phase6g],[phase6h][camera]" }
```
Expected: 100% PASS, `0` `/W4 /WX` warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_manager.hpp host/app/instance_manager.cpp host/app/instance_ipc.cpp host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp host/tests/
git commit -m "feat(phase6h): add live-switchable webcam and screen-region camera selector in Settings and toolbar"
```

---

### Task 7: Phase 6H Hardware Verification Matrix, Documentation & Full CI Sign-Off

**Files:**
- Create: `host/tests/test_phase6h_hw.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Modify: `README.md` (document Phase 6H 4-tier Adreno GPU hardening, non-Go handheld Play Store compatibility, Chrome/Firefox runtime stability, and on-demand Windows Webcam / Screen-Region camera passthrough)

**Interfaces:**
- Consumes: All Phase 6H host, kernel, and AOSP 16 deliverables (Tasks 1–6).

- [ ] **Step 1: Implement automated Phase 6H hardware gates in `host/tests/test_phase6h_hw.cpp`**

Add 3 gated hardware test cases (`QIV_REQUIRE_PHASE6H_HW=1`):
1. **`[phase6h][gpu][hw]` — 5-Mode Virtual GPU Matrix:** Boots AOSP 16 across `default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`; verifies `GL_VENDOR`, `GL_RENDERER`, clean `GL_VERSION`, Vulkan `vendorID`/`deviceID`/`deviceName` via `QivVkTestApk`, Skia Settings text ink (`>= 1500` px), `Gallery2`, `Chromium`, `QivTestApk`, `< 1.0%` idle CPU, `0` HLT exits, `0` CPU readbacks, `0` AVCs *(Review Focus #2)*.
2. **`[phase6h][compat][hw]` — Standard Handheld & Idle-Free Sensors Gate:** Boots both `4 GB` (`ro.config.low_ram=false`, `android.hardware.ram.normal`, `dalvik.vm.heapsize=512m`) and `2 GB` (`ro.config.low_ram=true`) instances *(Review Focus #1)*; verifies `pm list features` includes `jazzhand`, `location.gps`, `sensor.accelerometer`, `sensor.compass`, `sensor.gyroscope`, `sensor.light`, `sensor.proximity`, `camera.any`, `webview`, `picture_in_picture`; verifies `dumpsys sensorservice` lists active sensors with `< 1.0%` idle CPU and `0` AVCs *(Review Focus #3)*.
3. **`[phase6h][camera][hw]` — Paravirtual Host Camera End-to-End Gate:** Injects a deterministic bright-cyan/magenta NV12 pattern via `QivCameraDevice::set_synthetic_test_frame(...)`, launches `com.android.camera2`, captures a photo (`input keyevent KEYCODE_CAMERA`), pulls the saved JPEG from `/sdcard/DCIM/Camera/`, decodes it via WIC and asserts dominant RGB color matches the injected host pattern, force-stops `com.android.camera2`, and asserts `is_capture_active() == false` within `<= 250 ms` *(Review Focus #5)*, `< 1.0%` idle CPU, and `0` AVCs.

- [ ] **Step 2: Run all Phase 6H live hardware gates + isolated Play Store Chrome/Firefox/Facebook/Webcam verification**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { $env:QIV_REQUIRE_PHASE6H_HW = '1'; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h]" -d yes; Write-Host "GATE_EXIT=$LASTEXITCODE" }
```
Expected: `100%` PASS, `GATE_EXIT=0`.

- [ ] **Step 3: Update `README.md`, run full `.\tools\ci-check.ps1`, and verify protected user data**

Run:
```powershell
.\tools\ci-check.ps1; Write-Host "CI_EXIT=$LASTEXITCODE"
```
Verify:
- `CI_EXIT=0` (Linux CI `5/5`, Windows RelWithDebInfo + ASan `/W4 /WX` `0` warnings, `clang-tidy` `0` warnings, `100%` CTests passed).
- `%LOCALAPPDATA%\QivPlayer\instances\default\{instance.json,userdata.ext4.img}` and `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` untouched, `0` stray `qivplayer` processes.

- [ ] **Step 4: Commit**

```powershell
git add host/tests/test_phase6h_hw.cpp host/tests/CMakeLists.txt README.md
git commit -m "test(phase6h): add 5-mode GPU, handheld compat, and paravirtual camera hardware verification gates"
```

<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.3 — Realistic Battery HAL, On-Demand Sensors, Bidirectional WASAPI Mic Capture, FAST Low-Latency Audio & Sound Settings Audit

- **Date:** 2026-12-29
- **Branch:** `feat/phase-7b3-hal-realism-audio`
- **Candidate AOSP 16 Image & Kernel:** `..\qiv-deps\stage\aosp16-7b3` (AOSP 16 built with `out=/mnt/wsl/aosp-out` ext4; Linux 6.1.193 candidate `bzImage` built with bidirectional `qiv_audio.c` and 0 warnings; `dump.erofs --ls` verified `/bin/hw/android.hardware.health-service.qiv`, `/etc/init/android.hardware.health-service.qiv.rc`, `/etc/vintf/manifest/android.hardware.health-service.qiv.xml`, `/etc/permissions/android.hardware.audio.low_latency.xml`, and `/etc/audio_policy_configuration.xml` in `vendor.erofs.img`, zero `android.hardware.health-service.example` in `vendor.erofs.img`, and zero `/system/app/QivHalProbeApk` inside `system.erofs.img`; live `..\qiv-deps\stage\aosp16` and live `build\guest\bzImage` verified byte-identical before and after)

---

## 1. Architecture & Contracts

1. **Autonomous Non-Charging Battery Lifecycle (`common/include/qiv/battery_model.hpp`, `guest/android/hardware/qiv/health/*`):**
   - `android.hardware.health-service.qiv` (`IHealth/default`, AIDL V4, `hal_health_default_exec`) replaces AOSP `android.hardware.health-service.example` and removes the legacy `cmd battery set` override from `qiv_boot_complete.sh`.
   - Boots **discharging** (never plugged in at boot) at a randomized per-boot level in `91..97%` (`AC/USB/Wireless = false`, `status = DISCHARGING (3)`, `health = GOOD (2)`, `technology = Li-ion`, realistic OCV voltage & temperature).
   - Gradually drains to a randomized low threshold in `50..60%`, transitions to AC charging up to a randomized target in `90..95%`, stops charging back to `DISCHARGING`, and repeats — driven by a 60 s `CLOCK_BOOTTIME` wakealarm (`0.0%` idle CPU).
   - Unsigned `uint64_t` elapsed-time arithmetic clamped to `86400 s` prevents signed overflow across extreme timestamps (verified under ASan/UBSan libFuzzer).
2. **On-Demand MEMS-Noise Sensors HAL (`common/include/qiv/sensor_model.hpp`, `guest/android/patches/sensors/apply_sensors_patch.sh`):**
   - Idempotently patches AOSP `com.android.hardware.sensors` (`QIV_SENSORS_HAL_PATCH_V1`): brands vendor as `"QivPlayer"`, adds bounded deterministic MEMS micro-noise across Accelerometer (`~9.81 m/s^2`), Gyroscope, Magnetometer (`~47 uT`), Light, Pressure, Temperature, and Humidity, keeps Proximity at `5.0f` (unobstructed far), and lets AOSP SensorService fuse Gravity, Linear Acceleration, and Rotation Vector.
   - Strict `0.0%` idle CPU when no app holds an active sensor subscription (zero timers or background threads when unsubscribed).
3. **Bidirectional `/dev/qiv_audio` WASAPI Capture & `FAST` 10 ms Playback (`common/include/qiv/abi/qiv_audio_abi.h`, `audio_capture_util.hpp`, `host/devices/qiv_audio.{hpp,cpp}`, `guest/kernel/drivers/qiv/qiv_audio.c`, `guest/android/patches/audio/*`):**
   - Extends `QIV_DEV_AUDIO` shared memory to `64 KiB` (strictly backwards-compatible: `g2h` playback ring stays at `0x0000` (`QIV_AUDIO_G2H_OFFSET`), new `h2g` `16 KiB` capture SPSC ring at `0x8000`, `QIV_AUDIO_FEAT_CAPTURE`, `QIV_AUDIO_IOC_CAPTURE_START/STOP/GET_PERIOD`, `sizeof(QivAudioControlPage) == 4096`).
   - Host `WasapiCaptureSession` opens `IAudioCaptureClient` **strictly on demand** while guest `capture_state == QIV_AUDIO_STATE_RUNNING` (single-waiter doorbell fan-out from playback thread prevents lost wakeup on auto-reset `QivBus` doorbell; `AUTOCONVERTPCM` 48 kHz stereo S16_LE support for 24-bit USB / multi-channel mics with raw `mix_fmt` fallback; `500 ms` open-retry backoff on headless/busy mics; no-op endpoint reload guard preventing audio glitches on unrelated settings saves; zero OS mic indicator and `0.0%` idle CPU when idle).
   - Kernel `qiv_audio.c` adds per-fd `struct qiv_audio_fh`, separate `write_lock`/`read_lock`/`state_lock`, lock-protected `qiv_audio_ensure_{capture,playback}_active()`, cross-session stale `h2g_ring` drain on fresh `0 -> 1` capture start, IRQ-driven blocking `qiv_audio_read()`, and automatic `QIV_AUDIO_STATE_STOPPED` + doorbell on last capture fd close in `qiv_audio_release()` (`SIGKILL` recovery `<= 250 ms` on `android.hardware.audio.service-aidl.example`).
   - Guest Audio HAL (`QIV_AUDIO_HAL_PATCH_V2`) routes both `StreamOutPrimary` and `StreamInPrimary` through `/dev/qiv_audio` (`0660 audioserver audio`), uses AOSP 7.0 whitespace-separated `flags="AUDIO_OUTPUT_FLAG_PRIMARY AUDIO_OUTPUT_FLAG_FAST"` in `audio_policy_configuration.xml` and `ModulePrimary::getNominalLatencyMs` = `10 ms` (`480` frames @ `48 kHz`), activating AudioFlinger `FastMixer` and `AAUDIO_PERFORMANCE_MODE_LOW_LATENCY == 12`.
   - Honestly restores `android.hardware.audio.low_latency.xml` and removes `android.hardware.microphone` from `qiv_unavailable_features.xml` (`feature_evidence.tsv` = `23` evidenced XMLs; golden `features_{angle,vk11,vk12}.txt` updated; Bluetooth remains honestly unavailable).
4. **Device Settings → Sound UX (`instance_manager.{hpp,cpp}`, `instance_ipc.cpp`, `imgui_overlay.{hpp,cpp}`, `main.cpp`):**
   - Persists `audio_auto_mute_minimized`, `audio_disabled` (boot-only hardware omit of `QIV_DEV_AUDIO`), `audio_output_device_id`, and `audio_input_device_id` with fail-closed `sanitize_audio_endpoint_id()`.
   - Adds `"Sound"` controls in Device Settings: `Auto-mute when minimized`, `Disable system sound` (boot-only restart-required), and live-switchable `Microphone` & `Speaker` WASAPI endpoint dropdowns (`Main audio input/output device` + active host endpoints).

---

## 2. Candidate Image & Kernel Hashes (`..\qiv-deps\stage\aosp16-7b3`)

| Artifact | SHA-256 | Notes |
|---|---|---|
| `system.erofs.img` | `a11ad82e61f6e996bb35441a5a9d0c3b3f2a56c0e6c96f1a8597dbf07bf45a90` | `dump.erofs --ls`: zero `QivHalProbeApk` in `/system/app` |
| `vendor.erofs.img` | `9679ca43f8f06c7c816e5b3623cb7e8d240fc60d3650b2e9cf8504af9db66293` | `dump.erofs --ls`: `android.hardware.health-service.qiv` + `.rc` + `.xml` + `android.hardware.audio.low_latency.xml` + `audio_policy_configuration.xml` + hardened `com.android.hardware.audio.apex`; zero `health-service.example` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | Matches manifest |
| `userdata.ext4.img` | `5a8053062bbb9ac256084bb94b6205c47dbf3a9ff6d5eba6646ac536561f45df` | Clean candidate userdata |
| `bzImage` (candidate 6.1.193) | `09c2056bb61571f679bac3be2a4c9ac7e21326f838750071cdf51d146096a44b` | Bidirectional `qiv_audio.c` (IRQ capture, stale-ring drain, `state_lock` race fix, `kref` lifetime + `aux_size` guard, `SIGKILL` release), 0 warnings |
| `qiv_hal_probe.apk` (dev-only staged) | `d7000b38bb1b1ca9333a89cf9c43f359367c09768f6c6bdfe719c17a6549298b` | Embedded `lib/x86_64/libqiv_hal_probe_jni.so`, excluded from `PRODUCT_PACKAGES*`, `shipping`, `*-user` |
| `IMAGE_MANIFEST.json` | `414e8cc05d8e06ef05ef37f00ce4527e601a87de32bb9965fbaa41ef9462e8bc` | Schema 1, `flavour=dev`, ABI frozen (`asg=2`, `vk_wire=4`, `gralloc_ints=12`) |

**Untouched Live Stage & Live Kernel Verification:**
- Live `..\qiv-deps\stage\aosp16\system.erofs.img`: `2451735c4f5a79e3e186846e64484a0a6548d2eb809cfb913bfc703b693ddc7c`
- Live `..\qiv-deps\stage\aosp16\vendor.erofs.img`: `fa81173e2332b3d2cfe692f3e89d521b10aacaa5676c1df08617f83d9a234a4a`
- Live `..\qiv-deps\stage\aosp16\android-ramdisk.cpio.gz`: `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`
- Live `..\qiv-deps\stage\aosp16\userdata.ext4.img`: `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`
- Live `build\guest\bzImage`: `7c1a2d4a025c85cb9786edc23ba37effc3eb42d3b06226578812d77c04b44bce`

---

## 3. Live WHPX Hardware Gates (`QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b3`)

All 9 gates executed sequentially with `qivplayer.exe` closed, isolated disposable `%TEMP%` userdata, and strict gate flags enabled (`0` skips):

| Filter | Result | Assertions | Duration | Key Measured Telemetry |
|---|---|---:|---:|---|
| `[phase7b][hw][hal_realism]` | **PASS** (`0` skip) | `30` | `74.8 s` | `android.hardware.health-service.qiv` live: `batt=91% discharging`, `AC/USB/Wireless=false`, `4270 mV`, `29.8 C`, `Li-ion`; QivPlayer sensors + `fused=3` (`Gravity`/`LinearAccel`/`RotationVector`), `accel_std=0.00644`, `gyro_std=0.00081`, `mag=47.2 uT`, `prox=5.0`; `pre_idle=0.468%`, `post_idle=0.818%`, `SELinux Enforcing`, `avcs=0`, `readbacks=0`, `hlt=0` |
| `[phase7b][hw][audio_capture]` | **PASS** (`0` skip) | `68` | `136.4 s` | `/dev/qiv_audio` `660 audioserver audio`, raw app `open()` denied (`fd=-1 errno=13`); `QIV_HAL_PROBE_AUDIO_FAST`: `fast_perf=12` (`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`), `burst=480` (`10.0 ms` @ `48 kHz`), `FastMixer` active; `AudioRecord` mic capture: `cap_frames=14400`, `rms=0.345`, `zc_hz=439.7` (exact 440 Hz tone); `kill -9 android.hardware.audio.service-aidl.example` `sigkill_stop_ms=0.0` post-`adb shell` return (`<= 250 ms`); tightened Part A `untrusted_app`-only AVC exclusion + Part B `Disable system sound` clean VM boot without `/dev/qiv_audio` and `0` SELinux AVCs; `idle=0.776%`, `avcs=0` |
| `[phase7a5][hw][features]` | **PASS** (`0` skip) | `57` | `131.3 s` | `sku=angle features=59 exact_golden=1`, `sku=vk12 features=62 exact_golden=1` (includes `audio.low_latency` & `microphone`, zero unbacked camera/BT), `readbacks=0`, `hlt=0`, `stop_ms=21.6 / 14.6 ms` |
| `[phase7a5][hw][audio]` | **PASS** (`0` skip) | `32` | `92.4 s` | `raw_fd=-1 raw_errno=13`, `audio_avc_delta=0`, `frames_delta=12480`, `readbacks=0`, `hlt=0`, `stop_ms=16.0 ms` |
| `[phase7b][hw][gnss]` | **PASS** (`0` skip) | `57` | `85.5 s` | `tokyo=(35.6762,139.6503)`, `london=(51.5074,-0.1278)`, `dev_open_denied=1`, `fixes=12`, `pre_idle=0.273%`, `post_idle=0.660%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=35.0 ms` |
| `[phase5][hw]` | **PASS** (`0` skip) | `71` | `96.5 s` | Full Gaming Stack (Digitalis ARM64 + `pcache`, Vulkan + ASTC->BC7, WASD/360 touch, AAudio, NAT SSRF, Balloon) |
| `[phase6h][compat][hw]` | **PASS** (`0` skip) | `61` | `134.8 s` | `audio.low_latency` + `microphone` required & present; `idle_cpu=0.195%`, `hlt_delta=0`, `gpuservice_pid=490`, `avcs=0` |
| `[audio][net][hw]` | **PASS** (`0` skip) | `16` | `4.2 s` | Linux 6.1 candidate `bzImage` `qiv_audio` playback + `qiv_net` ARP/ICMP/SSRF at `< 1%` idle CPU |
| `[audio][capture][hw]` | **PASS** (`0` skip) | `24` | `2.4 s` | Linux 6.1 candidate `bzImage` bidirectional `qiv_audio` playback, blocking `read()` capture, concurrent playback + capture `SIGKILL` stop, and zero cross-session stale PCM (`NZ2=0`) |

---

## 4. Fuzzing, Static Analysis & CI Verification

- **Linux CI (`tools/ci_linux_check.sh` — 8/8 PASS):** Hygiene (`spdx_files=152`, `lf_files=24`, `adb_loopback_verified=1`), Supply-Chain Pins, Feature Evidence (`23/23`), ShellCheck (including `guest/android/patches/sensors/*.sh`), C11/C++23 ABI + SPSC ASan/UBSan, `qiv_adbd` ASan, `libEGL_qiv.so`/`libGLESv2_qiv.so`, `fuzz_vulkan_wire` (`20,000` runs), `fuzz_qiv_net_ipv6` (`20,000` runs), `fuzz_gnss_gpx` (`20,000` runs), **`fuzz_audio_capture` (`20,000` runs, 0 crashes/leaks/UB)**, Lavapipe + VVL, and 60 s Lavapipe Oracle Fuzz (`65,445` units, `0` validation aborts).
- **D16 Nightly Hardware Inventory (`tools/run_hw_nightly.ps1`):** `54` disjoint `[hw]~[soak]` filters = `106` tests, `DUPS=0`, `MISSING=0`, `EXTRA=0`, PS 5.1 syntax clean.
- **Windows Tooling:** `clang-cl-relwithdebinfo` (`196/196`, `122,297` assertions; `50/50` `[devices][net][f14]` stress runs after `fail_device()` release-ordering fix) and `clang-cl-release` (`194/194`, `122,223` assertions, zero mutating audio test hooks compiled in Release) both built `/W4 /WX` with 0 warnings; `clang-tidy` passed with `0` warnings across all 7 modified host `.cpp` files.

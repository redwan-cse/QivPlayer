<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.2 — Paravirtual GNSS / GPS HAL & Privacy-First Virtual Location Audit

- **Date:** 2026-12-29
- **Branch:** `feat/phase-7b2-virtual-gnss-hal`
- **Candidate AOSP 16 Image & Kernel:** `..\qiv-deps\stage\aosp16-7b2` (AOSP 16 built at commit `036ffa0fe9fd5ae8b3de78f1d9420bee31d81c89`, `repo_dirty=false`, `out=/mnt/wsl/aosp-out` ext4; Linux 6.1.193 candidate `bzImage` built with `CONFIG_QIV_GNSS=y` and 0 warnings on `qiv_gnss.c`; `dump.erofs` verified `/bin/hw/android.hardware.gnss-service.qiv`, `/etc/init/qiv-gnss.rc`, `/etc/permissions/android.hardware.location.gps.xml` in `vendor.erofs.img` and zero `/system/app/QivGnssTestApk` inside `system.erofs.img`; live `..\qiv-deps\stage\aosp16` and live `build\guest\bzImage` verified byte-identical before and after)

---

## 1. Architecture & Privacy-First Contract

1. **Paravirtual ABI (`common/include/qiv/abi/qiv_gnss_abi.h`, `qiv_bus_abi.h`):**
   - Strictly additive slot `QIV_DEV_GNSS = 8` on the existing fixed-GPA PCI-less `qiv_bus` (Phase 7A.5 ABI versions frozen: `QIV_ASG_VERSION=2`, `QIV_VK_WIRE_PROTOCOL_VERSION=4`, `QIV_VK_OPCODE_TABLE_HASH=0x4794dda3ad649715`, `QIV_GRALLOC_HANDLE_NUM_INTS=12`).
   - Seqlocked 4 KiB `QivGnssControlPage`, 80 B `QivGnssFix`, 16 B `QivGnssStartParams`, 88 B `QivGnssWaitReq`, and IOCTLs `0x51470001..04` verified with C11 `_Static_assert` and C++23 `static_assert`.
2. **Host Engine & Device (`host/devices/qiv_gnss_location.hpp`, `host/devices/qiv_gnss.{hpp,cpp}`):**
   - Pure zero-Win32 C++23 location/GPX engine: 8 curated landmark city presets (neutral default `san_francisco`: `37.7749, -122.4194, 16.0 m`), bounded GPX XML parser (`<= 4 MiB`, `<= 65,536` waypoints, rejects `DOCTYPE`/`ENTITY`, non-finite/out-of-range coordinates, truncated tags), Haversine route interpolation, interval clamping `[200, 60000]` ms, and checksummed NMEA `$GPGGA`/`$GPRMC`.
   - Zero-idle worker loop: waits `INFINITE` on Win32 events when `stream_state == QIV_GNSS_STATE_STOPPED` (`0` timers, `0` IRQs, `0` fixes); publishes fixes and raises `qiv_bus` IRQ only while `QIV_GNSS_STATE_RUNNING`; supports live hot-switch via `set_fixed_location`, `set_gpx_route`, and `apply_config` without restarting the VM.
   - Strict privacy guarantee: zero calls to WinRT `Windows.Devices.Geolocation`, Win32 Location APIs, or IP-geolocation endpoints anywhere in `host/`.
3. **Guest Kernel Driver (`guest/kernel/drivers/qiv/qiv_gnss.c`, `CONFIG_QIV_GNSS=y`):**
   - Exposes `/dev/qiv_gnss` (`0660 gps:gps`, SELinux `u:object_r:qiv_gnss_device:s0`), registers `request_irq(qdev->irq, ...)` waking a `wait_queue_head_t` on host fix or state transition, copies `QivGnssFix` safely without SSE/FP instructions under `-mno-sse`, and auto-stops (`QIV_GNSS_STATE_STOPPED` + `qiv_bus_ring_doorbell`) in `qiv_gnss_release()` on HAL crash/`SIGKILL`.
4. **Android 16 AIDL V7 HAL & SELinux (`guest/android/hardware/qiv/gnss/*`):**
   - `android.hardware.gnss-service.qiv` implements `android.hardware.gnss-V7-ndk` (`IGnss/default`), runs as `user gps` / `group gps` under `hal_gnss_default`, sleeps on `std::condition_variable` with zero timers when inactive, stamps `CLOCK_BOOTTIME` `ElapsedRealtime`, reports honest `CAPABILITY_SCHEDULING | CAPABILITY_SINGLE_SHOT`, and enforces `neverallow appdomain qiv_gnss_device`.
   - Honestly restores `android.hardware.location.gps.xml` with `feature_evidence.tsv` (`22` evidenced XMLs) and updated golden `guest/tests/golden/features_{angle,vk11,vk12}.txt`.
5. **Per-Instance Persistence & Device Settings UI (`instance_manager.{hpp,cpp}`, `instance_ipc.cpp`, `imgui_overlay.{hpp,cpp}`, `main.cpp`, `headless_runner.cpp`):**
   - Persists all 8 `gnss_*` fields with safe defaults for legacy configs and fail-closed sanitization for hostile JSON (`NaN`, out-of-range coordinates, invalid mode/preset, control chars in GPX path, negative speed).
   - Adds a 9th `"Location"` tab in Device Settings with an explicit privacy banner (`"Virtual location only — QivPlayer never reads your PC's real location."`), City Preset selector, manual Lat/Lon/Alt controls, optional native Win32 GPX file picker + inline validation, and live Apply (classified as `live_changed`, never requesting restart).

---

## 2. Candidate Image & Kernel Hashes (`..\qiv-deps\stage\aosp16-7b2`)

| Artifact | SHA-256 | Notes |
|---|---|---|
| `system.erofs.img` | `2451735c4f5a79e3e186846e64484a0a6548d2eb809cfb913bfc703b693ddc7c` | `dump.erofs`: zero `QivGnssTestApk` in `/system/app` |
| `vendor.erofs.img` | `fa81173e2332b3d2cfe692f3e89d521b10aacaa5676c1df08617f83d9a234a4a` | `dump.erofs`: `android.hardware.gnss-service.qiv`, `qiv-gnss.rc`, `android.hardware.location.gps.xml` present |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | Matches manifest |
| `bzImage` (candidate 6.1.193) | `7c1a2d4a025c85cb9786edc23ba37effc3eb42d3b06226578812d77c04b44bce` | `CONFIG_QIV_GNSS=y`, 0 warnings on `qiv_gnss.c` |
| `qiv_gnss_test.apk` (dev-only staged) | `38cd3cdbb7cac34fb6df31bcaa9b658366f186e7f6ad3f474dea9bc18732763c` | Excluded from `PRODUCT_PACKAGES*`, `shipping`, `*-user`, `target_files` |

**Untouched Live Stage & Live Kernel Verification:**
- Live `..\qiv-deps\stage\aosp16\system.erofs.img`: `0a7ec470452c5b16cd48d399131fe2ed88e8fce2e854d84ac7d202a330fb1c0b`
- Live `..\qiv-deps\stage\aosp16\vendor.erofs.img`: `d9a8d5520e006a43fe58ab08cc9f949e52e6084edce0c8092f9c46209563d6b2`
- Live `..\qiv-deps\stage\aosp16\android-ramdisk.cpio.gz`: `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`
- Live `..\qiv-deps\stage\aosp16\userdata.ext4.img`: `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`
- Live `build\guest\bzImage`: `498ee6401b7792853e34ce551ba81b7804199899a04879a767746949e052ebf6`

---

## 3. Live WHPX Hardware Gates (`QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b2`)

All 6 gates executed sequentially with `RUNNING_QIV=0`, isolated disposable `%TEMP%` userdata, and JUnit 0-skip enforcement:

| Filter | Result | Assertions | Duration | Key Measured Telemetry |
|---|---|---:|---:|---|
| `[phase7b][hw][gnss]` | **PASS** (`0` skip) | `57` | `89 s` | `/dev/qiv_gnss` `660 gps gps` `u:object_r:qiv_gnss_device:s0`; `IGnss/default` found; `location.gps` declared; pre-session `is_streaming=false`, `fixes=0`, `pre_idle=0.819%`; Tokyo fix `(35.6762, 139.6503)` via `LocationManager.GPS_PROVIDER` + `dev_open_denied=1`; live hot-switch to London `(51.5074, -0.1278)`; real HAL `kill -9 android.hardware.gnss-service.qiv` `qiv_gnss_release()` auto-stop + clean `init` respawn (`pid_after != pid_before`, `IGnss/default` found); `am force-stop` sustained zero-idle (`fixes=13`, `0` fixes after stop, `post_idle=0.699%`); `SELinux Enforcing`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=27.2 ms` |
| `[phase7a5][hw][features]` | **PASS** (`0` skip) | `57` | `131.5 s` | `sku=angle features=57 exact_golden=1`, `sku=vk12 features=60 exact_golden=1` (includes `feature:android.hardware.location.gps`), `readbacks=0`, `hlt=0`, `stop_ms=14.2 / 12.7 ms` |
| `[phase7b][hw][pagesize]` | **PASS** (`0` skip) | `49` | `82.5 s` | `page_size=4096 palign_4k=4096 palign_16k=16384 neon_4k=00022728 neon_16k=30003078`, `pcache_files=3`, `webview=com.android.webview`, `idle_cpu=0.971%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=38.4 ms` |
| `[phase7b][hw][ipv6]` | **PASS** (`0` skip) | `27` | `72.2 s` | `ping6_ms=86.4 ms`, `rejected_delta=1`, `v4_ping=ok`, `idle_cpu=0.468%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=45.0 ms` |
| `[phase5][hw]` | **PASS** (`0` skip) | `71` | `109.4 s` | Digitalis ARM64 + `pcache`, Vulkan 1.2 + ASTC->BC7, WASD/360 touch, AAudio, NAT SSRF, Balloon, ANGLE fallback (`ADB_LOCAL_TRANSPORT_MAX_PORT=5554`) |
| `[phase6h][compat][hw]` | **PASS** (`0` skip) | `61` | `122.0 s` | `feature:android.hardware.location.gps` required & present; `idle_cpu=0.937%`, `hlt_delta=0`, `gpuservice_pid=483`, `avcs=0` |

---

## 4. Fuzzing, Static Analysis & CI Verification

- **Linux libFuzzer + ASan/UBSan (`guest/tests/fuzz_gnss_gpx.cpp`):** Integrated into `tools/ci_linux_check.sh` Step 6/8 — `20,000` runs (`-max_len=8192`), `0` crashes, `0` leaks, `0` UB across `parse_gpx_route`, `sample_gpx_route`, `sanitize_gnss_fix`, `clamp_gnss_interval_ms`, and `format_nmea_gpgga`/`format_nmea_gprmc`.
- **D16 Nightly Hardware Inventory (`tools/run_hw_nightly.ps1`):** `52` disjoint `[hw]~[soak]` filters = `102` tests (`104` total `[hw]`), `DUPS=0`, `MISSING=0`, `EXTRA=0`, PS 5.1 syntax clean.
- **Feature Evidence (`tools/check_feature_evidence.py`):** `22` declared feature XMLs evidenced (`android.hardware.location.gps.xml` backed by `android.hardware.gnss-service.qiv` + `[phase7b][hw][gnss]`).
- **Windows Tooling:** `clang-cl-relwithdebinfo` and `clang-cl-release` (`/W4 /WX`), full `~[hw]` JUnit `0` failures / `0` skips, `clang-tidy` (`59` files, `0` warnings), `check_hygiene.py` PASS.

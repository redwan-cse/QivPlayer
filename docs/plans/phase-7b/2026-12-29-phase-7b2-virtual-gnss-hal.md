<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.2 Implementation Plan (Virtual GNSS / GPS HAL & Privacy-First Virtual Location)

> **For agentic workers:** REQUIRED SUB-SKILL: Use `superpowers:subagent-driven-development` (recommended) or `superpowers:executing-plans` to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.
>
> **Scope Alignment Note:** Per the master roadmap ([2026-12-15-phase-7b-app-game-compat-polish.md](file:///j:/DevDrive/QivPlayer/docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md) Section 3), **Phase 7B.2** strictly covers the Virtual GNSS (GPS / Location) HAL, `/dev/qiv_gnss`, privacy-first Virtual Location settings, and honest `android.hardware.location.gps.xml` restoration. Realistic Battery (`health-service.qiv`), on-demand MEMS Sensors, WASAPI microphone capture, `FAST` audio, and Sound Settings UX remain grouped cleanly in **Phase 7B.3**.

**Goal:** Deliver a real, zero-idle-CPU paravirtual GNSS (GPS) stack (`/dev/qiv_gnss` -> `android.hardware.gnss-service.qiv` AIDL V7 -> `QivGnssDevice`) with privacy-first Virtual Location settings (manual coordinates, city presets, GPX route playback), honestly restoring `android.hardware.location.gps.xml` with `feature_evidence.tsv`, golden feature baselines, ASan/UBSan GPX fuzzing, and live WHPX verification.

**Architecture:** Add slot `QIV_DEV_GNSS = 8` on the existing fixed-GPA PCI-less `qiv_bus` (`QIV_BUS_VERSION` unchanged at `1`) with an interrupt-driven 4 KiB seqlocked control page (`QivGnssControlPage`), a Linux 6.1 misc char driver (`/dev/qiv_gnss`, `0660 gps gps`) waking a `wait_queue_head_t` on host IRQ, a host `QivGnssDevice` backed by a pure zero-Win32 C++23 location/GPX engine that sleeps infinitely when no Android app holds an active `IGnss::start()` session, an Android 16 AIDL V7 `android.hardware.gnss-service.qiv` vendor service under `hal_gnss_default`, and a dedicated **Location** tab in Device Settings that hot-switches coordinates/routes live without ever querying Windows OS location APIs.

**Tech Stack:** C11 / C++23 (`clang-cl` 19.1.5 `/W4 /WX`, `clang-tidy`, WSL2 Clang ASan/UBSan + `libFuzzer`), Linux 6.1.193 x86_64 kernel driver (`CONFIG_QIV_GNSS=y`), AOSP 16 Soong/AIDL NDK (`android.hardware.gnss-V7-ndk`), Catch2 v3.7.1, Dear ImGui (Device Settings UI), WHPX AOSP 16 (`SELinux Enforcing`).

**Spec:** [docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md](file:///j:/DevDrive/QivPlayer/docs/plans/2026-12-15-phase-7b-app-game-compat-polish.md) (Section 3, Workstream `7B.2`) and [docs/plans/phase-7b/7B0-TRIAGE-REPORT.md](file:///j:/DevDrive/QivPlayer/docs/plans/phase-7b/7B0-TRIAGE-REPORT.md) (Facebook & PUBG Mobile missing `location.gps` blocker).

## Global Constraints

- **Frozen Phase 7A.5 ABI:** Do NOT alter `QIV_ASG_VERSION` (`2`), `QIV_VK_WIRE_PROTOCOL_VERSION` (`4`), `QIV_VK_OPCODE_TABLE_HASH` (`0x4794dda3ad649715`), `QIV_GRALLOC_HANDLE_NUM_INTS` (`12`), `QIV_NET_VERSION`, or existing `QivDeviceId` slots `0..7`. `QIV_DEV_GNSS = 8` is strictly additive.
- **C11/C++23 & Secure Coding:** Zero raw owning `new`/`delete`; RAII handles; `std::span` / `std::string_view` bounds checking; finite-number & range validation (`lat in [-90, 90]`, `lon in [-180, 180]`, `alt in [-500, 50000]`); bounded GPX input (`<= 4 MiB`, `<= 65,536` waypoints); `/W4 /WX`, `clang-tidy` 0 warnings, Linux ASan/UBSan + `libFuzzer` (`20,000` runs, 0 crashes/leaks/UB).
- **Strict Privacy Default:** Never call WinRT `Windows.Devices.Geolocation`, Win32 Location APIs, or IP-geolocation endpoints. Default virtual location is a neutral landmark preset (`San Francisco, US`: `37.7749, -122.4194`) until the user picks another preset, enters coordinates, or loads a local `.gpx` file.
- **Zero-Idle-CPU Contract:** Host `QivGnssDevice` emits fixes and raises IRQs **only** while `stream_state == QIV_GNSS_STATE_RUNNING`; when stopped, host worker blocks on `INFINITE` event wait and guest HAL blocks on `std::condition_variable` (`0` timers, `0` IRQs, `< 1.0%` settled host idle CPU).
- **License & Clean-Room Hygiene:** `SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` (dual `OR GPL-2.0-only` on `common/include/qiv/abi/qiv_gnss_abi.h`; `GPL-2.0-only` on `qiv_gnss.c`), LF line endings on `.sh` files, zero third-party commercial emulator names anywhere.
- **Host Safety & Candidate Isolation:** Never write to live `..\qiv-deps\stage\aosp16`, live `build\guest\bzImage`, `..\qiv-deps\stage\pre-w1-*`, or `%LOCALAPPDATA%\QivPlayer\instances\*`. Stage candidate kernel and AOSP 16 images strictly into `..\qiv-deps\stage\aosp16-7b2` until all gates pass and the owner explicitly approves promotion. Never run WHPX hardware tests while a user `qivplayer.exe` is running.
- **Core Runtime Invariants:** `SELinux Enforcing` (`0` permissive domains, `0` QivPlayer/GNSS AVCs), `neverallow appdomain qiv_gnss_device`, `< 1.0%` idle host CPU, `0` HLT exits, `0` presentation CPU readbacks, `QivGnssTestApk` excluded from `shipping` / `*-user` / `target_files`, and D16 `tools/run_hw_nightly.ps1` synced (`52` disjoint filters = `102` `[hw]~[soak]`, `104` total `[hw]`).

## Review Focus

1. **Hostile / malformed GPX files & non-finite coordinates:** GPX files containing `NaN`/`Inf`, out-of-range coordinates (`lat=95`, `lon=-200`), XML entity expansion bombs, truncated/unclosed tags, binary garbage, or `> 4 MiB` / `> 65,536` points must fail closed or clamp deterministically without crashing, OOM, or leaking invalid floats to the guest -> pinned in Task 1 (`test_phase7b_gnss.cpp` + `fuzz_gnss_gpx.cpp`).
2. **Malicious guest `req_min_interval_ms` / seqlock tearing:** A hostile or buggy guest writing `req_min_interval_ms = 0` (CPU spin flood), `0xFFFFFFFF` (32-bit overflow), or corrupt `stream_state` into the shared control page must be clamped by host `QivGnssDevice` into `[200, 60000]` ms and fail closed on unknown states; seqlock readers must never observe a torn half-updated lat/lon pair -> pinned in Task 1 & Task 2.
3. **Zero-idle-CPU & HAL crash (`SIGKILL`) auto-stop:** If `android.hardware.gnss-service.qiv` crashes or is `SIGKILL`'d while streaming, `qiv_gnss_release()` in `qiv_gnss.c` must decrement `active_streams` and immediately store `QIV_GNSS_STATE_STOPPED` + ring the doorbell so host `QivGnssDevice` halts fix publication and IRQ delivery within `<= 250 ms` -> pinned in Task 2, Task 3 & Task 6.
4. **Device node DAC + SELinux isolation & `appdomain` denial:** `/dev/qiv_gnss` must be owned `0660 gps:gps` labeled `u:object_r:qiv_gnss_device:s0`; `hal_gnss_default` gets `{ open read write ioctl getattr }`, while `neverallow appdomain qiv_gnss_device` blocks apps from bypassing `LocationManager` permissions -> pinned in Task 4 & Task 6.
5. **Debug probe APK exclusion & honest feature evidence:** `QivGnssTestApk` must never be added to `PRODUCT_PACKAGES` or `PRODUCT_PACKAGES_DEBUG` (staged strictly as `<STAGE_DIR>/qiv_gnss_test.apk` on `dev` builds and rejected in `shipping`/`*-user`/`target_files`), while `android.hardware.location.gps.xml` must match `feature_evidence.tsv` (`22` rows) and golden `features_{angle,vk11,vk12}.txt` -> pinned in Task 4 & Task 6.

---

## File Structure

- **Modify:** `common/include/qiv/abi/qiv_bus_abi.h` — Add `QIV_DEV_GNSS = 8` to `enum QivDeviceId`.
- **Create:** `common/include/qiv/abi/qiv_gnss_abi.h` — Dual-licensed C11/C++23 paravirtual GNSS ABI (`QIV_GNSS_MAGIC`, `QIV_GNSS_VERSION`, `QivGnssStartParams` 16 B, `QivGnssFix` 80 B, `QivGnssWaitReq` 88 B, `QivGnssControlPage` 4096 B, IOCTL constants, static size/alignment assertions).
- **Create:** `host/devices/qiv_gnss_location.hpp` — Pure zero-Win32 C++23 location engine: curated city preset table, coordinate sanitization (`sanitize_gnss_fix`), bounded GPX XML route parser (`parse_gpx_route`), Haversine distance/bearing interpolation (`sample_gpx_route`), and checksummed NMEA `$GPGGA`/`$GPRMC` formatter.
- **Create:** `host/devices/qiv_gnss.hpp` & `host/devices/qiv_gnss.cpp` — Host `QivGnssDevice` on `QivBus` (`QIV_DEV_GNSS = 8`), zero-idle event-driven fix publisher, seqlock writer, IRQ notification, and live hot-switch API.
- **Modify:** `host/devices/CMakeLists.txt`, `host/devices/device_set.hpp`, `host/devices/device_set.cpp` — Build `qiv_gnss.cpp` and wire `DeviceSetConfig::enable_gnss` + `DeviceSet::gnss_device()`.
- **Create:** `guest/kernel/drivers/qiv/qiv_gnss.c` — Linux 6.1 built-in `qiv_bus` driver exposing `/dev/qiv_gnss` (`0660`), IRQ-driven `wait_queue_head_t`, IOCTLs (`START`, `STOP`, `GET_FIX`, `WAIT_FIX`), and `release()` auto-stop safety.
- **Modify:** `guest/kernel/drivers/qiv/Kconfig`, `guest/kernel/drivers/qiv/Makefile`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment` — Enable `CONFIG_QIV_GNSS=y` on both `dev` and `shipping` kernels.
- **Create:** `guest/android/hardware/qiv/gnss/{Android.bp,qiv-gnss.rc,service.cpp,QivGnss.hpp,QivGnss.cpp}` — Android 16 AIDL V7 (`android.hardware.gnss-V7-ndk`) `android.hardware.gnss-service.qiv` (`IGnss/default`, `user gps`, `group gps`, `0` idle timers when stopped).
- **Modify:** `guest/android/device/qiv/qivplayer/{manifest_qiv.xml,ueventd.qivplayer.rc,qivplayer_x86_64.mk,feature_evidence.tsv}` & `sepolicy/{device.te,file_contexts,qiv_hal.te}` & `guest/tests/golden/features_{angle,vk11,vk12}.txt` — Register VINTF v7, DAC `0660 gps gps`, SELinux `qiv_gnss_device` + `neverallow appdomain`, install `android.hardware.gnss-service.qiv`, honestly restore `android.hardware.location.gps.xml`, update `feature_evidence.tsv` (`22` rows) and golden feature lists.
- **Create:** `guest/tests/qiv_gnss_test_apk/{Android.bp,AndroidManifest.xml,src/com/qivplayer/gnss/test/GnssTestActivity.java}` — Staged-only debug probe APK exercising real `LocationManager.GPS_PROVIDER` (`ACCESS_FINE_LOCATION`) and verifying `/dev/qiv_gnss` open denial from `appdomain`.
- **Modify:** `tools/build_aosp16.sh` — Overlay & stage `<STAGE_DIR>/qiv_gnss_test.apk` on `dev` builds; clean stale copies and reject presence in `shipping`, `*-user`, and `target_files`.
- **Modify:** `host/app/instance_manager.{hpp,cpp}`, `host/shell/imgui_overlay.{hpp,cpp}`, `host/app/main.cpp`, `host/app/headless_runner.cpp` — Persist per-instance Virtual Location settings, add privacy-first **Location** tab to Device Settings (`kTabs[]`), and wire live `HudUiActionKind::SetGnssLocation` hot-switching.
- **Create:** `guest/tests/fuzz_gnss_gpx.cpp` & `host/tests/test_phase7b_gnss.cpp` — Linux libFuzzer+ASan/UBSan GPX/wire fuzzer (wired into `tools/ci_linux_check.sh` Step 6/8) and Windows Catch2 unit tests (`[phase7b][gnss]`).
- **Modify:** `host/tests/CMakeLists.txt`, `host/tests/test_android_hal_logic.cpp`, `host/tests/test_phase7b_hw.cpp`, `tools/run_hw_nightly.ps1` — Add live WHPX gate `[phase7b][hw][gnss]`, `find_bzimage_path` candidate kernel resolution, and sync D16 nightly inventory (`52` filters / `102` `[hw]~[soak]` / `104` total `[hw]`).
- **Create:** `docs/plans/phase-7b/7B2-GNSS-AUDIT.md` — Candidate kernel/AOSP hashes, live WHPX `[phase7b][hw][gnss]` & `[phase7a5][hw][features]` evidence, and GPX fuzz stats.

---

### Task 1: Paravirtual GNSS ABI (`qiv_gnss_abi.h`), Pure C++23 Location/GPX Engine & ASan/UBSan Fuzz Harness

**Files:**
- Modify: `common/include/qiv/abi/qiv_bus_abi.h` (add `QIV_DEV_GNSS = 8`)
- Create: `common/include/qiv/abi/qiv_gnss_abi.h`
- Create: `host/devices/qiv_gnss_location.hpp`
- Create: `guest/tests/fuzz_gnss_gpx.cpp`
- Modify: `tools/ci_linux_check.sh` (add C11/C++23 GNSS ABI static check in Step 3/8 and 20,000-run `fuzz_gnss_gpx` in Step 6/8; preserve LF!)
- Create: `host/tests/test_phase7b_gnss.cpp`
- Modify: `host/tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `common/include/qiv/abi/qiv_bus_abi.h` (`QivDeviceId`, `QIV_GPA_RINGS_BASE`)
- Produces (`common/include/qiv/abi/qiv_gnss_abi.h`):
  - `QIV_DEV_GNSS = 8` in `enum QivDeviceId`
  - `QIV_GNSS_MAGIC = 0x51474E53u`, `QIV_GNSS_VERSION = 1u`, `QIV_GNSS_RING_SIZE = 4096u`, `QIV_GNSS_AUX_SIZE = 4096u`
  - `QIV_GNSS_MIN_INTERVAL_MS = 200u`, `QIV_GNSS_MAX_INTERVAL_MS = 60000u`, `QIV_GNSS_DEFAULT_INTERVAL_MS = 1000u`
  - `QIV_GNSS_STATE_STOPPED = 0u`, `QIV_GNSS_STATE_RUNNING = 1u`
  - `QIV_GNSS_IOC_START = 0x51470001u`, `QIV_GNSS_IOC_STOP = 0x51470002u`, `QIV_GNSS_IOC_GET_FIX = 0x51470003u`, `QIV_GNSS_IOC_WAIT_FIX = 0x51470004u`
  - `struct QivGnssStartParams` (16 B), `struct QivGnssFix` (80 B), `struct QivGnssWaitReq` (88 B), `struct QivGnssControlPage` (4096 B)
- Produces (`namespace qiv::gnss` in `host/devices/qiv_gnss_location.hpp`):
  - `struct CityPreset { std::string_view id; std::string_view label; double latitude_deg; double longitude_deg; double altitude_m; };`
  - `[[nodiscard]] inline std::span<const CityPreset> city_presets() noexcept` (8 curated presets; default `"san_francisco"` `37.7749, -122.4194, 16.0`)
  - `[[nodiscard]] inline const CityPreset* find_city_preset(std::string_view id) noexcept`
  - `struct GnssWaypoint { double latitude_deg = 0.0; double longitude_deg = 0.0; double altitude_m = 0.0; };`
  - `struct GnssRouteSample { GnssWaypoint point{}; float speed_mps = 0.0f; float bearing_deg = 0.0f; };`
  - `inline constexpr size_t kMaxGpxBytes = 4u * 1024u * 1024u; inline constexpr size_t kMaxGpxWaypoints = 65536u;`
  - `[[nodiscard]] inline bool is_valid_lat_lon(double lat, double lon) noexcept`
  - `[[nodiscard]] inline QivGnssFix sanitize_gnss_fix(const QivGnssFix& raw) noexcept`
  - `[[nodiscard]] inline uint32_t clamp_gnss_interval_ms(uint32_t raw_ms) noexcept`
  - `[[nodiscard]] inline std::expected<std::vector<GnssWaypoint>, std::string> parse_gpx_route(std::string_view xml_text)`
  - `[[nodiscard]] inline GnssRouteSample sample_gpx_route(std::span<const GnssWaypoint> route, double elapsed_sec, double speed_mps, bool loop) noexcept`
  - `[[nodiscard]] inline std::string format_nmea_gpgga(const QivGnssFix& fix)` & `format_nmea_gprmc(const QivGnssFix& fix)`

- [ ] **Step 1: Write failing Catch2 tests in `host/tests/test_phase7b_gnss.cpp` and register it in `host/tests/CMakeLists.txt`**
  - Assert ABI sizes/constants (`QIV_DEV_GNSS == 8u`, `sizeof(QivGnssFix) == 80u`, `sizeof(QivGnssWaitReq) == 88u`, `sizeof(QivGnssControlPage) == 4096u`, `QivBus` rings aperture fits `QIV_GNSS_RING_SIZE + QIV_GNSS_AUX_SIZE`).
  - Assert `parse_gpx_route` parses valid `<trkpt>`, `<rtept>`, `<wpt>` with `<ele>`, and rejects `NaN`/`Inf`, `lat=95.0`, `lon=-200.0`, `> kMaxGpxBytes`, truncated/unclosed XML, entity expansion bombs, and empty tracks (Review Focus #1).
  - Assert `sample_gpx_route` interpolates mid-segment lat/lon/alt/bearing accurately, clamps at end when `loop == false`, and wraps cleanly when `loop == true`.
  - Assert `sanitize_gnss_fix` clears `QIV_GNSS_FIX_VALID` on `NaN`/`Inf`/out-of-range coordinates, `clamp_gnss_interval_ms(0) == 200u`, `clamp_gnss_interval_ms(UINT32_MAX) == 60000u` (Review Focus #2), and NMEA `$GPGGA`/`$GPRMC` XOR checksums verify cleanly.
- [ ] **Step 2: Run Windows build to verify RED failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
  - Expected: FAIL (`qiv_gnss_abi.h` / `qiv_gnss_location.hpp` not found).
- [ ] **Step 3: Implement `qiv_bus_abi.h` (`QIV_DEV_GNSS = 8`), `qiv_gnss_abi.h`, `qiv_gnss_location.hpp`, `fuzz_gnss_gpx.cpp`, and `ci_linux_check.sh` Step 3 & Step 6 wiring**
- [ ] **Step 4: Verify GREEN on Windows Catch2 (`[phase7b][gnss]`) and WSL2 `ci_linux_check.sh` (`20,000` `fuzz_gnss_gpx` runs under ASan+UBSan)**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors` then `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase7b][gnss]"`
  - Run in WSL2: `QIV_ORACLE_FUZZ_SECONDS=10 bash tools/ci_linux_check.sh`
  - Expected: Catch2 PASS, `[Linux GnssGpx libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)`, `ALL CHECKS PASSED`.
- [ ] **Step 5: Commit** (`feat(gnss): add paravirtual GNSS ABI, GPX location engine, and ASan/UBSan fuzzer`)

---

### Task 2: Host `QivGnssDevice` & `DeviceSet` Wiring

**Files:**
- Create: `host/devices/qiv_gnss.hpp`
- Create: `host/devices/qiv_gnss.cpp`
- Modify: `host/devices/CMakeLists.txt`
- Modify: `host/devices/device_set.hpp`
- Modify: `host/devices/device_set.cpp`
- Modify: `host/tests/test_phase7b_gnss.cpp`

**Interfaces:**
- Consumes: `common/include/qiv/abi/qiv_gnss_abi.h`, `host/devices/qiv_gnss_location.hpp`, `host/vmm/qiv_bus.hpp` (`QivBus::register_device`, `raise_device_irq`)
- Produces (`namespace qiv::devices`):
  - `struct QivGnssConfig { std::string mode = "fixed"; std::string preset_id = "san_francisco"; double latitude_deg = 37.7749; double longitude_deg = -122.4194; double altitude_m = 16.0; std::string gpx_path; double gpx_speed_mps = 10.0; bool gpx_loop = true; };`
  - `class QivGnssDevice`: `create(QivBus&, const QivGnssConfig&)`, `start()`, `stop()`, `set_fixed_location(double lat, double lon, double alt_m)`, `set_gpx_route(std::vector<qiv::gnss::GnssWaypoint> route, double speed_mps, bool loop)`, `apply_config(const QivGnssConfig&)`, `is_streaming()`, `fixes_published()`, `is_guest_ready()`, `is_failed()`, `control_page_for_test()`, `doorbell_offset_for_test()`
  - `DeviceSetConfig::enable_gnss`, `DeviceSetConfig::gnss_cfg`, `DeviceSet::gnss_device()`

- [ ] **Step 1: Add failing WHPX/QivBus unit tests for `QivGnssDevice` in `host/tests/test_phase7b_gnss.cpp`**
  - Verify `QivGnssDevice::create()` maps `QIV_DEV_GNSS = 8`, initializes `QIV_GNSS_MAGIC` / `host_ready = 1`, and publishes **0 fixes** (`is_streaming() == false`, `fixes_published() == 0`) over 300 ms while `stream_state == QIV_GNSS_STATE_STOPPED` (Review Focus #3).
  - Verify setting `stream_state = QIV_GNSS_STATE_RUNNING` + `req_min_interval_ms = 0` (hostile zero-interval flood, Review Focus #2) and ringing doorbell publishes the first fix immediately (`fix_seq` even, `flags & QIV_GNSS_FIX_VALID`, exact `lat`/`lon`), clamps pacing to `>= 200 ms`, hot-switches live via `set_fixed_location(51.5074, -0.1278, 11.0)`, and halts publishing within `<= 250 ms` upon `QIV_GNSS_STATE_STOPPED` + doorbell.
  - Verify GPX route playback advances along waypoints while `RUNNING` and rejects invalid/NaN `set_fixed_location` without corrupting active coordinates.
- [ ] **Step 2: Run Windows build to verify RED failure**
  - Expected: FAIL (`qiv_gnss.hpp` not found).
- [ ] **Step 3: Implement `QivGnssDevice` (`host/devices/qiv_gnss.{hpp,cpp}`) and wire `DeviceSet` (`device_set.{hpp,cpp}`, `CMakeLists.txt`)**
  - Worker waits on `WaitForMultipleObjects({stop_event_, wake_event_, bus_alloc_.doorbell_event}, FALSE, INFINITE)` when `STOPPED`, and uses bounded `WaitForMultipleObjects(..., clamped_interval_ms)` ONLY while `RUNNING`. Seqlock write protocol: increment `fix_seq` to odd (`release`), write `latest_fix` with `std::atomic_thread_fence`, increment `fix_seq` to even (`release`), then `bus_->raise_device_irq(bus_alloc_.slot)`.
- [ ] **Step 4: Run Windows Catch2 `[phase7b][gnss]` & `~[hw]` + `clang-tidy` to verify GREEN**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`, `.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase7b][gnss]"`, `.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo`
  - Expected: PASS, 0 warnings.
- [ ] **Step 5: Commit** (`feat(gnss): add zero-idle host QivGnssDevice and DeviceSet integration`)

---

### Task 3: Guest Linux 6.1 Paravirtual GNSS Driver (`/dev/qiv_gnss`)

**Files:**
- Create: `guest/kernel/drivers/qiv/qiv_gnss.c` (`SPDX-License-Identifier: GPL-2.0-only`)
- Modify: `guest/kernel/drivers/qiv/Kconfig`
- Modify: `guest/kernel/drivers/qiv/Makefile`
- Modify: `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`
- Modify: `host/tests/test_phase7b_gnss.cpp`

**Interfaces:**
- Consumes: `common/include/qiv/abi/qiv_gnss_abi.h`, `guest/kernel/drivers/qiv/qiv_bus.h` (`qiv_register_driver`, `qiv_bus_ring_doorbell`, `qiv_bus_set_device_ready`)
- Produces: `/dev/qiv_gnss` (`miscdevice`, `mode = 0660`) supporting `QIV_GNSS_IOC_START`, `QIV_GNSS_IOC_STOP`, `QIV_GNSS_IOC_GET_FIX`, `QIV_GNSS_IOC_WAIT_FIX`, IRQ-driven `wait_queue_head_t`, and `release()` refcount auto-stop.

- [ ] **Step 1: Add failing Catch2 contract test in `host/tests/test_phase7b_gnss.cpp`**
  - Verify `guest/kernel/drivers/qiv/qiv_gnss.c` exists with `GPL-2.0-only`, registers `QIV_DEV_GNSS`, calls `request_irq`, implements all 4 IOCTLs, clamps `wait_req.timeout_ms`, and sends `QIV_GNSS_STATE_STOPPED` + `qiv_bus_ring_doorbell` in `qiv_gnss_release` (Review Focus #3); verify `Kconfig`, `Makefile`, and `linux-6.1-qiv-x86_64.fragment` enable `CONFIG_QIV_GNSS=y`.
- [ ] **Step 2: Run `[phase7b][gnss]` to verify RED failure**
- [ ] **Step 3: Implement `guest/kernel/drivers/qiv/qiv_gnss.c` and wire `Kconfig`, `Makefile`, and `linux-6.1-qiv-x86_64.fragment`**
  - Follow `guest/kernel/drivers/qiv/qiv_camera.c`'s exact probe/remove/refcount pattern plus `request_irq(qdev->gsi, qiv_gnss_irq_handler, IRQF_SHARED, "qiv_gnss", gdev)` waking `wait_queue_head_t` on every host fix or `STOP` transition; `QIV_GNSS_IOC_WAIT_FIX` blocks in `wait_event_interruptible_timeout` bounded to `[50, 30000]` ms and copies the seqlocked `QivGnssFix` cleanly to userspace.
- [ ] **Step 4: Build candidate Linux 6.1.193 `bzImage` (both `dev` and `shipping` config verification) into isolated `..\qiv-deps\stage\aosp16-7b2` and verify Catch2 GREEN**
  - Run in WSL2: `bash guest/kernel/scripts/build_kernel.sh /mnt/j/DevDrive/qiv-deps/stage/aosp16-7b2` and verify `grep -q '^CONFIG_QIV_GNSS=y$' /mnt/j/DevDrive/qiv-deps/stage/aosp16-7b2/kernel.config` (without touching `build/guest/bzImage`).
  - Run Catch2 `[phase7b][gnss]` + `check_hygiene.py`.
  - Expected: Kernel builds cleanly with 0 warnings on `qiv_gnss.c`, `CONFIG_QIV_GNSS=y` present, Catch2 PASS.
- [ ] **Step 5: Commit** (`feat(kernel): add /dev/qiv_gnss interrupt-driven paravirtual GNSS driver`)

---

### Task 4: Android 16 AIDL V7 GNSS HAL, SELinux Policy, Feature Evidence, Golden Baselines & Debug Probe APK

**Files:**
- Create: `guest/android/hardware/qiv/gnss/{Android.bp,qiv-gnss.rc,service.cpp,QivGnss.hpp,QivGnss.cpp}`
- Modify: `guest/android/device/qiv/qivplayer/manifest_qiv.xml`
- Modify: `guest/android/device/qiv/qivplayer/ueventd.qivplayer.rc`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/{device.te,file_contexts,qiv_hal.te}`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`
- Modify: `guest/android/device/qiv/qivplayer/feature_evidence.tsv`
- Modify: `guest/tests/golden/{features_angle.txt,features_vk11.txt,features_vk12.txt}`
- Create: `guest/tests/qiv_gnss_test_apk/{Android.bp,AndroidManifest.xml,src/com/qivplayer/gnss/test/GnssTestActivity.java}`
- Modify: `tools/build_aosp16.sh`
- Modify: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: `/dev/qiv_gnss` (`common/include/qiv/abi/qiv_gnss_abi.h`), AOSP 16 `android.hardware.gnss-V7-ndk` (`BnGnss`, `IGnssCallback`, `GnssLocation`, `ElapsedRealtime`, `GnssSignalType`)
- Produces:
  - Vendor AIDL service `android.hardware.gnss-service.qiv` (`IGnss/default`, VINTF version `7`, `user gps`, `group gps`, `hal_gnss_default`)
  - Honest `android.hardware.location.gps.xml` feature + `feature_evidence.tsv` row + golden `features_{angle,vk11,vk12}.txt`
  - Staged-only debug probe APK `<STAGE_DIR>/qiv_gnss_test.apk` (`com.qivplayer.gnss.test/.GnssTestActivity`) logging `QIV_GNSS_FIX lat=<d> lon=<d> alt=<d> acc=<f> dev_open_denied=<0|1>` and `QIV_GNSS_STOPPED`

- [ ] **Step 1: Write failing Catch2 tests in `host/tests/test_android_hal_logic.cpp` (`[hal][gnss]`)**
  - Verify `manifest_qiv.xml` declares `android.hardware.gnss` version `7` `IGnss/default`; `ueventd.qivplayer.rc` sets `/dev/qiv_gnss 0660 gps gps`; `device.te`/`file_contexts`/`qiv_hal.te` define `qiv_gnss_device`, allow `hal_gnss_default`, and enforce `neverallow appdomain qiv_gnss_device` (Review Focus #4).
  - Verify `qivplayer_x86_64.mk` installs `android.hardware.gnss-service.qiv` + `android.hardware.location.gps.xml`, does NOT list `QivGnssTestApk` in `PRODUCT_PACKAGES` or `PRODUCT_PACKAGES_DEBUG`, `feature_evidence.tsv` has `android.hardware.location.gps.xml`, all three golden feature files contain `feature:android.hardware.location.gps` in sorted order, and `tools/build_aosp16.sh` stages `qiv_gnss_test.apk` on `dev` while guarding `shipping`/`*-user`/`target_files` (Review Focus #5).
- [ ] **Step 2: Run `[hal][gnss]` to verify RED failure**
- [ ] **Step 3: Implement `guest/android/hardware/qiv/gnss/*`, SELinux/VINTF/feature/golden files, `guest/tests/qiv_gnss_test_apk/*`, and `tools/build_aosp16.sh` wiring**
  - `QivGnss::setCallback()` reports honest capabilities `CAPABILITY_SCHEDULING | CAPABILITY_SINGLE_SHOT`, `GnssSystemInfo{2025, "QivPlayer Virtual GNSS AIDL v7"}`, and GPS + GLONASS `GnssSignalType`s; extension getters return `ScopedAStatus::ok()` with `*out = nullptr` (no fake measurements/geofence/antenna claims).
  - Worker thread sleeps on `std::condition_variable` while inactive; on `start()` opens `/dev/qiv_gnss`, calls `QIV_GNSS_IOC_START`, loops on `QIV_GNSS_IOC_WAIT_FIX`, sets `GnssLocation.elapsedRealtime` from `CLOCK_BOOTTIME`, emits `gnssLocationCb` + optional `gnssSvStatusCb` (8 synthetic GPS/GLONASS SVs when `startSvStatus()` active) + optional `gnssNmeaCb` (when `startNmea()` active); on `stop()`/`close()` calls `QIV_GNSS_IOC_STOP` and closes fd immediately.
- [ ] **Step 4: Verify GREEN (`[hal][gnss]`, `check_feature_evidence.py`, `check_hygiene.py`, WSL2 `shellcheck tools/build_aosp16.sh`)**
  - Expected: `check_feature_evidence.py` reports `PASSED (22 declared feature XMLs evidenced)`, ShellCheck 0 warnings, Catch2 PASS.
- [ ] **Step 5: Commit** (`feat(android): add AIDL V7 android.hardware.gnss-service.qiv HAL, SELinux, and GPS feature evidence`)

---

### Task 5: Per-Instance Virtual Location Persistence & Privacy-First Device Settings UI

**Files:**
- Modify: `host/app/instance_manager.hpp` & `host/app/instance_manager.cpp`
- Modify: `host/shell/imgui_overlay.hpp` & `host/shell/imgui_overlay.cpp`
- Modify: `host/app/main.cpp` & `host/app/headless_runner.cpp`
- Modify: `host/tests/test_phase7b_gnss.cpp`

**Interfaces:**
- Consumes: `host/devices/qiv_gnss.hpp` (`QivGnssConfig`, `QivGnssDevice`), `host/devices/qiv_gnss_location.hpp` (`city_presets`, `find_city_preset`, `parse_gpx_route`), `host/devices/device_set.hpp` (`enable_gnss`, `gnss_cfg`, `gnss_device()`)
- Produces:
  - `InstanceConfig` fields: `gnss_mode` (`"fixed"` / `"gpx"`), `gnss_preset_id` (`"san_francisco"`), `gnss_latitude` (`37.7749`), `gnss_longitude` (`-122.4194`), `gnss_altitude_m` (`16.0`), `gnss_gpx_path`, `gnss_gpx_speed_mps` (`10.0`), `gnss_gpx_loop` (`true`)
  - `qiv::app::sanitize_gnss_config(InstanceConfig& cfg)`
  - `HudUiActionKind::SetGnssLocation` + Device Settings `"Location"` tab (`kTabs[]`, 9 tabs)

- [ ] **Step 1: Add failing Catch2 tests in `host/tests/test_phase7b_gnss.cpp`**
  - Verify `InstanceManager::save_instance` / `load_instance` round-trips all `gnss_*` fields, legacy `config.json` without `gnss_*` defaults cleanly to `"fixed"` / `"san_francisco"` (`37.7749, -122.4194, 16.0`), and hostile JSON values (`lat=NaN`, `lon=999`, `mode="exec"`, `gpx_speed_mps=-5`) sanitize cleanly to safe defaults.
  - Verify `main.cpp` and `headless_runner.cpp` enable `dcfg.enable_gnss = true` and forward `HudUiActionKind::SetGnssLocation` live to `devices->gnss_device()->apply_config(...)`.
- [ ] **Step 2: Run `[phase7b][gnss]` to verify RED failure**
- [ ] **Step 3: Implement `InstanceConfig` persistence, Device Settings `"Location"` tab, and live `main.cpp` / `headless_runner.cpp` plumbing**
  - UI displays an explicit privacy note (`"Virtual location only — QivPlayer never reads your PC's real location."`), City Preset dropdown (8 presets + `"Custom"`), manual Latitude / Longitude / Altitude inputs, optional GPX Route file picker + speed (m/s) + loop toggle with inline validation feedback, and live Apply button (no VM restart needed).
- [ ] **Step 4: Verify GREEN (`clang-cl-relwithdebinfo` + `clang-cl-release -WarningsAsErrors`, `~[hw]` JUnit 0 skips, `clang-tidy` 0 warnings)**
- [ ] **Step 5: Commit** (`feat(ui): add privacy-first Virtual Location tab and per-instance GNSS config`)

---

### Task 6: Candidate AOSP 16 Build (`aosp16-7b2`), Live WHPX Gate `[phase7b][hw][gnss]`, Regression Gates & Audit Report

**Files:**
- Modify: `host/tests/test_phase7b_hw.cpp` (add `find_bzimage_path` + `[phase7b][hw][gnss]`)
- Modify: `tools/run_hw_nightly.ps1` (register `[phase7b][hw][gnss]` -> `52` filters / `102` `[hw]~[soak]` / `104` total `[hw]`)
- Create: `docs/plans/phase-7b/7B2-GNSS-AUDIT.md`

- [ ] **Step 1: Implement `[phase7b][hw][gnss]` in `host/tests/test_phase7b_hw.cpp` and register in `tools/run_hw_nightly.ps1`**
  - Verify D16 parity (`52` disjoint filters = `102` `[hw]~[soak]`, `104` total `[hw]`, `0` duplicates/missing/extra) and PS 5.1 syntax clean.
  - Gate assertions:
    1. `stat` + `ls -Z` on `/dev/qiv_gnss` confirms `0660 gps gps` and `u:object_r:qiv_gnss_device:s0`.
    2. `service check android.hardware.gnss.IGnss/default` returns `found`; `pm list features` includes `feature:android.hardware.location.gps`.
    3. **Pre-session zero-idle check:** `devices->gnss_device()->is_streaming() == false`, `fixes_published() == 0`, settled host idle CPU `< 1.0%`.
    4. Install staged `qiv_gnss_test.apk`, `pm grant com.qivplayer.gnss.test android.permission.ACCESS_FINE_LOCATION`, set host location to Tokyo (`35.6762, 139.6503, 40.0`), launch `GnssTestActivity`, verify `QIV_GNSS_FIX` reports Tokyo (`|lat - 35.6762| < 0.001`, `|lon - 139.6503| < 0.001`) AND `dev_open_denied=1` (`neverallow appdomain qiv_gnss_device`).
    5. **Live hot-switch:** Call `devices->gnss_device()->set_fixed_location(51.5074, -0.1278, 11.0)` while session is active -> verify next `QIV_GNSS_FIX` reports London (`|lat - 51.5074| < 0.001`, `|lon - (-0.1278)| < 0.001`) without restarting VM.
    6. **Stop & zero-idle check:** Stop `GnssTestActivity` (and test `am force-stop` / `SIGKILL` recovery) -> `is_streaming()` returns `false` within `<= 2 s`, `fixes_published()` stops incrementing, settled idle CPU `< 1.0%`, `SELinux Enforcing`, `0` QivPlayer/GNSS AVCs, `0` HLT exits, `0` presentation readbacks.
- [ ] **Step 2: Build candidate AOSP 16 image into `..\qiv-deps\stage\aosp16-7b2` (with candidate `bzImage`)**
  - Verify `out=/mnt/wsl/aosp-out`, `apex_sepolicy_tests` PASS, `dump.erofs` confirms `/vendor/bin/hw/android.hardware.gnss-service.qiv` present AND zero `QivGnssTestApk` in `/system/app`, and live `..\qiv-deps\stage\aosp16` + live `build\guest\bzImage` SHA-256 hashes remain byte-identical.
- [ ] **Step 3: Run live WHPX hardware gates on `QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b2` (confirming `qivplayer.exe` not running)**
  - Run: `[phase7b][hw][gnss]`, `[phase7a5][hw][features]` (exact golden match with `android.hardware.location.gps`), `[phase7b][hw][pagesize]`, `[phase7b][hw][ipv6]`, `[phase5][hw]` (with `ADB_LOCAL_TRANSPORT_MAX_PORT=5554`), `[phase6h][compat][hw]`.
  - Expected: 6/6 PASS, 0 skips, 0 AVCs.
- [ ] **Step 4: Write `docs/plans/phase-7b/7B2-GNSS-AUDIT.md`, run full Windows/WSL2/clang-tidy verification, dispatch ONE fresh whole-branch `research` reviewer (`Model: pro`), open PR, wait for 11/11 hosted CI & CodeQL, and stop at owner gate**
  - Commit docs, verify 11/11 hosted checks pass (including `Linux 6.1 Guest Kernel, QIV Drivers & Initramfs` compiling `qiv_gnss.c` and `Windows x64 ASan & Clang-Tidy`), and stop for owner approval before merge or promoting `aosp16-7b2` + `bzImage`.

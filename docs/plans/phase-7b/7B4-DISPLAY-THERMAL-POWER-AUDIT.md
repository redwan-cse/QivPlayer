<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.4 — Multi-Mode High-Refresh HWC3, Host VBlank Sync, Thermal/ADPF Power HALs, Standard DPI/20:9, Runtime Rotation, P-Core Pacing & Display Settings UX Audit

- **Date:** 2026-12-30
- **Branch:** `feat/phase-7b4-display-thermal-power`
- **Candidate AOSP 16 Image & Kernel:** `..\qiv-deps\stage\aosp16-7b4` (AOSP 16 built with `out=/mnt/wsl/aosp-out` ext4; Linux 6.1.193 candidate `bzImage` built with additive `QIV_ASG_IOCTL_GET_VBLANK` bounded seqlock in `qiv_asg.c` and 0 warnings; `dump.erofs --ls` verified `/bin/hw/android.hardware.thermal-service.qiv` with `AIBinder_linkToDeath`/`setOnUnlinked` death pruning, `/bin/hw/android.hardware.power-service.qiv`, updated `/bin/hw/android.hardware.graphics.composer3-service.qiv`, and their VINTF manifests in `vendor.erofs.img`, zero `android.hardware.power-service.example` in `vendor.erofs.img`, and zero `/system/app/QivHalProbeApk` inside `system.erofs.img`; live `..\qiv-deps\stage\aosp16` and live `build\guest\bzImage` verified byte-identical before and after)

---

## 1. Architecture & Contracts

1. **Multi-Mode High-Refresh HWC3 (`60 / 90 / 120 / 144 / 165 / 240 Hz` + Rotated Group) & Truthful Android 16/17 Display Metadata (`guest/android/hardware/qiv/hwc3/{vsync_thread.hpp,composer.hpp,service.cpp}`):**
   - Exposes `12` display modes on non-square displays (`configGroup 0`: boot `W x H` at `60 / 90 / 120 / 144 / 165 / 240 Hz`; `configGroup 1`: rotated `H x W` with standard Play Store DPI at `60 / 90 / 120 / 144 / 165 / 240 Hz`) and `6` modes on square panels (`configGroup 0` only).
   - Implements full HWC3 AIDL V3 `getDisplayConfigs`, `getDisplayConfigurations`, `getDisplayAttribute`, `getActiveConfig`, `getPreferredBootDisplayConfig`, `setActiveConfig`, `setActiveConfigWithConstraints` (emitting `VsyncPeriodChangeTimeline` and `onVsyncPeriodTimingChanged`), and fail-closed `EX_BAD_CONFIG` on invalid config IDs.
   - Reports truthful SDR/CLIENT display capabilities: `ColorMode::{NATIVE, SRGB}` + `RenderIntent::COLORIMETRIC`, empty `HdrCapabilities` (`0.0f` luminance), empty `DisplayCapabilities` (CLIENT composition), and `Transform::NONE` physical orientation.
2. **Host DXGI/DWM VBlank Telemetry & Additive Seqlocked `/dev/qiv_asg` Sync (`common/include/qiv/abi/qiv_asg_abi.h`, `guest/kernel/drivers/qiv/qiv_asg.c`, `host/devices/qiv_asg.{hpp,cpp}`, `host/shell/d3d11_swapchain.{hpp,cpp}`):**
   - Preserves the frozen Phase 7A.5 ABI verbatim (`QIV_ASG_VERSION == 2`, `QIV_VK_WIRE_PROTOCOL_VERSION == 4`, `QIV_VK_OPCODE_TABLE_HASH == 0x4794dda3ad649715`, `QIV_GRALLOC_HANDLE_NUM_INTS == 12`, `sizeof(QivAsgControlPage) == 4096`).
   - Adds cache-line-aligned 64-byte seqlocked `QivAsgVblankTelemetry` at offset `320` of `QivAsgControlPage` and read-only `QIV_ASG_IOCTL_GET_VBLANK` (`<= 16` bounded seqlock retries, zero extra IRQs/threads; host writer uses `exchange(odd_seq, acq_rel)` + `seq_cst` fence with zero `const_cast` in reader).
   - `D3D11SwapChain::query_vblank_timing()` dynamically resolves `DwmGetCompositionTimingInfo` from `dwmapi.dll` (falling back cleanly to QPC cadence when DWM is unavailable) and `hwc3/service.cpp` reads host phase/period/target Hz strictly while `vsync_enabled_ == true`, keeping `0%` idle wakeups when VSync is disabled.
3. **Zero-Idle AIDL `Thermal` (V3) & Leak-Free ADPF `Power` (V6) HALs (`common/include/qiv/thermal_power_model.hpp`, `guest/android/hardware/qiv/{thermal,power}/*`):**
   - Replaces AOSP `android.hardware.power-service.example` with lean `android.hardware.power-service.qiv` (`IPower/default` V6, `user nobody`, `PowerSessionTracker` bounded to `128` global / `32` per-UID sessions, `64` positive `tid > 0` threads, RAII cleanup on `close()` and destructor, `getSessionChannel` cleanly unsupported so zero stray FMQ polling threads spawn).
   - Ships `android.hardware.thermal-service.qiv` (`IThermal/default` V3, `user nobody`) reporting nominal `NONE` temperatures across `qiv-cpu`, `qiv-gpu`, `qiv-battery`, `qiv-skin`, and `qiv-pa` (`ThermalSensorType::PowerAmplifier = 5`), valid monotonic thresholds (`hot_c[0]` / `cold_c[0..6]` = `NaN`), bounded callback registries (`BoundedCallbackRegistry<..., 64>`) with `AIBinder_linkToDeath` / `AIBinder_DeathRecipient_setOnUnlinked` automatic dead-client pruning, and finite `forecastSkinTemperature(horizon)` (`32.0 C`) so `PowerManager.getThermalHeadroom(10)` returns an immediate finite headroom (`0.367`) with zero background polling.
4. **Standard Play Store DPI Buckets, `20:9` Phone Presets & `S3.6`-Gated SoC Metadata (`fluent_theme.cpp`, `telemetry.cpp`, `imgui_overlay.cpp`, `device_presets.{hpp,cpp}`, `instance_manager.{hpp,cpp}`, `apply_init_patch.sh` V8):**
   - Snaps Auto-DPI exclusively to standard Play Store buckets `{240 (<640p), 320, 420, 480, 640 (4K Portrait)}` and provides `17` categorized Tablet / Phone / UltraWide resolution presets up to `4K UHD` (`3840x2160@480` Tablet, `2160x3840@640` Phone, `2560x1440@420` QHD, `1440x3200@480` / `1440x2560@480`, `1080x2400@420` / `1080x1920@420`, `900x1600@320`, `720x1600@320` / `720x1280@320`, and 4 UltraWide presets).
   - Emits `androidboot.qiv_board_platform`, `androidboot.qiv_soc_manufacturer`, and `androidboot.qiv_soc_model` strictly inside the `S3.6` `should_emit_identity_overrides(...)` gate for catalog GPU presets (`parrot/SM6475`, `kalama/SM8550`, `sun/SM8750`), applied by `QIV_BOOT_PRODUCT_PROPS_PATCH_V8` before read-only commit while preserving authentic QivPlayer `ro.build.fingerprint`.
5. **Soft P-Core Scheduling & Cumulative WHPX CPUID Cache/Topology Leaves (`host/vmm/cpu_affinity.{hpp,cpp}`, `host/vmm/cpuid_topology.{hpp,cpp}`, `whpx_partition.{hpp,cpp}`, `vcpu.cpp`, `render_thread.cpp`):**
   - Applies soft P-core preference via `SetThreadSelectedCpuSets` on hybrid CPUs (`>= 2` P-core logical processors) for vCPU and ANGLE render threads; clean no-op on homogeneous or degenerate CPUs.
   - Submits cumulative partition-wide `Leaf 0x01` + `Leaf 0x04` (L1d/L1i/L2/L3 cache parameters) together with per-VP `Leaf 0x01` + `Leaf 0x0B` + `Leaf 0x1F` across all active VPs in `WHvPartitionPropertyCodeCpuidResultList2`, exposing all 4 cache levels and distinct per-vCPU `topology/core_id` in Linux 6.1 sysfs.
6. **Seamless Runtime Portrait↔Landscape Rotation Without Reboot & Display Settings UX (`display_runtime.{hpp,cpp}`, `instance_manager.{hpp,cpp}`, `instance_ipc.cpp`, `win32_window.{hpp,cpp}`, `imgui_overlay.{hpp,cpp}`, `main.cpp`):**
   - Rotates live via loopback ADB `cmd display set-user-preferred-display-mode <w> <h> 0 0 false` (refresh wildcard `"0"` avoiding Android 16 `Float.floatToIntBits` mismatch on `60.000004f`, explicit primary display ID `"0"`, and `storeMode="false"` working cleanly under non-root `shell` UID 2000 on both `userdebug` and `user` images) + `wm density <dpi>`, resizing non-fullscreen windows smoothly when the rotated frame arrives without rebooting the VM or killing running apps.
   - Adds Device Settings → Display cards for Maximum FPS dropdown (`15/30/60/90/120/144/165/240` with dynamic `(Monitor Max)` tag, applied live via host monotonic frame pacing across high-Hz/VSync-OFF monitors + live ADB `peak_refresh_rate`/`min_refresh_rate` push without reboot), Show FPS counter corner pill, VSync, Idle/AFK FPS reduction (`10/15/30` after 60 s idle with instant input wake and benchmark-mode immunity), Remember window position/size (`IsZoomed`-guarded persistence & non-client frame-inset-aware monitor-validated fail-closed restore), and QivPlayer custom cursor (initialized WORD-aligned 1 bpp monochrome AND mask).

---

## 2. Candidate Image & Kernel Hashes (`..\qiv-deps\stage\aosp16-7b4`)

| Artifact | SHA-256 | Notes |
|---|---|---|
| `system.erofs.img` | `830b5de3bc00ba90410891a31ce61eebf6eef638d45f10eae1fb24cba350c471` | `dump.erofs --ls`: zero `QivHalProbeApk` in `/system/app`, `init` V8 (`QIV_BOOT_PRODUCT_PROPS_PATCH_V8`) |
| `vendor.erofs.img` | `d45276aa66bef64596029062f3b631c00486bcbc3a8eb60343cbe879af99fdb2` | `dump.erofs --ls`: `android.hardware.thermal-service.qiv` (with binder death recipient), `android.hardware.power-service.qiv` (`tid > 0` + 32/UID cap), updated 12-mode `android.hardware.graphics.composer3-service.qiv` (`60–240 Hz` + integer-multiple idle VSync period + wrap saturation) + VINTF manifests; zero `power-service.example` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | Matches manifest |
| `userdata.ext4.img` | `63ebd364cd1abb5550ae1db52dcf2616a27af265f25388197d197ef9a229eec5` | Clean candidate userdata |
| `bzImage` (candidate 6.1.193) | `fa6ee9a970d2d7babcd601e68b663195b7865c13131fda5b0c4eb074dd627558` | Additive `QIV_ASG_IOCTL_GET_VBLANK` bounded seqlock in `qiv_asg.c`, 0 warnings |
| `kernel.config` | `614ceb7ade37bb8c8348e907b8b48bfa9950fc2df2f11b55ddd1c91e33b0091c` | Hardened stripped Linux 6.1.193 config |
| `qiv_hal_probe.apk` (dev-only staged) | `97c3036a0cc51384920214ce9d443c981c03b6aa5865440ea692323752640068` | Extended with `display_thermal_power`, `display_hold`, and `vblank_only` modes; excluded from `/system/app`, `shipping`, `*-user` |
| `IMAGE_MANIFEST.json` | `8479766d4d90a5e00bc982bfbb4c07bf76c96d898f09a9ea3930fe17a7445ebc` | Schema 1, `flavour=dev`, ABI frozen (`asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_ints=12`) |

**Untouched Live Stage & Live Kernel Verification (Verified Byte-Identical Before & After):**
- Live `..\qiv-deps\stage\aosp16\system.erofs.img`: `a11ad82e61f6e996bb35441a5a9d0c3b3f2a56c0e6c96f1a8597dbf07bf45a90`
- Live `..\qiv-deps\stage\aosp16\vendor.erofs.img`: `9679ca43f8f06c7c816e5b3623cb7e8d240fc60d3650b2e9cf8504af9db66293`
- Live `..\qiv-deps\stage\aosp16\android-ramdisk.cpio.gz`: `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`
- Live `..\qiv-deps\stage\aosp16\userdata.ext4.img`: `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`
- Live `..\qiv-deps\stage\aosp16\IMAGE_MANIFEST.json`: `414e8cc05d8e06ef05ef37f00ce4527e601a87de32bb9965fbaa41ef9462e8bc`
- Live `build\guest\bzImage`: `09c2056bb61571f679bac3be2a4c9ac7e21326f838750071cdf51d146096a44b`

---

## 3. Live WHPX Hardware Gates (`QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b4`)

All 9 gates executed sequentially with `qivplayer.exe` closed, isolated disposable `%TEMP%` userdata, and strict gate flags enabled (`0` skips):

| Filter | Result | Assertions | Duration | Key Measured Telemetry |
|---|---|---:|---:|---|
| `[phase7b][hw][display_hz]` | **PASS** (`0` skip) | `140` | `134.1 s` | **Part A (Neutral Desktop 1920x1080, 4 vCPUs, re-verified with 12-mode `60–240 Hz` HWC3):** `Display.getSupportedModes()` lists all 12 modes (`1920x1080@{60,90,120,144,165,240}` + `1080x1920@{60,90,120,144,165,240}`); live `60 -> 120 -> 165 -> 60 Hz` HWC3 switch verified in `mActiveSfDisplayMode`; live Portrait↔Landscape rotation at 120 Hz (`1920x1080 -> 1080x1920@120 -> 1920x1080@60`) without reboot (`pid_survived=2072`, identical `boot_id`); `ThermalHAL AIDL 3` connected (`qiv-{cpu,gpu,battery,skin,pa}` `mStatus=0`, binder death pruning enabled), `PowerManager.getThermalHeadroom(10)=0.367`; `android.hardware.power-service.qiv` live (`0` `power-service.example`), ADPF `16/16` session cycles; `/dev/qiv_asg` `QIV_ASG_IOCTL_GET_VBLANK` `rc=0` reading host DWM period (`6944000 ns`) + dynamic `IDLE_CAP` `target_hz=15`; CPUID 4 cache levels (`32K/32K/256K/20480K`) + 4 distinct `core_id`s (`0,1,2,3`); `idle=0.700%`, `stop_ms=27.1 ms`, `SELinux Enforcing`, `avcs=0`, `readbacks=0`, `hlt=0`. **Part B (Opt-In `S3.6` `adreno_740`):** `ro.board.platform=kalama`, `ro.soc.manufacturer=Qualcomm`, `ro.soc.model=SM8550`, authentic QivPlayer `ro.build.fingerprint` |
| `[phase7b][hw][hal_realism]` | **PASS** (`0` skip) | `70` | `69.9 s` | `batt=95% discharging 4298mV 324dC`, `accel_std=0.00538`, `gyro_std=0.00070`, `mag=47.2uT`, `prox=5.0`, `fused=3`, `pre_idle=0.583%`, `post_idle=0.934%`, `avcs=0` |
| `[phase7b][hw][audio_capture]` | **PASS** (`0` skip) | `68` | `115.2 s` | `fast_perf=12`, `burst=480`, `cap_frames=14400`, `rms=0.345`, `zc_hz=439.7`, `sigkill_stop_ms=0.0`, `idle=0.701%`, `avcs=0` |
| `[phase7b][hw][gnss]` | **PASS** (`0` skip) | `57` | `82.9 s` | `tokyo=(35.6762,139.6503)`, `london=(51.5074,-0.1278)`, `dev_open_denied=1`, `fixes=13`, `pre_idle=0.739%`, `post_idle=0.740%`, `stop_ms=42.9 ms`, `avcs=0`, `readbacks=0`, `hlt=0` |
| `[phase7b][hw][pagesize]` | **PASS** (`0` skip) | `49` | `60.7 s` | `page_size=4096`, `palign_4k=4096`, `palign_16k=16384`, `pcache_files=3`, `webview=com.android.webview`, `idle_cpu=0.974%`, `stop_ms=35.4 ms`, `avcs=0` |
| `[phase7a5][hw][features]` | **PASS** (`0` skip) | `57` | `131.4 s` | `sku=angle features=59 exact_golden=1` (`stop_ms=13.5 ms`), `sku=vk12 features=62 exact_golden=1` (`stop_ms=17.6 ms`), `readbacks=0`, `hlt=0` |
| `[phase5][hw]` | **PASS** (`0` skip) | `71` | `113.7 s` | Full Gaming Stack (Digitalis ARM64 + `pcache`, Vulkan + ASTC->BC7, WASD/360 touch, AAudio, NAT SSRF, Balloon) |
| `[phase6h][compat][hw]` | **PASS** (`0` skip) | `61` | `113.3 s` | `idle_cpu=0.430%`, `hlt_delta=0`, `gpuservice_pid=480`, `avcs=0` |
| `[phase4][hw]` | **PASS** (`0` skip) | `52` | `80.8 s` | Stripped AOSP 16 Launcher UI via ANGLE zero-copy, loopback ADB & balloon reclaim |

---

## 4. Fuzzing, Static Analysis & CI Verification

- **Linux CI (`tools/ci_linux_check.sh` — 8/8 PASS):** Hygiene (`spdx_files=158`, `lf_files=24`, `fuzz_corpus_files=117`, `adb_loopback_verified=1`), Supply-Chain Pins, Digitalis Proxy Self-Test (`9/9`), Feature Evidence (`23/23`), ShellCheck, C11/C++23 ABI + SPSC ASan/UBSan, `qiv_adbd` ASan, `libEGL_qiv.so`/`libGLESv2_qiv.so`, `fuzz_vulkan_wire` (`20,000` runs), `fuzz_qiv_net_ipv6` (`20,000` runs), `fuzz_gnss_gpx` (`20,000` runs), `fuzz_audio_capture` (`20,000` runs), **`fuzz_display_sync` (`20,000` runs, 0 crashes/leaks/UB)**, Lavapipe + VVL (`validation_errors=0`, `leaked_handles=0`), and 60 s Lavapipe Oracle Fuzz (`68,847` units, `0` validation aborts).
- **D16 Nightly Hardware Inventory (`tools/run_hw_nightly.ps1`):** `55` disjoint `[hw]~[soak]` filters = `107` tests, `DUPS=0`, `MISSING=0`, `EXTRA=0`.
- **Windows Tooling:** `clang-cl-relwithdebinfo` (`204/204`, `123,263` assertions) and `clang-cl-release` (`202/202`, `123,189` assertions) built `/W4 /WX` with `0` warnings; `clang-tidy` passed (`62` files, `0` warnings).

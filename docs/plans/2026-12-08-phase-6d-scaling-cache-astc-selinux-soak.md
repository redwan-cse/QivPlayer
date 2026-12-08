# Phase 6D: Dual-Target Scaling, Persistent Shader Cache, Full BISE ASTC, Universal Multi-Resolution Responsiveness, SELinux Enforcing & Soak Gates Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Complete QivPlayer's production performance, security, universal multi-resolution responsiveness, and polish milestones: auto-detected `<=8 GB` Laptop / Balanced / `>=16 GB` Desktop scaling with `WHvAdviseGpaRangeCodePin` unpin-on-minimize, persistent ANGLE (`EGL_ANDROID_blob_cache`) + Vulkan (`VkPipelineCache`) disk cache, full multi-partition BISE ASTC LDR→BC7 GPU compute transcoding, universal guest+host responsiveness across any resolution/orientation/DPI (`compute_recommended_dpi`, full `Launcher3QuickStep`, live `WM_DPICHANGED`, responsive Fluent modals/toolbars, crisp 1440p/4K downscaling, Borderless Fullscreen `F11`, Always-on-Top, Quick Mute), `androidboot.selinux=enforcing` audit + Play Store restart persistence, and configurable 2-hour Laptop & Desktop soak verification gates.

**Architecture:** Keep every subsystem modular and unit-testable without live VMs wherever possible. Separate pure policy/math (`classify_hardware`, `should_pin_guest_slabs`, `compute_recommended_dpi`, `ShaderDiskCache`, ASTC BISE reference/shader math, responsive UI layout helpers, `SoakPolicy`) from runtime host integration (`main.cpp`, `Win32Window`, `ImGuiOverlay`, `KeymapEditor`, `D3D11Compositor`, `AngleBackend`, `VulkanBackend`, `TextureTranscoder`, `InstanceManager`), and pair the Phase 6D AOSP rebuild (full `Launcher3QuickStep` + least-privilege vendor SELinux `.te` policies) with an automated permissive→enforcing AVC audit, a 5-resolution live Android verification matrix, and opt-in hardware soak gates.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 `/W4 /WX`, CMake + Ninja), Win32 / WHPX (`WHvAdviseGpaRangeCodePin`, Job Objects, Per-Monitor V2 DPI), D3D11 / HLSL `cs_5_0` + `ps_4_0` (`D3DCompile`), ANGLE EGL (`EGL_ANDROID_blob_cache`), dynamic Vulkan 1.3 (`vulkan-1.dll`, `VkPipelineCache`), AOSP 16 QPR2 (`Launcher3QuickStep`, vendor SELinux policy), Catch2 v3 (`qiv_host_tests.exe`), Windows PowerShell 5.1 (`tools/build.ps1`, `tools/ci-check.ps1`, `tools/run_soak_gate.ps1`).

**Spec:** [docs/design/2026-12-07-phase-6b-6c-6d-master-design.md](file:///j:/DevDrive/QivPlayer/docs/design/2026-12-07-phase-6b-6c-6d-master-design.md) (Part 3 — Phase 6D, Sections 6D.1–6D.5 and Section 5 Part 3 Done Gate), plus user-approved universal multi-resolution responsiveness (`Launcher3QuickStep` adaptive Phone/Tablet `Auto DPI` + host shell responsive UI) and missing shell controls (Borderless Fullscreen `F11`, Always-on-Top, Quick Mute).

## Global Constraints

- SPDX license header `// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` on line 1 of every new `.hpp`/`.cpp` file; LF line endings on all guest/shell scripts.
- Zero warnings under `clang-cl` `/W4 /WX` (`clang-cl-relwithdebinfo` and `clang-cl-asan`), zero `clang-tidy` warnings, Linux CI 5/5 PASS.
- Pre-D3D11 shell private working set `< 20 MiB` (`qivplayer.exe --benchmark-frames 60 --uncapped`, `d3d11_imgui_ws_mb <= 110 MiB`, `interop_ok=true`).
- Settled idle Android host CPU `< 1.0%`, `0` WHPX HLT exits, `0` presentation-path CPU readbacks (`angle->cpu_readback_count() + vk->cpu_readback_count() == 0`).
- Runtime slab pinning (`SlabAllocator::advise_pin_committed(true)`) MUST NEVER be enabled on hosts with `< 9 GiB` physical RAM, MUST automatically unpin on `WM_SIZE(SIZE_MINIMIZED)` and re-pin on restore, and `SlabAllocator::decommit_slab` MUST unpin a single slab defensively before `WHvUnmapGpaRange`.
- Strict loopback-only ADB (`127.0.0.1:<port>`, `ro.adb.secure=1`), `qiv_net` SSRF protections intact, zero proprietary binaries in Git, zero `permissive` domain hacks in SELinux policy.
- Never mutate `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` during automated tests; never push `main` to `origin/main` without explicit user approval.

## Review Focus

1. **Slab pin guardrail, minimize/restore thrash & pinned-slab decommit on `< 9 GiB` vs `>= 15 GiB` hosts:** Even if a user selects a Desktop preset or passes `--android-profile desktop` on an 8 GB laptop (`< 9 GiB`), `should_pin_guest_slabs(hardware, is_minimized)` MUST return `false`; on `>= 15 GiB` hosts, rapid minimize→restore cycles MUST toggle `advise_pin_committed(false)` / `(true)` idempotently, and `qiv_balloon` slab `decommit_slab()` MUST unpin before unmapping so decommit never fails on pinned slabs. *(Pinned in Task 1 tests.)*
2. **Corrupt, truncated, driver-mismatched, or oversized shader disk cache files:** A truncated blob, checksum mismatch, stale `VkPipelineCacheHeaderVersionOne` vendor/device/UUID mismatch, path-traversal key, or `> 256 MiB` cache growth MUST be rejected/evicted safely by `ShaderDiskCache` without crashing ANGLE/Vulkan startup or filling disk; writes MUST be atomic (`.tmp` + `MoveFileExW`). *(Pinned in Task 2 tests.)*
3. **Malformed ASTC bitstreams & out-of-range BISE/partition/dual-plane encodings:** Invalid ASTC block modes, out-of-range weight counts (`> 64`), zero-dimension / non-multiple mip textures (`10x6`, `13x9`), or 4-partition / dual-plane blocks with BISE trits/quints MUST never trigger HLSL out-of-bounds reads, infinite loops, or `D3DCompile` register-pressure failures, and MUST hit `>= 45 dB` (decode) / `>= 40 dB` (1-part BC7) / `>= 34 dB` (multi-part/dual-plane BC7). *(Pinned in Task 3 tests.)*
4. **Universal resolution/DPI/window-size edge cases & Fullscreen/Always-on-Top/Mute transitions:** Arbitrary custom resolutions (`540x540`, `960x540`, `1366x768`, `1600x900`, `1920x1080`, `2560x1080`, `2560x1440`, `3840x2160`, `540x960`, `720x1280`, `1080x1920`, `1440x2560`, `2160x3840`), `Rotate` orientation swaps, narrow portrait windows (`~480–540 px` wide), mixed-DPI `WM_DPICHANGED` monitor drags, and `F11` fullscreen↔windowed toggling MUST never clip modals/toolbars, trigger tablet mode on Portrait phones (`sw >= 600 dp`), lose `AimLocked` cursor clip bounds, or leak window styles. *(Pinned in Task 4 tests.)*
5. **SELinux `enforcing` boot regression & multi-resolution `Launcher3QuickStep` / Play Store persistence:** Switching to `androidboot.selinux=enforcing` and replacing `Launcher3QuickStepGo` with full `Launcher3QuickStep` MUST NOT break `virt_wifi`, `minradio`, `qiv_boot_complete.sh`, `/dev/qiv_audio` (Cromite WebAudio), `berberis.pcache`, or `qiv_blk3` Play Store overlay mount/icon persistence across `RestartDevice` and across all 5 tested resolutions (`960x540`, `1280x720`, `1920x1080 @ 120 Hz`, `1080x1920 Portrait`, `2560x1440 @ 120 Hz`). *(Pinned in Task 5 verification.)*
6. **Soak gate isolation & clean cancellation under Job Object memory cap:** Running `tools/run_soak_gate.ps1` or `[soak][hw]` MUST operate strictly on temporary copies of `userdata.ext4.img`, stay disabled during default `ci-check.ps1` unless `QIV_RUN_SOAK_GATE=1`, clean up Job Object / VM handles cleanly on early stop, and report machine-readable CSV + JSON telemetry. *(Pinned in Task 6 tests.)*

## File Structure

- **Create:**
  - `host/gfx/shader_disk_cache.hpp` / `host/gfx/shader_disk_cache.cpp` — Checksummed, atomic, 256 MiB LRU binary cache under `%LOCALAPPDATA%\QivPlayer\shader_cache\<luid>_<driver>\` + `VkPipelineCacheHeaderVersionOne` validator.
  - `host/tests/test_shader_disk_cache.cpp` — Unit + live ANGLE `EGL_ANDROID_blob_cache` & Vulkan `VkPipelineCache` persistence round-trip tests.
  - `guest/android/device/qiv/qivplayer/sepolicy/qiv_boot_setup.te` — Dedicated least-privilege vendor SELinux domain for `qiv_boot_complete.sh` + cleaned-up service domains (`qiv_setup_wifi`, `hal_radio_qiv`, `qiv_hal`) for `enforcing` boot.
  - `host/tests/test_phase6d_soak.cpp` — Pure soak telemetry evaluator + opt-in `[soak][hw]` Laptop 4 GB Cap and Desktop 1440p/4K 120 FPS soak gates.
  - `tools/run_soak_gate.ps1` — PowerShell 5.1 soak runner wrapping `[soak][hw]` with configurable `-Mode laptop|desktop|both`, `-Minutes 120`, `-Resolution 2560x1440|3840x2160`, and CSV/JSON telemetry export.
- **Modify:**
  - `host/shell/telemetry.hpp` / `host/shell/telemetry.cpp` — Updated `< 9 GiB` / `9..<15 GiB` / `>= 15 GiB` `classify_hardware` tiers, recommended display/refresh/GFX defaults, and `should_pin_guest_slabs(hw, minimized)`.
  - `host/vmm/slab_allocator.cpp` — Defensive single-slab `WHvAdviseGpaRangeCodeUnpin` prior to `WHvUnmapGpaRange` in `decommit_slab()` when pinned.
  - `host/gfx/vulkan_backend.hpp` / `host/gfx/vulkan_backend.cpp` — `resolve_gfx_backend_for_hardware`, dynamic `vkCreatePipelineCache`/`vkGetPipelineCacheData`/`vkDestroyPipelineCache` integration with `ShaderDiskCache`, and cache telemetry accessors.
  - `host/gfx/angle_api.hpp` / `host/gfx/angle_backend.hpp` / `host/gfx/angle_backend.cpp` — Load `eglSetBlobCacheFuncsANDROID`, attach thread-safe `ShaderDiskCache` callbacks, expose hit/miss/entry telemetry.
  - `host/gfx/texture_transcoder.hpp` / `host/gfx/texture_transcoder.cpp` — Full multi-partition (`1..4`), dual-plane, BISE trit/quint ASTC LDR 2D decoder + BC7 Mode 1 / Mode 6 selector in `CS_AstcToBc7` + `decode_astc_to_rgba8_for_test` (`CS_AstcDecodeRgba8`).
  - `host/gfx/CMakeLists.txt` / `host/tests/CMakeLists.txt` — Register `shader_disk_cache.cpp`, `test_shader_disk_cache.cpp`, and `test_phase6d_soak.cpp`.
  - `host/app/android_profile.hpp` — Switch default `androidboot.selinux=enforcing`.
  - `host/app/instance_manager.hpp` / `host/app/instance_manager.cpp` — `apply_hardware_defaults(...)`, `compute_recommended_dpi(width, height)`, `InstanceConfig::auto_dpi` (default `true`), auto-DPI updates in `rotate_instance_display(...)`.
  - `host/shell/d3d11_swapchain.hpp` / `host/shell/d3d11_swapchain.cpp` — Populate `AdapterInfo::driver_version` via `IDXGIAdapter::CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_ver)` for per-driver shader cache bucketing.
  - `host/shell/d3d11_compositor.cpp` — Lightweight 4-tap supersampled box filter when downscaling `> 1.5x` (`1440p`/`4K` guests on smaller monitors; zero extra VRAM/readbacks).
  - `host/shell/win32_window.hpp` / `host/shell/win32_window.cpp` — `WM_GETMINMAXINFO` min-size guard, `set_fullscreen(bool)` / `is_fullscreen()` (borderless monitor fullscreen with saved `WINDOWPLACEMENT`), `set_always_on_top(bool)` / `is_always_on_top()`, and `consume_dpi_changed(uint32_t& out_dpi)`.
  - `host/shell/fluent_icons.hpp` / `host/shell/fluent_theme.hpp` / `host/shell/fluent_theme.cpp` — Add `kMute`, `kPin`, `kFullscreen`, `kBackToWindow` glyphs; responsive modal/toolbar/card/dock layout helpers across arbitrary window widths (`420..3840 px`) and DPIs (`100%..250%`).
  - `host/shell/imgui_overlay.hpp` / `host/shell/imgui_overlay.cpp` — Live `on_dpi_changed(uint32_t new_dpi)` font/theme rebuild, responsive wrapping across `Device Manager`, `Device Settings` (with `960x540` & `1600x900` & `1440x2560` presets, `Auto DPI` checkbox, `160..640` DPI slider, `Save & Restart`, spec-aligned Performance presets), `Google Play` modal, `Boot Splash`, `Telemetry HUD` (Phase 6D fields), `Right Quick-Tool Dock` (Quick Mute button), `More (...)` menu (Borderless Fullscreen `F11`, Always-on-Top, Quick Mute).
  - `host/shell/keymap_editor.cpp` — Responsive 2-row wrapping top palette toolbar so `Save`, `+ Add Key`, `Reset FPS`, and `Done` never clip on Portrait or `960x540` windows.
  - `host/input/raw_input_bridge.hpp` / `host/input/raw_input_bridge.cpp` — Add `on_toggle_fullscreen` (`VK_F11`) callback alongside `VK_F2` and `VK_F12`.
  - `host/app/main.cpp` — Wire `HardwareProfile` defaults, `resolve_gfx_backend_for_hardware`, `SlabAllocator::advise_pin_committed` pin/unpin on minimize/restore, aggressive low-RAM balloon reclaim, `ShaderDiskCache` directory initialization, `WM_DPICHANGED` live rescaling, `F11` Borderless Fullscreen, Always-on-Top, Quick Mute persistence, `Save & Restart`, and Telemetry HUD Phase 6D fields.
  - `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` — Replace `Launcher3QuickStepGo` with full `Launcher3QuickStep` for responsive Phone (`5x5`) & Tablet (`6x5`) grids across every resolution/orientation.
  - `guest/android/device/qiv/qivplayer/init.qivplayer.rc`, `sepolicy/qiv_hal.te`, `sepolicy/file_contexts` — Dedicated `qiv_boot_setup` transition and least-privilege `enforcing` SELinux rules.
  - `host/tests/test_telemetry.cpp`, `host/tests/test_instance_manager.cpp`, `host/tests/test_fluent_shell.cpp`, `host/tests/test_texture_transcoder.cpp`, `host/tests/test_phase4_aosp_boot.cpp`, `host/tests/test_phase6b_reliability.cpp` — Updated & new TDD assertions for every Phase 6D task.
  - `README.md` — Mark Phase 6D complete with verified metrics.

---

### Task 1: Auto-Detected Dual-Target Hardware Scaling Profiles & Slab Pin/Unpin Guardrails (6D.1)

**Files:**
- Modify: `host/shell/telemetry.hpp:18-39`
- Modify: `host/shell/telemetry.cpp:84-131`
- Modify: `host/vmm/slab_allocator.cpp:209-248` (defensive single-slab unpin before `WHvUnmapGpaRange`)
- Modify: `host/gfx/vulkan_backend.hpp:27-38`
- Modify: `host/gfx/vulkan_backend.cpp` (`resolve_gfx_backend_for_hardware`)
- Modify: `host/app/instance_manager.hpp:140-152`
- Modify: `host/app/instance_manager.cpp` (`apply_hardware_defaults`)
- Modify: `host/app/main.cpp` (wire `HardwareProfile` defaults, `resolve_gfx_backend_for_hardware`, `advise_pin_committed` on start/minimize/restore, low-RAM aggressive balloon reclaim)
- Test: `host/tests/test_telemetry.cpp:6-30`
- Test: `host/tests/test_instance_manager.cpp`

**Interfaces:**
- Consumes: `qiv::vmm::SlabAllocator::advise_pin_committed(bool pin)`, `qiv::shell::Win32Window::is_minimized()`.
- Produces:
  - `qiv::shell::HardwareProfile` extended with `uint32_t default_width`, `uint32_t default_height`, `uint32_t default_dpi`, `uint32_t default_refresh_hz`, `bool prefer_angle_auto`, `bool aggressive_balloon_reclaim`.
  - `qiv::shell::classify_hardware(uint64_t host_ram_bytes, uint32_t logical_cpus) noexcept -> HardwareProfile` (thresholds: `< 9 GiB` `LowRamLaptop`, `9..<15 GiB` `Balanced`, `>= 15 GiB` `DesktopHighPerf`).
  - `qiv::shell::should_pin_guest_slabs(const HardwareProfile& hw, bool window_minimized) noexcept -> bool` (strict `< 9 GiB` guardrail + unpin on minimize).
  - `qiv::gfx::resolve_gfx_backend_for_hardware(GfxBackendChoice requested, bool prefer_angle_auto, bool vulkan_interop_ok) noexcept -> GfxBackendChoice`.
  - `qiv::app::apply_hardware_defaults(InstanceConfig& cfg, const qiv::shell::HardwareProfile& hw) noexcept`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_telemetry.cpp` and `host/tests/test_instance_manager.cpp`**

Update `test_telemetry.cpp` to assert exact Phase 6D.1 thresholds & guardrails (Review Focus #1):
```cpp
// < 9 GiB (e.g. 4 GiB, 8 GiB) -> LowRamLaptop
const auto laptop8 = qiv::shell::classify_hardware(8ULL << 30, 8);
REQUIRE(laptop8.tier == qiv::shell::HardwareTier::LowRamLaptop);
REQUIRE(laptop8.recommended_vcpus == 2);
REQUIRE(laptop8.initial_ram_mb == 1024);
REQUIRE(laptop8.max_ram_mb == 2048);
REQUIRE(laptop8.default_width == 1280u);
REQUIRE(laptop8.default_height == 720u);
REQUIRE(laptop8.default_dpi == 240u);
REQUIRE(laptop8.default_refresh_hz == 60u);
REQUIRE(laptop8.low_ram_guest == true);
REQUIRE(laptop8.pin_slabs == false);
REQUIRE(laptop8.prefer_angle_auto == true);
REQUIRE(laptop8.aggressive_balloon_reclaim == true);
REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(laptop8, false));

// 9..<15 GiB (e.g. 12 GiB) -> Balanced
const auto balanced12 = qiv::shell::classify_hardware(12ULL << 30, 8);
REQUIRE(balanced12.tier == qiv::shell::HardwareTier::Balanced);
REQUIRE(balanced12.recommended_vcpus == 4);
REQUIRE(balanced12.initial_ram_mb == 2048);
REQUIRE(balanced12.max_ram_mb == 4096);
REQUIRE(balanced12.default_width == 1920u);
REQUIRE(balanced12.default_height == 1080u);
REQUIRE(balanced12.default_dpi == 280u);
REQUIRE(balanced12.default_refresh_hz == 60u);
REQUIRE(balanced12.low_ram_guest == false);
REQUIRE(balanced12.pin_slabs == false);
REQUIRE(balanced12.prefer_angle_auto == false);

// >= 15 GiB (e.g. 16 GiB, 64 GiB) -> DesktopHighPerf
const auto desktop16 = qiv::shell::classify_hardware(16ULL << 30, 12);
REQUIRE(desktop16.tier == qiv::shell::HardwareTier::DesktopHighPerf);
REQUIRE(desktop16.recommended_vcpus == 4);
REQUIRE(desktop16.initial_ram_mb == 2048);
REQUIRE(desktop16.max_ram_mb == 4096);
REQUIRE(desktop16.default_width == 1920u);
REQUIRE(desktop16.default_height == 1080u);
REQUIRE(desktop16.default_dpi == 280u);
REQUIRE(desktop16.default_refresh_hz == 120u);
REQUIRE(desktop16.low_ram_guest == false);
REQUIRE(desktop16.pin_slabs == true);
REQUIRE(qiv::shell::should_pin_guest_slabs(desktop16, false));
REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(desktop16, true));

// Guardrail: forged pin_slabs=true on <9 GiB host MUST still return false (Review Focus #1).
auto forged = laptop8;
forged.pin_slabs = true;
REQUIRE_FALSE(qiv::shell::should_pin_guest_slabs(forged, false));
```
Add backend resolution tests in `test_instance_manager.cpp` verifying `"auto"` picks ANGLE on `LowRamLaptop`, Vulkan on `Balanced`/`DesktopHighPerf` when interop succeeds, and explicit `Angle`/`Vulkan` CLI flags always override `"auto"`, plus `apply_hardware_defaults(...)` assertions.

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`default_width`, `should_pin_guest_slabs`, `resolve_gfx_backend_for_hardware` missing).

- [ ] **Step 3: Implement Phase 6D.1 hardware classification, defensive slab unpin-before-decommit, backend resolution, and `main.cpp` slab pin/unpin**

- Implement updated `classify_hardware` (`< 9 GiB`, `9..<15 GiB`, `>= 15 GiB`) and `should_pin_guest_slabs` in `host/shell/telemetry.{hpp,cpp}` (`should_pin_guest_slabs` enforces `hw.host_ram_bytes >= (9ULL << 30) && hw.pin_slabs && !window_minimized`).
- In `host/vmm/slab_allocator.cpp`: track `std::atomic<bool> slabs_pinned{false}` in `SlabAllocator::State`; in `decommit_slab()`, if `slabs_pinned.load(acquire)` is true, issue a best-effort single-range `WHvAdviseGpaRange(..., WHvAdviseGpaRangeCodeUnpin, ...)` before `WHvUnmapGpaRange` so `qiv_balloon` reclaim works cleanly even while desktop pinning is enabled.
- Implement `resolve_gfx_backend_for_hardware` in `host/gfx/vulkan_backend.{hpp,cpp}` and `apply_hardware_defaults` in `host/app/instance_manager.{hpp,cpp}`.
- Wire `main.cpp`:
  - Seed default/new instances via `apply_hardware_defaults` from `hardware` when no explicit `--android-profile` override is set.
  - Use `resolve_gfx_backend_for_hardware(effective_gfx_choice, hardware.prefer_angle_auto, interop_ok)`.
  - Track `bool slabs_currently_pinned = false;` in the UI loop: right after `adopt_boot_result`, apply `should_pin_guest_slabs(hardware, window.is_minimized())`; on every minimize/restore transition of `window.is_minimized()`, call `vm->slabs().advise_pin_committed(want_pin)` only when `want_pin != slabs_currently_pinned`.
  - When `hardware.aggressive_balloon_reclaim` is true (or `launch_instance_cfg->smart_memory_reclaim`), enable `hud.memory.auto_reclaim = true` and shorten idle balloon reclaim interval on `LowRamLaptop`.

- [ ] **Step 4: Run targeted tests to verify GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell][telemetry]"; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance]"; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[vmm][slab]"`
Expected: ALL PASS (0 warnings).

- [ ] **Step 5: Commit**

```powershell
git add host/shell/telemetry.hpp host/shell/telemetry.cpp host/vmm/slab_allocator.cpp host/gfx/vulkan_backend.hpp host/gfx/vulkan_backend.cpp host/app/instance_manager.hpp host/app/instance_manager.cpp host/app/main.cpp host/tests/test_telemetry.cpp host/tests/test_instance_manager.cpp
git commit -m "feat(phase6d): wire 3-tier hardware scaling profiles and minimize-aware slab pinning"
```

---

### Task 2: Persistent Host GPU Shader & Pipeline Disk Cache (ANGLE + Vulkan) (6D.2)

**Files:**
- Create: `host/gfx/shader_disk_cache.hpp`
- Create: `host/gfx/shader_disk_cache.cpp`
- Modify: `host/shell/d3d11_swapchain.hpp:15-22` & `host/shell/d3d11_swapchain.cpp` (populate `AdapterInfo::driver_version` via `IDXGIAdapter::CheckInterfaceSupport`)
- Modify: `host/gfx/CMakeLists.txt`
- Modify: `host/gfx/angle_api.hpp:66-92`
- Modify: `host/gfx/angle_backend.hpp:84-135`
- Modify: `host/gfx/angle_backend.cpp:166-175` and `AngleBackend::create` / destructor
- Modify: `host/gfx/vulkan_backend.hpp:57-115`
- Modify: `host/gfx/vulkan_backend.cpp` (`VkPipelineCache` load/validate/flush)
- Modify: `host/app/main.cpp` (pass `%LOCALAPPDATA%\QivPlayer\shader_cache\<luid>_<driver>\` to `AngleBackend::create` & `VulkanBackend::create`)
- Create: `host/tests/test_shader_disk_cache.cpp`
- Modify: `host/tests/CMakeLists.txt`

**Interfaces:**
- Consumes: Win32 `MoveFileExW` / `SHGetKnownFolderPath(FOLDERID_LocalAppData)`, `eglSetBlobCacheFuncsANDROID`, `vkCreatePipelineCache` / `vkGetPipelineCacheData` / `vkDestroyPipelineCache`.
- Produces:
  - `qiv::gfx::default_shader_cache_dir(LUID adapter_luid, uint64_t driver_version) -> std::filesystem::path`
  - `qiv::gfx::ShaderDiskCache` (`kDefaultMaxBytes = 256 MiB`, `put`, `get`, `hit_count`, `miss_count`, `put_count`, `total_bytes`)
  - `qiv::gfx::validate_vk_pipeline_cache_header(std::span<const uint8_t> blob, uint32_t expected_vendor_id, uint32_t expected_device_id, std::span<const uint8_t, 16> expected_uuid) noexcept -> bool`
  - `AngleBackend::create(..., const std::filesystem::path& shader_cache_dir = {})` + `shader_cache_hits()`, `shader_cache_bytes()`
  - `VulkanBackend::create(..., const std::filesystem::path& shader_cache_dir = {})` + `pipeline_cache_loaded()`, `pipeline_cache_bytes()`

- [ ] **Step 1: Write failing unit & GPU persistence tests in `host/tests/test_shader_disk_cache.cpp`**

Cover all Review Focus #2 cases:
1. Put/Get round-trip, EGL query-size contract (empty out buffer returns exact stored size), hit/miss counters.
2. Corrupt payload bit-flip or truncated file returns `0` (miss) and deletes corrupt file without throwing.
3. Size cap LRU eviction: cap = `4096` bytes, insert 5x `1200`-byte blobs → `total_bytes <= 4096`, oldest evicted, newest hits.
4. `validate_vk_pipeline_cache_header`: accepts valid 32-byte `VkPipelineCacheHeaderVersionOne` matching vendor/device/UUID; rejects `<32B`, wrong `headerVersion`, wrong `vendorID`, wrong `deviceID`, or 1-byte UUID mismatch.
5. `[gfx][cache][hw]` Live ANGLE `EGL_ANDROID_blob_cache` persistence test (Session 1 compiles GLES 3.0 shader → `put_count > 0`; Session 2 fresh `AngleBackend` on same `cache_dir` compiles identical shader → `shader_cache_hits() > 0`).
6. `[gfx][cache][hw]` Live Vulkan `VkPipelineCache` round-trip test (Session 1 writes valid `vk_pipeline_cache.bin`; Session 2 loads `pipeline_cache_loaded() == true`).

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`shader_disk_cache.hpp` not found).

- [ ] **Step 3: Implement `ShaderDiskCache`, ANGLE `EGL_ANDROID_blob_cache`, and Vulkan `VkPipelineCache`**

- Implement `host/gfx/shader_disk_cache.{hpp,cpp}`: 128-bit split FNV-1a hex filenames (`<32 hex>.qshc` — zero path traversal), header `[magic "QSHC", version=1, fnv1a64(key+val), key_len, val_len]`, internal `std::mutex`, atomic `.tmp` + `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`, `max_bytes_` LRU eviction, and `validate_vk_pipeline_cache_header`.
- In `host/gfx/angle_api.hpp` & `angle_backend.{hpp,cpp}`: load optional `eglSetBlobCacheFuncsANDROID`, maintain a mutex-guarded `EGLDisplay -> ShaderDiskCache*` dispatch map (unregistered before `eglTerminate`), expose `shader_cache_hits()` and `shader_cache_bytes()`.
- In `host/gfx/vulkan_backend.{hpp,cpp}`: load `vkCreatePipelineCache`/`vkGetPipelineCacheData`/`vkDestroyPipelineCache`, validate & load `vk_pipeline_cache.bin` on `create()`, serialize atomically on `shutdown()`.
- In `host/shell/d3d11_swapchain.{hpp,cpp}` & `host/app/main.cpp`: populate `AdapterInfo::driver_version` via `CheckInterfaceSupport` and pass `default_shader_cache_dir(adapter_luid, driver_version)` into `AngleBackend::create` and `VulkanBackend::create`.

- [ ] **Step 4: Run shader cache unit + live GPU tests to verify GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[cache]"`
Expected: ALL PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/gfx/shader_disk_cache.hpp host/gfx/shader_disk_cache.cpp host/gfx/CMakeLists.txt host/gfx/angle_api.hpp host/gfx/angle_backend.hpp host/gfx/angle_backend.cpp host/gfx/vulkan_backend.hpp host/gfx/vulkan_backend.cpp host/shell/d3d11_swapchain.hpp host/shell/d3d11_swapchain.cpp host/app/main.cpp host/tests/test_shader_disk_cache.cpp host/tests/CMakeLists.txt
git commit -m "feat(phase6d): add persistent 256 MiB LRU ShaderDiskCache for ANGLE EGL blob cache and Vulkan VkPipelineCache"
```

---

### Task 3: Full Multi-Partition BISE ASTC LDR Compute Expansion & BC7 Mode 1/6 Selector (6D.3)

**Files:**
- Modify: `host/gfx/texture_transcoder.hpp:100-178`
- Modify: `host/gfx/texture_transcoder.cpp:196-780` (`kTranscodeHlslSource`: full ASTC LDR BISE + multi-partition + dual-plane decoder, `CS_AstcDecodeRgba8` test kernel, BC7 Mode 1 + Mode 6 selector in `CS_AstcToBc7`)
- Test: `host/tests/test_texture_transcoder.cpp`

**Interfaces:**
- Consumes: D3D11 `ID3D11Device` / `ID3D11DeviceContext`, `D3DCompile(..., "cs_5_0", ...)`.
- Produces:
  - `TextureTranscoder::decode_astc_to_rgba8_for_test(...)` (strictly verification path running `CS_AstcDecodeRgba8` so decode PSNR can be measured directly against `>= 45 dB`; production `transcode(...)` still NEVER allocates uncompressed RGBA8 VRAM!).
  - Upgraded `CS_AstcToBc7` supporting all 14 Khronos ASTC 2D block footprints (`4x4`..`12x12`), BISE bit/trit/quint sequences, 1–4 partitions via Khronos `hash52`/`select_partition`, dual-plane weights (`dual_plane=1`, `ccs`), all 12 LDR CEM modes (0, 1, 4, 5, 6, 8, 9, 10, 12, 13 + blue contraction), and per-block BC7 Mode 1 (2-subset 64-partition RGB) vs Mode 6 (1-subset RGBA) minimum-SSE selection.

- [ ] **Step 1: Write failing ASTC PSNR tests in `host/tests/test_texture_transcoder.cpp`**

Add deterministic Khronos-spec ASTC LDR block encoders covering:
1. 1-partition BISE trit/quint gradient blocks (`4x4`, `6x6`, `8x8`, `10x8`, `12x12`) exercising weight ranges 2 (trit), 4 (quint), 5 (1b+trit), 7 (1b+quint), endpoint BISE quint/trit unquantization, and bilinear weight grid infill.
2. 2-partition, 3-partition, and 4-partition blocks (`4x4` and `8x8`) with distinct high-contrast colors per partition.
3. Dual-plane blocks (`4x4` and `6x6`, `dual_plane=1`) with independent channel gradient on `ccs`.
4. Malformed/degenerate ASTC block resilience (Review Focus #3): reserved block mode `0x000`, `> 64` weights, and non-multiple texture dimensions (`13x9` ASTC `5x5`).

Assert quantitative PSNR gates:
- `decode_astc_to_rgba8_for_test` vs expected RGBA8: **`>= 45.0 dB`** across ALL 1–4 partition, dual-plane, and BISE trit/quint test blocks.
- End-to-end GPU `transcode()` (`ASTC -> BC7`, zero RGBA8 VRAM allocation): **`>= 40.0 dB`** on 1-part / gradient / void-extent blocks and **`>= 34.0 dB`** on high-contrast 2–4 partition & dual-plane blocks.

- [ ] **Step 2: Run test to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[transcode]"`
Expected: FAIL (missing `decode_astc_to_rgba8_for_test` and simplified ASTC decoder fails multi-partition / BISE / dual-plane PSNR).

- [ ] **Step 3: Implement full Khronos ASTC LDR BISE + multi-partition + dual-plane decoder and BC7 Mode 1/6 encoder in `host/gfx/texture_transcoder.{hpp,cpp}`**

- Implement `read_bits_128`, `read_bits_rev_128`, `decode_bise_sequence` (pure bits, 5-in-8 trit blocks, 3-in-7 quint blocks), exact `unquantize_color` & `unquantize_weight`, `parse_astc_block_mode` (validating `num_weights <= 64` and `weight_bits in [24, 96]`), `astc_select_partition` (`hash52`), all 12 LDR CEMs with `bit_transfer_signed` & `blue_contract`, exact bilinear weight grid infill supporting dual-plane `2*idx + plane`, and BC7 Mode 1 (64-partition 2-subset RGB) vs Mode 6 minimum-SSE selector.
- Expose `CS_AstcDecodeRgba8` strictly through `decode_astc_to_rgba8_for_test(...)`.

- [ ] **Step 4: Run `[transcode]` tests to verify GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[transcode]"`
Expected: ALL PASS hitting every PSNR gate with `0` RGBA8 VRAM expansion in `transcode()`.

- [ ] **Step 5: Commit**

```powershell
git add host/gfx/texture_transcoder.hpp host/gfx/texture_transcoder.cpp host/tests/test_texture_transcoder.cpp
git commit -m "feat(phase6d): expand ASTC compute transcoder to full BISE multi-partition dual-plane LDR with BC7 Mode 1/6"
```

---

### Task 4: Universal Multi-Resolution Responsiveness & Missing Shell Controls (Auto-DPI, Responsive Fluent UI, F11 Fullscreen, Always-on-Top, Quick Mute, Sharp 4K Downscale)

**Files:**
- Modify: `host/app/instance_manager.hpp` / `host/app/instance_manager.cpp` (`compute_recommended_dpi(width, height)`, `InstanceConfig::auto_dpi = true`, auto-DPI update in `rotate_instance_display`)
- Modify: `host/shell/win32_window.hpp` / `host/shell/win32_window.cpp` (`WM_GETMINMAXINFO` min-size guard, `set_fullscreen(bool)` / `is_fullscreen()`, `set_always_on_top(bool)` / `is_always_on_top()`, `consume_dpi_changed(uint32_t& out_dpi)`)
- Modify: `host/shell/fluent_icons.hpp` (`kMute`, `kPin`, `kFullscreen`, `kBackToWindow`)
- Modify: `host/shell/fluent_theme.hpp` / `host/shell/fluent_theme.cpp` (update `compute_right_dock_button_height` for 10 dock buttons including Mute, add responsive layout helpers for narrow/portrait Device Settings, Device Manager, GMS modal, and Keymap Editor toolbar)
- Modify: `host/shell/imgui_overlay.hpp` / `host/shell/imgui_overlay.cpp` (live `on_dpi_changed(uint32_t new_dpi)` font/theme/DX11 atlas rebuild, responsive wrapping across ALL modals & toolbars at any window width/DPI, `960x540` / `1600x900` / `1440x2560` Display presets, `Auto DPI` checkbox, `160..640` DPI slider, `Save & Restart` button, spec-aligned Performance presets, Right Quick-Tool Dock **Quick Mute** button, `More (...)` menu **Borderless Fullscreen (F11)** / **Always-on-Top** / **Mute Audio**, updated `Shortcuts` tab)
- Modify: `host/shell/keymap_editor.cpp` (responsive 2-row wrapping top palette toolbar so zero buttons clip on portrait/compact windows)
- Modify: `host/shell/d3d11_compositor.cpp` (lightweight 4-tap supersampled box filter in `ps_main` when downscaling `> 1.5x` for sharp 1440p/4K text in smaller host windows)
- Modify: `host/input/raw_input_bridge.hpp` / `host/input/raw_input_bridge.cpp` (`on_toggle_fullscreen` callback for `VK_F11`)
- Modify: `host/app/main.cpp` (wire `WM_DPICHANGED` live rescaling, `F11` Borderless Fullscreen hiding top bar & right dock + updating `InputMapper` & `AimLocked` clip bounds, Always-on-Top toggle, instant live Quick Mute + `instance.json` persistence, `Save & Restart`)
- Test: `host/tests/test_instance_manager.cpp`, `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Produces:
  - `qiv::app::compute_recommended_dpi(uint32_t width, uint32_t height) noexcept -> uint32_t`:
    - Portrait (`height > width`) and compact Landscape (`min(w, h) < 900`): targets phone ergonomics `sw ≈ 480 dp` (`< 600 dp`, strictly avoiding tablet mode on portrait phones!) via `round_to_20(clamp(min_dim * 160 / 480, 160, 640))`:
      - `960x540` / `540x960` → `180 dpi` (`sw=480 dp`)
      - `1280x720` / `720x1280` → `240 dpi` (`sw=480 dp`)
      - `1080x1920` (Portrait) → `360 dpi` (`sw=480 dp`)
      - `1440x2560` (Portrait) → `480 dpi` (`sw=480 dp`)
      - `2160x3840` (Portrait) → `640 dpi` (`sw=540 dp < 600 dp`)
    - Landscape `>= 900p` (`width >= height && min_dim >= 900`): targets adaptive `Launcher3QuickStep` `6x5` tablet/desktop grid (`target_sw = clamp(600 + (min_dim - 900) * 120 / 1260, 600, 720)`):
      - `1600x900` → `240 dpi` (`sw=600 dp`)
      - `1920x1080` → `280 dpi` (`sw=617 dp`)
      - `2560x1440` → `360 dpi` (`sw=640 dp`)
      - `3840x2160` → `480 dpi` (`sw=720 dp`)
      - Smooth continuous scaling for arbitrary custom resolutions (`1366x768`, `1920x1200`, `2560x1080`, `1080x1080`, etc.).
  - `Win32Window::set_fullscreen(bool)`, `Win32Window::is_fullscreen()`, `Win32Window::set_always_on_top(bool)`, `Win32Window::is_always_on_top()`, `Win32Window::consume_dpi_changed(uint32_t& out_dpi)`.
  - `ImGuiOverlay::on_dpi_changed(uint32_t new_dpi)`.
  - `HudUiActionKind::SaveSettingsAndRestart`, `HudUiActionKind::ToggleMute`, `HudUiActionKind::ToggleFullscreen`, `HudUiActionKind::ToggleAlwaysOnTop`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_instance_manager.cpp` and `host/tests/test_fluent_shell.cpp`**

Cover all Review Focus #4 invariants:
- `compute_recommended_dpi`: verify exact outputs across `960x540` (`180`), `1280x720` (`240`), `1600x900` (`240`), `1920x1080` (`280`), `2560x1440` (`360`), `3840x2160` (`480`), `540x960` (`180`), `720x1280` (`240`), `1080x1920` (`360`), `1440x2560` (`480`), `2160x3840` (`640`), `1366x768` (`260`), `2560x1080` (`280`), and prove **every Portrait resolution** `[540..2160] x [960..3840]` produces `sw = min(w, h) * 160 / dpi < 600` (never triggers tablet mode!).
- `InstanceManager::rotate_instance_display`: with `auto_dpi=true`, rotating `1920x1080 @ 280` → `1080x1920 @ 360` and rotating back → `1920x1080 @ 280`; with `auto_dpi=false`, manual custom DPI is preserved across rotate.
- `test_fluent_shell.cpp`:
  - `compute_right_dock_button_height` fits all **10** dock items (8 nav/action + Quick Mute + Collapse) cleanly across heights `[420..1440]` and DPI scales `[1.0..2.0]`.
  - Pure responsive layout helpers (`compute_modal_bounds`, `should_use_compact_settings_tabs`, `should_wrap_keymap_toolbar`) verify zero horizontal overflow on narrow portrait (`480 px`, `536 px`), compact (`960x540`), standard (`1920x1080`), and 4K (`3840x2160 @ 200% DPI`).
  - Fullscreen viewport test: when `hud.fullscreen == true`, `effective_top_bar_height == 0` and `effective_right_dock_width == 0`, so `compute_guest_viewport` spans the full `(client_w, client_h)`.

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`compute_recommended_dpi`, `auto_dpi`, `set_fullscreen`, `set_always_on_top` missing).

- [ ] **Step 3: Implement Auto-DPI, responsive Fluent UI, live `WM_DPICHANGED`, F11 Fullscreen, Always-on-Top, Quick Mute & 4-tap supersampled downscaling**

- Implement `compute_recommended_dpi` and `InstanceConfig::auto_dpi` serialization/deserialization + `rotate_instance_display` update in `host/app/instance_manager.{hpp,cpp}`.
- Implement `WM_GETMINMAXINFO`, `set_fullscreen` (saving/restoring `WINDOWPLACEMENT` and `GWL_STYLE` on nearest `MonitorFromWindow`), `set_always_on_top` (`HWND_TOPMOST`/`HWND_NOTOPMOST`), and `WM_DPICHANGED` tracking (`consume_dpi_changed`) in `host/shell/win32_window.{hpp,cpp}`.
- Implement `ImGuiOverlay::on_dpi_changed(uint32_t new_dpi)` calling `ImGui_ImplDX11_InvalidateDeviceObjects()`, rebuilding `load_fluent_fonts(dpi_scale_)` + `apply_fluent_theme(...)`, and recreating DX11 font textures cleanly.
- Make ALL Fluent UI panels fully responsive across `[420..3840]` widths & `[100%..250%]` DPI:
  - `render_gms_modal`: dynamically clamp size to `min(580*sc, WorkSize.x - 24)` x `min(430*sc, WorkSize.y - 40)` (no longer clips off portrait windows!).
  - `render_settings_modal`: switch sidebar to horizontal compact tab bar when `modal_w < 580*sc`, wrap Performance preset buttons & Display controls cleanly, add `960 x 540 (qHD Laptop)`, `1600 x 900 (HD+ Landscape)`, `1440 x 2560 (QHD Portrait)` presets, add `Auto DPI` checkbox, raise DPI slider to `160..640`, align Performance presets (`Low-RAM Laptop (2C / 1GB)`, `Balanced (4C / 2GB)`, `Desktop High (6C / 4GB)`), add `Borderless Fullscreen (F11)` & `Always on Top` checkboxes under `Display -> Window & Shell Controls`, add `Save & Restart` button in footer, and add `F11` to `Shortcuts`.
  - `render_device_manager_content`: scale all widths by `sc`, wrap top toolbar cleanly on narrow windows, and use responsive card action placement so `Start`/`Stop` and `...` never clip or overlap chips.
  - `KeymapEditor::render` (`keymap_editor.cpp`): wrap top palette controls cleanly onto compact rows when `bar_w < 780*sc`.
  - `render_boot_splash`, `render_telemetry_hud`, `render_toast`: scale all remaining pixel constants by `sc` and use `effective_top_bar_height(state)`.
  - `render_right_quick_dock` & `More (...)` menu: add **Quick Mute** (`kMute` / `kVolUp`, highlighted when muted), **Borderless Fullscreen (`F11`)**, and **Always on Top (`kPin`)**; hide top bar and right dock automatically when `state.fullscreen == true`.
- In `host/shell/d3d11_compositor.cpp`: pass `uTexelScale` (`src_dims / dst_rect_dims`) in `CompositorConstants`; when `uTexelScale.x > 1.5 || uTexelScale.y > 1.5`, evaluate a 4-tap rotated/box supersample in `ps_main` (0 extra textures, 0 CPU readbacks, 1 draw call).
- In `host/input/raw_input_bridge.{hpp,cpp}` & `host/app/main.cpp`: wire `VK_F11` → `ToggleFullscreen` (with brief `"Borderless Fullscreen — press F11 to exit"` toast and automatic `InputMapper` viewport + `AimLocked` clip re-sync), `ToggleAlwaysOnTop`, live `ToggleMute` (updating `QivAudioDevice::set_muted` + saving `instance.json`), `SaveSettingsAndRestart`, and per-frame `window.consume_dpi_changed(new_dpi)` → `overlay.on_dpi_changed(new_dpi)`.

- [ ] **Step 4: Run targeted tests & shell benchmark to verify GREEN**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[input]"
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped
```
Expected: ALL PASS, `pre_d3d11_ws_mb < 20.0`, `d3d11_imgui_ws_mb <= 110.0`, `interop_ok=true`.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_manager.hpp host/app/instance_manager.cpp host/shell/win32_window.hpp host/shell/win32_window.cpp host/shell/fluent_icons.hpp host/shell/fluent_theme.hpp host/shell/fluent_theme.cpp host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/shell/keymap_editor.cpp host/shell/d3d11_compositor.cpp host/input/raw_input_bridge.hpp host/input/raw_input_bridge.cpp host/app/main.cpp host/tests/test_instance_manager.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(phase6d): add universal Auto-DPI, responsive Fluent UI, F11 fullscreen, always-on-top, quick mute, and 4K downscaling"
```

---

### Task 5: Full `Launcher3QuickStep`, Multi-Resolution Android Matrix, Play Store Persistence & SELinux `enforcing` Audit (6D.4)

**Files:**
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:85-95` (switch `Launcher3QuickStepGo` → full `Launcher3QuickStep`)
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.rc:69-105` (replace `u:r:shell:s0` hack on `qiv_boot_complete.sh` with dedicated vendor service `qiv-boot-setup`)
- Create: `guest/android/device/qiv/qivplayer/sepolicy/qiv_boot_setup.te`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te` (least-privilege `enforcing` rules across `qiv_boot_setup`, `qiv_setup_wifi`, `hal_radio_qiv`, `qiv_hal`, `hal_audio_default`, `berberis_pcache`)
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/file_contexts`
- Modify: `host/app/android_profile.hpp:74-95` (`androidboot.selinux=enforcing` default)
- Modify: `host/tests/test_phase4_aosp_boot.cpp` & `host/tests/test_phase6b_reliability.cpp` (assert `getenforce == Enforcing`, zero blocking AVCs, `Launcher3QuickStep` running across multi-resolution matrix, and Play Store launcher activity persistence across restart)

**Interfaces:**
- Consumes: `tools/build_aosp16.sh`, existing Phase 4 / 5 / 6A / 6B hardware gates.
- Produces:
  - Full `Launcher3QuickStep` system app replacing Android Go `Launcher3QuickStepGo`, cleanly adapting between `5x5` phone mode (`<=720p` and ALL Portrait resolutions) and full-width `6x5` tablet/desktop mode (`>=1080p` landscape).
  - Clean vendor SELinux enforcing policies (`qiv_boot_setup`, `qiv_setup_wifi`, `hal_radio_qiv`, `qiv_hal`, `hal_audio_default`, `berberis_pcache` — zero `permissive` domain declarations).
  - Default `androidboot.selinux=enforcing` in `host/app/android_profile.hpp`.
  - Root-cause verified Play Store icon persistence across resolution switches & restarts.

- [ ] **Step 1: Collect comprehensive permissive AVC audit log & diagnose Play Store restart behavior on live Android 16**

Boot live Android 16 (on an isolated temp userdata copy, WITH and WITHOUT `gms_overlay.ext4.img`) exercising: cold boot, `qiv_setup_wifi` / `virt_wifi` `wlan0`, `minradio`, `qiv_boot_complete.sh`, SurfaceFlinger / Gralloc5 / HWC3 / EGL / Vulkan, `/dev/qiv_audio` (Cromite WebAudio), ZRAM, `berberis.pcache` (`QivArm64GameApk`), Cromite, Fossify Gallery, and Play Store (including switching `1080x1920` ↔ `1920x1080 @ 120 Hz` across restart to verify why Play Store icon vanished in Screenshot 2 — checking `mount | grep qiv_gms`, `pm list packages com.android.vending`, `pm resolve-activity`, and `logcat`!). Capture all `avc: denied` lines into a scratch log for exact least-privilege rule authoring.

- [ ] **Step 2: Author minimal vendor SELinux policies, fix any Play Store restart issue found in Step 1, and switch to `Launcher3QuickStep`**

- In `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`: replace `Launcher3QuickStepGo` with full `Launcher3QuickStep`. (Verify via live screenshot/dumpsys in Step 4 that `Launcher3QuickStep` fills the width cleanly on `1080p`/`1440p` landscape AND stays edge-to-edge phone layout on `960x540`, `1280x720`, and `1080x1920` Portrait; add a minimal device RRO if any `device_profiles.xml` margin needs tightening.)
- In `guest/android/device/qiv/qivplayer/init.qivplayer.rc`: define `service qiv-boot-setup /vendor/bin/sh /vendor/etc/qiv_boot_complete.sh` (`oneshot`, `disabled`, `user root`, `group root system`) triggered on `property:sys.boot_completed=1`, replacing `exec_background u:r:shell:s0`.
- Create `guest/android/device/qiv/qivplayer/sepolicy/qiv_boot_setup.te` and update `qiv_hal.te` + `file_contexts` with strictly minimal least-privilege `allow` rules required by Step 1's AVC audit (zero `permissive` directives, zero `unconfined` grants).
- Add assertions in `host/tests/test_phase6b_reliability.cpp`:
  - `getenforce == "Enforcing"` and zero blocking QivPlayer `avc: denied` errors.
  - Multi-resolution responsiveness test (`[phase6d][multires][hw]`) booting isolated temp userdata across **`960x540 @ 180 dpi`**, **`1280x720 @ 240 dpi`**, **`1920x1080 @ 280 dpi @ 120 Hz`**, **`1080x1920 @ 360 dpi` (Portrait)**, and **`2560x1440 @ 360 dpi @ 120 Hz`**, asserting exact `wm size`, `wm density`, non-blank zero-readback GPU frame, `Launcher3QuickStep` active without crash (`dumpsys window`), and touch hit accuracy.
  - Play Store restart persistence assertion (`com.android.vending` launcher activity resolvable across resolution change + restart).

- [ ] **Step 3: Switch `androidboot.selinux=enforcing` in `host/app/android_profile.hpp` and rebuild AOSP 16 `systemimage` + `vendorimage`**

- Update both `Desktop` and `Low` cmdlines in `host/app/android_profile.hpp` to `androidboot.selinux=enforcing` (updating any unit test string check accordingly).
- Run `wsl -e bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh --targets 'systemimage vendorimage ramdisk'"` (leaving `stage/userdata.ext4.img` pristine!).

- [ ] **Step 4: Verify live `Enforcing` boot across Phase 4, Phase 5, Phase 6A, Phase 6B, Multi-Res Matrix & GMS gates**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase4][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase5][hw]"
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = "1"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6b][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6d][multires][hw]"
```
Expected: ALL PASS with `getenforce == Enforcing`, `audio_frames >= 4800`, `idle_cpu < 1.0%`, `readbacks == 0`, crisp `Launcher3QuickStep` layout across ALL 5 resolutions/orientations, and `Play Store` launcher activity persisting cleanly across restarts! (If any newly surfaced enforcing AVC blocks a service, add the minimal allow rule, rebuild `vendorimage`, and re-verify until 0 blocking AVCs remain.)

- [ ] **Step 5: Commit**

```powershell
git add guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk guest/android/device/qiv/qivplayer/init.qivplayer.rc guest/android/device/qiv/qivplayer/sepolicy/ host/app/android_profile.hpp host/tests/test_phase4_aosp_boot.cpp host/tests/test_phase6b_reliability.cpp
git commit -m "feat(phase6d): switch to full Launcher3QuickStep, verify 5-res matrix, and enable androidboot.selinux=enforcing"
```

---

### Task 6: Automated Laptop 4 GB & Desktop 1440p/4K 120 FPS Soak Verification Gates (6D.5)

**Files:**
- Create: `host/tests/test_phase6d_soak.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Create: `tools/run_soak_gate.ps1`

**Interfaces:**
- Consumes: `qiv::vmm::Vm`, `qiv::devices::DeviceSet`, `qiv::gfx::AngleBackend`, `qiv::gfx::VulkanBackend`, `qiv::gfx::ShaderDiskCache`, `qiv::shell::query_process_memory`, `qiv::shell::FrameTimeTracker`, Win32 Job Object (`CreateJobObjectW` / `SetInformationJobObject(JobObjectExtendedLimitInformation)`).
- Produces:
  - Pure testable `qiv::soak::SoakSample`, `qiv::soak::SoakBudget`, `qiv::soak::evaluate_soak_samples(...)` (`[soak][unit]`, runs in normal CI).
  - Opt-in Catch2 `[soak][laptop][hw]` (`Phase 6D Laptop 4 GB Cap Soak Gate`, env `QIV_RUN_SOAK_GATE=1`, duration `QIV_SOAK_MINUTES`, default `120` min; asserts modeled RAM `< 3.6 GiB` under Job Object cap, post-workload `qiv_balloon` slab `MEM_DECOMMIT`, settled idle CPU `< 1.0%`, `0` HLT exits, `0` handle/slab leaks).
  - Opt-in Catch2 `[soak][desktop][hw]` (`Phase 6D Desktop 1440p/4K 120 FPS Soak Gate`, env `QIV_RUN_SOAK_GATE=1`, `QIV_SOAK_RES=2560x1440|3840x2160`, duration `QIV_SOAK_MINUTES`, default `120` min; asserts Native Vulkan 1.3 + persistent shader cache active, `0` presentation CPU readbacks, bounded `p99` frame pacing, `0` leaked ASG/Vulkan/DXGI handles, `0` slab leaks).
  - `tools/run_soak_gate.ps1 -Mode laptop|desktop|both -Minutes 120 [-Resolution 2560x1440|3840x2160] [-OutDir <dir>]` writing `soak_<mode>_samples.csv` and `soak_<mode>_summary.json`.

- [ ] **Step 1: Write failing soak evaluator unit tests in `host/tests/test_phase6d_soak.cpp`**

Test pure `evaluate_soak_samples(...)` (`[soak][unit]`):
- Passing laptop soak series (`max_rss_mb < 3686`, `post_reclaim_slabs < peak_slabs`, `idle_cpu_pct < 1.0`, `hlt_exits == 0`, `handle_growth <= tolerance`).
- Failing series for each violation: RAM breach (`>= 3686 MiB`), monotonic handle/ColorBuffer leak (`end > start + tolerance`), non-zero CPU readback (`readbacks > 0`), or idle CPU breach (`>= 1.0%`).
- Verify `[soak][hw]` tests SKIP cleanly when `QIV_RUN_SOAK_GATE` is unset (Review Focus #6).

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`test_phase6d_soak.cpp` evaluator not yet implemented).

- [ ] **Step 3: Implement `host/tests/test_phase6d_soak.cpp` and `tools/run_soak_gate.ps1`**

- Implement `evaluate_soak_samples`, Windows Job Object memory-cap RAII wrapper (`JobMemoryCap`), and both `[soak][laptop][hw]` and `[soak][desktop][hw]` operating strictly on isolated temp copies of `userdata.ext4.img`, logging timestamped CSV rows every 15 seconds and summary JSON on completion/abort.
- Implement `tools/run_soak_gate.ps1` (Windows PowerShell 5.1 compatible, zero `&&`/`||`) supporting `-Mode laptop|desktop|both`, `-Minutes <int>` (default `120`), `-Resolution 2560x1440|3840x2160`, and `-OutDir`.

- [ ] **Step 4: Run `[soak][unit]` + 2-minute live smoke runs of Laptop + Desktop 1440p + Desktop 4K soak gates**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[soak][unit]"
.\tools\run_soak_gate.ps1 -Mode laptop -Minutes 2
.\tools\run_soak_gate.ps1 -Mode desktop -Minutes 2 -Resolution 2560x1440
.\tools\run_soak_gate.ps1 -Mode desktop -Minutes 2 -Resolution 3840x2160
```
Expected: `[soak][unit]` PASS, all live soak smoke runs PASS with valid CSV + JSON summaries, `0` leaks, `0` readbacks, `< 1.0%` idle CPU, and `stage/userdata.ext4.img` untouched. (Full 120-minute unattended run is then ready to execute via `.\tools\run_soak_gate.ps1 -Mode both -Minutes 120`!)

- [ ] **Step 5: Commit**

```powershell
git add host/tests/test_phase6d_soak.cpp host/tests/CMakeLists.txt tools/run_soak_gate.ps1
git commit -m "feat(phase6d): add Laptop 4 GB Cap and Desktop 1440p/4K 120 FPS soak gates and runner"
```

---

### Task 7: Telemetry HUD Integration, Final Verification & Documentation

**Files:**
- Modify: `host/shell/imgui_overlay.hpp:31-55` (add `shader_cache_hits`, `shader_cache_bytes`, `vk_pipeline_cache_loaded`, `slabs_pinned` to `HudGraphicsSummary` / `HudMemorySummary`)
- Modify: `host/shell/imgui_overlay.cpp:684-760` (display Shader Cache hits/size, Vulkan Pipeline Cache state, Slab Pinning state, and 3-tier Hardware Profile in Telemetry HUD `F2`)
- Modify: `host/app/main.cpp` (populate new Telemetry HUD fields each frame)
- Modify: `README.md` (update Phase 6D row to `✅ Completed` with verified metrics, multi-res support, F11 fullscreen / Always-on-Top / Quick Mute, and `tools/run_soak_gate.ps1` usage)

**Interfaces:**
- Consumes: `AngleBackend::shader_cache_hits()`, `AngleBackend::shader_cache_bytes()`, `VulkanBackend::pipeline_cache_loaded()`, `HardwareProfile`, `slabs_currently_pinned`.
- Produces: Live Phase 6D observability in the `F2` Telemetry HUD and complete repository documentation.

- [ ] **Step 1: Wire Phase 6D telemetry fields into `ImGuiOverlay` and `main.cpp`, and update `README.md`**

- Populate `hud.gfx.shader_cache_hits`, `hud.gfx.shader_cache_bytes`, `hud.gfx.vk_pipeline_cache_loaded`, and `hud.memory.slabs_pinned` in `main.cpp` and render them cleanly in `render_telemetry_hud`.
- Update `README.md` roadmap table and usage notes with `androidboot.selinux=enforcing`, universal multi-resolution Auto-DPI + `Launcher3QuickStep`, persistent shader cache, full BISE ASTC, F11 Fullscreen / Always-on-Top / Quick Mute, and `tools/run_soak_gate.ps1`.

- [ ] **Step 2: Run full end-to-end verification gates**

Run:
```powershell
.\tools\ci-check.ps1
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = "1"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6b][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6d][multires][hw]"
```
Expected:
- `.\tools\ci-check.ps1`: **ALL LOCAL CHECKS PASSED** (Linux CI 5/5, RelWithDebInfo + ASan `/W4 /WX` 0 warnings, `clang-tidy` 0 warnings, 100% CTests PASS).
- Shell benchmark: `pre_d3d11_ws_mb < 20.0`, `d3d11_imgui_ws_mb <= 110.0`, `interop_ok=true`.
- Live Phase 6B + Multi-Res + GMS gates: **PASS** under `androidboot.selinux=enforcing`, `Launcher3QuickStep`, `audio_frames >= 4800`, `idle_cpu < 1.0%`, `readbacks == 0`.
- `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`: completely untouched.

- [ ] **Step 3: Commit**

```powershell
git add host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp README.md
git commit -m "feat(phase6d): wire Phase 6D telemetry into F2 HUD and update README"
```

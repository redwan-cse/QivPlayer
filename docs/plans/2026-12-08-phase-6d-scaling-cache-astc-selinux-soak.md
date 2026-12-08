# Phase 6D: Dual-Target Scaling, Persistent Shader Cache, Full BISE ASTC, SELinux Enforcing, 1080p Launcher Polish & Soak Gates Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Complete QivPlayer's production performance, security, and polish milestones: auto-detected ≤8 GB Laptop / Balanced / ≥16 GB Desktop scaling with `WHvAdviseGpaRangeCodePin` unpin-on-minimize, persistent ANGLE (`EGL_ANDROID_blob_cache`) + Vulkan (`VkPipelineCache`) disk cache, full multi-partition BISE ASTC LDR→BC7 GPU compute transcoding, full `Launcher3QuickStep` 1080p/120 Hz UI polish + `androidboot.selinux=enforcing` audit, and configurable 2-hour Laptop & Desktop soak verification gates.

**Architecture:** Keep every subsystem modular and testable without live VMs where possible. Separate pure policy/math (`classify_hardware`, `ShaderDiskCache`, ASTC BISE reference/shader math, `SoakPolicy`) from runtime host integration (`main.cpp`, `AngleBackend`, `VulkanBackend`, `TextureTranscoder`, `InstanceManager`), and pair the Phase 6D AOSP rebuild (`Launcher3QuickStep` + least-privilege vendor SELinux `.te` policies) with an automated permissive→enforcing AVC verification pass and live hardware soak gates.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 `/W4 /WX`, CMake + Ninja), Win32 / WHPX (`WHvAdviseGpaRangeCodePin`, Job Objects), D3D11 / HLSL `cs_5_0` (`D3DCompile`), ANGLE EGL (`EGL_ANDROID_blob_cache`), dynamic Vulkan 1.3 (`vulkan-1.dll`, `VkPipelineCache`), AOSP 16 QPR2 (`Launcher3QuickStep`, vendor SELinux policy), Catch2 v3 (`qiv_host_tests.exe`), Windows PowerShell 5.1 (`tools/build.ps1`, `tools/ci-check.ps1`, `tools/run_soak_gate.ps1`).

**Spec:** [docs/design/2026-12-07-phase-6b-6c-6d-master-design.md](file:///j:/DevDrive/QivPlayer/docs/design/2026-12-07-phase-6b-6c-6d-master-design.md) (Part 3 — Phase 6D, Sections 6D.1–6D.5 and Section 5 Part 3 Done Gate), plus user-reported 1080p 120 Hz Android Launcher/Play Store restart polish.

## Global Constraints

- SPDX license header `// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` on line 1 of every new `.hpp`/`.cpp` file; LF line endings on all guest/shell scripts.
- Zero warnings under `clang-cl` `/W4 /WX` (`clang-cl-relwithdebinfo` and `clang-cl-asan`), zero `clang-tidy` warnings, Linux CI 5/5 PASS.
- Pre-D3D11 shell private working set `< 20 MiB` (`qivplayer.exe --benchmark-frames 60 --uncapped`, `d3d11_imgui_ws_mb <= 110 MiB`, `interop_ok=true`).
- Settled idle Android host CPU `< 1.0%`, `0` WHPX HLT exits, `0` presentation-path CPU readbacks (`angle->cpu_readback_count() + vk->cpu_readback_count() == 0`).
- Runtime slab pinning (`SlabAllocator::advise_pin_committed(true)`) MUST NEVER be enabled on hosts with `< 9 GiB` physical RAM, and MUST automatically unpin on `WM_SIZE(SIZE_MINIMIZED)` and re-pin on restore.
- Strict loopback-only ADB (`127.0.0.1:<port>`, `ro.adb.secure=1`), `qiv_net` SSRF protections intact, zero proprietary binaries in Git, zero `permissive` domain hacks in SELinux policy.
- Never mutate `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` during automated tests; never push `main` to `origin/main` without explicit user approval.

## Review Focus

1. **Slab pin guardrail & minimize/restore thrash on `< 9 GiB` hosts:** Even if a user selects a Desktop preset or passes `--android-profile desktop` on an 8 GB laptop (`< 9 GiB`), `should_pin_guest_slabs(hardware, is_minimized)` MUST return `false`; on `>= 15 GiB` hosts, rapid minimize→restore cycles MUST toggle `advise_pin_committed(false)` / `(true)` idempotently without leaking pin state or faulting WHPX. *(Pinned in Task 1 tests.)*
2. **Corrupt, truncated, driver-mismatched, or oversized shader disk cache files:** A truncated blob, checksum mismatch, stale `VkPipelineCacheHeaderVersionOne` vendor/device/UUID mismatch, path-traversal key, or `> 256 MiB` cache growth MUST be rejected/evicted safely by `ShaderDiskCache` without crashing ANGLE/Vulkan startup or filling disk; writes MUST be atomic (`.tmp` + `MoveFileExW`). *(Pinned in Task 2 tests.)*
3. **Malformed ASTC bitstreams & out-of-range BISE/partition/dual-plane encodings:** Invalid ASTC block modes, out-of-range weight counts (`> 64`), zero-dimension / non-multiple mip textures (`10x6`, `13x9`), or 4-partition / dual-plane blocks with BISE trits/quints MUST never trigger HLSL out-of-bounds reads, infinite loops, or `D3DCompile` register-pressure failures, and MUST hit `>= 45 dB` (decode) / `>= 40 dB` (1-part BC7) / `>= 34 dB` (multi-part/dual-plane BC7). *(Pinned in Task 3 tests.)*
4. **SELinux `enforcing` boot regression & 1080p 120 Hz Launcher/Play Store visibility:** Switching to `androidboot.selinux=enforcing` and replacing `Launcher3QuickStepGo` with `Launcher3QuickStep` MUST NOT break `virt_wifi`, `minradio`, `qiv_boot_complete.sh`, `/dev/qiv_audio` (Cromite WebAudio), `berberis.pcache`, or `qiv_blk3` Play Store overlay mount/icon persistence across `RestartDevice` at `1920x1080 @ 120 Hz` and `1080x1920`. *(Pinned in Task 4 & Task 5 verification.)*
5. **Soak gate isolation & clean cancellation under Job Object memory cap:** Running `tools/run_soak_gate.ps1` or `[soak][hw]` MUST operate strictly on temporary copies of `userdata.ext4.img`, stay disabled during default `ci-check.ps1` unless `QIV_RUN_SOAK_GATE=1`, clean up Job Object / VM handles cleanly on early stop, and report machine-readable CSV + JSON telemetry. *(Pinned in Task 6 tests.)*

## File Structure

- **Create:**
  - `host/gfx/shader_disk_cache.hpp` / `host/gfx/shader_disk_cache.cpp` — Checksummed, atomic, 256 MiB LRU binary cache under `%LOCALAPPDATA%\QivPlayer\shader_cache\<luid>_<driver>\` + `VkPipelineCacheHeaderVersionOne` validator.
  - `host/tests/test_shader_disk_cache.cpp` — Unit + live ANGLE `EGL_ANDROID_blob_cache` & Vulkan `VkPipelineCache` persistence round-trip tests.
  - `guest/android/device/qiv/qivplayer/sepolicy/qiv_boot_setup.te` — Dedicated least-privilege vendor SELinux domain for `qiv_boot_complete.sh` + cleaned-up service domains for `enforcing` boot.
  - `host/tests/test_phase6d_soak.cpp` — Pure soak telemetry evaluator + opt-in `[soak][hw]` Laptop 4 GB Cap and Desktop 1440p/4K 120 FPS soak gates.
  - `tools/run_soak_gate.ps1` — PowerShell 5.1 soak runner wrapping `[soak][hw]` with configurable `-Mode laptop|desktop`, `-Minutes 120`, and CSV/JSON telemetry export.
- **Modify:**
  - `host/shell/telemetry.hpp` / `host/shell/telemetry.cpp` — Updated `< 9 GiB` / `9..<15 GiB` / `>= 15 GiB` `classify_hardware` tiers, recommended display/refresh/GFX defaults, and `should_pin_guest_slabs(hw, minimized)`.
  - `host/gfx/vulkan_backend.hpp` / `host/gfx/vulkan_backend.cpp` — `resolve_gfx_backend_for_hardware`, dynamic `vkCreatePipelineCache`/`vkGetPipelineCacheData`/`vkDestroyPipelineCache` integration with `ShaderDiskCache`, and cache telemetry accessors.
  - `host/gfx/angle_api.hpp` / `host/gfx/angle_backend.hpp` / `host/gfx/angle_backend.cpp` — Load `eglSetBlobCacheFuncsANDROID`, attach thread-safe `ShaderDiskCache` callbacks, expose hit/miss/entry telemetry.
  - `host/gfx/texture_transcoder.hpp` / `host/gfx/texture_transcoder.cpp` — Full multi-partition (`1..4`), dual-plane, BISE trit/quint ASTC LDR 2D decoder + BC7 Mode 1 / Mode 6 selector in `CS_AstcToBc7` + `decode_astc_ldr_block_rgba8` / `CS_AstcDecodeRgba8` verification entry point.
  - `host/gfx/CMakeLists.txt` / `host/tests/CMakeLists.txt` — Register `shader_disk_cache.cpp`, `test_shader_disk_cache.cpp`, and `test_phase6d_soak.cpp`.
  - `host/app/android_profile.hpp` — Switch default `androidboot.selinux=enforcing` (with optional `QivSelinuxMode` override for diagnostics).
  - `host/app/instance_manager.hpp` / `host/app/instance_manager.cpp` — Hardware-profile-aware `apply_hardware_defaults(...)` defaults (`LowRamLaptop` / `Balanced` / `DesktopHighPerf`).
  - `host/shell/d3d11_swapchain.hpp` / `host/shell/d3d11_swapchain.cpp` — Populate `AdapterInfo::driver_version` via `IDXGIAdapter::CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_ver)` for per-driver shader cache bucketing.
  - `host/app/main.cpp` — Wire `HardwareProfile` defaults, `resolve_gfx_backend_for_hardware`, `SlabAllocator::advise_pin_committed` pin/unpin on minimize/restore, aggressive low-RAM balloon reclaim, `ShaderDiskCache` directory initialization for ANGLE & Vulkan, and Telemetry HUD Phase 6D fields.
  - `host/shell/imgui_overlay.hpp` / `host/shell/imgui_overlay.cpp` — Display Hardware Tier, Slab Pinning state, and Shader Cache hit/size metrics in Telemetry HUD (`F2`); keep `1080p` / `1440p` / `4K` preset controls cleanly aligned.
  - `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` — Replace `Launcher3QuickStepGo` with full `Launcher3QuickStep` for clean 1080p/1440p/4K landscape & portrait app drawer layout.
  - `guest/android/device/qiv/qivplayer/init.qivplayer.rc`, `sepolicy/qiv_hal.te`, `sepolicy/file_contexts` — Dedicated `qiv_boot_setup` transition and least-privilege `enforcing` SELinux rules.
  - `host/tests/test_telemetry.cpp`, `host/tests/test_instance_manager.cpp`, `host/tests/test_texture_transcoder.cpp`, `host/tests/test_phase6b_reliability.cpp` — Updated & new TDD assertions for every Phase 6D task.
  - `README.md` — Mark Phase 6D complete with verified metrics.

---

### Task 1: Auto-Detected Dual-Target Hardware Scaling Profiles & Slab Pin/Unpin Guardrails (6D.1)

**Files:**
- Modify: `host/shell/telemetry.hpp:18-39`
- Modify: `host/shell/telemetry.cpp:84-131`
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
Add backend resolution tests in `test_instance_manager.cpp` verifying `"auto"` picks ANGLE on `LowRamLaptop`, Vulkan on `Balanced`/`DesktopHighPerf` when interop succeeds, and explicit `Angle`/`Vulkan` CLI flags always override `"auto"`.

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`default_width`, `should_pin_guest_slabs`, `resolve_gfx_backend_for_hardware` missing).

- [ ] **Step 3: Implement Phase 6D.1 hardware classification, backend resolution, and `main.cpp` slab pin/unpin**

- Implement updated `classify_hardware` (`< 9 GiB`, `9..<15 GiB`, `>= 15 GiB`) and `should_pin_guest_slabs` in `host/shell/telemetry.{hpp,cpp}` (`should_pin_guest_slabs` enforces `hw.host_ram_bytes >= (9ULL << 30) && hw.pin_slabs && !window_minimized`).
- Implement `resolve_gfx_backend_for_hardware` in `host/gfx/vulkan_backend.{hpp,cpp}` and `apply_hardware_defaults` in `host/app/instance_manager.{hpp,cpp}`.
- Wire `main.cpp`:
  - When creating the default instance (without explicit `--android-profile`), seed defaults via `apply_hardware_defaults` from `hardware`.
  - Use `resolve_gfx_backend_for_hardware(effective_gfx_choice, hardware.prefer_angle_auto, interop_ok)` (explicit `--gfx-backend angle|vulkan` bypasses `prefer_angle_auto`).
  - Track `bool slabs_currently_pinned = false;` in the UI loop: right after `adopt_boot_result`, apply `should_pin_guest_slabs(hardware, window.is_minimized())`; on every minimize/restore transition of `window.is_minimized()`, call `vm->slabs().advise_pin_committed(want_pin)` only when `want_pin != slabs_currently_pinned`.
  - When `hardware.aggressive_balloon_reclaim` is true (or `launch_instance_cfg->smart_memory_reclaim`), default `hud.memory.auto_reclaim = true` and shorten idle balloon reclaim interval on `LowRamLaptop`.

- [ ] **Step 4: Run targeted tests to verify GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell][telemetry]"; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance]"`
Expected: ALL PASS (0 warnings).

- [ ] **Step 5: Commit**

```powershell
git add host/shell/telemetry.hpp host/shell/telemetry.cpp host/gfx/vulkan_backend.hpp host/gfx/vulkan_backend.cpp host/app/instance_manager.hpp host/app/instance_manager.cpp host/app/main.cpp host/tests/test_telemetry.cpp host/tests/test_instance_manager.cpp
git commit -m "feat(phase6d): wire 3-tier hardware scaling profiles and minimize-aware slab pinning"
```

---

### Task 2: Persistent Host GPU Shader & Pipeline Disk Cache (ANGLE + Vulkan) (6D.2)

**Files:**
- Create: `host/gfx/shader_disk_cache.hpp`
- Create: `host/gfx/shader_disk_cache.cpp`
- Modify: `host/shell/d3d11_swapchain.hpp:15-22` & `host/shell/d3d11_swapchain.cpp` (populate `AdapterInfo::driver_version` via `CheckInterfaceSupport`)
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
  - `qiv::gfx::ShaderDiskCache`:
    - `static constexpr uint64_t kDefaultMaxBytes = 256ULL * 1024ULL * 1024ULL;`
    - `explicit ShaderDiskCache(std::filesystem::path cache_dir, uint64_t max_bytes = kDefaultMaxBytes);`
    - `bool put(std::span<const uint8_t> key, std::span<const uint8_t> value) noexcept;` (checksummed header `[magic "QSHC", version=1, fnv1a64(key+val), key_len, val_len]` + atomic `.tmp` rename + LRU eviction when total size exceeds `max_bytes`)
    - `size_t get(std::span<const uint8_t> key, std::span<uint8_t> out_value) noexcept;` (returns exact stored byte length on hit even if `out_value` is empty/smaller per `EGL_ANDROID_blob_cache` contract; returns `0` on miss or checksum/corruption mismatch and deletes corrupt file!)
    - `uint64_t hit_count() const noexcept`, `uint64_t miss_count() const noexcept`, `uint64_t put_count() const noexcept`, `uint64_t total_bytes() const noexcept`
  - `qiv::gfx::validate_vk_pipeline_cache_header(std::span<const uint8_t> blob, uint32_t expected_vendor_id, uint32_t expected_device_id, std::span<const uint8_t, 16> expected_uuid) noexcept -> bool`
  - `AngleBackend::create(ID3D11Device*, FramePresenter*, const std::filesystem::path& angle_dir_override = {}, const std::filesystem::path& shader_cache_dir = {})` + `shader_cache_hits()`, `shader_cache_bytes()`
  - `VulkanBackend::create(ID3D11Device*, LUID, FramePresenter*, QivAsgDevice* = nullptr, const std::filesystem::path& shader_cache_dir = {})` + `pipeline_cache_loaded()`, `pipeline_cache_bytes()`

- [ ] **Step 1: Write failing unit & GPU persistence tests in `host/tests/test_shader_disk_cache.cpp`**

Cover all Review Focus #2 cases:
```cpp
// 1. Put/Get round-trip, EGL query-size contract (empty out buffer returns stored size), hit/miss counters.
// 2. Corrupt payload bit-flip or truncated file returns 0 (miss) and cleans up corrupt file without throwing.
// 3. Size cap LRU eviction: cap = 4096 bytes, insert 5x 1200-byte blobs -> total_bytes <= 4096 and oldest evicted while newest hits.
// 4. validate_vk_pipeline_cache_header: accepts valid 32-byte VkPipelineCacheHeaderVersionOne matching vendor/device/UUID;
//    rejects truncated (<32B), wrong headerVersion, wrong vendorID, wrong deviceID, or 1-byte UUID mismatch.
// 5. [gfx][cache][hw] Live ANGLE EGL_ANDROID_blob_cache persistence test:
//    Session 1 compiles & links a real GLES 3.0 shader program into a temp cache_dir -> put_count > 0.
//    Session 2 opens a fresh AngleBackend on the same cache_dir and compiles the identical shader -> shader_cache_hits() > 0!
// 6. [gfx][cache][hw] Live Vulkan VkPipelineCache round-trip test:
//    Session 1 creates VulkanBackend with temp cache_dir and shuts down cleanly -> writes valid vk_pipeline_cache.bin.
//    Session 2 opens VulkanBackend on the same cache_dir -> pipeline_cache_loaded() == true!
```

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`shader_disk_cache.hpp` not found).

- [ ] **Step 3: Implement `ShaderDiskCache`, ANGLE `EGL_ANDROID_blob_cache`, and Vulkan `VkPipelineCache`**

- Implement `host/gfx/shader_disk_cache.{hpp,cpp}`:
  - Map binary keys via 128-bit split FNV-1a / SipHash-style hex filename (`<32 hex>.qshc`) — completely eliminating path traversal for arbitrary binary EGL keys.
  - File format: `uint32_t magic (0x43485351)`, `uint32_t version (1)`, `uint64_t checksum`, `uint32_t key_len`, `uint32_t val_len`, followed by raw `key` and `val` bytes (rejecting `val_len > 32 MiB`).
  - Guard all operations with an internal `std::mutex`; enforce `max_bytes_` LRU eviction sorted by last-access timestamp; write atomically via `<name>.tmp` + `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`.
  - Implement `validate_vk_pipeline_cache_header` checking `headerSize >= 32`, `headerVersion == 1`, `vendorID`, `deviceID`, and all 16 `pipelineCacheUUID` bytes.
- In `host/gfx/angle_api.hpp` & `angle_backend.{hpp,cpp}`:
  - Load optional `eglSetBlobCacheFuncsANDROID` via `eglGetProcAddress`.
  - Keep a thread-safe `EGLDisplay -> ShaderDiskCache*` registry map (safe for multiple `AngleBackend` instances in tests!) so the C-ABI `set_blob` / `get_blob` trampolines dispatch to the exact display's `ShaderDiskCache` and unregister on `AngleBackend::~AngleBackend()` BEFORE `eglTerminate`.
- In `host/gfx/vulkan_backend.{hpp,cpp}`:
  - Load `vkCreatePipelineCache`, `vkGetPipelineCacheData`, `vkDestroyPipelineCache` in `VulkanBackend::Impl`.
  - On `create()`: if `shader_cache_dir` is non-empty and `vk_pipeline_cache.bin` passes `validate_vk_pipeline_cache_header(...)`, pass it as `initialDataSize`/`pInitialData` to `vkCreatePipelineCache` and mark `pipeline_cache_loaded_ = true`; otherwise create an empty `VkPipelineCache`.
  - On `shutdown()`: serialize via `vkGetPipelineCacheData` and write `vk_pipeline_cache.bin` atomically (`.tmp` + `MoveFileExW`), then `vkDestroyPipelineCache`.
- In `host/app/main.cpp`: compute `shader_cache_dir = default_shader_cache_dir(adapter_luid, swapchain.adapter_info().driver_version)` and pass it into both `AngleBackend::create` and `VulkanBackend::create` (skipping persistent disk writes only in isolated tests that omit `shader_cache_dir`).

- [ ] **Step 4: Run shader cache unit + live GPU tests to verify GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[cache]"`
Expected: ALL PASS (both unit tests and live ANGLE + Vulkan cache round-trip tests pass).

- [ ] **Step 5: Commit**

```powershell
git add host/gfx/shader_disk_cache.hpp host/gfx/shader_disk_cache.cpp host/gfx/CMakeLists.txt host/gfx/angle_api.hpp host/gfx/angle_backend.hpp host/gfx/angle_backend.cpp host/gfx/vulkan_backend.hpp host/gfx/vulkan_backend.cpp host/app/main.cpp host/tests/test_shader_disk_cache.cpp host/tests/CMakeLists.txt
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
  - `TextureTranscoder::decode_astc_to_rgba8_for_test(ID3D11DeviceContext* ctx, uint32_t gl_internalformat, uint32_t width, uint32_t height, const void* src_bytes, size_t src_len) -> std::expected<std::vector<uint8_t>, std::string>` (strictly test/verification path running the exact `CS_AstcDecodeRgba8` HLSL decoder so PSNR of the ASTC decode stage can be measured directly against `>= 45 dB`; production `transcode(...)` still NEVER allocates uncompressed RGBA8 VRAM!).
  - Upgraded `CS_AstcToBc7` supporting all 14 Khronos ASTC 2D block footprints (`4x4`..`12x12`), BISE bit/trit/quint sequences, 1–4 partitions via Khronos `select_partition` hash, dual-plane weights (`dual_plane=1`, `ccs`), all 12 LDR CEM modes (0, 1, 4, 5, 6, 8, 9, 10, 12, 13 + blue contraction), and per-block BC7 Mode 1 (2-subset 64-partition RGB) vs Mode 6 (1-subset RGBA) minimum-SSE selection.

- [ ] **Step 1: Write failing ASTC PSNR tests in `host/tests/test_texture_transcoder.cpp`**

Add deterministic ASTC LDR test-block encoders in the test file (matching Khronos ASTC 2D LDR spec exactly!) covering:
1. **1-partition BISE trit/quint gradient block (`4x4`, `6x6`, `8x8`, `10x8`, `12x12`)** — e.g. weight range 2 (trit, 0..2), range 4 (quint, 0..4), range 5 (1-bit + trit, 0..5), range 7 (1-bit + quint, 0..9), endpoint BISE quint/trit unquantization, non-4x4 bilinear weight grid infill (`infill_weights`).
2. **2-partition, 3-partition, and 4-partition blocks (`4x4` and `8x8`)** with distinct high-contrast colors per partition (exercising Khronos `select_partition` hash & multi-partition CEM bits).
3. **Dual-plane block (`4x4` and `6x6`, `dual_plane=1`)** where plane 0 drives RGB and plane 1 drives the `ccs` channel independently (e.g., independent R or A gradient).
4. **Malformed/degenerate ASTC block resilience (Review Focus #3):** Reserved block mode (`0x000`), `> 64` weights, and non-multiple texture size (`13x9` ASTC `5x5`) decode cleanly without GPU TDR/crash.

Assert exact spec PSNR gates:
- `decode_astc_to_rgba8_for_test` vs ground-truth expected RGBA8: **`>= 45.0 dB`** across ALL 1–4 partition, dual-plane, and BISE trit/quint cases across `4x4`, `6x6`, `8x8`, `10x10`, `12x12`.
- End-to-end GPU `transcode()` (`ASTC -> BC7` via `CS_AstcToBc7`, zero RGBA8 VRAM allocation):
  - **`>= 40.0 dB`** on 1-partition / smooth / gradient / void-extent blocks.
  - **`>= 34.0 dB`** on high-contrast 2–4 partition and dual-plane blocks.

- [ ] **Step 2: Run test to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[transcode]"`
Expected: FAIL (missing `decode_astc_to_rgba8_for_test` and current simplified ASTC approximation fails multi-partition / BISE / dual-plane PSNR).

- [ ] **Step 3: Implement full Khronos ASTC LDR BISE + multi-partition + dual-plane decoder and BC7 Mode 1/6 encoder in `host/gfx/texture_transcoder.{hpp,cpp}`**

- Implement in `kTranscodeHlslSource` (`cs_5_0`, keeping register pressure low and compiling cleanly with `D3DCOMPILE_OPTIMIZATION_LEVEL3`):
  - **Bit-stream readers:** `read_bits_128(blk, pos, n)` (LSB-first for header/endpoints) and `read_bits_rev_128(blk, pos, n)` (MSB-reversed for weights).
  - **Full BISE decoder (`decode_bise_sequence`):** Exact Khronos Table C.2.7 integer sequence decoder supporting pure bits, trit blocks (5 values packed into 8 bits + `b` low bits each), and quint blocks (3 values packed into 7 bits + `b` low bits each), plus exact ASTC `unquantize_color(v, range)` and `unquantize_weight(v, range)` tables.
  - **Block mode decoder (`parse_astc_block_mode`):** Extracts weight grid `(wt_w, wt_h)`, weight range `wt_range`, `dual_plane`, and validates `num_weights <= 64` and `weight_bits` within `[24, 96]` (returning magenta/zero error color on illegal reserved modes per Khronos spec!).
  - **Partition hash (`astc_select_partition`):** Exact Khronos `hash52` + `select_partition(seed, x, y, 0, part_cnt, small_block)` supporting 1–4 partitions.
  - **Color Endpoint Modes (LDR):** Full support for CEMs `0` (Lum Direct), `1` (Lum Base+Offset), `4` (Lum+Alpha Direct), `5` (Lum+Alpha Base+Offset), `6` (RGB Base+Scale), `8` (RGB Direct), `9` (RGB Base+Offset), `10` (RGB Base+Scale + 2A), `12` (RGBA Direct), `13` (RGBA Base+Offset), including bit-transfer & blue-contraction helpers (`bit_transfer_signed`, `blue_contract`).
  - **Weight bilinear infill (`sample_astc_weight`):** Exact `(gs_x, gs_y)` fractional `(1024 + block_dim/2) / (block_dim - 1)` coordinate scaling and 4-tap bilinear weight interpolation (`(w00*f00 + w01*f01 + w10*f10 + w11*f11 + 8) >> 4`), supporting dual-plane index spacing (`2 * idx + plane`).
  - **BC7 Mode 1 (2-subset opaque RGB, 64 standard BC7 partition shapes) + BC7 Mode 6 (1-subset RGBA):** When block alpha is uniformly 255 and Mode 6 error exceeds a tight threshold, evaluate top candidate BC7 Mode 1 partitions (`encode_bc7_mode1`) and pick whichever of Mode 1 or Mode 6 yields lower block SSE!
  - Expose `CS_AstcDecodeRgba8` strictly through `TextureTranscoder::decode_astc_to_rgba8_for_test` (never called on `transcode()`).

- [ ] **Step 4: Run `[transcode]` tests to verify GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[transcode]"`
Expected: ALL PASS with `>= 45 dB` decode PSNR, `>= 40 dB` 1-part BC7 PSNR, `>= 34 dB` multi-part/dual-plane BC7 PSNR, and `0` RGBA8 VRAM expansion in `transcode()`.

- [ ] **Step 5: Commit**

```powershell
git add host/gfx/texture_transcoder.hpp host/gfx/texture_transcoder.cpp host/tests/test_texture_transcoder.cpp
git commit -m "feat(phase6d): expand ASTC compute transcoder to full BISE multi-partition dual-plane LDR with BC7 Mode 1/6"
```

---

### Task 4: 1080p/120 Hz `Launcher3QuickStep` UI Polish & SELinux `enforcing` Domain Audit (6D.4)

**Files:**
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:85-95` (switch `Launcher3QuickStepGo` → `Launcher3QuickStep`)
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.rc:69-105` (replace `u:r:shell:s0` hack on `qiv_boot_complete.sh` with proper dedicated vendor service `qiv-boot-setup`)
- Create: `guest/android/device/qiv/qivplayer/sepolicy/qiv_boot_setup.te`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/file_contexts`
- Modify: `host/app/android_profile.hpp:74-95` (`androidboot.selinux=enforcing` default)
- Modify: `host/tests/test_phase4_aosp_boot.cpp` & `host/tests/test_phase6b_reliability.cpp` (assert `getenforce == Enforcing`, zero blocking AVCs, `Launcher3QuickStep` running, and Play Store icon persistence across 1080p 120 Hz restart)

**Interfaces:**
- Consumes: `tools/build_aosp16.sh`, existing Phase 4 / 5 / 6A / 6B hardware gates.
- Produces:
  - Full `Launcher3QuickStep` system app replacing Android Go `Launcher3QuickStepGo` (fixes narrow/misaligned AllApps drawer on `1920x1080 @ 280 dpi @ 120 Hz` & `1080x1920` portrait).
  - Clean vendor SELinux enforcing policies (`qiv_boot_setup`, `qiv_setup_wifi`, `qiv_hal`, `hal_audio_default`, `hal_radio_default`, `berberis_pcache` — zero `permissive` domain declarations).
  - Default `androidboot.selinux=enforcing` in `host/app/android_profile.hpp`.

- [ ] **Step 1: Collect comprehensive permissive AVC audit log from live Android 16**

Boot live Android 16 (on an isolated temp userdata copy, WITH and WITHOUT `gms_overlay.ext4.img`) exercising: cold boot, `qiv_setup_wifi` / `virt_wifi` `wlan0`, `minradio`, `qiv_boot_complete.sh`, SurfaceFlinger / Gralloc5 / HWC3 / EGL / Vulkan, `/dev/qiv_audio` (Cromite WebAudio), ZRAM, `berberis.pcache` (`QivArm64GameApk`), Cromite, Fossify Gallery, and Play Store. Capture all `avc: denied` lines from `dmesg` + `logcat -b all` into a scratch log for exact least-privilege rule authoring.

- [ ] **Step 2: Author minimal vendor SELinux policies & switch to `Launcher3QuickStep`**

- In `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`: replace `Launcher3QuickStepGo` with `Launcher3QuickStep` (and verify `com.android.launcher3` builds cleanly without conflicts).
- In `guest/android/device/qiv/qivplayer/init.qivplayer.rc`: define `service qiv-boot-setup /vendor/bin/sh /vendor/etc/qiv_boot_complete.sh` (`oneshot`, `disabled`, `user root`, `group root system`) triggered on `property:sys.boot_completed=1`, replacing the permissive `exec_background u:r:shell:s0` workaround.
- Create `guest/android/device/qiv/qivplayer/sepolicy/qiv_boot_setup.te` and update `qiv_hal.te` + `file_contexts` with strictly the minimal least-privilege `allow` rules required by the Step 1 AVC audit (zero `permissive` directives, zero `unconfined` grants).
- Add a failing test assertion in `host/tests/test_phase6b_reliability.cpp` requiring `trim_str(adb_shell(L"getenforce").output) == "Enforcing"`, zero `avc: denied` errors blocking core QivPlayer domains, and verifying Play Store remains installed & queryable (`pm resolve-activity -a android.intent.action.MAIN -c android.intent.category.LAUNCHER com.android.vending`) at `1920x1080 @ 120 Hz`.

- [ ] **Step 3: Switch `androidboot.selinux=enforcing` in `host/app/android_profile.hpp` and rebuild AOSP 16 `systemimage` + `vendorimage`**

- Update both `Desktop` and `Low` cmdlines in `host/app/android_profile.hpp` to `androidboot.selinux=enforcing` (updating any unit test string check in `test_instance_manager.cpp` / `test_phase4_aosp_boot.cpp` accordingly).
- Run `wsl -e bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/build_aosp16.sh --targets 'systemimage vendorimage ramdisk'"` (leaving `userdata.ext4.img` pristine!).

- [ ] **Step 4: Verify live `Enforcing` boot across Phase 4, Phase 5, Phase 6A, Phase 6B & GMS gates**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase4][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase5][hw]"
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = "1"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6b][hw]"
```
Expected: ALL PASS with `getenforce == Enforcing`, `audio_frames >= 4800`, `idle_cpu < 1.0%`, `readbacks == 0`, `Launcher3QuickStep` running cleanly at `1920x1080 @ 120 Hz`, and `Play Store` launcher activity resolved cleanly! (If any newly surfaced enforcing AVC blocks a service, add the minimal allow rule, rebuild `vendorimage`, and re-verify until 0 blocking AVCs remain.)

- [ ] **Step 5: Commit**

```powershell
git add guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk guest/android/device/qiv/qivplayer/init.qivplayer.rc guest/android/device/qiv/qivplayer/sepolicy/ host/app/android_profile.hpp host/tests/test_phase4_aosp_boot.cpp host/tests/test_phase6b_reliability.cpp
git commit -m "feat(phase6d): switch to Launcher3QuickStep and enable androidboot.selinux=enforcing with least-privilege vendor policy"
```

---

### Task 5: Automated Laptop 4 GB & Desktop 1440p/4K 120 FPS Soak Verification Gates (6D.5)

**Files:**
- Create: `host/tests/test_phase6d_soak.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Create: `tools/run_soak_gate.ps1`

**Interfaces:**
- Consumes: `qiv::vmm::Vm`, `qiv::devices::DeviceSet`, `qiv::gfx::AngleBackend`, `qiv::gfx::VulkanBackend`, `qiv::gfx::ShaderDiskCache`, `qiv::shell::query_process_memory`, `qiv::shell::FrameTimeTracker`, Win32 Job Object (`CreateJobObjectW` / `SetInformationJobObject(JobObjectExtendedLimitInformation)`).
- Produces:
  - Pure testable `qiv::soak::SoakSample`, `qiv::soak::SoakBudget`, `qiv::soak::evaluate_soak_samples(...)` (unit-tested in normal CI without needing 2 hours!).
  - Opt-in Catch2 `[soak][laptop][hw]` (`Phase 6D Laptop 4 GB Cap Soak Gate`, env `QIV_RUN_SOAK_GATE=1`, duration `QIV_SOAK_MINUTES`, default `120` min; asserts modeled RAM `< 3.6 GiB` under Job Object cap, post-workload `qiv_balloon` slab `MEM_DECOMMIT`, settled idle CPU `< 1.0%`, `0` HLT exits, `0` handle/slab leaks).
  - Opt-in Catch2 `[soak][desktop][hw]` (`Phase 6D Desktop 1440p/4K 120 FPS Soak Gate`, env `QIV_RUN_SOAK_GATE=1`, `QIV_SOAK_RES=2560x1440|3840x2160`, duration `QIV_SOAK_MINUTES`, default `120` min; asserts Native Vulkan 1.3 + persistent shader cache active, `0` presentation CPU readbacks, bounded `p99` frame pacing, `0` leaked ASG/Vulkan/DXGI handles, `0` slab leaks).
  - `tools/run_soak_gate.ps1 -Mode laptop|desktop -Minutes 120 [-Resolution 2560x1440] [-OutDir <dir>]` writing `soak_<mode>_samples.csv` and `soak_<mode>_summary.json`.

- [ ] **Step 1: Write failing soak evaluator unit tests in `host/tests/test_phase6d_soak.cpp`**

Test pure `evaluate_soak_samples(...)` (runs in default CI `[soak][unit]`):
- Passing laptop soak series (`max_rss_mb < 3686`, `post_reclaim_slabs < peak_slabs`, `idle_cpu_pct < 1.0`, `hlt_exits == 0`, `handle_growth <= tolerance`).
- Failing series for each violation: RAM breach (`>= 3686 MiB`), monotonic handle/ColorBuffer leak (`end > start + tolerance`), non-zero CPU readback (`readbacks > 0`), or idle CPU breach (`>= 1.0%`).
- Verify `[soak][hw]` tests SKIP cleanly when `QIV_RUN_SOAK_GATE` is unset (Review Focus #5).

- [ ] **Step 2: Run build to verify RED**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests`
Expected: FAIL to compile (`test_phase6d_soak.cpp` evaluator not yet implemented).

- [ ] **Step 3: Implement `host/tests/test_phase6d_soak.cpp` and `tools/run_soak_gate.ps1`**

- Implement `evaluate_soak_samples`, Windows Job Object memory-cap RAII wrapper (`JobMemoryCap`), and both `[soak][laptop][hw]` and `[soak][desktop][hw]` tests operating strictly on isolated temp copies of `userdata.ext4.img`, logging timestamped CSV rows every 15 seconds (and summary JSON on completion/abort).
- Implement `tools/run_soak_gate.ps1` (Windows PowerShell 5.1 compatible, zero `&&`/`||`, passes `PSScriptAnalyzer` cleanly) supporting `-Mode laptop|desktop|both`, `-Minutes <int>` (default `120`), `-Resolution 2560x1440|3840x2160`, and `-OutDir`.

- [ ] **Step 4: Run `[soak][unit]` + 2-minute live smoke run of BOTH soak gates via `tools/run_soak_gate.ps1`**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[soak][unit]"
.\tools\run_soak_gate.ps1 -Mode laptop -Minutes 2
.\tools\run_soak_gate.ps1 -Mode desktop -Minutes 2 -Resolution 2560x1440
```
Expected: `[soak][unit]` PASS, both 2-minute live soak smoke runs PASS with valid CSV + JSON summaries, `0` leaks, `0` readbacks, `< 1.0%` idle CPU, and `stage/userdata.ext4.img` untouched. (Full 120-minute unattended run is then ready to execute overnight via `.\tools\run_soak_gate.ps1 -Mode both -Minutes 120`!)

- [ ] **Step 5: Commit**

```powershell
git add host/tests/test_phase6d_soak.cpp host/tests/CMakeLists.txt tools/run_soak_gate.ps1
git commit -m "feat(phase6d): add Laptop 4 GB Cap and Desktop 1440p/4K 120 FPS soak gates and runner"
```

---

### Task 6: Telemetry HUD Integration, Final Verification & Documentation

**Files:**
- Modify: `host/shell/imgui_overlay.hpp:31-55` (add `shader_cache_hits`, `shader_cache_bytes`, `slabs_pinned` to `HudGraphicsSummary` / `HudMemorySummary`)
- Modify: `host/shell/imgui_overlay.cpp:675-735` (display Shader Cache hits/size, Slab Pinning state, and 3-tier Hardware Profile in Telemetry HUD `F2`)
- Modify: `host/app/main.cpp` (populate new Telemetry HUD fields each frame)
- Modify: `README.md` (update Phase 6D row to `✅ Completed` with verified metrics and `tools/run_soak_gate.ps1` usage)

**Interfaces:**
- Consumes: `AngleBackend::shader_cache_hits()`, `AngleBackend::shader_cache_bytes()`, `VulkanBackend::pipeline_cache_loaded()`, `HardwareProfile`, `slabs_currently_pinned`.
- Produces: Live Phase 6D observability in the `F2` Telemetry HUD and complete repository documentation.

- [ ] **Step 1: Wire Phase 6D telemetry fields into `ImGuiOverlay` and `main.cpp`, and update `README.md`**

- Populate `hud.gfx.shader_cache_hits`, `hud.gfx.shader_cache_bytes`, `hud.gfx.vk_pipeline_cache_loaded`, and `hud.memory.slabs_pinned` in `main.cpp` and render them cleanly in `render_telemetry_hud`.
- Update `README.md` roadmap table and usage notes with `androidboot.selinux=enforcing`, persistent shader cache, full BISE ASTC, and `tools/run_soak_gate.ps1`.

- [ ] **Step 2: Run full end-to-end verification gates**

Run:
```powershell
.\tools\ci-check.ps1
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = "1"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6b][hw]"
```
Expected:
- `.\tools\ci-check.ps1`: **ALL LOCAL CHECKS PASSED** (Linux CI 5/5, RelWithDebInfo + ASan `/W4 /WX` 0 warnings, `clang-tidy` 0 warnings, 100% CTests PASS).
- Shell benchmark: `pre_d3d11_ws_mb < 20.0`, `d3d11_imgui_ws_mb <= 110.0`, `interop_ok=true`.
- Live Phase 6B + GMS gates: **PASS** under `androidboot.selinux=enforcing`, `Launcher3QuickStep`, `audio_frames >= 4800`, `idle_cpu < 1.0%`, `readbacks == 0`.
- `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`: completely untouched.

- [ ] **Step 3: Commit**

```powershell
git add host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp README.md
git commit -m "feat(phase6d): wire Phase 6D telemetry into F2 HUD and update README"
```

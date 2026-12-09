# Phase 6F Implementation Plan: Tiered Virtual GPUs, Skia Text Fix, Media & App Stability, Decimal Sparse Storage, GPU-Aware Rendering & CodeQL Fixes

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans (inline execution in this session) to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver every Phase 6F host, guest, and AOSP 16 fix cleanly using the existing QivPlayer UI — fixing Skia blank text on non-default GPUs, expanding the 4-tier GPU & OEM device catalogs with auto-synced editable Device Name, fixing 50% decimal storage reporting & host-aware CPU/RAM/ROM ceilings, adding GPU-aware rendering modes + Software (WARP), fixing native YouTube (`media.c2.hal.selection=aidl` + Clearkey DRM) & WhatsApp (`nodelalloc` + `release-keys` + `su` removal + in-memory `/adb_keys`), and closing GitHub Code Scanning Alerts #20 & #21.

**Architecture:** All pure host and guest algorithms (`IboShadowCache`, GPU/device catalog, decimal-GB sparse math, `HostResourceLimits`, DXGI adapter classifier, in-memory CPIO `/qiv_host_adb_key` builder) live in small, focused C++20 modules unit-tested via Catch2/CTest before wiring into `main.cpp`, `imgui_overlay.cpp`, `libGLESv2_qiv.so`, and AOSP 16 (`qivplayer_x86_64`). Existing user instances (`%LOCALAPPDATA%\QivPlayer\instances\default`) and staged template `userdata.ext4.img` remain 100% preserved and non-destructively compatible.

**Tech Stack:** C++20 (`clang-cl` `/W4 /WX`, `clang-tidy`, Catch2/CTest, ASan), Win32 / D3D11 / DXGI 1.6 / Dear ImGui, WHPX VMM, AOSP 16 QPR2 (Soong/Ninja in Docker over WSL2 ext4), SELinux Enforcing, ADB over `127.0.0.1`.

**Spec:** `docs/design/2026-12-09-phase-6f-gpu-tiers-media-storage-stability-design.md`

## Global Constraints
- **Phase 6F Only:** Do NOT implement Phase 6G (no standalone Manager default change, no separate Settings OS window, no App Tabs); use the existing QivPlayer UI.
- **SPDX & Line Endings:** Every new source file starts with `// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0` (or `# SPDX-...`); all guest/shell scripts use LF line endings.
- **Zero Warnings & Alerts:** `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`), `0` `clang-tidy` warnings, `0` CodeQL alerts, Linux CI 5/5 PASS.
- **Hard Runtime Invariants:** `< 20 MiB` pre-D3D11 Private WS, `<= 110 MiB` D3D11+ImGui Private WS, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `< 9 GiB` slab-pin hard block, `127.0.0.1` loopback ADB + `ro.adb.secure=1`, `androidboot.selinux=enforcing`.
- **Non-Destructive Preservation:** Never mutate `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` or `%LOCALAPPDATA%\QivPlayer\instances\default`; never shrink or wipe existing `userdata.ext4.img`; never force-override RAM/ROM/CPU/GPU on Device Model selection; preserve all 10 existing GPU preset IDs and 14 existing device preset IDs.
- **No Proprietary Binaries in Git:** Clean-room AOSP only in Git; conditional Widevine L3 extraction only via user-consented `gms_installer` if live `logcat` after `media.c2.hal.selection=aidl` proves YouTube requires it.

## Review Focus
1. **Stale IBO shadow bytes after `glBufferSubData`, `glCopyBufferSubData`, `glUnmapBuffer`, or buffer reuse across targets:** `IboShadowCache` must stay coherent on partial writes, invalidate on unshadowed copy sources, respect the 4 MiB per-buffer / 16 MiB per-context caps without leaking bytes on overwrite/delete, and reject integer-overflowing `byte_offset + count * elem_sz` (tested in Task 5).
2. **Existing Phase 6E 64 GiB / 128 GiB `userdata.ext4.img` non-destructive upgrade:** `min_storage_tier_gb_for_logical_bytes()` must map existing `68.72 GB` (`64 GiB`) and `137.44 GB` (`128 GiB`) binary images to grow-only tiers (`128 GB` / `256 GB`) without ever attempting truncation or failing `SaveSettings` (tested in Task 3).
3. **Malformed or oversized `%USERPROFILE%\.android\adbkey.pub`:** `load_local_adb_pubkey()` / `validate_adb_pubkey_line()` must reject non-base64 chars, newlines/extra lines, control chars, or keys outside `[128..1536]` bytes so an attacker/corrupt file cannot inject extra CPIO entries or arbitrary `/data/misc/adb/adb_keys` lines (tested in Task 6).
4. **Device Name with spaces vs DNS-safe `net.hostname`:** Selecting `"Samsung Galaxy S23 Ultra"` auto-sets editable `display_name = "Galaxy S23 Ultra"` -> `androidboot.qiv_device_name=Galaxy~S23~Ultra` (decoded to `"Galaxy S23 Ultra"` for `Settings.Global.device_name`) while `androidboot.qiv_hostname=Galaxy-S23-Ultra` stays strictly `[A-Za-z0-9-]` for `net.hostname`, rejecting shell metacharacters (tested in Task 2 & Task 7).
5. **GPU-less / RDP / Low-RAM hosts in `Auto` and `Software` rendering modes:** `D3D11SwapChain::create(..., GfxBackendChoice::Software)` must initialize Microsoft WARP cleanly without failing on missing discrete adapter, and `classify_dxgi_adapter_for_auto()` must recommend `Software` on Microsoft Basic Render Driver (`0x1414`), `ANGLE` on legacy pre-2021 iGPUs or `<= 8 GiB` host RAM, and `Vulkan` on modern dGPUs/2021+ iGPUs (tested in Task 4).

---

### Task 1: Fix GitHub Code Scanning Alerts #20 & #21

**Files:**
- Modify: `host/tests/test_android_hal_logic.cpp:666-702`
- Modify: `host/tests/test_phase6b_reliability.cpp:582-615`
- Test: `host/tests/test_android_hal_logic.cpp` (`qiv_tests`)

**Interfaces:**
- Consumes: `qiv::devices::is_blocked_egress_ipv4(uint32_t)` (existing in `host/devices/qiv_net.hpp`).
- Produces: Clean widened `size_t` indexing in `test_android_hal_logic.cpp` and validated numeric IPv4 octet formatting in `test_phase6b_reliability.cpp` (0 CodeQL alerts).

- [ ] **Step 1: Add unit test verifying IPv4 egress validation + numeric octet formatting rejects blocked IPs and formats public IPs safely**
  Add a Catch2 test case `"Phase 6F Security: validated public IPv4 formatting rejects blocked addresses"` in `host/tests/test_android_hal_logic.cpp` checking loopback (`127.0.0.1`), RFC 1918 (`192.168.1.1`, `10.0.2.2`), link-local (`169.254.169.254`) are rejected while `1.1.1.1` / `104.16.132.229` format cleanly.
- [ ] **Step 2: Fix Alert #21 in `host/tests/test_android_hal_logic.cpp:674-700`**
  Widen `row`, `col`, `crow`, `ccol`, `w`, `h`, `lay.y_stride`, `lay.uv_stride`, `lay.uv_pixel_stride` to `size_t` before every multiplication; audit all nearby `host/tests/` and `guest/android/hardware/qiv/gralloc/qiv_yuv_convert.h` arithmetic for 32-bit multiply-to-`size_t`.
- [ ] **Step 3: Fix Alert #20 in `host/tests/test_phase6b_reliability.cpp:582-615`**
  Validate `const uint32_t ip_host = ntohl(sin->sin_addr.s_addr);` against `!qiv::devices::is_blocked_egress_ipv4(ip_host)` and format `cf_ipv4` exclusively via `snprintf("%u.%u.%u.%u", ...)` from the 4 numeric `uint8_t` octets (eliminating `InetNtopA` raw string taint from `getaddrinfo` into `adb_shell`).
- [ ] **Step 4: Build & run unit tests**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][security]"` and full `qiv_tests`.
  Expected: Build 0 warnings, tests PASS.
- [ ] **Step 5: Commit**
  `git commit -m "fix(security): resolve CodeQL alerts #20 and #21 in test suites"`

---

### Task 2: 4-Tier GPU Catalog (15 GPUs), Expanded Verified OEM Devices (26 Devices) & Auto-Synced Editable Device Name

**Files:**
- Modify: `host/app/device_presets.hpp`
- Modify: `host/app/device_presets.cpp`
- Modify: `host/app/instance_manager.hpp`
- Modify: `host/app/instance_manager.cpp`
- Modify: `host/shell/imgui_overlay.cpp`
- Modify: `host/app/main.cpp`
- Test: `host/tests/test_phase6e_unit.cpp` (or add `host/tests/test_phase6f_unit.cpp` registered in `host/tests/CMakeLists.txt`)

**Interfaces:**
- Produces:
  - `enum class GpuPresetTier : uint8_t { Default, Low, Medium, High, Ultra, Additional, Advanced };`
  - `GpuModelPreset` fields: `id`, `display_name`, `vendor`, `renderer`, `vulkan_vendor_id`, `tier`, `chipset`, `generation`, `is_primary_tier`, `is_advanced` (15 presets: `default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`, `adreno_830`, `adreno_750`, `adreno_650`, `adreno_618`, `adreno_530`, `immortalis_g720`, `mali_g715`, `mali_g615_mc2`, `xclipse_530`, `maleoon_910`).
  - `DeviceModelPreset` fields: adds `const char* marketing_name` and `GpuPresetTier gpu_tier` (26 presets: all 14 existing + 12 new verified OEM phones: `samsung_s8`, `pixel_2`, `oneplus_5t`, `samsung_s10`, `pixel_4`, `oneplus_7t`, `samsung_s23_ultra`, `oneplus_11`, `xiaomi_13`, `samsung_s26_ultra`, `oneplus_15`, `xiaomi_17`).
  - `apply_device_model_preset_to_draft(HudSettingsDraft&, std::string_view)`: auto-syncs `draft.display_name = preset->marketing_name` while NEVER modifying `vcpus`, `ram_mb`, `storage_gb`, `gpu_preset_id`, `gpu_vendor`, or `gpu_renderer`.
  - `build_android_launch_plan(...)`: emits `androidboot.qiv_device_name=<tilde-encoded friendly name>` AND `androidboot.qiv_hostname=<DNS-safe hyphenated token>` (Review Focus #4).

- [ ] **Step 1: Write failing unit tests in `host/tests/test_phase6f_unit.cpp` (registered in `host/tests/CMakeLists.txt`)**
  Test:
  - `gpu_model_presets()` returns 15 presets; primary 4 tiers are `adreno_540` (Low), `adreno_640` (Medium), `adreno_740` (High), `adreno_840` (Ultra); all 5 new GPUs (`adreno_540`, `adreno_618`, `adreno_650`, `adreno_840`, `mali_g615_mc2`) and all 10 existing GPUs (`maleoon_910` with `is_advanced == true`, `default` with empty vendor/renderer) exist with consistent Vulkan vendor IDs matching `infer_vulkan_vendor_id()`.
  - `device_model_presets()` returns 26 presets; all 14 existing preset IDs retain exact OEM fields and `default_gpu_preset_id`; all 12 new OEM phones match verified brand/manufacturer/model/device_code/tier GPU; every `marketing_name` encodes cleanly via `encode_boot_prop_value(..., 32u)`.
  - `apply_device_model_preset_to_draft(draft, "samsung_s23_ultra")` updates `draft.display_name` to `"Galaxy S23 Ultra"` and leaves `vcpus`, `ram_mb`, `storage_gb`, `gpu_preset_id` unchanged; subsequent user edit to `draft.display_name = "My Custom Phone"` persists cleanly.
  - `build_android_launch_plan()` with `cfg.name = "Galaxy S23 Ultra"` emits `androidboot.qiv_device_name=Galaxy~S23~Ultra` and `androidboot.qiv_hostname=Galaxy-S23-Ultra` and rejects shell metacharacters (Review Focus #4).
- [ ] **Step 2: Build & run failing test to verify RED**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][catalog]"`
  Expected: FAIL (missing `GpuPresetTier`, `marketing_name`, new presets, or `display_name` sync).
- [ ] **Step 3: Implement expanded GPU/device catalogs, auto-synced editable Device Name, cmdline split, and grouped Tier UI in Model tab**
  - Update `device_presets.{hpp,cpp}` with all 15 GPUs and 26 verified devices (with recommended tiers using `64 / 128 / 256 GB`).
  - Update `apply_device_model_preset_to_draft()` in `imgui_overlay.cpp` to sync `draft.display_name = preset->marketing_name`.
  - Group the GPU combo in `imgui_overlay.cpp` cleanly under `Default`, `Primary Tiers (Low / Medium / High / Ultra)`, `Additional GPUs`, `Advanced`, and `Custom`; group Device Model dropdown cleanly (`Base`, `Ultra`, `High`, `Medium`, `Low`, `Other Verified`, `Custom`).
  - Update `instance_manager.cpp` `build_android_launch_plan()` to emit `androidboot.qiv_device_name=<encode_boot_prop_value(cfg.name, 32u) or fallback>` and `androidboot.qiv_hostname=<sanitize_device_name_from_display(cfg.name)>`.
  - Update any existing Phase 6E count assertion in `test_phase6e_unit.cpp` if it pinned `== 14` or `== 10` (change to `>=` or verify exact compatibility).
- [ ] **Step 4: Build & run all unit tests (GREEN)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][catalog]"` and full `qiv_tests`.
  Expected: 100% PASS, 0 warnings.
- [ ] **Step 5: Commit**
  `git commit -m "feat(presets): add 4-tier GPU presets, 12 verified OEM phones, and auto-synced editable device name"`

---

### Task 3: Decimal-GB Sparse Storage Sizing & Dynamic Host-Aware CPU/RAM/ROM Ceilings

**Files:**
- Modify: `host/shell/telemetry.hpp`
- Modify: `host/shell/telemetry.cpp`
- Modify: `host/app/instance_manager.hpp`
- Modify: `host/app/instance_manager.cpp`
- Modify: `host/shell/imgui_overlay.hpp`
- Modify: `host/shell/imgui_overlay.cpp`
- Modify: `host/app/main.cpp`
- Test: `host/tests/test_phase6f_unit.cpp`

**Interfaces:**
- Produces:
  - `struct HostResourceLimits { uint32_t max_vcpus; uint32_t max_ram_mb; };`
  - `HostResourceLimits compute_host_resource_limits(uint64_t host_ram_bytes, uint32_t logical_cpus) noexcept;` (`max_vcpus = clamp(logical_cpus / 2, 1, 8)`, `max_ram_mb` strictly `< host_ram_mb` clamped to `[1024, 12288]` leaving `>= max(2048 MB, host_ram_mb / 6)` host headroom on `>= 4 GB` hosts).
  - `uint64_t compute_userdata_logical_bytes(uint32_t target_gb) noexcept;` (decimal GB minus OS allowance, 4 MiB aligned: `64 -> 55,998,152,704`, `128 -> 119,997,235,200`, `256 -> 247,996,579,840`, legacy `32 -> 24 GB`, `16 -> 12 GB`).
  - `uint32_t min_storage_tier_gb_for_logical_bytes(uint64_t logical_bytes) noexcept;` (inverse grow-only helper).
  - `ensure_userdata_sparse_size(img_path, target_gb)` uses `compute_userdata_logical_bytes(target_gb)` (strictly grow-only).
  - `apply_recommended_tier_to_draft(HudSettingsDraft&, const RecommendedMemoryTier&, const HostResourceLimits&)` clamps applied suggestions cleanly against host limits and `min_storage_gb`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_phase6f_unit.cpp`**
  Test:
  - `compute_userdata_logical_bytes(64)` is in `(32e9, 64e9]` (`55,998,152,704`), `(128)` in `(64e9, 128e9]` (`119,997,235,200`), `(256)` in `(128e9, 256e9]` (`247,996,579,840`), all 4 MiB aligned; simulated Android `FileUtils.roundStorageSize()` returns exact `64 GB`, `128 GB`, `256 GB` with OS delta `8 GB`!
  - `min_storage_tier_gb_for_logical_bytes()` maps existing Phase 6E binary `64 GiB` (`68,719,476,736`) -> `<= 128 GB` (`77 GB`, next pill `128 GB`) and `128 GiB` (`137,438,953,472`) -> `<= 256 GB` (`146 GB`, next pill `256 GB`), and `ensure_userdata_sparse_size` never shrinks an existing larger file (Review Focus #2).
  - `compute_host_resource_limits()` on `(4 GiB, 4 CPUs)`, `(8 GiB, 8 CPUs)`, `(16 GiB, 16 CPUs)`, `(32 GiB, 24 CPUs)`: `max_vcpus` strictly in `[1..8]` and `<= logical_cpus / 2`; `max_ram_mb` strictly `< host_ram_mb` and `<= 12288`.
- [ ] **Step 2: Build & run failing test (RED)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][storage_limits]"`
  Expected: FAIL.
- [ ] **Step 3: Implement decimal storage sizing, `HostResourceLimits`, and updated Performance UI (`1..8` CPU, `1/2/4/6/8/12 GB` RAM, `64/128/256 GB` ROM)**
  - Implement `compute_host_resource_limits()` in `telemetry.{hpp,cpp}` and update `classify_hardware()` default `storage_gb = 64u` (sparse NTFS).
  - Implement `compute_userdata_logical_bytes()` & `min_storage_tier_gb_for_logical_bytes()` in `instance_manager.{hpp,cpp}` and wire into `ensure_userdata_sparse_size()`, `build_instance_cards()`, and `SaveSettings` in `main.cpp`.
  - Update `imgui_overlay.cpp` Performance tab:
    - CPU pills/slider `1..8` disabled/clamped at `limits.max_vcpus` with clear host-limit caption.
    - RAM pills `{1, 2, 4, 6, 8, 12} GB` + Custom slider disabled/clamped at `limits.max_ram_mb`.
    - ROM pills `{64, 128, 256} GB` + Custom slider enforcing `min_storage_gb` grow-only floor.
    - Updated `performance_presets()` using `{1, 2, 4, 6, 8, 12} GB` RAM & `{64, 128, 256} GB` ROM, clamped safely against `limits` and `min_storage_gb` when selected.
- [ ] **Step 4: Build & run all unit tests (GREEN)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe`
  Expected: 100% PASS, 0 warnings.
- [ ] **Step 5: Commit**
  `git commit -m "feat(storage): switch sparse userdata to decimal GB sizing and add host-aware CPU/RAM/ROM limits"`

---

### Task 4: GPU-Aware Rendering Mode Classifier & Software (WARP / CPU) Backend

**Files:**
- Modify: `host/shell/d3d11_swapchain.hpp`
- Modify: `host/shell/d3d11_swapchain.cpp`
- Modify: `host/gfx/vulkan_backend.hpp`
- Modify: `host/gfx/vulkan_backend.cpp`
- Modify: `host/shell/imgui_overlay.cpp`
- Modify: `host/app/main.cpp`
- Test: `host/tests/test_phase6f_unit.cpp`

**Interfaces:**
- Produces:
  - `AdapterInfo::is_software = false` (set when `DXGI_ADAPTER_FLAG_SOFTWARE` or `vendor_id == 0x1414`).
  - `GfxBackendChoice::Software` added alongside `Auto`, `Angle`, `Vulkan`; `parse_gfx_backend_choice("software")` / `gfx_backend_choice_name(GfxBackendChoice::Software) == "software"`.
  - `struct AutoGfxRecommendation { GfxBackendChoice backend; const char* reason; };`
  - `AutoGfxRecommendation classify_dxgi_adapter_for_auto(const qiv::shell::AdapterInfo& adapter, bool low_ram_host) noexcept;`
  - `D3D11SwapChain::create(hwnd, w, h, enable_debug, prefer_discrete_gpu, force_warp = false)`: when `force_warp == true`, creates `D3D_DRIVER_TYPE_WARP` (and falls back to WARP automatically if no hardware D3D11 adapter exists!).

- [ ] **Step 1: Write failing unit tests in `host/tests/test_phase6f_unit.cpp`**
  Test:
  - `parse_gfx_backend_choice("software") == GfxBackendChoice::Software` and round-trip name `"software"`.
  - `classify_dxgi_adapter_for_auto()`:
    - Microsoft Basic Render Driver (`0x1414`, `is_software=true`) -> `Software`
    - NVIDIA RTX 4060 (`0x10DE`, 8 GiB VRAM, `low_ram=false`) -> `Vulkan`; legacy GT 730 (`0x10DE`, 2 GiB, `"NVIDIA GeForce GT 730"`) -> `Angle`
    - AMD RX 6700 XT (`0x1002`, 12 GiB) & Radeon 780M (`0x1002`, `"AMD Radeon 780M Graphics"`) -> `Vulkan`; AMD Vega 8 (`0x1002`, 512 MiB, `"AMD Radeon(TM) Vega 8 Graphics"`) -> `Angle`
    - Intel Iris Xe / Arc (`0x8086`, `"Intel(R) Iris(R) Xe Graphics"`, `"Intel(R) Arc(TM) A770"`) -> `Vulkan`; Intel UHD 630 (`0x8086`, `"Intel(R) UHD Graphics 630"`) -> `Angle`
    - Any modern GPU with `low_ram_host == true` -> `Angle` (conserving host RAM).
  - Live `D3D11SwapChain::create(..., force_warp = true)` on a hidden Win32 window succeeds and reports `adapter_info().is_software == true` (Review Focus #5).
- [ ] **Step 2: Build & run failing test (RED)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][gfx_mode]"`
  Expected: FAIL.
- [ ] **Step 3: Implement `GfxBackendChoice::Software`, `classify_dxgi_adapter_for_auto()`, `D3D_DRIVER_TYPE_WARP`, and 4-option Rendering Mode UI with live GPU hint**
  - Extend `d3d11_swapchain.{hpp,cpp}` (`is_software`, `force_warp` param + clean automatic WARP fallback if HW adapter creation fails).
  - Extend `vulkan_backend.{hpp,cpp}` (`GfxBackendChoice::Software`, `classify_dxgi_adapter_for_auto()`).
  - Wire `main.cpp` (peek `gfx_backend` before `D3D11SwapChain::create`, pass `force_warp = (effective == Software)`, use `classify_dxgi_adapter_for_auto(swapchain.adapter_info(), hardware.prefer_angle_auto)` for `Auto`, persist `"software"` in `SaveSettings` & `instance.json`).
  - Update `imgui_overlay.cpp` Performance tab Rendering Mode dropdown to 4 choices (`Auto (Recommended)`, `Native Vulkan 1.3`, `ANGLE D3D11 (DirectX 11)`, `Software (WARP / CPU)`) + 1-line live detected GPU recommendation label.
- [ ] **Step 4: Build & run all unit tests (GREEN)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe`
  Expected: 100% PASS, 0 warnings.
- [ ] **Step 5: Commit**
  `git commit -m "feat(gfx): add GPU-aware Auto rendering classifier and Software WARP fallback mode"`

---

### Task 5: Guest Skia Blank-Text Fix — Bounded `IboShadowCache`

**Files:**
- Create: `guest/libs/qiv_gfx/ibo_shadow_cache.hpp`
- Modify: `guest/android/hardware/qiv/gl/gles2_android.cpp`
- Test: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Produces (`guest/libs/qiv_gfx/ibo_shadow_cache.hpp`, namespace `qiv::gfx`):
  - `class IboShadowCache` with `kMaxBufferBytes = 4u * 1024u * 1024u`, `kMaxTotalBytes = 16u * 1024u * 1024u`:
    - `void on_buffer_data(uint32_t id, bool is_element_array, size_t size, const void* data);`
    - `void on_buffer_sub_data(uint32_t id, size_t offset, size_t size, const void* data);`
    - `void on_copy_buffer_sub_data(uint32_t read_id, uint32_t write_id, size_t read_off, size_t write_off, size_t size);`
    - `void on_delete_buffer(uint32_t id);`
    - `[[nodiscard]] bool find_max_vertex(uint32_t id, size_t byte_offset, uint32_t count, uint32_t index_type, uint32_t& out_max_vertex) const noexcept;`
    - `[[nodiscard]] size_t total_bytes() const noexcept;`

- [ ] **Step 1: Write failing unit tests in `host/tests/test_android_hal_logic.cpp`**
  Test (Review Focus #1):
  - Quad IBO (`GL_UNSIGNED_SHORT`, 6 indices `[0,1,2,2,1,3]` at offset 0 and `[4,5,6,6,5,7]` at byte offset 12) returns exact `max_vertex = 3` and `7`.
  - `GL_UNSIGNED_BYTE` and `GL_UNSIGNED_INT` index scanning work cleanly; index `>= 0x0FFFFFFFu` rejected.
  - `on_buffer_sub_data()` updates indices cleanly; `on_copy_buffer_sub_data()` copies when source shadowed and invalidates `write_id` when source is unshadowed; `on_buffer_data(..., size > 4 MiB)` evicts stale buffer and never exceeds 16 MiB context budget; `on_delete_buffer()` reclaims `total_bytes()`.
  - Integer overflow on `byte_offset + count * elem_sz` or out-of-bounds offset safely returns `false`.
- [ ] **Step 2: Build & run failing test (RED)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][ibo]"`
  Expected: FAIL (`ibo_shadow_cache.hpp` not found).
- [ ] **Step 3: Implement `guest/libs/qiv_gfx/ibo_shadow_cache.hpp` and wire into `guest/android/hardware/qiv/gl/gles2_android.cpp`**
  - Add `qiv::gfx::IboShadowCache ibo_shadow;` to `GlContextState`.
  - Hook `glBufferData`, `glBufferSubData`, `glCopyBufferSubData`, `glFlushMappedBufferRange`, `glUnmapBuffer`, and `glDeleteBuffers`.
  - In `glDrawElements` and `glDrawElementsInstanced`: when `!client_ibo && client_per_vertex`, query `cur_ctx().ibo_shadow.find_max_vertex(st_ref.bound_element_array_buffer(), reinterpret_cast<uintptr_t>(idx), static_cast<uint32_t>(c), t, max_vertex)`. If found, stage client-side per-vertex attributes `[0 .. max_vertex]` (and per-instance attributes `[0 .. inst-1]` in `glDrawElementsInstanced`) into temp VBOs while keeping the server IBO bound, call `glDrawElementsOffset` / `glDrawElementsInstancedOffset`, and clean up temp VBOs!
- [ ] **Step 4: Build & run all unit tests (GREEN)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe`
  Expected: 100% PASS, 0 warnings.
- [ ] **Step 5: Commit**
  `git commit -m "fix(gl): add bounded guest IBO shadow cache to fix Skia blank text on non-default GPUs"`

---

### Task 6: Host In-Memory Local ADB Key CPIO Provisioning & Migrate 6 HW CTest Suites from `su 0` to `adb root`

**Files:**
- Create: `host/vmm/adb_key_cpio.hpp`
- Create: `host/vmm/adb_key_cpio.cpp`
- Modify: `host/vmm/CMakeLists.txt`
- Modify: `host/vmm/linux_boot_loader.hpp`
- Modify: `host/vmm/linux_boot_loader.cpp`
- Modify: `host/vmm/vm.hpp`
- Modify: `host/vmm/vm.cpp`
- Modify: `host/app/main.cpp`
- Modify: `host/tests/test_phase4_aosp_boot.cpp`
- Modify: `host/tests/test_phase5_gaming_stack.cpp`
- Modify: `host/tests/test_phase6a_consumer_android.cpp`
- Modify: `host/tests/test_phase6b_reliability.cpp`
- Modify: `host/tests/test_phase6d_soak.cpp`
- Modify: `host/tests/test_phase6e_consumer_polish.cpp`
- Test: `host/tests/test_phase6f_unit.cpp`

**Interfaces:**
- Produces (`host/vmm/adb_key_cpio.{hpp,cpp}`, namespace `qiv::vmm`):
  - `[[nodiscard]] std::optional<std::string> validate_adb_pubkey_line(std::string_view raw);`
  - `[[nodiscard]] std::optional<std::vector<std::byte>> build_single_file_newc_cpio(std::string_view filename, std::string_view content, uint32_t mode = 0100600u);`
  - `[[nodiscard]] std::vector<std::byte> load_local_adb_key_initramfs_overlay();` (reads `%USERPROFILE%\.android\adbkey.pub`, validates strictly, returns `newc` CPIO containing `qiv_host_adb_key` or empty vector if absent/invalid).
  - `LinuxBootConfig::extra_initramfs_cpio` & `VmConfig::extra_initramfs_cpio` (appended after 4-byte NUL alignment to the in-memory initramfs buffer before loading into guest RAM).

- [ ] **Step 1: Write failing unit tests in `host/tests/test_phase6f_unit.cpp`**
  Test (Review Focus #3):
  - `validate_adb_pubkey_line()` accepts valid base64 RSA pubkey + optional `user@host` comment, strips trailing `\r\n`, and rejects empty, `< 128` bytes, `> 1536` bytes, multi-line injection (`"...\nQAAA..."`), shell metacharacters (`;`, `` ` ``, `$`, quotes), and non-ASCII.
  - `build_single_file_newc_cpio("qiv_host_adb_key", key)` emits valid `070701` SVR4 `newc` header, 4-byte aligned filename & payload, exact filesize hex, and `TRAILER!!!` record (4-byte aligned total size).
  - `load_linux_64bit()` / helper appends `extra_initramfs_cpio` cleanly on a 4-byte boundary without mutating the source file on disk.
- [ ] **Step 2: Build & run failing test (RED)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][adb_cpio]"`
  Expected: FAIL.
- [ ] **Step 3: Implement `adb_key_cpio.{hpp,cpp}`, wire into `linux_boot_loader`, `vm`, `main.cpp`, and migrate all 6 HW CTest suites**
  - Wire `vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();` in `main.cpp` (whenever launching Android with loopback ADB enabled) and in all 6 HW CTest suites (`test_phase4`, `test_phase5`, `test_phase6a`, `test_phase6b`, `test_phase6d`, `test_phase6e`).
  - Remove `provision_adb_key_via_serial(...)` serial `su 0` hacks from all 6 HW suites; replace privileged `su 0 <cmd>` assertions with `adb root` + wait-for-device + direct `adb shell <cmd>` (re-verifying `ro.adb.secure=1` and `Enforcing`).
- [ ] **Step 4: Build & run all unit tests (GREEN)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe`
  Expected: 100% PASS, 0 warnings.
- [ ] **Step 5: Commit**
  `git commit -m "feat(vmm): inject validated local adbkey.pub via in-memory CPIO overlay and migrate HW tests to adb root"`

---

### Task 7: Guest AOSP 16 Media (`media.c2.hal.selection=aidl` + Clearkey DRM), `nodelalloc`, `release-keys` + `su` Removal, Space-Decoded `device_name`, & AOSP 16 Rebuild

**Files:**
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`
- Modify: `guest/android/device/qiv/qivplayer/fstab.qivplayer`
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc`
- Modify: `guest/android/device/qiv/qivplayer/qiv_boot_complete.sh`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/init.te`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/qiv_boot_setup.te`
- Modify: `guest/android/patches/init/apply_init_patch.sh`
- Modify: `tools/build_aosp16.sh`
- Test: `host/tests/test_android_hal_logic.cpp` (static verification of device-tree XML/mk/fstab/rc/script invariants)

**Interfaces:**
- Produces: Rebuilt staged AOSP 16 images in `J:\DevDrive\qiv-deps\stage\aosp16\` (`system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz` — `userdata.ext4.img` untouched!) with:
  - `media.c2.hal.selection=aidl` in `PRODUCT_VENDOR_PROPERTIES`
  - `android.hardware.drm-service.clearkey` in `PRODUCT_PACKAGES`
  - `nodelalloc,barrier=1` on `/data` in `fstab.qivplayer`
  - `ro.build.tags=release-keys` (+ `ro.{system,vendor,product,system_ext}.build.tags=release-keys` & `:user/release-keys` fingerprint suffix preserving Option A `QivPlayer/qivplayer_x86_64/qivplayer:` prefix) in `apply_init_patch.sh`
  - `/system/xbin/su` and `/system/bin/su` removed from built system image
  - `first_stage_init.cpp` patch copying `/qiv_host_adb_key` -> `/second_stage_resources/qiv_host_adb_key` + `post-fs-data` merge into `/data/misc/adb/adb_keys` (`0640 system shell`, `restorecon`, unlink source)
  - `qiv_boot_complete.sh` decoding `~` -> `' '` for `Settings.Global.device_name` while `init.qivplayer.system_ext.rc` sets `net.hostname` from DNS-safe `ro.boot.qiv_hostname` (fallback `ro.boot.qiv_device_name`)
  - Updated `libGLESv2_qiv.so` containing `IboShadowCache` (from Task 5)

- [ ] **Step 1: Add failing static device-tree contract tests in `host/tests/test_android_hal_logic.cpp`**
  Assert `qivplayer_x86_64.mk` contains `media.c2.hal.selection=aidl` and `android.hardware.drm-service.clearkey`, `fstab.qivplayer` contains `nodelalloc`, `qiv_boot_complete.sh` decodes `~` to space for `device_name`, and `apply_init_patch.sh` patches `first_stage_init.cpp` (`qiv_host_adb_key`) and `release-keys`.
- [ ] **Step 2: Build & run failing test (RED)**
  Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo; .\build\clang-cl-relwithdebinfo\host\tests\qiv_tests.exe "[phase6f][guest_cfg]"`
  Expected: FAIL.
- [ ] **Step 3: Apply all guest device-tree, SELinux, `init` patch, and `build_aosp16.sh` (`su` strip) edits**
  - Ensure all edited `.sh`, `.rc`, `.te`, `.mk`, `fstab` files keep strict LF endings.
  - Run `host/tests/qiv_tests.exe "[phase6f][guest_cfg]"` -> verify GREEN.
- [ ] **Step 4: Run incremental AOSP 16 build via WSL `tools/build_aosp16.sh`**
  Run: `wsl -d Ubuntu -- bash /mnt/j/DevDrive/QivPlayer/tools/build_aosp16.sh --targets "systemimage vendorimage ramdisk"` (NOTE: intentionally omit `userdataimage` so `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` is NEVER mutated!).
  Verify `/mnt/wsl/aosp-out/target/product/qivplayer/system/xbin/su` is absent from staged `system.erofs.img` and `libGLESv2_qiv.so`, `android.hardware.drm-service.clearkey`, `media.c2.hal.selection=aidl`, and `init` are staged cleanly.
- [ ] **Step 5: Commit guest changes**
  `git commit -m "feat(guest): enable AIDL Codec2, Clearkey DRM, nodelalloc, release-keys, su removal, and local adb_keys sync"`

---

### Task 8: Phase 6F Live Hardware Gates, Real YouTube/WhatsApp Clone Verification, Full CI Check & Whole-Branch Final Review

**Files:**
- Create: `host/tests/test_phase6f_hw.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Optional (ONLY if live `logcat` after `media.c2.hal.selection=aidl` proves YouTube requires Widevine L3): `host/app/gms_installer.{hpp,cpp}`, `guest/gms_packer/gms_packer_init.sh`, `init.qivplayer.system_ext.rc`, `sepolicy/`

**Interfaces:**
- Produces: Live hardware Catch2 gates `[phase6f][hw]` covering every §7 Done Gate requirement.

- [ ] **Step 1: Write `host/tests/test_phase6f_hw.cpp` (registered in `CMakeLists.txt`, opt-in via `QIV_REQUIRE_PHASE6F_HW=1`)**
  Four live hardware tests:
  1. `[phase6f][gpu_text][hw]`: Boots AOSP 16 with `adreno_540` (Low), `adreno_740` (High), `adreno_840` (Ultra), and `mali_g615_mc2` (ARM) — verifies GLES `GL_VENDOR`/`GL_RENDERER` & Vulkan `deviceName`/`vendorID` parity, launches Settings (`com.android.settings`), captures `screencap` verifying non-blank rendered text pixels in the main content region, and confirms `0` presentation CPU readbacks & `0` AVCs.
  2. `[phase6f][identity][hw]`: Boots with `samsung_s23_ultra` (auto-synced `name = "Galaxy S23 Ultra"`) — verifies `settings get global device_name == "Galaxy S23 Ultra"`, `getprop net.hostname == "Galaxy-S23-Ultra"`, `ro.product.model == SM-S918B`, `ro.build.tags == release-keys`, `/system/xbin/su` & `/system/bin/su` absent, automatic local `adb` auth with `ro.adb.secure=1` (zero serial hack!), and `adb root` works cleanly.
  3. `[phase6f][storage][hw]`: Grows fresh 2 GiB sparse image to `64 GB` (`55,998,152,704` bytes) with sentinel file -> boots AOSP 16 -> verifies `df -B1 /data` total is in `(50e9, 64e9]` (Android rounds to `64 GB`, NOT `128 GB`!), NTFS allocated `< 2.5 GiB`, sentinel SHA-256 intact, and `mount` shows `nodelalloc`.
  4. `[phase6f][media][hw]`: Under `SELinux Enforcing`, verifies `getprop media.c2.hal.selection == aidl`, `dumpsys media.player` / `MediaCodecList` lists `c2.android.avc.decoder`, `c2.android.vp9.decoder`, `c2.android.av1.decoder`, `c2.android.aac.decoder`, `c2.android.opus.decoder`, `android.hardware.drm` Clearkey service is registered, runs real `MediaCodec` decode check, and checks `0` `mediaswcodec`/`drm`/`qiv-gralloc-allocator` AVCs.
- [ ] **Step 2: Live-verify real YouTube & WhatsApp on our non-destructive scratch clone (`J:\DevDrive\qiv-deps\tmp_diag_6f\userdata.ext4.img`)**
  Boot the newly built `qivplayer.exe` + AOSP 16 image on the scratch clone (`default` untouched!), test real YouTube video playback (`Big Buck Bunny`) and WhatsApp launch, inspect `logcat` + screenshots.
  - If YouTube plays cleanly: record screenshot & `logcat` evidence!
  - If `logcat` proves YouTube still fails due to a `SurfaceTexture`/`Gralloc5`/`EGLImage` bug OR missing Widevine L3: fix the confirmed cause (following §5.7.4 scope boundary) and re-verify!
- [ ] **Step 3: Run full CI + regression + hardware gates**
  - `.\tools\ci-check.ps1` (Linux CI 5/5, RelWithDebInfo + ASan `/W4 /WX` 0 warnings, `clang-tidy` 0 warnings, all unit CTests 100% PASS).
  - Software WARP smoke check: `.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --gfx-backend software --benchmark-frames 60` (exits 0, confirms WARP rendering).
  - Live HW gates: `QIV_REQUIRE_PHASE6F_HW=1` (`[phase6f][hw]`), `QIV_REQUIRE_PHASE6E_POLISH=1` (`[phase6e][hw]`), `QIV_REQUIRE_PHASE6B_RELIABILITY=1` (`[phase6b][hw]`) — confirming zero regressions across migrated `adb root` suites!
  - Confirm `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` and `%LOCALAPPDATA%\QivPlayer\instances\default` are 100% untouched.
- [ ] **Step 4: Commit `test_phase6f_hw.cpp` & run fresh whole-branch code review (`superpowers:requesting-code-review`)**
  Dispatch ONE fresh reviewer subagent (`Model: "inherit"`) over `f1bdc64..HEAD` with Review Focus + spec + plan; fix any Critical/Important findings via TDD in one pass and re-run `.\tools\ci-check.ps1`; stop and report complete Phase 6F results to the user before deciding on Phase 6G.

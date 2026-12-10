# QivPlayer Phase 6F Design Specification: Tiered Virtual GPUs, Skia Text Fix, Media & App Stability, Decimal Sparse Storage, GPU-Aware Rendering & CodeQL Fixes

> **Date:** 2026-12-09
> **Status:** Implemented & Verified (Phase 6F Complete on `main`; Phase 6G Completed Separately)
> **Baseline:** Phase 6E complete on `main` (`f1bdc64`, 131/131 CTests PASS, 0 `/W4 /WX` warnings, 0 `clang-tidy` warnings, `androidboot.selinux=enforcing`, `[phase6e][hw]` 4/4 PASS, `[phase6b][hw]` 2/2 PASS).
> **Companion Spec:** Phase 6G ([2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md](2026-12-09-phase-6g-multiwindow-manager-app-tabs-design.md)) — Independent Multi-Device Manager & Settings OS Windows + MuMu-Style App Tabs.

---

## 1. Intent & Why

Live testing of Phase 6E (`qivplayer.exe --instance default`) with Google Play Store, Candy Crush, YouTube, WhatsApp, Settings, and GitHub Code Scanning confirmed **seven concrete defects and user-experience gaps** that must be fully patched before expanding the desktop shell in Phase 6G:

1. **Blank text across Settings, Play Store, and WhatsApp whenever a non-default GPU preset is selected:**
   - **Confirmed root cause:** When `GL_VENDOR` is set to `Qualcomm`, `ARM`, or `Imagination`, Android's Skia Ganesh renderer enables `fPreferClientSideDynamicBuffers = true`. Skia's `AtlasTextOp` draws text glyphs using a **server-side quad IBO** (`GL_ELEMENT_ARRAY_BUFFER != 0`, ~24 KiB) paired with **client-side per-vertex attributes** (`GL_ARRAY_BUFFER == 0`, `divisor == 0`).
   - In `guest/android/hardware/qiv/gl/gles2_android.cpp:828-830` (`glDrawElements`) and `:927-929` (`glDrawElementsInstanced`), `if (!client_ibo && client_per_vertex) return;` silently drops every text draw call while bitmaps/icons (`glDrawArrays` / instanced) and pure-VBO games like Candy Crush still render normally.
2. **Tiered virtual GPU presets & matched OEM device catalog:**
   - Users need a clear **4-tier primary GPU selector** (**Low:** `Adreno 540`, **Medium:** `Adreno 640`, **High:** `Adreno 740`, **Ultra:** `Adreno 840`) paired with verified representative phones for each tier, **5 new GPU presets** (`Adreno 540`, `Adreno 618`, `Adreno 650`, `Adreno 840`, `Mali-G615 MC2`), full retention of **all 10 existing GPU presets** (keeping `Maleoon 910` under Advanced and `Native QivPlayer` as automatic/default), and zero GPU-specific emulation or fake extension advertisement.
3. **Device Name (`About phone -> Device name`) stays stuck at `Qiv-Player` when switching Device Model presets:**
   - **Confirmed root cause:** `apply_device_model_preset_to_draft()` (`host/shell/imgui_overlay.cpp:2491-2504`) only updates `device_brand`, `device_manufacturer`, `device_model`, and `device_code`, leaving `display_name` (which feeds `androidboot.qiv_device_name` -> `Settings.Global.device_name`) untouched.
4. **50% of allocated storage reported as "Reserved by Android 16 (Baklava)":**
   - **Confirmed root cause:** `ensure_userdata_sparse_size()` (`host/app/instance_manager.cpp:708`) allocates binary GiB (`64 GiB = 68.72 GB`, `128 GiB = 137.44 GB`). Android's `FileUtils.roundStorageSize()` rounds up to the next decimal power-of-2 bucket (`64 GiB -> 128 GB`, `128 GiB -> 256 GB`) and attributes the entire difference (`64 GB` / `125 GB`, ~50%) to OS system usage.
5. **Dynamic host-aware CPU / RAM / ROM limits:**
   - Hardware preset options need clean, safe host-aware ceilings:
     - **RAM:** `1, 2, 4, 6, 8, 12 GB` (plus Custom), max selectable strictly `< available/total host RAM`.
     - **ROM:** `64, 128, 256 GB` (NTFS sparse grow-only — consumes zero SSD space upfront).
     - **CPU:** `1..8` cores, max selectable `<= host_logical_cpus / 2`.
6. **Native YouTube app `"Video unavailable"` & WhatsApp `"custom rom"` / `"keeps stopping"` crashes:**
   - Cromite plays YouTube videos cleanly, proving audio and basic browser media work, but the native YouTube app still fails to start videos/Shorts, and WhatsApp intermittently flags `"custom rom"` or crashes (`keeps stopping`) in addition to suffering blank text on non-default GPUs.
   - Notably, `manifest_qiv.xml` currently declares no `android.hardware.drm` (Clearkey DRM AIDL HAL), and the `userdebug` build exposes `ro.build.tags=test-keys` — both require live `logcat`-verified diagnosis and clean `SELinux Enforcing` fixes.
7. **GPU-aware Graphics Rendering Modes + 2 High-severity GitHub Code Scanning (CodeQL) alerts:**
   - `Auto` rendering mode currently checks only host RAM (`<= 8 GB`), ignoring DXGI GPU vendor/architecture/driver generation, and there is no `Software (WARP / CPU)` fallback mode for GPU-less VMs/RDP/CI.
   - GitHub Code Scanning reports two High alerts on `main`:
     - **Alert #21** (`cpp/integer-multiplication-cast-to-long`) at `host/tests/test_android_hal_logic.cpp:674` (and adjacent arithmetic on lines `679–685, 697`).
     - **Alert #20** (`cpp/user-controlled-bypass`) at `host/tests/test_phase6b_reliability.cpp:591` (unvalidated `getaddrinfo` result flowing into an ADB shell command).

---

## 2. Goals, Non-Goals & Anti-Goals

### Goals
- **100% Visible Text on Every GPU Preset:** Fix guest `libGLESv2_qiv.so` so Skia Ganesh server-IBO + client-per-vertex draws render crisp, intact text across **all 15 GPU presets** (`Qualcomm`, `ARM`, `Samsung`, `Huawei`, `Native QivPlayer`, and `Custom`) with zero host readbacks.
- **4-Tier Primary Virtual GPUs + Expanded Verified Device Catalog:**
  - Highlight the 4 primary tiers (`Low: Adreno 540`, `Medium: Adreno 640`, `High: Adreno 740`, `Ultra: Adreno 840`) alongside `Default (Native QivPlayer)` and group the remaining 10 presets (`Adreno 830`, `750`, `650`, `618`, `530`, `Immortalis-G720`, `Mali-G715`, `Mali-G615 MC2`, `Xclipse 530`, `Maleoon 910 [Advanced]`) cleanly underneath.
  - Add 12 verified, manufacturer-accurate representative phones (3 per tier) while retaining all 14 existing presets (26 total presets) and all existing device-to-GPU mappings and saved `instance.json` compatibility.
  - Maintain strict OpenGL ES & Vulkan identity parity, independence between GPU identity / rendering backend / CPU-RAM-ROM, zero unsupported extension advertisement, and clean readiness for future Android 11/12 guests.
- **Auto-Synced, Editable Device Name:** Selecting a device model automatically sets the instance's editable Device Name (`display_name` + Android `Settings.Global.device_name` with decoded spaces), while preserving free user editing.
- **Realistic Storage Reporting (`64 / 128 / 256 GB`):** Size sparse `userdata.ext4.img` in decimal GB minus OS allowance (`56 / 120 / 248 GB` 4 MiB-aligned) so Android reports exact `64 / 128 / 256 GB` total capacity and realistic `~8–11 GB` OS footprint, with non-destructive grow-only upgrade for existing Phase 6E images.
- **Dynamic Host-Aware CPU / RAM / ROM Controls:** Enforce `CPU in [1..min(8, max(1, logical_cpus/2))]`, `RAM options {1, 2, 4, 6, 8, 12} GB` strictly `< host RAM` (with safe headroom), and `ROM options {64, 128, 256} GB`.
- **GPU-Aware Rendering Modes (`Auto`, `Vulkan`, `ANGLE D3D11`, `Software (WARP)`):** Classify DXGI adapters by vendor/generation/driver to choose `Vulkan` vs `ANGLE D3D11` vs `Software (WARP)` automatically in `Auto` mode, and support explicit `Software (WARP / CPU)` mode.
- **Live-Verified Native YouTube Playback & WhatsApp Stability (`Approach 6F-A`):** Diagnose real guest `logcat` for both native YouTube playback (`MediaCodec`/`Surface`/`DRM`/`Audio`) and WhatsApp crashes, fix every confirmed runtime cause under `SELinux Enforcing`, and harden `ro.build.tags=release-keys` + clean runtime props without breaking automated ADB testing.
- **Zero GitHub Code Scanning Alerts:** Fix CodeQL Alerts #20 and #21 cleanly with unit test coverage.

### Non-Goals
- GPU-specific microarchitecture emulation, shader dialect translation per mobile GPU, or advertising fake GLES/Vulkan extensions not backed by QivPlayer's pipeline.
- Play Integrity `STRONG_INTEGRITY` hardware keybox attestation, Magisk/Zygisk/root-hiding hooks, or shipping proprietary Widevine L1/L3 blobs in Git.
- Independent OS multi-window Device Manager / Settings or MuMu-style App Tabs (covered in companion **Phase 6G** spec).
- Shrinking an existing `userdata.ext4.img` (strictly grow-only).

### Anti-Goals
- Never break existing saved `instance.json` files or wipe/shrink existing user `userdata.ext4.img` (preserve installed Play Store apps and Gmail login).
- Never force-override user-chosen RAM, Storage, CPU, or GPU when selecting a Device Model (GPU and RAM/ROM recommendations remain optional 1-click buttons; only Device Name auto-syncs and stays editable).
- Never weaken `androidboot.selinux=enforcing` or introduce `permissive` domains or `su` hacks.
- Never advertise unsupported OpenGL ES or Vulkan extensions/versions for any GPU tier.
- Never regress hard invariants (`< 20 MiB` pre-D3D11 WS, `<= 110 MiB` D3D11+ImGui WS, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `< 9 GiB` slab-pin hard block, `127.0.0.1` loopback ADB + `ro.adb.secure=1`, pristine `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`).

---

## 3. Constraints & Hard Invariants

- **Build & CI:** Windows PowerShell 5.1 (`.\tools\build.ps1`, `.\tools\ci-check.ps1`); `0` `/W4 /WX` warnings (`relwithdebinfo` + `asan`); `0` `clang-tidy` warnings; `0` GitHub CodeQL alerts; Linux CI 5/5 PASS; SPDX header on line 1 of every new source file; LF line endings on all guest/shell scripts.
- **Android 16 + Future Android 11/12 Readiness:** All GPU identity properties (`ro.vendor.qiv_gpu_{vendor,renderer}` with `ro.boot.qiv_gpu_*` fallback) and GL/Vulkan ICD logic must avoid Android-16-only private APIs, relying solely on NDK/NDK-stable `__system_property_get`, standard EGL/GLES 3.0, and standard Vulkan ICD entry points so future Android 11/12 images reuse the same guest HALs unchanged.
- **No Proprietary Binaries in Git:** Any AOSP Clearkey DRM HAL comes strictly from upstream AOSP (`android.hardware.drm-service.clearkey`); never commit Google/Widevine/WhatsApp/YouTube APKs or blobs.

---

## 4. Approaches Considered

| Approach | Description | Trade-offs | Decision |
|---|---|---|---|
| **Approach 6F-A: Clean Engine Fix + `release-keys` Hardening + Live `logcat` Media/App Diagnosis (Selected)** | Fix guest IBO shadow cache in `libGLESv2_qiv.so`; expand GPU/device catalog to 4 tiers + 15 GPUs + 26 devices; switch sparse sizing to decimal GB minus OS allowance; add GPU-vendor/generation DXGI classifier + WARP software mode; harden `ro.build.tags=release-keys` + clean runtime props under `SELinux Enforcing`; live-diagnose and fix YouTube (`MediaCodec`/Clearkey DRM/`Surface`) and WhatsApp crashes in `logcat`; fix CodeQL #20 & #21. | Preserves `ro.adb.secure=1` + `SELinux Enforcing` + all automated ADB hardware gates; zero root/spoofing fragility; fixes all 7 user-reported defects at their real root causes. | **Selected by User** |
| **Approach 6F-B: Switch AOSP Build Variant to `user` + Full Play Integrity / Attestation Fork** | Switch `lunch` from `userdebug` to `user` and add external attestation/prop-spoofing hooks. | Breaks automated ADB shell diagnostics/gates, complicates debugging, violates zero-spoofing stability principle, and risks Play Services regressions. | Rejected |

---

## 5. Technical Architecture

### 5.1 Guest Skia Blank-Text Fix (`guest/android/hardware/qiv/gl/gles2_android.cpp`)

- **Root Cause:** Skia Ganesh sets `fPreferClientSideDynamicBuffers = true` whenever `GL_VENDOR` matches `Qualcomm`, `ARM`, or `Imagination`, issuing `glDrawElements` / `glDrawElementsInstanced` with a **bound server-side `GL_ELEMENT_ARRAY_BUFFER`** (`client_ibo == false`) and **client-side per-vertex pointers** (`client_per_vertex == true`). Currently lines `828-830` and `927-929` early-return, discarding every glyph quad.
- **Design (Zero Host Readback, Bounded Guest IBO Shadow Cache):**
  - Extend `GlContextState` (`guest/android/hardware/qiv/gl/gles2_android.cpp:95`) with `std::unordered_map<GLuint, std::vector<uint8_t>> ibo_shadow_cache;` (keyed by buffer object ID).
  - Define a hard per-buffer cap `kMaxShadowedIboBytes = 4u * 1024u * 1024u` (4 MiB) and a per-context total cap `kMaxContextIboShadowBytes = 16u * 1024u * 1024u` (16 MiB) so pathological apps cannot bloat guest RAM.
  - **Cache population & coherence:**
    - `glBufferData(target, size, data, usage)`: whenever `target == GL_ELEMENT_ARRAY_BUFFER` (or the buffer ID already exists in `ibo_shadow_cache` even if updated while bound to another target like `GL_ARRAY_BUFFER`/`GL_COPY_WRITE_BUFFER`):
      - If `size <= kMaxShadowedIboBytes` and context budget permits: resize shadow vector to `size`; if `data != nullptr`, `memcpy` into shadow; if `data == nullptr`, zero-fill.
      - Otherwise erase the buffer ID from `ibo_shadow_cache` (so stale bytes are never read).
    - `glBufferSubData(target, offset, size, data)`: if the bound buffer ID is in `ibo_shadow_cache`, validate `offset + size <= shadow.size()` and `memcpy` updated slice into shadow.
    - `glCopyBufferSubData(readTarget, writeTarget, readOffset, writeOffset, size)`: if `write_id` is shadowed and `read_id` is shadowed, copy bytes; if `write_id` is shadowed but `read_id` is not, invalidate (erase) `write_id` from cache so stale indices are never used.
    - `glUnmapBuffer(target)` / `glFlushMappedBufferRange(target, offset, length)`: if the mapped buffer ID is in `ibo_shadow_cache` and was mapped with `GL_MAP_WRITE_BIT`, mirror written bytes into `ibo_shadow_cache` before unmapping.
    - `glDeleteBuffers(n, buffers)`: erase deleted IDs from `ibo_shadow_cache` (and reclaim context byte counter).
    - Also track a pure C++ helper class `IboShadowCache` in a shared header (e.g., `guest/libs/qiv_gfx/ibo_shadow_cache.hpp`, included by both `gles2_android.cpp` and host unit tests) so index parsing (`GL_UNSIGNED_BYTE` / `GL_UNSIGNED_SHORT` / `GL_UNSIGNED_INT`), byte-offset bounds validation, `max_vertex` scanning, and budget eviction are 100% unit-tested in host CTest (`test_android_hal_logic.cpp`)!
  - **Draw path in `glDrawElements` & `glDrawElementsInstanced`:**
    - When `!client_ibo && client_per_vertex`:
      - Look up `bound_ibo = st_ref.bound_element_array_buffer()` in `ibo_shadow_cache`.
      - Compute `byte_offset = reinterpret_cast<uintptr_t>(idx)` and `elem_sz = index_type_bytes(t)`.
      - Scan `[byte_offset, byte_offset + c * elem_sz)` in the shadowed buffer (checking overflow & bounds against `shadow.size()`) to compute exact `max_vertex` (capped `< 0x0FFFFFFFu`).
      - Stage client-side per-vertex attributes `[0 .. max_vertex]` into temporary VBOs identically to the `client_ibo` path, keep the server-side `bound_ibo` bound, issue `enc->glDrawElementsOffset(..., byte_offset)` (or `glDrawElementsInstancedOffset`), then restore `saved_vbo` and delete temporary VBOs.
      - If `bound_ibo` is not shadowed (e.g., exceeded 4 MiB cap), fail safely without crashing (log once).
  - **Builder Call:** Also wire `glDrawRangeElements` (`gles2_android.cpp:982`) — it already delegates to `glDrawElements` when `client_vbo` is true, so it gets the fix automatically; additionally handle `glDrawElementsInstanced` per-vertex + per-instance mixed attributes cleanly (`vcount = max_vertex + 1` for `divisor == 0`, `inst` for `divisor > 0`).

### 5.2 4-Tier Virtual GPU Catalog & Verified OEM Device Presets (`host/app/device_presets.{hpp,cpp}`)

- **GPU Metadata & Grouping (`GpuModelPreset`):**
  - Extend `GpuModelPreset` with:
    - `GpuPresetTier tier` (`Default`, `Low`, `Medium`, `High`, `Ultra`, `Additional`, `Advanced`)
    - `const char* chipset` (e.g., `"Snapdragon 835"`, `"Snapdragon 855/855+"`, `"Snapdragon 8 Gen 2"`, `"Snapdragon 8 Elite Gen 5"`)
    - `const char* generation` (e.g., `"2017"`, `"2019"`, `"2022–2023"`, `"2025–2026"`)
    - `bool is_primary_tier` (`true` for the 4 primary tiers)
    - `bool is_advanced` (`true` for `maleoon_910`)
  - **Complete 15-Preset GPU Table (100% backward-compatible with all 10 existing preset IDs):**

| Group | Preset ID | Display Name | `GL_VENDOR` | `GL_RENDERER` / Vulkan `deviceName` | Vulkan `vendorID` | Status |
|---|---|---|---|---|---|---|
| **Default** | `default` | `Default (Native QivPlayer)` | *(empty — native)* | *(empty — native)* | `0` (native) | Retained |
| **Tier: Low (Legacy)** | `adreno_540` | `Low — Adreno (TM) 540` | `Qualcomm` | `Adreno (TM) 540` | `0x5143` | **NEW** |
| **Tier: Medium (Balanced)** | `adreno_640` | `Medium — Adreno (TM) 640` | `Qualcomm` | `Adreno (TM) 640` | `0x5143` | Retained (Promoted to Primary Tier) |
| **Tier: High (Performance)** | `adreno_740` | `High — Adreno (TM) 740` | `Qualcomm` | `Adreno (TM) 740` | `0x5143` | Retained (Promoted to Primary Tier) |
| **Tier: Ultra (Flagship)** | `adreno_840` | `Ultra — Adreno (TM) 840` | `Qualcomm` | `Adreno (TM) 840` | `0x5143` | **NEW** |
| **Additional** | `adreno_830` | `Qualcomm Adreno (TM) 830` | `Qualcomm` | `Adreno (TM) 830` | `0x5143` | Retained |
| **Additional** | `adreno_750` | `Qualcomm Adreno (TM) 750` | `Qualcomm` | `Adreno (TM) 750` | `0x5143` | Retained |
| **Additional** | `adreno_650` | `Qualcomm Adreno (TM) 650` | `Qualcomm` | `Adreno (TM) 650` | `0x5143` | **NEW** |
| **Additional** | `adreno_618` | `Qualcomm Adreno (TM) 618` | `Qualcomm` | `Adreno (TM) 618` | `0x5143` | **NEW** |
| **Additional** | `adreno_530` | `Qualcomm Adreno (TM) 530` | `Qualcomm` | `Adreno (TM) 530` | `0x5143` | Retained |
| **Additional** | `immortalis_g720` | `ARM Immortalis-G720` | `ARM` | `Immortalis-G720` | `0x13B5` | Retained |
| **Additional** | `mali_g715` | `ARM Mali-G715` | `ARM` | `Mali-G715` | `0x13B5` | Retained |
| **Additional** | `mali_g615_mc2` | `ARM Mali-G615 MC2` | `ARM` | `Mali-G615 MC2` | `0x13B5` | **NEW** |
| **Additional** | `xclipse_530` | `Samsung Xclipse 530` | `Samsung` | `Samsung Xclipse 530` | `0x144D` | Retained |
| **Advanced** | `maleoon_910` | `Advanced — Huawei Maleoon 910` | `Huawei` | `Maleoon 910` | `0x19E5` | Retained (Advanced) |

- **12 New Verified OEM Representative Phones (3 per Primary Tier) + All 14 Existing Retained (26 Total):**
  - Every new device carries a short friendly `marketing_name` (used to auto-sync the editable Device Name, e.g., `"Galaxy S23 Ultra"`) alongside full `display_name` (for the dropdown, e.g., `"Samsung Galaxy S23 Ultra (SM-S918B)"`):

| Tier & Default GPU | Preset ID | Marketing Name (Auto Device Name) | `brand` | `manufacturer` | `model` | `device_code` |
|---|---|---|---|---|---|---|
| **Low (`adreno_540`)** | `samsung_s8` | `Galaxy S8` | `samsung` | `samsung` | `SM-G950U` | `dreamqltesq` |
| **Low (`adreno_540`)** | `pixel_2` | `Pixel 2` | `google` | `Google` | `Pixel 2` | `walleye` |
| **Low (`adreno_540`)** | `oneplus_5t` | `OnePlus 5T` | `OnePlus` | `OnePlus` | `ONEPLUS A5010` | `OnePlus5T` |
| **Medium (`adreno_640`)** | `samsung_s10` | `Galaxy S10` | `samsung` | `samsung` | `SM-G973U` | `beyond1q` |
| **Medium (`adreno_640`)** | `pixel_4` | `Pixel 4` | `google` | `Google` | `Pixel 4` | `flame` |
| **Medium (`adreno_640`)** | `oneplus_7t` | `OnePlus 7T` | `OnePlus` | `OnePlus` | `HD1905` | `OnePlus7T` |
| **High (`adreno_740`)** | `samsung_s23_ultra` | `Galaxy S23 Ultra` | `samsung` | `samsung` | `SM-S918B` | `dm3q` |
| **High (`adreno_740`)** | `oneplus_11` | `OnePlus 11` | `OnePlus` | `OnePlus` | `CPH2449` | `OP594DL1` |
| **High (`adreno_740`)** | `xiaomi_13` | `Xiaomi 13` | `Xiaomi` | `Xiaomi` | `2211133G` | `fuxi` |
| **Ultra (`adreno_840`)** | `samsung_s26_ultra` | `Galaxy S26 Ultra` | `samsung` | `samsung` | `SM-S948B` | `m3q` |
| **Ultra (`adreno_840`)** | `oneplus_15` | `OnePlus 15` | `OnePlus` | `OnePlus` | `CPH2747` | `OP60FFL1` |
| **Ultra (`adreno_840`)** | `xiaomi_17` | `Xiaomi 17` | `Xiaomi` | `Xiaomi` | `25113PN0EG` | `pudding` |

- **Strict Identity Rules:**
  - OpenGL ES (`libGLESv2_qiv.so`) returns `GL_VENDOR = gpu_vendor` and `GL_RENDERER = gpu_renderer` verbatim from `ro.vendor.qiv_gpu_{vendor,renderer}` (fallback `ro.boot.qiv_gpu_*`) while keeping `GL_VERSION` (`OpenGL ES 3.0`) and `kCuratedExtensions` strictly bound to capabilities QivPlayer actually implements.
  - Vulkan (`vulkan.qiv.so`) sets `VkPhysicalDeviceProperties::deviceName = gpu_renderer` and `vendorID = infer_vulkan_vendor_id(gpu_vendor, gpu_renderer, caps.vendor_id)` while keeping `kInstanceExtensions`, `kDeviceExtensions`, `apiVersion`, and `VkPhysicalDeviceFeatures` strictly bound to what `vulkan.qiv.so` actually implements.
  - **Independence:** Changing GPU preset NEVER changes rendering backend (`auto`/`vulkan`/`angle`/`software`), CPU cores, RAM, or ROM. Changing Device Model preset NEVER forces GPU, CPU, RAM, or ROM (optional 1-click recommendation chips remain strictly opt-in).
  - **Existing `recommended_tiers` on all 26 presets:** Update recommended ROM suggestions to use the new `64 / 128 / 256 GB` tiers (clamped safely against host RAM/CPU limits when clicked).

### 5.3 Auto-Synced Editable Device Name (`host/shell/imgui_overlay.cpp`, `host/app/instance_manager.cpp`, `qiv_boot_complete.sh`)

- Add `const char* marketing_name` to `DeviceModelPreset` (e.g., `"QivPlayer"`, `"Galaxy S25 Ultra"`, `"Galaxy S23 Ultra"`, `"Pixel 9 Pro XL"`, etc.).
- When the user picks a Device Model preset in `apply_device_model_preset_to_draft(draft, preset_id)`:
  - Automatically update `draft.display_name` to `preset->marketing_name` (and mark `draft.dirty = true`), **while keeping the Device Name text box directly editable** in Settings so the user can still type any custom name before saving.
- **Preserve friendly spaces in Android `Settings.Global.device_name`:**
  - Keep `net.hostname` strictly DNS-safe (`[A-Za-z0-9-]`, hyphenated via `sanitize_device_name_from_display()`).
  - Pass `androidboot.qiv_device_name` encoded via `encode_boot_prop_value(cfg.name, 32u)` (which encodes spaces as `~`), and in `guest/android/device/qiv/qivplayer/qiv_boot_complete.sh` decode `~` back to spaces (`tr '~' ' '`) when writing `/system/bin/cmd settings put global device_name "$PRETTY_NAME"`, while `init.qivplayer.system_ext.rc` continues setting `net.hostname` from a hyphen-safe token (`ro.boot.qiv_hostname` or `tr '~' '-'`).
  - Result: Selecting `"Samsung Galaxy S23 Ultra (SM-S918B)"` automatically shows **"Galaxy S23 Ultra"** in `About phone -> Device name`, in the window title bar, and in the editable Device Name field — and editing it to `"My Gaming Phone"` shows **"My Gaming Phone"** in Android!

### 5.4 Decimal-GB Sparse Storage Sizing (Fixing the 50% "Android Baklava" Bug)

- **Root Cause Math:** Android's `FileUtils.roundStorageSize(totalBytes)` rounds `/data` up to the smallest `2^k * 1000^m` value `>= totalBytes`:
  - `64 GiB = 68,719,476,736 > 64,000,000,000` -> rounded up to **`128 GB`**, blaming `64 GB (50%)` on OS!
  - `128 GiB = 137,438,953,472 > 128,000,000,000` -> rounded up to **`256 GB`**, blaming `125 GB (49%)` on OS!
- **New Pure Helper (`host/app/instance_manager.{hpp,cpp}`):**
  - `uint64_t compute_userdata_logical_bytes(uint32_t target_gb) noexcept` (aligned down to 4 MiB = `4,194,304` bytes):
    - `target_gb == 64` -> `(64 - 8) * 10^9 = 56,000,000,000` -> aligned `55,998,152,704` bytes -> Android rounds to **`64 GB`**, System shows **`~9–10 GB`**, Free **`~54 GB`**.
    - `target_gb == 128` -> `(128 - 8) * 10^9 = 120,000,000,000` -> aligned `119,997,235,200` bytes -> Android rounds to **`128 GB`**, System shows **`~10–11 GB`**, Free **`~117 GB`**.
    - `target_gb == 256` -> `(256 - 8) * 10^9 = 248,000,000,000` -> aligned `247,996,579,840` bytes -> Android rounds to **`256 GB`**, System shows **`~11–12 GB`**, Free **`~244 GB`**.
    - Backward-compatible legacy/custom sizes (`4..256 GB`):
      - `target_gb >= 32`: `(target_gb - 8) * 1,000,000,000` aligned down to 4 MiB.
      - `target_gb >= 16`: `(target_gb - 4) * 1,000,000,000` aligned down to 4 MiB.
      - `target_gb >= 4`: `max(2 GiB, (target_gb - 2) * 1,000,000,000)` aligned down to 4 MiB.
  - `uint32_t min_storage_tier_gb_for_logical_bytes(uint64_t logical_bytes) noexcept`:
    - Returns the smallest `gb` in `[4..256]` such that `compute_userdata_logical_bytes(gb) >= logical_bytes` (so grow-only enforcement in Settings and `SaveSettings` stays 100% consistent with decimal sizing).
  - **Existing Phase 6E Image Upgrade:** Never shrinks or wipes existing `userdata.ext4.img`. An existing `64 GiB` (`68.72 GB`) image naturally has `min_storage_tier_gb = 77` (next ROM preset button `128 GB`), and expanding to `128 GB` (`119.997 GB`, 0 extra SSD bytes written!) immediately fixes Android's storage pie chart from `50% OS` to `~8% OS` while preserving all apps and Gmail login!
  - Default storage for new instances: `64 GB` (sparse NTFS — allocates only ~200–400 MiB on SSD initially).

### 5.5 Dynamic Host-Aware CPU / RAM / ROM Presets (`host/shell/telemetry.{hpp,cpp}`, `host/shell/imgui_overlay.{hpp,cpp}`, `host/app/instance_manager.cpp`)

- **Host Capability Ceiling Helpers (Pure C++, Unit-Tested):**
  - `struct HostResourceLimits`:
    - `uint32_t max_selectable_vcpus`: `std::clamp(logical_cpus / 2u, 1u, 8u)` (User requirement: CPU options `1..8`, strictly `<= total_logical_cpus / 2`).
    - `uint32_t max_selectable_ram_mb`: highest safe guest RAM strictly `< host_ram_mb` (specifically `<= host_ram_mb - max(2048 MB, host_ram_mb / 6)` clamped to `[1024, 12288]`, and strictly `< host_ram_mb` even on 4 GB hosts).
  - **UI & Preset Options:**
    - **CPU Cores:** `1, 2, 3, 4, 5, 6, 7, 8` (options `> max_selectable_vcpus` disabled with tooltip `"Requires >= N logical host CPUs (max total/2)"`).
    - **RAM Options:** `1 GB, 2 GB, 4 GB, 6 GB, 8 GB, 12 GB` (+ Custom slider clamped to `[1024, max_selectable_ram_mb]`); presets exceeding `max_selectable_ram_mb` are disabled with tooltip showing host RAM limit.
    - **ROM Options:** `64 GB, 128 GB, 256 GB` (sparse grow-only; options `< card.min_storage_gb` disabled with `"Grow-only"` tooltip; live NTFS actual SSD usage badge e.g. `"64 GB virtual · 1.2 GB on SSD"`).
    - **Performance Presets (`performance_presets()`):** Updated to use the new `1/2/4/6/8/12 GB` RAM, `64/128/256 GB` ROM, and `1..8` CPU grid, clamping any applied preset safely to `HostResourceLimits` and `min_storage_gb`.
    - **Enforcement in `SaveSettings` & `build_android_launch_plan`:** Clamp saved values from UI to `HostResourceLimits` (while still honoring explicit CLI `--vcpus` / `--ram-mb` flags for power users & automated test gates).

### 5.6 GPU-Aware Graphics Rendering Modes & Software (WARP) Fallback (`host/shell/d3d11_swapchain.{hpp,cpp}`, `host/gfx/vulkan_backend.{hpp,cpp}`, `host/app/main.cpp`)

- **4 Selectable Rendering Modes (`GfxBackendChoice`):**
  1. `Auto (Recommended)` (`"auto"`) — automatic DXGI GPU classification + Vulkan interop probe.
  2. `Native Vulkan 1.3` (`"vulkan"`) — best performance on modern GPUs; falls back gracefully to ANGLE D3D11 with toast/log if Vulkan interop fails.
  3. `ANGLE D3D11 (DirectX 11)` (`"angle"`) — maximum compatibility for older iGPUs (`Intel UHD 620/630`, `AMD Vega 8 / Ryzen 2000–3000`, older Windows 10 drivers).
  4. `Software (WARP / CPU)` (`"software"`) — forces `D3D_DRIVER_TYPE_WARP` in `D3D11SwapChain::create()`, running ANGLE D3D11 on Microsoft WARP so QivPlayer runs cleanly on GPU-less VMs, RDP sessions, broken GPU drivers, and CI machines.
- **GPU-Aware `Auto` Classifier (`classify_dxgi_adapter_for_auto(const AdapterInfo&)` — pure C++, unit-tested):**
  - Inspects `vendor_id`, `device_id`, `description`, `dedicated_vram_bytes`, and `is_software_adapter`:
    - **Software / No Hardware Adapter** (`vendor_id == 0x1414` Microsoft Basic Render Driver or `DXGI_ADAPTER_FLAG_SOFTWARE`): recommend **`Software (WARP)`** (skip Vulkan probe).
    - **NVIDIA (`0x10DE`):** GTX 10-series / RTX 20/30/40/50 / Quadro RTX (`dedicated_vram >= 2 GiB`, excluding legacy pre-Pascal GTX 4xx–9xx/GT 7xx if identified by name): recommend **`Native Vulkan 1.3`** (subject to runtime Vulkan interop probe passing). Legacy NVIDIA -> **`ANGLE D3D11`**.
    - **AMD (`0x1002`):** Modern discrete RX 5000 / 6000 / 7000 / 9000+ (`dedicated_vram >= 3 GiB`) and 2021+ RDNA2/RDNA3 APUs (`Radeon 660M/680M/740M/760M/780M/880M/890M`, `Ryzen 6000/7000/8000/AI`): recommend **`Native Vulkan 1.3`**. Pre-2021 APUs (`Vega 3/6/8/10/11`, `RX 4xx/5xx` Polaris, generic `Radeon(TM) Graphics` with `< 2 GiB` dedicated VRAM): recommend **`ANGLE D3D11`**.
    - **Intel (`0x8086`):** Modern `Arc` dGPU/iGPU and 2021+ `Iris Xe` (11th-gen Tiger Lake+): recommend **`Native Vulkan 1.3`**. Pre-2021 iGPUs (`HD Graphics`, `UHD Graphics 610/620/630`, `Iris Plus` pre-Xe): recommend **`ANGLE D3D11`**.
    - **Low-RAM Host Guard (`host_ram <= 8 GiB`):** Still prefers **`ANGLE D3D11`** in `Auto` mode to conserve host memory unless user explicitly selects `Native Vulkan 1.3`.
  - Display a subtle 1-line recommendation hint under the Rendering Mode dropdown in Settings showing the detected GPU and what `Auto` resolves to (e.g., `"Detected: NVIDIA GeForce RTX 4060 -> Auto selects Native Vulkan 1.3"`).

### 5.7 Native YouTube Playback & WhatsApp Stability (`Approach 6F-A`)

- **Step 1 — Completed Live Guest Diagnosis (Confirmed Root Causes):**
  - Live `logcat` & offline disk inspection on a non-destructive sparse clone of `default` (leaving `%LOCALAPPDATA%\QivPlayer\instances\default` untouched) confirmed **both** root causes directly:
    1. **YouTube `"There was a problem while playing"` (`canH264Main.0`, `progressive.fmt.noneavailable`, `NuPlayerDecoder: Failed to create audio/vorbis decoder`, empty `MediaCodecList`):** `getprop media.c2.hal.selection` was unset, causing AOSP 16's `HalSelection.cpp:57` to default to `"hidl"` (`hwservicemanager`, removed on Android 16) even though `mediaswcodec` was running and serving AIDL `android.hardware.media.c2.IComponentStore/software`. Setting `media.c2.hal.selection=aidl` in `PRODUCT_VENDOR_PROPERTIES` (matching Cuttlefish) immediately exposes all `c2.android.*` audio & video decoders (`avc`, `vp9`, `av1`, `hevc`, `aac`, `opus`, `vorbis`)!
    2. **WhatsApp `"keeps stopping"` / `"broken installation trying to repair"`:** `/data/data/com.whatsapp/files/decompressed/libs.spo/libwa_log.so` was a `15000`-byte all-zero file (`MinElf$ElfError: magic is 0x0`) caused by ext4 delayed allocation (`delalloc`) committing inode size metadata ahead of data blocks on abrupt VM window close (`WM_CLOSE` -> immediate `vm->request_stop()`). Mounting `/data` with `nodelalloc,barrier=1` in `fstab.qivplayer` prevents zero-filled files on abrupt close; clearing the previously corrupted `libs.spo` immediately let WhatsApp launch cleanly!
- **Confirmed Fixes to Ship:**
  1. **AIDL Codec2 Selection & AOSP Clearkey DRM AIDL HAL (`qivplayer_x86_64.mk`, `android.hardware.drm-service.clearkey`):**
     - Set `media.c2.hal.selection=aidl` in `PRODUCT_VENDOR_PROPERTIES` so `Codec2Client::CacheServiceNames()` enumerates `android.hardware.media.c2.IComponentStore/software` via AIDL and registers all `c2.android.*` codecs.
     - Add AOSP's open-source `android.hardware.drm-service.clearkey` + VINTF fragment + clean least-privilege `SELinux Enforcing` rules (`0` AVCs) so `MediaDrm` / `IDrmFactory` queries succeed cleanly.
  2. **Ext4 `nodelalloc,barrier=1` Data Durability & Codec2 `Surface` Verification (`fstab.qivplayer`, `gralloc/`, `gl/`):**
     - Add `nodelalloc,barrier=1` to `/data` in `guest/android/device/qiv/qivplayer/fstab.qivplayer` to eliminate zero-filled unpacked app libraries (`libwa_log.so` etc.) on abrupt shutdown.
     - Audit and live-verify `MediaCodec.configure(format, surface, ...)` -> `SurfaceTexture` -> `glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES)` (`C2SoftAvcDec`, `C2SoftVp9Dec`, `C2SoftAv1Dec`) and `AudioTrack` (`44.1 / 48 kHz`) on the rebuilt image, patching any `IMPLEMENTATION_DEFINED` / YUV / `EGLImage` issue observed once `MediaCodecList` is active.
  3. **WhatsApp `"custom rom"` Warning, `su` Removal, Seamless Local ADB Key & Crash Hardening (`Approach 6F-A`):**
     - **Blank/broken UI repair screen:** Root-caused by the Skia blank-text bug (Section 5.1) — fixed automatically across all GPU presets.
     - **`ro.build.tags=release-keys` & removing `/system/bin/su` + `/system/xbin/su`:**
       - Strip `su` from the AOSP 16 system image (`qivplayer_x86_64.mk` / post-install exclude) so neither `/system/bin/su` nor `/system/xbin/su` exists for apps like WhatsApp to detect.
       - Patch `guest/android/patches/init/apply_init_patch.sh` so `ro.build.tags=release-keys` and `ro.{system,vendor,product,system_ext}.build.tags=release-keys` (and rewrite the `:userdebug/test-keys` suffix of `ro.build.fingerprint` to `:user/release-keys` while preserving Option A's genuine `QivPlayer/qivplayer_x86_64/qivplayer:` prefix).
       - Keep `ro.debuggable=1` so `adb root` cleanly replaces `su 0` across all 6 existing automated hardware CTest suites (`test_phase4_aosp_boot.cpp`, `test_phase5_gaming_stack.cpp`, `test_phase6a_consumer_android.cpp`, `test_phase6b_reliability.cpp`, `test_phase6d_soak.cpp`, `test_phase6e_consumer_polish.cpp`) without weakening `SELinux Enforcing` or exposing `su` to Android apps.
     - **Sanctioned Host-to-Guest Local ADB Public-Key Provisioning (`ro.adb.secure=1` preserved):**
       - When launching an Android instance bound to `127.0.0.1:<adb_port>`, the host (`host/vmm/linux_boot_loader.cpp` + `host/vmm/vm.cpp`) reads the current Windows user's own public key (`%USERPROFILE%\.android\adbkey.pub`), validates it strictly (`^[A-Za-z0-9+/=]{128,1536}( [A-Za-z0-9._@-]{1,64})?$`), and appends a tiny (~1 KiB) in-memory uncompressed `newc` CPIO archive containing `/qiv_host_adb_key` onto the loaded initramfs buffer in guest RAM (zero disk mutation of staged `android-ramdisk.cpio.gz` or `userdata.ext4.img`, zero Linux kernel rebuild, zero `/proc/cmdline` bloat).
       - Because Android 16's System-as-Root `first_stage_init` frees the original ramdisk across `SwitchRoot("/system")` while preserving `/second_stage_resources` (`tmpfs`), `guest/android/patches/init/apply_init_patch.sh` copies `/qiv_host_adb_key` into `/second_stage_resources/qiv_host_adb_key` during first-stage init, and a dedicated least-privilege `on post-fs-data` action merges that single-line RSA public key into `/data/misc/adb/adb_keys` (`0640 system shell`, `u:object_r:adb_keys_file:s0`) and unlinks `/second_stage_resources/qiv_host_adb_key` before `adbd` accepts connections.
       - Upstream AOSP `adbd` honors `/data/misc/adb/adb_keys` under `ro.adb.secure=1` across Android 11, 12, and 16 (while continuing to reject every unauthorized/foreign RSA key), enabling all 6 automated HW test suites (no `su 0` serial hack needed!) plus host `Install APK` / `Disk Cleanup` out of the box with zero `"Allow USB debugging?"` popup!
     - **WhatsApp `"keeps stopping"` crash:** Inspect exact stack trace in `logcat` (e.g., Berberis ARM64 translation, `Camera` / telephony graceful null handling, `WebView`/`SQLite`/keystore/notification channel, or `GL_OES_EGL_image_external` / Skia call) and fix the exact root cause under `SELinux Enforcing`.
  4. **Explicit Scope Boundary for Widevine L3 & Play Integrity (Approved by User):**
     - Fix all clean-room AOSP codec, `SurfaceTexture`, Gralloc5, audio, and Clearkey DRM issues first.
     - **Conditional Widevine L3 via existing user-consented Play Store Installer:** ONLY if live `logcat` proves native YouTube playback specifically requires **Widevine L3** (`com.widevine.alpha`), extend our existing user-consented Play Store overlay installer (`host/app/gms_installer.{hpp,cpp}` + `guest/gms_packer/gms_packer_init.sh` + `init.qivplayer.system_ext.rc` + least-privilege `hal_drm_widevine` SELinux rules) to also extract Google's official Widevine L3 HAL from the same official Android Emulator Play Store SDK image (zero proprietary binaries committed to Git).
     - Stop strictly before Play Integrity / DroidGuard attestation spoofing; if an app still hits a server-side Play Integrity gate after clean AOSP + `release-keys` + `su` removal, document that verified boundary explicitly without adding spoofing hacks.

### 5.8 GitHub Code Scanning Alerts #20 & #21 Fixes

- **Alert #21 (`cpp/integer-multiplication-cast-to-long`, High):**
  - File: `host/tests/test_android_hal_logic.cpp:674, 679, 680, 683, 685, 697`.
  - Fix: Widen `uint32_t` operands to `size_t` before multiplication (`static_cast<size_t>(row) * static_cast<size_t>(lay.y_stride)`, `static_cast<size_t>(crow) * static_cast<size_t>(lay.uv_stride)`, `static_cast<size_t>(w) * static_cast<size_t>(h) * 4u`), and audit nearby `host/` + `guest/` files for any similar 32-bit multiply-to-`size_t` patterns.
- **Alert #20 (`cpp/user-controlled-bypass`, High):**
  - File: `host/tests/test_phase6b_reliability.cpp:582-613`.
  - Fix: Validate the `sockaddr_in` numeric IPv4 address (`const uint32_t ipv4_host = ntohl(sin->sin_addr.s_addr);`) against `!qiv::devices::is_blocked_egress_ipv4(ipv4_host)` (rejecting loopback, RFC 1918, link-local, unspecified, multicast, CGNAT) and format the IP string strictly from the 4 validated `uint8_t` octets (`snprintf("%u.%u.%u.%u", ...)`), completely eliminating untrusted string taint into `adb_shell(...)`.

---

## 6. What's Left to the Builder

- Exact placement of the 4-tier GPU selector sections (`Default`, `Primary Tiers: Low/Medium/High/Ultra`, `Additional GPUs`, `Advanced`) and Device Model tier grouping inside the ImGui Model tab (keeping keyboard navigation, DPI scaling, and tooltips clean).
- Exact implementation details of `IboShadowCache` memory accounting and whether `qiv_boot_complete.sh` or `init` performs the `~ -> ' '` decoding for `Settings.Global.device_name` (as long as `Settings.Global.device_name` shows friendly spaces and `net.hostname` stays strictly hyphen-safe).
- Exact root-cause patch details for YouTube ExoPlayer and WhatsApp once live `logcat` confirms the exact failing calls on AOSP 16.
- Exact `DXGI_ADAPTER_DESC1` string/PCI-ID lookup table refinements inside `classify_dxgi_adapter_for_auto()`.

---

## 7. Verification Done Gate

Phase 6F is **NOT** complete until **every single gate passes** with fresh command evidence:

1. **Static & Security Gate (`.\tools\ci-check.ps1`):**
   - Linux CI: `5/5 PASS`.
   - Windows RelWithDebInfo + ASan (`/W4 /WX`): `0` warnings.
   - `clang-tidy`: `0` warnings.
   - All host CTests (including new unit tests for `IboShadowCache`, 15 GPU presets / 26 device presets, decimal-GB sparse math, `HostResourceLimits`, `classify_dxgi_adapter_for_auto()`, and CodeQL #20/#21 fixes): **100% PASS**.
   - CodeQL patterns for Alerts #20 and #21 eliminated (verified via code inspection & clean CI).
2. **Live Skia Text Rendering Across Non-Default GPUs Gate (`[phase6f][gpu_text][hw]`):**
   - Boot AOSP 16 with **Low (`Adreno 540`)**, **High (`Adreno 740`)**, **Ultra (`Adreno 840`)**, and **ARM (`Mali-G615 MC2`)** presets.
   - Verify `glGetString(GL_VENDOR)` / `glGetString(GL_RENDERER)` AND Vulkan `deviceName` / `vendorID` match identically with zero unsupported extensions added.
   - Render a server-IBO + client-per-vertex `glDrawElements` test (matching Skia Ganesh `AtlasTextOp`) AND capture a real Android `Settings` screen screenshot proving non-blank rendered text pixels on non-default GPU vendors!
3. **Live Auto-Synced Editable Device Name Gate (`[phase6f][identity][hw]`):**
   - Apply `samsung_s23_ultra` preset -> verify `display_name` auto-updates to `"Galaxy S23 Ultra"` and remains editable; boot and verify `settings get global device_name` returns `"Galaxy S23 Ultra"` while `getprop net.hostname` is DNS-safe and `ro.product.model == SM-S918B`.
4. **Live Decimal Sparse Storage Gate (`[phase6f][storage][hw]`):**
   - Grow a fresh 2 GiB sparse image to `64 GB` (`55,998,152,704` bytes) and boot AOSP 16.
   - Verify `df -B1 /data` reports `~55–56 GB` (`> 50e9 && <= 64e9`), Android `FileUtils.roundStorageSize()` buckets total to `64 GB` (NOT `128 GB`!), NTFS allocated disk usage stays `< 2.5 GiB`, and pre-existing sentinel SHA-256 is 100% intact.
5. **Live Native MediaCodec Decode-to-Surface & YouTube/WhatsApp Gate (`[phase6f][media][hw]`):**
   - Under `androidboot.selinux=enforcing` (`0` AVCs for `mediaswcodec` / `drm` / `qiv-gralloc-allocator`):
     - Run a real Android `MediaCodec` (`c2.android.avc.decoder` + `c2.android.vp9.decoder`) **decode-to-`Surface` (`SurfaceTexture` -> `GL_TEXTURE_EXTERNAL_OES`)** test verifying decoded non-black multi-color frames render cleanly with `0` presentation CPU readbacks.
     - Verify `android.hardware.drm` Clearkey HAL is registered and responsive.
     - Verify `getprop ro.build.tags` returns `release-keys`, `/system/bin/su` & `/system/xbin/su` are absent, local-owner `/adb_keys` provisioning authorizes `127.0.0.1` ADB automatically while `ro.adb.secure=1` remains enforced (foreign keys rejected), and all existing HW CTest suites run cleanly via `adb root` without `su 0`.
     - Live-verify native YouTube app video playback (extending user-consented `gms_installer` with Widevine L3 only if live `logcat` proves YouTube requires it) and WhatsApp launch stability on a non-destructive clone/instance, documenting any server-side Play Integrity gate if encountered.
6. **Software (WARP) Rendering Mode Gate:**
   - Launch `qivplayer.exe --gfx-backend software --benchmark-frames 60` (or unit/headless swapchain test) and verify `D3D_DRIVER_TYPE_WARP` initializes cleanly and renders without hardware GPU dependency.
7. **Baseline Invariants & Template Protection:**
   - Pre-D3D11 WS `< 20 MiB`, D3D11+ImGui WS `<= 110 MiB`, idle CPU `< 1.0%`, `0` HLT exits, `0` presentation CPU readbacks, `< 9 GiB` slab-pin hard block, `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` completely untouched.

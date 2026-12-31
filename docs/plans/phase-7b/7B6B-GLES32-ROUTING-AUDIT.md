<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.6B Audit & Verification Evidence: OpenGL ES 3.1/3.2 + MSAA, Cross-Vendor GPU Auto-Routing & ANGLE Vulkan Backend, Async Pipeline Compile, `SkiaVK` HWUI Evaluation & `D2` Default-Renderer Decision

**Date:** 2026-12-31
**Branch:** `feat/phase-7b6b-gles32-angle-vulkan`
**Candidate Stage:** `..\qiv-deps\stage\aosp16-7b6b` (`qivplayer_x86_64-bp4a-userdebug`, Linux `6.1.193`, AOSP 16 `BP4A.251205.006`)
**Default Renderer Policy (`D2`):** **Promoted** (`kDefaultAutoSelectsVulkan = true`) on interop-verified modern NVIDIA, AMD RDNA, and Intel Arc/Iris Xe GPUs — default `Auto` now activates **Vulkan 1.3 (`sku_vk13`) + OpenGL ES 3.2 (`ro.opengles.version=196610`)** via zero-copy ANGLE Vulkan inside Low-IL `qiv_gpu_worker.exe`, with automatic fail-closed fallback to **ANGLE D3D11 (`ro.opengles.version=196608`, ES 3.0)** on Intel UHD, pre-RDNA AMD, legacy NVIDIA, Software WARP, low-RAM hosts, or failed interop.

---

## 1. Delivered Architecture & Security Boundaries

1. **Cross-Vendor GPU Auto-Routing Policy & Worker IPC Capabilities:**
   - Added `AngleSubBackend` (`Auto`, `D3D11`, `Vulkan`), `CrossVendorGpuPlan`, `resolve_cross_vendor_gpu_plan()`, and CLI `--angle-backend <auto|d3d11|vulkan>`.
   - Extended `HelloReqPayload` (`32 B`), `HelloRspPayload` (`296 B`, reporting `guest_gles_version`, `angle_vulkan_active`, `parallel_shader_compile_active`), and `TelemetryRspPayload` (`96 B`, reporting `async_pipeline_compiles`) with `std::has_unique_object_representations_v` static checks and zero-padding guarantees.
   - Unified adapter routing matrix:

| Host GPU Family | `Auto` Vulkan 1.3 | `Auto` ANGLE Backend | Guest GLES Version | Notes |
|---|---|---|---|---|
| **NVIDIA GTX 10 / RTX 20/30/40/50** (interop OK) | Enabled (`sku_vk13`) | ANGLE Vulkan (D3D11 fallback) | `196610` (ES 3.2) | Native DXGI ↔ Vulkan KeyedMutex zero-copy (`0` readbacks) |
| **NVIDIA Legacy (Kepler/GT 7xx)** | Off (`sku_angle`) | ANGLE D3D11 | `196608` (ES 3.0) | Safe fail-closed ES 3.0 path |
| **AMD Radeon RX 5000/6000/7000+ & Ryzen 680M/780M+ (RDNA)** (interop OK) | Enabled (`sku_vk13`) | ANGLE Vulkan (D3D11 fallback) | `196610` (ES 3.2) | Eliminates Windows AMD OpenGL/D3D11 draw overhead |
| **AMD Pre-RDNA (Polaris RX 5xx, Vega)** | Off (`sku_angle`) | ANGLE D3D11 | `196608` (ES 3.0) | Safe fail-closed ES 3.0 path |
| **Intel Arc & Iris Xe** (interop OK) | Enabled (`sku_vk13`) | ANGLE Vulkan (D3D11 fallback) | `196610` (ES 3.2) | Probed at init; instant D3D11 fallback if interop fails |
| **Intel UHD / HD Integrated** | Off (`sku_angle`) | ANGLE D3D11 | `196608` (ES 3.0) | Avoids iGPU Vulkan driver quirks |
| **Microsoft WARP / Low-RAM Host / Interop Failed** | Off (`sku_angle`) | ANGLE D3D11 / Software | `196608` (ES 3.0) | Deterministic safe fallback |

2. **ANGLE Standalone Build Patch & Zero-Copy ANGLE Vulkan ES 3.2 Backend:**
   - Updated `tools/setup_phase3_deps.ps1` with `angle_use_custom_libvulkan = false` (linking `System32\vulkan-1.dll`) and idempotent `QIV_ANGLE_WIN32_EXT_MEM_V1` in `vk_renderer.cpp` enabling `VK_KHR_external_memory_win32` + `VK_KHR_win32_keyed_mutex` on Windows.
   - `AngleBackend` pins `EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE` to the exact DXGI `AdapterLuid` via `EGL_PLATFORM_ANGLE_VULKAN_DEVICE_UUID_ANGLE`, queries ANGLE's `VkDevice`/`VkQueue` via `EGL_ANGLE_device_vulkan`, and executes zero-copy GPU-to-GPU presentation, Vulkan swapchain, and Media Foundation video transfers via `EGL_ANGLE_vulkan_image` + `vkCmdCopyImage`/`vkCmdBlitImage` with bounded-timeout `VkWin32KeyedMutexAcquireReleaseInfoKHR` (`cpu_readbacks == 0`).
   - Any ANGLE Vulkan probe failure, LUID mismatch, missing Win32 external memory extension, or sandbox restriction releases all partial handles and falls back cleanly to ANGLE D3D11 (`0x30000`).

3. **Async Shader & Vulkan 1.3 Pipeline Compilation:**
   - Enabled `GL_KHR_parallel_shader_compile` (`glMaxShaderCompilerThreadsKHR` clamped `2..4`) and ANGLE Vulkan `"warmUpPipelineCacheAtLink"` + `"enableParallelCompileAndLink"` overrides.
   - Wired Vulkan 1.3 `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT` handling (`VK_PIPELINE_COMPILE_REQUIRED` propagated cleanly with `0` validation/protocol errors) and rate-limited periodic brokered `VkPipelineCache` persistence (every `64` compiles, `>= 30 s` interval, plus shutdown flush).

4. **OpenGL ES 3.1/3.2 Wire Protocol, Validator, Guest HALs & Dynamic `ro.opengles.version`:**
   - Added 92 OpenGL ES 3.1/3.2 opcodes (`303` total in `common/gfx_proto/gles2_qiv.{in,attrib}`) covering compute dispatch, SSBO/image barriers, offset-based indirect & base-vertex draws (zero raw guest pointers on wire), separate vertex-attrib bindings (`VaoAttribMask` extended to 32 bindings), multisample textures/internalformat queries, program interface introspection (`glGetProgramivBuf` for 3-element `GL_COMPUTE_WORK_GROUP_SIZE`), separate shader objects, `glCopyImageSubData`, indexed blend/color-mask, geometry/tessellation/texture buffers, integer border params, `glGetGraphicsResetStatus`, and chunked `glGetBufferSubDataBuf` (`<= 512 KiB`) backing `glMapBufferRange(..., GL_MAP_READ_BIT)`.
   - Regenerated `common/generated/gfx/qiv_packet_validator_gen.hpp` fail-closed bounds checks and added null-proc + output-zero-fill guards in `host/gfx/render_thread.cpp` so ES 3.1/3.2 packets sent to an ES 3.0 D3D11 worker never crash.
   - Shared pure `guest/android/hardware/qiv/gl/qiv_egl_config_logic.hpp` exposes 8 EGLConfigs (keeping 0-sample RGBA8888 D24S8 `id=1` first, plus real 2× MSAA `id=7` and 4× MSAA `id=8`), enforces strict ES 3.0 vs ES 3.2 version ceilings (`EGL_BAD_MATCH` for `(3, 2)` on D3D11), and pairs with `format_adreno_gl_version(tier, es32_active)` and init `QIV_BOOT_PRODUCT_PROPS_PATCH_V9` (`ro.boot.qiv_gles_version` -> `ro.opengles.version`; `ro.boot.qiv_hwui_renderer` -> `debug.hwui.renderer`).

5. **`VK_KHR_external_semaphore_fd` (`SYNC_FD`) & Live `SkiaVK` HWUI Evaluation:**
   - Implemented `VK_KHR_external_semaphore` + `VK_KHR_external_semaphore_fd` (spec v1) in `vulkan.qiv.so` via portable RAII `QivSyncFdImportHelper` (`resource_tracker_qiv.hpp`), consuming/closing imported fds on every error path, handling `fd == -1` as already signaled without `close(-1)`, stripping temporarily-imported wait semaphores from host queue submits after `poll()+close()`, exporting real kernel `sync_file` fds via `QIV_ASG_IOCTL_CREATE_SYNC_FENCE` (`ENOSPC` -> `VK_ERROR_TOO_MANY_OBJECTS`), and draining host binary signal state after copy-transference export.
   - **Live `SkiaVK` Evaluation Verdict:** Booting AOSP 16 with `androidboot.qiv_hwui_renderer=skiavk` (`debug.hwui.renderer=skiavk`) ran with `0` QivPlayer AVCs, `0` host GPU worker restarts, `0` readbacks, and `0` HLT exits, but Android 16's `libhwui` (`VulkanManager::initialize`) hit a deterministic guest assertion:
     `Assertion failed: queueProps[i].queueFamilyProperties.queueCount < kRequestedQueueCount`
     because Android 16 HWUI requires `queueCount >= 2` on queue family 0 (and `VK_ANDROID_external_memory_android_hardware_buffer` + `VK_KHR_sampler_ycbcr_conversion` for HardwareBitmap/ImageDecoder).
   - **Decision:** Keep `debug.hwui.renderer=skiagl` as default (which now runs over **ANGLE Vulkan ES 3.2** zero-copy at `0.039%` idle CPU with `0` crashes/AVCs), preserving `androidboot.qiv_hwui_renderer=skiavk` and verified `VK_KHR_external_semaphore_fd` (`SYNC_FD`) as opt-in infrastructure for future multi-queue + AHB Vulkan HWUI work.

---

## 2. Candidate Stage Provenance (`aosp16-7b6b`)

| Artifact | SHA-256 |
|---|---|
| `bzImage` (Linux `6.1.193` dev) | `32767c092d8669f25e4b282e870ddc7f41986b3deaeb50b868d0e6b7215b5399` |
| `kernel.config` | `2b5c226b1e665083b3cd7189e692bf5a3e1833e15fd312088eca052e79413495` |
| `system.erofs.img` | `e34e1d89a6fdc93ea2eda6e87b35ceaae379d2098177d22a789669fd1f5e62a4` |
| `vendor.erofs.img` | `b00130f02f6606e2775f8565a85b1dd063c38bc4698cdbebe370f2cdbdd239f8` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `manifest-pinned.xml` | `b9bddab071ea9f2845e88899b1ac795fa5ae8b470942e987da719c32339c3025` |

ABI fingerprints: `asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_handle_ints=12`, `gles2_qiv` opcodes=`303`.

---

## 3. Verification Matrix & Measured Gate Results

| Gate / Check | Result | Key Measured Evidence |
|---|---|---|
| Windows `clang-cl-relwithdebinfo` (`/W4 /WX`) + `~[hw]` | **PASS** | `232 / 232` test cases (`124,010` assertions), `0` warnings |
| Windows `clang-cl-release` (`/W4 /WX`) + `~[hw]` | **PASS** | `230 / 230` test cases (`123,936` assertions), `0` warnings |
| `tools/run_clang_tidy.ps1` | **PASS** | `65` host C++ files, `0` warnings |
| WSL2 `tools/ci_linux_check.sh` (all 8/8 checks) | **PASS** | Hygiene (`169` SPDX), Feature Evidence (`24` XMLs), ShellCheck, C11/C++23 ABI + `QivSyncFdImportHelper` ASan/UBSan/LSan, `qiv_adbd` ASan, guest `libEGL`/`libGLESv2`, `GpuWorkerIpc` (`20,000` runs) / `VideoWire` / `VkWire` libFuzzers, Mesa Lavapipe+VVL (`0` errors), VkWire validation oracle (`56,938` units, `60 s`, `0` aborts) |
| Host GPU `[phase7b6b_minors],[sync_fd],[phase7b6b_review],[angle][hw],[gpu_worker][hw]` | **PASS** | `25 / 25` test cases (`4,955` assertions): real 4× MSAA default framebuffer resolve+Y-flip, zero redundant `angle_device_` in Vulkan mode, ANGLE Vulkan ES 3.2 compute/indirect/baseVertex/copyImage, video VkImage concurrent eviction safety, timeout fence guard, bounded retired VkImages, post-init D3D11 fallback, post-fallback ES 3.x clamp, `0` OS handle leaks, `0` readbacks |
| Live WHPX `[phase7b][hw][gles32]` | **PASS** (`100` asserts) | Low-IL `0x1000`, `ro.opengles.version=196610`, `QivGles32TestApk` `x86_64=PASS` & `arm64-v8a=PASS`, `dEQP-GLES31.info.*` **6/6**, `dEQP-GLES31.functional.compute.basic.*` **41/41**, `dEQP-GLES31.functional.geometry_shading.basic.*` **13/15** (`2` NotSupported, `0` Fail), `dEQP-GLES31.functional.draw_base_vertex.draw_elements_base_vertex.*` **38/38** (**98 Pass / 2 NotSupported / 0 Fail**), `idle_cpu=0.078%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=491.6`; ANGLE D3D11 fallback `ro.opengles.version=196608` (`239` frames, `0` AVCs); live `SkiaVK` eval captured exact `queueCount < kRequestedQueueCount` verdict (`0` AVCs, `0` worker restarts) |
| Live WHPX `[phase7b][hw][gpu_proc]` (post-`D2`) | **PASS** (`81` asserts) | Low-IL `0x1000`, `vk_api=1.3`, `dEQP-VK.info.device_mandatory_features` **PASS**, `IMemtrack` PASS, `77.7 MiB` TRIM reclaim, live worker recovery (`restarts=1`, `+161` frames), `idle_cpu=0.892%`, `avcs=0`, `readbacks=0`, `hlt=0`, ZSTD ZRAM verified |
| Live WHPX `[phase7b][hw][hwvideo]` (post-`D2`) | **PASS** (`91` asserts) | `mask=0x3f`, `1080p_enc_dec=PASS`, `sigkill_reclaim_ms=80.8`, `idle_cpu=0.781%`, `avcs=0`, `readbacks=0`, `hlt=0`, SW fallback PASS |
| Live WHPX `[phase7a5][hw][vulkan]` (post-`D2`) | **PASS** (`136` asserts) | `api=4206592 (vk13)`, `t1_hostile=49976iters/60009ms (frames=2369)`, `leaked_vk=0`, `idle_cpu=0.078%`, `avcs=0`, `readbacks=0/0`, ANGLE-only SKU `vk_features=0 vk_icd=0` |
| Live WHPX `[phase7a5][hw][features]` (post-`D2`) | **PASS** (`57` asserts) | `sku=angle` (`59` exact golden) & `sku=vk13` (`62` exact golden), `0` unbacked features |
| Nightly Filter Audit (`tools/run_hw_nightly.ps1`) | **PASS** | `61` disjoint filters covering `130 / 130` `[hw]~[soak]` tests (`0` duplicates, `0` missing) |

---

## 4. Whole-Branch Security & Architecture Review Fix Pass

All 1 Critical and 5 Important findings from the fresh whole-branch review were resolved in a single RED -> GREEN TDD fix pass and re-verified across the full Windows, `clang-tidy`, WSL2 CI, and live WHPX suites:
1. **Cross-thread video `VkImage`/`VkDeviceMemory` lifetime (`angle_backend.{hpp,cpp}`):** Wrapped cached video external-memory imports in `std::shared_ptr<VkImportedSurface>` held across transfers and released outside `video_shared_cache_mutex_` / `angle_mutex_` (eliminating UAF on concurrent `evict_video_shared_handle()` / LRU replacement while preserving immediate OS-handle reclamation).
2. **Explicit DirectX 11 (ANGLE ES 3.0) routing (`d3d11_swapchain.cpp`):** `GfxBackendChoice::Angle` + `AngleSubBackend::Auto` now deterministically routes to `AngleSubBackend::D3D11` (`allow_angle_vulkan = false`), while preserving explicit `--angle-backend vulkan` overrides.
3. **Vulkan transfer fence/cmdbuf timeout guard & `vkQueueWaitIdle` retirement (`angle_backend.cpp`):** Tracked `xfer_in_flight` on `AngleVulkanState` to prevent resetting unsignaled fences/command buffers after `VK_TIMEOUT`, removed unsafe non-idle inline retirement from `vk_transfer_color_buffer_and_shared()`, and enforced `vkQueueWaitIdle` under `eglLockVulkanQueueANGLE` in `vk_drain_retired_images()`.
4. **Bounded retired `VkImage` accumulation (`angle_backend.{hpp,cpp}`):** Enforced `kMaxRetiredVkImages = 8u` via `vk_maybe_drain_retired_images()` across `TempVkGuard`, `close_color_buffer()`, `flush_dormant_color_buffers()`, `publish_color_buffer_vk()`, and `~VkImportedSurface()`.
5. **Complete post-`try_init_vk()` D3D11 fallback (`angle_backend.cpp`):** Terminated `vk_dpy` on failed `eglInitialize`, deduplicated GL/blit bring-up, and cleanly tore down partial Vulkan/EGL state before retrying ANGLE D3D11 when `preferred_sub_backend == AngleSubBackend::Auto`.
6. **Post-crash `FallbackAngleOnly` ES 3.x recovery (`gpu_worker_ipc_wire.hpp`, `gpu_worker_supervisor.{hpp,cpp}`, `worker_runtime.cpp`, `angle_backend.{hpp,cpp}`):** Added `kHelloFlagPostCrashFallback` (`HelloReqPayload::flags`, `32 B` unchanged) so post-crash D3D11 fallback workers clamp ES 3.x minor version to `0x30000` for already-booted ES 3.2 guests while normal D3D11 boots keep strict `0u` rejection.

### Deferred Minors Patch Pass (All 8 Resolved Before Merge)
1. **Real 2×/4× MSAA default surfaces & `glRenderbufferStorageMultisample` sample resolution (`egl_android.cpp`, `gles2_android.cpp`, `qiv_egl_config_logic.hpp`, `angle_api.hpp`, `angle_backend.{hpp,cpp}`):** Guest forwards real `EGLConfig` IDs (`7`/`8`) to host; `AngleBackend` probes 2×/4× MSAA `EGLConfig`s + `EGL_KHR_no_config_context` and performs a GLES 3.0 §4.3.2-compliant 2-pass MSAA resolve + Y-flip; `glRenderbufferStorageMultisample` resolves actual host sample counts via `glGetInternalformativBuf` + `qiv_gles_resolve_msaa_samples()`.
2. **CLI `--gfx-backend` help text (`host/app/main.cpp`):** Updated help string to reflect `D2` (`auto` defaults to Vulkan 1.3 + ANGLE ES 3.2 on verified GPUs with D3D11 fallback).
3. **`QivSyncFdImportHelper` unlocked re-lock guard & checked host binary consume (`resource_tracker_qiv.hpp`, `vulkan_qiv_icd.cpp`):** Added monotonic `state_gen` generation guard on `export_sync_fd()` re-lock against concurrent re-signals/re-imports, and checked `consume_host_binary_semaphore_signal()` return status (closing exported fd on wire failure) while documenting the single-queue FIFO precondition.
4. **Signed overflow guard in guest `glMapBufferRange` (`gles2_android.cpp`, `qiv_egl_config_logic.hpp`):** Enforced `qiv_gles_valid_map_buffer_range()` rejecting `offset + length > INT64_MAX` and computed chunk offsets in unsigned 64-bit arithmetic.
5. **Defensive pre-signaled export semantics (`resource_tracker_qiv.hpp`):** Explicitly documented pre-signaled `QIV_ASG_SYNC_FLAG_SIGNALED` fallback for already-consumed/unsignaled `SYNC_FD` exports (`out_need_host_consume == false`).
6. **Explicit shader source length cap (`host/gfx/render_thread.cpp`):** Added `kMaxShaderSourceBytes = 4 MiB` guard in both `rt_glCreateShaderProgramString` and `rt_glShaderString`.
7. **Eliminated redundant `angle_device_` in ANGLE Vulkan mode & `UNDEFINED` first-write transition (`host/gfx/angle_backend.{hpp,cpp}`):** Deferred `angle_device_`/`angle_context_` creation to ANGLE D3D11 mode only (`ui_device_` handles Vulkan swapchain & video shared-handle interop), and tracked `vk_layout_initialized` so initial full-surface writes to newly imported Vulkan images transition from `VK_IMAGE_LAYOUT_UNDEFINED`.
8. **`dev_exts` scan cap & pipeline compile metric docs (`angle_backend.cpp`, `vulkan_resource_table.hpp`):** Raised extension scan bound to `kMaxAngleVulkanDeviceExts = 4096u` and documented `async_pipeline_compiles` scope.

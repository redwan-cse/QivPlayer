<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# QivPlayer Phase 7A Design Specification: Full Vulkan 1.3 Paravirtual Pipeline & Digitalis ARM64 Runtime Hardening

> **Date:** 2026-12-10  
> **Status:** Ready for User & Reviewer Approval (Builder-Check Completed)  
> **Prerequisite:** Phases 0–6H + Post-6H fixes verified on `main` (`c31077d`).  
> **Roadmap Sequencing:** Phase 7A delivers **Vulkan-First (Full Vulkan 1.3 guest↔host forwarding + Vulkan-default dual-path host engine)** and **Digitalis ARM64 runtime hardening** (silencing hot-path `logd` spam, removing duplicate `binfmt_misc` mount, and upgrading `qiv_pcache` to a real Hot-PC Gear-2 profile cache). **Phase 7B** immediately follows as a dedicated design & plan for **32-bit ARM (`armeabi-v7a`)** binary translation + multilib support, followed by the remaining beta app-parity backlog items in [BETA_STATUS_AND_BACKLOG.md](../BETA_STATUS_AND_BACKLOG.md).

---

## 1. Intent & Why

Modern Android 15/16 3D games (Unity, Unreal Engine, Vulkan renderers) and high-performance desktop Android emulators treat **Vulkan** as the default primary rendering path alongside DirectX/OpenGL fallback. A direct codebase audit of QivPlayer's binary-translation and graphics stack revealed four concrete gaps:

1. **Guest Vulkan 1.3 ICD & Host Decoder Are Still Stubbed:** While QivPlayer already has LUID-matched DXGI↔Vulkan NT-handle sharing, `VulkanSyncThread`, `VkPipelineCache` persistence, `QivAsgDevice` stream multiplexing (`kAsgFlagVulkanStream = 1`), and 233 Khronos `vk.xml`-generated opcodes (`tools/gen_vk_codecs.py`), `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp` currently implements only ~15 metadata/stub entrypoints (`vkQueueSubmit` is a no-op), and `VulkanBackend::process_vk_wire_packet()` only validates the 16-byte header and signals a sync IRQ. Heavy Vulkan Android games cannot execute real Vulkan draw/compute workloads yet.
2. **Digitalis Hot-Path `logd` Overhead & Duplicate `binfmt_misc` Mount:** Pinned upstream Digitalis (`runtime/arm64/translator_x86_64.cc`) unconditionally emits `TRACE_AND_ALOGD` (`berberis: dispatch#...`) every 10,000 dispatches and `berberis: trans#...` every 100 translations, adding unnecessary `logd` IPC jitter in heavy ARM64 games. Separately, `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc` repeats `mount binfmt_misc` already performed by `system/etc/init/berberis.rc`.
3. **`qiv_pcache.hpp` Is Currently a Metadata Scaffold:** `guest/android/patches/digitalis/qiv_pcache.hpp` currently hashes guest `.so` files and persists synthetic `PcacheEntry` page descriptors (`{i * 4096, 64, 1}`) without feeding real profiling data back into Berberis's JIT.
4. **32-bit ARM (`armeabi-v7a`) Support:** DigitalisX64 has zero ARM32 decoder/translator code and QivPlayer's AOSP 16 product is `core_64_bit_only.mk`. Because adding 32-bit ARM translation + multilib Android is an independent multi-subsystem project, it is explicitly scheduled as **Phase 7B** immediately after Phase 7A rather than left unaddressed or conflated into the Vulkan rewrite.

---

## 2. Approaches Considered

| Approach | Summary | Trade-offs | Decision |
|---|---|---|---|
| **Approach 1: Full Vulkan 1.3 Paravirtual Pipeline + Dual-Path Host Engine + Digitalis Hardening** | Complete guest↔host Vulkan 1.0–1.3 core + `VK_ANDROID_native_buffer` + `VK_KHR_timeline_semaphore` + `VK_KHR_synchronization2` + `VK_KHR_dynamic_rendering` forwarding over `qiv_asg`, keep Android 16 SystemUI/Chromium on proven ANGLE D3D11 GLES 3.0 while making Vulkan the default active path for all guest Vulkan apps/games, plus Digitalis hot-path `logd` silencing & Hot-PC Gear-2 `qiv_pcache`. | Unlocks real modern Vulkan 1.3 Android games (both `x86_64` and `arm64-v8a` via Digitalis) with zero regressions on SystemUI, Chromium, Camera2, Gallery2, or 4-tier Adreno profiles. Clean, auditable scope. | **Selected** |
| **Approach 2: Pure Vulkan Top-to-Bottom (`skiavk` + ANGLE-on-Vulkan)** | Everything in Approach 1, plus switch Android 16 `SurfaceFlinger` / `HWUI` to `debug.hwui.renderer=skiavk` and route guest GLES 3.0 through ANGLE's Vulkan backend instead of ANGLE D3D11. | Requires full `VK_ANDROID_external_memory_android_hardware_buffer` + `VK_KHR_sampler_ycbcr_conversion` for Codec2 video/Camera2 before Android even boots cleanly; high blast radius across SystemUI, Chromium, video, and camera simultaneously. Better as a follow-up after Approach 1's Vulkan 1.3 core is proven. | Deferred (post-7A graduation) |
| **Approach 3: Minimal Vulkan 1.1 Core Only** | Forward only Vulkan 1.0/1.1 core commands (`VkRenderPass`, buffers, images, basic pipelines) without Vulkan 1.2/1.3 synchronization or dynamic rendering. | Smaller initial diff, but modern Android 15/16 Vulkan games (Unity 6, Unreal Engine 5) rely on `VK_KHR_dynamic_rendering`, `VK_KHR_synchronization2`, and `VK_KHR_timeline_semaphore`, immediately requiring a second wire-protocol rewrite. | Rejected |

---

## 3. Goals, Non-Goals & Anti-Goals

### Goals
- **Pillar 1 — Complete Guest↔Host Vulkan 1.3 Paravirtual Pipeline (`vulkan.qiv.so` ↔ `VulkanBackend`) [Hybrid Codegen + Audited Core Set — Option 1B]:**
  - **Hybrid Codegen Split:** Extend `tools/gen_vk_codecs.py` to generate wire opcodes (`QIV_VK_OP_*` + `QIV_VK_OP_EXT_BASE = 29000u`), bounded packet header validators, full dynamic Vulkan 1.0–1.3 host `PFN_vk*` dispatch tables, and trivial POD-only command codecs directly from Khronos `vk.xml`. Hand-author clean, bounded, ASan/UBSan-tested codecs on top of `common/include/qiv/gfx/vk_wire_codec.hpp` for pointer-graph/`pNext`/memory/swapchain/command-buffer operations across the complete real-world Android Vulkan 1.3 graphics + compute command set (~90–100 commands).
  - **Honest Vulkan 1.3 Spec-Mandatory Surface:** Back every spec-mandatory Vulkan 1.3 feature and extension end-to-end when supported by the host physical device: `VK_ANDROID_native_buffer`, `VK_KHR_timeline_semaphore`, `VK_KHR_synchronization2`, `VK_KHR_dynamic_rendering`, `VK_KHR_maintenance1/2/3/4`, `VK_KHR_dedicated_allocation`, `VK_KHR_get_memory_requirements2`, `VK_KHR_bind_memory2`, `VK_KHR_create_renderpass2`, `VK_KHR_imageless_framebuffer`, `VK_KHR_descriptor_update_template`, `VK_KHR_shader_float16_int8`, `VK_KHR_copy_commands2`, `VK_EXT_inline_uniform_block`, `VK_EXT_private_data` (implemented purely guest-local inside `vulkan.qiv.so` with zero wire round-trips `[Builder Call]`), and `VK_EXT_extended_dynamic_state` / `VK_EXT_extended_dynamic_state2`. Any unimplemented optional feature bits (e.g., `sparseBinding`, `protectedMemory`, `bufferDeviceAddress`, `variablePointers`) MUST be reported `VK_FALSE` in `VkPhysicalDeviceFeatures` and `VkPhysicalDeviceVulkan11/12/13Features`.
  - Implement a dedicated guest Vulkan ASG connection (`QivVkConnection` opening `/dev/qiv_asg` with `flags = kAsgFlagVulkanStream`, 1:1 per guest `VkDevice` with thread-safe command encoding) so Vulkan traffic never collides with GLES/EGL `emugen` streams.
  - Implement batched command-buffer recording in `vulkan.qiv.so` (`vkBeginCommandBuffer` → `vkCmd*` encoded into a contiguous client buffer → flushed in one wire transfer on `vkEndCommandBuffer` / `vkQueueSubmit`) to eliminate per-draw-call VM exits and maximize frame rate.
  - Implement complete host Vulkan 1.3 resource management & command replay in `host/gfx/vulkan_backend.cpp` (split into clean focused modules under `host/gfx/`: `vulkan_wire_decoder.{hpp,cpp}` and `vulkan_resource_table.{hpp,cpp}` so `vulkan_backend.cpp` stays readable and modular):
    - Buffers, BufferViews, Images (RGBA/BGRA/SRGB/float/integer/depth-stencil `D16`/`D24S8`/`D32F`/`D32FS8`/`S8` + compressed ASTC/ETC2/EAC), ImageViews, Samplers, DeviceMemory (`vkMapMemory`/`vkUnmapMemory` with guest shadow mapping + `vkFlushMappedMemoryRanges` / `vkInvalidateMappedMemoryRanges` dirty-range sync over `qiv_asg`—supporting host-visible staging & uniform/vertex/index buffers cleanly without exposing host pointers).
    - Shaders (`vkCreateShaderModule` SPIR-V pass-through + `VkSpecializationInfo`), DescriptorSetLayouts, PipelineLayouts, DescriptorPools, DescriptorSets (`vkUpdateDescriptorSets`, `vkUpdateDescriptorSetWithTemplate`, inline uniform blocks), RenderPasses (`vkCreateRenderPass` / `vkCreateRenderPass2`), Framebuffers (including imageless framebuffers), Graphics & Compute Pipelines (automatically merged into `VulkanBackend`'s persistent `VkPipelineCache` backed by `ShaderDiskCache`).
    - Command Pools, Primary & Secondary Command Buffers, full draw/compute/indirect (`vkCmdDrawIndirect`, `vkCmdDrawIndexedIndirect`, `vkCmdDrawIndirectCount`, `vkCmdDrawIndexedIndirectCount`, `vkCmdDispatchIndirect`)/copy2 (`vkCmdCopyBuffer2`, `vkCmdCopyImage2`, `vkCmdCopyBufferToImage2`, `vkCmdCopyImageToBuffer2`, `vkCmdBlitImage2`, `vkCmdResolveImage2`)/MSAA `vkCmdResolveImage`/clear/barrier/`VkEvent`/`VkQueryPool`/dynamic-rendering (`vkCmdBeginRendering` / `vkCmdEndRendering`) / `vkCmdPipelineBarrier2` / `extendedDynamicState[2]` `vkCmdSet*` replay, and `vkQueueSubmit` / `vkQueueSubmit2` with async `VulkanSyncThread` fence & timeline-semaphore completion (zero `vkQueueWaitIdle` in the hot path!).
    - **Zero-Copy Gralloc5 ↔ Vulkan ↔ SurfaceFlinger/HWC3 Swapchain Bridge (`[Builder Call: Non-Blocking Cross-Backend Sync]`):** Zero Linux kernel / `bzImage` changes in Phase 7A. When `vulkan.qiv.so` imports an Android swapchain buffer (`VK_STRUCTURE_TYPE_NATIVE_BUFFER_ANDROID` carrying `QivGrallocHandle::host_handle`), host `VulkanBackend` pairs that `AngleBackend` ColorBuffer ID with a dedicated LUID-matched DXGI `SHARED_NTHANDLE | SHARED_KEYEDMUTEX` backing texture imported into Vulkan on `VK_IMAGE_LAYOUT_GENERAL`. On `vkQueueSignalReleaseImageANDROID`, `vulkan.qiv.so` sends `QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE` and returns `*pNativeFenceFd = -1` immediately without blocking the app thread; host `VulkanBackend` records a pending copy serial on that `AngleBackend` ColorBuffer ID, executes the GPU-VRAM `ID3D11DeviceContext::CopyResource` into `cb.angle_texture` inside the `VulkanSyncThread` completion callback (`0` bytes CPU readback, zero keyed-mutex conflicts with ANGLE's `EGL_ANGLE_image_d3d11_texture`), and `AngleBackend` waits on that ColorBuffer's pending copy serial only if `SurfaceFlinger` / `HWC3` samples/posts `cb_id` before the async copy completes (and `vkAcquireImageANDROID` waits if the app re-acquires the same image while a copy is still in flight).
    - **Vulkan Compressed Texture Transcoding (ASTC / ETC2 / EAC → BC1/BC3/BC4/BC5/BC7) (`[Builder Call: Full ETC2+EAC Spec Honesty]`):** When a Vulkan app creates an `ASTC_LDR`, `ETC2`, or `EAC` (`R11`/`RG11` required whenever `textureCompressionETC2 = VK_TRUE`) `VkImage` on a Windows GPU lacking native hardware support, host `VulkanBackend` transparently allocates the matching `BC1`/`BC3`/`BC4`/`BC5`/`BC7` `VkImage`, intercepts `vkCmdCopyBufferToImage` / `vkCmdCopyBufferToImage2` uploads, transcodes them on the GPU via `TextureTranscoder` (extending the existing D3D11 `cs_5_0` BISE ASTC/ETC2 compute transcoder with EAC R11/RG11 → BC4/BC5), and copies the resulting BC blocks into the host `VkImage` (`0` RGBA8 VRAM expansion, `0` presentation CPU readbacks).
    - **Strict Per-Process/Per-Session Cleanup (`SIGKILL` Safety):** Every host Vulkan object created by a guest `VkDevice` / ASG session is tracked in that session's `VulkanResourceTable`. If a guest Vulkan app is killed (`am force-stop`, `SIGKILL`, or crash), session teardown waits on in-flight fences for that session and destroys all Vulkan handles in strict dependency order (`live_vk_handle_count() == 0` on stop).
- **Pillar 2 — Vulkan-Default Host Renderer Experience & Honest Capabilities [Preserve Phase 6F Safety Guards — Option 2A]:**
  - Preserve the proven Phase 6F hardware/adapter safety guards (`classify_dxgi_adapter_for_auto()` and `LowRamLaptop::prefer_angle_auto`, keeping all existing `test_phase6f_unit.cpp` and `test_telemetry.cpp` assertions passing): `gfx_backend = "auto"` selects **Vulkan Mode (Native Vulkan 1.3 + ANGLE D3D11 GLES dual-path)** on all modern GPUs passing the DXGI↔Vulkan interop probe, keeps the conservative ANGLE D3D11 default on `< 9 GiB` laptops / Intel UHD / older Polaris/Vega / legacy NVIDIA GPUs, and allows any user to explicitly choose **Vulkan** in Settings. Clarify Settings UI labels (`Performance -> Graphics Rendering Mode`: `Auto — Vulkan (Recommended)`, `Vulkan`, `DirectX 11 (ANGLE)`, `Software (WARP)`) and telemetry HUD (`Vulkan 1.3 Active`, live Vulkan draws/submissions, transcoded VRAM saved, `VkPipelineCache` warm/cold).
  - **Clean Non-Vulkan Mode Fallback (`[Builder Call]`):** When `VulkanBackend` is absent (`angle` or `software` mode, or failed DXGI↔Vulkan interop probe), `AngleRenderSession` explicitly checks `channel.header()->flags & VulkanBackend::kAsgFlagVulkanStream`, immediately sets `host_error = ENOTSUP`, and closes the session without routing bytes into the `emugen` GLES decoder. `vulkan.qiv.so` detects the failed `QIV_VK_OP_QIV_QUERY_HOST_CAPS` handshake and cleanly reports `0` physical devices (`vkEnumeratePhysicalDevices` → `0`) / `VK_ERROR_INCOMPATIBLE_DRIVER` on `vkCreateDevice`, ensuring guest apps fall back cleanly to GLES 3.0.
  - Query actual host `VkPhysicalDevice` features/limits at startup (`VulkanBackend`) and propagate real host capabilities (clamped to QivPlayer's implemented Vulkan 1.3 feature set) to `vulkan.qiv.so` via `QIV_VK_OP_QIV_QUERY_HOST_CAPS` on `vkCreateInstance` so `vulkan.qiv.so` **never** advertises a feature or extension the host GPU does not actually support.
  - Keep `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_KHR_sampler_ycbcr_conversion` **unadvertised** in Phase 7A so Chromium/WebView and `SurfaceFlinger`/`HWUI` remain cleanly on hardware-accelerated GLES 3.0 across all 5 GPU identities (`default` + Adreno `540/640/740/840`) with zero regressions.
- **Pillar 3 — Digitalis ARM64 Runtime Hardening (Audit Gaps #2 & #4):**
  - **Silence Hot-Path Digitalis `logd` Spam:** Extend `guest/android/patches/digitalis/apply_digitalis_patches.sh` idempotently so `berberis: dispatch#...`, `berberis: trans#...`, and `berberis: interp#...` in `runtime/arm64/translator_x86_64.cc` are emitted **only** when `IsConfigFlagSet(kVerboseTranslation)` is true (zero `logd` writes on hot execution paths by default).
  - **Remove Redundant `binfmt_misc` Mount:** Remove the duplicate `mount binfmt_misc` line in `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc` (already mounted cleanly on `early-init` by `system/etc/init/berberis.rc`).
  - **Real Hot-PC Gear-2 Profile Cache (`qiv_pcache.hpp`):** Upgrade `guest/android/patches/digitalis/qiv_pcache.hpp` from a synthetic page-offset scaffold into an authentic **Hot-PC Gear-2 promotion profile cache**:
    - On guest `.so` load (`NdktNativeBridge::LoadGuestLibrary`), compute library fingerprint (`path + size + head/tail 4 KiB FNV-1a`) and load any validated per-UID `/data/misc/berberis/u<uid>_<hash>.pcache` containing recorded **hot guest relative PCs** (offsets relative to the `.so`'s `dlpi_addr` load base) into an in-memory per-library hot-offset set (`QIV_PCACHE_HIT` with actual loaded hot-PC count).
    - Hook `berberis_HandleLiteCounterThresholdReached` (Gear-1 → Gear-2 `HeavyOptimizer` promotion) to record the promoted guest PC's `(library_base, relative_offset)` into the library's profile set (bounded cap, lock-free/low-overhead, flushed atomically via `O_EXCL | O_NOFOLLOW` temp file + `rename()` on thresholds / process exit).
    - On warm launch inside `TranslateRegion<TranslationGear::kFirst>(pc)`, check whether `pc` is in the loaded hot-PC set; if so, **promote directly to `TranslationGear::kSecond` (`HeavyOptimizer`) on first encounter** (skipping 1,000 Gear-1 invocations and profiling overhead, falling back safely to Gear-1 LiteTranslator if `HeavyOptimizer` bails on an instruction). Preserve corrupt-cache detection & automatic recovery (`QIV_PCACHE_CORRUPT_RECOVERED`) and single-threaded Zygote fork safety (`0` threads spawned before fork).

### Non-Goals (Explicitly Deferred to Subsequent Phases)
- **32-bit ARM (`armeabi-v7a`) binary translation + 32-bit multilib Android 16:** Dedicated **Phase 7B** project immediately following Phase 7A (will evaluate clean-room Berberis ARM32 vs. optional user-consented external translator overlay without compromising zero-proprietary-in-Git or low idle RAM).
- **Switching Android `SurfaceFlinger` / `HWUI` to `skiavk` or routing guest GLES through ANGLE-Vulkan:** Deferred to a post-7A Vulkan graduation step once Phase 7A's core Vulkan 1.3 pipeline is proven in production.
- **Raw x86_64 machine-code AOT binary relocation inside Berberis `CodePool`:** Out of scope (Berberis has no upstream relocatable AOT emitter; Hot-PC Gear-2 promotion delivers real warm-start JIT speedup safely without pointer-relocation fragility).
- **Ray tracing (`VK_KHR_ray_tracing_*`), mesh shaders, sparse residency, multi-GPU, or protected memory.**
- **Play Integrity attestation spoofing or root hiding.**

### Anti-Goals
- Never advertise any Vulkan extension, version, format, or physical-device feature that is not backed end-to-end by both `vulkan.qiv.so` and the host `VkDevice`.
- Never execute `vkQueueWaitIdle()` or synchronous host GPU stalls in the per-frame submission hot path (always complete asynchronously via `VulkanSyncThread`).
- Never perform CPU pixel readbacks during presentation (`cpu_readback_count() == 0` on both `AngleBackend` and `VulkanBackend`).
- Never pass a `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` texture directly into ANGLE's `EGL_ANGLE_image_d3d11_texture` without keyed-mutex ownership (use the dedicated GPU-to-GPU `CopyResource` bridge into `cb.angle_texture`).
- Never break single-threaded Zygote (`Threads: 1` / zero `berberis` threads in `zygote64`) or regress `< 1.0%` idle CPU, `0` HLT exits, `androidboot.selinux=enforcing` (`0` AVCs), `ro.adb.secure=1` on `127.0.0.1`, or GMS-free / GPLv3-free base `system.erofs.img`.
- Never mutate `%LOCALAPPDATA%\QivPlayer\instances\*` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`, and never kill user-launched `qivplayer.exe`.

---

## 4. Constraints & Hard Invariants

- **Wire & Security Bounds:** All Vulkan wire packets validated strictly before allocation/replay (`sizeof(QivVkPacketHeader) <= packet_len <= 64 MiB`, checked array counts, overflow-safe byte-size arithmetic, bounded resource limits per session so a malicious/buggy guest cannot OOM host RAM or leak Vulkan handles). No raw host pointers ever cross the guest↔host boundary — all Vulkan handles are opaque 64-bit guest IDs mapped through per-session `VulkanResourceTable`.
- **Zero Compile-Time Vulkan SDK Link Dependency:** Host continues loading `vulkan-1.dll` dynamically at runtime via generated `QivVkDispatchTable`, compiling cleanly on CI runners without a preinstalled Vulkan SDK (using CMake-fetched Khronos `Vulkan-Headers`).
- **Build, Static Analysis & Hygiene Gates:**
  - Host C++23 `/W4 /WX` (`0` warnings), `clang-tidy` (`0` warnings), `0` CodeQL alerts.
  - `tools/check_hygiene.py` PASS (strict SPDX headers: `PolyForm-Noncommercial-1.0.0` on host/guest C++, dual-licensed ABI headers, `GPL-2.0-only` on kernel drivers; pure LF on `common/`, `guest/`, `.sh`, `.py`).
  - `tools/ci_linux_check.sh` PASS (including C11/C++23 Clang ASan+UBSan unit tests on the Vulkan wire codec & Hot-PC `qiv_pcache` logic, plus ShellCheck on updated `apply_digitalis_patches.sh`).
  - Zero third-party commercial emulator brand names anywhere in code, tests, or docs.

---

## 5. Technical Architecture

### 5.1 Vulkan 1.3 Paravirtual Dataflow & Zero-Copy Swapchain Bridge

```text
Android Vulkan App (x86_64 or arm64-v8a via Digitalis libberberis_proxy_libvulkan.so)
    │ Vulkan 1.3 API calls (buffers, SPIR-V shaders, pipelines, render passes, dynamic rendering, ASTC/ETC2)
    ▼
guest/android/hardware/qiv/vulkan/vulkan.qiv.so
    ├── Handshake on vkCreateInstance -> QIV_VK_OP_QUERY_HOST_CAPS (real host features/limits/ASTC-transcode)
    ├── Per-VkDevice QivVkConnection -> /dev/qiv_asg (flags = kAsgFlagVulkanStream = 1)
    ├── Command Buffer Recorder: packs vkCmd* into contiguous guest byte stream, flushes in 1 packet on vkEndCommandBuffer/vkQueueSubmit
    ├── Host-Visible Memory: guest shadow memfd/malloc buffer; vkFlushMappedMemoryRanges sends dirty byte ranges; vkInvalidateMappedMemoryRanges pulls readbacks
    └── Swapchain (VK_ANDROID_native_buffer): resolves QivGrallocHandle::host_handle -> host AngleBackend ColorBuffer ID
            │ Lock-free SPSC ring (2 MiB to_host / 1 MiB from_host, 0% idle CPU Dekker sleep)
            ▼
host/gfx/vulkan_backend.cpp + vulkan_wire_decoder.{hpp,cpp} + vulkan_resource_table.{hpp,cpp}
    ├── Strict packet & handle validation (opaque uint64_t guest IDs -> host Vk* handles, bounded per-session limits)
    ├── Full Vulkan 1.3 replay on LUID-matched host VkDevice (merging pipelines into persistent ShaderDiskCache VkPipelineCache)
    ├── ASTC/ETC2 vkCmdCopyBufferToImage -> TextureTranscoder (D3D11 cs_5_0 BISE ASTC/ETC2 -> BC1/BC3/BC7) -> host BC VkImage
    ├── Async VulkanSyncThread fence/timeline completion (zero vkQueueWaitIdle)
    └── Swapchain Present (vkQueueSignalReleaseImageANDROID -> returns *pNativeFenceFd = -1 immediately):
            VkImage (VK_IMAGE_LAYOUT_GENERAL, DXGI SHARED_NTHANDLE + KEYEDMUTEX)
                │ Async VulkanSyncThread callback releases keyed mutex -> GPU-VRAM CopyResource (0 CPU readbacks)
                ▼
            AngleBackend::copy_vulkan_shared_to_color_buffer(cb_id, shared_d3d_tex, keyed_mutex)
                │ Per-ColorBuffer pending-copy serial gate -> cb.angle_texture -> SurfaceFlinger / HWC3 -> D3D11Compositor
```

### 5.2 Wire Protocol & Codegen (`tools/gen_vk_codecs.py` + `common/generated/vk/`)

- Extend `tools/gen_vk_codecs.py` to:
  - Keep existing `QIV_VK_OP_*` enum values stable and add explicit QivPlayer paravirtual helper opcodes in a dedicated upper range (`QIV_VK_OP_EXT_BASE = 29000u`):
    - `QIV_VK_OP_QIV_QUERY_HOST_CAPS` (returns host `apiVersion`, `VkPhysicalDeviceLimits` subset, `VkPhysicalDeviceFeatures` + Vulkan 1.2/1.3 feature flags, host native ASTC/ETC2 support bits, and memory type summary)
    - `QIV_VK_OP_QIV_MEMORY_UPLOAD` (dirty range upload for `vkFlushMappedMemoryRanges` / `vkUnmapMemory`)
    - `QIV_VK_OP_QIV_MEMORY_DOWNLOAD` (explicit host-visible readback for `vkInvalidateMappedMemoryRanges` / compute shader output verification)
    - `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` (batched recorded command stream for a single `VkCommandBuffer`)
    - `QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER` (associates a guest `VkImage` with a host `AngleBackend` ColorBuffer ID for zero-copy DXGI↔Vulkan sharing)
    - `QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE` (triggers the GPU-to-GPU `CopyResource` handoff to `AngleBackend` after queue completion)
  - Expand `DEVICE_DISPATCH_CMDS` in `gen_vk_codecs.py` to dynamically load the full Vulkan 1.0–1.3 host `PFN_vk*` table (gracefully treating optional Vulkan 1.2/1.3 entrypoints like `vkCmdBeginRendering`, `vkCmdPipelineBarrier2`, `vkQueueSubmit2`, `vkWaitSemaphores`, `vkCmdSetCullMode`, `vkCmdCopyBufferToImage2` as nullable and gating their advertised caps accordingly), plus emit trivial POD-only wire codecs from `vk.xml`.
  - Provide a clean, header-only binary reader/writer (`common/include/qiv/gfx/vk_wire_codec.hpp`) with strict bounds checking (`read_pod<T>`, `read_bytes`, `write_pod<T>`, `write_bytes`) for the hand-authored complex/pointer-graph Vulkan 1.3 encoders & decoders, tested under Linux Clang ASan+UBSan and malformed-packet fuzzing.

### 5.3 Host-Visible Memory Strategy (Simple, Correct, Zero-Pointer-Leak)

- `vulkan.qiv.so` advertises 2 clean memory types matching host properties:
  - Type 0: `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` (textures, vertex/index/SSBO device buffers).
  - Type 1: `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` (staging uploads, dynamic UBOs, readback buffers).
- When the guest calls `vkMapMemory`, `vulkan.qiv.so` returns a guest-side page-aligned shadow buffer (`mmap` anonymous memory).
- Coherent/explicit synchronization:
  - On `vkFlushMappedMemoryRanges`, `vkUnmapMemory`, and automatically before `vkQueueSubmit` / `vkQueueSubmit2` for any currently mapped `HOST_COHERENT` memory allocations touched since last submit (using dirty tracking or bounded range diffing for small UBOs/staging buffers), `vulkan.qiv.so` streams `QIV_VK_OP_QIV_MEMORY_UPLOAD` over `qiv_asg` before submitting the queue.
  - On `vkInvalidateMappedMemoryRanges` (and after `vkWaitForFences` / `vkDeviceWaitIdle` / `vkWaitSemaphores` when reading back compute/transfer buffers), `vulkan.qiv.so` pulls `QIV_VK_OP_QIV_MEMORY_DOWNLOAD` into the guest shadow buffer.
- This guarantees correctness for persistent-mapped uniform/vertex buffers used by Unity/Unreal/Vulkan demos without requiring unsafe host GPA exposure.

### 5.4 Digitalis ARM64 Hardening & Real Hot-PC Gear-2 `qiv_pcache`

1. **Hot-Path Logging Gate (`apply_digitalis_patches.sh`):**
   - Wrap the `TRACE_AND_ALOGD("berberis: dispatch#...")`, `TRACE_AND_ALOGD("berberis: trans#...")`, and `TRACE_AND_ALOGD("berberis: interp#...")` calls in `runtime/arm64/translator_x86_64.cc` with `if (IsConfigFlagSet(kVerboseTranslation))`.
   - Default runtime emits zero hot-path `logd` messages; developers can re-enable them on demand with `setprop ro.berberis.flags verbose-translation` or `BERBERIS_FLAGS=verbose-translation`.
2. **Hot-PC Gear-2 Profile Cache (`qiv_pcache.hpp` + `apply_digitalis_patches.sh`):**
   - Preserve the existing atomic, checksummed (`FNV-1a` 64-bit), per-UID `/data/misc/berberis/u<uid>_<hash>.pcache` file format (bumping `kPcacheVersion = 2` so stale v1 scaffold files are cleanly regenerated without crashing).
   - Store **real guest library-relative hot PC offsets** (`PcacheEntry::guest_offset = guest_pc - dlpi_addr`, `flags = kFlagHotGear2`) instead of synthetic `i * 4096` placeholders.
   - Maintain a lock-protected (or read-mostly RCU/shared_mutex) address-range table mapping loaded guest ARM64 `.so` `[base, end)` ranges to their `LibraryProfile` (fingerprint, cache path, loaded hot-offset set, newly promoted hot offsets).
   - **Record hook:** In `berberis_HandleLiteCounterThresholdReached(ThreadState* state)`, call `qiv::pcache::record_hot_pc(state->cpu.insn_addr)`. Flush updated profiles atomically to disk when a batch threshold is reached (e.g., every 64 new hot PCs or on library unload / `atexit`, bounded to `<= 4096` entries per library).
   - **Warm-start promotion hook:** In `TranslateRegion<TranslationGear::kFirst>(GuestAddr pc)`, query `qiv::pcache::is_known_hot_pc(pc)`. On hit, invoke `TryHeavyOptimizeAndInstallRegion(pc)` immediately (with the existing safe fallback to `TryLiteTranslateAndInstallRegion` if the heavy frontend bails), and increment a per-process `warm_gear2_promotions` counter logged once cleanly (`QIV_PCACHE_WARM_PROMOTED`) so tests prove real Gear-2 promotion occurred!
   - **Zygote safety:** Zero threads spawned; hooks run strictly post-fork inside app processes after `LoadGuestLibrary`.

---

## 6. What's Left to the Builder

- Exact internal helper decomposition inside `host/gfx/vulkan_wire_decoder.{hpp,cpp}`, `host/gfx/vulkan_resource_table.{hpp,cpp}`, and `guest/android/hardware/qiv/vulkan/` (e.g., splitting ICD entrypoints vs. command-buffer recorder vs. wire transport into clean translation units).
- Exact packet chunking sizes for large SPIR-V / staging uploads over the 2 MiB `to_host` SPSC ring (keeping individual packets `<= kMaxVkPacketBytes` and streaming reliably without ring deadlock).
- Choice of test scene geometry/shaders in the new real 3D Vulkan test APK (`QivVk3DTestApk` / expanded `QivVkTestApk` built for both `x86_64` and `arm64-v8a` via Digitalis), provided it renders deterministic multi-color textured 3D geometry + compute buffer verification + ASTC/ETC2 compressed texture sampling + dynamic rendering/sync2 where host-supported.
- Exact UI copy polish within `host/shell/imgui_overlay.cpp` matching existing Fluent styling and zero third-party brand names.

---

## 7. Verification Done Gate

Phase 7A is complete **only** when every gate below passes with fresh post-final-edit evidence:

1. **Static, Sanitizer & CI Gate (`.\tools\ci-check.ps1`):**
   - `tools/check_hygiene.py` PASS (SPDX, LF, ADB loopback).
   - `tools/ci_linux_check.sh` PASS (ShellCheck on `apply_digitalis_patches.sh`, Clang ASan+UBSan unit tests for `vk_wire_codec.hpp`, malformed Vulkan wire packet fuzzing, and `qiv_pcache.hpp` v2 Hot-PC serialize/lookup/corrupt-recovery).
   - Windows `clang-cl-relwithdebinfo` (`/W4 /WX` `0` warnings), `clang-tidy` (`0` warnings), `100%` unit CTests PASS (`~[hw]`).
2. **Host Vulkan 1.3 Wire & Transcode Unit/Integration Gate (`[phase7a][vk]`):**
   - Exercises real host `VulkanBackend` wire replay end-to-end on the workstation GPU: buffer/memory upload+download round-trip, SPIR-V graphics pipeline + render pass + `vkCmdBeginRendering` (when host supports Vulkan 1.3), compute shader dispatch + readback verification, ASTC/ETC2 `vkCmdCopyBufferToImage` → BC3/BC7 GPU compute transcoding (`transcoded_texture_count() > 0`), DXGI↔Vulkan swapchain `CopyResource` bridge (`cpu_readback_count() == 0`), `VkPipelineCache` warm reload, malformed-packet rejection, and abrupt session teardown (`live_vk_handle_count() == 0`).
3. **Live WHPX Android 16 Vulkan 1.3 3D + ARM64 Digitalis Gate (`[phase7a][hw]`):**
   - Boots rebuilt AOSP 16 on an isolated temporary userdata copy (never touching staged `userdata.ext4.img` or `%LOCALAPPDATA%\QivPlayer\instances\*`).
   - Runs a real 3D Vulkan 1.3 APK (both native `x86_64` and `arm64-v8a`-only via Digitalis) that compiles SPIR-V shaders, uploads an ASTC/ETC2 compressed texture, executes a compute shader, renders a multi-color textured 3D frame into an Android `VkSwapchainKHR`, presents through `SurfaceFlinger` + `HWC3`, and verifies non-black deterministic rendered pixels in the host DXGI frame (`cpu_readback_count() == 0`).
   - Verifies Digitalis hot-path `logd` silence (`0` `berberis: dispatch#` / `trans#` lines under default config), verifies **real Hot-PC Gear-2 `qiv_pcache`**: cold run records genuine promoted hot PCs (`QIV_PCACHE_POPULATED` with real offsets), warm relaunch logs `QIV_PCACHE_HIT` + `QIV_PCACHE_WARM_PROMOTED`, corrupt-file test logs `QIV_PCACHE_CORRUPT_RECOVERED` and still renders cleanly, and `zygote64` remains free of `berberis` threads.
4. **Non-Regression Gate (5-Mode GPU + Core Invariants):**
   - Existing Phase 5 (`[phase5][hw]`) and Phase 6H (`[phase6h][gpu][hw]`) 5-mode GPU checks (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`) pass with Chromium, Gallery2, Camera2 intact (`ink >= 1500` px).
   - Idle host CPU `< 1.0%`, `0` HLT exits, `0` presentation CPU readbacks, `androidboot.selinux=enforcing` (`0` AVCs), `ro.adb.secure=1` on `127.0.0.1`, clean stop `< 1000 ms`, `live_vk_handle_count() == 0`.

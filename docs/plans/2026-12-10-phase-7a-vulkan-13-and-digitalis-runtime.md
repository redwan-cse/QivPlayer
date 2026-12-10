<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A: Full Vulkan 1.3 Paravirtual Pipeline & Digitalis ARM64 Runtime Hardening Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver a real, zero-copy Vulkan 1.3 paravirtual graphics pipeline (`vulkan.qiv.so` ↔ host `VulkanBackend` + `AngleBackend` swapchain bridge + ASTC/ETC2/EAC GPU compute transcoding) as QivPlayer's default primary path on capable GPUs, while hardening Digitalis ARM64 runtime performance (silencing hot-path `logd` spam, removing duplicate `binfmt_misc` mount, and upgrading `qiv_pcache` into a real Hot-PC Gear-2 profile cache).

**Architecture:** Use a hybrid Vulkan 1.3 wire architecture (Option 1B): extend `tools/gen_vk_codecs.py` to generate opcodes, full Vulkan 1.0–1.3 host `PFN_vk*` dispatch tables, and trivial POD command codecs from Khronos `vk.xml`, paired with bounded hand-authored C++ encoders/decoders over `vk_wire_codec.hpp` for ~95 real-world graphics+compute Vulkan 1.3 commands. Route Android `VK_ANDROID_native_buffer` swapchain images through a non-blocking GPU-VRAM `CopyResource` bridge from Vulkan's DXGI keyed-mutex backing texture into `AngleBackend`'s `cb.angle_texture` inside `VulkanSyncThread`'s completion callback (zero Linux kernel changes, zero `vkQueueWaitIdle`, zero presentation CPU readbacks), while preserving Phase 6F `Auto` laptop/iGPU ANGLE guards (Option 2A) and hardening Digitalis Berberis via idempotent AOSP patches.

**Tech Stack:** Windows 11 x64 C++23 (`clang-cl` 19.1.5 + Ninja + CMake, `/W4 /WX`), Dynamic Vulkan 1.3 (`vulkan-1.dll` + Khronos `Vulkan-Headers`), D3D11 / DXGI 1.3 + HLSL `cs_5_0` compute shaders, Dear ImGui Fluent Shell, Catch2 v3, WSL2 Ubuntu + Docker AOSP 16 (`android16-qpr2-release`), Digitalis ARM64 Berberis (`66b3fa6`), Python 3 (`gen_vk_codecs.py`, `check_hygiene.py`).

**Spec:** [docs/design/2026-12-10-phase-7a-vulkan-13-and-digitalis-runtime-design.md](../design/2026-12-10-phase-7a-vulkan-13-and-digitalis-runtime-design.md)

## Global Constraints

- Never advertise any Vulkan extension, version, format, or physical-device feature not backed end-to-end by both `vulkan.qiv.so` and the host `VkDevice`; keep `VK_ANDROID_external_memory_android_hardware_buffer` and `VK_KHR_sampler_ycbcr_conversion` unadvertised in Phase 7A so Chromium/WebView and `SurfaceFlinger`/`HWUI` remain cleanly on ANGLE D3D11 GLES 3.0 across all 5 GPU modes (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`).
- Zero `vkQueueWaitIdle()` in per-frame submission hot paths; zero presentation CPU readbacks (`cpu_readback_count() == 0` on both `AngleBackend` and `VulkanBackend`); zero Linux kernel (`bzImage`) changes in Phase 7A.
- Preserve `classify_dxgi_adapter_for_auto()` and `LowRamLaptop::prefer_angle_auto` Phase 6F safety guards in `Auto` mode (existing `test_phase6f_unit.cpp` and `test_telemetry.cpp` assertions stay green).
- Base `system.erofs.img` remains 100% GMS-free & GPLv3-free; `androidboot.selinux=enforcing` (`0` permissive domains, `0` AVCs); loopback-only `127.0.0.1` ADB (`ro.adb.secure=1`); single-threaded `zygote64` (`0` `berberis` threads); `< 1.0%` idle host CPU; `0` HLT exits; clean stop `< 1000 ms`; `live_vk_handle_count() == 0`.
- Zero compile-time Vulkan SDK link dependency (runtime `LoadLibraryW(L"vulkan-1.dll")`); `/W4 /WX` (`0` warnings), `clang-tidy` (`0` warnings), `tools/check_hygiene.py` PASS (SPDX headers + LF line endings on `common/`, `guest/`, `.sh`, `.py`), `tools/ci_linux_check.sh` PASS (ShellCheck + Clang ASan/UBSan).
- Never mutate `%LOCALAPPDATA%\QivPlayer\instances\*` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`; never kill user-launched `qivplayer.exe`; never reference third-party commercial emulator brand names anywhere in code, tests, or docs; do not push to GitHub unless explicitly requested.

## Review Focus

- **Truncated, oversized (`>64 MiB`), or integer-overflow array counts in Vulkan wire packets:** Must be rejected cleanly before allocation/replay without UB or OOM, terminating only the offending guest session (pinned in Tasks 1 & 4).
- **Vulkan stream (`kAsgFlagVulkanStream`) arriving when host runs in `angle`/`software` mode (no `VulkanBackend`):** `AngleRenderSession` must reject immediately with `ENOTSUP` without passing bytes to `emugen`, and `vulkan.qiv.so` must report `0` physical devices / `VK_ERROR_INCOMPATIBLE_DRIVER` so guest apps fall back to GLES 3.0 (pinned in Tasks 3, 6 & 10).
- **Abrupt guest Vulkan app death (`SIGKILL` / `am force-stop`) with in-flight GPU fences, mapped shadow memory, and pending swapchain ColorBuffer copies:** Host session teardown must drain/abort fences via `VulkanSyncThread`, clear pending ColorBuffer copy gates so `SurfaceFlinger` never deadlocks, and destroy all host Vulkan handles in reverse dependency order (`live_vk_handle_count() == 0`) (pinned in Tasks 4, 5 & 10).
- **Non-multiple-of-block dimensions & small mip tails (e.g., `13x17`, `1x1`) on compressed ASTC / ETC2 / EAC R11/RG11 `VkImage` uploads:** `TextureTranscoder` + `VulkanBackend` must compute overflow-safe padded block counts without OOB reads and supply exact BC1/BC3/BC4/BC5/BC7 staging sizes to host `vkCmdCopyBufferToImage` (pinned in Tasks 2 & 5).
- **ASLR `.so` load-base shifts, stale v1 `.pcache` files, and per-UID isolation in Hot-PC `qiv_pcache`:** Guest offsets must be persisted relative to `.so` load base so warm relaunches at a different ASLR base still promote directly to Gear-2 `HeavyOptimizer`, stale v1/corrupt files must recover cleanly (`QIV_PCACHE_CORRUPT_RECOVERED`), and per-UID filenames must never collide across apps (pinned in Tasks 8 & 10).

---

## File Structure Map

- **Codegen & Shared Wire Layer (`tools/`, `common/`):**
  - Modify: `tools/gen_vk_codecs.py`, `common/generated/vk/{vk_qiv_opcodes.h,vk_qiv_wire.hpp,vk_qiv_dispatch.hpp}`
  - Create: `common/generated/vk/vk_qiv_pod_codecs.hpp`, `common/include/qiv/gfx/vk_wire_codec.hpp`
- **Host Graphics & Swapchain Bridge (`host/gfx/`):**
  - Modify: `host/gfx/CMakeLists.txt`, `host/gfx/texture_transcoder.{hpp,cpp}`, `host/gfx/angle_backend.{hpp,cpp}`, `host/gfx/render_thread.cpp`, `host/gfx/vulkan_backend.{hpp,cpp}`
  - Create: `host/gfx/vulkan_resource_table.{hpp,cpp}`, `host/gfx/vulkan_wire_decoder.{hpp,cpp}`
- **Host UI & Telemetry (`host/shell/`, `host/app/`):**
  - Modify: `host/shell/telemetry.hpp`, `host/shell/imgui_overlay.cpp`, `host/app/main.cpp`
- **Guest Vulkan 1.3 ICD (`guest/android/hardware/qiv/vulkan/`):**
  - Modify: `guest/android/hardware/qiv/vulkan/Android.bp`, `resource_tracker_qiv.hpp`, `vulkan_qiv_icd.cpp`
  - Create: `guest/android/hardware/qiv/vulkan/vk_asg_transport.{hpp,cpp}`, `vk_cmd_recorder.{hpp,cpp}`
- **Guest Digitalis Hardening & Pure-Vulkan 1.3 Test APK (`guest/android/`, `guest/tests/`, `tools/`):**
  - Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc`, `guest/android/patches/digitalis/qiv_pcache.hpp`, `guest/android/patches/digitalis/apply_digitalis_patches.sh`, `tools/build_aosp16.sh`, `tools/ci_linux_check.sh`
  - Create: `guest/tests/qiv_vk3d_test_apk/{Android.bp,AndroidManifest.xml,jni/main.cpp}`
- **Tests & Docs (`host/tests/`, `guest/tests/`, `docs/`):**
  - Create: `host/tests/test_vulkan_wire_codec.cpp`, `host/tests/test_phase7a_hw.cpp`, `guest/tests/linux_vk_pcache_test.cpp`
  - Modify: `host/tests/CMakeLists.txt`, `host/tests/test_texture_transcoder.cpp`, `host/tests/test_angle_backend.cpp`, `host/tests/test_vulkan_backend.cpp`, `host/tests/test_android_hal_logic.cpp`, `host/tests/test_fluent_shell.cpp`, `docs/BETA_STATUS_AND_BACKLOG.md`, `README.md`

---

### Task 1: Hybrid Vulkan 1.3 Codegen (`gen_vk_codecs.py`) & Bounded Wire Codec (`vk_wire_codec.hpp`)

**Files:**
- Modify: `tools/gen_vk_codecs.py`
- Regenerate: `common/generated/vk/vk_qiv_opcodes.h`, `common/generated/vk/vk_qiv_wire.hpp`, `common/generated/vk/vk_qiv_dispatch.hpp`
- Create: `common/generated/vk/vk_qiv_pod_codecs.hpp`
- Create: `common/include/qiv/gfx/vk_wire_codec.hpp`
- Create: `host/tests/test_vulkan_wire_codec.cpp`, `guest/tests/linux_vk_pcache_test.cpp`
- Modify: `host/tests/CMakeLists.txt`, `tools/ci_linux_check.sh`

**Interfaces:**
- Consumes: Khronos `vk.xml` via `tools/gen_vk_codecs.ps1`, `QivVkPacketHeader` (`16` bytes), `kMaxVkPacketBytes` (`64 MiB`).
- Produces:
  - Helper opcodes in `common/generated/vk/vk_qiv_opcodes.h`: `QIV_VK_OP_EXT_BASE = 29000u`, `QIV_VK_OP_QIV_QUERY_HOST_CAPS`, `QIV_VK_OP_QIV_MEMORY_UPLOAD`, `QIV_VK_OP_QIV_MEMORY_DOWNLOAD`, `QIV_VK_OP_QIV_CMD_BUFFER_BLOB`, `QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER`, `QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE`, `QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE`, and updated `qiv_vk_opcode_is_valid(uint32_t)`.
  - Expanded `QivVkDispatchTable` in `common/generated/vk/vk_qiv_dispatch.hpp` loading all ~95 Vulkan 1.0–1.3 core + extension device/instance `PFN_vk*` pointers (mandatory 1.0/1.1 pointers required for `load_device()` to return `true`; optional 1.2/1.3 pointers populated nullable).
  - `qiv::gfx::VkWireWriter` / `qiv::gfx::VkWireReader` (`write_pod<T>`, `write_bytes`, `write_array<T>`, `finish_packet(opcode, sync_id)`, `read_pod<T>`, `read_bytes`, `read_array<T>(max_count)`), `QivVkReplyHeader` (`int32_t vk_result`, `uint32_t payload_bytes`, `uint64_t serial`), and `QivVkHostCapsPayload` in `common/include/qiv/gfx/vk_wire_codec.hpp`.
  - Generated trivial POD command structs in `common/generated/vk/vk_qiv_pod_codecs.hpp` (e.g., `QivVkPodCmdSetLineWidth`, `QivVkPodCmdSetDepthBias`, `QivVkPodCmdDraw`, `QivVkPodCmdDrawIndexed`, `QivVkPodCmdDispatch`, `QivVkPodCmdSetCullMode`, `QivVkPodCmdSetFrontFace`, `QivVkPodCmdSetPrimitiveTopology`, `QivVkPodCmdSetDepthTestEnable`, etc.).

- [ ] **Step 1: Write the failing unit tests in `host/tests/test_vulkan_wire_codec.cpp` and `guest/tests/linux_vk_pcache_test.cpp`**

Register `test_vulkan_wire_codec.cpp` in `host/tests/CMakeLists.txt`, create `guest/tests/linux_vk_pcache_test.cpp` (wired into `tools/ci_linux_check.sh` Step 3 under `-fsanitize=address,undefined`), and write assertions covering:
```cpp
TEST_CASE("VkWireWriter and VkWireReader round-trip packets and reject overflow/truncation", "[gfx][vk_codec]") {
    // 1. Valid packet with QIV_VK_OP_QIV_QUERY_HOST_CAPS, POD struct, and byte slice round-trips cleanly.
    // 2. Truncated buffer (< sizeof(QivVkPacketHeader) or < payload size) fails read_pod/read_bytes.
    // 3. Array count exceeding max_count or causing count * sizeof(T) uint64 overflow fails read_array cleanly (Review Focus #1).
    // 4. Packet size > kMaxVkPacketBytes (64 MiB) is rejected by validate_vk_packet_header.
    // 5. All QIV_VK_OP_QIV_* helper opcodes pass qiv_vk_opcode_is_valid(), while gap opcodes fail.
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL with missing `qiv/gfx/vk_wire_codec.hpp` and undefined `QIV_VK_OP_QIV_QUERY_HOST_CAPS`.

- [ ] **Step 3: Extend `tools/gen_vk_codecs.py`, regenerate `common/generated/vk/`, and implement `common/include/qiv/gfx/vk_wire_codec.hpp`**

In `tools/gen_vk_codecs.py`:
- Add `QIV_VK_HELPER_OPS` starting at `QIV_VK_OP_EXT_BASE = 29000u` and update `qiv_vk_opcode_is_valid()` to accept `[QIV_VK_OP_BASE..QIV_VK_OP_LAST]` OR `[QIV_VK_OP_EXT_BASE..QIV_VK_OP_EXT_LAST]`.
- Add `ALLOWED_EXTENSIONS` entries (`VK_KHR_synchronization2`, `VK_KHR_dynamic_rendering`, `VK_KHR_create_renderpass2`, `VK_KHR_copy_commands2`, `VK_KHR_descriptor_update_template`, `VK_KHR_bind_memory2`, `VK_KHR_get_memory_requirements2`, `VK_KHR_dedicated_allocation`, `VK_KHR_imageless_framebuffer`, `VK_KHR_maintenance1`, `VK_KHR_maintenance2`, `VK_KHR_maintenance3`, `VK_KHR_maintenance4`, `VK_KHR_shader_float16_int8`, `VK_EXT_inline_uniform_block`, `VK_EXT_extended_dynamic_state`, `VK_EXT_extended_dynamic_state2`).
- Split `DEVICE_DISPATCH_CMDS` into `REQUIRED_DEVICE_DISPATCH_CMDS` (Vulkan 1.0/1.1 core + Win32 external memory + keyed mutex) and `OPTIONAL_DEVICE_DISPATCH_CMDS` (Vulkan 1.2/1.3 & KHR/EXT aliases such as `vkCmdBeginRendering`/`KHR`, `vkCmdPipelineBarrier2`/`KHR`, `vkQueueSubmit2`/`KHR`, `vkWaitSemaphores`/`KHR`, `vkSignalSemaphore`/`KHR`, `vkGetSemaphoreCounterValue`/`KHR`, `vkCreateRenderPass2`/`KHR`, `vkCmdCopyBuffer2`/`KHR`, `vkCmdCopyBufferToImage2`/`KHR`, `vkCmdCopyImage2`/`KHR`, `vkCmdCopyImageToBuffer2`/`KHR`, `vkCmdBlitImage2`/`KHR`, `vkCmdResolveImage2`/`KHR`, `vkCmdDrawIndirectCount`/`KHR`, `vkCmdDrawIndexedIndirectCount`/`KHR`, `vkCmdSetCullMode`/`EXT`, `vkCmdSetFrontFace`/`EXT`, `vkCmdSetPrimitiveTopology`/`EXT`, `vkCmdSetViewportWithCount`/`EXT`, `vkCmdSetScissorWithCount`/`EXT`, `vkCmdBindVertexBuffers2`/`EXT`, `vkCmdSetDepthTestEnable`/`EXT`, `vkCmdSetDepthWriteEnable`/`EXT`, `vkCmdSetDepthCompareOp`/`EXT`, `vkCmdSetDepthBoundsTestEnable`/`EXT`, `vkCmdSetStencilTestEnable`/`EXT`, `vkCmdSetStencilOp`/`EXT`, `vkCmdSetRasterizerDiscardEnable`/`EXT`, `vkCmdSetDepthBiasEnable`/`EXT`, `vkCmdSetPrimitiveRestartEnable`/`EXT`, `vkCmdSetEvent2`/`KHR`, `vkCmdResetEvent2`/`KHR`, `vkCmdWaitEvents2`/`KHR`, `vkCreateDescriptorUpdateTemplate`/`KHR`, `vkUpdateDescriptorSetWithTemplate`/`KHR`).
- Emit `vk_qiv_pod_codecs.hpp` containing fixed-layout `static_assert`-checked POD payload structs for scalar-only Vulkan commands (`vkCmdDraw`, `vkCmdDrawIndexed`, `vkCmdDispatch`, `vkCmdSetLineWidth`, `vkCmdSetDepthBias`, `vkCmdSetDepthBounds`, `vkCmdSetStencilCompareMask`, `vkCmdSetStencilWriteMask`, `vkCmdSetStencilReference`, `vkCmdSetCullMode`, `vkCmdSetFrontFace`, `vkCmdSetPrimitiveTopology`, `vkCmdSetDepthTestEnable`, `vkCmdSetDepthWriteEnable`, `vkCmdSetDepthCompareOp`, `vkCmdSetDepthBoundsTestEnable`, `vkCmdSetStencilTestEnable`, `vkCmdSetStencilOp`, `vkCmdSetRasterizerDiscardEnable`, `vkCmdSetDepthBiasEnable`, `vkCmdSetPrimitiveRestartEnable`, `vkCmdBindIndexBuffer`, `vkCmdDrawIndirect`, `vkCmdDrawIndexedIndirect`, `vkCmdDrawIndirectCount`, `vkCmdDrawIndexedIndirectCount`, `vkCmdDispatchIndirect`, `vkCmdFillBuffer`, `vkCmdBeginQuery`, `vkCmdEndQuery`, `vkCmdResetQueryPool`, `vkCmdWriteTimestamp`).
- Run `.\tools\gen_vk_codecs.ps1` (using WSL Python if Windows `python` isn't on PATH) to regenerate `common/generated/vk/`.
- Write header-only `common/include/qiv/gfx/vk_wire_codec.hpp` with `PolyForm-Noncommercial-1.0.0` SPDX header, `VkWireWriter`, `VkWireReader` (strict `size_t` overflow checks), `QivVkReplyHeader`, and `QivVkHostCapsPayload` (fixed-width POD carrying host `api_version`, limits, feature bitmask `uint64_t feature_bits`, Vulkan 1.2/1.3 bitmasks, native ASTC/ETC2 bits, and memory heap sizes).

- [ ] **Step 4: Run Windows build/tests + Linux ASan/UBSan check**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vk_codec]"
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh"
```
Expected: Build `0` warnings, `[gfx][vk_codec]` PASS, `tools/ci_linux_check.sh` ALL CHECKS PASSED (including ASan+UBSan on `linux_vk_pcache_test.cpp`).

- [ ] **Step 5: Commit**

```bash
git add tools/gen_vk_codecs.py tools/ci_linux_check.sh common/generated/vk/ common/include/qiv/gfx/vk_wire_codec.hpp host/tests/test_vulkan_wire_codec.cpp host/tests/CMakeLists.txt guest/tests/linux_vk_pcache_test.cpp
git commit -m "feat(vk): extend vk.xml hybrid codegen and bounded Vulkan 1.3 wire codec"
```

---

### Task 2: Host `TextureTranscoder` EAC R11/RG11 → BC4/BC5 & Vulkan `VkFormat` Support

**Files:**
- Modify: `host/gfx/texture_transcoder.hpp`
- Modify: `host/gfx/texture_transcoder.cpp`
- Modify: `host/tests/test_texture_transcoder.cpp`

**Interfaces:**
- Consumes: Existing `TextureTranscoder` D3D11 `cs_5_0` pipeline in `host/gfx/texture_transcoder.cpp`.
- Produces:
  - New enum values in `host/gfx/texture_transcoder.hpp`: `CompressedTexFormat::{EacR11Unorm, EacR11Snorm, EacRg11Unorm, EacRg11Snorm}` and `BcTargetFormat::{Bc4Unorm, Bc4Snorm, Bc5Unorm, Bc5Snorm}`.
  - `validate_compressed_vk_upload(uint32_t vk_format, uint32_t width, uint32_t height, uint64_t payload_bytes) -> std::expected<CompressedTexPlan, std::string>`.
  - `is_transcodable_compressed_vk_format(uint32_t vk_format) noexcept -> bool`.
  - `bc_target_vk_format(BcTargetFormat fmt) noexcept -> uint32_t` (maps to `VK_FORMAT_BC1_RGB_UNORM_BLOCK`, `BC1_RGB_SRGB`, `BC3_UNORM`, `BC3_SRGB`, `BC4_UNORM`, `BC4_SNORM`, `BC5_UNORM`, `BC5_SNORM`, `BC7_UNORM`, `BC7_SRGB`).

- [ ] **Step 1: Write failing tests in `host/tests/test_texture_transcoder.cpp`**

Add tests covering:
- `validate_compressed_vk_upload` for ETC2 (`VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK`..`ETC2_R8G8B8A8_SRGB_BLOCK`), EAC (`VK_FORMAT_EAC_R11_UNORM_BLOCK`, `EAC_R11_SNORM_BLOCK`, `EAC_R11G11_UNORM_BLOCK`, `EAC_R11G11_SNORM_BLOCK`), and ASTC LDR (`4x4`..`12x12` UNORM/SRGB).
- Non-multiple-of-block dimensions & `1x1` mip tails (`13x17`, `1x1`, `3x5`) validating exact padded block counts & BC byte lengths (Review Focus #4).
- GPU compute transcode of synthetic constant/gradient EAC R11 UNORM/SNORM → BC4 (`8` bytes/block) and EAC RG11 UNORM/SNORM → BC5 (`16` bytes/block), verifying output block byte sizes and `transcoded_count()` / `vram_saved_bytes()` increments.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL with undefined `validate_compressed_vk_upload` and `EacR11Unorm`.

- [ ] **Step 3: Implement EAC R11/RG11 → BC4/BC5 compute shaders and Vulkan format mapping in `host/gfx/texture_transcoder.{hpp,cpp}`**

- Add `EacR11{Unorm,Snorm}` → `Bc4{Unorm,Snorm}` (`8` bytes/4x4 block) and `EacRg11{Unorm,Snorm}` → `Bc5{Unorm,Snorm}` (`16` bytes/4x4 block) to `CompressedTexPlan`, `bc_target_dxgi_format()`, `bc_block_bytes()`, and `bc_target_vk_format()`.
- Implement `CS_EacToBc4` and `CS_EacToBc5` HLSL `cs_5_0` shaders (decoding 64-bit EAC single-channel 11-bit base+multiplier+3-bit-index tables and packing directly into 64-bit BC4 endpoint+3-bit-index blocks, reusing the existing checksummed DXBC disk cache).
- Implement `validate_compressed_vk_upload()` using the same overflow-safe dimension (`1..8192`) and `64 MiB` cap logic as `validate_compressed_upload()`.

- [ ] **Step 4: Run tests to verify pass**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][transcoder]"
```
Expected: All `[gfx][transcoder]` tests PASS (`0` `/W4 /WX` warnings).

- [ ] **Step 5: Commit**

```bash
git add host/gfx/texture_transcoder.hpp host/gfx/texture_transcoder.cpp host/tests/test_texture_transcoder.cpp
git commit -m "feat(gfx): add EAC R11/RG11 to BC4/BC5 GPU transcoding and Vulkan format mapping"
```

---

### Task 3: Cross-Backend Zero-Copy ColorBuffer Bridge & `kAsgFlagVulkanStream` Rejection (`AngleBackend` + `AngleRenderSession`)

**Files:**
- Modify: `host/gfx/angle_backend.hpp`
- Modify: `host/gfx/angle_backend.cpp`
- Modify: `host/gfx/render_thread.cpp`
- Modify: `host/tests/test_angle_backend.cpp`

**Interfaces:**
- Consumes: `AngleBackend::color_buffers_`, `angle_device_`, `angle_context_`, `QivAsgContextHeader::flags`, `VulkanBackend::kAsgFlagVulkanStream`.
- Produces on `qiv::gfx::AngleBackend`:
  - `[[nodiscard]] bool get_color_buffer_dimensions(uint32_t color_buffer, uint32_t& out_w, uint32_t& out_h) const noexcept;`
  - `[[nodiscard]] uint64_t mark_color_buffer_vk_copy_pending(uint32_t color_buffer) noexcept;`
  - `void complete_color_buffer_vk_copy(uint32_t color_buffer, uint64_t ticket) noexcept;`
  - `[[nodiscard]] bool wait_color_buffer_vk_copy(uint32_t color_buffer, uint32_t timeout_ms = 2000u) noexcept;`
  - `[[nodiscard]] bool copy_vulkan_shared_to_color_buffer(uint32_t color_buffer, ID3D11Texture2D* shared_tex, IDXGIKeyedMutex* keyed_mutex, uint64_t ticket) noexcept;` (opens/acquires key `0` on `angle_device_`, runs GPU-VRAM `CopyResource(cb.angle_texture, opened_tex)`, `Flush()`, `ReleaseSync(0)`, and calls `complete_color_buffer_vk_copy()` in a `finally`-style guard; never increments `cpu_readback_count_`).
- Behavior on `AngleRenderSession::run()` (`host/gfx/render_thread.cpp`):
  - Before entering the `emugen` loop, checks `(channel.header()->flags & 1u /* kAsgFlagVulkanStream */) != 0u`; if set, stores `host_error = 95u` (`ENOTSUP`) and `state = QIV_ASG_CTX_STATE_ERROR`, calls `channel.notify_guest()`, and returns immediately.

- [ ] **Step 1: Write failing tests in `host/tests/test_angle_backend.cpp`**

Add tests asserting:
1. Creating an `AngleBackend` ColorBuffer, creating a separate `D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` texture filled with solid RGBA `(0x22, 0xCC, 0x44, 0xFF)`, marking copy pending, verifying `wait_color_buffer_vk_copy()` blocks on another thread until `copy_vulkan_shared_to_color_buffer()` completes, reading back via test staging check to confirm `cb.angle_texture` contains `(0x22, 0xCC, 0x44, 0xFF)` while `angle->cpu_readback_count() == 0`.
2. Calling `complete_color_buffer_vk_copy()` on abort/cancellation unblocks waiters immediately (zero deadlock on `SIGKILL`).
3. Passing a `QivAsgContextHeader` with `flags = 1u` (`kAsgFlagVulkanStream`) into `AngleRenderSession::run()` immediately sets `host_error == 95u` (`ENOTSUP`) and `state == QIV_ASG_CTX_STATE_ERROR` without touching `emugen` (Review Focus #2).

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL with missing `copy_vulkan_shared_to_color_buffer` and `mark_color_buffer_vk_copy_pending`.

- [ ] **Step 3: Implement cross-backend ColorBuffer copy bridge and Vulkan stream rejection**

- In `host/gfx/angle_backend.{hpp,cpp}`: add `vk_copy_ticket_pending` / `vk_copy_ticket_done` fields + `std::condition_variable vk_copy_cv_` guarded by `obj_mutex_`. Note: `copy_vulkan_shared_to_color_buffer()` must acquire `angle_mutex_` before using `angle_context_` (D3D11 immediate context is not thread-safe) and open the shared NT handle on `angle_device_` if `shared_tex` was created on `ui_device_` (or directly `CopyResource` when `shared_tex->GetDevice() == angle_device_`). Call `wait_color_buffer_vk_copy(color_buffer)` before sampling/posting in `post_color_buffer()`, `bind_color_buffer_to_texture()`, and `read_color_buffer()`. On ColorBuffer destruction/teardown, advance `vk_copy_ticket_done = vk_copy_ticket_pending` and `notify_all()`.
- In `host/gfx/render_thread.cpp`: add the `kAsgFlagVulkanStream` guard at the entry of `AngleRenderSession::run()` right before initializing decoders.

- [ ] **Step 4: Run tests to verify pass**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][angle]"
```
Expected: All `[gfx][angle]` tests PASS, `0` warnings.

- [ ] **Step 5: Commit**

```bash
git add host/gfx/angle_backend.hpp host/gfx/angle_backend.cpp host/gfx/render_thread.cpp host/tests/test_angle_backend.cpp
git commit -m "feat(gfx): add zero-copy Vulkan-to-Angle ColorBuffer bridge and reject Vulkan streams in AngleRenderSession"
```

---

### Task 4: Host Per-Session `VulkanResourceTable` & Core Resource/Memory/Pipeline Wire Decoder

**Files:**
- Create: `host/gfx/vulkan_resource_table.hpp`
- Create: `host/gfx/vulkan_resource_table.cpp`
- Create: `host/gfx/vulkan_wire_decoder.hpp`
- Create: `host/gfx/vulkan_wire_decoder.cpp`
- Modify: `host/gfx/CMakeLists.txt`
- Modify: `host/gfx/vulkan_backend.hpp`
- Modify: `host/gfx/vulkan_backend.cpp`
- Modify: `host/tests/test_vulkan_backend.cpp`

**Interfaces:**
- Consumes: `QivVkDispatchTable`, `VkWireReader`/`VkWireWriter`, `QivVkHostCapsPayload`, `QivVkReplyHeader`, `TextureTranscoder`, `AngleBackend` copy bridge (Task 3), `VulkanSyncThread`.
- Produces:
  - `qiv::gfx::VulkanResourceTable`: per-session opaque `uint64_t` → host `Vk*` handle maps (`kMaxPerTypeHandles = 4096u`, `kMaxMappedMemoryBytes = 512 MiB` per session), `TranscodedImageInfo`, `SwapchainBindingInfo` (`uint32_t angle_cb_id`, shared DXGI `ID3D11Texture2D`, `IDXGIKeyedMutex`, `VkImage`, `VkDeviceMemory`), `track_live_handle(+/-1)` synced with `VulkanBackend::live_vk_handles_`, and `destroy_all()` destroying handles in strict reverse dependency order (fences/sync drain → cmd buffers → cmd pools → framebuffers → pipelines → pipeline layouts → descriptor pools/layouts/templates → render passes → image views/samplers/buffer views → images/buffers → device memory → swapchain DXGI bindings → semaphores/events/queries).
  - `qiv::gfx::VulkanWireDecoder`: `dispatch_packet(std::span<const uint8_t> req, std::vector<uint8_t>& out_reply)` handling `QIV_VK_OP_QIV_QUERY_HOST_CAPS`, `vkCreateBuffer`/`DestroyBuffer`/`GetBufferMemoryRequirements`/`2`, `vkCreateBufferView`/`DestroyBufferView`, `vkCreateImage`/`DestroyImage`/`GetImageMemoryRequirements`/`2`, `QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER`, `vkAllocateMemory`/`FreeMemory`/`BindBufferMemory`/`2`/`BindImageMemory`/`2`, `QIV_VK_OP_QIV_MEMORY_UPLOAD`, `QIV_VK_OP_QIV_MEMORY_DOWNLOAD`, `vkCreateImageView`/`DestroyImageView`, `vkCreateSampler`/`DestroySampler`, `vkCreateShaderModule`/`DestroyShaderModule`, `vkCreateDescriptorSetLayout`/`DestroyDescriptorSetLayout`, `vkCreatePipelineLayout`/`DestroyPipelineLayout`, `vkCreateDescriptorPool`/`DestroyDescriptorPool`/`ResetDescriptorPool`, `vkAllocateDescriptorSets`/`FreeDescriptorSets`/`UpdateDescriptorSets`, `vkCreateDescriptorUpdateTemplate`/`DestroyDescriptorUpdateTemplate`/`UpdateDescriptorSetWithTemplate`, `vkCreateRenderPass`/`2`/`DestroyRenderPass`, `vkCreateFramebuffer`/`DestroyFramebuffer`, `vkCreateGraphicsPipelines`/`CreateComputePipelines`/`DestroyPipeline` (using `VulkanBackend`'s persistent `VkPipelineCache`), `vkCreateCommandPool`/`DestroyCommandPool`/`ResetCommandPool`, `vkAllocateCommandBuffers`/`FreeCommandBuffers`, `vkCreateFence`/`DestroyFence`/`ResetFences`/`GetFenceStatus`/`WaitForFences`, `vkCreateSemaphore`/`DestroySemaphore`/`GetSemaphoreCounterValue`/`WaitSemaphores`/`SignalSemaphore`, `vkCreateEvent`/`DestroyEvent`/`SetEvent`/`ResetEvent`/`GetEventStatus`, `vkCreateQueryPool`/`DestroyQueryPool`/`GetQueryPoolResults`/`ResetQueryPool`.

- [ ] **Step 1: Write failing host unit/GPU tests in `host/tests/test_vulkan_backend.cpp`**

Add Catch2 test `[phase7a][vk][resources]` asserting:
1. `QIV_VK_OP_QIV_QUERY_HOST_CAPS` returns `VK_SUCCESS`, `api_version >= VK_API_VERSION_1_1`, valid memory type/heap info, and honest host feature flags.
2. Creating a host-visible `VkBuffer` + `VkDeviceMemory`, uploading 4 KiB via `QIV_VK_OP_QIV_MEMORY_UPLOAD`, downloading via `QIV_VK_OP_QIV_MEMORY_DOWNLOAD`, verifying byte-for-byte equality.
3. Creating a real minimal SPIR-V compute `VkShaderModule` + `VkPipelineLayout` + `VkComputePipeline` (verifying `VkPipelineCache` populated on save).
4. Sending malformed packets (unknown handle ID, out-of-range memory offset+size, exceeding per-session handle cap) returns `VK_ERROR_*` cleanly without crashing or leaking handles (Review Focus #1).
5. Destroying a session without sending `vkDestroy*` (`SIGKILL` simulation) leaves `vk->live_vk_handle_count() == 0` (Review Focus #3).

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL with missing `vulkan_resource_table.hpp` and `vulkan_wire_decoder.hpp`.

- [ ] **Step 3: Implement `VulkanResourceTable`, `VulkanWireDecoder` (Part 1), and enable real host Vulkan 1.2/1.3 features in `VulkanBackend::create()`**

- Update `VulkanBackend::create()` in `host/gfx/vulkan_backend.cpp`: query `vkGetPhysicalDeviceFeatures2` chained with `VkPhysicalDeviceVulkan11Features`, `VkPhysicalDeviceVulkan12Features`, `VkPhysicalDeviceVulkan13Features`, and `VkPhysicalDeviceExtendedDynamicStateFeaturesEXT` / `ExtendedDynamicState2FeaturesEXT` (when present), enable all supported features within our backed set on `vkCreateDevice`, and cache a prebuilt `QivVkHostCapsPayload` on `VulkanBackend::Impl`.
- Implement `host/gfx/vulkan_resource_table.{hpp,cpp}` and `host/gfx/vulkan_wire_decoder.{hpp,cpp}` cleanly, keeping all `Vk*` handle creation/destruction paired with `live_vk_handles_` increments/decrements. Add both `.cpp` files to `host/gfx/CMakeLists.txt`.

- [ ] **Step 4: Run tests to verify pass**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan],[phase7a][vk][resources]"
```
Expected: All `[gfx][vulkan]` and `[phase7a][vk][resources]` tests PASS, `live_vk_handle_count() == 0`, `0` `/W4 /WX` warnings.

- [ ] **Step 5: Commit**

```bash
git add host/gfx/CMakeLists.txt host/gfx/vulkan_resource_table.* host/gfx/vulkan_wire_decoder.* host/gfx/vulkan_backend.* host/tests/test_vulkan_backend.cpp
git commit -m "feat(vk): implement per-session VulkanResourceTable and core Vulkan 1.3 resource/memory/pipeline wire decoder"
```

---

### Task 5: Host Batched Command-Buffer Replay, ASTC/ETC2/EAC Transcode Intercept & Async Swapchain Present

**Files:**
- Modify: `host/gfx/vulkan_wire_decoder.hpp`
- Modify: `host/gfx/vulkan_wire_decoder.cpp`
- Modify: `host/gfx/vulkan_backend.hpp`
- Modify: `host/gfx/vulkan_backend.cpp`
- Modify: `host/tests/test_vulkan_backend.cpp`

**Interfaces:**
- Consumes: `VulkanResourceTable` (Task 4), `TextureTranscoder::transcode_to_bc_bytes()` + `validate_compressed_vk_upload()` (Task 2), `AngleBackend::mark_color_buffer_vk_copy_pending()` / `copy_vulkan_shared_to_color_buffer()` / `wait_color_buffer_vk_copy()` (Task 3), `VulkanSyncThread`.
- Produces:
  - Full `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` replay in `VulkanWireDecoder` covering all graphics, compute, dynamic-rendering (`vkCmdBeginRendering`/`EndRendering`), `synchronization2` (`vkCmdPipelineBarrier2`/`vkCmdSetEvent2`/`vkCmdResetEvent2`/`vkCmdWaitEvents2`), `copyCommands2`, `extendedDynamicState[2]`, MSAA resolve, indirect draw/dispatch (+ count), `VkEvent`, `VkQueryPool`, and secondary command buffers.
  - Transparent ASTC/ETC2/EAC → BC1/BC3/BC4/BC5/BC7 intercept on `vkCmdCopyBufferToImage`/`2` when targeting a transcoded `VkImage` (with transient staging `VkBuffer`/`VkDeviceMemory` tracked and released in the submission completion/abort callback).
  - Async `vkQueueSubmit` / `vkQueueSubmit2` + `QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE` + `QIV_VK_OP_QIV_ACQUIRE_ANDROID_IMAGE` via `VulkanSyncThread` (zero `vkQueueWaitIdle`!).
  - Updated `VulkanAsgSession::run()` streaming length-prefixed request/reply packets (`QivVkReplyHeader` + payload) over `to_host`/`from_host` with bounded chunking so replies `> 1 MiB` (e.g., large `QIV_VK_OP_QIV_MEMORY_DOWNLOAD`) never deadlock the 1 MiB `from_host` ring.
  - Telemetry getters on `VulkanBackend`: `vk_submissions_count()`, `vk_active_sessions_count()`.

- [ ] **Step 1: Write failing end-to-end host GPU Vulkan 1.3 tests in `host/tests/test_vulkan_backend.cpp`**

Add Catch2 test `[phase7a][vk][pipeline]` exercising `VulkanWireDecoder` + `VulkanBackend` + `AngleBackend` together on the real workstation GPU:
1. **Compute shader round-trip:** Compile/create minimal SPIR-V compute pipeline (`buf[i] = buf[i] * 2 + 7`), record `vkCmdBindPipeline` + `vkCmdBindDescriptorSets` + `vkCmdDispatch` via `QIV_VK_OP_QIV_CMD_BUFFER_BLOB`, submit via `vkQueueSubmit`, wait via `vkWaitForFences`, download buffer, assert exact computed integers.
2. **Graphics + Dynamic Rendering + ASTC/EAC Transcode + Zero-Copy Swapchain Present:** Allocate an `AngleBackend` ColorBuffer (`256x256`), bind it via `QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER`, create an ASTC 4x4 + EAC R11 `VkImage` (`13x17` non-multiple-of-4 size to pin Review Focus #4!), upload compressed blocks via `vkCmdCopyBufferToImage`, render a textured full-screen triangle via `vkCmdBeginRendering` (or `VkRenderPass` fallback if host lacks 1.3) + `vkCmdPipelineBarrier2` into the Android ColorBuffer `VkImage`, trigger `QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE`, publish via `AngleBackend::post_color_buffer()`, and assert deterministic rendered non-black pixels, `vk->transcoded_texture_count() >= 2`, `vk->cpu_readback_count() == 0`, `angle->cpu_readback_count() == 0`, and `live_vk_handle_count() == 0` after session teardown (including abort-teardown with pending copy ticket — Review Focus #3).

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL because `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` / `vkQueueSubmit` / `QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE` are not yet implemented.

- [ ] **Step 3: Implement command-buffer replay, compressed upload transcoding, async swapchain present, and `VulkanAsgSession` framing**

- In `VulkanWireDecoder`: implement `replay_command_buffer_blob()` dispatching every encoded `vkCmd*` opcode cleanly, intercepting `vkCmdCopyBufferToImage`/`2` for transcoded images (`TextureTranscoder::transcode_to_bc_bytes()`), and handling `vkQueueSubmit`/`vkQueueSubmit2` by creating a host completion fence (or wrapping the caller's fence) submitted to `VulkanSyncThread` so any swapchain `VkImage` touched in that submission acquires/releases `VkWin32KeyedMutexAcquireReleaseInfoKHR` (key `0`) and triggers `AngleBackend::copy_vulkan_shared_to_color_buffer()` on completion (or `complete_color_buffer_vk_copy()` on abort!).
- In `VulkanAsgSession::run()` (`host/gfx/vulkan_backend.cpp`): reuse the existing `VulkanBackend::create_session_factory(AngleBackend* angle_fallback)` signature, passing `angle_fallback` into `VulkanAsgSession` and `VulkanWireDecoder` for the swapchain ColorBuffer bridge; stream replies in chunks fitting `from_host` ring capacity with Dekker wakeup so `> 1 MiB` downloads never stall.

- [ ] **Step 4: Run tests to verify pass**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan],[phase7a][vk]"
```
Expected: All `[gfx][vulkan]` and `[phase7a][vk]` tests PASS, `0` warnings, `live_vk_handle_count() == 0`.

- [ ] **Step 5: Commit**

```bash
git add host/gfx/vulkan_wire_decoder.* host/gfx/vulkan_backend.* host/tests/test_vulkan_backend.cpp
git commit -m "feat(vk): implement batched Vulkan 1.3 command replay, ASTC/EAC transcoding, and async zero-copy swapchain present"
```

---

### Task 6: Guest Vulkan 1.3 ICD (`guest/android/hardware/qiv/vulkan/`) — ASG Transport, Command Recorder, Shadow Memory & Full Entrypoints

**Files:**
- Create: `guest/android/hardware/qiv/vulkan/vk_asg_transport.hpp`
- Create: `guest/android/hardware/qiv/vulkan/vk_asg_transport.cpp`
- Create: `guest/android/hardware/qiv/vulkan/vk_cmd_recorder.hpp`
- Create: `guest/android/hardware/qiv/vulkan/vk_cmd_recorder.cpp`
- Modify: `guest/android/hardware/qiv/vulkan/resource_tracker_qiv.hpp`
- Modify: `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp`
- Modify: `guest/android/hardware/qiv/vulkan/Android.bp`
- Modify: `host/tests/CMakeLists.txt`, `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: `common/include/qiv/abi/qiv_asg_abi.h`, `common/include/qiv/gfx/vk_wire_codec.hpp`, `common/generated/vk/vk_qiv_opcodes.h`, `common/generated/vk/vk_qiv_pod_codecs.hpp`, `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp`, `QivGrallocHandle`.
- Produces:
  - `qiv::vk::QivVkConnection`: opens `/dev/qiv_asg` with `flags = 1u` (`kAsgFlagVulkanStream`), maps 4 MiB slot, sends chunked wire requests and reads `QivVkReplyHeader` + chunked reply payloads cleanly; returns `false` on `host_error == ENOTSUP` (ANGLE/WARP mode).
  - `qiv::vk::QivVkCmdRecorder`: portable C++23 command encoder (testable on both Windows host tests and Android guest!) packing all ~60 `vkCmd*` commands into a single `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` byte buffer.
  - `qiv::vk::GuestPrivateDataStore`: thread-safe guest-local `VkPrivateDataSlot` map (`create_slot`, `destroy_slot`, `set_data`, `get_data` — zero wire overhead).
  - `qiv::vk::build_honest_device_extensions(const QivVkHostCapsPayload&)`: returns strictly the extension list backed by both `vulkan.qiv.so` and the queried host caps (never advertising `VK_ANDROID_external_memory_android_hardware_buffer` or `VK_KHR_sampler_ycbcr_conversion`).
  - Complete `vulkan.qiv.so` ICD implementing all ~95 Vulkan 1.0–1.3 entrypoints, guest shadow `mmap` memory mapping with coherent pre-submit dirty upload + post-wait download, and `VK_ANDROID_native_buffer` (`vkAcquireImageANDROID` / `vkQueueSignalReleaseImageANDROID` returning `*pNativeFenceFd = -1`).

- [ ] **Step 1: Write failing unit tests in `host/tests/test_android_hal_logic.cpp`**

Add Catch2 tests `[hal][vulkan]` asserting:
1. `QivVkCmdRecorder` encodes `vkCmdBeginRendering`, `vkCmdBindPipeline`, `vkCmdBindDescriptorSets`, `vkCmdSetCullMode`, `vkCmdDraw`, `vkCmdCopyBufferToImage2`, `vkCmdPipelineBarrier2`, and `vkCmdEndRendering` into a valid `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` readable by `VkWireReader`.
2. `GuestPrivateDataStore` stores, overwrites, retrieves (`0` if unset), and cleans up slots across object types (`VK_OBJECT_TYPE_BUFFER`, `VK_OBJECT_TYPE_IMAGE`).
3. `build_honest_device_extensions(caps)` omits `VK_KHR_dynamic_rendering` / `VK_KHR_synchronization2` / `VK_KHR_timeline_semaphore` when the corresponding host cap bit is `0`, includes them when `1`, and NEVER includes `VK_ANDROID_external_memory_android_hardware_buffer` or `VK_KHR_sampler_ycbcr_conversion`.
4. When `QivVkHostCapsPayload` indicates host Vulkan unavailable (`api_version == 0`), `qiv::vk::has_usable_host_vulkan(caps)` returns `false` (driving `0` physical devices fallback in `vulkan.qiv.so` — Review Focus #2).

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL with missing `QivVkCmdRecorder` and `GuestPrivateDataStore`.

- [ ] **Step 3: Implement `vk_asg_transport`, `vk_cmd_recorder`, `resource_tracker_qiv.hpp` helpers, and full `vulkan_qiv_icd.cpp`**

- Keep `vk_cmd_recorder.{hpp,cpp}` and `resource_tracker_qiv.hpp` strictly portable standard C++23 (no Android-only headers) and add `${CMAKE_SOURCE_DIR}/guest/android/hardware/qiv/vulkan/vk_cmd_recorder.cpp` to `qiv_host_tests` in `host/tests/CMakeLists.txt` so `host/tests/test_android_hal_logic.cpp` compiles and tests them directly under Windows `clang-cl` `/W4 /WX`.
- In `vulkan_qiv_icd.cpp`:
  - Perform `QIV_VK_OP_QIV_QUERY_HOST_CAPS` once inside `vkCreateInstance` (over a short-lived or instance-owned `QivVkConnection`); if connection fails (`ENOTSUP` in `angle`/`software` mode), mark `inst->host_vk_available = false` so `vkEnumeratePhysicalDevices` cleanly reports `0` devices and `vkCreateDevice` returns `VK_ERROR_INCOMPATIBLE_DRIVER`.
  - Keep existing 4-tier Adreno (`540/640/740/840`) and Default (`0x1AE0`/`0xC0DE`) `vendorID`/`deviceID`/`deviceName` identity logic intact, while populating `VkPhysicalDeviceProperties2` (`Vulkan11/12/13Properties`), `VkPhysicalDeviceFeatures2` (`Vulkan11/12/13Features`, `ExtendedDynamicState[2]FeaturesEXT`, `InlineUniformBlockFeatures`), and `VkPhysicalDeviceFormatProperties` (including RGBA/BGRA/SRGB/depth-stencil/float/integer + ETC2/EAC/ASTC) strictly from queried host caps.
  - Implement shadow `mmap` memory allocations for Type 1 (`HOST_VISIBLE | HOST_COHERENT`), flushing mapped coherent ranges automatically prior to `vkQueueSubmit`/`vkQueueSubmit2` and downloading mapped coherent ranges after `vkWaitForFences`/`vkWaitSemaphores`/`vkDeviceWaitIdle`/`vkInvalidateMappedMemoryRanges`.
  - Update `guest/android/hardware/qiv/vulkan/Android.bp` to compile `vk_asg_transport.cpp`, `vk_cmd_recorder.cpp`, and `vulkan_qiv_icd.cpp` with `-Wall -Wextra -Werror` and include `hardware/qiv/common/include` + `hardware/qiv/common/generated/vk`.

- [ ] **Step 4: Run host tests & hygiene check**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][vulkan]"
wsl.exe -d Ubuntu -- python3 /mnt/j/DevDrive/QivPlayer/tools/check_hygiene.py
```
Expected: All `[hal][vulkan]` tests PASS, `0` warnings, hygiene PASS.

- [ ] **Step 5: Commit**

```bash
git add guest/android/hardware/qiv/vulkan/ host/tests/test_android_hal_logic.cpp host/tests/CMakeLists.txt
git commit -m "feat(vk): implement full guest Vulkan 1.3 ICD over qiv_asg with batched recorder and shadow memory"
```

---

### Task 7: Host Renderer Settings UI & Vulkan 1.3 Telemetry Polish (Option 2A)

**Files:**
- Modify: `host/shell/telemetry.hpp`
- Modify: `host/shell/imgui_overlay.cpp`
- Modify: `host/app/main.cpp`
- Modify: `host/tests/test_fluent_shell.cpp`

**Interfaces:**
- Consumes: `VulkanBackend::vk_submissions_count()`, `VulkanBackend::vk_active_sessions_count()`, `VulkanBackend::transcoded_vram_saved_bytes()`, `VulkanBackend::pipeline_cache_loaded()`, existing `classify_dxgi_adapter_for_auto()` (unchanged per Option 2A!).
- Produces:
  - New telemetry fields in `qiv::shell::GfxTelemetry` (`host/shell/telemetry.hpp`): `uint64_t vk_submissions = 0ULL`, `uint32_t vk_active_sessions = 0u`.
  - Updated `Performance -> Graphics Rendering Mode` UI labels in `host/shell/imgui_overlay.cpp`: `"Auto — Vulkan (Recommended)"`, `"Vulkan"`, `"DirectX 11 (ANGLE)"`, `"Software (WARP)"` (still mapping to exact JSON values `"auto"`, `"vulkan"`, `"angle"`, `"software"` for 100% `instance.json` backward compatibility).
  - Updated F2 telemetry HUD displaying `Vulkan 1.3 Active | Submits: <N> | Sessions: <M> | VkCache: Warm/Cold`.

- [ ] **Step 1: Write failing tests in `host/tests/test_fluent_shell.cpp`**

Add assertions verifying `GfxTelemetry` tracks `vk_submissions` & `vk_active_sessions`, the Settings UI renders cleanly with the updated Graphics Rendering Mode labels without altering persisted `"auto"`/`"vulkan"`/`"angle"`/`"software"` keys, and existing `[phase6f]` + `[telemetry]` classifier tests remain untouched and green.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL with missing `GfxTelemetry::vk_submissions`.

- [ ] **Step 3: Wire telemetry fields and update Settings UI / F2 HUD in `host/shell/telemetry.hpp`, `host/shell/imgui_overlay.cpp`, and `host/app/main.cpp`**

- Populate `state.gfx.vk_submissions` and `state.gfx.vk_active_sessions` in `host/app/main.cpp` whenever `vk_backend != nullptr`.
- Update `kGfxLabels` and F2 telemetry panel in `host/shell/imgui_overlay.cpp`. Do NOT alter `classify_dxgi_adapter_for_auto()` or `LowRamLaptop::prefer_angle_auto`.

- [ ] **Step 4: Run tests to verify pass**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell],[phase6f],[telemetry]"
```
Expected: All `[shell]`, `[phase6f]`, and `[telemetry]` tests PASS, `0` warnings.

- [ ] **Step 5: Commit**

```bash
git add host/shell/telemetry.hpp host/shell/imgui_overlay.cpp host/app/main.cpp host/tests/test_fluent_shell.cpp
git commit -m "feat(ui): polish Vulkan-default renderer labels and live Vulkan 1.3 telemetry HUD"
```

---

### Task 8: Digitalis ARM64 Hardening — Silence Hot-Path `logd`, Remove Duplicate `binfmt_misc` & Real Hot-PC Gear-2 `qiv_pcache`

**Files:**
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc`
- Modify: `guest/android/patches/digitalis/qiv_pcache.hpp`
- Modify: `guest/android/patches/digitalis/apply_digitalis_patches.sh`
- Modify: `guest/android/patches/digitalis/README.md`
- Modify: `guest/tests/linux_vk_pcache_test.cpp`
- Modify: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: Digitalis `frameworks/libs/binary_translation/native_bridge/native_bridge.cc` and `runtime/arm64/translator_x86_64.cc`.
- Produces in `guest/android/patches/digitalis/qiv_pcache.hpp`:
  - `kPcacheVersion = 2u`, `kMaxPcacheEntriesPerLib = 4096u`, `kPcacheFlagHotGear2 = 1u`.
  - Pure portable `qiv::pcache::HotPcRegistry` (testable on host Windows + Linux ASan/UBSan!):
    - `register_library(std::string_view path, uint64_t base_addr, uint64_t end_addr, uint64_t fingerprint, const std::vector<PcacheEntry>& loaded_entries)`
    - `[[nodiscard]] bool is_known_hot_pc(uint64_t guest_pc) noexcept` (resolves `guest_pc - base_addr` against loaded hot offsets regardless of ASLR load base!)
    - `[[nodiscard]] bool record_hot_pc(uint64_t guest_pc, std::vector<PcacheEntry>* out_flush_snapshot = nullptr)` (records `guest_pc - base_addr` deduplicated up to `4096` entries; triggers atomic flush every `64` new entries)
    - `[[nodiscard]] uint64_t warm_promotion_count() const noexcept`
  - Android runtime entrypoints (`#ifdef __ANDROID__`): `on_guest_library_loaded(const char* libpath, uint64_t base_addr, uint64_t size_bytes)`, `is_known_hot_pc(uint64_t pc)`, `record_hot_pc(uint64_t pc)`, `flush_all_dirty_profiles()` (registered via `std::atexit`, spawning `0` threads).
- Idempotent hooks in `guest/android/patches/digitalis/apply_digitalis_patches.sh`:
  - Gate `berberis: dispatch#...`, `berberis: trans#...`, and `berberis: interp#...` in `runtime/arm64/translator_x86_64.cc` behind `if (IsConfigFlagSet(kVerboseTranslation))`.
  - Wire `qiv::pcache::is_known_hot_pc(pc)` into `TranslateRegion<TranslationGear::kFirst>` (promoting straight to `TryHeavyOptimizeAndInstallRegion(pc)` with existing LiteTranslator fallback on bail) and `qiv::pcache::record_hot_pc(state->cpu.insn_addr)` into `berberis_HandleLiteCounterThresholdReached`.

- [ ] **Step 1: Write failing unit + Linux ASan/UBSan tests in `host/tests/test_android_hal_logic.cpp` and `guest/tests/linux_vk_pcache_test.cpp`**

Add tests asserting (Review Focus #5):
1. `HotPcRegistry` records promoted guest PCs at ASLR base `0x7000'0000`, serializes v2 `.pcache` blob, reloads it in a fresh registry at a **different** ASLR base `0x7F00'0000`, and `is_known_hot_pc(0x7F00'0000 + offset)` returns `true` while unknown offsets return `false`.
2. Stale v1 `.pcache` header (`version == 1`) and bitflipped v2 payloads both return `PcacheLoadStatus::Corrupt` so runtime unlinks and regenerates cleanly.
3. Recording `> 4096` unique hot PCs cleanly clamps at `kMaxPcacheEntriesPerLib` with zero OOB/UB.
4. `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc` does not contain duplicate `mount binfmt_misc`.
5. Extend `guest/tests/linux_vk_pcache_test.cpp` (already wired into `tools/ci_linux_check.sh` in Task 1) with `qiv_pcache.hpp` v2 Hot-PC registry & ASLR/corruption tests under Clang ASan+UBSan.

- [ ] **Step 2: Run tests to verify failure**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
```
Expected: FAIL with missing `HotPcRegistry` and `kPcacheVersion == 2u`.

- [ ] **Step 3: Implement Digitalis `qiv_pcache.hpp` v2, `apply_digitalis_patches.sh` updates, and `init.qivplayer.system_ext.rc` cleanup**

- Remove lines 48–49 (`mount binfmt_misc ...`) from `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc`.
- Implement `HotPcRegistry` and Android `dl_iterate_phdr` base-range discovery in `guest/android/patches/digitalis/qiv_pcache.hpp` (pure LF, `PolyForm-Noncommercial-1.0.0` SPDX, `0` background threads, atomic `O_EXCL | O_NOFOLLOW` temp + `rename()`).
- Update `guest/android/patches/digitalis/apply_digitalis_patches.sh` (using unique patch markers `QIV_DIGITALIS_LOG_GATE_V1` and `QIV_OPENBOOK_PCACHE_V2_HOOK` so re-running the script is 100% idempotent) and update `guest/android/patches/digitalis/README.md`.

- [ ] **Step 4: Run Windows tests & full Linux CI (`tools/ci_linux_check.sh`)**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][pcache]"
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh"
```
Expected: `[hal][pcache]` PASS, `tools/ci_linux_check.sh` ALL CHECKS PASSED (including ShellCheck on `apply_digitalis_patches.sh` and Clang ASan+UBSan on `linux_vk_pcache_test.cpp`).

- [ ] **Step 5: Commit**

```bash
git add guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc guest/android/patches/digitalis/ guest/tests/linux_vk_pcache_test.cpp host/tests/test_android_hal_logic.cpp
git commit -m "feat(digitalis): silence hot-path logd, remove duplicate binfmt_misc, and upgrade qiv_pcache to Hot-PC Gear-2 profile"
```

---

### Task 9: Pure-Vulkan 1.3 3D + Compute + ASTC/EAC Verification APK (`QivVk3DTestApk`) & AOSP 16 Image Rebuild

**Files:**
- Create: `guest/tests/qiv_vk3d_test_apk/Android.bp`
- Create: `guest/tests/qiv_vk3d_test_apk/AndroidManifest.xml`
- Create: `guest/tests/qiv_vk3d_test_apk/jni/main.cpp`
- Modify: `tools/build_aosp16.sh`

**Interfaces:**
- Consumes: Android `libvulkan.so` → `vulkan.qiv.so`, `ANativeActivity`, Digitalis `libberberis_proxy_libvulkan.so` (for the `arm64-v8a` repackaged APK).
- Produces:
  - Staged `..\qiv-deps\stage\aosp16\qiv_vk3d_x86_64.apk` (native `x86_64`, zero EGL/GLES) and `..\qiv-deps\stage\aosp16\qiv_vk3d_arm64.apk` (strictly `arm64-v8a`-only, stripped of `lib/x86_64/*`, aligned + signed).
  - Deterministic logcat markers from `QivVk3DTest`:
    - `QIV_VK3D_CAPS api=<maj>.<min> dyn_render=<0|1> sync2=<0|1> etc2=<0|1> astc=<0|1>`
    - `QIV_VK3D_COMPUTE_OK sum=<expected>`
    - `QIV_VK3D_HOTLOOP_OK sum=<expected>` (runs >2,000 iterations of an ARM64 computational kernel to deterministically cross Berberis's `kGearSwitchThreshold = 1000` Gear-2 promotion!)
    - `QIV_VK3D_READY arch=<x86_64|arm64-v8a> frames=<N>`
  - Renders a distinct deterministic high-contrast cyan/magenta textured 3D split frame purely via Vulkan 1.3 (`VkSwapchainKHR`, SPIR-V vertex/fragment shaders sampling an uploaded ASTC 4x4 texture + depth buffer, using `vkCmdBeginRendering` + `vkCmdPipelineBarrier2` when host advertises 1.3, falling back to `VkRenderPass` otherwise).

- [ ] **Step 1: Create `guest/tests/qiv_vk3d_test_apk/` (`Android.bp`, `AndroidManifest.xml`, `jni/main.cpp`)**

- Mark `libqiv_vk3d_test` `native_bridge_supported: true` in `Android.bp` (mirroring `guest/tests/qiv_arm64_game_apk/Android.bp`) and use `dlopen("libvulkan.so")` / `dlsym` (just like `QivArm64GameApk`) so the APK works identically on native `x86_64` and `arm64-v8a` via Digitalis.
- Embed minimal pre-validated SPIR-V binary `uint32_t[]` arrays (vertex shader, fragment shader sampling a `sampler2D` ASTC texture, and compute shader doubling a `uint32_t[64]` SSBO) directly in `jni/main.cpp`.

- [ ] **Step 2: Wire `QivVk3DTestApk` staging into `tools/build_aosp16.sh`**

- Sync `guest/tests/qiv_vk3d_test_apk/` into `${AOSP_SRC}/packages/apps/QivVk3DTestApk/`, add `QivVk3DTestApk` and `libqiv_vk3d_test.native_bridge` to `BUILD_TARGETS`, and stage both `qiv_vk3d_x86_64.apk` and strictly `arm64-v8a`-only `qiv_vk3d_arm64.apk` into `${STAGE_DIR}`.

- [ ] **Step 3: Rebuild AOSP 16 system/vendor/ramdisk images & APKs in WSL2 Docker**

Run:
```powershell
wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh && bash tools/build_aosp16.sh -j 12"
```
Expected: `build_aosp16.sh` exits `0`, staging fresh `system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`, `qiv_vk3d_x86_64.apk`, and `qiv_vk3d_arm64.apk` with `0` `su` binaries and `0` SELinux `neverallow` errors.

- [ ] **Step 4: Commit**

```bash
git add guest/tests/qiv_vk3d_test_apk/ tools/build_aosp16.sh
git commit -m "test(vk): add pure-Vulkan 1.3 3D/compute/ASTC test APK (x86_64 + arm64-v8a) and stage in AOSP build"
```

---

### Task 10: Live WHPX Phase 7A Hardware Gate (`[phase7a][hw]`), 5-Mode GPU Non-Regression, Full Local CI & Backlog Sync

**Files:**
- Create: `host/tests/test_phase7a_hw.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Modify: `docs/BETA_STATUS_AND_BACKLOG.md`
- Modify: `README.md`

**Interfaces:**
- Consumes: Staged AOSP 16 images + `qiv_vk3d_x86_64.apk` + `qiv_vk3d_arm64.apk`, isolated temporary copy of `userdata.ext4.img`, `VulkanBackend` + `AngleBackend`, `adb.exe` on `127.0.0.1:<port>`.
- Produces: Automated Catch2 `[phase7a][hw]` hardware gate verifying every single Phase 7A Done Gate invariant end-to-end.

- [ ] **Step 1: Write `host/tests/test_phase7a_hw.cpp` and register it in `host/tests/CMakeLists.txt`**

Verify on an isolated temporary userdata copy (never touching staged `userdata.ext4.img` or `%LOCALAPPDATA%\QivPlayer\instances\*`):
1. Boot AOSP 16 with `VulkanBackend` + `AngleBackend` (`gfx_backend = auto` → Vulkan active).
2. Install & launch `qiv_vk3d_x86_64.apk`: assert `QIV_VK3D_CAPS`, `QIV_VK3D_COMPUTE_OK`, `QIV_VK3D_READY arch=x86_64`, non-black deterministic rendered Vulkan pixels in host DXGI frame (`count_diff(launcher_px, vk_px) > 50000`), `vk->vk_submissions_count() > 0`, `vk->transcoded_texture_count() > 0`, `vk->cpu_readback_count() == 0`, `angle->cpu_readback_count() == 0`. Force-stop (`SIGKILL` path) and assert `vk->vk_active_sessions_count() == 0` (Review Focus #3).
3. Clear `/data/misc/berberis/*.pcache`, install & cold-launch `qiv_vk3d_arm64.apk`: assert `QIV_VK3D_COMPUTE_OK`, `QIV_VK3D_HOTLOOP_OK`, `QIV_VK3D_READY arch=arm64-v8a`, `QIV_PCACHE_POPULATED`, **zero** `berberis: dispatch#` or `berberis: trans#` lines in default logcat, and `zygote64` free of `berberis` threads.
4. Warm-relaunch `qiv_vk3d_arm64.apk`: assert `QIV_PCACHE_HIT` + `QIV_PCACHE_WARM_PROMOTED`. Corrupt `/data/misc/berberis/*.pcache` and relaunch: assert `QIV_PCACHE_CORRUPT_RECOVERED` + `QIV_VK3D_READY` (Review Focus #5).
5. Assert `androidboot.selinux=enforcing` with `0` QivPlayer AVCs (`dmesg`), `ro.adb.secure=1` on `127.0.0.1`, `< 1.0%` idle host CPU, `0` HLT exits, clean stop `< 1000 ms`, `vk->live_vk_handle_count() == 0`.
6. Boot a quick secondary check with `AngleBackend`-only (`--gfx-backend angle`, no `VulkanBackend`): run `qiv_vk3d_x86_64.apk` probe and assert clean `0`-physical-device graceful degradation without host crash or misrouted `emugen` packets (Review Focus #2).

- [ ] **Step 2: Run full local CI + `clang-tidy` + Phase 7A / Phase 5 / Phase 6H live hardware gates**

Run:
```powershell
.\tools\ci-check.ps1 -Quick
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase7a][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase5][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][gpu][hw]"
```
Expected:
- `ci-check.ps1 -Quick` PASS (`0` `/W4 /WX` warnings, Linux CI `5/5 PASS`, all unit CTests PASS).
- `clang-tidy` `0` warnings.
- `[phase7a][hw]`, `[phase5][hw]`, and `[phase6h][gpu][hw]` (all 5 GPU modes + Chromium + Gallery2 + Camera2) PASS with `0` AVCs, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `0` leaked Vulkan handles.
- Verify `%LOCALAPPDATA%\QivPlayer\instances\*` and `..\qiv-deps\stage\aosp16\userdata.ext4.img` untouched.

- [ ] **Step 3: Update `docs/BETA_STATUS_AND_BACKLOG.md` and `README.md`**

Record Phase 7A verified metrics, close Audit Gaps #2/#3/#4 in `docs/BETA_STATUS_AND_BACKLOG.md`, and mark **Phase 7B (`armeabi-v7a` 32-bit ARM binary translation & multilib support)** as the immediate next phase in the roadmap.

- [ ] **Step 4: Commit**

```bash
git add host/tests/test_phase7a_hw.cpp host/tests/CMakeLists.txt docs/BETA_STATUS_AND_BACKLOG.md README.md
git commit -m "test(phase7a): add live WHPX Vulkan 1.3 + ARM64 Digitalis HW gate and update Beta status"
```

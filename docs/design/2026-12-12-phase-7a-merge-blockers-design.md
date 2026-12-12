<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A Merge-Blockers Security & CI Hardening Design (`#6`, `#7`, `#9`, `#14`, `#19`)

**Date:** 2026-12-12  
**Branch:** `feat/phase-7a-vulkan-digitalis` (pre-merge hardening before merging into `main`)  
**Closes / Addresses:** GitHub Issues `#6` (F1 — host Vulkan decoder hardening + fuzzing; medium-term out-of-process GPU sandbox tracked post-7B), `#7` (F2 — branch PR CI/CodeQL + Lavapipe + fuzz CI + `main` protection), `#9` (F4 — dynamic SKU-gated Vulkan feature XMLs + drop unbacked dEQP XMLs + honest `conformanceVersion`), `#14` (F9 — Option A non-stalling app-side present wait, lost-frame failure propagation, `WAIT_ABANDONED`/device-removed handling, accurate docs copy), and `#19` urgent item (remove automated `.github/workflows/preview.yml`, `.github/workflows/release.yml`, and `.github/release.yml` workflows completely — releases will be published manually when needed).

---

## 1. Context & Goal

An independent read-only audit of `feat/phase-7a-vulkan-digitalis` at `65edd0d` identified four merge-blocking gaps before landing Phase 7A on `main`:
1. **Untrusted guest Vulkan input (`#6` / F1):** Because `/dev/qiv_asg` is accessible to Android apps, any app can send raw Vulkan wire packets into `qivplayer.exe`. The host decoder must track object dependencies, enforce bind/copy/fill/indirect/barrier ranges and descriptor-set layouts, validate guest SPIR-V through `spirv-val` with resource limits before driver submission, fail closed on malformed packets, enforce global resource budgets, verify protocol version + opcode-table hash on handshake, and run continuously under `libFuzzer` + ASan/UBSan.
2. **Vulkan present bridge fault/stall isolation (`#14` / F9, Option A):** A slow or failing Vulkan frame must never stall SurfaceFlinger's host render thread or post stale/partial pixels. Waiting on the app's own render-completion fence + shared-texture copy inside `vkQueueSignalReleaseImageANDROID` (bounded, abortable) keeps Phase 7A's **zero Linux kernel changes** constraint while ensuring SurfaceFlinger never blocks on a slow client, while failed copies or `WAIT_ABANDONED`/device-removed errors drop the frame cleanly.
3. **Dynamic SKU-gated Vulkan feature declaration (`#9` / F4):** Static vendor permission XMLs currently advertise Vulkan 1.3 and unbacked `deqp.level-latest` even in ANGLE-only boots, and `fill_driver_properties()` hardcodes `conformanceVersion = {1, 3, 0, 0}`. Moving Vulkan XMLs into `/vendor/etc/permissions/sku_vk/` gated by `androidboot.product.hardware.sku=vk|angle`, removing unbacked dEQP XMLs, and setting `conformanceVersion = {0, 0, 0, 0}` restores strict feature honesty.
4. **Automated CI, CodeQL, Lavapipe & `main` protection (`#7` / F2 + `#19` cron):** Disable the weekly Sunday `preview.yml` cron (`448256173` already disabled on GitHub; remove `schedule:` from `.github/workflows/preview.yml`), guard D3D11 interop hooks under `#ifdef _WIN32` in the Vulkan decoder/replay so `ubuntu-latest` CI runs both Clang `libFuzzer`+ASan/UBSan and real Vulkan 1.3 tests on **Mesa Lavapipe + Khronos validation layers**, then merge via PR with green CI + CodeQL and branch protection on `main`.

---

## 2. Global Constraints (Non-Negotiable)

- **Zero Linux kernel changes** during Phase 7A merge-blocker hardening (Option A for F9; kernel hardening & sync-FD work belong in 7A.5 / post-7B).
- **Zero regressions** to `[phase7a][hw]`, `[phase5][hw]`, `[phase6h][gpu][hw]` (5 GPU modes), `~[hw]` unit tests, `< 1.0%` idle host CPU, `0` HLT exits, `0` presentation CPU readbacks, `0` QivPlayer SELinux AVCs (`androidboot.selinux=enforcing`), `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, and clean `tools/check_hygiene.py` + `tools/ci_linux_check.sh`.
- **100% GMS-free & GPLv3-free** (`SPIRV-Headers` & `SPIRV-Tools` are Apache-2.0; Mesa Lavapipe is CI-only).
- **Never mutate** `%LOCALAPPDATA%\QivPlayer\instances\*` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`, and never kill user-launched `qivplayer.exe` processes.
- **Never reference** third-party commercial emulator brand names in code, tests, or docs.
- **Do not push commits or modify GitHub branch protection** until explicitly confirmed by the user at Task 8.

---

## 3. Architecture Decisions

### 3.1 Protocol Version & Opcode-Table Hash (`QIV_VK_OP_QIV_QUERY_HOST_CAPS`)
- `tools/gen_vk_codecs.py` computes a deterministic 64-bit FNV-1a hash (`QIV_VK_OPCODE_TABLE_HASH`) over every `(opcode_value, symbol_name)` pair in `vk_qiv_opcodes.h` and emits `QIV_VK_WIRE_PROTOCOL_VERSION = 2u`.
- `QivVkHostCapsPayload` bumps `kQivVkHostCapsVersion = 2u` and appends `uint64_t opcode_table_hash`, `uint32_t wire_protocol_version`, `uint32_t caps_reserved0` (`sizeof == 592`, zero padding verified by `has_unique_object_representations_v`).
- `QIV_VK_OP_QIV_QUERY_HOST_CAPS` accepts a 16-byte client handshake `(uint32_t wire_protocol_version, uint32_t reserved, uint64_t opcode_table_hash)`. On mismatch (either host sees mismatched client values or guest sees mismatched host caps), both sides fail closed (`VK_ERROR_INCOMPATIBLE_DRIVER` / `0` physical devices), eliminating silent opcode skew between separately built host binaries and Android images.

### 3.2 Host Vulkan Decoder Hardening (`#6` / F1)
- **Dependency Refcounting & Deferred Safe Destruction:**
  - `MemoryEntry` tracks live bound `BufferEntry` / `ImageEntry` refcounts (`bind_count`). If a guest calls `vkFreeMemory` while `bind_count > 0`, `MemoryEntry::pending_free = true` prevents any further `vkMapMemory`, `vkBind*Memory`, or GPU command usage referencing that memory, and delays host `vkFreeMemory` until the last bound buffer/image is destroyed (safe for compliant apps that free memory immediately before destroying a buffer on teardown, and 100% prevents host driver UAF!).
  - `BufferEntry` (referenced by `BufferViewEntry`) and `ImageEntry` (referenced by `ImageViewEntry`, `FramebufferEntry`, `SwapchainBinding`) follow the same `pending_destroy` + refcount pattern: any subsequent use of a `pending_destroy` object or its child view returns a protocol validation error, and host `vkDestroyBuffer`/`vkDestroyImage` runs automatically when `ref_count` drops to `0` (or during `destroy_all_handles_internal()`).
  - `handle_bind_memory_common` rejects double-binding (`bound_memory_id != 0`), records host `VkMemoryRequirements` (`mem_req_size`, `mem_req_alignment`) at resource creation, and strictly requires `memory_offset % mem_req_alignment == 0` and `memory_offset + mem_req_size <= allocation_size` (overflow-checked).
- **Descriptor-Layout Validation:**
  - `DescriptorSetLayoutEntry` records each binding's `{descriptor_type, descriptor_count}`. `DescriptorSetEntry` retains a shared immutable copy (`std::shared_ptr<const LayoutBindings>`) of its layout so destroying a `VkDescriptorSetLayout` after allocating sets (legal in Vulkan 1.3!) never invalidates layout checks.
  - `handle_update_descriptor_sets` validates every write (`dstBinding` present, `dstArrayElement + descriptorCount <= binding.descriptor_count`, type match, buffer `offset + range <= buffer->size`, alive non-pending-destroy views/samplers, inline UBO byte bounds).
- **Command-Buffer Replay Validation & Atomic Recording:**
  - Every copy, blit, resolve, fill, update, vertex/index bind, indirect draw/dispatch, barrier, and pipeline/descriptor bind validates offsets, strides, counts, mip/layer ranges, alignment, and bind-point compatibility against tracked `VulkanResourceTable` metadata using overflow-safe arithmetic.
  - Any failure mid-`QIV_VK_OP_QIV_CMD_BUFFER_BLOB` calls `vkResetCommandBuffer` (marking `valid_executable = false` and clearing recorded staging) so a partial command buffer can never be submitted.
- **Fail-Closed Session Poisoning & Bounded Teardown + Global Quotas:**
  - Any structural/malformed wire error, unknown opcode, invalid SPIR-V, or bounds/layout violation calls `table.mark_protocol_violation()`, poisoning the decoder (`VK_ERROR_DEVICE_LOST` on all future packets) and signaling `VulkanAsgSession` to terminate the ring cleanly with `QIV_ASG_STATE_ERROR`.
  - `VulkanSessionRegistry` enforces process-wide global caps (`4 GiB` device memory, `1 GiB` mapped memory, `16,384` handles per type) on top of per-session caps.
  - `VulkanResourceTable::destroy_all_handles_internal()` drains only the session's own tracked `last_sync_serial_` via `VulkanSyncThread::wait_for_serial(..., 2000u)` (plus waiting on the session's own active `FenceEntry` handles up to a bounded 2 s deadline) rather than calling device-wide `vkDeviceWaitIdle` under `queue_mutex`, eliminating cross-app teardown hitches.
- **Host SPIR-V Validation (`SPIRV-Tools`):**
  - Fetch pinned Apache-2.0 `SPIRV-Headers` + `SPIRV-Tools` via `FetchContent` (`SPIRV_SKIP_TESTS=ON`, `SPIRV_SKIP_EXECUTABLES=ON`, `SPIRV_WERROR=OFF`).
  - `host/gfx/vulkan_spirv_validator.{hpp,cpp}` validates every guest shader module via `spvValidateWithOptions` with strict universal limits (`max_id_bound = 65536`, `max_control_flow_nesting_depth = 64`, `max_struct_depth = 32`, `max_struct_members = 1024`, `max_local_variables = 8192`, `max_global_variables = 8192`, `max_switch_branches = 1024`, `max_function_args = 128`, `max_access_chain_indexes = 64`, max bytecode size `4 MiB`) before `vkCreateShaderModule` ever sees the bytes.

### 3.3 Non-Stalling Error-Safe Vulkan Present Bridge (`#14` / F9 — Option A)
- `AngleBackend::complete_color_buffer_vk_copy(uint32_t cb, uint64_t ticket, bool copy_ok)` records per-ColorBuffer `last_vk_copy_ok` and increments `dropped_vk_frames_` when `copy_ok == false`. `CopyCompletionGuard` defaults to `copy_ok = false` and only flips to `true` after `CopyResource` + `Flush` + `ReleaseSync` succeed.
- `AngleBackend::copy_vulkan_shared_to_color_buffer()` explicitly checks `AcquireSync(0, 1000)` for `S_OK` vs `WAIT_TIMEOUT` vs `WAIT_ABANDONED` (on `WAIT_ABANDONED`, releases sync if acquired, marks the copy failed, and increments an abandoned/device-lost diagnostic counter) and checks `angle_device_->GetDeviceRemovedReason() != S_OK` to fail cleanly without hanging or corrupting state.
- `AngleBackend::post_color_buffer()` and `bind_color_buffer_to_texture()` check `last_vk_copy_ok`: a failed Vulkan copy drops the frame (returns cleanly without posting stale/partial pixels to the DXGI presenter, preserving the previous valid frame).
- In `handle_signal_release_android_image()`, after submitting the Vulkan-to-shared-texture release barrier and enqueuing the `VulkanSyncThread` D3D11 copy callback, the **app's own ASG session thread** waits in abortable 20 ms slices (up to 2,000 ms) for `ticket_settled` before replying `VK_SUCCESS` to the guest app. Because the copy is already settled before the guest queues the buffer to SurfaceFlinger, a slow Vulkan app blocks only itself and **never** stalls SurfaceFlinger's host render thread or any other app.

### 3.4 Dynamic SKU-Gated Vulkan Features & Honest Conformance (`#9` / F4)
- `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk`:
  - Move `android.hardware.vulkan.{level-1,compute-0,version-1_3}.xml` to `$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk/`.
  - Remove `android.software.vulkan.deqp.level-latest.xml` and `android.software.opengles.deqp.level-latest.xml`.
- `host/app/android_profile.hpp` adds `append_gfx_sku_cmdline(std::string& cmdline, bool vulkan_active)` appending `androidboot.product.hardware.sku=vk` or `androidboot.product.hardware.sku=angle`, wired into `host/app/main.cpp` and live `[hw]` tests.
- `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp` sets `out_conformance = {0u, 0u, 0u, 0u}` until Khronos CTS passes.

### 3.5 Cross-Platform Linux Fuzzing + Mesa Lavapipe CI (`#7` / F2)
- Guard Windows-only D3D11/DXGI/WRL interop members in `vulkan_resource_table.{hpp,cpp}`, `vulkan_wire_decoder.cpp`, and `vulkan_cmd_replay.cpp` under `#ifdef _WIN32` so the exact production decoder, resource table, command replay, and SPIR-V validator compile natively on Linux with Clang-21.
- Add `guest/tests/fuzz_vulkan_wire.cpp` (`LLVMFuzzerTestOneInput` with stateful mock `QivVkDispatchTable` exercising `dispatch_packet` + `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` under `-fsanitize=fuzzer,address,undefined`) and `guest/tests/linux_vk_lavapipe_test.cpp` (real Vulkan 1.3 decoder/replay + negative F1 tests against Mesa Lavapipe + `VK_LAYER_KHRONOS_validation`, failing on any validation error).
- Wire both into `tools/ci_linux_check.sh` and `.github/workflows/ci.yml` (installing `mesa-vulkan-drivers`, `libvulkan-dev`, `vulkan-validationlayers`, `libspirv-tools-dev` on `ubuntu-latest`), expanding `abi_sanitizers` path filters to cover all Vulkan wire/decoder/Digitalis paths.

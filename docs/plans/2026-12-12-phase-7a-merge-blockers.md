<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A Merge-Blockers Security & CI Hardening Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Close all Phase 7A merge blockers (`#6` F1 host Vulkan decoder hardening + SPIR-V validation + fuzzing, `#14` F9 non-stalling error-safe Vulkan present bridge via Option A, `#9` F4 SKU-gated Vulkan feature XMLs + honest `conformanceVersion`, `#7` F2 Linux `libFuzzer` + Mesa Lavapipe CI + PR/CodeQL/`main` protection, and `#19` `preview.yml` cron removal) on `feat/phase-7a-vulkan-digitalis` before merging cleanly to `main`.

**Architecture:** Guard D3D11 swapchain/transcoder hooks under `#ifdef _WIN32` in the host Vulkan decoder/resource-table/replay modules so one single C++23 implementation compiles across Windows `clang-cl` and Linux Clang-21 `libFuzzer` + Mesa Lavapipe CI; integrate Apache-2.0 `SPIRV-Tools` (`spvValidateWithOptions`) for host shader validation; add refcounted dependency tracking, range/layout checks, global quotas, fail-closed session poisoning, and protocol/opcode-hash handshake; switch F9 present waiting to the app's own ASG session thread with explicit failure/device-lost drops; and gate Android Vulkan feature XMLs via `androidboot.product.hardware.sku=vk|angle`.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 / Linux `clang++-21`), CMake + Ninja + `FetchContent` (`SPIRV-Headers`, `SPIRV-Tools`, `Catch2`), Khronos Validation Layers (`VK_LAYER_KHRONOS_validation`), Clang `libFuzzer` + ASan/UBSan, Mesa Lavapipe, AOSP 16 Soong (WSL2 Docker), GitHub Actions CI & CodeQL.

**Spec:** `docs/design/2026-12-12-phase-7a-merge-blockers-design.md`

## Global Constraints

- Zero Linux kernel changes during Phase 7A merge-blocker hardening (Option A for F9; kernel hardening/sync-FD work stays in Phase 7A.5 / post-7B).
- 100% GMS-free & GPLv3-free (`SPIRV-Headers` and `SPIRV-Tools` are Apache-2.0; Mesa Lavapipe is CI-only).
- Never mutate `%LOCALAPPDATA%\QivPlayer\instances\*` or `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`, and never kill user-launched `qivplayer.exe` processes.
- Zero regressions: `androidboot.selinux=enforcing` (`0` QivPlayer AVCs), loopback `127.0.0.1` ADB (`ro.adb.secure=1`), `< 1.0%` idle host CPU, `0` HLT exits, `0` presentation CPU readbacks, `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, clean `tools/check_hygiene.py` & `tools/ci_linux_check.sh`.
- Zero third-party commercial emulator brand names anywhere in code, tests, or docs.
- Do not push commits or change GitHub branch protection until explicitly confirmed by the user in Task 8.

## Review Focus

1. **Out-of-order compliant app teardown (`vkFreeMemory` before `vkDestroyBuffer` / `vkDestroyImageView` after `vkDestroyImage`):** Deferring host free/destroy until refcount hits `0` (while rejecting further GPU/view/map use) must neither UAF the host driver nor break real Vulkan apps that tear down memory before buffers (pinned in Task 2).
2. **Protocol mismatch between host binary and Android image:** Host and guest built from different `vk_qiv_opcodes.h` tables must fail closed at `QIV_VK_OP_QIV_QUERY_HOST_CAPS` with `0` physical devices rather than misdecoding a single opcode (pinned in Task 1).
3. **Malformed mid-blob command buffer + poisoned session:** A bad copy/indirect/barrier inside `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` must reset the command buffer cleanly (never leaving a partial executable CB) and poison the session so subsequent packets fail immediately with `VK_ERROR_DEVICE_LOST` (pinned in Task 3).
4. **Slow or failing Vulkan client under concurrent compositor load:** A 2-second stalled Vulkan frame on session A must block only session A's thread (not SurfaceFlinger or session B), and a failed D3D11 copy / `WAIT_ABANDONED` / device-removed event must drop the frame without posting stale pixels (pinned in Task 5).
5. **ANGLE-only boot feature honesty (`sku=angle` vs `sku=vk`):** `pm list features` inside live Android 16 must report Vulkan 1.3 when `sku=vk` and report zero `android.hardware.vulkan.*` / `deqp.level` features when `sku=angle` (pinned in Tasks 6 & 8).

---

### Task 1: Protocol Version & Opcode-Table Hash Handshake + Remove Automated `preview` & `release` Workflows (`#19` urgent, `#6` F1)

**Files:**
- Delete: `.github/workflows/preview.yml`, `.github/workflows/release.yml`, `.github/release.yml`
- Modify: `README.md` (update CI/CD section to reflect manual release publishing via `tools/package_release.ps1` and CI + CodeQL workflows only)
- Modify: `tools/gen_vk_codecs.py`
- Modify (regenerated): `common/generated/vk/vk_qiv_opcodes.h`
- Modify: `common/include/qiv/gfx/vk_wire_codec.hpp:38-45, 167-237`
- Modify: `host/gfx/vulkan_backend.cpp` (`QivVkHostCapsPayload` population)
- Modify: `host/gfx/vulkan_wire_decoder.cpp:386-395` (`QIV_VK_OP_QIV_QUERY_HOST_CAPS`)
- Modify: `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp` (`ensure_host_caps`)
- Test: `host/tests/test_vulkan_wire_codec.cpp`, `host/tests/test_vulkan_backend.cpp`, `host/tests/test_android_hal_logic.cpp`, `guest/tests/linux_vk_pcache_test.cpp`

**Interfaces:**
- Consumes: `common/generated/vk/vk_qiv_opcodes.h`, `QivVkHostCapsPayload`, `VkWireReader` / `VkWireWriter`.
- Produces:
  - `QIV_VK_WIRE_PROTOCOL_VERSION` (`2u`) and `QIV_VK_OPCODE_TABLE_HASH` (`uint64_t` 64-bit FNV-1a over sorted `(opcode, name)` pairs) in `common/generated/vk/vk_qiv_opcodes.h`.
  - `qiv::gfx::kQivVkHostCapsVersion = 2u` and fields `uint64_t opcode_table_hash`, `uint32_t wire_protocol_version`, `uint32_t caps_reserved0` on `QivVkHostCapsPayload` (`sizeof == 592u`, `has_unique_object_representations_v == true`).
  - `QIV_VK_OP_QIV_QUERY_HOST_CAPS` request payload `(uint32_t wire_protocol_version, uint32_t reserved, uint64_t opcode_table_hash)` validated on host (`VK_ERROR_INCOMPATIBLE_DRIVER` on mismatch) and verified on guest (`0` physical devices on mismatch).
  - Pure portable helper `qiv::vk::validate_host_caps_handshake(const QivVkHostCapsPayload& hc) noexcept -> bool` in `guest/android/hardware/qiv/vulkan/resource_tracker_qiv.hpp`.

- [ ] **Step 1: Write failing tests for protocol version & opcode-table hash handshake (Review Focus #2)**
  - In `host/tests/test_vulkan_wire_codec.cpp`: assert `QIV_VK_WIRE_PROTOCOL_VERSION == 2u`, `QIV_VK_OPCODE_TABLE_HASH != 0ULL`, `sizeof(QivVkHostCapsPayload) == 592u`, and `std::has_unique_object_representations_v<QivVkHostCapsPayload>`.
  - In `host/tests/test_vulkan_backend.cpp`: send `QIV_VK_OP_QIV_QUERY_HOST_CAPS` with (a) matching `(QIV_VK_WIRE_PROTOCOL_VERSION, 0u, QIV_VK_OPCODE_TABLE_HASH)` -> `VK_SUCCESS` + valid caps, (b) mismatched `wire_protocol_version` -> `VK_ERROR_INCOMPATIBLE_DRIVER`, (c) mismatched `opcode_table_hash` -> `VK_ERROR_INCOMPATIBLE_DRIVER`, (d) empty/truncated payload -> `VK_ERROR_INCOMPATIBLE_DRIVER`.
  - In `host/tests/test_android_hal_logic.cpp` and `guest/tests/linux_vk_pcache_test.cpp`: assert `validate_host_caps_handshake()` accepts matching `struct_version == 2`, `wire_protocol_version == QIV_VK_WIRE_PROTOCOL_VERSION`, `opcode_table_hash == QIV_VK_OPCODE_TABLE_HASH` and rejects any mismatch.
  - Also assert `.github/workflows/preview.yml`, `.github/workflows/release.yml`, and `.github/release.yml` do not exist.

- [ ] **Step 2: Run tests to verify failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors`
  - Expected: FAIL on missing `QIV_VK_WIRE_PROTOCOL_VERSION` / `QIV_VK_OPCODE_TABLE_HASH` / `validate_host_caps_handshake`.

- [ ] **Step 3: Remove automated `preview` & `release` workflows, extend `gen_vk_codecs.py`, regenerate opcodes, and wire handshake across host & guest**
  - Delete `.github/workflows/preview.yml`, `.github/workflows/release.yml`, and `.github/release.yml`, and update `README.md` to state that releases are published manually via `tools/package_release.ps1` (keeping CI & CodeQL active).
  - Update `tools/gen_vk_codecs.py` to hash every `(opcode_value, symbol_name)` pair with 64-bit FNV-1a and emit `QIV_VK_WIRE_PROTOCOL_VERSION` (`2u`) + `QIV_VK_OPCODE_TABLE_HASH` into `common/generated/vk/vk_qiv_opcodes.h`, then run `wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && python3 tools/gen_vk_codecs.py"`.
  - Update `QivVkHostCapsPayload` (`592` bytes, zero padding) in `common/include/qiv/gfx/vk_wire_codec.hpp`, populate `wire_protocol_version` & `opcode_table_hash` in `VulkanBackend::create()`, validate client handshake in `VulkanWireDecoder::handle_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS)`, and send/verify handshake in `vulkan_qiv_icd.cpp` (`ensure_host_caps`) + `resource_tracker_qiv.hpp` (`validate_host_caps_handshake`). Update existing `QIV_VK_OP_QIV_QUERY_HOST_CAPS` test packets in `test_vulkan_backend.cpp` to send the 16-byte handshake.

- [ ] **Step 4: Run verification suite**
  - Run:
    ```powershell
    .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vk_codec],[hal][vulkan],[gfx][vulkan],[phase7a][vk]"
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    python tools/check_hygiene.py
    wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh"
    ```
  - Expected: All tests PASS, `0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, `ci_linux_check.sh` ALL CHECKS PASSED.

- [ ] **Step 5: Commit**
  - `git commit -m "feat(vk): add wire protocol version and opcode-table hash handshake; remove preview and release workflows"`

---

### Task 2: Resource-Table Dependency Tracking, Bind-Range/Alignment Validation, Descriptor-Layout Validation, Bounded Teardown & Global Quotas (`#6` F1 Parts 1, 3, 6)

**Files:**
- Modify: `host/gfx/vulkan_resource_table.hpp`
- Modify: `host/gfx/vulkan_resource_table.cpp`
- Modify: `host/gfx/vulkan_wire_decoder.hpp`
- Modify: `host/gfx/vulkan_wire_decoder.cpp`
- Modify: `host/gfx/vulkan_cmd_replay.cpp` (only `#ifdef _WIN32` portability guards needed here; command validation lands in Task 3)
- Modify: `host/tests/test_vulkan_backend.cpp`

**Interfaces:**
- Consumes: `QivVkDispatchTable`, `VulkanSessionRegistry`, `VulkanResourceTable`, `VulkanWireDecoder`.
- Produces:
  - Platform-portable (`#ifdef _WIN32` around D3D11/DXGI/WRL interop) `vulkan_resource_table.{hpp,cpp}`, `vulkan_wire_decoder.{hpp,cpp}`, `vulkan_cmd_replay.{hpp,cpp}`.
  - Process-wide global budgets on `VulkanSessionRegistry` (`kMaxGlobalMemoryBytes = 4ULL << 30`, `kMaxGlobalMappedBytes = 1ULL << 30`, `kMaxGlobalHandlesPerType = 16384u`, plus atomic acquire/release methods `try_reserve_global_memory`, `release_global_memory`, `try_reserve_global_mapped`, `release_global_mapped`, `try_reserve_global_handle`, `release_global_handle`).
  - Dependency fields on `MemoryEntry` (`bool pending_free`, `uint32_t bind_count`), `BufferEntry` (`uint64_t mem_req_size`, `uint64_t mem_req_alignment`, `uint32_t view_ref_count`, `bool pending_destroy`), `ImageEntry` (`uint64_t mem_req_size`, `uint64_t mem_req_alignment`, `uint64_t bound_memory_id`, `uint64_t bound_memory_offset`, `uint32_t view_ref_count`, `bool pending_destroy`), `ImageViewEntry` (`uint32_t fb_ref_count`, `bool pending_destroy`), `DescriptorSetLayoutEntry` (`std::shared_ptr<const LayoutBindings>`), `DescriptorSetEntry` (`std::shared_ptr<const LayoutBindings>`).
  - Helpers `is_buffer_usable()`, `is_image_usable()`, `is_image_view_usable()`, `release_memory_bind_ref()`, `release_buffer_view_ref()`, `release_image_view_ref()`, `release_fb_view_ref()` that perform deferred host `vkFreeMemory` / `vkDestroyBuffer` / `vkDestroyImage` / `vkDestroyImageView` cleanly when refcounts reach `0`.
  - Bounded per-session drain in `VulkanResourceTable::destroy_all_handles_internal()` (waits on session `last_sync_serial_` via `VulkanSyncThread` + session fences up to 2,000 ms; removes device-wide `vkDeviceWaitIdle` under `queue_mutex`).

- [ ] **Step 1: Write failing mock-dispatch security unit tests in `host/tests/test_vulkan_backend.cpp` (tag `[gfx][vulkan][f1]`, hardware-independent so they run on CI without GPU! Review Focus #1)**
  - Test 1 (`vkFreeMemory` deferred safe teardown): allocate memory -> bind buffer -> `vkFreeMemory` returns `VK_SUCCESS` and defers host `vkFreeMemory` until `vkDestroyBuffer` runs; attempting `vkMapMemory` or binding a second buffer to that `pending_free` memory fails cleanly.
  - Test 2 (Double-bind, alignment, and range overflow): binding an already-bound buffer/image fails; misaligned `memory_offset % alignment != 0` fails; `memory_offset + mem_req_size > allocation_size` (including `UINT64_MAX` wrap) fails.
  - Test 3 (Image/Buffer destroy with live views/framebuffers): destroying buffer while `BufferView` alive or destroying image while `ImageView`/`Framebuffer` alive defers host destroy until child views/framebuffers are destroyed, and rejects creating new views/framebuffers on `pending_destroy` parents.
  - Test 4 (`vkUpdateDescriptorSets` layout validation): writing wrong `descriptorType`, out-of-range `dstBinding`, `dstArrayElement + descriptorCount > binding.descriptorCount`, out-of-bounds buffer range (`offset + range > buffer->size`), or a `pending_destroy` image view fails BEFORE invoking host `vkUpdateDescriptorSets`; valid writes succeed even after the `VkDescriptorSetLayout` handle itself was destroyed.
  - Test 5 (Global quotas across multiple sessions): opening multiple decoders sharing one `VulkanSessionRegistry` hits the global memory / mapped / handle cap cleanly without exceeding budget.
  - Test 6 (Per-session teardown does NOT call device-wide `vkDeviceWaitIdle`): mock `vkDeviceWaitIdle` counter remains `0` across `decoder.destroy_all()`.
  - Also attach a `VkDebugUtilsMessengerEXT` callback in `VulkanBackend::create()` when `VK_LAYER_KHRONOS_validation` is active (tracking `validation_error_count()`) and assert `vk->validation_error_count() == 0` in `test_vulkan_backend.cpp` so any Khronos validation message fails the test automatically (`#6` Verify item 2).

- [ ] **Step 2: Run `[gfx][vulkan][f1]` to verify failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors && .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan][f1]"`
  - Expected: FAIL on all 6 security invariants.

- [ ] **Step 3: Implement dependency refcounting, bind checks, layout validation, global quotas, bounded teardown & `#ifdef _WIN32` portability**
  - Update `host/gfx/vulkan_resource_table.{hpp,cpp}`, `host/gfx/vulkan_wire_decoder.{hpp,cpp}`, and `#ifdef _WIN32` guards in `host/gfx/vulkan_cmd_replay.cpp`.
  - Ensure `destroy_all_handles_internal()` releases all global budget counters cleanly (`0` leaked global bytes/handles on `SIGKILL` or normal teardown) and drains session fences/serials without calling device-wide `vkDeviceWaitIdle`.

- [ ] **Step 4: Run verification suite**
  - Run:
    ```powershell
    .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan][f1]"
    $env:VK_INSTANCE_LAYERS = "VK_LAYER_KHRONOS_validation"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][vulkan],[gfx][vulkan],[phase7a][vk]"
    Remove-Item Env:VK_INSTANCE_LAYERS -ErrorAction SilentlyContinue
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    ```
  - Expected: All `[gfx][vulkan][f1]` and live Vulkan validation-layer tests PASS with `0` validation errors and `0` `clang-tidy` warnings.

- [ ] **Step 5: Commit**
  - `git commit -m "fix(vk): add F1 resource dependency refcounts, bind/descriptor validation, global quotas, and bounded teardown"`

---

### Task 3: Command-Buffer Replay Range/Extent Validation, Atomic Recording & Fail-Closed Session Poisoning (`#6` F1 Parts 2, 5)

**Files:**
- Modify: `host/gfx/vulkan_resource_table.{hpp,cpp}` (`protocol_violated_` flag, `valid_executable` on `CommandBufferEntry`)
- Modify: `host/gfx/vulkan_cmd_replay.cpp` (`replay_single_cmd`, `handle_cmd_buffer_blob`)
- Modify: `host/gfx/vulkan_wire_decoder.{hpp,cpp}` (`session_poisoned()`, fail-closed poisoning on protocol violations)
- Modify: `host/gfx/vulkan_backend.cpp` (`VulkanAsgSession::run` terminates ring with `QIV_ASG_STATE_ERROR` when `decoder->session_poisoned()`)
- Test: `host/tests/test_vulkan_backend.cpp`

**Interfaces:**
- Consumes: Task 2 `BufferEntry::size`, `ImageEntry::{width,height,depth,mip_levels,array_layers}`, `is_buffer_usable()`, `is_image_usable()`, `is_image_view_usable()`.
- Produces:
  - `VulkanResourceTable::mark_protocol_violation() noexcept` and `VulkanResourceTable::protocol_violated() const noexcept -> bool`.
  - `VulkanWireDecoder::session_poisoned() const noexcept -> bool`.
  - `CommandBufferEntry::valid_executable` (set `true` strictly after full `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` succeeds; reset via `vkResetCommandBuffer` on any mid-blob failure).
  - Strict bounds/alignment/bind-point/layout validation across all copy, blit, resolve, fill, update, vertex/index bind, indirect draw/dispatch, barrier, and pipeline/descriptor bind commands in `replay_single_cmd`.

- [ ] **Step 1: Write failing mock-dispatch tests in `host/tests/test_vulkan_backend.cpp` (`[gfx][vulkan][f1_cmd]`, Review Focus #3)**
  - Test copy/fill/update OOB & misalignment (`vkCmdCopyBuffer` `srcOffset + size > buf->size`, `vkCmdCopyBufferToImage` `mipLevel >= mip_levels` / `offset + extent > mip_dim` / `baseArrayLayer + layerCount > array_layers`, `vkCmdFillBuffer` unaligned offset, `vkCmdUpdateBuffer` > 64 KiB or OOB).
  - Test indirect draw/dispatch & vertex/index bind OOB (`vkCmdDrawIndirect` `offset + stride * drawCount > buf->size`, `vkCmdBindVertexBuffers` `offset > buf->size`, `vkCmdPipelineBarrier` invalid layout / OOB subresource range).
  - Test bind-point mismatch (`vkCmdBindPipeline` binding graphics pipeline with `COMPUTE` bind point) and using a `pending_destroy` buffer/image or `pending_free` memory inside a command blob.
  - Test atomic recording + fail-closed poisoning: send a `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` whose 1st command is valid and 2nd command is OOB -> host calls `vkResetCommandBuffer`, `cb.valid_executable == false`, `decoder.session_poisoned() == true`, and any subsequent valid packet on that session returns `VK_ERROR_DEVICE_LOST` without calling host Vulkan.
  - Test normal transient Vulkan errors (e.g., `VK_TIMEOUT` on `vkWaitForFences` or `VK_NOT_READY` on `vkGetFenceStatus`) do **NOT** poison the session!

- [ ] **Step 2: Run `[gfx][vulkan][f1_cmd]` to verify failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors && .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan][f1_cmd]"`
  - Expected: FAIL on unchecked replay ranges & missing session poisoning.

- [ ] **Step 3: Implement command replay validation, atomic CB reset, and fail-closed session poisoning**
  - Add helper `validate_image_subresource_extent(...)`, `validate_buffer_span(...)`, and `is_valid_image_layout(...)` in `host/gfx/vulkan_cmd_replay.cpp`.
  - Validate every command opcode in `replay_single_cmd` before invoking `vk->vkCmd*`, call `vkResetCommandBuffer` + clear staging on any mid-blob failure, and mark `table.mark_protocol_violation()` on malformed packets / bounds / layout / handle violations (never on benign `VK_TIMEOUT` / `VK_NOT_READY` / `VK_SUBOPTIMAL_KHR` / `VK_ERROR_OUT_OF_DEVICE_MEMORY`).
  - Wire `VulkanAsgSession::run()` in `host/gfx/vulkan_backend.cpp` to stop the session cleanly with `QIV_ASG_STATE_ERROR` once `decoder->session_poisoned()`.

- [ ] **Step 4: Run verification suite**
  - Run:
    ```powershell
    .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan][f1_cmd]"
    $env:VK_INSTANCE_LAYERS = "VK_LAYER_KHRONOS_validation"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][vulkan],[gfx][vulkan],[phase7a][vk]"
    Remove-Item Env:VK_INSTANCE_LAYERS -ErrorAction SilentlyContinue
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    ```
  - Expected: All PASS, `0` validation errors, `0` `clang-tidy` warnings.

- [ ] **Step 5: Commit**
  - `git commit -m "fix(vk): validate all command replay ranges, reset partial CBs atomically, and fail-close poisoned sessions"`

---

### Task 4: Host SPIR-V Validation (`SPIRV-Tools` `spvValidateWithOptions` with Limits) (`#6` F1 Part 4)

**Files:**
- Modify: `CMakeLists.txt` (add pinned Apache-2.0 `SPIRV-Headers` + `SPIRV-Tools` via `FetchContent`, `SPIRV_SKIP_TESTS=ON`, `SPIRV_SKIP_EXECUTABLES=ON`, `SPIRV_WERROR=OFF`)
- Create: `host/gfx/vulkan_spirv_validator.hpp`
- Create: `host/gfx/vulkan_spirv_validator.cpp`
- Modify: `host/gfx/CMakeLists.txt` (add `vulkan_spirv_validator.cpp`, link `SPIRV-Tools-static`)
- Modify: `host/gfx/vulkan_wire_decoder.cpp` (`handle_create_shader_module`)
- Test: `host/tests/test_vulkan_backend.cpp`

**Interfaces:**
- Consumes: `SPIRV-Tools-static` (`spirv-tools/libspirv.h`), `VulkanHostServices::host_caps.api_version`.
- Produces:
  - `qiv::gfx::SpirvValidationResult { bool valid = false; std::string diagnostic; };`
  - `[[nodiscard]] SpirvValidationResult validate_guest_spirv(std::span<const uint32_t> words, uint32_t target_vk_api_version) noexcept;`
  - Enforces max bytecode `4 MiB` (`1,048,576` words) and strict `spvValidatorOptionsSetUniversalLimit` caps (`max_id_bound = 65536`, `max_control_flow_nesting_depth = 64`, `max_struct_depth = 32`, `max_struct_members = 1024`, `max_local_variables = 8192`, `max_global_variables = 8192`, `max_switch_branches = 1024`, `max_function_args = 128`, `max_access_chain_indexes = 64`).

- [ ] **Step 1: Write failing SPIR-V validator unit tests in `host/tests/test_vulkan_backend.cpp` (`[gfx][vulkan][f1_spirv]`)**
  - Assert valid SPIR-V modules (minimal compute & graphics shaders matching Phase 7A) pass `validate_guest_spirv()`.
  - Assert malformed SPIR-V (bad magic, truncated instruction, invalid opcode, type mismatch / broken SSA, ID bound > `65536`, bytecode > `4 MiB`) fails `validate_guest_spirv()`, AND via mock-dispatch `handle_create_shader_module` returns `VK_ERROR_INITIALIZATION_FAILED`, poisons the session, and invokes host `vkCreateShaderModule` **0 times**.

- [ ] **Step 2: Run build to verify failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors`
  - Expected: FAIL with missing `gfx/vulkan_spirv_validator.hpp`.

- [ ] **Step 3: Wire pinned `SPIRV-Headers` + `SPIRV-Tools` in `CMakeLists.txt` and implement `vulkan_spirv_validator.{hpp,cpp}`**
  - Pin exact release tags of `KhronosGroup/SPIRV-Headers` and `KhronosGroup/SPIRV-Tools` (Apache-2.0, compatible pair, `GIT_SHALLOW TRUE`) in `CMakeLists.txt`, suppressing warnings on third-party target while keeping `/W4 /WX` strictly on QivPlayer targets.
  - Implement `validate_guest_spirv()` in `host/gfx/vulkan_spirv_validator.{hpp,cpp}` (SPDX header, LF, portable standard C++23 with zero Windows headers so Task 7 compiles it directly on Linux too!) and invoke it in `handle_create_shader_module` before calling `vkCreateShaderModule`.

- [ ] **Step 4: Run verification suite (including `clang-cl-asan` build check + `clang-tidy`)**
  - Run:
    ```powershell
    .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][vulkan][f1_spirv],[gfx][vulkan],[phase7a][vk]"
    .\tools\build.ps1 -Preset clang-cl-asan -Target qiv_host_tests
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    python tools/check_hygiene.py
    ```
  - Expected: Both `relwithdebinfo` (`/W4 /WX`) and `asan` link cleanly, all SPIR-V & Vulkan tests PASS, `0` `clang-tidy` warnings.

- [ ] **Step 5: Commit**
  - `git commit -m "feat(vk): validate all guest SPIR-V shader modules via SPIRV-Tools with resource limits"`

---

### Task 5: F9 (`#14`) Hardened Non-Stalling Vulkan Present Bridge (Option A — Zero Kernel Changes)

**Files:**
- Modify: `host/gfx/angle_backend.hpp`
- Modify: `host/gfx/angle_backend.cpp`
- Modify: `host/gfx/render_thread.cpp`
- Modify: `host/gfx/vulkan_resource_table.cpp`
- Modify: `host/gfx/vulkan_wire_decoder.cpp`
- Modify: `host/gfx/vulkan_cmd_replay.cpp` (`handle_signal_release_android_image`)
- Modify: `host/tests/test_angle_backend.cpp`
- Modify: `host/tests/test_vulkan_backend.cpp`
- Modify: `docs/BETA_STATUS_AND_BACKLOG.md` & `README.md` (`"zero CPU readback"` precision)

**Interfaces:**
- Consumes: `AngleBackend::copy_vulkan_shared_to_color_buffer()`, `VulkanSyncThread`, `handle_signal_release_android_image()`.
- Produces:
  - `enum class VkCopyAcquireStatus { Ok, Timeout, Abandoned, DeviceRemoved, Invalid };`
  - `void AngleBackend::complete_color_buffer_vk_copy(uint32_t color_buffer, uint64_t ticket, bool copy_ok) noexcept;`
  - `[[nodiscard]] bool AngleBackend::consume_color_buffer_vk_copy_ok(uint32_t color_buffer) const noexcept;`
  - `[[nodiscard]] uint64_t AngleBackend::dropped_vk_frames_count() const noexcept;`
  - `[[nodiscard]] VkCopyAcquireStatus AngleBackend::classify_keyed_mutex_acquire(HRESULT acquire_hr, HRESULT device_removed_reason) noexcept;`
  - App-thread bounded wait in `handle_signal_release_android_image()` (waits on `ticket_settled` in abortable 20 ms slices up to 2,000 ms before returning `VK_SUCCESS`, or returns `VK_ERROR_DEVICE_LOST` on device removal / failed copy, so SurfaceFlinger's host render thread never blocks on a slow Vulkan app!).

- [ ] **Step 1: Write failing tests in `host/tests/test_angle_backend.cpp` and `host/tests/test_vulkan_backend.cpp` (`[gfx][angle][f9]`, `[gfx][vulkan][f9]`, Review Focus #4)**
  - Test 1 (Failed copy drops frame): mark CB copy pending -> complete with `copy_ok = false` (or inject failed `copy_vulkan_shared_to_color_buffer` with null/mismatched texture) -> `post_color_buffer()` drops the frame without incrementing presented frames, keeps previous valid frame intact, and increments `dropped_vk_frames_count()`.
  - Test 2 (`WAIT_ABANDONED` & `DXGI_ERROR_DEVICE_REMOVED` classification): unit test `classify_keyed_mutex_acquire(S_OK, S_OK) == Ok`, `(WAIT_TIMEOUT, S_OK) == Timeout`, `(WAIT_ABANDONED, S_OK) == Abandoned`, `(S_OK, DXGI_ERROR_DEVICE_REMOVED) == DeviceRemoved`, and verify `copy_vulkan_shared_to_color_buffer` returns `false` and marks `copy_ok = false` on abandonment/device removal.
  - Test 3 (Slow Vulkan client does not stall compositor / second client): hold a simulated 2-second slow Vulkan copy on session 1's `handle_signal_release_android_image` thread while a second thread posts/presents ColorBuffer 2 through `AngleBackend` — assert session 2 presents >30 frames during session 1's 2 s stall with `< 50 ms` max post latency.

- [ ] **Step 2: Run `[gfx][angle][f9],[gfx][vulkan][f9]` to verify failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors && .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][angle][f9],[gfx][vulkan][f9]"`
  - Expected: FAIL on missing `copy_ok` parameter, `dropped_vk_frames_count`, and `classify_keyed_mutex_acquire`.

- [ ] **Step 3: Implement lost-frame tracking, `WAIT_ABANDONED`/device-removed handling, app-side release wait & docs wording precision**
  - Update `AngleBackend::CopyCompletionGuard` to pass `copy_ok` (`false` unless `CopyResource` + `Flush` + `ReleaseSync` all succeed), explicitly handle `WAIT_ABANDONED` and `GetDeviceRemovedReason()`, drop failed frames cleanly in `post_color_buffer()`, wait for `ticket_settled` in abortable 20 ms slices inside `handle_signal_release_android_image()` on the app's thread, and tighten `"zero-copy swapchain present"` wording to `"zero CPU readback (GPU-to-GPU shared-texture copy)"` in `docs/BETA_STATUS_AND_BACKLOG.md` & `README.md`.

- [ ] **Step 4: Run verification suite**
  - Run:
    ```powershell
    .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[gfx][angle],[gfx][vulkan],[phase7a][vk]"
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    python tools/check_hygiene.py
    ```
  - Expected: All PASS, `0` warnings.

- [ ] **Step 5: Commit**
  - `git commit -m "fix(gfx): drop failed Vulkan copies, handle WAIT_ABANDONED/device-removed, and move present wait to app thread"`

---

### Task 6: F4 (`#9`) Dynamic SKU-Gated Vulkan Feature XMLs, Drop Unbacked dEQP XMLs & Honest `conformanceVersion`

**Files:**
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk:75-81`
- Modify: `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp:641-670` (`fill_driver_properties`)
- Modify: `guest/android/hardware/qiv/vulkan/resource_tracker_qiv.hpp` (extract/verify `fill_driver_properties` helper if shared with unit tests)
- Modify: `host/app/android_profile.hpp` (`append_gfx_sku_cmdline`)
- Modify: `host/app/main.cpp` (pass `androidboot.product.hardware.sku=vk|angle` based on active `VulkanBackend`)
- Modify: `host/tests/test_phase7a_hw.cpp` (pass SKU cmdline in both boots & assert `pm list features` has Vulkan in `vk` boot and ZERO `android.hardware.vulkan.*` / `deqp.level` in `angle` boot!)
- Modify: `host/tests/test_phase5_gaming_stack.cpp` & `host/tests/test_phase6h_hw.cpp` (pass `append_gfx_sku_cmdline` so `sku=vk` / `sku=angle` matches backend!)
- Test: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: `qiv::app::AndroidBootPlan`, `VulkanBackend` presence in `main.cpp` & `[hw]` tests.
- Produces:
  - `void qiv::app::append_gfx_sku_cmdline(std::string& cmdline, bool vulkan_active);` appending `androidboot.product.hardware.sku=vk` or `androidboot.product.hardware.sku=angle` (replacing any prior value cleanly).
  - `/vendor/etc/permissions/sku_vk/android.hardware.vulkan.{level-1,compute,version-1_3}.xml` in `qivplayer_x86_64.mk` (zero static Vulkan XMLs in `/vendor/etc/permissions/`, zero unbacked `deqp.level` XMLs).
  - `VkConformanceVersion{0u, 0u, 0u, 0u}` in `vulkan_qiv_icd.cpp`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_android_hal_logic.cpp` (`[hal][vulkan][f4]`, Review Focus #5)**
  - Assert `qivplayer_x86_64.mk` installs `android.hardware.vulkan.{level-1,compute,version-1_3}.xml` strictly under `etc/permissions/sku_vk/` and contains zero `deqp.level` XML entries.
  - Assert `append_gfx_sku_cmdline(cmd, true)` produces `androidboot.product.hardware.sku=vk`, `append_gfx_sku_cmdline(cmd, false)` produces `androidboot.product.hardware.sku=angle`, and calling it twice replaces cleanly without duplication.
  - Assert driver conformance version helper returns `{0, 0, 0, 0}`.

- [ ] **Step 2: Run build/test to verify failure**
  - Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors && .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][vulkan][f4]"`
  - Expected: FAIL on missing `append_gfx_sku_cmdline`, static Vulkan XML paths, and `{1, 3, 0, 0}` conformance version.

- [ ] **Step 3: Implement SKU-gated permissions, cmdline helper, honest `conformanceVersion`, and live `pm list features` assertions**
  - Update `qivplayer_x86_64.mk`, `vulkan_qiv_icd.cpp`, `resource_tracker_qiv.hpp`, `host/app/android_profile.hpp`, `host/app/main.cpp`, `test_phase7a_hw.cpp`, `test_phase5_gaming_stack.cpp`, and `test_phase6h_hw.cpp`.

- [ ] **Step 4: Run Windows unit build, `clang-tidy` & hygiene**
  - Run:
    ```powershell
    .\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][vulkan],[shell],[telemetry]"
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    python tools/check_hygiene.py
    ```
  - Expected: Full host build (`qivplayer.exe` + `qiv_host_tests.exe`) PASS with `0` warnings, `[hal][vulkan][f4]` PASS, `clang-tidy` `0` warnings.

- [ ] **Step 5: Commit**
  - `git commit -m "fix(vk): gate Vulkan feature XMLs by hardware SKU, drop unbacked dEQP flags, and zero conformanceVersion"`

---

### Task 7: F2 (`#7`) & F1 Fuzzing — Linux `libFuzzer`+ASan/UBSan Harness, Mesa Lavapipe + Validation CI & `.github/workflows/ci.yml`

**Files:**
- Create: `guest/tests/fuzz_vulkan_wire.cpp`
- Create: `guest/tests/linux_vk_lavapipe_test.cpp`
- Modify: `tools/ci_linux_check.sh`
- Modify: `.github/workflows/ci.yml` (`changes` filters + `linux-abi-and-sanitizers` packages/steps)

**Interfaces:**
- Consumes: Task 1–4 `#ifdef _WIN32`-guarded `host/gfx/vulkan_{resource_table,wire_decoder,cmd_replay,spirv_validator}.cpp`, `SPIRV-Tools`, `libvulkan` + Mesa Lavapipe (`lvp_icd.x86_64.json`) + `VK_LAYER_KHRONOS_validation`.
- Produces:
  - `fuzz_vulkan_wire` binary compiled with `clang++-21 -fsanitize=fuzzer,address,undefined` driving `VulkanWireDecoder::dispatch_packet()` + `replay_recorded_cmd_blob()` against a stateful mock `QivVkDispatchTable` (seeded with valid packet corpus + `-runs=20000` / `-max_total_time=15` in CI).
  - `linux_vk_lavapipe_test` binary executing real Vulkan 1.3 compute/graphics/barrier/descriptor/SPIR-V/negative-F1 tests against Mesa Lavapipe with `VK_LAYER_KHRONOS_validation` failing on any validation error (`[Linux VkLavapipe Validation] PASSED` printed in CI log so CI proves Vulkan tests ran, not skipped!).
  - Updated `.github/workflows/ci.yml` installing `mesa-vulkan-drivers libvulkan-dev vulkan-validationlayers libspirv-tools-dev` and covering all Vulkan/Digitalis paths in `abi_sanitizers`.

- [ ] **Step 1: Write `guest/tests/fuzz_vulkan_wire.cpp` and `guest/tests/linux_vk_lavapipe_test.cpp`**
  - `fuzz_vulkan_wire.cpp`: stateful mock `QivVkDispatchTable` that tracks live allocated mock handles in sets and aborts immediately on any double-free, use-after-free, null handle, or leaked handle after `destroy_all()`; feeds fuzzer bytes as sequential wire packets and embedded `QIV_VK_OP_QIV_CMD_BUFFER_BLOB` streams into `VulkanWireDecoder::dispatch_packet()`.
  - `linux_vk_lavapipe_test.cpp`: loads real `libvulkan.so.1` on Mesa Lavapipe (`VK_ICD_FILENAMES`), attaches a `VkDebugUtilsMessengerEXT` with `VK_LAYER_KHRONOS_validation` that sets `validation_error_count > 0` on any warning/error, runs real Vulkan 1.3 shader/buffer/image/compute/graphics replay AND all F1 negative security tests, and asserts `validation_error_count == 0` and `live_vk_handle_count == 0`.

- [ ] **Step 2: Wire into `tools/ci_linux_check.sh` and `.github/workflows/ci.yml`**
  - Add Steps 6/7 in `tools/ci_linux_check.sh` (compiling `fuzz_vulkan_wire` with `-fsanitize=fuzzer,address,undefined` and running a deterministic 20,000-iteration smoke run; compiling and running `linux_vk_lavapipe_test` against `lvp_icd.x86_64.json` + `VK_LAYER_KHRONOS_validation` — note: check whether WSL Ubuntu needs `libspirv-tools-dev` / `vulkan-validationlayers` / `libvulkan-dev` installed locally or builds against FetchContent `SPIRV-Tools`!).
  - Update `.github/workflows/ci.yml` `abi_sanitizers` paths filter to include `common/generated/vk/**`, `host/gfx/vulkan_{resource_table,wire_decoder,cmd_replay,spirv_validator}.*`, and `guest/android/patches/digitalis/**`, and install required packages on `ubuntu-latest`.

- [ ] **Step 3: Run full Linux CI & YAML/ShellCheck validation**
  - Run:
    ```powershell
    wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh"
    python tools/check_hygiene.py
    ```
  - Expected: `ShellCheck OK`, `fuzz_vulkan_wire` 20,000 iterations `0` crashes/leaks/UB, `linux_vk_lavapipe_test` PASS (`0` Khronos validation errors), `[QivPlayer Linux CI] ALL CHECKS PASSED.`

- [ ] **Step 4: Commit**
  - `git commit -m "ci(vk): add libFuzzer+ASan Vulkan decoder fuzzer and Mesa Lavapipe validation gate to Linux CI"`

---

### Task 8: Incremental AOSP 16 Rebuild, Full Live WHPX Verification (`[phase7a][hw]` / `[phase5][hw]` / `[phase6h][gpu][hw]`) & PR/Merge Gate

**Files:**
- Verify (staged out-of-tree): `J:\DevDrive\qiv-deps\stage\aosp16\{system.erofs.img,vendor.erofs.img,android-ramdisk.cpio.gz,qiv_vk3d_x86_64.apk,qiv_vk3d_arm64.apk}`
- Modify: `docs/BETA_STATUS_AND_BACKLOG.md`, `README.md` (final verified metrics + pre-merge hardening summary)

- [ ] **Step 1: Rebuild AOSP 16 incrementally and stage fresh `vendor.erofs.img` / `system.erofs.img`**
  - Run: `wsl.exe -d Ubuntu -- bash -lc "cd /mnt/j/DevDrive/QivPlayer && bash tools/ci_linux_check.sh && bash tools/build_aosp16.sh -j 12"`
  - Expected: Exit `0`, `0` `su` binaries, `0` SELinux `neverallow` errors, `vendor/etc/permissions/sku_vk/android.hardware.vulkan.*.xml` present, zero `deqp.level` XMLs, `userdata.ext4.img` untouched.

- [ ] **Step 2: Run full Windows local CI, `clang-tidy`, Khronos Validation, and all 3 live WHPX hardware gates**
  - Run:
    ```powershell
    .\tools\ci-check.ps1 -Quick
    .\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
    $env:VK_INSTANCE_LAYERS = "VK_LAYER_KHRONOS_validation"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal][vulkan],[gfx][vulkan],[phase7a][vk]"
    Remove-Item Env:VK_INSTANCE_LAYERS -ErrorAction SilentlyContinue
    $env:QIV_REQUIRE_PHASE7A_HW = "1"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase7a][hw]"
    Remove-Item Env:QIV_REQUIRE_PHASE7A_HW -ErrorAction SilentlyContinue
    $env:QIV_REQUIRE_PHASE5_GAMING = "1"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase5][hw]"
    Remove-Item Env:QIV_REQUIRE_PHASE5_GAMING -ErrorAction SilentlyContinue
    $env:QIV_REQUIRE_PHASE6H_HW = "1"
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][gpu][hw]"
    Remove-Item Env:QIV_REQUIRE_PHASE6H_HW -ErrorAction SilentlyContinue
    ```
  - Expected: EVERY gate PASSES with `0` warnings, `0` Khronos validation errors, `0` QivPlayer AVCs, `< 1.0%` idle host CPU, `0` HLT exits, `0` presentation CPU readbacks, `pm list features` clean in `sku=angle` boot and Vulkan 1.3 present in `sku=vk` boot, and `%LOCALAPPDATA%\QivPlayer\instances\*` + `userdata.ext4.img` untouched.

- [ ] **Step 3: Final docs sync & commit**
  - Update `docs/BETA_STATUS_AND_BACKLOG.md` & `README.md` with the final post-hardening numbers (ensuring zero third-party commercial emulator brand names and passing `python tools/check_hygiene.py`).
  - `git commit -m "docs(phase7a): record pre-merge F1/F4/F9/F2 security hardening metrics"`

- [ ] **Step 4: Explicit User Confirmation for GitHub PR, CI/CodeQL Verification, `main` Branch Protection & Merge (`#7` F2)**
  - Pause and confirm with user before executing:
    1. `git push -u origin feat/phase-7a-vulkan-digitalis`
    2. `gh pr create --base main --head feat/phase-7a-vulkan-digitalis ...`
    3. Wait for GitHub Actions `CI Gate` + `CodeQL` green checks on exact HEAD commit.
    4. Enable `main` branch protection requiring PR + `CI Gate` check.
    5. Merge PR cleanly into `main`, sync local `main`, and comment/update `#6`, `#7`, `#9`, `#14`, `#19` as appropriate.

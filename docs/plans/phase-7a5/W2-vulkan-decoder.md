<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W2: Vulkan decoder and present path

**Branch:** `feat/phase-7a5-w2-vulkan`. **Issues:** #6, #9, #14, #23, #24. **Touches guest:** yes.

Read sections 4 to 7 of the design first. The order inside this wave matters: S2.3 before S2.4 and
S2.6, and S2.3 to S2.6 before S2.9. S2.1, S2.2, S2.7 and S2.8 are independent.

W2 is the long wave. Do not cut scope. If S2.5, S2.6 or S2.9 gets too big for one review, split the
story and log the split in `PROGRESS.md`.

Two facts about the base commit that shape this wave:

- `VulkanResourceTable` already keeps the session's `last_sync_serial_`, and teardown already waits
  for it with `wait_for_serial` and falls back to `defer_until_serial`. `retire_swapchain_image` does
  the same for one image. This wave extends that idea to every object. It does not invent a second
  one.
- The portable tests and the fast fuzzer run the decoder with no `VulkanSyncThread` (the submit path
  calls `submit(nullptr)`). In that mode nothing is ever in flight. Tests for S2.3, S2.4 and S2.6
  need a real sync thread, with the mock driver's fence status under the test's control.

### S2.1 Status codes that must not poison a session (#24)

**Files:** Modify `host/gfx/vulkan_wire_decoder.cpp` (`is_benign_vk_result`, the two pipeline create
handlers), the pipeline create reply reader in
`guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp`. Test: `host/tests/test_vulkan_backend.cpp`,
`guest/tests/linux_vk_lavapipe_test.cpp`.

**Why:** `dispatch_packet` poisons the session on every result that `is_benign_vk_result` does not
list. `VK_PIPELINE_COMPILE_REQUIRED` is a success code: an app that sets
`VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT` asks for exactly that answer. Today both
pipeline handlers treat anything other than `VK_SUCCESS` as a failure, destroy the whole batch and
return the code, and the session dies.

**Do:**

- [ ] Failing test first (mock dispatch): `vkCreateGraphicsPipelines` returns
      `VK_PIPELINE_COMPILE_REQUIRED` with element 0 valid and element 1 null.
- [ ] Rule for the list: poison only when the guest broke the protocol or the device is lost. A code
      that the Vulkan specification lists as a normal return of a forwarded command is not that.
- [ ] Add `VK_PIPELINE_COMPILE_REQUIRED`, `VK_ERROR_TOO_MANY_OBJECTS`, `VK_ERROR_FRAGMENTATION` and
      `VK_ERROR_MEMORY_MAP_FAILED`. Confirm that `VK_ERROR_OUT_OF_DATE_KHR` is already there from
      S1.6. Keep `VK_ERROR_DEVICE_LOST`,
      `VK_ERROR_UNKNOWN` and `VK_ERROR_INITIALIZATION_FAILED` poisoning: the decoder uses the last
      two for malformed packets.
- [ ] Pipeline handlers: on `VK_PIPELINE_COMPILE_REQUIRED` keep the pipelines that were created,
      reply with one id per element, and use id 0 for a null element. Never register a null handle.
      Give back the handle reservation for elements that were not created.
- [ ] ICD: read the ids for this result too, and map id 0 to `VK_NULL_HANDLE`.
- [ ] Check that the create flags reach the host. If the decoder strips them, the code cannot occur
      and the test above is the only proof needed. Say which case it is in `PROGRESS.md`.

**Example (not compiled):**

```cpp
const VkResult res = svc.vk->vkCreateGraphicsPipelines(
    svc.device, svc.pipeline_cache, count, cis.data(), nullptr, pipes.data());
const bool partial = (res == VK_PIPELINE_COMPILE_REQUIRED);
if (res != VK_SUCCESS && !partial) {
    destroy_created(pipes);                    // as today
    return make_reply(res, serial);
}
std::vector<uint64_t> ids(count, 0ULL);        // 0 tells the guest "not created"
for (uint32_t idx = 0u; idx < count; ++idx) {
    if (pipes[idx] == VK_NULL_HANDLE) {
        if (!partial) { return roll_back_and_fail(ids, pipes, serial); }   // as today
        continue;
    }
    ids[idx] = table.add_pipeline(/* as today */);
}
VkWireWriter rw;
(void)rw.write_array(ids);
return rw.finish_reply(res, serial);           // VK_SUCCESS or VK_PIPELINE_COMPILE_REQUIRED
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][n4]"`: the reply carries the code and the ids
`{nonzero, 0}`, the session is not poisoned, the next packet succeeds, and the live handle counter
rose by one. `bash tools/ci_linux_check.sh` passes.

**Done when:** no code that the specification documents for a forwarded command ends a session.

### S2.2 Zero host-visible memory (#23)

**Files:** Modify `host/gfx/vulkan_wire_decoder.cpp` (`handle_allocate_memory`).
Test: `host/tests/test_vulkan_backend.cpp`, `guest/tests/linux_vk_lavapipe_test.cpp`.

**Why:** `handle_allocate_memory` maps host-visible memory with `vkMapMemory` and hands the mapping
to the guest as it is. A driver recycles its heaps inside one process, and every session lives in
the VMM process. An app can read what another session, or the host, left behind.

**Do:**

- [ ] Failing test first (mock dispatch): `vkMapMemory` returns a buffer filled with `0xAA`. After
      the allocate packet, a download of the whole range must return zeros.
- [ ] Zero the mapping right after a successful map, for the size that was passed to
      `vkAllocateMemory`. Compute `host_coherent` before this block and flush the range when the
      memory type is not coherent.
- [ ] Lavapipe test: session A writes a pattern and frees. Session B allocates the same size and
      type and reads zeros. Lavapipe may hand out fresh pages anyway, so this test can pass without
      the fix. The mock test is the one that must go red first.
- [ ] Device-local memory cannot be zeroed this way. An app can still copy a fresh image into a
      mapped buffer and read stale contents. Do not try to fix that here. Confirm that item 2 of
      `FOLLOW-UPS.md` describes it and that S2.10 carries it into the GPU process design.
- [ ] Measure one 256 MiB allocation before and after and put the two numbers in the pull request.
      The session cap on mapped bytes bounds the worst case.

**Example (not compiled):**

```cpp
void* mapped_ptr = nullptr;
if (host_visible) {
    const VkResult map_res =
        svc.vk->vkMapMemory(svc.device, mem, 0u, VK_WHOLE_SIZE, 0u, &mapped_ptr);
    if (map_res != VK_SUCCESS || mapped_ptr == nullptr) { /* as today */ }
    // The guest reads this mapping directly. Nothing from an earlier owner may be in it.
    std::memset(mapped_ptr, 0, static_cast<size_t>(ai.allocationSize));
    if (!host_coherent && svc.vk->vkFlushMappedMemoryRanges != nullptr) {
        const VkMappedMemoryRange range{
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = mem, .offset = 0u, .size = VK_WHOLE_SIZE};
        (void)svc.vk->vkFlushMappedMemoryRanges(svc.device, 1u, &range);
    }
}
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][n3]"` and `bash tools/ci_linux_check.sh`.

**Done when:** a new host-visible allocation always reads as zeros, with a test that failed before
the change.

### S2.3 Last-use serials and the retire queue (#6)

**Files:** Create `host/gfx/vulkan_retire_queue.hpp`. Modify `host/gfx/vulkan_resource_table.hpp`
and `.cpp` (entry structs, `destroy_native_handles`), `host/gfx/vulkan_cmd_replay.cpp` (the submit
path, next to where the session's sync serial is noted), `host/gfx/vulkan_wire_decoder.cpp`
(`handle_simple_destroy`, the destroy and free handlers that use `pending_destroy` and
`pending_free`, the top of `dispatch_packet`). Test: `host/tests/test_vulkan_backend.cpp`,
`guest/tests/linux_vk_lavapipe_test.cpp`.

**Why:** `recorded_resources_live` refuses to submit a command buffer that references a destroyed
object. Nothing covers the time after the submit. `handle_simple_destroy` calls the driver's destroy
function at once, so an app that submits and then destroys makes the GPU read freed objects inside
the VMM process.

**Do:**

- [ ] Verify `completed_serial()` ordering under real locking: `vulkan_sync_thread.hpp` states that
      callers hold the native queue mutex across `submit_fence`, and `vulkan_backend.cpp` assigns
      the serial and submits under `queue_mutex`, while two call sites in `vulkan_cmd_replay.cpp`
      pass serial `0`. Check which lock those two call sites hold and where their serial is set.
      Prove reachability with a failing two-thread test through the real call paths: if it fails,
      switch `completed_serial()` to a contiguous watermark; if it cannot fail, keep the code, make
      the lock contract checkable, and keep the test. State in the PR whether any exposure is GPU
      work still running or only a host callback that has not run yet.
- [ ] Failing tests first, with a real `VulkanSyncThread` over the mock dispatch:
      (1) submit a command buffer that uses buffer B, keep its fence unsignalled, destroy B: the
      mock driver's destroy must not have run, and a lookup of B's id must fail;
      (2) signal the fence and send any packet: destroy ran exactly once and the counters are back;
      (3) the same for an object reached only through a descriptor set slot;
      (4) the same for a parent whose child was in flight (buffer under a buffer view, image under
      an image view, memory under a buffer).
- [ ] Add `uint64_t last_use_serial` to every entry type that a command buffer can reference or own.
- [ ] `stamp_last_use`: after a successful submit, stamp every recorded resource of every submitted
      command buffer, including the ones in `executed_secondary_cbs`. For a descriptor set also
      stamp its pool and the sampler, image view, buffer and buffer view in each slot. Stamp the
      command buffer, its pool, and the semaphores and fence of the submit. The switch over
      `RecordedResourceType` has no `default`, so a new type fails to compile until it is handled.
- [ ] `VulkanRetireQueue`: `push(serial, destroy)`, `drain(completed)`, bounded at 4096 items.
- [ ] `retire_or_destroy(last_use_serial, destroy)` on the table. Every native destroy goes through
      it, including the destroy that a child's release triggers on its parent.
- [ ] The guest id disappears at once. References on parents (`view_ref_count`, `fb_ref_count`,
      `bind_count`) and quota credits are given back when the native object is destroyed, not when
      the id is erased.
- [ ] Drain on the session thread at the top of `dispatch_packet`, and run everything that is left
      inside `destroy_native_handles`, which already runs after the session's last serial.
- [ ] Queue full: wait up to 2 seconds for the oldest serial, drain, and try again. If it is still
      full, poison the session and leave the object for teardown.
- [ ] `retire_swapchain_image` already defers its cleanup on the sync thread. Leave it, or move it
      onto the queue if that is simpler. Do not keep two mechanisms for one kind of object.

**Example (not compiled):**

```cpp
// host/gfx/vulkan_retire_queue.hpp
class VulkanRetireQueue {
public:
    static constexpr size_t kMaxItems = 4096u;

    [[nodiscard]] bool push(uint64_t last_use_serial, std::function<void()> destroy) {
        if (items_.size() >= kMaxItems) {
            return false;
        }
        items_.push_back({last_use_serial, std::move(destroy)});
        return true;
    }

    // Runs every item whose serial has completed, oldest first. A destroy may push new items
    // (a child releasing its parent), so the ready items are moved out before any of them runs.
    size_t drain(uint64_t completed_serial) {
        const auto first_waiting = std::stable_partition(
            items_.begin(), items_.end(),
            [completed_serial](const Item& item) { return item.serial <= completed_serial; });
        std::vector<Item> ready(std::make_move_iterator(items_.begin()),
                                std::make_move_iterator(first_waiting));
        items_.erase(items_.begin(), first_waiting);
        for (Item& item : ready) {
            item.destroy();
        }
        return ready.size();
    }

    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }
    [[nodiscard]] uint64_t oldest_serial() const noexcept;   // min over items_, 0 when empty

private:
    struct Item {
        uint64_t serial = 0ULL;
        std::function<void()> destroy;
    };
    std::vector<Item> items_;
};

// VulkanResourceTable
void VulkanResourceTable::retire_or_destroy(uint64_t last_use_serial, std::function<void()> destroy) {
    if (last_use_serial <= completed_serial()) {      // no sync thread: everything has completed
        destroy();
        return;
    }
    if (retire_queue_.push(last_use_serial, destroy)) {
        return;
    }
    // Full. A conforming app destroys after its work is done and never gets here.
    if (!wait_until_idle(retire_queue_.oldest_serial())) {
        mark_protocol_violation();
    }
    (void)retire_queue_.drain(completed_serial());
    if (!retire_queue_.push(last_use_serial, destroy)) {
        left_for_teardown_.push_back(std::move(destroy));
    }
}

// vulkan_cmd_replay.cpp, after the submit succeeded and `serial` is known
template <typename Entry>
void touch(Entry* entry, uint64_t serial) noexcept {
    if (entry != nullptr && entry->last_use_serial < serial) {
        entry->last_use_serial = serial;
    }
}

void stamp_last_use(VulkanResourceTable& table, const RecordedResources& resources, uint64_t serial) {
    for (const auto& [id, resource] : resources) {
        switch (resource.type) {
            case RecordedResourceType::Buffer: touch(table.find_buffer(id), serial); break;
            case RecordedResourceType::Image: touch(table.find_image(id), serial); break;
            case RecordedResourceType::DescriptorSet:
                if (auto* set = table.find_descriptor_set(id)) {
                    touch(set, serial);
                    touch(table.find_descriptor_pool(set->pool_id), serial);
                    for (const auto& [slot, used] : set->slots) {
                        touch(table.find_sampler(used.sampler_id), serial);
                        touch(table.find_image_view(used.image_view_id), serial);
                        touch(table.find_buffer(used.buffer_id), serial);
                        touch(table.find_buffer_view(used.buffer_view_id), serial);
                    }
                }
                break;
            // ... one case per RecordedResourceType, no default ...
        }
    }
}

// vulkan_wire_decoder.cpp, handle_simple_destroy after the lookup
const uint64_t last_use = entry->last_use_serial;
const auto native = entry->handle;
(void)erase(id);                                       // the guest id is gone now
if (native != VK_NULL_HANDLE && destroy_fn != nullptr) {
    table.retire_or_destroy(
        last_use,
        [device = svc.device, native, destroy_fn, counters = table.live_counters()]() {
            destroy_fn(device, native, nullptr);
            counters->track(-1);
        });
}
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][lifetime]"`. Lavapipe: submit, then destroy the
buffer at once, with validation on. Before the change the layer reports that the buffer is in use by
a command buffer. After it, the run is clean. `bash tools/ci_linux_check.sh` passes.

**Done when:** no destroy or free reaches the driver before the last submission that used the object
has completed, and the four tests above pass.

### S2.4 Pool-owned objects in flight (#6)

**Files:** Modify `host/gfx/vulkan_resource_table.hpp` and `.cpp` (`wait_until_idle`),
`host/gfx/vulkan_wire_decoder.cpp` and `host/gfx/vulkan_cmd_replay.cpp` (the handlers listed below),
`DescriptorBindingSpec` (binding flags). Test: `host/tests/test_vulkan_backend.cpp`.

**Why:** command buffers and descriptor sets live inside pools. Resetting, freeing or re-recording
one while the GPU still executes it is the same hazard as S2.3, and the retire queue cannot hold
them: a pool child has to be released on the thread that uses the pool.

**Do:**

- [ ] Failing tests first: reset, free and begin on a command buffer that is in flight, and reset
      and destroy of its pool. The same for a descriptor set and its pool. In each test the mock
      driver must not see the call until the fence is signalled.
- [ ] `wait_until_idle(last_use_serial)`: returns at once when the serial has completed. Otherwise
      it waits up to 2 seconds with the table unlocked, the way the release handler does with
      `ScopedTableUnlockForWait`. Look the entry up again after the wait.
- [ ] Call it before: `vkBeginCommandBuffer` (it resets), `vkResetCommandBuffer`,
      `vkFreeCommandBuffers`, `vkResetCommandPool`, `vkDestroyCommandPool`, `vkFreeDescriptorSets`,
      `vkResetDescriptorPool`, `vkDestroyDescriptorPool`, `vkResetQueryPool`, and a submit of a
      command buffer that is still in flight.
- [ ] Descriptor updates: wait before `vkUpdateDescriptorSets` and the template update, unless the
      binding was created with `VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT`. Store the binding
      flags in `DescriptorBindingSpec` when the layout is created. If the decoder does not forward
      binding flags today, every update waits.
- [ ] On timeout: poison the session and leave the native objects for teardown.
- [ ] Check the fence path: the submit code already keeps a submitted fence from being reset or
      destroyed. Add the missing cases if the tests find any.

**Example (not compiled):**

```cpp
inline constexpr uint32_t kPoolIdleWaitMs = 2000u;

// False means the work did not finish in time. The caller poisons the session.
[[nodiscard]] bool VulkanResourceTable::wait_until_idle(uint64_t last_use_serial) noexcept {
    if (services_.sync_thread == nullptr ||
        last_use_serial <= services_.sync_thread->completed_serial()) {
        return true;                               // the normal case: no wait at all
    }
    return services_.sync_thread->wait_for_serial(last_use_serial, kPoolIdleWaitMs);
}

// vkResetCommandBuffer handler
auto* cb = table.find_command_buffer(cb_id);
if (cb == nullptr) { return VK_ERROR_UNKNOWN; }
const uint64_t last_use = cb->last_use_serial;
if (last_use > table.completed_serial()) {
    ScopedTableUnlockForWait unlock_for_wait(table_lock);
    if (!table.wait_until_idle(last_use)) {
        table.mark_protocol_violation();
        return VK_ERROR_DEVICE_LOST;
    }
}
cb = table.find_command_buffer(cb_id);             // the table was unlocked: look again
if (cb == nullptr) { return VK_ERROR_UNKNOWN; }
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][lifetime]"`. Expected: a conforming sequence (wait
for the fence, then reset) takes no measurable extra time, and the in-flight cases wait.

**Done when:** no pool operation reaches the driver while a child of that pool is in flight.

### S2.5 Draw-time state and layout compatibility (#6)

**Files:** Modify `host/gfx/vulkan_cmd_replay.cpp` (the per-recording state struct that already
holds `executed_secondary_cbs`, the bind, push-constant, draw and dispatch replays),
`host/gfx/vulkan_resource_table.hpp` (`PipelineLayoutEntry`, `PipelineEntry`,
`DescriptorBindingSpec`), `host/gfx/vulkan_spirv_validator.hpp` and `.cpp`,
`host/gfx/vulkan_wire_decoder.cpp` (pipeline layout and pipeline creation).
Test: `host/tests/test_vulkan_backend.cpp`, `guest/tests/linux_vk_lavapipe_test.cpp`.

**Why:** the replay checks ranges and object liveness. It does not know whether a draw has a
pipeline, a render pass, the vertex buffers its pipeline reads or an index buffer large enough.
`PipelineLayoutEntry` stores only the handle, so a bound descriptor set is never compared with the
layout the pipeline was built for. A driver does not check any of this.

Land this story as three commits.

**Commit 1, record state:**

- [ ] Failing tests first: draw with no pipeline, draw outside a render pass, indexed draw with no
      index buffer, indexed draw past the end of the index buffer, draw with a vertex binding the
      pipeline needs and nothing bound, dispatch inside a render pass, dispatch with no compute
      pipeline, draw after `vkCmdExecuteCommands` with no rebind.
- [ ] Add `CmdRecordState` to the recording state. A secondary command buffer begun with
      `VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT` starts inside a render pass.
      `vkCmdExecuteCommands` resets the bound state of the primary. A subpass whose contents are
      secondary command buffers accepts no draw.
- [ ] `PipelineEntry` records which vertex bindings the pipeline reads. Size the mask from the
      `maxVertexInputBindings` the guest sees.
- [ ] Indexed draws: check `firstIndex + indexCount` against the bound index buffer range and index
      type.
- [ ] A refused command fails the way the replay's range checks fail today.
- [ ] Indirect draws read their parameters on the GPU later. They cannot be checked here. Write that
      residual into the S2.10 design.
- [ ] Check whether the host `VkDevice` is created with `robustBufferAccess`. If it is not, enable
      it, run `[phase6h][gpu][hw]` before and after, and report the two numbers. It bounds vertex
      and descriptor buffer reads in the driver.

**Commit 2, push constants:**

- [ ] `PipelineLayoutEntry` stores the push constant ranges.
- [ ] `vkCmdPushConstants`: offset and size are multiples of 4, size is not 0, and for every 4-byte
      word the stages of the ranges that cover it equal `stageFlags`.

**Commit 3, descriptor sets:**

- [ ] `DescriptorBindingSpec` also stores stage flags and binding flags. A layout definition is the
      full list of bindings plus the layout flags. Two layouts are compatible when their definitions
      are equal. Never compare by object id: apps create identical layouts more than once.
- [ ] `PipelineLayoutEntry` stores the definitions of its set layouts.
- [ ] `vkCmdBindDescriptorSets`: each set's definition must equal the layout's definition at that
      set number. Remember, per bind point and set number, which set is bound and with which layout.
- [ ] Draw and dispatch: every set number that the pipeline's shaders statically use must have a
      set bound with a layout that is compatible with the pipeline's layout up to that set number.
- [ ] "Statically use" must be exact. Requiring every declared set would refuse valid apps. Compute
      it when the shader module is created: the validator already links SPIRV-Tools, and
      `spvBinaryParse` reports each instruction with typed operands. Collect the `DescriptorSet`
      decorations, the ids each function references, and the call graph. A set is used by an entry
      point when a decorated variable is referenced in a function reachable from it.
- [ ] Tests: a shader that declares set 1 and never references it draws without set 1. A shader
      that references set 1 is refused without it, and with a set of a different definition.

**Example (not compiled):**

```cpp
struct CmdRecordState {
    bool in_render_pass = false;
    bool subpass_uses_secondaries = false;
    uint64_t gfx_pipeline = 0ULL;
    uint64_t compute_pipeline = 0ULL;
    uint64_t vertex_bindings_bound = 0ULL;     // bit per binding number
    uint64_t vertex_bindings_needed = 0ULL;    // from the bound graphics pipeline
    uint64_t index_buffer = 0ULL;
    uint64_t index_bytes_available = 0ULL;     // buffer size minus the bound offset
    uint32_t index_stride = 0u;                // 2 or 4, 1 only if 8-bit indices are exposed

    [[nodiscard]] bool can_draw() const noexcept {
        return in_render_pass && !subpass_uses_secondaries && gfx_pipeline != 0ULL &&
               (vertex_bindings_needed & ~vertex_bindings_bound) == 0ULL;
    }
    [[nodiscard]] bool can_draw_indexed(uint32_t first_index, uint32_t index_count) const noexcept {
        return can_draw() && index_buffer != 0ULL && index_stride != 0u &&
               (uint64_t{first_index} + index_count) * index_stride <= index_bytes_available;
    }
    [[nodiscard]] bool can_dispatch() const noexcept {
        return !in_render_pass && compute_pipeline != 0ULL;
    }
    void after_execute_commands() noexcept {   // the primary's bound state is undefined now
        gfx_pipeline = 0ULL;
        compute_pipeline = 0ULL;
        vertex_bindings_bound = 0ULL;
        vertex_bindings_needed = 0ULL;
        index_buffer = 0ULL;
    }
};

struct PushRange {
    uint32_t stage_flags = 0u;
    uint32_t offset = 0u;
    uint32_t size = 0u;
};

// Every stage named must have a range over the word, and every range over the word must be named.
[[nodiscard]] bool push_constants_valid(std::span<const PushRange> ranges, uint32_t stage_flags,
                                        uint32_t offset, uint32_t size) noexcept {
    if (stage_flags == 0u || size == 0u || (offset % 4u) != 0u || (size % 4u) != 0u) {
        return false;
    }
    const uint64_t end = uint64_t{offset} + size;
    for (uint64_t word = offset; word < end; word += 4u) {
        uint32_t covering = 0u;
        for (const PushRange& r : ranges) {
            if (word >= r.offset && word + 4u <= uint64_t{r.offset} + r.size) {
                covering |= r.stage_flags;
            }
        }
        if (covering != stage_flags) {
            return false;
        }
    }
    return true;
}

// Static use, from one pass of spvBinaryParse over the module (shape only)
struct SpirvStaticUse {
    // entry point function id -> bit per descriptor set number it statically uses
    std::unordered_map<uint32_t, uint32_t> used_sets_by_entry_point;
};

static spv_result_t on_instruction(void* user, const spv_parsed_instruction_t* inst) {
    auto& pass = *static_cast<StaticUsePass*>(user);
    switch (static_cast<SpvOp>(inst->opcode)) {
        case SpvOpDecorate: pass.note_decoration(*inst); break;       // DescriptorSet N on an id
        case SpvOpEntryPoint: pass.note_entry_point(*inst); break;
        case SpvOpFunction: pass.begin_function(inst->result_id); break;
        case SpvOpFunctionEnd: pass.end_function(); break;
        case SpvOpFunctionCall: pass.note_call(*inst); [[fallthrough]];
        default:
            for (uint16_t i = 0u; i < inst->num_operands; ++i) {
                if (inst->operands[i].type == SPV_OPERAND_TYPE_ID) {
                    pass.note_reference(inst->words[inst->operands[i].offset]);
                }
            }
            break;
    }
    return SPV_SUCCESS;
}
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][drawstate]"`. Lavapipe with validation: each refused
case, sent without the check, produces a validation error, and with the check never reaches the
driver. The existing rendering tests still pass, which is the proof that valid apps are not refused.

**Done when:** a draw or dispatch reaches the driver only with the state the driver will read.

### S2.6 Semaphore state and the shared-queue stall guard (#6)

**Files:** Modify `host/gfx/vulkan_resource_table.hpp` (`SemaphoreEntry`),
`host/gfx/vulkan_cmd_replay.cpp` (submit, and the present or release path if it waits on
semaphores), `host/gfx/vulkan_wire_decoder.cpp` (`vkSignalSemaphore`, semaphore create and destroy).
Test: `host/tests/test_vulkan_backend.cpp`, `guest/tests/linux_vk_lavapipe_test.cpp`.

**Why:** every session submits to one shared `VkQueue`. `SemaphoreEntry` knows only whether a
semaphore is a timeline. A submission that waits on a semaphore nobody will signal is forwarded as
it is, and work behind it on that queue waits too. For a binary semaphore that is invalid usage. For
a timeline semaphore it is legal, and that is the problem: one app can stall every other app with a
valid call.

**Do:**

- [ ] Failing tests first: (1) a binary wait with no signal submitted is refused; (2) a timeline
      wait for a value nobody promised does not reach the mock driver's `vkQueueSubmit`; (3) after
      `vkSignalSemaphore` raises the value, the parked submission reaches the driver, and
      submissions queued behind it follow in order; (4) a second session submits and completes while
      the first one is parked.
- [ ] `SemaphoreEntry` gets signal state: for a binary semaphore, whether a submitted signal is
      waiting to be consumed. For a timeline, the highest value that a submitted signal or
      `vkSignalSemaphore` will reach, starting at the initial value.
- [ ] Judge every wait of a submit before anything is sent. Refuse the submit on a refused wait.
      Park the whole submit on a parked wait. Otherwise commit: a binary wait consumes the signal,
      a binary signal on a semaphore that already has one is refused, a timeline signal must be
      greater than the promised value and raises it.
- [ ] Parked submissions live in the session, in order, at most 32. While one is parked, later
      submissions of that session queue behind it. That is what one real queue does too. The 33rd
      returns `VK_ERROR_OUT_OF_HOST_MEMORY`.
- [ ] No deadline is needed: a parked submission holds nothing that another session needs. Teardown
      drops what is still parked.
- [ ] Release parked submissions when `vkSignalSemaphore` raises a value. The submit serial, the
      fence hand-off and `stamp_last_use` happen at the real submit, not when it is parked.
- [ ] Find how `vkAcquireNextImageKHR` signals its semaphore and fence on this ICD (search the ICD
      and the decoder for the acquire and present opcodes). That path must set the signal state, or
      the app's first submit after an acquire is refused.
- [ ] If a host submit fails after the state was committed, restore the state.
- [ ] Fallback, only if parking cannot be made stable inside this story: refuse a timeline wait that
      is not yet promised. Then `timelineSemaphore` is not fully backed, S2.8 must report 1.1, and
      the deviation goes in the log of `DECISIONS.md`.

**Example (not compiled):**

```cpp
enum class WaitVerdict { Ready, Park, Refuse };

struct SemaphoreSignalState {
    bool timeline = false;
    bool binary_signal_pending = false;    // a submitted signal that no wait has consumed
    uint64_t timeline_promised = 0ULL;     // highest value a submitted signal or a host signal reaches
};

[[nodiscard]] constexpr WaitVerdict judge_wait(const SemaphoreSignalState& s, uint64_t value) noexcept {
    if (!s.timeline) {
        return s.binary_signal_pending ? WaitVerdict::Ready : WaitVerdict::Refuse;
    }
    return (value <= s.timeline_promised) ? WaitVerdict::Ready : WaitVerdict::Park;
}

TEST_CASE("semaphore waits that cannot be satisfied never reach the shared queue",
          "[gfx][vulkan][semaphore]") {
    SemaphoreSignalState binary{};
    REQUIRE(judge_wait(binary, 0ULL) == WaitVerdict::Refuse);
    binary.binary_signal_pending = true;
    REQUIRE(judge_wait(binary, 0ULL) == WaitVerdict::Ready);

    SemaphoreSignalState timeline{.timeline = true, .timeline_promised = 4ULL};
    REQUIRE(judge_wait(timeline, 4ULL) == WaitVerdict::Ready);
    REQUIRE(judge_wait(timeline, 5ULL) == WaitVerdict::Park);
}
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][semaphore]"`. Lavapipe: a timeline wait-before-signal
sequence that the app later satisfies with `vkSignalSemaphore` completes with validation clean.

**Done when:** no wait that cannot currently be satisfied is on the shared queue, and a parked
session does not delay another session.

### S2.7 The compositor never waits (#14)

**Files:** Modify `host/gfx/angle_backend.hpp` and `.cpp` (`update_color_buffer`,
`read_color_buffer`, `post_color_buffer`, `resolve_egl_image`,
`copy_vulkan_shared_to_color_buffer`), `host/gfx/vulkan_cmd_replay.cpp` (the release handler that
waits in 20 ms slices, and the second wait that uses 50 ms slices).
Test: `host/tests/test_angle_backend.cpp`, `host/tests/test_phase7a5_hw.cpp`.

**Why:** the app's own session thread already waits for its copy in the release handler, up to 2
seconds. But four consumer paths wait again: `update_color_buffer`, `read_color_buffer` and
`post_color_buffer` call `wait_color_buffer_vk_copy`, and `resolve_egl_image` calls
`wait_color_buffer_vk_copy_impl(pending_cb, 2000u)`. Those run for SurfaceFlinger and the composer.
And when the app-side wait times out, the handler returns `VK_TIMEOUT` and leaves the ticket
pending, so the consumer then waits for the same ticket. One slow app holds the compositor.

**Do:**

- [ ] Failing test first: begin a copy ticket and never complete it. `post_color_buffer`,
      `read_color_buffer`, `update_color_buffer` and `resolve_egl_image` must each return within
      200 ms. Today each takes the full wait.
- [ ] Add `color_buffer_vk_copy_state()`. It takes `obj_mutex_`, reads the ticket fields and returns.
      It never waits.
- [ ] Consumers ask for the state and never wait:
      post: pending or failed drops the frame and counts it once, so the previous frame stays up;
      SurfaceFlinger `resolve_egl_image` / `try_resolve_egl_image`: keep the merged test
      (`SurfaceFlinger try_resolve_egl_image drops failed Vulkan frames`) untouched — on failed or
      pending copy, return `nullptr` and count the dropped frame once;
      `read_color_buffer`: return the last complete contents without waiting, or fail as today;
      `update_color_buffer`: the CPU write supersedes the pending ticket, settles it as failed, and
      proceeds.
- [ ] App side: when the release wait times out, settle the ticket as failed before returning. The
      table already has `settle_swapchain_copy` for this. Do the same at the second wait site.
- [ ] `copy_vulkan_shared_to_color_buffer`: before touching the texture, check under `obj_mutex_`
      that its ticket is still pending. A settled ticket means do nothing.
- [ ] After this story `wait_color_buffer_vk_copy` has callers only on Vulkan session threads. Make
      that visible: a debug assertion, or a comment and a test that greps the call sites.
- [ ] Device removal: inject a failing acquire (`VkCopyAcquireStatus::DeviceRemoved`) and assert that
      the ticket settles as failed and the next post returns at once.
- [ ] The stall for the hardware test comes from a test-only hook passed in through the backend's
      configuration, not from an environment variable.

**Example (not compiled):**

```cpp
enum class VkCopyState : uint8_t { None, Pending, Ok, Failed };

VkCopyState AngleBackend::color_buffer_vk_copy_state(uint32_t color_buffer) const noexcept {
    std::lock_guard lock(obj_mutex_);
    const auto it = color_buffers_.find(color_buffer);
    if (it == color_buffers_.end()) {
        return VkCopyState::Failed;
    }
    const ColorBufferObj& cb = it->second;
    if (cb.vk_copy_ticket_pending == 0ULL) {
        return VkCopyState::None;                  // never written by Vulkan
    }
    if (cb.vk_copy_ticket_done < cb.vk_copy_ticket_pending) {
        return VkCopyState::Pending;
    }
    return cb.vk_copy_last_ok ? VkCopyState::Ok : VkCopyState::Failed;
}

int32_t AngleBackend::post_color_buffer(uint32_t color_buffer) {
    switch (color_buffer_vk_copy_state(color_buffer)) {
        case VkCopyState::Pending:
        case VkCopyState::Failed:
            count_dropped_vk_frame_once(color_buffer);   // the existing counted_drop logic
            return -1;                                   // the previous frame stays on screen
        case VkCopyState::None:
        case VkCopyState::Ok:
            break;
    }
    // ... present as today, with no wait ...
}

// vulkan_cmd_replay.cpp, release handler after the sliced wait
if (!copy_done) {
    table.settle_swapchain_copy(*binding);   // failed. A copy that arrives later does nothing
    return VK_TIMEOUT;
}
```

**Verify:** `qiv_host_tests.exe "[gfx][angle][f9]"`. The hardware test is in S2.11.

**Done when:** no code path that serves the compositor contains a wait on an app's copy.

### S2.8 Honest Vulkan version, SKUs and driver identity (#9)

> **Phase 6I note (2026-12-13).** After decision D17 every instance has an identity: a tier
> or a Custom entry. Where this story says "under an identity preset that the user chose
> (S3.6)", read "under the instance's identity". The neutral driver name and device name
> apply to the engineering baseline (no identity arguments), which the direct-boot path and
> the baseline row of `[phase6h][gpu][hw]` use. Phase 6I did not change the `driverID` logic.

**Decisions:** D5 and D6. D6 is the owner's. Until it is decided, keep the current non-preset
`driverID` and change nothing else about it.

**Files:** Modify the host code that fills the capability reply (search `host/gfx` for
`kVk12FeatSeparateDepthStencilLayouts` and `api_version`), `common/include/qiv/gfx/vk_wire_codec.hpp`,
`guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp` (`default_qiv_vk_caps`,
`fill_driver_properties`, the feature structs), the host function `append_gfx_sku_cmdline`, the
device makefile `qivplayer_x86_64.mk`. Test: `host/tests/test_vulkan_backend.cpp`.

**Why:** the image declares Vulkan 1.3 for every SKU that has Vulkan, and the ICD is built for
`VK_API_VERSION_1_3`. But `separateDepthStencilLayouts` is masked, the wire has no bit for
`subgroupBroadcastDynamicId`, and both are mandatory in 1.2. `bufferDeviceAddress` is mandatory in
1.3 and must not be offered on a device that all apps share (D5).

**Do:**

- [ ] Failing test first: a table test for `highest_fully_backed_api` (below).
- [ ] Write the mandatory feature list per version from the "Feature Requirements" section of the
      Vulkan specification, and check it against what `dEQP-VK.info.device_mandatory_features`
      tests. Do not take the list in the example on trust.
- [ ] Add `kVk12FeatSubgroupBroadcastDynamicId` as the next free bit of the 1.2 mask and pass it
      through on both sides. Bump the wire protocol version once for this wave.
- [ ] Find why `separateDepthStencilLayouts` is masked and back it: the depth-only and stencil-only
      layouts, and the stencil layout structures in render pass creation.
- [ ] A feature counts as backed only when the host has it and the decoder implements everything it
      allows. One function decides the reported version. The capability reply and the SKU both use
      it.
- [ ] Cap the result at 1.2 (D5). Features promoted to core in 1.3 stay available as extensions
      where the decoder already implements them.
- [ ] ICD: when the host sent no capabilities, report 0 devices. Do not fall back to a default
      version.
- [ ] SKU values: `vk12`, `vk11`, `angle`. `vk13` is reserved and is not passed in this phase. One
      permissions directory per SKU, each with the version file that matches. Use the files that
      exist under `frameworks/native/data/etc` in the tree. Declare the hardware level and the
      compute level only as far as S3.2's evidence file proves. If unsure, level 0.
- [ ] Driver identity: `driverName` is `QivPlayer`, `conformanceVersion` is all zeros because no
      conformance run exists, the device name is neutral. A hardware vendor's values appear only
      under an identity preset that the user chose (S3.6).

**Example (not compiled):**

```cpp
// common/include/qiv/gfx/vk_wire_codec.hpp
inline constexpr uint64_t kVk12FeatSubgroupBroadcastDynamicId = 1ULL << 19;

struct GuestVkBacking {
    uint64_t v11 = 0ULL;                 // bits the host has AND the decoder fully implements
    uint64_t v12 = 0ULL;
    uint64_t v13 = 0ULL;
    bool buffer_device_address = false;  // stays false while apps share one device (D5)
};

inline constexpr uint64_t kMandatoryVk11 = kVk11FeatMultiview;
inline constexpr uint64_t kMandatoryVk12 =
    kVk12FeatSubgroupBroadcastDynamicId | kVk12FeatImagelessFramebuffer |
    kVk12FeatUniformBufferStandardLayout | kVk12FeatShaderSubgroupExtendedTypes |
    kVk12FeatSeparateDepthStencilLayouts | kVk12FeatHostQueryReset | kVk12FeatTimelineSemaphore;

[[nodiscard]] constexpr uint32_t highest_fully_backed_api(uint32_t host_api,
                                                          const GuestVkBacking& b) noexcept {
    if (host_api < VK_API_VERSION_1_1 || (b.v11 & kMandatoryVk11) != kMandatoryVk11) {
        return VK_API_VERSION_1_0;
    }
    if (host_api < VK_API_VERSION_1_2 || (b.v12 & kMandatoryVk12) != kMandatoryVk12) {
        return VK_API_VERSION_1_1;
    }
    return VK_API_VERSION_1_2;           // 1.3 needs buffer_device_address: see D5
}

[[nodiscard]] constexpr std::string_view gfx_sku_for(bool vulkan_enabled, uint32_t guest_api) noexcept {
    if (!vulkan_enabled || guest_api < VK_API_VERSION_1_1) {
        return "angle";
    }
    return (guest_api >= VK_API_VERSION_1_2) ? "vk12" : "vk11";
}

TEST_CASE("the reported Vulkan version is the highest fully backed one", "[gfx][vulkan][caps]") {
    GuestVkBacking b{.v11 = kMandatoryVk11, .v12 = kMandatoryVk12};
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, b) == VK_API_VERSION_1_2);
    b.v12 &= ~kVk12FeatSeparateDepthStencilLayouts;
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_3, b) == VK_API_VERSION_1_1);
    REQUIRE(highest_fully_backed_api(VK_API_VERSION_1_0, b) == VK_API_VERSION_1_0);
    REQUIRE(gfx_sku_for(false, VK_API_VERSION_1_2) == "angle");
}
```

```make
# qivplayer_x86_64.mk (shape only: use the file names that exist in the tree)
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_vk11/android.hardware.vulkan.level.xml
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][caps]"`. On the device, in S2.11: `pm list features`
shows the version that the host log says it reported, and the Vulkan test APK prints the same
`apiVersion`.

**Done when:** the version, the features and the feature files all come from one function, and that
function cannot return a version with an unbacked mandatory feature.

### S2.9 Wire recorder, seed corpus and the validation oracle (#6, #7)

**Files:** Create `guest/tests/fuzz_vulkan_wire_oracle.cpp`, `guest/tests/fuzz_corpus/vk_wire/`
(`seeds/`, `regressions/`, `WAIVED_VUIDS.txt`, `README.md`). Modify the host code that hands a
complete packet to `dispatch_packet` (recorder), `tools/ci_linux_check.sh`, `tools/check_hygiene.py`
(binary corpus files), `.gitattributes`. Reuse the instance and device setup of
`guest/tests/linux_vk_lavapipe_test.cpp`: move it into a shared header.

**Why:** the fast fuzzer runs against a mock driver. It finds parser bugs. It cannot tell whether a
sequence the decoder accepted is valid Vulkan, and that is the question behind #6. The Khronos
validation layer can.

**Do:**

- [ ] Recorder: exists only in builds made with a test option, never in a release build. When
      `QIV_VK_WIRE_RECORD_DIR` is set it writes each session's packets to one file, as a 32-bit
      length and the bytes, up to 64 MiB. It replaces the token bytes of a bind packet with zeros.
- [ ] Seeds: record the project's own test APKs only. Recordings of third-party apps contain their
      shaders and textures and must not be committed. Minimise with `-merge=1`. Keep each seed under
      256 KiB and the directory under 8 MiB.
- [ ] Oracle harness: one lavapipe instance and device with `VK_LAYER_KHRONOS_validation`, created
      once. A real `VulkanSyncThread`, so the retire queue and the pool rule are exercised. Each
      input gets a fresh session, runs the handshake, feeds the packets, calls `destroy_all()` and
      asserts that the counters are back at zero.
- [ ] The debug-utils callback aborts on every message of error severity, unless its VUID is in
      `WAIVED_VUIDS.txt`. A crash below the decoder, in the layer or in lavapipe, is a finding too.
- [ ] `WAIVED_VUIDS.txt` starts empty. One line per VUID, with the reason it cannot corrupt host
      memory. The agent proposes a line, the owner approves it in review.
- [ ] Every finding that gets fixed leaves its input in `regressions/`.
- [ ] `ci_linux_check.sh`: build the harness, replay `seeds/` and `regressions/` with `-runs=0`,
      then fuzz for 60 seconds. The long runs are S5.1.
- [ ] Triage what the first runs find. Each finding is one of: a missing check (fix it in the
      matching story's code and add the regression), or a waiver proposal. Record the count of each
      in `PROGRESS.md`.

**Example (not compiled):**

```cpp
// guest/tests/fuzz_vulkan_wire_oracle.cpp (shape)
namespace {

VKAPI_ATTR VkBool32 VKAPI_CALL on_validation(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT /*types*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void* /*user*/) {
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) == 0) {
        return VK_FALSE;
    }
    const char* vuid = (data != nullptr && data->pMessageIdName != nullptr) ? data->pMessageIdName : "";
    if (is_waived(vuid)) {
        return VK_FALSE;
    }
    std::fprintf(stderr, "ORACLE %s\n%s\n", vuid, (data != nullptr) ? data->pMessage : "");
    std::abort();                       // libFuzzer keeps the input that got here
}

LavapipeFixture* g_lvp = nullptr;       // instance, device, queue, dispatch table, sync thread

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
    g_lvp = new LavapipeFixture(&on_validation);
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    OracleSession session(*g_lvp);       // fresh table and decoder
    session.handshake();
    PacketReader packets(data, size);    // 32-bit length, then the bytes
    while (auto packet = packets.next()) {
        session.dispatch(*packet);
        if (session.poisoned()) {
            break;
        }
    }
    session.destroy_all();
    FUZZ_ASSERT(session.counters_are_zero(), "counters leaked after destroy_all()");
    return 0;
}
```

**Verify:** `bash tools/ci_linux_check.sh`: the corpus replays clean and the 60 second run ends with
no abort. Expect tens to hundreds of executions per second: the layer is slow. Report the number.

**Done when:** the harness runs in pull request CI, the seed corpus is committed, and the open
findings are listed with their state.

### S2.10 GPU process boundary design (#6)

**Files:** Create `docs/design/2026-12-12-gpu-process-boundary-design.md`. No code.

**Why:** the decoder can be made strict, but the host GPU driver stays in the VMM process. A driver
bug that valid Vulkan can reach is still a VMM compromise. That is the limit stated in section 2 of
the design. The fix is a phase of its own (D13). This story writes down the boundary so later work
does not grow across it.

**Do:**

- [ ] What moves: the Vulkan decoder, the replay, the resource tables, the sync thread and the
      Vulkan device. State whether the ANGLE D3D11 device moves with them and why.
- [ ] Transport: the ASG slots live in guest memory. Say how the GPU process maps only those pages
      and nothing else of guest RAM.
- [ ] Frame hand-off to the UI: shared textures and their handles, and who owns each.
- [ ] Sandbox: token, integrity level, job object, what a GPU driver needs that the sandbox must
      still allow. Name the sources you used.
- [ ] Crash and restart: what the guest sees when the GPU process dies, and how a session recovers.
- [ ] One `VkDevice` per app uid: what it costs, and that it is what allows `bufferDeviceAddress`
      and an honest 1.3.
- [ ] The residuals this phase leaves, so the document owns them: indirect draw parameters (S2.5),
      device-local memory contents (S2.2), any waived VUID (S2.9).
- [ ] A cost estimate in stories, and what must not be built before it (anything that adds a new
      in-process dependency on the Vulkan tables).

**Verify:** `python tools/check_hygiene.py`. The owner reviews the document in the wave pull request.

**Done when:** the document is in the pull request and item 1 of `FOLLOW-UPS.md` points to it.

### S2.11 W2 gate (#6, #9, #14)

**Files:** Extend `host/tests/test_phase7a5_hw.cpp` with tests tagged `[phase7a5][hw][vulkan]`.
Extend the Vulkan test APK with the modes the tests need.

**Do:**

- [ ] Rebuild the development image from the wave head. Record the image hashes.
- [ ] Test 1, hostile lifetimes: an app submits and destroys at once, in a loop, for 60 seconds.
      The host stays up, its log has no driver error, and a second app keeps presenting frames.
- [ ] Test 2, stall: one client's copy is stalled for 2 seconds through the test hook of S2.7. The
      compositor's frame counter keeps rising during the stall, and a second app's frame interval
      stays inside the limit the existing gates use.
- [ ] Test 3, version: with Vulkan enabled, `pm list features` shows the version the host reported,
      the SKU on the kernel command line matches, and the test APK prints the same `apiVersion`.
      With Vulkan off, no Vulkan feature is listed.
- [ ] Test 4, stall guard: an app parks a timeline wait and never signals. A second app's submit
      rate is unchanged.
- [ ] Run the full D16 non-soak hardware suite from the master plan. It must stay inside the project
      limits, with Vulkan enabled for `[phase7a][hw]` as that gate requires.
- [ ] Confirm that 0 presentation readbacks still holds.

**Verify (D16 wave gate):** run the single D16 hardware gate command block in
`docs/plans/2026-12-12-phase-7a5-hardening.md` with `$IncludeSoak = $false` and
`$WaveFilters = @('[phase7a5][hw][vulkan]')` (every `[hw]` test except `[soak]`, all 9 non-soak
switches set, per-filter JUnit validation, optional-GMS skip allow-list only).

**Done when:** the wave gate in the master plan passes on the wave head, the draft pull request has
the evidence table, and you have stopped for the owner.

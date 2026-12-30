// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_resource_table.hpp"
#ifdef _WIN32
#include "gfx/angle_backend.hpp"
#endif
#include "gfx/vulkan_sync_thread.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace qiv::gfx {

namespace {

template <typename MapT>
[[nodiscard]] bool can_allocate_in_map(const MapT& map, size_t count) noexcept {
    if (count > static_cast<size_t>(VulkanResourceTable::kMaxPerTypeHandles)) {
        return false;
    }
    return map.size() <= static_cast<size_t>(VulkanResourceTable::kMaxPerTypeHandles) - count;
}

template <typename MapT>
[[nodiscard]] auto* find_in_map(MapT& map, uint64_t id) noexcept {
    auto it = map.find(id);
    return (it != map.end()) ? &it->second : nullptr;
}

template <typename MapT>
[[nodiscard]] const auto* find_in_map(const MapT& map, uint64_t id) noexcept {
    auto it = map.find(id);
    return (it != map.end()) ? &it->second : nullptr;
}

template <typename MapT, typename DestroyFn>
void destroy_map_handles(
    MapT& map,
    VkDevice device,
    DestroyFn&& destroy_fn,
    VulkanResourceTable& table) noexcept {
    if (device != VK_NULL_HANDLE && destroy_fn != nullptr) {
        for (auto& [id, entry] : map) {
            if (entry.handle != VK_NULL_HANDLE) {
                destroy_fn(device, entry.handle, nullptr);
                entry.handle = VK_NULL_HANDLE;
                table.track_live_handle(-1);
            }
        }
    }
    map.clear();
}

template <typename UIntT>
void atomic_saturating_sub(std::atomic<UIntT>& target, UIntT amount) noexcept {
    if (amount == 0) {
        return;
    }
    UIntT cur = target.load(std::memory_order_acquire);
    while (true) {
        const UIntT next = (cur >= amount) ? static_cast<UIntT>(cur - amount) : static_cast<UIntT>(0);
        if (target.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

template <typename UIntT>
[[nodiscard]] bool atomic_try_reserve(std::atomic<UIntT>& target, UIntT amount, UIntT cap) noexcept {
    if (amount == 0) {
        return true;
    }
    if (amount > cap) {
        return false;
    }
    UIntT cur = target.load(std::memory_order_acquire);
    while (true) {
        if (cur > cap - amount) {
            return false;
        }
        if (target.compare_exchange_weak(
                cur, static_cast<UIntT>(cur + amount),
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
}

} // namespace

bool VulkanSessionRegistry::can_reserve_memory_locked(
    uint64_t bytes,
    bool host_visible,
    qiv::devices::GuestPrincipal principal) const noexcept {
    if (bytes == 0ULL) {
        return true;
    }
    const uint64_t cur_total = system_memory_bytes_ + app_memory_bytes_;
    if (bytes > max_global_memory_bytes || cur_total > max_global_memory_bytes - bytes) {
        return false;
    }
    const auto uid_it = per_uid_memory_.find(principal.uid);
    if (!principal.is_system()) {
        const uint64_t app_cap =
            (max_global_memory_bytes >= reserved_system_memory_bytes)
                ? (max_global_memory_bytes - reserved_system_memory_bytes)
                : 0ULL;
        if (bytes > app_cap || app_memory_bytes_ > app_cap - bytes) {
            return false;
        }
        const uint64_t cur_uid = (uid_it != per_uid_memory_.end()) ? uid_it->second.total_bytes : 0ULL;
        if (bytes > max_per_app_uid_memory_bytes || cur_uid > max_per_app_uid_memory_bytes - bytes) {
            return false;
        }
    }
    if (host_visible) {
        const uint64_t cur_mapped = system_mapped_bytes_ + app_mapped_bytes_;
        if (bytes > max_global_mapped_bytes || cur_mapped > max_global_mapped_bytes - bytes) {
            return false;
        }
        if (!principal.is_system()) {
            const uint64_t app_mapped_cap =
                (max_global_mapped_bytes >= reserved_system_mapped_bytes)
                    ? (max_global_mapped_bytes - reserved_system_mapped_bytes)
                    : 0ULL;
            if (bytes > app_mapped_cap || app_mapped_bytes_ > app_mapped_cap - bytes) {
                return false;
            }
            const uint64_t cur_uid_mapped =
                (uid_it != per_uid_memory_.end()) ? uid_it->second.mapped_bytes : 0ULL;
            if (bytes > max_per_app_uid_mapped_bytes ||
                cur_uid_mapped > max_per_app_uid_mapped_bytes - bytes) {
                return false;
            }
        }
    }
    return true;
}

bool VulkanSessionRegistry::can_reserve_memory(
    uint64_t bytes,
    bool host_visible,
    qiv::devices::GuestPrincipal principal) const noexcept {
    std::lock_guard lock(memory_quota_mutex_);
    return can_reserve_memory_locked(bytes, host_visible, principal);
}

bool VulkanSessionRegistry::try_reserve_memory(
    uint64_t bytes,
    bool host_visible,
    qiv::devices::GuestPrincipal principal) noexcept {
    if (bytes == 0ULL) {
        return true;
    }
    std::lock_guard lock(memory_quota_mutex_);
    if (!can_reserve_memory_locked(bytes, host_visible, principal)) {
        return false;
    }
    UidMemoryUsage* uid_usage = nullptr;
    try {
        uid_usage = &per_uid_memory_[principal.uid];
    } catch (...) {
        return false;
    }
    if (principal.is_system()) {
        system_memory_bytes_ += bytes;
        if (host_visible) {
            system_mapped_bytes_ += bytes;
        }
    } else {
        app_memory_bytes_ += bytes;
        if (host_visible) {
            app_mapped_bytes_ += bytes;
        }
    }
    uid_usage->total_bytes += bytes;
    if (host_visible) {
        uid_usage->mapped_bytes += bytes;
    }
    global_memory_bytes.store(system_memory_bytes_ + app_memory_bytes_, std::memory_order_release);
    global_mapped_bytes.store(system_mapped_bytes_ + app_mapped_bytes_, std::memory_order_release);
    return true;
}

void VulkanSessionRegistry::release_memory(
    uint64_t bytes,
    bool host_visible,
    qiv::devices::GuestPrincipal principal) noexcept {
    release_memory_split(bytes, host_visible ? bytes : 0ULL, principal);
}

void VulkanSessionRegistry::release_memory_split(
    uint64_t total_bytes,
    uint64_t mapped_bytes,
    qiv::devices::GuestPrincipal principal) noexcept {
    if (total_bytes == 0ULL && mapped_bytes == 0ULL) {
        return;
    }
    std::lock_guard lock(memory_quota_mutex_);
    if (principal.is_system()) {
        system_memory_bytes_ -= std::min(system_memory_bytes_, total_bytes);
        system_mapped_bytes_ -= std::min(system_mapped_bytes_, mapped_bytes);
    } else {
        app_memory_bytes_ -= std::min(app_memory_bytes_, total_bytes);
        app_mapped_bytes_ -= std::min(app_mapped_bytes_, mapped_bytes);
    }
    if (auto it = per_uid_memory_.find(principal.uid); it != per_uid_memory_.end()) {
        it->second.total_bytes -= std::min(it->second.total_bytes, total_bytes);
        it->second.mapped_bytes -= std::min(it->second.mapped_bytes, mapped_bytes);
        if (it->second.total_bytes == 0ULL && it->second.mapped_bytes == 0ULL) {
            per_uid_memory_.erase(it);
        }
    }
    global_memory_bytes.store(system_memory_bytes_ + app_memory_bytes_, std::memory_order_release);
    global_mapped_bytes.store(system_mapped_bytes_ + app_mapped_bytes_, std::memory_order_release);
}

uint64_t VulkanSessionRegistry::uid_memory_bytes(uint32_t uid) const noexcept {
    std::lock_guard lock(memory_quota_mutex_);
    const auto it = per_uid_memory_.find(uid);
    return (it != per_uid_memory_.end()) ? it->second.total_bytes : 0ULL;
}

uint64_t VulkanSessionRegistry::uid_mapped_bytes(uint32_t uid) const noexcept {
    std::lock_guard lock(memory_quota_mutex_);
    const auto it = per_uid_memory_.find(uid);
    return (it != per_uid_memory_.end()) ? it->second.mapped_bytes : 0ULL;
}

size_t VulkanSessionRegistry::tracked_memory_uid_count() const noexcept {
    std::lock_guard lock(memory_quota_mutex_);
    return per_uid_memory_.size();
}

bool VulkanSessionRegistry::try_reserve_handles(uint32_t count) noexcept {
    return atomic_try_reserve(global_handles, count, max_global_handles);
}

void VulkanSessionRegistry::release_handles(uint32_t count) noexcept {
    atomic_saturating_sub(global_handles, count);
}

VulkanHandleReservation::VulkanHandleReservation(
    const std::shared_ptr<VulkanLiveCounters>& counters, size_t count) noexcept {
    if (!counters || count > UINT32_MAX) {
        return;
    }
    const auto slots = static_cast<uint32_t>(count);
    if (counters->session_registry && !counters->session_registry->try_reserve_handles(slots)) {
        return;
    }
    counters_ = counters;
    remaining_ = slots;
}

VulkanHandleReservation::~VulkanHandleReservation() {
    if (counters_ && counters_->session_registry && remaining_ != 0u) {
        counters_->session_registry->release_handles(remaining_);
    }
}

bool VulkanSessionRegistry::register_table(VulkanResourceTable* table) noexcept {
    if (table == nullptr) {
        return false;
    }
    std::lock_guard lock(mutex);
    if (!device_alive) {
        return false;
    }
    active_tables.push_back(table);
    return true;
}

bool VulkanSessionRegistry::begin_unregister(VulkanResourceTable* table) noexcept {
    if (table == nullptr) {
        return false;
    }
    std::lock_guard lock(mutex);
    auto it = std::find(active_tables.begin(), active_tables.end(), table);
    if (it == active_tables.end()) {
        return false;
    }
    active_tables.erase(it);
    ++pending_cleanups;
    return true;
}

void VulkanSessionRegistry::finish_unregister() noexcept {
    std::lock_guard lock(mutex);
    if (pending_cleanups > 0u) {
        --pending_cleanups;
    }
    if (pending_cleanups == 0u) {
        cv.notify_all();
    }
}

void VulkanSessionRegistry::destroy_all_active_tables() noexcept {
    std::unique_lock lock(mutex);
    device_alive = false;
    std::vector<VulkanResourceTable*> tables;
    tables.swap(active_tables);
    for (VulkanResourceTable* table : tables) {
        if (table != nullptr) {
            table->request_abort();
        }
    }
    for (VulkanResourceTable* table : tables) {
        if (table != nullptr) {
            table->destroy_all_handles_internal(0u);
        }
    }
    cv.wait(lock, [this]() { return pending_cleanups == 0u; });
}

void VulkanSessionRegistry::defer_until_device_idle(std::function<void()> cleanup) {
    std::lock_guard lock(deferred_mutex_);
    deferred_.push_back(std::move(cleanup));
}

void VulkanSessionRegistry::release_after_device_idle() noexcept {
    std::vector<std::function<void()>> ready;
    {
        std::lock_guard lock(deferred_mutex_);
        ready.swap(deferred_);
    }
    for (auto& cleanup : ready) {
        cleanup();
    }
}

void TransientStagingBatch::destroy() noexcept {
    if (device != VK_NULL_HANDLE && vk != nullptr) {
        for (auto& a : allocs) {
            if (a.buffer != VK_NULL_HANDLE && vk->vkDestroyBuffer != nullptr) {
                vk->vkDestroyBuffer(device, a.buffer, nullptr);
                a.buffer = VK_NULL_HANDLE;
                if (counters) {
                    counters->track(-1);
                }
            }
            if (a.memory != VK_NULL_HANDLE && vk->vkFreeMemory != nullptr) {
                vk->vkFreeMemory(device, a.memory, nullptr);
                a.memory = VK_NULL_HANDLE;
                if (counters) {
                    counters->track(-1);
                }
            }
        }
    }
    allocs.clear();
}

VulkanResourceTable::VulkanResourceTable(VulkanHostServices services)
    : services_(std::move(services)),
      live_counters_(std::make_shared<VulkanLiveCounters>()) {
    live_counters_->backend_live_handles = services_.live_vk_handles;
    live_counters_->session_registry = services_.session_registry;
}

std::shared_ptr<VulkanResourceTable> VulkanResourceTable::create(VulkanHostServices services) {
    auto table = std::shared_ptr<VulkanResourceTable>(new VulkanResourceTable(std::move(services)));
    if (table->services_.session_registry) {
        table->registered_with_registry_ = table->services_.session_registry->register_table(table.get());
        if (!table->registered_with_registry_) {
            table->destroyed_.store(true, std::memory_order_release);
            table->request_abort();
        }
    }
    return table;
}

VulkanResourceTable::~VulkanResourceTable() {
    if (!is_destroyed()) {
        destroy_all();
    }
}

void VulkanResourceTable::destroy_all() noexcept {
    request_abort();
    constexpr uint32_t kTeardownDrainMs = 2000u;
    if (services_.session_registry) {
        const bool removed = services_.session_registry->begin_unregister(this);
        if (!removed) {
            // Either already cleaned up by destroy_all_active_tables() or never registered.
            destroy_all_handles_internal(kTeardownDrainMs);
            return;
        }
        destroy_all_handles_internal(kTeardownDrainMs);
        services_.session_registry->finish_unregister();
        return;
    }
    destroy_all_handles_internal(kTeardownDrainMs);
}

void VulkanResourceTable::settle_swapchain_copy(SwapchainBindingInfo& binding) noexcept {
#ifdef _WIN32
    if (services_.angle_backend != nullptr && binding.pending_copy_ticket != 0ULL) {
        const bool already_settled =
            binding.ticket_settled && binding.ticket_settled->exchange(true, std::memory_order_acq_rel);
        if (!already_settled) {
            services_.angle_backend->complete_color_buffer_vk_copy(
                binding.angle_cb_id, binding.pending_copy_ticket, false);
        }
    }
#endif
    binding.pending_copy_ticket = 0ULL;
}

bool VulkanResourceTable::retire_swapchain_image(uint64_t image_id) noexcept {
    SwapchainBindingInfo binding{};
    if (!erase_swapchain_binding(image_id, binding)) {
        return false;
    }
    settle_swapchain_copy(binding);
    const uint64_t serial = std::max(binding.last_submit_serial, last_sync_serial_);
    const uint64_t charged_bytes = binding.charged_bytes;
    total_memory_bytes_ -= std::min(total_memory_bytes_, charged_bytes);
    (void)erase_image(image_id);
    erase_transcoded_image(image_id);

    const std::function<void()> cleanup = [
        device = services_.device, vk = services_.vk, counters = live_counters_,
        registry = services_.session_registry, principal = services_.principal,
        charged_bytes, binding = std::move(binding)]() {
        if (binding.vk_image != VK_NULL_HANDLE && vk->vkDestroyImage != nullptr) {
            vk->vkDestroyImage(device, binding.vk_image, nullptr);
            counters->track(-1);
        }
        if (binding.vk_memory != VK_NULL_HANDLE && vk->vkFreeMemory != nullptr) {
            vk->vkFreeMemory(device, binding.vk_memory, nullptr);
            counters->track(-1);
        }
        if (charged_bytes > 0ULL && registry) {
            registry->release_memory(charged_bytes, /*host_visible=*/false, principal);
        }
    };

    if (services_.sync_thread != nullptr &&
        !services_.sync_thread->wait_for_serial(serial, 2000u) &&
        services_.sync_thread->defer_until_serial(serial, cleanup)) {
        return true;
    }
    cleanup();
    return true;
}

void VulkanResourceTable::destroy_all_handles_internal(uint32_t drain_ms) noexcept {
    std::lock_guard lock(mutex_);
    if (destroyed_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    for (auto& [img_id, binding] : swapchain_bindings_) {
        settle_swapchain_copy(binding);
    }

    auto self = weak_from_this().lock();
    if (services_.sync_thread != nullptr && last_sync_serial_ > 0ULL) {
        if (services_.sync_thread->wait_for_serial(last_sync_serial_, drain_ms)) {
            destroy_native_handles();
            return;
        }
        // The serial covers the actual submission plus the worker's fence and copy callbacks.
        if (services_.sync_thread->defer_until_serial(last_sync_serial_, [self]() {
                std::lock_guard retired_lock(self->mutex_);
                self->destroy_native_handles();
            })) {
            return;
        }
    } else {
        std::vector<VkFence> submitted_fences;
        submitted_fences.reserve(fences_.size());
        for (const auto& [fence_id, fence_entry] : fences_) {
            (void)fence_id;
            if (fence_entry.submitted && fence_entry.handle != VK_NULL_HANDLE) {
                submitted_fences.push_back(fence_entry.handle);
            }
        }
        if (!submitted_fences.empty()) {
            const auto* vk = services_.vk;
            const bool complete = services_.device != VK_NULL_HANDLE && vk != nullptr &&
                vk->vkWaitForFences != nullptr &&
                vk->vkWaitForFences(
                    services_.device, static_cast<uint32_t>(submitted_fences.size()),
                    submitted_fences.data(), VK_TRUE,
                    static_cast<uint64_t>(drain_ms) * 1000ULL * 1000ULL) == VK_SUCCESS;
            if (!complete) {
                if (services_.session_registry) {
                    if (services_.device_pending_retirements != nullptr) {
                        services_.device_pending_retirements->fetch_add(1u, std::memory_order_acq_rel);
                    }
                    services_.session_registry->defer_until_device_idle([self]() {
                        std::lock_guard retired_lock(self->mutex_);
                        self->destroy_native_handles();
                        if (self->services_.device_pending_retirements != nullptr) {
                            self->services_.device_pending_retirements->fetch_sub(
                                1u, std::memory_order_acq_rel);
                        }
                    });
                } else {
                    // A custom asynchronous dispatch without a device owner cannot prove retirement.
                    retained_without_device_owner_ = std::move(self);
                }
                return;
            }
        }
    }
    destroy_native_handles();
}

void VulkanResourceTable::destroy_native_handles() noexcept {
    const VkDevice device = services_.device;
    const QivVkDispatchTable* vk = services_.vk;

    // 0. Drop any parked submissions before destroying handles (they never reached the host queue).
    parked_submits_.clear();

    // 1. Drain all deferred retire callbacks while table maps remain intact so child
    //    destroys cleanly decrement parent refcounts and finalize pending-destroy parents.
    draining_for_teardown_ = true;
    while (!retire_queue_.empty() || !left_for_teardown_.empty()) {
        retire_queue_.drain_all();
        if (!left_for_teardown_.empty()) {
            std::vector<std::function<void()>> batch;
            batch.swap(left_for_teardown_);
            for (auto& fn : batch) {
                if (fn) {
                    fn();
                }
            }
        }
    }

    // 2. Command buffers -> Command pools
    if (device != VK_NULL_HANDLE && vk != nullptr && vk->vkFreeCommandBuffers != nullptr) {
        for (auto& [cb_id, cb] : command_buffers_) {
            (void)cb_id;
            if (cb.recorded_staging) {
                cb.recorded_staging.reset();
            }
            if (cb.handle != VK_NULL_HANDLE) {
                if (auto* pool = find_in_map(command_pools_, cb.pool_id);
                    pool != nullptr && pool->handle != VK_NULL_HANDLE) {
                    vk->vkFreeCommandBuffers(device, pool->handle, 1u, &cb.handle);
                }
                cb.handle = VK_NULL_HANDLE;
                track_live_handle(-1);
            }
        }
    }
    command_buffers_.clear();

    if (vk != nullptr) {
        destroy_map_handles(command_pools_, device, vk->vkDestroyCommandPool, *this);

        // 3. Framebuffers -> Pipelines -> Pipeline layouts
        destroy_map_handles(framebuffers_, device, vk->vkDestroyFramebuffer, *this);
        destroy_map_handles(pipelines_, device, vk->vkDestroyPipeline, *this);
        destroy_map_handles(pipeline_layouts_, device, vk->vkDestroyPipelineLayout, *this);

        // 4. Destroy descriptor pools (implicitly freeing their sets) before releasing handle credits.
        destroy_map_handles(descriptor_pools_, device, vk->vkDestroyDescriptorPool, *this);
        if (!descriptor_sets_.empty()) {
            const int32_t ds_count = static_cast<int32_t>(descriptor_sets_.size());
            descriptor_sets_.clear();
            descriptor_slot_capacity_ = 0u;
            track_live_handle(-ds_count);
        }

        auto destroy_dut = (vk->vkDestroyDescriptorUpdateTemplate != nullptr)
                               ? vk->vkDestroyDescriptorUpdateTemplate
                               : vk->vkDestroyDescriptorUpdateTemplateKHR;
        destroy_map_handles(descriptor_update_templates_, device, destroy_dut, *this);
        destroy_map_handles(descriptor_set_layouts_, device, vk->vkDestroyDescriptorSetLayout, *this);

        // 5. Render passes -> Shader modules -> Image views / Samplers / Buffer views
        destroy_map_handles(render_passes_, device, vk->vkDestroyRenderPass, *this);
        destroy_map_handles(shader_modules_, device, vk->vkDestroyShaderModule, *this);
        destroy_map_handles(image_views_, device, vk->vkDestroyImageView, *this);
        destroy_map_handles(samplers_, device, vk->vkDestroySampler, *this);
        destroy_map_handles(buffer_views_, device, vk->vkDestroyBufferView, *this);

        // 6. Images (including swapchain VkImage) & Buffers
        if (device != VK_NULL_HANDLE && vk->vkDestroyImage != nullptr) {
            for (auto& [img_id, img] : images_) {
                if (img.handle != VK_NULL_HANDLE) {
                    vk->vkDestroyImage(device, img.handle, nullptr);
                    img.handle = VK_NULL_HANDLE;
                    track_live_handle(-1);
                }
            }
        }
        images_.clear();
        transcoded_images_.clear();
        destroy_map_handles(buffers_, device, vk->vkDestroyBuffer, *this);

        // 7. Device memory (unmap first if mapped)
        if (device != VK_NULL_HANDLE && vk->vkFreeMemory != nullptr) {
            for (auto& [mem_id, mem] : memories_) {
                if (mem.mapped_ptr != nullptr && vk->vkUnmapMemory != nullptr &&
                    mem.handle != VK_NULL_HANDLE) {
                    vk->vkUnmapMemory(device, mem.handle);
                    mem.mapped_ptr = nullptr;
                }
                if (mem.handle != VK_NULL_HANDLE) {
                    vk->vkFreeMemory(device, mem.handle, nullptr);
                    mem.handle = VK_NULL_HANDLE;
                    track_live_handle(-1);
                }
            }
        }
        memories_.clear();
        if (services_.session_registry) {
            services_.session_registry->release_memory_split(
                total_memory_bytes_, host_visible_memory_bytes_, services_.principal);
        }
        host_visible_memory_bytes_ = 0ULL;
        total_memory_bytes_ = 0ULL;

        // 8. Swapchain DXGI bindings & their backing VkDeviceMemory
        for (auto& [img_id, binding] : swapchain_bindings_) {
            binding.vk_image = VK_NULL_HANDLE; // already destroyed in images_ loop
            if (device != VK_NULL_HANDLE && vk->vkFreeMemory != nullptr &&
                binding.vk_memory != VK_NULL_HANDLE) {
                vk->vkFreeMemory(device, binding.vk_memory, nullptr);
                binding.vk_memory = VK_NULL_HANDLE;
                track_live_handle(-1);
            }
#ifdef _WIN32
            binding.keyed_mutex.Reset();
            binding.d3d_texture.Reset();
#endif
        }
        swapchain_bindings_.clear();
        swapchain_cb_to_image_.clear();

        // 9. Fences / Semaphores / Events / Query pools
        destroy_map_handles(fences_, device, vk->vkDestroyFence, *this);
        destroy_map_handles(semaphores_, device, vk->vkDestroySemaphore, *this);
        destroy_map_handles(events_, device, vk->vkDestroyEvent, *this);
        destroy_map_handles(query_pools_, device, vk->vkDestroyQueryPool, *this);
    }
}

uint64_t VulkanResourceTable::completed_serial() const noexcept {
    if (services_.sync_thread == nullptr) {
        return std::numeric_limits<uint64_t>::max();
    }
    return services_.sync_thread->completed_serial();
}

bool VulkanResourceTable::wait_until_idle(uint64_t last_use_serial, uint32_t timeout_ms) const noexcept {
    if (services_.sync_thread == nullptr ||
        last_use_serial <= services_.sync_thread->completed_serial()) {
        return true;
    }
    return services_.sync_thread->wait_for_serial(last_use_serial, timeout_ms);
}

VkResult VulkanResourceTable::wait_for_serial_unlocked(
    std::unique_lock<std::mutex>& table_lock,
    uint64_t last_use_serial,
    bool* out_waited,
    uint32_t timeout_ms) noexcept {
    if (out_waited != nullptr) {
        *out_waited = false;
    }
    if (last_use_serial == 0ULL || last_use_serial <= completed_serial()) {
        return VK_SUCCESS;
    }
    if (out_waited != nullptr) {
        *out_waited = true;
    }
    constexpr uint32_t kSliceMs = 20u;
    const uint32_t max_slices = (timeout_ms + kSliceMs - 1u) / kSliceMs;
    bool completed = false;
    {
        ScopedTableUnlockForWait unlock_for_wait(table_lock);
        for (uint32_t slice = 0u;
             slice < max_slices && !completed && !abort_requested() &&
                 !is_destroyed() && !protocol_violated();
             ++slice) {
            const uint32_t remaining =
                (timeout_ms > slice * kSliceMs) ? (timeout_ms - slice * kSliceMs) : kSliceMs;
            completed = wait_until_idle(last_use_serial, std::min(kSliceMs, remaining));
        }
    }
    if (abort_requested() || is_destroyed() || protocol_violated()) {
        return VK_ERROR_DEVICE_LOST;
    }
    if (!completed && last_use_serial > completed_serial()) {
        mark_protocol_violation();
        return VK_ERROR_DEVICE_LOST;
    }
    return VK_SUCCESS;
}

uint64_t VulkanResourceTable::max_command_pool_last_use_serial(uint64_t pool_id) const noexcept {
    uint64_t max_serial = 0ULL;
    if (const auto it = command_pools_.find(pool_id); it != command_pools_.end()) {
        max_serial = it->second.last_use_serial;
    }
    for (const auto& [cb_id, cb] : command_buffers_) {
        (void)cb_id;
        if (cb.pool_id == pool_id && cb.last_use_serial > max_serial) {
            max_serial = cb.last_use_serial;
        }
    }
    return max_serial;
}

uint64_t VulkanResourceTable::max_descriptor_pool_last_use_serial(uint64_t pool_id) const noexcept {
    uint64_t max_serial = 0ULL;
    if (const auto it = descriptor_pools_.find(pool_id); it != descriptor_pools_.end()) {
        max_serial = it->second.last_use_serial;
    }
    for (const auto& [ds_id, ds] : descriptor_sets_) {
        (void)ds_id;
        if (ds.pool_id == pool_id && ds.last_use_serial > max_serial) {
            max_serial = ds.last_use_serial;
        }
    }
    return max_serial;
}

void VulkanResourceTable::retire_or_destroy(uint64_t last_use_serial, std::function<void()> destroy) {
    if (!destroy) {
        return;
    }
    if (draining_for_teardown_ || last_use_serial <= completed_serial()) {
        destroy();
        return;
    }
    if (retire_queue_.push(last_use_serial, destroy)) {
        return;
    }
    // Queue is full: wait up to 2 seconds for the oldest serial, drain, and retry.
    const uint64_t oldest = retire_queue_.oldest_serial();
    if (!wait_until_idle(oldest, 2000u)) {
        mark_protocol_violation();
    }
    (void)retire_queue_.drain(completed_serial());
    if (!retire_queue_.push(last_use_serial, destroy)) {
        mark_protocol_violation();
        left_for_teardown_.push_back(std::move(destroy));
    }
}

size_t VulkanResourceTable::drain_retire_queue() {
    if (retire_queue_.empty()) {
        return 0u;
    }
    return retire_queue_.drain(completed_serial());
}

void VulkanResourceTable::finalize_free_memory(uint64_t mem_id) {
    auto* mem = find_memory(mem_id);
    if (mem == nullptr) {
        return;
    }
    const uint64_t last_use = mem->last_use_serial;
    const VkDeviceMemory native = mem->handle;
    const bool was_mapped = (mem->mapped_ptr != nullptr);
    uint64_t alloc_bytes = 0ULL;
    bool host_visible = false;
    (void)erase_memory_keep_quota(mem_id, alloc_bytes, host_visible);

    retire_or_destroy(
        last_use,
        [this, device = services_.device, vk = services_.vk, native, was_mapped, alloc_bytes, host_visible]() {
            if (was_mapped && native != VK_NULL_HANDLE && vk != nullptr && vk->vkUnmapMemory != nullptr) {
                vk->vkUnmapMemory(device, native);
            }
            if (native != VK_NULL_HANDLE && vk != nullptr && vk->vkFreeMemory != nullptr) {
                vk->vkFreeMemory(device, native, nullptr);
                track_live_handle(-1);
            }
            release_detached_memory_quota(alloc_bytes, host_visible);
        });
}

void VulkanResourceTable::release_memory_bind_ref(uint64_t mem_id) {
    if (mem_id == 0ULL) {
        return;
    }
    auto* mem = find_memory(mem_id);
    if (mem == nullptr) {
        return;
    }
    if (mem->bind_count > 0u) {
        --mem->bind_count;
    }
    if (mem->pending_free && mem->bind_count == 0u) {
        finalize_free_memory(mem_id);
    }
}

void VulkanResourceTable::finalize_destroy_buffer(uint64_t buf_id) {
    auto* buf = find_buffer(buf_id);
    if (buf == nullptr) {
        return;
    }
    const uint64_t last_use = buf->last_use_serial;
    const VkBuffer native = buf->handle;
    const uint64_t bound_mem_id = buf->bound_memory_id;
    (void)erase_buffer(buf_id);

    retire_or_destroy(
        last_use,
        [this, device = services_.device, vk = services_.vk, native, bound_mem_id]() {
            if (native != VK_NULL_HANDLE && vk != nullptr && vk->vkDestroyBuffer != nullptr) {
                vk->vkDestroyBuffer(device, native, nullptr);
                track_live_handle(-1);
            }
            release_memory_bind_ref(bound_mem_id);
        });
}

void VulkanResourceTable::release_buffer_view_ref(uint64_t buf_id) {
    if (buf_id == 0ULL) {
        return;
    }
    auto* buf = find_buffer(buf_id);
    if (buf == nullptr) {
        return;
    }
    if (buf->view_ref_count > 0u) {
        --buf->view_ref_count;
    }
    if (buf->pending_destroy && buf->view_ref_count == 0u) {
        finalize_destroy_buffer(buf_id);
    }
}

void VulkanResourceTable::finalize_destroy_buffer_view(uint64_t bv_id) {
    auto* bv = find_buffer_view(bv_id);
    if (bv == nullptr) {
        return;
    }
    const uint64_t last_use = bv->last_use_serial;
    const VkBufferView native = bv->handle;
    const uint64_t parent_buf_id = bv->buffer_id;
    (void)erase_buffer_view(bv_id);

    retire_or_destroy(
        last_use,
        [this, device = services_.device, vk = services_.vk, native, parent_buf_id]() {
            if (native != VK_NULL_HANDLE && vk != nullptr && vk->vkDestroyBufferView != nullptr) {
                vk->vkDestroyBufferView(device, native, nullptr);
                track_live_handle(-1);
            }
            release_buffer_view_ref(parent_buf_id);
        });
}

void VulkanResourceTable::finalize_destroy_image(uint64_t image_id) {
    auto* img = find_image(image_id);
    if (img == nullptr) {
        return;
    }
    const uint64_t bound_mem_id = img->bound_memory_id;
    if (retire_swapchain_image(image_id)) {
        release_memory_bind_ref(bound_mem_id);
        return;
    }
    const uint64_t last_use = img->last_use_serial;
    const VkImage native = img->handle;
    (void)erase_image(image_id);
    erase_transcoded_image(image_id);

    retire_or_destroy(
        last_use,
        [this, device = services_.device, vk = services_.vk, native, bound_mem_id]() {
            if (native != VK_NULL_HANDLE && vk != nullptr && vk->vkDestroyImage != nullptr) {
                vk->vkDestroyImage(device, native, nullptr);
                track_live_handle(-1);
            }
            release_memory_bind_ref(bound_mem_id);
        });
}

void VulkanResourceTable::release_image_view_ref(uint64_t image_id) {
    if (image_id == 0ULL) {
        return;
    }
    auto* img = find_image(image_id);
    if (img == nullptr) {
        return;
    }
    if (img->view_ref_count > 0u) {
        --img->view_ref_count;
    }
    if (img->pending_destroy && img->view_ref_count == 0u) {
        finalize_destroy_image(image_id);
    }
}

void VulkanResourceTable::finalize_destroy_image_view(uint64_t iv_id) {
    auto* iv = find_image_view(iv_id);
    if (iv == nullptr) {
        return;
    }
    const uint64_t last_use = iv->last_use_serial;
    const VkImageView native = iv->handle;
    const uint64_t parent_img_id = iv->image_id;
    (void)erase_image_view(iv_id);

    retire_or_destroy(
        last_use,
        [this, device = services_.device, vk = services_.vk, native, parent_img_id]() {
            if (native != VK_NULL_HANDLE && vk != nullptr && vk->vkDestroyImageView != nullptr) {
                vk->vkDestroyImageView(device, native, nullptr);
                track_live_handle(-1);
            }
            release_image_view_ref(parent_img_id);
        });
}

void VulkanResourceTable::release_image_view_fb_ref(uint64_t iv_id) {
    if (iv_id == 0ULL) {
        return;
    }
    auto* iv = find_image_view(iv_id);
    if (iv == nullptr) {
        return;
    }
    if (iv->fb_ref_count > 0u) {
        --iv->fb_ref_count;
    }
    if (iv->pending_destroy && iv->fb_ref_count == 0u) {
        finalize_destroy_image_view(iv_id);
    }
}

void VulkanResourceTable::finalize_destroy_framebuffer(uint64_t fb_id) {
    auto* fb = find_framebuffer(fb_id);
    if (fb == nullptr) {
        return;
    }
    const uint64_t last_use = fb->last_use_serial;
    const VkFramebuffer native = fb->handle;
    std::vector<uint64_t> view_refs = std::move(fb->view_ids);
    (void)erase_framebuffer(fb_id);

    retire_or_destroy(
        last_use,
        [this, device = services_.device, vk = services_.vk, native, view_refs = std::move(view_refs)]() {
            if (native != VK_NULL_HANDLE && vk != nullptr && vk->vkDestroyFramebuffer != nullptr) {
                vk->vkDestroyFramebuffer(device, native, nullptr);
                track_live_handle(-1);
            }
            for (uint64_t vid : view_refs) {
                release_image_view_fb_ref(vid);
            }
        });
}

void VulkanResourceTable::track_live_handle(int32_t delta) noexcept {
    if (live_counters_) {
        live_counters_->track(delta);
    }
}

namespace {

void reset_cb_recorded_state(VulkanResourceTable::CommandBufferEntry& cb) noexcept {
    ++cb.record_epoch;
    cb.begin_flags = 0u;
    cb.clear_recorded_metadata();
}

void invalidate_primaries_referencing_set(
    std::unordered_map<uint64_t, VulkanResourceTable::CommandBufferEntry>& command_buffers,
    const std::unordered_set<uint64_t>& secondary_ids) noexcept {
    if (secondary_ids.empty()) {
        return;
    }
    for (auto& [cb_id, cb] : command_buffers) {
        (void)cb_id;
        for (const auto& sec_ref : cb.executed_secondary_cbs) {
            if (secondary_ids.contains(sec_ref.cb_id)) {
                reset_cb_recorded_state(cb);
                break;
            }
        }
    }
}

} // namespace

void VulkanResourceTable::clear_command_buffers_for_pool(uint64_t pool_id) noexcept {
    std::unordered_set<uint64_t> cleared_ids;
    for (auto& [cb_id, cb] : command_buffers_) {
        if (cb.pool_id == pool_id) {
            reset_cb_recorded_state(cb);
            cb.begun_since_reset = false;
            cleared_ids.insert(cb_id);
        }
    }
    invalidate_primaries_referencing_set(command_buffers_, cleared_ids);
}

void VulkanResourceTable::invalidate_primary_cbs_referencing(uint64_t secondary_cb_id) noexcept {
    if (secondary_cb_id == 0ULL) {
        return;
    }
    for (auto& [cb_id, cb] : command_buffers_) {
        (void)cb_id;
        for (const auto& sec_ref : cb.executed_secondary_cbs) {
            if (sec_ref.cb_id == secondary_cb_id) {
                reset_cb_recorded_state(cb);
                break;
            }
        }
    }
}

bool VulkanResourceTable::try_reserve_global_memory(
    uint64_t alloc_bytes,
    bool host_visible) noexcept {
    if (!services_.session_registry) {
        return true;
    }
    return services_.session_registry->try_reserve_memory(
        alloc_bytes, host_visible, services_.principal);
}

void VulkanResourceTable::release_global_memory(
    uint64_t alloc_bytes,
    bool host_visible) noexcept {
    if (services_.session_registry) {
        services_.session_registry->release_memory(
            alloc_bytes, host_visible, services_.principal);
    }
}

bool VulkanResourceTable::can_allocate_buffer(size_t count) const noexcept {
    return can_allocate_in_map(buffers_, count);
}
bool VulkanResourceTable::can_allocate_buffer_view(size_t count) const noexcept {
    return can_allocate_in_map(buffer_views_, count);
}
bool VulkanResourceTable::can_allocate_image(size_t count) const noexcept {
    return can_allocate_in_map(images_, count);
}
bool VulkanResourceTable::can_allocate_image_view(size_t count) const noexcept {
    return can_allocate_in_map(image_views_, count);
}
bool VulkanResourceTable::can_allocate_sampler(size_t count) const noexcept {
    return can_allocate_in_map(samplers_, count);
}
bool VulkanResourceTable::can_reserve_memory_bytes(
    uint64_t alloc_bytes,
    bool host_visible) const noexcept {
    if (alloc_bytes == 0ULL) {
        return false;
    }
    if (alloc_bytes > kMaxTotalSessionMemoryBytes ||
        total_memory_bytes_ > kMaxTotalSessionMemoryBytes - alloc_bytes) {
        return false;
    }
    if (host_visible) {
        if (alloc_bytes > kMaxMappedMemoryBytes ||
            host_visible_memory_bytes_ > kMaxMappedMemoryBytes - alloc_bytes) {
            return false;
        }
    }
    if (services_.session_registry) {
        if (!services_.session_registry->can_reserve_memory(
                alloc_bytes, host_visible, services_.principal)) {
            return false;
        }
    }
    return true;
}

bool VulkanResourceTable::try_charge_swapchain_memory(uint64_t bytes) noexcept {
    if (!can_reserve_memory_bytes(bytes, /*host_visible=*/false)) {
        return false;
    }
    if (!try_reserve_global_memory(bytes, /*host_visible=*/false)) {
        return false;
    }
    total_memory_bytes_ += bytes;
    return true;
}

void VulkanResourceTable::release_swapchain_memory(uint64_t bytes) noexcept {
    if (bytes == 0ULL) {
        return;
    }
    total_memory_bytes_ -= std::min(total_memory_bytes_, bytes);
    release_global_memory(bytes, /*host_visible=*/false);
}

bool VulkanResourceTable::can_allocate_memory(uint64_t alloc_bytes, bool host_visible) const noexcept {
    if (!can_allocate_in_map(memories_, 1u)) {
        return false;
    }
    return can_reserve_memory_bytes(alloc_bytes, host_visible);
}
bool VulkanResourceTable::can_allocate_shader_module(size_t count) const noexcept {
    return can_allocate_in_map(shader_modules_, count);
}
bool VulkanResourceTable::can_allocate_descriptor_set_layout(size_t count) const noexcept {
    return can_allocate_in_map(descriptor_set_layouts_, count);
}
bool VulkanResourceTable::can_allocate_pipeline_layout(size_t count) const noexcept {
    return can_allocate_in_map(pipeline_layouts_, count);
}
bool VulkanResourceTable::can_allocate_descriptor_pool(size_t count) const noexcept {
    return can_allocate_in_map(descriptor_pools_, count);
}
bool VulkanResourceTable::can_allocate_descriptor_set(size_t count) const noexcept {
    return can_allocate_in_map(descriptor_sets_, count);
}
bool VulkanResourceTable::can_allocate_descriptor_update_template(size_t count) const noexcept {
    return can_allocate_in_map(descriptor_update_templates_, count);
}
bool VulkanResourceTable::can_allocate_render_pass(size_t count) const noexcept {
    return can_allocate_in_map(render_passes_, count);
}
bool VulkanResourceTable::can_allocate_framebuffer(size_t count) const noexcept {
    return can_allocate_in_map(framebuffers_, count);
}
bool VulkanResourceTable::can_allocate_pipeline(size_t count) const noexcept {
    return can_allocate_in_map(pipelines_, count);
}
bool VulkanResourceTable::can_allocate_command_pool(size_t count) const noexcept {
    return can_allocate_in_map(command_pools_, count);
}
bool VulkanResourceTable::can_allocate_command_buffer(size_t count) const noexcept {
    return can_allocate_in_map(command_buffers_, count);
}
bool VulkanResourceTable::can_allocate_fence(size_t count) const noexcept {
    return can_allocate_in_map(fences_, count);
}
bool VulkanResourceTable::can_allocate_semaphore(size_t count) const noexcept {
    return can_allocate_in_map(semaphores_, count);
}
bool VulkanResourceTable::can_allocate_event(size_t count) const noexcept {
    return can_allocate_in_map(events_, count);
}
bool VulkanResourceTable::can_allocate_query_pool(size_t count) const noexcept {
    return can_allocate_in_map(query_pools_, count);
}

uint64_t VulkanResourceTable::add_buffer(VulkanHandleReservation& allocation, BufferEntry entry) {
    const uint64_t id = alloc_id();
    buffers_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::BufferEntry* VulkanResourceTable::find_buffer(uint64_t id) noexcept {
    return find_in_map(buffers_, id);
}
bool VulkanResourceTable::erase_buffer(uint64_t id) noexcept {
    return buffers_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_buffer_view(VulkanHandleReservation& allocation, BufferViewEntry entry) {
    const uint64_t id = alloc_id();
    buffer_views_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::BufferViewEntry* VulkanResourceTable::find_buffer_view(uint64_t id) noexcept {
    return find_in_map(buffer_views_, id);
}
bool VulkanResourceTable::erase_buffer_view(uint64_t id) noexcept {
    return buffer_views_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_image(VulkanHandleReservation& allocation, ImageEntry entry) {
    const uint64_t id = alloc_id();
    images_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::ImageEntry* VulkanResourceTable::find_image(uint64_t id) noexcept {
    return find_in_map(images_, id);
}
bool VulkanResourceTable::erase_image(uint64_t id) noexcept {
    return images_.erase(id) > 0u;
}

void VulkanResourceTable::set_transcoded_image(uint64_t image_id, TranscodedImageInfo info) {
    transcoded_images_.insert_or_assign(image_id, info);
}
const TranscodedImageInfo* VulkanResourceTable::find_transcoded_image(uint64_t image_id) const noexcept {
    return find_in_map(transcoded_images_, image_id);
}
void VulkanResourceTable::erase_transcoded_image(uint64_t image_id) noexcept {
    transcoded_images_.erase(image_id);
}

void VulkanResourceTable::set_swapchain_binding(uint64_t image_id, SwapchainBindingInfo info) {
    if (auto prev = swapchain_bindings_.find(image_id); prev != swapchain_bindings_.end()) {
        if (auto cbit = swapchain_cb_to_image_.find(prev->second.angle_cb_id);
            cbit != swapchain_cb_to_image_.end() && cbit->second == image_id) {
            swapchain_cb_to_image_.erase(cbit);
        }
    }
    const uint32_t cb_id = info.angle_cb_id;
    swapchain_bindings_.insert_or_assign(image_id, std::move(info));
    if (cb_id != 0u) {
        swapchain_cb_to_image_.insert_or_assign(cb_id, image_id);
    }
}
const SwapchainBindingInfo* VulkanResourceTable::find_swapchain_binding(uint64_t image_id) const noexcept {
    return find_in_map(swapchain_bindings_, image_id);
}
SwapchainBindingInfo* VulkanResourceTable::find_swapchain_binding_mut(uint64_t image_id) noexcept {
    return find_in_map(swapchain_bindings_, image_id);
}
uint64_t VulkanResourceTable::swapchain_image_for_color_buffer(uint32_t angle_cb_id) const noexcept {
    if (angle_cb_id == 0u) {
        return 0ULL;
    }
    const auto it = swapchain_cb_to_image_.find(angle_cb_id);
    return (it != swapchain_cb_to_image_.end()) ? it->second : 0ULL;
}
void VulkanResourceTable::set_swapchain_pending_ticket(uint64_t image_id, uint64_t ticket) noexcept {
    std::lock_guard lock(mutex_);
    if (auto* b = find_in_map(swapchain_bindings_, image_id)) {
        b->pending_copy_ticket = ticket;
    }
}
bool VulkanResourceTable::erase_swapchain_binding(uint64_t image_id, SwapchainBindingInfo& out_removed) noexcept {
    auto it = swapchain_bindings_.find(image_id);
    if (it == swapchain_bindings_.end()) {
        return false;
    }
    if (auto cbit = swapchain_cb_to_image_.find(it->second.angle_cb_id);
        cbit != swapchain_cb_to_image_.end() && cbit->second == image_id) {
        swapchain_cb_to_image_.erase(cbit);
    }
    out_removed = std::move(it->second);
    swapchain_bindings_.erase(it);
    return true;
}

BindAdmission admit_color_buffer_bind(
    const VulkanResourceTable& table,
    uint32_t angle_cb_id,
    uint32_t width,
    uint32_t height) noexcept {
    if (const uint64_t existing = table.swapchain_image_for_color_buffer(angle_cb_id);
        existing != 0ULL) {
        return {
            .kind = BindAdmission::Kind::UseExisting,
            .existing_image_id = existing,
            .charge_bytes = 0ULL,
            .refuse_with = VK_SUCCESS,
        };
    }
    if (angle_cb_id == 0u || width == 0u || height == 0u || width > 8192u || height > 8192u) {
        return {
            .kind = BindAdmission::Kind::Refuse,
            .existing_image_id = 0ULL,
            .charge_bytes = 0ULL,
            .refuse_with = VK_ERROR_INVALID_EXTERNAL_HANDLE,
        };
    }
    if (table.swapchain_binding_count() >= VulkanResourceTable::kMaxSwapchainBindingsPerSession ||
        !table.can_allocate_image()) {
        return {};
    }
    const uint64_t bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4ULL;
    if (!table.can_reserve_memory_bytes(bytes, /*host_visible=*/false)) {
        return {};
    }
    return {
        .kind = BindAdmission::Kind::Admit,
        .existing_image_id = 0ULL,
        .charge_bytes = bytes,
        .refuse_with = VK_SUCCESS,
    };
}

uint64_t VulkanResourceTable::add_image_view(VulkanHandleReservation& allocation, ImageViewEntry entry) {
    const uint64_t id = alloc_id();
    image_views_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::ImageViewEntry* VulkanResourceTable::find_image_view(uint64_t id) noexcept {
    return find_in_map(image_views_, id);
}
bool VulkanResourceTable::erase_image_view(uint64_t id) noexcept {
    return image_views_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_sampler(VulkanHandleReservation& allocation, SamplerEntry entry) {
    const uint64_t id = alloc_id();
    samplers_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::SamplerEntry* VulkanResourceTable::find_sampler(uint64_t id) noexcept {
    return find_in_map(samplers_, id);
}
bool VulkanResourceTable::erase_sampler(uint64_t id) noexcept {
    return samplers_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_memory(VulkanHandleReservation& allocation, MemoryEntry entry) {
    const uint64_t id = alloc_id();
    total_memory_bytes_ += entry.allocation_size;
    if (entry.host_visible) {
        host_visible_memory_bytes_ += entry.allocation_size;
    }
    memories_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::MemoryEntry* VulkanResourceTable::find_memory(uint64_t id) noexcept {
    return find_in_map(memories_, id);
}
bool VulkanResourceTable::erase_memory(uint64_t id) noexcept {
    uint64_t alloc_size = 0ULL;
    bool host_visible = false;
    if (!erase_memory_keep_quota(id, alloc_size, host_visible)) {
        return false;
    }
    release_detached_memory_quota(alloc_size, host_visible);
    return true;
}

bool VulkanResourceTable::erase_memory_keep_quota(
    uint64_t id, uint64_t& out_alloc_bytes, bool& out_host_visible) noexcept {
    auto it = memories_.find(id);
    if (it == memories_.end()) {
        out_alloc_bytes = 0ULL;
        out_host_visible = false;
        return false;
    }
    out_alloc_bytes = it->second.allocation_size;
    out_host_visible = it->second.host_visible;
    memories_.erase(it);
    return true;
}

void VulkanResourceTable::release_detached_memory_quota(uint64_t alloc_bytes, bool host_visible) noexcept {
    total_memory_bytes_ -= std::min(total_memory_bytes_, alloc_bytes);
    if (host_visible) {
        host_visible_memory_bytes_ -= std::min(host_visible_memory_bytes_, alloc_bytes);
    }
    release_global_memory(alloc_bytes, host_visible);
}

uint64_t VulkanResourceTable::add_shader_module(VulkanHandleReservation& allocation, ShaderModuleEntry entry) {
    const uint64_t id = alloc_id();
    shader_modules_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::ShaderModuleEntry* VulkanResourceTable::find_shader_module(uint64_t id) noexcept {
    return find_in_map(shader_modules_, id);
}
bool VulkanResourceTable::erase_shader_module(uint64_t id) noexcept {
    return shader_modules_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_descriptor_set_layout(VulkanHandleReservation& allocation, DescriptorSetLayoutEntry entry) {
    const uint64_t id = alloc_id();
    descriptor_set_layouts_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::DescriptorSetLayoutEntry* VulkanResourceTable::find_descriptor_set_layout(uint64_t id) noexcept {
    return find_in_map(descriptor_set_layouts_, id);
}
bool VulkanResourceTable::erase_descriptor_set_layout(uint64_t id) noexcept {
    return descriptor_set_layouts_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_pipeline_layout(VulkanHandleReservation& allocation, PipelineLayoutEntry entry) {
    const uint64_t id = alloc_id();
    pipeline_layouts_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::PipelineLayoutEntry* VulkanResourceTable::find_pipeline_layout(uint64_t id) noexcept {
    return find_in_map(pipeline_layouts_, id);
}
bool VulkanResourceTable::erase_pipeline_layout(uint64_t id) noexcept {
    return pipeline_layouts_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_descriptor_pool(VulkanHandleReservation& allocation, DescriptorPoolEntry entry) {
    const uint64_t id = alloc_id();
    descriptor_pools_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::DescriptorPoolEntry* VulkanResourceTable::find_descriptor_pool(uint64_t id) noexcept {
    return find_in_map(descriptor_pools_, id);
}
uint32_t VulkanResourceTable::erase_descriptor_sets_for_pool(uint64_t pool_id) noexcept {
    uint32_t erased = 0u;
    for (auto it = descriptor_sets_.begin(); it != descriptor_sets_.end();) {
        if (it->second.pool_id == pool_id) {
            descriptor_slot_capacity_ -= it->second.slot_capacity;
            it = descriptor_sets_.erase(it);
            ++erased;
        } else {
            ++it;
        }
    }
    if (erased > 0u) {
        track_live_handle(-static_cast<int32_t>(erased));
    }
    return erased;
}
bool VulkanResourceTable::erase_descriptor_pool(uint64_t id) noexcept {
    return descriptor_pools_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_descriptor_set(VulkanHandleReservation& allocation, DescriptorSetEntry entry) {
    const uint64_t id = alloc_id();
    const size_t slot_capacity = entry.slot_capacity;
    descriptor_sets_.emplace(id, std::move(entry));
    descriptor_slot_capacity_ += slot_capacity;
    allocation.commit();
    return id;
}
VulkanResourceTable::DescriptorSetEntry* VulkanResourceTable::find_descriptor_set(uint64_t id) noexcept {
    return find_in_map(descriptor_sets_, id);
}
bool VulkanResourceTable::erase_descriptor_set(uint64_t id) noexcept {
    const auto it = descriptor_sets_.find(id);
    if (it == descriptor_sets_.end()) {
        return false;
    }
    descriptor_slot_capacity_ -= it->second.slot_capacity;
    descriptor_sets_.erase(it);
    return true;
}

void VulkanResourceTable::commit_descriptor_slots(DescriptorSetEntry& set, DescriptorSlots slots) noexcept {
    assert(slots.size() <= set.slot_capacity);
    set.slots.swap(slots);
    ++set.update_generation;
}

bool VulkanResourceTable::immutable_samplers_live(const DescriptorLayoutBindings& bindings) noexcept {
    for (const auto& [binding, spec] : bindings) {
        for (uint64_t id : spec.immutable_sampler_ids) {
            const auto* sampler = find_sampler(id);
            if (sampler == nullptr || sampler->handle == VK_NULL_HANDLE) {
                return false;
            }
        }
    }
    return true;
}

uint64_t VulkanResourceTable::add_descriptor_update_template(VulkanHandleReservation& allocation, DescriptorUpdateTemplateEntry entry) {
    const uint64_t id = alloc_id();
    descriptor_update_templates_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::DescriptorUpdateTemplateEntry*
VulkanResourceTable::find_descriptor_update_template(uint64_t id) noexcept {
    return find_in_map(descriptor_update_templates_, id);
}
bool VulkanResourceTable::erase_descriptor_update_template(uint64_t id) noexcept {
    return descriptor_update_templates_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_render_pass(VulkanHandleReservation& allocation, RenderPassEntry entry) {
    const uint64_t id = alloc_id();
    render_passes_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::RenderPassEntry* VulkanResourceTable::find_render_pass(uint64_t id) noexcept {
    return find_in_map(render_passes_, id);
}
bool VulkanResourceTable::erase_render_pass(uint64_t id) noexcept {
    return render_passes_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_framebuffer(VulkanHandleReservation& allocation, FramebufferEntry entry) {
    const uint64_t id = alloc_id();
    framebuffers_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::FramebufferEntry* VulkanResourceTable::find_framebuffer(uint64_t id) noexcept {
    return find_in_map(framebuffers_, id);
}
bool VulkanResourceTable::erase_framebuffer(uint64_t id) noexcept {
    return framebuffers_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_pipeline(VulkanHandleReservation& allocation, PipelineEntry entry) {
    const uint64_t id = alloc_id();
    pipelines_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::PipelineEntry* VulkanResourceTable::find_pipeline(uint64_t id) noexcept {
    return find_in_map(pipelines_, id);
}
bool VulkanResourceTable::erase_pipeline(uint64_t id) noexcept {
    return pipelines_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_command_pool(VulkanHandleReservation& allocation, CommandPoolEntry entry) {
    const uint64_t id = alloc_id();
    command_pools_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::CommandPoolEntry* VulkanResourceTable::find_command_pool(uint64_t id) noexcept {
    return find_in_map(command_pools_, id);
}
uint32_t VulkanResourceTable::erase_command_buffers_for_pool(uint64_t pool_id) noexcept {
    uint32_t erased = 0u;
    std::unordered_set<uint64_t> erased_ids;
    for (auto it = command_buffers_.begin(); it != command_buffers_.end();) {
        if (it->second.pool_id == pool_id) {
            erased_ids.insert(it->first);
            it = command_buffers_.erase(it);
            ++erased;
        } else {
            ++it;
        }
    }
    invalidate_primaries_referencing_set(command_buffers_, erased_ids);
    if (erased > 0u) {
        track_live_handle(-static_cast<int32_t>(erased));
    }
    return erased;
}
bool VulkanResourceTable::erase_command_pool(uint64_t id) noexcept {
    return command_pools_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_command_buffer(VulkanHandleReservation& allocation, CommandBufferEntry entry) {
    const uint64_t id = alloc_id();
    command_buffers_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::CommandBufferEntry* VulkanResourceTable::find_command_buffer(uint64_t id) noexcept {
    return find_in_map(command_buffers_, id);
}
bool VulkanResourceTable::erase_command_buffer(uint64_t id) noexcept {
    return command_buffers_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_fence(VulkanHandleReservation& allocation, FenceEntry entry) {
    const uint64_t id = alloc_id();
    fences_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::FenceEntry* VulkanResourceTable::find_fence(uint64_t id) noexcept {
    return find_in_map(fences_, id);
}
bool VulkanResourceTable::erase_fence(uint64_t id) noexcept {
    return fences_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_semaphore(VulkanHandleReservation& allocation, SemaphoreEntry entry) {
    const uint64_t id = alloc_id();
    semaphores_.emplace(id, entry);
    allocation.commit();
    return id;
}
VulkanResourceTable::SemaphoreEntry* VulkanResourceTable::find_semaphore(uint64_t id) noexcept {
    return find_in_map(semaphores_, id);
}
bool VulkanResourceTable::erase_semaphore(uint64_t id) noexcept {
    return semaphores_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_event(VulkanHandleReservation& allocation, EventEntry entry) {
    const uint64_t id = alloc_id();
    events_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::EventEntry* VulkanResourceTable::find_event(uint64_t id) noexcept {
    return find_in_map(events_, id);
}
bool VulkanResourceTable::erase_event(uint64_t id) noexcept {
    return events_.erase(id) > 0u;
}

uint64_t VulkanResourceTable::add_query_pool(VulkanHandleReservation& allocation, QueryPoolEntry entry) {
    const uint64_t id = alloc_id();
    query_pools_.emplace(id, std::move(entry));
    allocation.commit();
    return id;
}
VulkanResourceTable::QueryPoolEntry* VulkanResourceTable::find_query_pool(uint64_t id) noexcept {
    return find_in_map(query_pools_, id);
}
bool VulkanResourceTable::erase_query_pool(uint64_t id) noexcept {
    return query_pools_.erase(id) > 0u;
}

} // namespace qiv::gfx

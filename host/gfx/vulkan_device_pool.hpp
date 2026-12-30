// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#ifdef _WIN32
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include "devices/guest_principal.hpp"
#include "gfx/vulkan_sync_thread.hpp"
#include "vk_qiv_dispatch.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace qiv::gfx {

// One isolated VkDevice + queue + transient command pool + per-UID pipeline cache + sync thread.
// App UIDs (>= 10000) NEVER share a VkDevicePoolEntry with any other app UID or system UID.
struct VkDevicePoolEntry {
    uint32_t uid = 0u;
    bool is_system = false;
    bool bda_enabled = false;

    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t graphics_queue_family = 0u;
    VkCommandPool transient_cmd_pool = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    QivVkDispatchTable vk{};
    PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress = nullptr;
    std::unique_ptr<VulkanSyncThread> sync_thread;

    std::mutex queue_mutex;
    std::mutex cmd_pool_mutex;
    std::mutex pipeline_cache_mutex;

    uint32_t active_leases = 0u;
    std::atomic<uint32_t> pending_retirements{0u};
    uint64_t last_release_ms = 0ULL;
    bool evicted = false;
};

struct VkDevicePoolCallbacks {
    std::function<std::expected<std::shared_ptr<VkDevicePoolEntry>, VkResult>(
        uint32_t uid, bool is_system)> create_device;
    std::function<void(VkDevicePoolEntry&)> wait_idle;
    std::function<void(VkDevicePoolEntry&)> destroy_device;
    std::function<uint64_t()> now_ms;
};

class VkDevicePool;

// RAII lease keeping an entry's VkDevice pinned against eviction while a session is open.
class VkDeviceLease {
public:
    VkDeviceLease() noexcept = default;
    VkDeviceLease(VkDevicePool* pool, std::shared_ptr<VkDevicePoolEntry> entry) noexcept;
    ~VkDeviceLease();

    VkDeviceLease(const VkDeviceLease&) = delete;
    VkDeviceLease& operator=(const VkDeviceLease&) = delete;
    VkDeviceLease(VkDeviceLease&& other) noexcept;
    VkDeviceLease& operator=(VkDeviceLease&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return entry_ != nullptr; }
    [[nodiscard]] const std::shared_ptr<VkDevicePoolEntry>& entry() const noexcept { return entry_; }

    void reset() noexcept;

private:
    VkDevicePool* pool_ = nullptr;
    std::shared_ptr<VkDevicePoolEntry> entry_;
};

// Manages 1 system VkDevice (for trusted uid < 10000 services) + up to K = 16 strictly
// isolated per-app-UID VkDevices, unlocking honest Vulkan 1.3 bufferDeviceAddress (D5/G7)
// without cross-app GPU virtual-address exposure.
class VkDevicePool {
public:
    static constexpr uint32_t kMaxAppUidDevices = 16u;
    static constexpr uint64_t kIdleEvictMs = 15000ULL;

    explicit VkDevicePool(VkDevicePoolCallbacks callbacks);
    ~VkDevicePool();

    VkDevicePool(const VkDevicePool&) = delete;
    VkDevicePool& operator=(const VkDevicePool&) = delete;

    // Optional injection of pre-created system VkDevice (owned/destroyed by VulkanBackend).
    void attach_external_system_entry(std::shared_ptr<VkDevicePoolEntry> system_entry);

    // Acquires a lease for `who`.
    // - System principals share the single system VkDevice.
    // - App UIDs receive a strictly isolated per-UID VkDevice.
    // - When K = 16 app devices exist, evicts only a strictly idle entry (0 leases, 0 pending
    //   retirements) or returns VK_ERROR_TOO_MANY_OBJECTS (never aliases another UID).
    [[nodiscard]] std::expected<VkDeviceLease, VkResult> acquire_for_principal(
        const qiv::devices::GuestPrincipal& who);

    // Evicts all strictly-idle per-UID devices whose last_release_ms is older than kIdleEvictMs.
    void evict_expired_idle() noexcept;

    // Per-UID VRAM accounting (clamped at 0) for AIDL IMemtrack queries.
    void account_uid_vram(uint32_t uid, int64_t delta_bytes) noexcept;
    [[nodiscard]] uint64_t uid_vram_bytes(uint32_t uid) const noexcept;

    [[nodiscard]] uint32_t active_app_uid_device_count() const noexcept;

    // Waits idle & stops sync threads on all per-UID devices before deferred handle release.
    void wait_all_idle() noexcept;

    // Destroys all pool-owned per-UID devices (and pool-created system device if not external).
    void shutdown() noexcept;

private:
    friend class VkDeviceLease;
    void release_lease(const std::shared_ptr<VkDevicePoolEntry>& entry) noexcept;
    [[nodiscard]] uint64_t current_time_ms() const noexcept;
    [[nodiscard]] static bool is_strictly_idle_locked(const VkDevicePoolEntry& e) noexcept;
    void destroy_entry_unlocked(const std::shared_ptr<VkDevicePoolEntry>& entry) noexcept;

    VkDevicePoolCallbacks cbs_;
    mutable std::mutex mutex_;
    bool shut_down_ = false;
    bool system_entry_external_ = false;
    std::shared_ptr<VkDevicePoolEntry> system_entry_;
    std::unordered_map<uint32_t, std::shared_ptr<VkDevicePoolEntry>> app_entries_;

    mutable std::mutex vram_mutex_;
    std::unordered_map<uint32_t, uint64_t> uid_vram_;
};

} // namespace qiv::gfx

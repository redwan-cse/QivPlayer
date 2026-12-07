// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace qiv::gfx {

// Dedicated host Vulkan fence completion thread (zero vkQueueWaitIdle!).
// Sleeps at 0% host CPU on condition_variable when idle, polls active VkFences in
// bounded slices so stop() NEVER deadlocks even on guest SIGKILL or hung fences,
// advances monotonic atomic completed_serial(), and signals QivAsgDevice IRQ.
class VulkanSyncThread {
public:
    // Returns 0 for VK_SUCCESS, 2 for VK_TIMEOUT, negative for Vulkan error.
    using FenceWaitHook = std::function<int32_t(uint64_t fence_raw, uint64_t timeout_ns)>;
    using FenceDestroyHook = std::function<void(uint64_t fence_raw)>;
    using SignalIrqFn = std::function<void(uint64_t sync_id)>;

    static constexpr size_t kMaxPendingFences = 4096u;
    static constexpr uint64_t kWaitSliceNs = 20ULL * 1000ULL * 1000ULL; // 20 ms bounded slice

    VulkanSyncThread(
        FenceWaitHook wait_hook,
        FenceDestroyHook destroy_hook,
        SignalIrqFn signal_irq_fn = {});
    ~VulkanSyncThread();

    VulkanSyncThread(const VulkanSyncThread&) = delete;
    VulkanSyncThread& operator=(const VulkanSyncThread&) = delete;
    VulkanSyncThread(VulkanSyncThread&&) = delete;
    VulkanSyncThread& operator=(VulkanSyncThread&&) = delete;

    [[nodiscard]] bool enqueue_fence_raw(
        uint64_t fence_raw,
        uint64_t sync_id,
        uint64_t submitted_serial,
        std::function<void()> on_complete = {},
        bool destroy_fence_on_done = false,
        std::function<void()> on_abort = {});

    [[nodiscard]] uint64_t completed_serial() const noexcept {
        return completed_serial_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t submitted_serial() const noexcept {
        return submitted_serial_.load(std::memory_order_acquire);
    }

    [[nodiscard]] size_t pending_count() const noexcept;

    [[nodiscard]] bool wait_for_serial(uint64_t serial, uint32_t timeout_ms) const noexcept;

    void stop() noexcept;

private:
    struct PendingFence {
        uint64_t fence_raw = 0ULL;
        uint64_t sync_id = 0ULL;
        uint64_t serial = 0ULL;
        std::function<void()> on_complete;
        std::function<void()> on_abort;
        bool destroy_on_done = false;
    };

    void worker_loop();
    void advance_completed_serial(uint64_t serial) noexcept;

    FenceWaitHook wait_hook_;
    FenceDestroyHook destroy_hook_;
    SignalIrqFn signal_irq_fn_;

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_work_;
    mutable std::condition_variable cv_completed_;
    std::deque<PendingFence> queue_;
    bool stop_requested_ = false;

    std::atomic<uint64_t> submitted_serial_{0ULL};
    std::atomic<uint64_t> completed_serial_{0ULL};
    std::thread worker_;
};

} // namespace qiv::gfx

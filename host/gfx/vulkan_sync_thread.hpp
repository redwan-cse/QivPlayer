// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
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

    struct FenceSubmission {
        uint64_t fence_raw = 0ULL;
        uint64_t sync_id = 0ULL;
        uint64_t serial = 0ULL;
        bool destroy_on_done = false;
    };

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

    // Reserves storage before calling submit. Returns whether submit was called.
    // A successful native submit always has a worker entry.
    // Callers hold the native queue mutex to preserve submission and serial ordering.
    [[nodiscard]] bool submit_fence(
        FenceSubmission submission,
        const std::function<bool(FenceSubmission&)>& submit,
        std::function<void()> on_complete,
        std::function<void()> on_abort);

    // Returns false if the serial already completed and the caller can run cleanup now.
    [[nodiscard]] bool defer_until_serial(uint64_t serial, const std::function<void()>& cleanup);

    [[nodiscard]] uint64_t completed_serial() const noexcept {
        return completed_serial_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t submitted_serial() const noexcept {
        return submitted_serial_.load(std::memory_order_acquire);
    }

    [[nodiscard]] size_t pending_count() const noexcept;

    [[nodiscard]] uint64_t ordering_violation_count() const noexcept {
        return ordering_violations_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool wait_for_serial(uint64_t serial, uint32_t timeout_ms) const noexcept;

    // Native callers must prove device idle or device loss before stopping the worker.
    void stop() noexcept;

private:
    struct PendingFence {
        FenceSubmission submission;
        std::function<void()> on_complete;
        std::function<void()> on_abort;
    };

    struct DeferredCleanup {
        uint64_t serial;
        std::function<void()> cleanup;
    };

    void worker_loop();

    FenceWaitHook wait_hook_;
    FenceDestroyHook destroy_hook_;
    SignalIrqFn signal_irq_fn_;

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_work_;
    mutable std::condition_variable cv_completed_;
    std::list<PendingFence> queue_;
    std::list<DeferredCleanup> deferred_;
    size_t reserved_submissions_ = 0u;
    uint64_t last_enqueued_serial_ = 0ULL;
    bool stop_requested_ = false;

    std::atomic<uint64_t> submitted_serial_{0ULL};
    std::atomic<uint64_t> completed_serial_{0ULL};
    std::atomic<uint64_t> ordering_violations_{0ULL};
    std::thread worker_;
};

} // namespace qiv::gfx

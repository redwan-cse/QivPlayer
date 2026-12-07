// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/vulkan_sync_thread.hpp"

#include <chrono>
#include <utility>

namespace qiv::gfx {

VulkanSyncThread::VulkanSyncThread(
    FenceWaitHook wait_hook,
    FenceDestroyHook destroy_hook,
    SignalIrqFn signal_irq_fn)
    : wait_hook_(std::move(wait_hook)),
      destroy_hook_(std::move(destroy_hook)),
      signal_irq_fn_(std::move(signal_irq_fn)) {
    worker_ = std::thread([this]() { worker_loop(); });
}

VulkanSyncThread::~VulkanSyncThread() {
    stop();
}

bool VulkanSyncThread::enqueue_fence_raw(
    uint64_t fence_raw,
    uint64_t sync_id,
    uint64_t submitted_serial,
    std::function<void()> on_complete,
    bool destroy_fence_on_done,
    std::function<void()> on_abort) {
    if (fence_raw == 0ULL) {
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        if (stop_requested_ || queue_.size() >= kMaxPendingFences) {
            return false;
        }
        queue_.push_back(PendingFence{
            .fence_raw = fence_raw,
            .sync_id = sync_id,
            .serial = submitted_serial,
            .on_complete = std::move(on_complete),
            .on_abort = std::move(on_abort),
            .destroy_on_done = destroy_fence_on_done,
        });
        uint64_t cur = submitted_serial_.load(std::memory_order_relaxed);
        while (submitted_serial > cur &&
               !submitted_serial_.compare_exchange_weak(cur, submitted_serial, std::memory_order_release)) {
        }
    }
    cv_work_.notify_one();
    return true;
}

size_t VulkanSyncThread::pending_count() const noexcept {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

bool VulkanSyncThread::wait_for_serial(uint64_t serial, uint32_t timeout_ms) const noexcept {
    if (completed_serial_.load(std::memory_order_acquire) >= serial) {
        return true;
    }
    std::unique_lock lock(mutex_);
    return cv_completed_.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [this, serial]() {
            return stop_requested_ ||
                   completed_serial_.load(std::memory_order_acquire) >= serial;
        }) && (completed_serial_.load(std::memory_order_acquire) >= serial);
}

void VulkanSyncThread::stop() noexcept {
    {
        std::lock_guard lock(mutex_);
        stop_requested_ = true;
    }
    cv_work_.notify_all();
    cv_completed_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }

    // Drain any remaining pending fences without deadlocking on hung GPU work.
    std::deque<PendingFence> leftover;
    {
        std::lock_guard lock(mutex_);
        leftover.swap(queue_);
    }
    for (auto& item : leftover) {
        if (item.on_abort) {
            item.on_abort();
        }
        if (item.destroy_on_done && destroy_hook_ && item.fence_raw != 0ULL) {
            destroy_hook_(item.fence_raw);
        }
    }
}

void VulkanSyncThread::advance_completed_serial(uint64_t serial) noexcept {
    uint64_t cur = completed_serial_.load(std::memory_order_relaxed);
    while (serial > cur &&
           !completed_serial_.compare_exchange_weak(cur, serial, std::memory_order_release)) {
    }
}

void VulkanSyncThread::worker_loop() {
    constexpr int32_t kVkSuccess = 0;
    constexpr int32_t kVkTimeout = 2;

    while (true) {
        PendingFence item{};
        {
            std::unique_lock lock(mutex_);
            cv_work_.wait(lock, [this]() { return stop_requested_ || !queue_.empty(); });
            if (stop_requested_) {
                return;
            }
            item = std::move(queue_.front());
            queue_.pop_front();
        }

        bool signaled = false;
        while (true) {
            {
                std::lock_guard lock(mutex_);
                if (stop_requested_) {
                    if (item.on_abort) {
                        item.on_abort();
                    }
                    if (item.destroy_on_done && destroy_hook_ && item.fence_raw != 0ULL) {
                        destroy_hook_(item.fence_raw);
                    }
                    return;
                }
            }

            if (!wait_hook_) {
                signaled = true;
                break;
            }
            const int32_t res = wait_hook_(item.fence_raw, kWaitSliceNs);
            if (res == kVkSuccess) {
                signaled = true;
                break;
            }
            if (res != kVkTimeout) {
                // Device lost or invalid fence: terminate wait cleanly instead of spinning forever.
                break;
            }
        }

        if (signaled) {
            if (item.on_complete) {
                item.on_complete();
            }
            if (item.destroy_on_done && destroy_hook_ && item.fence_raw != 0ULL) {
                destroy_hook_(item.fence_raw);
            }
            advance_completed_serial(item.serial);
            if (signal_irq_fn_ && item.sync_id != 0ULL) {
                signal_irq_fn_(item.sync_id);
            }
            cv_completed_.notify_all();
        } else {
            if (item.on_abort) {
                item.on_abort();
            }
            if (item.destroy_on_done && destroy_hook_ && item.fence_raw != 0ULL) {
                destroy_hook_(item.fence_raw);
            }
            cv_completed_.notify_all();
        }
    }
}

} // namespace qiv::gfx

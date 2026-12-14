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
    return submit_fence(
        {fence_raw, sync_id, submitted_serial, destroy_fence_on_done},
        [](FenceSubmission&) { return true; },
        std::move(on_complete), std::move(on_abort));
}

bool VulkanSyncThread::submit_fence(
    FenceSubmission submission,
    const std::function<bool(FenceSubmission&)>& submit,
    std::function<void()> on_complete,
    std::function<void()> on_abort) {
    std::list<PendingFence> prepared;
    prepared.push_back({submission, std::move(on_complete), std::move(on_abort)});
    {
        std::lock_guard lock(mutex_);
        if (stop_requested_ || queue_.size() + reserved_submissions_ >= kMaxPendingFences) {
            return false;
        }
        ++reserved_submissions_;
    }

    const bool queued = submit(prepared.front().submission);
    {
        std::lock_guard lock(mutex_);
        --reserved_submissions_;
        if (queued) {
            const uint64_t serial = prepared.front().submission.serial;
            if (serial > 0ULL) {
                if (serial < last_enqueued_serial_) {
                    ordering_violations_.fetch_add(1ULL, std::memory_order_relaxed);
                } else {
                    last_enqueued_serial_ = serial;
                }
            }
            if (serial > submitted_serial_.load(std::memory_order_relaxed)) {
                submitted_serial_.store(serial, std::memory_order_release);
            }
            queue_.splice(queue_.end(), prepared);
        }
    }
    cv_work_.notify_all();
    return true;
}

bool VulkanSyncThread::defer_until_serial(uint64_t serial, const std::function<void()>& cleanup) {
    std::lock_guard lock(mutex_);
    if (completed_serial_.load(std::memory_order_acquire) >= serial) {
        return false;
    }
    deferred_.push_back({serial, cleanup});
    return true;
}

size_t VulkanSyncThread::pending_count() const noexcept {
    std::lock_guard lock(mutex_);
    return queue_.size() + reserved_submissions_;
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

    // Backend shutdown proves native work is no longer in use before entering stop().
    std::list<PendingFence> leftover;
    std::list<DeferredCleanup> deferred;
    {
        std::unique_lock lock(mutex_);
        cv_work_.wait(lock, [this]() { return reserved_submissions_ == 0u; });
        leftover.swap(queue_);
        deferred.swap(deferred_);
    }
    for (auto& item : leftover) {
        if (item.on_abort) {
            item.on_abort();
        }
        if (item.submission.destroy_on_done && destroy_hook_) {
            destroy_hook_(item.submission.fence_raw);
        }
    }
    for (auto& item : deferred) {
        item.cleanup();
    }
}

void VulkanSyncThread::worker_loop() {
    constexpr int32_t kVkSuccess = 0;
    constexpr int32_t kVkTimeout = 2;

    while (true) {
        PendingFence* item = nullptr;
        {
            std::unique_lock lock(mutex_);
            cv_work_.wait(lock, [this]() { return stop_requested_ || !queue_.empty(); });
            if (stop_requested_) {
                return;
            }
            item = &queue_.front();
        }

        const auto submission = item->submission;
        const int32_t res = wait_hook_ ? wait_hook_(submission.fence_raw, kWaitSliceNs) : kVkSuccess;
        if (res != kVkSuccess) {
            if (res != kVkTimeout) {
                // A wait error gives no completion proof. Retain the entry for retry or shutdown.
                std::unique_lock lock(mutex_);
                cv_work_.wait_for(lock, std::chrono::nanoseconds(kWaitSliceNs),
                                  [this]() { return stop_requested_; });
            }
            continue;
        }

        if (item->on_complete) {
            item->on_complete();
        }
        if (submission.destroy_on_done && destroy_hook_) {
            destroy_hook_(submission.fence_raw);
        }
        if (signal_irq_fn_ && submission.sync_id != 0ULL) {
            signal_irq_fn_(submission.sync_id);
        }

        uint64_t next_serial = 0ULL;
        {
            std::list<PendingFence> completed;
            {
                std::lock_guard lock(mutex_);
                completed.splice(completed.end(), queue_, queue_.begin());
                next_serial = std::max(
                    completed_serial_.load(std::memory_order_relaxed), submission.serial);
            }
            // Destroy `completed` unlocked so captured cleanup objects (e.g. fence handle budgets)
            // release before completed_serial_ advances and waiters wake.
        }
        while (true) {
            std::list<DeferredCleanup> ready;
            {
                std::lock_guard lock(mutex_);
                for (auto it = deferred_.begin(); it != deferred_.end();) {
                    const auto current = it++;
                    if (current->serial <= next_serial) {
                        ready.splice(ready.end(), deferred_, current);
                    }
                }
                if (ready.empty()) {
                    if (next_serial > completed_serial_.load(std::memory_order_relaxed)) {
                        completed_serial_.store(next_serial, std::memory_order_release);
                    }
                    break;
                }
            }
            for (auto& retired : ready) {
                retired.cleanup();
            }
        }
        cv_completed_.notify_all();
    }
}

} // namespace qiv::gfx

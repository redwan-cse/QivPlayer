// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace qiv::app {

enum class BootStage : uint8_t {
    Idle = 0,
    PreparingInstance,
    InitializingGraphics,
    StartingHypervisor,
    BootingAndroid,
    Ready,
    Failed,
    Cancelled,
};

struct BootSnapshot {
    BootStage stage = BootStage::Idle;
    float progress = 0.0f;
    std::string stage_label;
    std::string detail_text;
    std::string error_text;
};

[[nodiscard]] const char* boot_stage_default_label(BootStage stage) noexcept;

class BootWorkerBase;

class BootProgressSink {
public:
    explicit BootProgressSink(BootWorkerBase& owner) noexcept : owner_(owner) {}

    void update(
        BootStage stage,
        float progress,
        std::string stage_label = {},
        std::string detail_text = {});

private:
    BootWorkerBase& owner_;
};

class BootWorkerBase {
public:
    BootWorkerBase() = default;
    ~BootWorkerBase();

    BootWorkerBase(const BootWorkerBase&) = delete;
    BootWorkerBase& operator=(const BootWorkerBase&) = delete;
    BootWorkerBase(BootWorkerBase&&) = delete;
    BootWorkerBase& operator=(BootWorkerBase&&) = delete;

    [[nodiscard]] BootSnapshot snapshot() const;
    [[nodiscard]] bool is_running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void cancel() noexcept;
    void join();

protected:
    friend class BootProgressSink;

    void set_stage(
        BootStage stage,
        float progress,
        std::string stage_label = {},
        std::string detail_text = {});
    void finish_failed(std::string error_text);
    void finish_cancelled();
    void finish_ready(BootStage ready_stage, float progress);

    mutable std::mutex mu_;
    BootSnapshot snap_{};
    std::atomic<bool> cancel_flag_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

template <typename ResultT>
class BootWorker : public BootWorkerBase {
public:
    using TaskFn = std::function<std::expected<ResultT, std::string>(
        BootProgressSink&, const std::atomic<bool>&)>;

    BootWorker() = default;
    ~BootWorker() {
        // Cancel and join worker BEFORE destroying result_ to avoid races.
        cancel();
        join();
    }

    BootWorker(const BootWorker&) = delete;
    BootWorker& operator=(const BootWorker&) = delete;
    BootWorker(BootWorker&&) = delete;
    BootWorker& operator=(BootWorker&&) = delete;

    [[nodiscard]] bool start(TaskFn task, BootStage ready_stage = BootStage::BootingAndroid) {
        if (!task) {
            return false;
        }
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return false;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        cancel_flag_.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mu_);
            result_.reset();
            snap_ = BootSnapshot{
                .stage = BootStage::PreparingInstance,
                .progress = 0.05f,
                .stage_label = boot_stage_default_label(BootStage::PreparingInstance),
                .detail_text = {},
                .error_text = {},
            };
        }

        worker_ = std::thread(
            [this, fn = std::move(task), ready_stage]() mutable {
                BootProgressSink sink(*this);
                auto res = fn(sink, cancel_flag_);
                if (cancel_flag_.load(std::memory_order_acquire)) {
                    // Explicitly release any partially-built resources while still on worker thread.
                    res = std::unexpected(std::string{});
                    finish_cancelled();
                } else if (!res.has_value()) {
                    finish_failed(std::move(res.error()));
                } else {
                    {
                        std::lock_guard lock(mu_);
                        result_.emplace(std::move(*res));
                    }
                    const float done_progress = (ready_stage == BootStage::Ready) ? 1.0f : 0.85f;
                    finish_ready(ready_stage, done_progress);
                }
                running_.store(false, std::memory_order_release);
            });
        return true;
    }

    [[nodiscard]] std::optional<ResultT> take_result() {
        std::lock_guard lock(mu_);
        if (!result_.has_value()) {
            return std::nullopt;
        }
        std::optional<ResultT> out;
        out.emplace(std::move(*result_));
        result_.reset();
        return out;
    }

private:
    std::optional<ResultT> result_;
};

} // namespace qiv::app

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_ring.h>
#include "gfxstream/guest/IOStream.h"
#include "gfxstream/host/iostream.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <thread>
#include <vector>

namespace qiv::gfx {

// Guest-side emugen IOStream adapter writing into to_host SPSC ring and reading
// synchronous replies from from_host SPSC ring with zero-syscall command batching.
class QivGuestRingIOStream final : public gfxstream::guest::IOStream {
public:
    using NotifyFn = std::function<void()>;
    using WaitFn = std::function<void(uint32_t timeout_ms)>;
    using AbortCheckFn = std::function<bool()>;

    QivGuestRingIOStream(
        qiv::abi::SpscRingView to_host,
        qiv::abi::SpscRingView from_host,
        NotifyFn notify_host,
        WaitFn wait_reply,
        size_t batch_bytes = 65536u,
        AbortCheckFn abort_check = {})
        : gfxstream::guest::IOStream(batch_bytes),
          to_host_(to_host),
          from_host_(from_host),
          notify_host_(std::move(notify_host)),
          wait_reply_(std::move(wait_reply)),
          abort_check_(std::move(abort_check)),
          staging_(batch_bytes) {}

    [[nodiscard]] bool broken() const noexcept {
        return broken_.load(std::memory_order_acquire);
    }

    void* allocBuffer(size_t min_size) override {
        if (staging_.size() < min_size) {
            staging_.resize(min_size);
        }
        return staging_.data();
    }

    int commitBuffer(size_t size) override {
        return writeFully(staging_.data(), size);
    }

    int writeFully(const void* buf, size_t len) override {
        if (is_aborted()) {
            return -1;
        }
        const auto* src = static_cast<const std::byte*>(buf);
        size_t sent = 0;
        while (sent < len) {
            if (is_aborted()) {
                return -1;
            }
            const uint32_t writable = to_host_.writable_bytes();
            if (writable == 0u) {
                if (notify_host_) {
                    notify_host_();
                }
                std::this_thread::yield();
                continue;
            }
            const size_t chunk = std::min<size_t>(len - sent, writable);
            bool should_ring = false;
            if (to_host_.push(std::span<const std::byte>(src + sent, chunk), should_ring)) {
                sent += chunk;
                if (should_ring && notify_host_) {
                    notify_host_();
                }
            }
        }
        return 0;
    }

    const unsigned char* readFully(void* buf, size_t len) override {
        if (is_aborted()) {
            if (buf != nullptr && len > 0u) {
                std::memset(buf, 0, len);
            }
            return nullptr;
        }
        auto* dst = static_cast<std::byte*>(buf);
        size_t got = 0;
        uint32_t spin_iters = 0;
        while (got < len) {
            if (is_aborted()) {
                if (buf != nullptr && len > 0u) {
                    std::memset(buf, 0, len);
                }
                return nullptr;
            }
            const size_t n = from_host_.pop(std::span<std::byte>(dst + got, len - got));
            if (n > 0) {
                got += n;
                spin_iters = 0;
                continue;
            }
            if ((spin_iters == 0u || spin_iters == 64u) && notify_host_ && to_host_.host_sleeping()) {
                notify_host_();
            }
            if (++spin_iters < 64u) {
                std::this_thread::yield();
            } else if (wait_reply_) {
                wait_reply_(5u);
            } else {
                std::this_thread::yield();
            }
        }
        return static_cast<const unsigned char*>(buf);
    }

private:
    [[nodiscard]] bool is_aborted() noexcept {
        if (broken_.load(std::memory_order_acquire)) {
            return true;
        }
        if (abort_check_ && abort_check_()) {
            broken_.store(true, std::memory_order_release);
            return true;
        }
        return false;
    }

    qiv::abi::SpscRingView to_host_;
    qiv::abi::SpscRingView from_host_;
    NotifyFn notify_host_;
    WaitFn wait_reply_;
    AbortCheckFn abort_check_;
    std::atomic<bool> broken_{false};
    std::vector<unsigned char> staging_;
};

// Host-side emugen IOStream adapter writing synchronous replies to from_host SPSC ring.
class QivHostRingIOStream final : public gfxstream::IOStream {
public:
    using NotifyGuestFn = std::function<void()>;
    using BackpressureWaitFn = std::function<void()>;

    QivHostRingIOStream(
        qiv::abi::SpscRingView from_host,
        NotifyGuestFn notify_guest,
        const std::atomic<bool>* stop_flag = nullptr,
        size_t buf_bytes = 65536u,
        BackpressureWaitFn backpressure_wait = {},
        uint32_t max_wait_ms = 2000u)
        : gfxstream::IOStream(buf_bytes),
          from_host_(from_host),
          notify_guest_(std::move(notify_guest)),
          stop_flag_(stop_flag),
          backpressure_wait_(std::move(backpressure_wait)),
          max_wait_ms_(max_wait_ms),
          staging_(buf_bytes) {}

    [[nodiscard]] bool timed_out() const noexcept { return timed_out_; }

    void* allocBuffer(size_t min_size) override {
        if (staging_.size() < min_size) {
            staging_.resize(min_size);
        }
        return staging_.data();
    }

    int commitBuffer(size_t size) override {
        return writeFully(staging_.data(), size);
    }

    int writeFully(const void* buf, size_t len) override {
        const auto* src = static_cast<const std::byte*>(buf);
        size_t sent = 0;
        uint32_t spins = 0;
        bool stall_started = false;
        std::chrono::steady_clock::time_point stall_t0{};
        while (sent < len) {
            if (stop_flag_ != nullptr && stop_flag_->load(std::memory_order_acquire)) {
                return -1;
            }
            const uint32_t writable = from_host_.writable_bytes();
            if (writable == 0u) {
                if (!stall_started) {
                    stall_started = true;
                    stall_t0 = std::chrono::steady_clock::now();
                } else if (max_wait_ms_ > 0u) {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - stall_t0).count();
                    if (elapsed >= static_cast<int64_t>(max_wait_ms_)) {
                        timed_out_ = true;
                        return -1;
                    }
                }
                if ((spins == 0u || (spins & 15u) == 0u) && notify_guest_) {
                    notify_guest_();
                }
                if (++spins < 64u) {
                    std::this_thread::yield();
                } else if (backpressure_wait_) {
                    backpressure_wait_();
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                continue;
            }
            const size_t chunk = std::min<size_t>(len - sent, writable);
            bool unused_ring = false;
            if (from_host_.push(std::span<const std::byte>(src + sent, chunk), unused_ring)) {
                sent += chunk;
                spins = 0;
                stall_started = false;
            }
        }
        if (stop_flag_ != nullptr && stop_flag_->load(std::memory_order_acquire)) {
            return -1;
        }
        if (notify_guest_) {
            notify_guest_();
        }
        return 0;
    }

    const unsigned char* readFully(void*, size_t) override { return nullptr; }

private:
    qiv::abi::SpscRingView from_host_;
    NotifyGuestFn notify_guest_;
    const std::atomic<bool>* stop_flag_ = nullptr;
    BackpressureWaitFn backpressure_wait_;
    uint32_t max_wait_ms_ = 2000u;
    bool timed_out_ = false;
    std::vector<unsigned char> staging_;
};

} // namespace qiv::gfx

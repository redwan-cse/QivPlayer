// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_ring.h>
#include <qiv/abi/qiv_touch_abi.h>
#include "vmm/qiv_bus.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>

namespace qiv::devices {

// Pure sanitization helper: masks slot_mask to valid slots 0..9 and clamps coordinates/pressure.
[[nodiscard]] QivInputEvent build_sanitized_touch_event(
    uint32_t slot_mask,
    std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
    uint64_t timestamp_us) noexcept;

// Paravirtualized host -> guest multi-touch, keyboard, and scroll device (QIV_DEV_TOUCH).
// Pure push-only SPSC transport with zero host worker threads (0.0% idle host CPU).
class QivTouchDevice {
public:
    ~QivTouchDevice();

    QivTouchDevice(const QivTouchDevice&) = delete;
    QivTouchDevice& operator=(const QivTouchDevice&) = delete;
    QivTouchDevice(QivTouchDevice&&) = delete;
    QivTouchDevice& operator=(QivTouchDevice&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<QivTouchDevice>, std::string> create(
        qiv::vmm::QivBus& bus);

    void start() noexcept;
    void stop() noexcept;

    [[nodiscard]] bool push_touch_frame(
        uint32_t slot_mask,
        std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
        uint64_t timestamp_us) noexcept;

    [[nodiscard]] bool push_key_event(
        uint32_t linux_keycode,
        int32_t value,
        uint64_t timestamp_us) noexcept;

    [[nodiscard]] bool push_scroll_event(
        int32_t delta_x,
        int32_t delta_y,
        uint64_t timestamp_us) noexcept;

    [[nodiscard]] bool is_guest_ready() const noexcept;
    [[nodiscard]] uint64_t events_pushed() const noexcept {
        return events_pushed_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t events_dropped() const noexcept {
        return events_dropped_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t guest_events_processed() const noexcept;
    [[nodiscard]] uint8_t* ring_host_ptr() const noexcept { return bus_alloc_.ring_host_ptr; }
    [[nodiscard]] uint8_t* aux_host_ptr() const noexcept { return bus_alloc_.aux_host_ptr; }

private:
    QivTouchDevice() = default;

    [[nodiscard]] bool push_event_locked(const QivInputEvent& ev) noexcept;

    qiv::vmm::QivBus* bus_ = nullptr;
    qiv::vmm::QivBusAllocation bus_alloc_{};
    QivTouchControlPage* ctrl_ = nullptr;
    std::optional<qiv::abi::SpscRingView> h2g_ring_;

    mutable std::mutex push_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> events_pushed_{0};
    std::atomic<uint64_t> events_dropped_{0};
};

} // namespace qiv::devices

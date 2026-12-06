// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_touch.hpp"

#include <algorithm>
#include <cstring>

namespace qiv::devices {

QivInputEvent build_sanitized_touch_event(
    uint32_t slot_mask,
    std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
    uint64_t timestamp_us) noexcept {
    QivInputEvent ev{};
    ev.kind = QIV_INPUT_KIND_TOUCH_FRAME;
    ev.slot_mask = slot_mask & ((1u << QIV_TOUCH_MAX_SLOTS) - 1u);
    ev.timestamp_us = timestamp_us;
    for (uint32_t i = 0u; i < QIV_TOUCH_MAX_SLOTS; ++i) {
        QivTouchSlot s = slots[i];
        if (s.tracking_id < 0) {
            s.tracking_id = -1;
            s.x = 0u;
            s.y = 0u;
            s.pressure = 0u;
            s.touch_major = 0u;
        } else {
            s.x = std::min<uint16_t>(s.x, static_cast<uint16_t>(QIV_TOUCH_ABS_MAX));
            s.y = std::min<uint16_t>(s.y, static_cast<uint16_t>(QIV_TOUCH_ABS_MAX));
            s.pressure = std::min<uint16_t>(s.pressure, 255u);
            s.touch_major = std::min<uint16_t>(s.touch_major, 255u);
        }
        s.reserved = 0u;
        ev.slots[i] = s;
    }
    return ev;
}

QivTouchDevice::~QivTouchDevice() {
    stop();
}

std::expected<std::unique_ptr<QivTouchDevice>, std::string> QivTouchDevice::create(
    qiv::vmm::QivBus& bus) {
    auto bus_res = bus.register_device(
        QIV_DEV_TOUCH,
        QIV_TOUCH_RING_TOTAL_SIZE,
        QIV_TOUCH_AUX_SIZE,
        0ULL);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }

    auto dev = std::unique_ptr<QivTouchDevice>(new QivTouchDevice());
    dev->bus_ = &bus;
    dev->bus_alloc_ = *bus_res;

    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_TOUCH_RING_CAPACITY;
    if (!qiv::abi::SpscRingView::init(dev->bus_alloc_.ring_host_ptr + QIV_TOUCH_H2G_OFFSET, kRingBytes)) {
        return std::unexpected("QivTouchDevice::create: failed initializing touch SPSC ring");
    }
    auto h2g = qiv::abi::SpscRingView::attach(dev->bus_alloc_.ring_host_ptr + QIV_TOUCH_H2G_OFFSET, kRingBytes);
    if (!h2g.has_value()) {
        return std::unexpected("QivTouchDevice::create: failed attaching touch SPSC ring");
    }
    dev->h2g_ring_.emplace(*h2g);

    std::memset(dev->bus_alloc_.aux_host_ptr, 0, QIV_TOUCH_AUX_SIZE);
    dev->ctrl_ = reinterpret_cast<QivTouchControlPage*>(dev->bus_alloc_.aux_host_ptr);
    dev->ctrl_->magic = QIV_TOUCH_MAGIC;
    dev->ctrl_->version = QIV_TOUCH_VERSION;
    dev->ctrl_->h2g_ring_offset = QIV_TOUCH_H2G_OFFSET;
    dev->ctrl_->h2g_ring_size = static_cast<uint32_t>(kRingBytes);
    dev->ctrl_->max_slots = QIV_TOUCH_MAX_SLOTS;
    dev->ctrl_->abs_max = QIV_TOUCH_ABS_MAX;
    std::atomic_ref<uint32_t>(dev->ctrl_->host_ready).store(1u, std::memory_order_release);

    return dev;
}

void QivTouchDevice::start() noexcept {
    running_.store(true, std::memory_order_release);
}

void QivTouchDevice::stop() noexcept {
    running_.store(false, std::memory_order_release);
}

bool QivTouchDevice::is_guest_ready() const noexcept {
    if (ctrl_ == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(ctrl_->guest_ready).load(std::memory_order_acquire) != 0u;
}

uint64_t QivTouchDevice::guest_events_processed() const noexcept {
    if (ctrl_ == nullptr) {
        return 0ULL;
    }
    return std::atomic_ref<uint64_t>(ctrl_->guest_events_processed).load(std::memory_order_acquire);
}

bool QivTouchDevice::push_event_locked(const QivInputEvent& ev) noexcept {
    if (!running_.load(std::memory_order_acquire) || !h2g_ring_.has_value() || ctrl_ == nullptr) {
        return false;
    }
    bool unused_ring = false;
    const auto bytes = std::as_bytes(std::span<const QivInputEvent>(&ev, 1u));
    if (!h2g_ring_->push(bytes, unused_ring)) {
        events_dropped_.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    events_pushed_.fetch_add(1u, std::memory_order_relaxed);
    // Coalesce guest IRQs via atomic host_irq_pending flag: fire WHPX trigger on 0 -> 1 transition.
    if (std::atomic_ref<uint32_t>(ctrl_->host_irq_pending).exchange(1u, std::memory_order_acq_rel) == 0u &&
        bus_ != nullptr) {
        bus_->raise_device_irq(bus_alloc_.slot);
    }
    return true;
}

bool QivTouchDevice::push_touch_frame(
    uint32_t slot_mask,
    std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
    uint64_t timestamp_us) noexcept {
    const QivInputEvent ev = build_sanitized_touch_event(slot_mask, slots, timestamp_us);
    std::lock_guard lock(push_mutex_);
    return push_event_locked(ev);
}

bool QivTouchDevice::push_key_event(
    uint32_t linux_keycode,
    int32_t value,
    uint64_t timestamp_us) noexcept {
    if (linux_keycode == 0u || linux_keycode >= 768u || value < 0 || value > 2) {
        return false;
    }
    QivInputEvent ev{};
    ev.kind = QIV_INPUT_KIND_KEY;
    ev.timestamp_us = timestamp_us;
    ev.key_code = linux_keycode;
    ev.key_value = value;
    std::lock_guard lock(push_mutex_);
    return push_event_locked(ev);
}

bool QivTouchDevice::push_scroll_event(
    int32_t delta_x,
    int32_t delta_y,
    uint64_t timestamp_us) noexcept {
    if (delta_x == 0 && delta_y == 0) {
        return false;
    }
    QivInputEvent ev{};
    ev.kind = QIV_INPUT_KIND_SCROLL;
    ev.timestamp_us = timestamp_us;
    ev.scroll_x = std::clamp(delta_x, -120, 120);
    ev.scroll_y = std::clamp(delta_y, -120, 120);
    std::lock_guard lock(push_mutex_);
    return push_event_locked(ev);
}

} // namespace qiv::devices

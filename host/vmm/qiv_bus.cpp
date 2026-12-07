// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/qiv_bus.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <utility>

namespace qiv::vmm {

namespace {

constexpr uint64_t kPageSize = 4096ULL;

// Unused 1:1 legacy IOAPIC GSIs avoiding Timer (0/2), COM1 (4), RTC (8), and ACPI SCI (9).
constexpr std::array<uint32_t, QIV_BUS_MAX_DEVICES> kSlotGsis = {
    10u, 11u, 12u, 13u, 14u, 15u, 5u, 6u,
    7u,  16u, 17u, 18u, 19u, 20u, 21u, 22u,
};

uint64_t align_up_page(uint64_t v) noexcept {
    if (v == 0) {
        return 0;
    }
    return ((v - 1ULL) / kPageSize + 1ULL) * kPageSize;
}

std::string format_hr(const char* step, HRESULT hr) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

} // namespace

QivBus::~QivBus() {
    reset();
}

QivBus::QivBus(QivBus&& other) noexcept {
    std::lock_guard lock(other.mutex_);
    partition_ = std::exchange(other.partition_, nullptr);
    ioapic_ = std::exchange(other.ioapic_, nullptr);
    next_ring_gpa_ = std::exchange(other.next_ring_gpa_, QIV_GPA_RINGS_BASE);
    header_ = other.header_;
    other.header_ = {};
    devices_ = std::move(other.devices_);
}

QivBus& QivBus::operator=(QivBus&& other) noexcept {
    if (this != &other) {
        reset();
        std::scoped_lock lock(mutex_, other.mutex_);
        partition_ = std::exchange(other.partition_, nullptr);
        ioapic_ = std::exchange(other.ioapic_, nullptr);
        next_ring_gpa_ = std::exchange(other.next_ring_gpa_, QIV_GPA_RINGS_BASE);
        header_ = other.header_;
        other.header_ = {};
        devices_ = std::move(other.devices_);
    }
    return *this;
}

void QivBus::reset() noexcept {
    std::lock_guard lock(mutex_);
    // Pass 1: Delete all WHPX notification ports in reverse registration order first
    // before closing event handles or unmapping GPA ranges (strict LIFO for vid.sys).
    for (auto it = devices_.rbegin(); it != devices_.rend(); ++it) {
        if (it->doorbell_port != nullptr && partition_ != nullptr) {
            (void)WHvDeleteNotificationPort(partition_, it->doorbell_port);
            it->doorbell_port = nullptr;
        }
    }
    // Pass 2: Close event handles, unmap GPA ranges, and release host memory.
    for (auto it = devices_.rbegin(); it != devices_.rend(); ++it) {
        if (it->doorbell_event != nullptr) {
            CloseHandle(it->doorbell_event);
            it->doorbell_event = nullptr;
        }
        if (it->mapped_size > 0 && partition_ != nullptr) {
            (void)WHvUnmapGpaRange(partition_, it->mapped_gpa, it->mapped_size);
            it->mapped_size = 0;
        }
        if (it->host_alloc != nullptr) {
            VirtualFree(it->host_alloc, 0, MEM_RELEASE);
            it->host_alloc = nullptr;
        }
    }
    devices_.clear();
    partition_ = nullptr;
    ioapic_ = nullptr;
    next_ring_gpa_ = QIV_GPA_RINGS_BASE;
    header_ = {};
}

std::expected<QivBus, std::string> QivBus::create(
    const WhpxPartition& partition,
    VirtualIoApic* ioapic) {
    if (partition.handle() == nullptr) {
        return std::unexpected("QivBus::create: invalid WHPX partition");
    }

    QivBus bus;
    bus.partition_ = partition.handle();
    bus.ioapic_ = ioapic;
    bus.header_.magic = QIV_BUS_MAGIC;
    bus.header_.version = QIV_BUS_VERSION;
    bus.header_.num_devices = 0;
    bus.header_.flags = 0;
    bus.header_.host_features = 0;
    bus.header_.guest_features = 0;
    return bus;
}

std::expected<QivBusAllocation, std::string> QivBus::register_device(
    QivDeviceId device_id,
    uint64_t ring_size,
    uint64_t aux_size,
    uint64_t features) {
    std::lock_guard lock(mutex_);
    if (partition_ == nullptr) {
        return std::unexpected("QivBus::register_device: uninitialized QivBus");
    }
    if (devices_.size() >= QIV_BUS_MAX_DEVICES) {
        return std::unexpected("QivBus::register_device: maximum device slots (16) reached");
    }
    if (ring_size == 0) {
        return std::unexpected("QivBus::register_device: ring_size must be non-zero");
    }

    constexpr uint64_t kApertureSize = kRingsLimitGpa - QIV_GPA_RINGS_BASE;
    if (ring_size > kApertureSize || aux_size > kApertureSize) {
        return std::unexpected("QivBus::register_device: requested shmem exceeds rings aperture");
    }

    const uint64_t aligned_ring = align_up_page(ring_size);
    const uint64_t aligned_aux = align_up_page(aux_size);
    const uint64_t total_size = aligned_ring + aligned_aux;
    if (total_size > (kRingsLimitGpa - next_ring_gpa_)) {
        return std::unexpected("QivBus::register_device: insufficient space in QIV_GPA_RINGS_BASE aperture");
    }

    const uint32_t slot = static_cast<uint32_t>(devices_.size());
    const uint32_t gsi = kSlotGsis[slot];
    const uint32_t doorbell_offset = slot * QIV_DOORBELL_STRIDE;
    const uint64_t doorbell_gpa = QIV_GPA_DOORBELL_BASE + doorbell_offset;
    const uint64_t ring_gpa = next_ring_gpa_;
    const uint64_t aux_gpa = (aligned_aux > 0) ? (ring_gpa + aligned_ring) : 0ULL;

    void* host_mem = VirtualAlloc(nullptr, static_cast<SIZE_T>(total_size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (host_mem == nullptr) {
        return std::unexpected("QivBus::register_device: VirtualAlloc failed for ring shmem");
    }

    const HRESULT map_hr = WHvMapGpaRange(
        partition_,
        host_mem,
        ring_gpa,
        total_size,
        WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite);
    if (FAILED(map_hr)) {
        VirtualFree(host_mem, 0, MEM_RELEASE);
        return std::unexpected(format_hr("WHvMapGpaRange(qiv_bus ring)", map_hr));
    }

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event == nullptr) {
        WHvUnmapGpaRange(partition_, ring_gpa, total_size);
        VirtualFree(host_mem, 0, MEM_RELEASE);
        return std::unexpected("QivBus::register_device: CreateEventW failed for doorbell");
    }

    WHV_NOTIFICATION_PORT_PARAMETERS params{};
    params.NotificationPortType = WHvNotificationPortTypeDoorbell;
    params.Doorbell.GuestAddress = doorbell_gpa;
    params.Doorbell.Length = QIV_DOORBELL_STRIDE;
    params.Doorbell.MatchOnLength = 1; // 32-bit MMIO writel(1, doorbell_gpa)
    params.Doorbell.MatchOnValue = 0;

    WHV_NOTIFICATION_PORT_HANDLE port = nullptr;
    const HRESULT port_hr = WHvCreateNotificationPort(partition_, &params, event, &port);
    if (FAILED(port_hr)) {
        CloseHandle(event);
        WHvUnmapGpaRange(partition_, ring_gpa, total_size);
        VirtualFree(host_mem, 0, MEM_RELEASE);
        return std::unexpected(format_hr("WHvCreateNotificationPort(doorbell)", port_hr));
    }

    RegisteredDevice entry{};
    entry.desc.device_id = static_cast<uint32_t>(device_id);
    entry.desc.flags = QIV_DEV_FLAG_PRESENT;
    entry.desc.gsi = gsi;
    entry.desc.irq_vector = QIV_IRQ_VECTOR_BASE + slot;
    entry.desc.doorbell_offset = doorbell_offset;
    entry.desc.reserved0 = 0;
    entry.desc.ring_gpa = ring_gpa;
    entry.desc.ring_size = aligned_ring;
    entry.desc.aux_gpa = aux_gpa;
    entry.desc.aux_size = aligned_aux;
    entry.desc.features = features;
    entry.doorbell_port = port;
    entry.doorbell_event = event;
    entry.host_alloc = static_cast<uint8_t*>(host_mem);
    entry.mapped_gpa = ring_gpa;
    entry.mapped_size = total_size;

    devices_.push_back(entry);
    header_.num_devices = static_cast<uint32_t>(devices_.size());
    next_ring_gpa_ += total_size;

    QivBusAllocation alloc{};
    alloc.slot = slot;
    alloc.gsi = gsi;
    alloc.doorbell_offset = doorbell_offset;
    alloc.doorbell_event = event;
    alloc.ring_gpa = ring_gpa;
    alloc.ring_host_ptr = entry.host_alloc;
    alloc.ring_size = aligned_ring;
    alloc.aux_gpa = aux_gpa;
    alloc.aux_host_ptr = (aligned_aux > 0) ? (entry.host_alloc + aligned_ring) : nullptr;
    alloc.aux_size = aligned_aux;
    return alloc;
}

void QivBus::raise_device_irq(uint32_t slot) noexcept {
    uint32_t gsi = 0;
    VirtualIoApic* ioapic = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (slot >= devices_.size() || ioapic_ == nullptr) {
            return;
        }
        gsi = devices_[slot].desc.gsi;
        ioapic = ioapic_;
    }
    ioapic->raise_gsi(static_cast<uint8_t>(gsi));
}

void QivBus::signal_doorbell_mmio(uint64_t offset) noexcept {
    std::lock_guard lock(mutex_);
    const size_t slot = static_cast<size_t>(offset / QIV_DOORBELL_STRIDE);
    if (slot < devices_.size() && devices_[slot].doorbell_event != nullptr) {
        SetEvent(devices_[slot].doorbell_event);
    }
}

uint32_t QivBus::read_mmio(uint64_t offset) noexcept {
    std::lock_guard lock(mutex_);
    if (offset + sizeof(uint32_t) > 4096ULL) {
        return 0u;
    }

    if (offset < sizeof(QivBusHeader)) {
        if (offset + sizeof(uint32_t) > sizeof(QivBusHeader)) {
            return 0u;
        }
        uint32_t val = 0;
        std::memcpy(&val, reinterpret_cast<const uint8_t*>(&header_) + offset, sizeof(val));
        return val;
    }

    const uint64_t rel = offset - sizeof(QivBusHeader);
    const size_t slot = static_cast<size_t>(rel / sizeof(QivBusDeviceDesc));
    const size_t field_off = static_cast<size_t>(rel % sizeof(QivBusDeviceDesc));
    if (slot >= devices_.size() || field_off + sizeof(uint32_t) > sizeof(QivBusDeviceDesc)) {
        return 0u;
    }

    uint32_t val = 0;
    std::memcpy(&val, reinterpret_cast<const uint8_t*>(&devices_[slot].desc) + field_off, sizeof(val));
    return val;
}

void QivBus::write_mmio(uint64_t offset, uint32_t value) noexcept {
    std::lock_guard lock(mutex_);
    // Allow guest to write guest_features (low/high 32-bit halves) in QivBusHeader.
    if (offset == offsetof(QivBusHeader, guest_features)) {
        header_.guest_features = (header_.guest_features & 0xFFFFFFFF00000000ULL) | value;
        return;
    }
    if (offset == offsetof(QivBusHeader, guest_features) + 4u) {
        header_.guest_features =
            (header_.guest_features & 0x00000000FFFFFFFFULL) | (static_cast<uint64_t>(value) << 32);
        return;
    }

    // Allow guest driver to update QIV_DEV_FLAG_READY inside its device descriptor flags.
    if (offset >= sizeof(QivBusHeader)) {
        const uint64_t rel = offset - sizeof(QivBusHeader);
        const size_t slot = static_cast<size_t>(rel / sizeof(QivBusDeviceDesc));
        const size_t field_off = static_cast<size_t>(rel % sizeof(QivBusDeviceDesc));
        if (slot < devices_.size() && field_off == offsetof(QivBusDeviceDesc, flags)) {
            devices_[slot].desc.flags = QIV_DEV_FLAG_PRESENT | (value & QIV_DEV_FLAG_READY);
        }
    }
}

uint32_t QivBus::device_count() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<uint32_t>(devices_.size());
}

} // namespace qiv::vmm

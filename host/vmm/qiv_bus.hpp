// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_bus_abi.h>
#include "vmm/ioapic.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>
#include <WinHvPlatform.h>

#include <array>
#include <cstdint>
#include <expected>
#include <mutex>
#include <string>
#include <vector>

namespace qiv::vmm {

struct QivBusAllocation {
    uint32_t slot = 0;
    uint32_t gsi = 0;
    uint32_t doorbell_offset = 0;
    HANDLE doorbell_event = nullptr; // Owned by QivBus; valid for QivBus lifetime
    uint64_t ring_gpa = 0;
    uint8_t* ring_host_ptr = nullptr;
    uint64_t ring_size = 0;
    uint64_t aux_gpa = 0;
    uint8_t* aux_host_ptr = nullptr;
    uint64_t aux_size = 0;
};

class QivBus {
public:
    static constexpr uint64_t kRingsLimitGpa = 0xFE400000ULL;

    QivBus() = default;
    ~QivBus();

    QivBus(QivBus&& other) noexcept;
    QivBus& operator=(QivBus&& other) noexcept;
    QivBus(const QivBus&) = delete;
    QivBus& operator=(const QivBus&) = delete;

    [[nodiscard]] static std::expected<QivBus, std::string> create(
        const WhpxPartition& partition,
        VirtualIoApic* ioapic);

    // Registers a paravirtualized device on the fixed-GPA qiv_bus, allocating RW host shmem
    // mapped into [QIV_GPA_RINGS_BASE, kRingsLimitGpa), a WHPX doorbell port, and an IOAPIC GSI.
    [[nodiscard]] std::expected<QivBusAllocation, std::string> register_device(
        QivDeviceId device_id,
        uint64_t ring_size,
        uint64_t aux_size,
        uint64_t features = 0);

    void raise_device_irq(uint32_t slot) noexcept;
    // Fallback if a guest instruction (e.g. mov [mem], imm32) bypasses WHPX's fast doorbell decoder.
    void signal_doorbell_mmio(uint64_t offset) noexcept;

    [[nodiscard]] uint32_t read_mmio(uint64_t offset) noexcept;
    void write_mmio(uint64_t offset, uint32_t value) noexcept;

    [[nodiscard]] uint32_t device_count() const noexcept;

    // Releases all notification ports, event handles, and GPA ring mappings in strict LIFO order.
    void reset() noexcept;

private:
    struct RegisteredDevice {
        QivBusDeviceDesc desc{};
        WHV_NOTIFICATION_PORT_HANDLE doorbell_port = nullptr;
        HANDLE doorbell_event = nullptr;
        uint8_t* host_alloc = nullptr;
        uint64_t mapped_gpa = 0;
        uint64_t mapped_size = 0;
    };

    mutable std::mutex mutex_;
    WHV_PARTITION_HANDLE partition_ = nullptr;
    VirtualIoApic* ioapic_ = nullptr;
    uint64_t next_ring_gpa_ = QIV_GPA_RINGS_BASE;
    QivBusHeader header_{};
    std::vector<RegisteredDevice> devices_;
};

} // namespace qiv::vmm

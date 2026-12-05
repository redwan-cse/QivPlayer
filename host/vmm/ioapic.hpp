// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/whpx_partition.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>

namespace qiv::vmm {

class VirtualIoApic {
public:
    static constexpr uint8_t kNumPins = 24;
    using InjectCallback = std::function<void(uint32_t dest, uint32_t vector, bool level_triggered, bool logical_dest)>;

    explicit VirtualIoApic(InjectCallback inject_cb);
    explicit VirtualIoApic(const WhpxPartition& partition);
    ~VirtualIoApic();

    VirtualIoApic(const VirtualIoApic&) = delete;
    VirtualIoApic& operator=(const VirtualIoApic&) = delete;
    VirtualIoApic(VirtualIoApic&&) = delete;
    VirtualIoApic& operator=(VirtualIoApic&&) = delete;

    [[nodiscard]] uint32_t read_mmio(uint64_t offset) noexcept;
    void write_mmio(uint64_t offset, uint32_t value) noexcept;
    void raise_gsi(uint8_t gsi) noexcept;
    [[nodiscard]] bool has_cached_trigger(uint8_t gsi) noexcept;

private:
    struct CachedTrigger {
        WHV_TRIGGER_HANDLE trigger = nullptr;
        HANDLE event = nullptr;
        uint32_t dest = 0;
        uint32_t vector = 0;
    };

    static constexpr uint64_t kDefaultMaskedEntry = 0x00010000ULL;

    std::mutex mutex_;
    WHV_PARTITION_HANDLE partition_handle_ = nullptr;
    InjectCallback inject_cb_;
    uint32_t ioapic_id_ = 0;
    uint32_t ioregsel_ = 0;
    std::array<uint64_t, kNumPins> redir_{};
    std::array<CachedTrigger, kNumPins> triggers_{};
};

} // namespace qiv::vmm

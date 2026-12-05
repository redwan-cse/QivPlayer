// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/ioapic.hpp"

#include <utility>

namespace qiv::vmm {

VirtualIoApic::VirtualIoApic(InjectCallback inject_cb)
    : inject_cb_(std::move(inject_cb)) {
    redir_.fill(kDefaultMaskedEntry);
}

VirtualIoApic::VirtualIoApic(const WhpxPartition& partition)
    : VirtualIoApic([handle = partition.handle()](uint32_t dest, uint32_t vector, bool level, bool logical_dest) {
          if (handle == nullptr) {
              return;
          }
          WHV_INTERRUPT_CONTROL ctrl{};
          ctrl.Type = WHvX64InterruptTypeFixed;
          ctrl.DestinationMode = logical_dest
              ? WHvX64InterruptDestinationModeLogical
              : WHvX64InterruptDestinationModePhysical;
          ctrl.TriggerMode = level
              ? WHvX64InterruptTriggerModeLevel
              : WHvX64InterruptTriggerModeEdge;
          ctrl.Destination = dest;
          ctrl.Vector = vector;
          (void)WHvRequestInterrupt(handle, &ctrl, sizeof(ctrl));
      }) {}

uint32_t VirtualIoApic::read_mmio(uint64_t offset) noexcept {
    std::lock_guard lock(mutex_);
    if (offset == 0x00u) {
        return ioregsel_;
    }
    if (offset != 0x10u) {
        return 0u;
    }

    if (ioregsel_ == 0x00u) {
        return (ioapic_id_ & 0x0Fu) << 24;
    }
    if (ioregsel_ == 0x01u) {
        // Version 0x11, Max Redirection Entry = kNumPins - 1 (23).
        return (static_cast<uint32_t>(kNumPins - 1u) << 16) | 0x11u;
    }
    if (ioregsel_ == 0x02u) {
        return 0u; // IOAPICARB
    }
    if (ioregsel_ >= 0x10u && ioregsel_ < 0x10u + (kNumPins * 2u)) {
        const uint32_t pin = (ioregsel_ - 0x10u) / 2u;
        const bool high = ((ioregsel_ - 0x10u) & 1u) != 0;
        const uint64_t entry = redir_[pin];
        return high ? static_cast<uint32_t>(entry >> 32) : static_cast<uint32_t>(entry & 0xFFFFFFFFu);
    }
    return 0u;
}

void VirtualIoApic::write_mmio(uint64_t offset, uint32_t value) noexcept {
    std::lock_guard lock(mutex_);
    if (offset == 0x00u) {
        ioregsel_ = value & 0xFFu;
        return;
    }
    if (offset != 0x10u) {
        return;
    }

    if (ioregsel_ == 0x00u) {
        ioapic_id_ = (value >> 24) & 0x0Fu;
        return;
    }
    if (ioregsel_ >= 0x10u && ioregsel_ < 0x10u + (kNumPins * 2u)) {
        const uint32_t pin = (ioregsel_ - 0x10u) / 2u;
        const bool high = ((ioregsel_ - 0x10u) & 1u) != 0;
        if (high) {
            redir_[pin] = (redir_[pin] & 0x00000000FFFFFFFFULL) | (static_cast<uint64_t>(value) << 32);
        } else {
            // Preserve read-only delivery status / remote IRR bits (12, 14).
            const uint64_t writable = static_cast<uint64_t>(value) & ~((1ULL << 12) | (1ULL << 14));
            redir_[pin] = (redir_[pin] & 0xFFFFFFFF00000000ULL) | writable;
        }
    }
}

void VirtualIoApic::raise_gsi(uint8_t gsi) noexcept {
    if (gsi >= kNumPins) {
        return;
    }

    uint32_t dest = 0;
    uint32_t vector = 0;
    bool level = false;
    bool logical_dest = false;
    bool deliver = false;

    {
        std::lock_guard lock(mutex_);
        const uint64_t entry = redir_[gsi];
        const bool masked = ((entry >> 16) & 1ULL) != 0;
        vector = static_cast<uint32_t>(entry & 0xFFULL);
        if (!masked && vector >= 0x10u) {
            logical_dest = ((entry >> 11) & 1ULL) != 0;
            level = ((entry >> 15) & 1ULL) != 0;
            dest = static_cast<uint32_t>((entry >> 56) & 0xFFULL);
            deliver = true;
        }
    }

    if (deliver && inject_cb_) {
        inject_cb_(dest, vector, level, logical_dest);
    }
}

} // namespace qiv::vmm

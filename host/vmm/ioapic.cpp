// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/ioapic.hpp"

#include <utility>

namespace qiv::vmm {

VirtualIoApic::VirtualIoApic(InjectCallback inject_cb)
    : inject_cb_(std::move(inject_cb)) {
    redir_.fill(kDefaultMaskedEntry);
}

VirtualIoApic::VirtualIoApic(const WhpxPartition& partition)
    : partition_handle_(partition.handle()) {
    redir_.fill(kDefaultMaskedEntry);
}

VirtualIoApic::~VirtualIoApic() {
    std::lock_guard lock(mutex_);
    for (auto& trig : triggers_) {
        if (trig.trigger != nullptr && partition_handle_ != nullptr) {
            WHvDeleteTrigger(partition_handle_, trig.trigger);
            trig.trigger = nullptr;
        }
        if (trig.event != nullptr) {
            CloseHandle(trig.event);
            trig.event = nullptr;
        }
    }
}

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

            // Fast path: persistent WHvCreateTrigger + SetEvent for physical edge-triggered GSIs.
            if (partition_handle_ != nullptr && !inject_cb_ && !level && !logical_dest) {
                auto& trig = triggers_[gsi];
                if (trig.trigger == nullptr || trig.dest != dest || trig.vector != vector) {
                    if (trig.trigger != nullptr) {
                        WHvDeleteTrigger(partition_handle_, trig.trigger);
                        trig.trigger = nullptr;
                    }
                    if (trig.event != nullptr) {
                        CloseHandle(trig.event);
                        trig.event = nullptr;
                    }

                    WHV_TRIGGER_PARAMETERS params{};
                    params.TriggerType = WHvTriggerTypeInterrupt;
                    params.Interrupt.Type = WHvX64InterruptTypeFixed;
                    params.Interrupt.DestinationMode = WHvX64InterruptDestinationModePhysical;
                    params.Interrupt.TriggerMode = WHvX64InterruptTriggerModeEdge;
                    params.Interrupt.Destination = dest;
                    params.Interrupt.Vector = vector;

                    WHV_TRIGGER_HANDLE new_trig = nullptr;
                    HANDLE new_evt = nullptr;
                    if (SUCCEEDED(WHvCreateTrigger(partition_handle_, &params, &new_trig, &new_evt)) &&
                        new_trig != nullptr && new_evt != nullptr) {
                        trig.trigger = new_trig;
                        trig.event = new_evt;
                        trig.dest = dest;
                        trig.vector = vector;
                    }
                }
                if (trig.event != nullptr) {
                    SetEvent(trig.event);
                    return;
                }
            }

            deliver = true;
        }
    }

    if (!deliver) {
        return;
    }

    if (inject_cb_) {
        inject_cb_(dest, vector, level, logical_dest);
    } else if (partition_handle_ != nullptr) {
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
        (void)WHvRequestInterrupt(partition_handle_, &ctrl, sizeof(ctrl));
    }
}

bool VirtualIoApic::has_cached_trigger(uint8_t gsi) noexcept {
    if (gsi >= kNumPins) {
        return false;
    }
    std::lock_guard lock(mutex_);
    return triggers_[gsi].trigger != nullptr && triggers_[gsi].event != nullptr;
}

} // namespace qiv::vmm

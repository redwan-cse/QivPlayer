// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/cpuid_topology.hpp"

#include <Windows.h>
#include <WinHvPlatform.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace qiv::vmm {

struct PartitionConfig {
    uint32_t vcpu_count = 2;
    uint64_t tsc_frequency_hz = 0;           // 0 = inherit host TSC frequency
    uint64_t apic_frequency_hz = 200'000'000ULL;
};

struct PlatformCapabilities {
    bool hypervisor_present = false;
    bool x2apic_supported = false;
    bool synthetic_features_supported = false;
    bool pin_gpa_supported = false;
    uint64_t tsc_frequency_hz = 0;
};

[[nodiscard]] std::expected<PlatformCapabilities, std::string> query_whpx_capabilities();

class WhpxPartition {
public:
    WhpxPartition() = default;
    ~WhpxPartition();

    WhpxPartition(WhpxPartition&& other) noexcept;
    WhpxPartition& operator=(WhpxPartition&& other) noexcept;
    WhpxPartition(const WhpxPartition&) = delete;
    WhpxPartition& operator=(const WhpxPartition&) = delete;

    [[nodiscard]] static std::expected<WhpxPartition, std::string> create(const PartitionConfig& cfg);

    [[nodiscard]] WHV_PARTITION_HANDLE handle() const noexcept { return handle_; }
    [[nodiscard]] uint32_t vcpu_count() const noexcept { return vcpu_count_; }
    [[nodiscard]] WHV_X64_LOCAL_APIC_EMULATION_MODE apic_mode() const noexcept { return apic_mode_; }
    [[nodiscard]] uint64_t tsc_frequency_hz() const noexcept { return tsc_frequency_hz_; }

    [[nodiscard]] HRESULT map_gpa(
        void* host_ptr,
        uint64_t gpa,
        uint64_t size,
        WHV_MAP_GPA_RANGE_FLAGS flags) const noexcept;

    [[nodiscard]] HRESULT unmap_gpa(uint64_t gpa, uint64_t size) const noexcept;

    [[nodiscard]] HRESULT request_interrupt(
        uint32_t destination,
        uint32_t vector,
        bool level_triggered = false,
        bool logical_dest = false) const noexcept;

    [[nodiscard]] std::expected<std::pair<WHV_TRIGGER_HANDLE, HANDLE>, std::string>
    create_interrupt_trigger(uint32_t apic_id, uint32_t vector) const;

    [[nodiscard]] HRESULT delete_trigger(WHV_TRIGGER_HANDLE trigger) const noexcept;

    [[nodiscard]] std::expected<WHV_NOTIFICATION_PORT_HANDLE, std::string>
    create_doorbell(uint64_t gpa, uint32_t value_size, HANDLE event_handle) const;

    [[nodiscard]] HRESULT delete_notification_port(WHV_NOTIFICATION_PORT_HANDLE port) const noexcept;

    // Must be called after WHvCreateVirtualProcessor(vp_index) to set VP-specific CPUID overrides.
    [[nodiscard]] HRESULT configure_vp_cpuid(uint32_t vp_index) const noexcept;

private:
    void reset() noexcept;

    WHV_PARTITION_HANDLE handle_ = nullptr;
    uint32_t vcpu_count_ = 0;
    WHV_X64_LOCAL_APIC_EMULATION_MODE apic_mode_ = WHvX64LocalApicEmulationModeNone;
    uint64_t tsc_frequency_hz_ = 0;
    std::vector<GuestCacheLevel> host_caches_;
    mutable std::unique_ptr<std::mutex> cpuid_mu_;
    mutable uint64_t configured_vp_mask_ = 0ULL;
};

} // namespace qiv::vmm

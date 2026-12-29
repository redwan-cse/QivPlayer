// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/whpx_partition.hpp"

#include "vmm/cpuid_topology.hpp"

#include <cstdio>
#include <utility>
#include <vector>

namespace qiv::vmm {

namespace {

std::string format_hr(const char* step, HRESULT hr) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

WHV_SYNTHETIC_PROCESSOR_FEATURES query_supported_synthetic_features() noexcept {
    WHV_CAPABILITY cap{};
    cap.SyntheticProcessorFeaturesBanks.BanksCount = 1;
    UINT32 written = 0;
    const HRESULT hr = WHvGetCapability(
        WHvCapabilityCodeSyntheticProcessorFeaturesBanks, &cap, sizeof(cap), &written);
    if (FAILED(hr)) {
        return {};
    }
    return cap.SyntheticProcessorFeaturesBanks.Bank0;
}

WHV_X64_CPUID_RESULT2 make_partition_leaf1(
    uint32_t vcpu_count,
    WHV_X64_LOCAL_APIC_EMULATION_MODE apic_mode) noexcept {
    constexpr uint32_t kCpuidEcxX2Apic = 1u << 21;
    constexpr uint32_t kCpuidEcxHypervisor = 1u << 31;
    constexpr uint32_t kCpuidEdxHtt = 1u << 28;

    WHV_X64_CPUID_RESULT2 cpuid_leaf1{};
    cpuid_leaf1.Function = 0x1u;
    cpuid_leaf1.Index = 0u;
    cpuid_leaf1.VpIndex = 0u;
    cpuid_leaf1.Flags = static_cast<WHV_X64_CPUID_RESULT2_FLAGS>(0);
    cpuid_leaf1.Mask.Ebx = 0x00FF0000u;
    cpuid_leaf1.Output.Ebx = (vcpu_count << 16);
    cpuid_leaf1.Mask.Ecx = kCpuidEcxX2Apic | kCpuidEcxHypervisor;
    cpuid_leaf1.Output.Ecx =
        ((apic_mode == WHvX64LocalApicEmulationModeX2Apic) ? kCpuidEcxX2Apic : 0u) |
        kCpuidEcxHypervisor;
    cpuid_leaf1.Mask.Edx = kCpuidEdxHtt;
    cpuid_leaf1.Output.Edx = (vcpu_count > 1u) ? kCpuidEdxHtt : 0u;
    return cpuid_leaf1;
}

} // namespace

std::expected<PlatformCapabilities, std::string> query_whpx_capabilities() {
    PlatformCapabilities caps{};
    WHV_CAPABILITY cap{};
    UINT32 written = 0;

    HRESULT hr = WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof(cap), &written);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvGetCapability(HypervisorPresent)", hr));
    }
    caps.hypervisor_present = (cap.HypervisorPresent != FALSE);
    if (!caps.hypervisor_present) {
        return caps;
    }

    cap = {};
    hr = WHvGetCapability(WHvCapabilityCodeFeatures, &cap, sizeof(cap), &written);
    if (SUCCEEDED(hr)) {
        caps.x2apic_supported = (cap.Features.LocalApicEmulation != 0);
    }

    cap = {};
    hr = WHvGetCapability(WHvCapabilityCodeProcessorClockFrequency, &cap, sizeof(cap), &written);
    if (SUCCEEDED(hr)) {
        caps.tsc_frequency_hz = cap.ProcessorClockFrequency;
    }

    const auto synth = query_supported_synthetic_features();
    caps.synthetic_features_supported = (synth.HypervisorPresent != 0 && synth.Hv1 != 0);

    // WHvAdviseGpaRange (Pin/Populate) is supported on Windows 11 22H2+/24H2+ exo partitions.
    caps.pin_gpa_supported = caps.synthetic_features_supported;

    return caps;
}

WhpxPartition::~WhpxPartition() {
    reset();
}

WhpxPartition::WhpxPartition(WhpxPartition&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)),
      vcpu_count_(std::exchange(other.vcpu_count_, 0u)),
      apic_mode_(std::exchange(other.apic_mode_, WHvX64LocalApicEmulationModeNone)),
      tsc_frequency_hz_(std::exchange(other.tsc_frequency_hz_, 0ULL)),
      host_caches_(std::move(other.host_caches_)),
      cpuid_mu_(std::move(other.cpuid_mu_)),
      configured_vp_mask_(std::exchange(other.configured_vp_mask_, 0ULL)) {}

WhpxPartition& WhpxPartition::operator=(WhpxPartition&& other) noexcept {
    if (this != &other) {
        reset();
        handle_ = std::exchange(other.handle_, nullptr);
        vcpu_count_ = std::exchange(other.vcpu_count_, 0u);
        apic_mode_ = std::exchange(other.apic_mode_, WHvX64LocalApicEmulationModeNone);
        tsc_frequency_hz_ = std::exchange(other.tsc_frequency_hz_, 0ULL);
        host_caches_ = std::move(other.host_caches_);
        cpuid_mu_ = std::move(other.cpuid_mu_);
        configured_vp_mask_ = std::exchange(other.configured_vp_mask_, 0ULL);
    }
    return *this;
}

void WhpxPartition::reset() noexcept {
    if (handle_ != nullptr) {
        WHvDeletePartition(handle_);
        handle_ = nullptr;
    }
    vcpu_count_ = 0;
    apic_mode_ = WHvX64LocalApicEmulationModeNone;
    tsc_frequency_hz_ = 0;
    host_caches_.clear();
    cpuid_mu_.reset();
    configured_vp_mask_ = 0ULL;
}

std::expected<WhpxPartition, std::string> WhpxPartition::create(const PartitionConfig& cfg) {
    if (cfg.vcpu_count == 0 || cfg.vcpu_count > 64) {
        return std::unexpected("WhpxPartition::create: vcpu_count must be between 1 and 64");
    }

    auto caps_res = query_whpx_capabilities();
    if (!caps_res.has_value()) {
        return std::unexpected(caps_res.error());
    }
    if (!caps_res->hypervisor_present) {
        return std::unexpected("WHPX hypervisor is not present on this host");
    }

    WhpxPartition part;
    HRESULT hr = WHvCreatePartition(&part.handle_);
    if (FAILED(hr) || part.handle_ == nullptr) {
        return std::unexpected(format_hr("WHvCreatePartition", hr));
    }
    part.vcpu_count_ = cfg.vcpu_count;

    // 1. Processor count.
    WHV_PARTITION_PROPERTY prop{};
    prop.ProcessorCount = cfg.vcpu_count;
    hr = WHvSetPartitionProperty(
        part.handle_, WHvPartitionPropertyCodeProcessorCount, &prop, sizeof(prop));
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvSetPartitionProperty(ProcessorCount)", hr));
    }

    // 2. Local APIC emulation MUST be configured before WHvSetupPartition (Pitfall #1).
    prop = {};
    prop.LocalApicEmulationMode = WHvX64LocalApicEmulationModeX2Apic;
    hr = WHvSetPartitionProperty(
        part.handle_, WHvPartitionPropertyCodeLocalApicEmulationMode, &prop, sizeof(prop));
    if (SUCCEEDED(hr)) {
        part.apic_mode_ = WHvX64LocalApicEmulationModeX2Apic;
    } else {
        prop = {};
        prop.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
        hr = WHvSetPartitionProperty(
            part.handle_, WHvPartitionPropertyCodeLocalApicEmulationMode, &prop, sizeof(prop));
        if (FAILED(hr)) {
            return std::unexpected(format_hr("WHvSetPartitionProperty(LocalApicEmulationMode)", hr));
        }
        part.apic_mode_ = WHvX64LocalApicEmulationModeXApic;
    }

    // 3. Keep runtime CPUID/MSR exits disabled (prefer static properties).
    prop = {};
    prop.ExtendedVmExits.X64CpuidExit = 0;
    prop.ExtendedVmExits.X64MsrExit = 0;
    hr = WHvSetPartitionProperty(
        part.handle_, WHvPartitionPropertyCodeExtendedVmExits, &prop, sizeof(prop));
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvSetPartitionProperty(ExtendedVmExits)", hr));
    }

    // Ignore unimplemented MSR writes and return 0 on reads to prevent spurious #GP panics.
    prop = {};
    prop.UnimplementedMsrAction = WHvMsrActionIgnoreWriteReadZero;
    WHvSetPartitionProperty(
        part.handle_, WHvPartitionPropertyCodeUnimplementedMsrAction, &prop, sizeof(prop));

    // 4. Enable Hyper-V synthetic frequency/TSC enlightenments when supported.
    const auto supported_synth = query_supported_synthetic_features();
    if (supported_synth.HypervisorPresent != 0 && supported_synth.Hv1 != 0) {
        WHV_SYNTHETIC_PROCESSOR_FEATURES desired{};
        desired.HypervisorPresent = 1;
        desired.Hv1 = 1;
        desired.AccessHypercallRegs = 1;
        desired.AccessFrequencyRegs = 1;
        desired.AccessPartitionReferenceCounter = 1;
        desired.AccessPartitionReferenceTsc = 1;
        desired.AccessVpIndex = 1;

        prop = {};
        prop.SyntheticProcessorFeaturesBanks.BanksCount = 1;
        prop.SyntheticProcessorFeaturesBanks.Bank0.AsUINT64 =
            desired.AsUINT64 & supported_synth.AsUINT64;
        hr = WHvSetPartitionProperty(
            part.handle_,
            WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks,
            &prop,
            sizeof(prop));
        if (FAILED(hr)) {
            return std::unexpected(
                format_hr("WHvSetPartitionProperty(SyntheticProcessorFeaturesBanks)", hr));
        }
    }

    // Enable TscInvariantSupport (ProcessorFeaturesBanks.Bank1) when supported by the host so
    // WHPX advertises HV_ACCESS_TSC_INVARIANT (CPUID 0x40000003.EAX[15]) and implements
    // HV_X64_MSR_TSC_INVARIANT_CONTROL natively. This lets Linux stay on `clocksource=tsc`
    // with high-resolution timers and tickless NO_HZ_IDLE instead of falling back to 250 Hz jiffies.
    {
        WHV_CAPABILITY host_pf{};
        host_pf.ProcessorFeaturesBanks.BanksCount = 2;
        UINT32 pf_written = 0;
        if (SUCCEEDED(WHvGetCapability(
                WHvCapabilityCodeProcessorFeaturesBanks, &host_pf, sizeof(host_pf), &pf_written)) &&
            host_pf.ProcessorFeaturesBanks.Bank1.TscInvariantSupport != 0) {
            WHV_PARTITION_PROPERTY cur_pf{};
            cur_pf.ProcessorFeaturesBanks.BanksCount = 2;
            UINT32 cur_written = 0;
            if (SUCCEEDED(WHvGetPartitionProperty(
                    part.handle_,
                    WHvPartitionPropertyCodeProcessorFeaturesBanks,
                    &cur_pf,
                    sizeof(cur_pf),
                    &cur_written))) {
                cur_pf.ProcessorFeaturesBanks.BanksCount = 2;
                cur_pf.ProcessorFeaturesBanks.Bank1.TscInvariantSupport = 1;
                (void)WHvSetPartitionProperty(
                    part.handle_,
                    WHvPartitionPropertyCodeProcessorFeaturesBanks,
                    &cur_pf,
                    sizeof(cur_pf));
            }
        }
    }

    // Configure TSC / APIC clock frequencies.
    part.tsc_frequency_hz_ = (cfg.tsc_frequency_hz != 0) ? cfg.tsc_frequency_hz : caps_res->tsc_frequency_hz;
    if (cfg.tsc_frequency_hz != 0) {
        prop = {};
        prop.ProcessorClockFrequency = cfg.tsc_frequency_hz;
        WHvSetPartitionProperty(
            part.handle_, WHvPartitionPropertyCodeProcessorClockFrequency, &prop, sizeof(prop));
    }
    if (cfg.apic_frequency_hz != 0) {
        prop = {};
        prop.InterruptClockFrequency = cfg.apic_frequency_hz;
        WHvSetPartitionProperty(
            part.handle_, WHvPartitionPropertyCodeInterruptClockFrequency, &prop, sizeof(prop));
    }

    // 5. Configure partition-wide CPUID Leaf 0x1 overrides (logical count, X2APIC, HYPERVISOR, HTT)
    // plus Deterministic Cache Parameters (Leaf 0x04) so the guest kernel exposes L1/L2/L3 cache sysfs.
    // VP-specific APIC IDs and topology leaves (0x0B/0x1F) require VPs to exist first and are
    // cumulatively applied via configure_vp_cpuid(vp) after WHvCreateVirtualProcessor.
    part.host_caches_ = query_host_cache_levels();
    part.cpuid_mu_ = std::make_unique<std::mutex>();
    const WHV_X64_CPUID_RESULT2 cpuid_leaf1 = make_partition_leaf1(cfg.vcpu_count, part.apic_mode_);
    const auto topo_specs = build_partition_cpuid_topology_specs(cfg.vcpu_count, 0ULL, part.host_caches_, false);
    std::vector<WHV_X64_CPUID_RESULT2> part_entries;
    part_entries.push_back(cpuid_leaf1);
    for (const auto& s : topo_specs) {
        if (s.vp_specific || s.function != 0x04u) {
            continue;
        }
        WHV_X64_CPUID_RESULT2 e{};
        e.Function = s.function;
        e.Index = s.index;
        e.VpIndex = 0u;
        e.Flags = WHvX64CpuidResult2FlagSubleafSpecific;
        e.Mask.Eax = 0xFFFFFFFFu;
        e.Mask.Ebx = 0xFFFFFFFFu;
        e.Mask.Ecx = 0xFFFFFFFFu;
        e.Mask.Edx = 0xFFFFFFFFu;
        e.Output.Eax = s.eax;
        e.Output.Ebx = s.ebx;
        e.Output.Ecx = s.ecx;
        e.Output.Edx = s.edx;
        part_entries.push_back(e);
    }

    hr = WHvSetPartitionProperty(
        part.handle_,
        WHvPartitionPropertyCodeCpuidResultList2,
        part_entries.data(),
        static_cast<UINT32>(part_entries.size() * sizeof(WHV_X64_CPUID_RESULT2)));
    if (FAILED(hr)) {
        // Non-fatal fallback if host WHPX rejects subleaf 0x04 overrides: keep Leaf 0x1 mandatory.
        hr = WHvSetPartitionProperty(
            part.handle_,
            WHvPartitionPropertyCodeCpuidResultList2,
            &cpuid_leaf1,
            sizeof(cpuid_leaf1));
        if (FAILED(hr)) {
            return std::unexpected(format_hr("WHvSetPartitionProperty(CpuidResultList2)", hr));
        }
    }

    // 6. Finalize partition inside the hypervisor.
    hr = WHvSetupPartition(part.handle_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvSetupPartition", hr));
    }

    return part;
}

HRESULT WhpxPartition::map_gpa(
    void* host_ptr,
    uint64_t gpa,
    uint64_t size,
    WHV_MAP_GPA_RANGE_FLAGS flags) const noexcept {
    if (handle_ == nullptr) {
        return E_HANDLE;
    }
    return WHvMapGpaRange(handle_, host_ptr, gpa, size, flags);
}

HRESULT WhpxPartition::unmap_gpa(uint64_t gpa, uint64_t size) const noexcept {
    if (handle_ == nullptr) {
        return E_HANDLE;
    }
    return WHvUnmapGpaRange(handle_, gpa, size);
}

HRESULT WhpxPartition::request_interrupt(
    uint32_t destination,
    uint32_t vector,
    bool level_triggered,
    bool logical_dest) const noexcept {
    if (handle_ == nullptr) {
        return E_HANDLE;
    }
    WHV_INTERRUPT_CONTROL ctrl{};
    ctrl.Type = WHvX64InterruptTypeFixed;
    ctrl.DestinationMode = logical_dest
        ? WHvX64InterruptDestinationModeLogical
        : WHvX64InterruptDestinationModePhysical;
    ctrl.TriggerMode = level_triggered
        ? WHvX64InterruptTriggerModeLevel
        : WHvX64InterruptTriggerModeEdge;
    ctrl.Destination = destination;
    ctrl.Vector = vector;
    return WHvRequestInterrupt(handle_, &ctrl, sizeof(ctrl));
}

std::expected<std::pair<WHV_TRIGGER_HANDLE, HANDLE>, std::string>
WhpxPartition::create_interrupt_trigger(uint32_t apic_id, uint32_t vector) const {
    if (handle_ == nullptr) {
        return std::unexpected("WhpxPartition::create_interrupt_trigger: invalid partition handle");
    }
    WHV_TRIGGER_PARAMETERS params{};
    params.TriggerType = WHvTriggerTypeInterrupt;
    params.Interrupt.Type = WHvX64InterruptTypeFixed;
    params.Interrupt.DestinationMode = WHvX64InterruptDestinationModePhysical;
    params.Interrupt.TriggerMode = WHvX64InterruptTriggerModeEdge;
    params.Interrupt.Destination = apic_id;
    params.Interrupt.Vector = vector;

    WHV_TRIGGER_HANDLE trigger = nullptr;
    HANDLE event_handle = nullptr;
    const HRESULT hr = WHvCreateTrigger(handle_, &params, &trigger, &event_handle);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvCreateTrigger", hr));
    }
    return std::make_pair(trigger, event_handle);
}

HRESULT WhpxPartition::delete_trigger(WHV_TRIGGER_HANDLE trigger) const noexcept {
    if (handle_ == nullptr || trigger == nullptr) {
        return E_INVALIDARG;
    }
    return WHvDeleteTrigger(handle_, trigger);
}

std::expected<WHV_NOTIFICATION_PORT_HANDLE, std::string>
WhpxPartition::create_doorbell(uint64_t gpa, uint32_t value_size, HANDLE event_handle) const {
    if (handle_ == nullptr || event_handle == nullptr) {
        return std::unexpected("WhpxPartition::create_doorbell: invalid partition or event handle");
    }
    WHV_NOTIFICATION_PORT_PARAMETERS params{};
    params.NotificationPortType = WHvNotificationPortTypeDoorbell;
    params.Doorbell.GuestAddress = gpa;
    params.Doorbell.Length = value_size;
    params.Doorbell.MatchOnLength = (value_size > 0u) ? 1u : 0u;
    params.Doorbell.MatchOnValue = 0u;

    WHV_NOTIFICATION_PORT_HANDLE port = nullptr;
    const HRESULT hr = WHvCreateNotificationPort(handle_, &params, event_handle, &port);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvCreateNotificationPort", hr));
    }
    return port;
}

HRESULT WhpxPartition::delete_notification_port(WHV_NOTIFICATION_PORT_HANDLE port) const noexcept {
    if (handle_ == nullptr || port == nullptr) {
        return E_INVALIDARG;
    }
    return WHvDeleteNotificationPort(handle_, port);
}

HRESULT WhpxPartition::configure_vp_cpuid(uint32_t vp_index) const noexcept {
    if (handle_ == nullptr || vp_index >= vcpu_count_ || vp_index >= 64u || cpuid_mu_ == nullptr) {
        return E_INVALIDARG;
    }
    try {
        std::lock_guard lock(*cpuid_mu_);
        configured_vp_mask_ |= (1ULL << vp_index);
        const uint64_t active_mask = configured_vp_mask_;
        const WHV_X64_CPUID_RESULT2 part_leaf1 = make_partition_leaf1(vcpu_count_, apic_mode_);

        auto build_cumulative_list = [&](bool include_cache_and_topo, bool include_leaf_1f) {
            std::vector<WHV_X64_CPUID_RESULT2> entries;
            entries.push_back(part_leaf1);

            for (uint32_t vp = 0u; vp < vcpu_count_; ++vp) {
                if ((active_mask & (1ULL << vp)) == 0ULL) {
                    continue;
                }
                WHV_X64_CPUID_RESULT2 vp_leaf1{};
                vp_leaf1.Function = 0x1u;
                vp_leaf1.Index = 0u;
                vp_leaf1.VpIndex = vp;
                vp_leaf1.Flags = WHvX64CpuidResult2FlagVpSpecific;
                vp_leaf1.Mask.Ebx = 0xFF000000u;
                vp_leaf1.Output.Ebx = (vp << 24);
                entries.push_back(vp_leaf1);
            }

            if (include_cache_and_topo) {
                const auto specs = build_partition_cpuid_topology_specs(
                    vcpu_count_, active_mask, host_caches_, include_leaf_1f);
                for (const auto& s : specs) {
                    WHV_X64_CPUID_RESULT2 e{};
                    e.Function = s.function;
                    e.Index = s.index;
                    e.VpIndex = s.vp_specific ? s.vp_index : 0u;
                    e.Flags = s.vp_specific
                                  ? static_cast<WHV_X64_CPUID_RESULT2_FLAGS>(
                                        WHvX64CpuidResult2FlagVpSpecific | WHvX64CpuidResult2FlagSubleafSpecific)
                                  : WHvX64CpuidResult2FlagSubleafSpecific;
                    e.Mask.Eax = 0xFFFFFFFFu;
                    e.Mask.Ebx = 0xFFFFFFFFu;
                    e.Mask.Ecx = 0xFFFFFFFFu;
                    e.Mask.Edx = 0xFFFFFFFFu;
                    e.Output.Eax = s.eax;
                    e.Output.Ebx = s.ebx;
                    e.Output.Ecx = s.ecx;
                    e.Output.Edx = s.edx;
                    entries.push_back(e);
                }
            }
            return entries;
        };

        // WHvSetPartitionProperty(CpuidResultList2) replaces the partition's entire CPUID override
        // table on each call, so always submit partition-wide Leaf 0x01/0x04 plus all active VPs.
        const auto with_1f = build_cumulative_list(true, true);
        HRESULT hr = WHvSetPartitionProperty(
            handle_,
            WHvPartitionPropertyCodeCpuidResultList2,
            with_1f.data(),
            static_cast<UINT32>(with_1f.size() * sizeof(WHV_X64_CPUID_RESULT2)));
        if (SUCCEEDED(hr)) {
            return hr;
        }

        const auto with_0b = build_cumulative_list(true, false);
        hr = WHvSetPartitionProperty(
            handle_,
            WHvPartitionPropertyCodeCpuidResultList2,
            with_0b.data(),
            static_cast<UINT32>(with_0b.size() * sizeof(WHV_X64_CPUID_RESULT2)));
        if (SUCCEEDED(hr)) {
            return hr;
        }

        const auto leaf1_only = build_cumulative_list(false, false);
        return WHvSetPartitionProperty(
            handle_,
            WHvPartitionPropertyCodeCpuidResultList2,
            leaf1_only.data(),
            static_cast<UINT32>(leaf1_only.size() * sizeof(WHV_X64_CPUID_RESULT2)));
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

WHV_X64_CPUID_RESULT2 make_partition_leaf1(
    uint32_t vcpu_count,
    WHV_X64_LOCAL_APIC_EMULATION_MODE apic_mode) noexcept {
    constexpr uint32_t kCpuidEcxX2Apic = 1u << 21;
    constexpr uint32_t kCpuidEcxHypervisor = 1u << 31;
    constexpr uint32_t kCpuidEdxHtt = 1u << 28;

    WHV_X64_CPUID_RESULT2 cpuid_leaf1{};
    cpuid_leaf1.Function = 0x1u;
    cpuid_leaf1.Index = 0u;
    cpuid_leaf1.VpIndex = 0u;
    cpuid_leaf1.Flags = static_cast<WHV_X64_CPUID_RESULT2_FLAGS>(0);
    cpuid_leaf1.Mask.Ebx = 0x00FF0000u;
    cpuid_leaf1.Output.Ebx = (vcpu_count << 16);
    cpuid_leaf1.Mask.Ecx = kCpuidEcxX2Apic | kCpuidEcxHypervisor;
    cpuid_leaf1.Output.Ecx =
        ((apic_mode == WHvX64LocalApicEmulationModeX2Apic) ? kCpuidEcxX2Apic : 0u) |
        kCpuidEcxHypervisor;
    cpuid_leaf1.Mask.Edx = kCpuidEdxHtt;
    cpuid_leaf1.Output.Edx = (vcpu_count > 1u) ? kCpuidEdxHtt : 0u;
    return cpuid_leaf1;
}

} // namespace qiv::vmm

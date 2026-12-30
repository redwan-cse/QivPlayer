// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/cpu_affinity.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace qiv::vmm {

std::vector<CpuSetDescriptor> parse_cpu_set_information_buffer(std::span<const uint8_t> buf) {
    std::vector<CpuSetDescriptor> descriptors;
    size_t offset = 0u;
    while (offset + sizeof(ULONG) <= buf.size()) {
        ULONG entry_size = 0u;
        std::memcpy(&entry_size, buf.data() + offset, sizeof(ULONG));
        if (entry_size == 0u || entry_size > buf.size() - offset) {
            break;
        }
        if (entry_size >= sizeof(SYSTEM_CPU_SET_INFORMATION)) {
            SYSTEM_CPU_SET_INFORMATION info{};
            std::memcpy(&info, buf.data() + offset, sizeof(SYSTEM_CPU_SET_INFORMATION));
            if (info.Type == CpuSetInformation) {
                descriptors.push_back(CpuSetDescriptor{
                    static_cast<uint32_t>(info.CpuSet.Id),
                    info.CpuSet.EfficiencyClass,
                    info.CpuSet.CoreIndex,
                    info.CpuSet.LogicalProcessorIndex,
                });
            }
        }
        offset += entry_size;
    }
    return descriptors;
}

std::vector<uint32_t> select_pcore_cpu_set_ids(std::span<const CpuSetDescriptor> sets) {
    if (sets.empty()) {
        return {};
    }
    uint8_t min_eff = sets[0].efficiency_class;
    uint8_t max_eff = sets[0].efficiency_class;
    for (const auto& s : sets) {
        min_eff = std::min(min_eff, s.efficiency_class);
        max_eff = std::max(max_eff, s.efficiency_class);
    }
    if (min_eff == max_eff) {
        return {};
    }
    std::vector<uint32_t> pcores;
    pcores.reserve(sets.size());
    for (const auto& s : sets) {
        if (s.efficiency_class == max_eff) {
            pcores.push_back(s.id);
        }
    }
    if (pcores.size() < 2u) {
        return {};
    }
    return pcores;
}

namespace {

const std::vector<ULONG>& cached_host_pcore_cpu_set_ids() noexcept {
    static const std::vector<ULONG> kIds = []() -> std::vector<ULONG> {
        ULONG needed = 0u;
        (void)GetSystemCpuSetInformation(nullptr, 0u, &needed, GetCurrentProcess(), 0u);
        if (needed == 0u || needed > (1024u * 1024u)) {
            return {};
        }
        std::vector<uint8_t> buf(needed, 0u);
        ULONG returned = 0u;
        if (GetSystemCpuSetInformation(
                reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()),
                needed,
                &returned,
                GetCurrentProcess(),
                0u) == FALSE ||
            returned == 0u) {
            return {};
        }

        const auto descriptors = parse_cpu_set_information_buffer(
            std::span<const uint8_t>(buf.data(), returned));
        const auto selected = select_pcore_cpu_set_ids(descriptors);
        std::vector<ULONG> out;
        out.reserve(selected.size());
        for (uint32_t id : selected) {
            out.push_back(static_cast<ULONG>(id));
        }
        return out;
    }();
    return kIds;
}

} // namespace

bool apply_soft_pcore_preference(HANDLE thread_handle) noexcept {
    if (thread_handle == nullptr) {
        return false;
    }
    const auto& ids = cached_host_pcore_cpu_set_ids();
    if (ids.empty()) {
        return false;
    }
    return SetThreadSelectedCpuSets(
               thread_handle, ids.data(), static_cast<ULONG>(ids.size())) != FALSE;
}

} // namespace qiv::vmm

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <cstdint>
#include <span>
#include <vector>

namespace qiv::vmm {

struct CpuSetDescriptor {
    uint32_t id = 0u;
    uint8_t efficiency_class = 0u;
    uint8_t core_index = 0u;
    uint8_t logical_processor_index = 0u;
};

// Parses a raw GetSystemCpuSetInformation byte buffer into descriptors, rejecting
// truncated records where Size < sizeof(SYSTEM_CPU_SET_INFORMATION) without OOB reads.
[[nodiscard]] std::vector<CpuSetDescriptor> parse_cpu_set_information_buffer(
    std::span<const uint8_t> buf);

// Pure selector: returns the CPU set IDs belonging to the highest-performance efficiency class
// on hybrid Intel/AMD hosts (e.g. P-cores). Returns empty (no-op) on homogeneous CPUs or when
// fewer than 2 P-core logical CPUs exist so threads are never bottlenecked onto a single core.
[[nodiscard]] std::vector<uint32_t> select_pcore_cpu_set_ids(
    std::span<const CpuSetDescriptor> sets);

// Applies a soft Windows scheduler preference (SetThreadSelectedCpuSets) favoring P-cores on
// hybrid CPUs without hard-pinning. Returns true if a hybrid preference was applied, false
// when no-op (homogeneous CPU, degenerate topology, or invalid handle).
bool apply_soft_pcore_preference(HANDLE thread_handle) noexcept;

} // namespace qiv::vmm

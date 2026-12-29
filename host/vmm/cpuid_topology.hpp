// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace qiv::vmm {

struct GuestCacheLevel {
    uint8_t level = 1u;       // 1, 2, 3
    uint8_t type = 1u;        // 1=Data, 2=Instruction, 3=Unified
    uint32_t line_size = 64u; // bytes (typically 64)
    uint32_t ways = 8u;       // associativity
    uint32_t sets = 64u;      // number of cache sets
    uint32_t sharing_vcpus = 1u;
};

struct CpuidLeafSpec {
    uint32_t function = 0u;
    uint32_t index = 0u;
    uint32_t eax = 0u;
    uint32_t ebx = 0u;
    uint32_t ecx = 0u;
    uint32_t edx = 0u;
    bool vp_specific = false;
    uint32_t vp_index = 0u;
};

// Queries the host CPU's L1/L2/L3 cache geometry (Intel Leaf 0x04 or AMD Leaf 0x8000001D),
// falling back to truthful standard x86_64 L1d/L1i/L2/L3 descriptors if unavailable.
[[nodiscard]] std::vector<GuestCacheLevel> query_host_cache_levels() noexcept;

// Builds guest CPUID leaf specifications for Deterministic Cache Parameters (Leaf 0x04,
// partition-wide) and Extended Topology Enumeration (Leaves 0x0B & 0x1F, VP-specific).
[[nodiscard]] std::vector<CpuidLeafSpec> build_guest_cpuid_topology_specs(
    uint32_t vcpu_count,
    uint32_t vp_index,
    std::span<const GuestCacheLevel> caches);

// Builds a cumulative partition-wide + multi-VP CPUID specification list for WHPX
// WHvPartitionPropertyCodeCpuidResultList2 (which replaces the entire override list per call).
[[nodiscard]] std::vector<CpuidLeafSpec> build_partition_cpuid_topology_specs(
    uint32_t vcpu_count,
    uint64_t active_vp_mask,
    std::span<const GuestCacheLevel> caches,
    bool include_leaf_1f = true);

} // namespace qiv::vmm

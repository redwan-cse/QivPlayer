// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/cpuid_topology.hpp"

#include <intrin.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace qiv::vmm {

namespace {

std::vector<GuestCacheLevel> default_fallback_caches() {
    return {
        GuestCacheLevel{1u, 1u, 64u,  8u,    64u, 1u}, // 32 KiB L1d
        GuestCacheLevel{1u, 2u, 64u,  8u,    64u, 1u}, // 32 KiB L1i
        GuestCacheLevel{2u, 3u, 64u,  8u,  1024u, 1u}, // 512 KiB L2
        GuestCacheLevel{3u, 3u, 64u, 16u, 16384u, 0u}, // 16 MiB L3 (shared across vCPUs)
    };
}

std::vector<GuestCacheLevel> parse_deterministic_cache_leaf(uint32_t leaf) {
    std::vector<GuestCacheLevel> out;
    for (uint32_t sub = 0u; sub < 16u; ++sub) {
        int regs[4]{};
        __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(sub));
        const uint32_t eax = static_cast<uint32_t>(regs[0]);
        const uint32_t ebx = static_cast<uint32_t>(regs[1]);
        const uint32_t ecx = static_cast<uint32_t>(regs[2]);
        const uint8_t type = static_cast<uint8_t>(eax & 0x1Fu);
        if (type == 0u) {
            break;
        }
        const uint8_t level = static_cast<uint8_t>((eax >> 5) & 0x7u);
        const uint32_t line_size = (ebx & 0xFFFu) + 1u;
        const uint32_t partitions = ((ebx >> 12) & 0x3FFu) + 1u;
        const uint32_t ways = (((ebx >> 22) & 0x3FFu) + 1u) * partitions;
        const uint32_t sets = ecx + 1u;
        if (level < 1u || level > 3u || type > 3u || line_size < 32u || ways == 0u || sets == 0u) {
            continue;
        }
        out.push_back(GuestCacheLevel{
            level,
            type,
            line_size,
            std::min(ways, 1024u),
            sets,
            (level >= 3u) ? 0u : 1u,
        });
    }
    return out;
}

} // namespace

bool is_host_amd_cpu() noexcept {
    int leaf0[4]{};
    __cpuid(leaf0, 0);
    char vendor[13]{};
    std::memcpy(vendor + 0, &leaf0[1], 4);
    std::memcpy(vendor + 4, &leaf0[3], 4);
    std::memcpy(vendor + 8, &leaf0[2], 4);
    return std::strcmp(vendor, "AuthenticAMD") == 0;
}

std::vector<GuestCacheLevel> query_host_cache_levels() noexcept {
    try {
        int leaf0[4]{};
        __cpuid(leaf0, 0);
        const uint32_t max_std = static_cast<uint32_t>(leaf0[0]);

        char vendor[13]{};
        std::memcpy(vendor + 0, &leaf0[1], 4);
        std::memcpy(vendor + 4, &leaf0[3], 4);
        std::memcpy(vendor + 8, &leaf0[2], 4);

        std::vector<GuestCacheLevel> parsed;
        if (std::strcmp(vendor, "AuthenticAMD") == 0) {
            int ext0[4]{};
            __cpuid(ext0, static_cast<int>(0x80000000u));
            const uint32_t max_ext = static_cast<uint32_t>(ext0[0]);
            if (max_ext >= 0x8000001Du) {
                parsed = parse_deterministic_cache_leaf(0x8000001Du);
            }
        } else if (max_std >= 0x04u) {
            parsed = parse_deterministic_cache_leaf(0x04u);
        }

        if (parsed.size() >= 3u) {
            return parsed;
        }
        return default_fallback_caches();
    } catch (...) {
        return {};
    }
}

std::vector<CpuidLeafSpec> build_guest_cpuid_topology_specs(
    uint32_t vcpu_count,
    uint32_t vp_index,
    std::span<const GuestCacheLevel> caches,
    bool emit_amd_cache_leaf) {
    const uint32_t vcpus = std::clamp(vcpu_count, 1u, 64u);
    const std::vector<GuestCacheLevel> fallback = caches.empty() ? default_fallback_caches() : std::vector<GuestCacheLevel>{};
    const std::span<const GuestCacheLevel> active_caches = caches.empty() ? std::span<const GuestCacheLevel>(fallback) : caches;
    const uint32_t cache_leaf = emit_amd_cache_leaf ? 0x8000001Du : 0x04u;

    std::vector<CpuidLeafSpec> specs;
    specs.reserve(active_caches.size() + 1u + 6u);

    // 1. Deterministic Cache Parameters (Intel Leaf 0x04 or AMD Leaf 0x8000001D, partition-wide).
    uint32_t sub = 0u;
    for (const auto& c : active_caches) {
        const uint32_t type = std::clamp<uint32_t>(c.type, 1u, 3u);
        const uint32_t level = std::clamp<uint32_t>(c.level, 1u, 3u);
        const uint32_t line_size = std::clamp(c.line_size, 32u, 4096u);
        const uint32_t ways = std::clamp(c.ways, 1u, 1024u);
        const uint32_t sets = std::max(1u, c.sets);
        const uint32_t sharing =
            (level >= 3u)
                ? vcpus
                : std::clamp(c.sharing_vcpus == 0u ? 1u : c.sharing_vcpus, 1u, vcpus);

        CpuidLeafSpec entry{};
        entry.function = cache_leaf;
        entry.index = sub++;
        entry.eax = (type & 0x1Fu) |
                    ((level & 0x7u) << 5) |
                    (1u << 8) | // Self-initializing cache level
                    (((sharing - 1u) & 0xFFFu) << 14) |
                    (((vcpus - 1u) & 0x3Fu) << 26);
        entry.ebx = ((line_size - 1u) & 0xFFFu) |
                    (((ways - 1u) & 0x3FFu) << 22);
        entry.ecx = sets - 1u;
        entry.edx = (level >= 3u) ? 0x2u : 0u; // Inclusive L3
        entry.vp_specific = false;
        entry.vp_index = 0u;
        specs.push_back(entry);
    }
    // Terminator subleaf for deterministic cache leaf (EAX[4:0] == 0).
    specs.push_back(CpuidLeafSpec{cache_leaf, sub, 0u, 0u, 0u, 0u, false, 0u});

    // 2. Leaves 0x0B & 0x1F (Extended Topology Enumeration, VP-specific x2APIC ID).
    const uint32_t core_shift = (vcpus <= 1u) ? 0u : static_cast<uint32_t>(std::bit_width(vcpus - 1u));
    for (uint32_t topo_fn : {0x0Bu, 0x1Fu}) {
        // Subleaf 0: SMT level (1 logical thread per core -> distinct core_id per vCPU).
        specs.push_back(CpuidLeafSpec{
            topo_fn, 0u,
            0u,                 // EAX: shift = 0
            1u,                 // EBX: 1 logical processor at SMT level
            (1u << 8) | 0u,     // ECX: type=1 (SMT), level=0
            vp_index,           // EDX: x2APIC ID
            true,
            vp_index,
        });
        // Subleaf 1: Core level (all vCPUs in 1 package).
        specs.push_back(CpuidLeafSpec{
            topo_fn, 1u,
            core_shift,         // EAX: shift to package ID
            vcpus,              // EBX: logical processors in package
            (2u << 8) | 1u,     // ECX: type=2 (Core), level=1
            vp_index,           // EDX: x2APIC ID
            true,
            vp_index,
        });
        // Subleaf 2: Terminator (type = 0).
        specs.push_back(CpuidLeafSpec{
            topo_fn, 2u,
            0u,
            0u,
            2u,                 // ECX: type=0 (invalid/end), level=2
            vp_index,
            true,
            vp_index,
        });
    }

    return specs;
}

std::vector<CpuidLeafSpec> build_partition_cpuid_topology_specs(
    uint32_t vcpu_count,
    uint64_t active_vp_mask,
    std::span<const GuestCacheLevel> caches,
    bool include_leaf_1f,
    bool emit_amd_cache_leaf) {
    const uint32_t vcpus = std::clamp(vcpu_count, 1u, 64u);
    std::vector<CpuidLeafSpec> out;

    // Partition-wide cache hierarchy once (Intel Leaf 0x04 or AMD Leaf 0x8000001D).
    const auto base_specs = build_guest_cpuid_topology_specs(vcpus, 0u, caches, emit_amd_cache_leaf);
    for (const auto& s : base_specs) {
        if (!s.vp_specific) {
            out.push_back(s);
        }
    }

    // Per-VP Extended Topology leaves (0x0B and optional 0x1F) for every active VP.
    for (uint32_t vp = 0u; vp < vcpus; ++vp) {
        if ((active_vp_mask & (1ULL << vp)) == 0ULL) {
            continue;
        }
        const auto vp_specs = build_guest_cpuid_topology_specs(vcpus, vp, caches, emit_amd_cache_leaf);
        for (const auto& s : vp_specs) {
            if (!s.vp_specific) {
                continue;
            }
            if (s.function == 0x1Fu && !include_leaf_1f) {
                continue;
            }
            out.push_back(s);
        }
    }
    return out;
}

} // namespace qiv::vmm

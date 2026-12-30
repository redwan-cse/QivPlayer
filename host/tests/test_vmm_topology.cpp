// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "vmm/cpu_affinity.hpp"
#include "vmm/cpuid_topology.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

TEST_CASE("select_pcore_cpu_set_ids prefers P-cores on hybrid CPUs and no-ops on homogeneous/degenerate hosts",
          "[vmm][topology]") {
    using qiv::vmm::CpuSetDescriptor;
    using qiv::vmm::select_pcore_cpu_set_ids;

    // Empty input -> no-op.
    REQUIRE(select_pcore_cpu_set_ids({}).empty());

    // Homogeneous 10C/20T (all efficiency_class == 0) -> empty (no-op).
    std::vector<CpuSetDescriptor> homogeneous;
    for (uint32_t i = 0u; i < 20u; ++i) {
        homogeneous.push_back(CpuSetDescriptor{256u + i, 0u, static_cast<uint8_t>(i / 2u), static_cast<uint8_t>(i)});
    }
    REQUIRE(select_pcore_cpu_set_ids(homogeneous).empty());

    // Hybrid 6P+8E (12 P-core threads class=1, 8 E-core threads class=0) -> exact 12 P-core IDs.
    std::vector<CpuSetDescriptor> hybrid;
    for (uint32_t i = 0u; i < 12u; ++i) {
        hybrid.push_back(CpuSetDescriptor{100u + i, 1u, static_cast<uint8_t>(i / 2u), static_cast<uint8_t>(i)});
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        hybrid.push_back(CpuSetDescriptor{200u + i, 0u, static_cast<uint8_t>(6u + i), static_cast<uint8_t>(12u + i)});
    }
    const auto pcores = select_pcore_cpu_set_ids(hybrid);
    REQUIRE(pcores.size() == 12u);
    for (uint32_t i = 0u; i < 12u; ++i) {
        REQUIRE(pcores[i] == 100u + i);
    }

    // Review Focus #4: Degenerate hybrid (1 P-core thread + 8 E-cores) -> empty (refuses 1-core bottleneck).
    std::vector<CpuSetDescriptor> degenerate;
    degenerate.push_back(CpuSetDescriptor{100u, 1u, 0u, 0u});
    for (uint32_t i = 0u; i < 8u; ++i) {
        degenerate.push_back(CpuSetDescriptor{200u + i, 0u, static_cast<uint8_t>(1u + i), static_cast<uint8_t>(1u + i)});
    }
    REQUIRE(select_pcore_cpu_set_ids(degenerate).empty());

    // Deferred Minor #5: parse_cpu_set_information_buffer must skip truncated entries where
    // info->Size < sizeof(SYSTEM_CPU_SET_INFORMATION) without OOB reads.
    {
        std::vector<uint8_t> raw(sizeof(SYSTEM_CPU_SET_INFORMATION) * 2u, 0u);
        // Entry 0: valid full entry.
        auto* e0 = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(raw.data());
        e0->Size = sizeof(SYSTEM_CPU_SET_INFORMATION);
        e0->Type = CpuSetInformation;
        e0->CpuSet.Id = 301u;
        e0->CpuSet.EfficiencyClass = 1u;
        e0->CpuSet.CoreIndex = 0u;
        e0->CpuSet.LogicalProcessorIndex = 0u;
        // Entry 1: truncated Size = 8 (< sizeof(SYSTEM_CPU_SET_INFORMATION)).
        auto* e1 = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(raw.data() + sizeof(SYSTEM_CPU_SET_INFORMATION));
        e1->Size = 8u;
        e1->Type = CpuSetInformation;
        const auto parsed = qiv::vmm::parse_cpu_set_information_buffer(raw);
        REQUIRE(parsed.size() == 1u);
        REQUIRE(parsed[0].id == 301u);
    }
}

TEST_CASE("build_guest_cpuid_topology_specs encodes valid L1/L2/L3 cache leaf 0x04 and topology leaves 0x0B/0x1F",
          "[vmm][topology]") {
    using qiv::vmm::CpuidLeafSpec;
    using qiv::vmm::GuestCacheLevel;
    using qiv::vmm::build_guest_cpuid_topology_specs;
    using qiv::vmm::query_host_cache_levels;

    const std::vector<GuestCacheLevel> default_caches = {
        {1u, 1u, 64u,  8u,    64u, 1u}, // 32 KiB L1d
        {1u, 2u, 64u,  8u,    64u, 1u}, // 32 KiB L1i
        {2u, 3u, 64u,  8u,  1024u, 1u}, // 512 KiB L2
        {3u, 3u, 64u, 16u, 16384u, 4u}, // 16 MiB L3 shared across 4 vCPUs
    };

    const auto specs = build_guest_cpuid_topology_specs(4u, 2u, default_caches);
    auto find_leaf = [&](uint32_t fn, uint32_t idx) -> const CpuidLeafSpec* {
        for (const auto& s : specs) {
            if (s.function == fn && s.index == idx) {
                return &s;
            }
        }
        return nullptr;
    };

    // Leaf 0x04 subleaf 0 (L1d): type=1, level=1, self-init=1, sharing_ids=0.
    const auto* l1d = find_leaf(0x04u, 0u);
    REQUIRE(l1d != nullptr);
    REQUIRE_FALSE(l1d->vp_specific);
    REQUIRE((l1d->eax & 0x1Fu) == 1u);
    REQUIRE(((l1d->eax >> 5) & 0x7u) == 1u);
    REQUIRE(((l1d->eax >> 14) & 0xFFFu) == 0u);
    REQUIRE(((l1d->ebx & 0xFFFu) + 1u) == 64u);
    REQUIRE((((l1d->ebx >> 22) & 0x3FFu) + 1u) == 8u);
    REQUIRE((l1d->ecx + 1u) == 64u);

    // Leaf 0x04 subleaf 3 (L3): type=3, level=3, sharing_ids=3 (4 vCPUs - 1).
    const auto* l3 = find_leaf(0x04u, 3u);
    REQUIRE(l3 != nullptr);
    REQUIRE((l3->eax & 0x1Fu) == 3u);
    REQUIRE(((l3->eax >> 5) & 0x7u) == 3u);
    REQUIRE(((l3->eax >> 14) & 0xFFFu) == 3u);

    // Leaf 0x04 subleaf 4 terminator: eax == 0.
    const auto* l4_term = find_leaf(0x04u, 4u);
    REQUIRE(l4_term != nullptr);
    REQUIRE(l4_term->eax == 0u);

    // Leaf 0x0B & 0x1F: SMT (shift=0, count=1, type=1), Core (shift=2, count=4, type=2), Terminator (type=0).
    for (uint32_t topo_fn : {0x0Bu, 0x1Fu}) {
        const auto* smt = find_leaf(topo_fn, 0u);
        REQUIRE(smt != nullptr);
        REQUIRE(smt->vp_specific);
        REQUIRE((smt->eax & 0x1Fu) == 0u);
        REQUIRE((smt->ebx & 0xFFFFu) == 1u);
        REQUIRE(((smt->ecx >> 8) & 0xFFu) == 1u);
        REQUIRE(smt->edx == 2u);

        const auto* core = find_leaf(topo_fn, 1u);
        REQUIRE(core != nullptr);
        REQUIRE(core->vp_specific);
        REQUIRE((core->eax & 0x1Fu) == 2u);
        REQUIRE((core->ebx & 0xFFFFu) == 4u);
        REQUIRE(((core->ecx >> 8) & 0xFFu) == 2u);
        REQUIRE(core->edx == 2u);

        const auto* term = find_leaf(topo_fn, 2u);
        REQUIRE(term != nullptr);
        REQUIRE(term->vp_specific);
        REQUIRE(term->eax == 0u);
        REQUIRE(term->ebx == 0u);
        REQUIRE(((term->ecx >> 8) & 0xFFu) == 0u);
        REQUIRE(term->edx == 2u);
    }

    // Host cache query returns >= 3 valid non-empty cache levels on this PC (Intel or AMD fallback).
    const auto host_caches = query_host_cache_levels();
    REQUIRE(host_caches.size() >= 3u);
    for (const auto& c : host_caches) {
        REQUIRE(c.level >= 1u);
        REQUIRE(c.type >= 1u);
        REQUIRE(c.line_size >= 32u);
        REQUIRE(c.ways >= 1u);
        REQUIRE(c.sets >= 1u);
    }

    // Cumulative partition builder must retain partition-wide Leaf 0x04 AND every active VP's
    // distinct 0x0B/0x1F entries so WHvSetPartitionProperty(CpuidResultList2) never drops earlier VPs.
    const auto part_specs = qiv::vmm::build_partition_cpuid_topology_specs(4u, 0b1111ULL, default_caches, true);
    int l04_count = 0;
    for (const auto& s : part_specs) {
        if (s.function == 0x04u) {
            REQUIRE_FALSE(s.vp_specific);
            ++l04_count;
        }
    }
    REQUIRE(l04_count == 5); // 4 cache levels + terminator
    for (uint32_t vp = 0u; vp < 4u; ++vp) {
        for (uint32_t fn : {0x0Bu, 0x1Fu}) {
            bool found_core = false;
            for (const auto& s : part_specs) {
                if (s.vp_specific && s.vp_index == vp && s.function == fn && s.index == 1u) {
                    REQUIRE(s.edx == vp);
                    REQUIRE((s.ebx & 0xFFFFu) == 4u);
                    found_core = true;
                }
            }
            REQUIRE(found_core);
        }
    }

    // Deferred Minor #5: AMD cache leaf 0x8000001D emission for AuthenticAMD hosts.
    const auto amd_specs = qiv::vmm::build_partition_cpuid_topology_specs(
        4u, 0b1111ULL, default_caches, true, /*emit_amd_cache_leaf=*/true);
    int amd_cache_count = 0;
    for (const auto& s : amd_specs) {
        if (s.function == 0x8000001Du) {
            REQUIRE_FALSE(s.vp_specific);
            ++amd_cache_count;
        }
    }
    REQUIRE(amd_cache_count == 5); // 4 cache levels + terminator on AMD 0x8000001D

    // Deferred Minor #1: no duplicate make_partition_leaf1 definition in whpx_partition.cpp.
    {
        const std::filesystem::path p = std::filesystem::path(QIV_SOURCE_DIR) / "host/vmm/whpx_partition.cpp";
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string src = oss.str();
        size_t count = 0u;
        size_t pos = 0u;
        const std::string sig = "WHV_X64_CPUID_RESULT2 make_partition_leaf1(";
        while ((pos = src.find(sig, pos)) != std::string::npos) {
            ++count;
            pos += sig.size();
        }
        REQUIRE(count == 1u);
    }
}

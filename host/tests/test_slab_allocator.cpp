// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include "shell/telemetry.hpp"
#include "vmm/slab_allocator.hpp"
#include "vmm/whpx_partition.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <thread>

TEST_CASE("SlabAllocator reserves without commit, enforces ref-counted decommit, and releases 64 MiB commit charge", "[vmm][slab][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    const auto before_reserve = qiv::shell::query_process_memory();
    auto alloc_res = qiv::vmm::SlabAllocator::create(part, 2ULL << 30);
    INFO((alloc_res.has_value() ? std::string("OK") : alloc_res.error()));
    REQUIRE(alloc_res.has_value());
    auto alloc = std::move(*alloc_res);

    const auto after_reserve = qiv::shell::query_process_memory();
    constexpr uint64_t kReserveTolerance = 4ULL << 20;
    if (after_reserve.commit_charge_bytes > before_reserve.commit_charge_bytes) {
        REQUIRE((after_reserve.commit_charge_bytes - before_reserve.commit_charge_bytes) < kReserveTolerance);
    }
    REQUIRE(alloc.committed_slab_count() == 0);
    REQUIRE(alloc.committed_bytes() == 0);

    // Commit slabs 0 and 1 (2 x 64 MiB = 128 MiB) and verify commit charge rises >= 120 MiB.
    const auto before_commit = qiv::shell::query_process_memory();
    REQUIRE(alloc.commit_slab(0).has_value());
    REQUIRE(alloc.commit_slab(1).has_value());
    REQUIRE(alloc.committed_slab_count() == 2);
    REQUIRE(alloc.committed_bytes() == 2ULL * QIV_SLAB_SIZE);

    const auto after_commit = qiv::shell::query_process_memory();
    REQUIRE(after_commit.commit_charge_bytes > before_commit.commit_charge_bytes);
    REQUIRE((after_commit.commit_charge_bytes - before_commit.commit_charge_bytes) >= (120ULL << 20));

    // Read/write round-trip spanning the 64 MiB boundary between slab 0 and slab 1.
    std::array<std::byte, 64> pattern{};
    for (size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::byte>(0xA0u + (i & 0x3Fu));
    }
    const uint64_t boundary_gpa = QIV_SLAB_SIZE - 32ULL;
    REQUIRE(alloc.write_gpa(boundary_gpa, pattern));

    std::array<std::byte, 64> readback{};
    REQUIRE(alloc.read_gpa(boundary_gpa, readback));
    REQUIRE(readback == pattern);

    // Review Focus #3: Active SlabLease on slab 1 must refuse decommit.
    {
        auto lease = alloc.acquire_gpa_range(QIV_SLAB_SIZE + 4096ULL, 4096);
        REQUIRE(lease.has_value());
        REQUIRE(lease->data() != nullptr);
        REQUIRE(lease->size() == 4096);

        auto refused = alloc.decommit_slab(1);
        REQUIRE_FALSE(refused.has_value());
        REQUIRE(alloc.committed_slab_count() == 2);
    }

    // Dropping the lease allows WHvUnmapGpaRange + VirtualFree(MEM_DECOMMIT), dropping commit >= 60 MiB.
    const auto before_decommit = qiv::shell::query_process_memory();
    auto decommit_res = alloc.decommit_slab(1);
    INFO((decommit_res.has_value() ? std::string("OK") : decommit_res.error()));
    REQUIRE(decommit_res.has_value());
    REQUIRE(alloc.committed_slab_count() == 1);
    REQUIRE(alloc.committed_bytes() == QIV_SLAB_SIZE);

    const auto after_decommit = qiv::shell::query_process_memory();
    REQUIRE(before_decommit.commit_charge_bytes > after_decommit.commit_charge_bytes);
    REQUIRE((before_decommit.commit_charge_bytes - after_decommit.commit_charge_bytes) >= (60ULL << 20));

    // Pin + unpin committed slab 0 via WHvAdviseGpaRange, and verify decommit succeeds while pinned (Review Focus #1).
    REQUIRE(alloc.commit_slab(1).has_value());
    auto pin_res = alloc.advise_pin_committed(true);
    INFO((pin_res.has_value() ? std::string("OK") : pin_res.error()));
    REQUIRE(pin_res.has_value());
    REQUIRE(alloc.decommit_slab(1).has_value());
    REQUIRE(alloc.committed_slab_count() == 1);
    auto unpin_res = alloc.advise_pin_committed(false);
    INFO((unpin_res.has_value() ? std::string("OK") : unpin_res.error()));
    REQUIRE(unpin_res.has_value());
}

TEST_CASE("SlabAllocator rejects uint64 overflow sizes and handles contended lease vs decommit", "[vmm][slab][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    // Ceiling-division overflow must never wrap to 0 slabs.
    constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
    REQUIRE_FALSE(qiv::vmm::SlabAllocator::create(part, kMaxU64).has_value());

    auto alloc_res = qiv::vmm::SlabAllocator::create(part, 128ULL << 20);
    REQUIRE(alloc_res.has_value());
    auto alloc = std::move(*alloc_res);
    REQUIRE_FALSE(alloc.commit_initial_ram(kMaxU64).has_value());
    REQUIRE(alloc.committed_slab_count() == 0);

    // Contended multi-threaded lease vs decommit stress test.
    REQUIRE(alloc.commit_slab(0).has_value());
    REQUIRE(alloc.commit_slab(1).has_value());

    std::atomic<bool> stop_worker{false};
    std::atomic<uint64_t> leases_taken{0};
    std::thread reader([&]() {
        while (!stop_worker.load(std::memory_order_acquire)) {
            if (auto lease = alloc.acquire_gpa_range(QIV_SLAB_SIZE + 64ULL, 64)) {
                volatile uint8_t b = lease->data()[0];
                (void)b;
                leases_taken.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    for (int i = 0; i < 64; ++i) {
        if (alloc.decommit_slab(1).has_value()) {
            REQUIRE(alloc.commit_slab(1).has_value());
        }
        std::this_thread::yield();
    }

    stop_worker.store(true, std::memory_order_release);
    reader.join();

    REQUIRE(leases_taken.load() > 0);
    REQUIRE(alloc.decommit_slab(1).has_value());
    REQUIRE(alloc.committed_slab_count() == 1);
}

TEST_CASE("SlabAllocator maps slabs >= 48 above the 4 GiB MMIO hole and commits/decommits high RAM", "[vmm][slab][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    // 50 slabs = 3200 MiB: slabs 0..47 live below 3 GiB, slabs 48..49 live at >= 4 GiB.
    auto alloc_res = qiv::vmm::SlabAllocator::create(part, 50ULL * QIV_SLAB_SIZE);
    INFO((alloc_res.has_value() ? std::string("OK") : alloc_res.error()));
    REQUIRE(alloc_res.has_value());
    auto alloc = std::move(*alloc_res);

    REQUIRE(alloc.slab_count() == 50);
    REQUIRE(alloc.slab_gpa(47) == QIV_GPA_LOW_RAM_LIMIT - QIV_SLAB_SIZE);
    REQUIRE(alloc.slab_gpa(48) == QIV_GPA_HIGH_RAM_BASE);
    REQUIRE(alloc.slab_gpa(49) == QIV_GPA_HIGH_RAM_BASE + QIV_SLAB_SIZE);

    // Commit slab 48 at 0x1_0000_0000, verify read/write round-trip and MMIO hole rejection, then decommit.
    REQUIRE(alloc.commit_slab(48).has_value());
    REQUIRE(alloc.committed_slab_count() == 1);
    REQUIRE_FALSE(alloc.acquire_gpa_range(QIV_GPA_LOW_RAM_LIMIT, 64).has_value());

    const std::array<std::byte, 16> hi_pattern = {
        std::byte{0x10}, std::byte{0x21}, std::byte{0x32}, std::byte{0x43},
        std::byte{0x54}, std::byte{0x65}, std::byte{0x76}, std::byte{0x87},
        std::byte{0x98}, std::byte{0xA9}, std::byte{0xBA}, std::byte{0xCB},
        std::byte{0xDC}, std::byte{0xED}, std::byte{0xFE}, std::byte{0x0F}};
    REQUIRE(alloc.write_gpa(QIV_GPA_HIGH_RAM_BASE + 4096ULL, hi_pattern));
    std::array<std::byte, 16> hi_readback{};
    REQUIRE(alloc.read_gpa(QIV_GPA_HIGH_RAM_BASE + 4096ULL, hi_readback));
    REQUIRE(hi_readback == hi_pattern);

    REQUIRE(alloc.decommit_slab(48).has_value());
    REQUIRE(alloc.committed_slab_count() == 0);
}

TEST_CASE("SlabAllocator synchronizes advise_pin_committed with commit/decommit and tracks empty pin state", "[vmm][slab][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    auto alloc_res = qiv::vmm::SlabAllocator::create(part, 4ULL * QIV_SLAB_SIZE);
    REQUIRE(alloc_res.has_value());
    auto alloc = std::move(*alloc_res);

    // Pin/unpin on an empty allocator MUST still update slabs_pinned() deterministically.
    REQUIRE_FALSE(alloc.slabs_pinned());
    REQUIRE(alloc.advise_pin_committed(true).has_value());
    REQUIRE(alloc.slabs_pinned());
    REQUIRE(alloc.advise_pin_committed(false).has_value());
    REQUIRE_FALSE(alloc.slabs_pinned());

    // Commit slabs 0 and 1, pin, commit slab 2 while pinned, and race decommit/commit vs pin/unpin.
    REQUIRE(alloc.commit_slab(0).has_value());
    REQUIRE(alloc.commit_slab(1).has_value());
    const auto pin_res = alloc.advise_pin_committed(true);
    if (pin_res.has_value()) {
        REQUIRE(alloc.slabs_pinned());
        REQUIRE(alloc.commit_slab(2).has_value());
        REQUIRE(alloc.committed_slab_count() == 3);

        std::atomic<bool> stop_pin{false};
        std::thread pinner([&]() {
            while (!stop_pin.load(std::memory_order_acquire)) {
                (void)alloc.advise_pin_committed(false);
                (void)alloc.advise_pin_committed(true);
            }
        });
        for (int i = 0; i < 16; ++i) {
            REQUIRE(alloc.decommit_slab(2).has_value());
            REQUIRE(alloc.commit_slab(2).has_value());
        }
        stop_pin.store(true, std::memory_order_release);
        pinner.join();

        REQUIRE(alloc.advise_pin_committed(false).has_value());
        REQUIRE_FALSE(alloc.slabs_pinned());
    }
    REQUIRE(alloc.decommit_slab(2).has_value());
    REQUIRE(alloc.decommit_slab(1).has_value());
    REQUIRE(alloc.decommit_slab(0).has_value());
    REQUIRE(alloc.committed_slab_count() == 0);
}

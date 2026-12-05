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

TEST_CASE("SlabAllocator reserves without commit, enforces ref-counted decommit, and releases 64 MiB commit charge", "[vmm][slab]") {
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

    // Pin + unpin committed slab 0 via WHvAdviseGpaRange.
    auto pin_res = alloc.advise_pin_committed(true);
    INFO((pin_res.has_value() ? std::string("OK") : pin_res.error()));
    REQUIRE(pin_res.has_value());
    auto unpin_res = alloc.advise_pin_committed(false);
    INFO((unpin_res.has_value() ? std::string("OK") : unpin_res.error()));
    REQUIRE(unpin_res.has_value());
}

TEST_CASE("SlabAllocator rejects uint64 overflow sizes and handles contended lease vs decommit", "[vmm][slab]") {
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

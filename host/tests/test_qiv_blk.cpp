// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_blk_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "app/instance_manager.hpp"
#include "devices/device_set.hpp"
#include "devices/qiv_blk.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/slab_allocator.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::filesystem::path create_temp_disk_file(const char* name, size_t size_bytes) {
    const auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    std::vector<char> zeros(size_bytes, 0);
    ofs.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    ofs.close();
    return path;
}

bool wait_for_completion(
    qiv::abi::SpscRingView& rsp_ring,
    QivBlkCompletion& out,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (rsp_ring.readable_bytes() >= sizeof(QivBlkCompletion)) {
            const size_t n = rsp_ring.pop(
                std::span<std::byte>(reinterpret_cast<std::byte*>(&out), sizeof(out)));
            if (n == sizeof(out)) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

} // namespace

TEST_CASE("QivBlkDevice executes async overlapped write/flush/read, validates bounds/RO, and handles cross-slab DMA", "[devices][blk][hw]") {
    const auto disk_path = create_temp_disk_file("qiv_test_blk_rw.img", 2ULL << 20); // 2 MiB
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{disk_path};

    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    auto slabs_res = qiv::vmm::SlabAllocator::create(part, 128ULL << 20);
    REQUIRE(slabs_res.has_value());
    auto slabs = std::move(*slabs_res);
    REQUIRE(slabs.commit_initial_ram(128ULL << 20).has_value()); // Slabs 0 & 1 committed

    std::atomic<int> irq_count{0};
    qiv::vmm::VirtualIoApic ioapic([&](uint32_t, uint32_t, bool, bool) {
        irq_count.fetch_add(1, std::memory_order_relaxed);
    });
    // Unmask GSI 10 (slot 0) and GSI 11 (slot 1) so raise_device_irq fires callback.
    for (uint32_t gsi : {10u, 11u}) {
        ioapic.write_mmio(0x00, 0x10u + gsi * 2u);
        ioapic.write_mmio(0x10, 0x40u + gsi);
        ioapic.write_mmio(0x00, 0x10u + gsi * 2u + 1u);
        ioapic.write_mmio(0x10, 0u);
    }

    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto rw_res = qiv::devices::QivBlkDevice::create(qbus, slabs, {.image_path = disk_path, .read_only = false});
    INFO((rw_res.has_value() ? std::string("OK") : rw_res.error()));
    REQUIRE(rw_res.has_value());
    auto rw_dev = std::move(*rw_res);
    REQUIRE(rw_dev->capacity_sectors() == (2ULL << 20) / QIV_BLK_SECTOR_SIZE);
    REQUIRE_FALSE(rw_dev->read_only());

    auto req_ring = qiv::abi::SpscRingView::attach(
        rw_dev->ring_host_ptr() + QIV_BLK_REQ_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP);
    auto rsp_ring = qiv::abi::SpscRingView::attach(
        rw_dev->ring_host_ptr() + QIV_BLK_RSP_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP);
    REQUIRE(req_ring.has_value());
    REQUIRE(rsp_ring.has_value());

    rw_dev->start();

    auto submit = [&](const QivBlkRequest& req) {
        bool ring_db = false;
        REQUIRE(req_ring->push(
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(&req), sizeof(req)),
            ring_db));
        if (ring_db) {
            SetEvent(rw_dev->doorbell_event());
        }
    };

    // 1. Write 4 KiB pattern spanning the 64 MiB slab 0/1 boundary -> flush -> read back into GPA 0x200000.
    const uint64_t cross_slab_gpa = QIV_SLAB_SIZE - 2048ULL;
    std::vector<std::byte> pattern(4096);
    for (size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::byte>((i * 37u + 11u) & 0xFFu);
    }
    REQUIRE(slabs.write_gpa(cross_slab_gpa, pattern));

    QivBlkRequest wr{};
    wr.req_id = 101;
    wr.op = QIV_BLK_OP_WRITE;
    wr.sector = 16;
    wr.guest_gpa = cross_slab_gpa;
    wr.length = 4096;
    submit(wr);

    QivBlkCompletion cmp{};
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.req_id == 101u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);
    REQUIRE(cmp.bytes_transferred == 4096u);

    QivBlkRequest fl{};
    fl.req_id = 102;
    fl.op = QIV_BLK_OP_FLUSH;
    submit(fl);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.req_id == 102u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);

    const uint64_t read_dst_gpa = 0x200000ULL;
    QivBlkRequest rd{};
    rd.req_id = 103;
    rd.op = QIV_BLK_OP_READ;
    rd.sector = 16;
    rd.guest_gpa = read_dst_gpa;
    rd.length = 4096;
    submit(rd);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.req_id == 103u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);
    REQUIRE(cmp.bytes_transferred == 4096u);
    REQUIRE(irq_count.load() >= 3);

    std::vector<std::byte> readback(4096);
    REQUIRE(slabs.read_gpa(read_dst_gpa, readback));
    REQUIRE(readback == pattern);

    // 2. Review Focus #2: Invalid/out-of-bounds/unmapped-GPA requests must fail cleanly.
    QivBlkRequest bad_len{};
    bad_len.req_id = 201;
    bad_len.op = QIV_BLK_OP_READ;
    bad_len.sector = 0;
    bad_len.guest_gpa = read_dst_gpa;
    bad_len.length = 123; // Not multiple of 512
    submit(bad_len);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.req_id == 201u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_INVAL);

    QivBlkRequest bad_oob{};
    bad_oob.req_id = 202;
    bad_oob.op = QIV_BLK_OP_READ;
    bad_oob.sector = rw_dev->capacity_sectors();
    bad_oob.guest_gpa = read_dst_gpa;
    bad_oob.length = 512;
    submit(bad_oob);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.req_id == 202u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_INVAL);

    QivBlkRequest bad_gpa{};
    bad_gpa.req_id = 203;
    bad_gpa.op = QIV_BLK_OP_READ;
    bad_gpa.sector = 0;
    bad_gpa.guest_gpa = QIV_GPA_LOW_RAM_LIMIT; // MMIO hole
    bad_gpa.length = 512;
    submit(bad_gpa);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.req_id == 203u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_IOERR);

    // 3. Review Focus #1: Burst 512 async reads alternating sleep/wake with 0 lost wakeups.
    constexpr uint32_t kBurst = 512;
    uint32_t completed = 0;
    for (uint32_t i = 0; i < kBurst; ++i) {
        QivBlkRequest r{};
        r.req_id = 1000u + i;
        r.op = QIV_BLK_OP_READ;
        r.sector = (i % 64u) * 8u;
        r.guest_gpa = read_dst_gpa;
        r.length = 512;
        while (req_ring->writable_bytes() < sizeof(QivBlkRequest)) {
            if (rsp_ring->readable_bytes() >= sizeof(QivBlkCompletion)) {
                QivBlkCompletion c{};
                rsp_ring->pop(std::span<std::byte>(reinterpret_cast<std::byte*>(&c), sizeof(c)));
                REQUIRE(c.status == QIV_BLK_STATUS_OK);
                ++completed;
            } else {
                std::this_thread::yield();
            }
        }
        submit(r);
        if ((i & 31u) == 0u) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1)); // Let host enter host_sleeping=1
        }
    }
    while (completed < kBurst) {
        REQUIRE(wait_for_completion(*rsp_ring, cmp));
        REQUIRE(cmp.status == QIV_BLK_STATUS_OK);
        ++completed;
    }

    // 4. Clean stop within < 250 ms.
    const auto stop_t0 = std::chrono::steady_clock::now();
    rw_dev->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_t0).count();
    REQUIRE(stop_ms < 250.0);

    // 5. Read-only disk must reject QIV_BLK_OP_WRITE with QIV_BLK_STATUS_RO.
    auto ro_res = qiv::devices::QivBlkDevice::create(qbus, slabs, {.image_path = disk_path, .read_only = true});
    REQUIRE(ro_res.has_value());
    auto ro_dev = std::move(*ro_res);
    REQUIRE(ro_dev->read_only());

    auto ro_req = qiv::abi::SpscRingView::attach(
        ro_dev->ring_host_ptr() + QIV_BLK_REQ_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP);
    auto ro_rsp = qiv::abi::SpscRingView::attach(
        ro_dev->ring_host_ptr() + QIV_BLK_RSP_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP);
    REQUIRE(ro_req.has_value());
    REQUIRE(ro_rsp.has_value());

    ro_dev->start();
    QivBlkRequest ro_wr{};
    ro_wr.req_id = 301;
    ro_wr.op = QIV_BLK_OP_WRITE;
    ro_wr.sector = 0;
    ro_wr.guest_gpa = read_dst_gpa;
    ro_wr.length = 512;
    bool ro_db = false;
    REQUIRE(ro_req->push(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(&ro_wr), sizeof(ro_wr)),
        ro_db));
    if (ro_db) {
        SetEvent(ro_dev->doorbell_event());
    }
    REQUIRE(wait_for_completion(*ro_rsp, cmp));
    REQUIRE(cmp.req_id == 301u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_RO);
    ro_dev->stop();
}

TEST_CASE("QivBlkDevice reads and writes 64-bit sector offsets beyond 4 GiB on sparse disks", "[devices][blk][hw]") {
    const auto disk_path = create_temp_disk_file("qiv_test_blk_64bit.img", 1ULL << 20);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{disk_path};

    const auto grown = qiv::app::ensure_userdata_sparse_size(disk_path, 8u);
    REQUIRE(grown.has_value());
    const uint64_t expected_bytes = qiv::app::compute_userdata_logical_bytes(8u);
    REQUIRE(expected_bytes > (4ULL << 30));
    REQUIRE(grown->logical_bytes == expected_bytes);

    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    auto slabs_res = qiv::vmm::SlabAllocator::create(part, 64ULL << 20);
    REQUIRE(slabs_res.has_value());
    auto slabs = std::move(*slabs_res);
    REQUIRE(slabs.commit_initial_ram(64ULL << 20).has_value());

    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto dev_res = qiv::devices::QivBlkDevice::create(qbus, slabs, {.image_path = disk_path, .read_only = false});
    REQUIRE(dev_res.has_value());
    auto dev = std::move(*dev_res);
    REQUIRE(dev->capacity_sectors() == expected_bytes / QIV_BLK_SECTOR_SIZE);

    auto req_ring = qiv::abi::SpscRingView::attach(
        dev->ring_host_ptr() + QIV_BLK_REQ_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP);
    auto rsp_ring = qiv::abi::SpscRingView::attach(
        dev->ring_host_ptr() + QIV_BLK_RSP_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP);
    REQUIRE(req_ring.has_value());
    REQUIRE(rsp_ring.has_value());

    dev->start();
    const uint64_t sector_5gib = (5ULL << 30) / QIV_BLK_SECTOR_SIZE;
    std::vector<std::byte> pattern(4096u);
    for (size_t i = 0u; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::byte>((i * 53u + 7u) & 0xFFu);
    }
    REQUIRE(slabs.write_gpa(0x100000ULL, pattern));

    auto submit = [&](const QivBlkRequest& req) {
        bool db = false;
        REQUIRE(req_ring->push(
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(&req), sizeof(req)), db));
        if (db) {
            SetEvent(dev->doorbell_event());
        }
    };

    QivBlkRequest wr{};
    wr.req_id = 1u;
    wr.op = QIV_BLK_OP_WRITE;
    wr.sector = sector_5gib;
    wr.guest_gpa = 0x100000ULL;
    wr.length = 4096u;
    submit(wr);
    QivBlkCompletion cmp{};
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);

    QivBlkRequest rd{};
    rd.req_id = 2u;
    rd.op = QIV_BLK_OP_READ;
    rd.sector = sector_5gib;
    rd.guest_gpa = 0x200000ULL;
    rd.length = 4096u;
    submit(rd);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);

    std::vector<std::byte> readback(4096u, std::byte{0});
    REQUIRE(slabs.read_gpa(0x200000ULL, readback));
    REQUIRE(readback == pattern);
    dev->stop();
}

TEST_CASE("validate_blk_discard_range enforces RO, alignment, bounds, and 64-bit overflow guards", "[devices][blk]") {
    using qiv::devices::validate_blk_discard_range;
    uint64_t off = 0ULL;
    uint64_t end = 0ULL;

    // Read-only disks always reject discard with RO.
    REQUIRE(validate_blk_discard_range(0ULL, 4096u, 8192ULL, QIV_BLK_MAX_SEG_BYTES, true, off, end) ==
            QIV_BLK_STATUS_RO);

    // Zero, misaligned, oversized, overflow, and out-of-capacity ranges rejected with INVAL.
    REQUIRE(validate_blk_discard_range(0ULL, 0u, 8192ULL, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_INVAL);
    REQUIRE(validate_blk_discard_range(0ULL, 513u, 8192ULL, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_INVAL);
    REQUIRE(validate_blk_discard_range(0ULL, QIV_BLK_MAX_SEG_BYTES + 512u, 8192ULL, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_INVAL);
    REQUIRE(validate_blk_discard_range(UINT64_MAX, 512u, UINT64_MAX, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_INVAL);
    REQUIRE(validate_blk_discard_range((UINT64_MAX / QIV_BLK_SECTOR_SIZE) + 1ULL, 512u, UINT64_MAX, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_INVAL);
    REQUIRE(validate_blk_discard_range(8190ULL, 4096u, 8192ULL, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_INVAL);

    // Valid aligned range produces exact byte [offset, end).
    REQUIRE(validate_blk_discard_range(128ULL, 65536u, 8192ULL, QIV_BLK_MAX_SEG_BYTES, false, off, end) ==
            QIV_BLK_STATUS_OK);
    REQUIRE(off == 128ULL * QIV_BLK_SECTOR_SIZE);
    REQUIRE(end == off + 65536ULL);
}

TEST_CASE("QivBlkDevice executes barrier-ordered TRIM/DISCARD with NTFS sparse cluster deallocation and RO rejection", "[devices][blk][hw]") {
    const auto disk_path = std::filesystem::temp_directory_path() / "qiv_test_blk_trim.img";
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{disk_path};

    // Create 4 MiB image filled with non-zero bytes so NTFS allocates real clusters.
    constexpr size_t kDiskBytes = 4ULL << 20;
    {
        std::ofstream ofs(disk_path, std::ios::binary | std::ios::trunc);
        REQUIRE(ofs.is_open());
        std::vector<char> fill(kDiskBytes, static_cast<char>(0xA5));
        ofs.write(fill.data(), static_cast<std::streamsize>(fill.size()));
    }

    auto compressed_size = [&]() -> uint64_t {
        DWORD hi = 0u;
        const DWORD lo = GetCompressedFileSizeW(disk_path.c_str(), &hi);
        REQUIRE((lo != INVALID_FILE_SIZE || GetLastError() == NO_ERROR));
        return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
    };
    const uint64_t size_before = compressed_size();
    REQUIRE(size_before >= (3ULL << 20));

    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    auto slabs_res = qiv::vmm::SlabAllocator::create(part, 64ULL << 20);
    REQUIRE(slabs_res.has_value());
    auto slabs = std::move(*slabs_res);
    REQUIRE(slabs.commit_initial_ram(64ULL << 20).has_value());

    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto rw_res = qiv::devices::QivBlkDevice::create(qbus, slabs, {.image_path = disk_path, .read_only = false});
    REQUIRE(rw_res.has_value());
    auto rw_dev = std::move(*rw_res);
    REQUIRE(rw_dev->discard_enabled());

    auto req_ring = qiv::abi::SpscRingView::attach(
        rw_dev->ring_host_ptr() + QIV_BLK_REQ_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP);
    auto rsp_ring = qiv::abi::SpscRingView::attach(
        rw_dev->ring_host_ptr() + QIV_BLK_RSP_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP);
    REQUIRE(req_ring.has_value());
    REQUIRE(rsp_ring.has_value());

    rw_dev->start();

    auto submit = [&](const QivBlkRequest& req) {
        bool db = false;
        REQUIRE(req_ring->push(
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(&req), sizeof(req)), db));
        if (db) {
            SetEvent(rw_dev->doorbell_event());
        }
    };

    // Issue write to [0, 64 KiB) immediately followed by two DISCARDs covering [64 KiB, 2 MiB + 64 KiB).
    constexpr uint32_t kKeepBytes = 64u * 1024u;
    std::vector<std::byte> keep_pat(kKeepBytes);
    for (size_t i = 0; i < keep_pat.size(); ++i) {
        keep_pat[i] = static_cast<std::byte>((i * 29u + 5u) & 0xFFu);
    }
    REQUIRE(slabs.write_gpa(0x100000ULL, keep_pat));

    QivBlkRequest wr{};
    wr.req_id = 1u;
    wr.op = QIV_BLK_OP_WRITE;
    wr.sector = 0u;
    wr.guest_gpa = 0x100000ULL;
    wr.length = kKeepBytes;
    submit(wr);

    QivBlkRequest trim1{};
    trim1.req_id = 2u;
    trim1.op = QIV_BLK_OP_DISCARD;
    trim1.sector = kKeepBytes / QIV_BLK_SECTOR_SIZE;
    trim1.length = 1024u * 1024u; // [64 KiB, 1 MiB + 64 KiB)
    submit(trim1);

    QivBlkRequest trim2{};
    trim2.req_id = 3u;
    trim2.op = QIV_BLK_OP_DISCARD;
    trim2.sector = (kKeepBytes + 1024u * 1024u) / QIV_BLK_SECTOR_SIZE;
    trim2.length = 1024u * 1024u; // [1 MiB + 64 KiB, 2 MiB + 64 KiB)
    submit(trim2);

    for (uint64_t expected_id : {1ULL, 2ULL, 3ULL}) {
        QivBlkCompletion cmp{};
        REQUIRE(wait_for_completion(*rsp_ring, cmp));
        REQUIRE(cmp.req_id == expected_id);
        REQUIRE(cmp.status == QIV_BLK_STATUS_OK);
    }

    // Verify [0, 64 KiB) retains exact written bytes and [64 KiB, 128 KiB) reads back zeroes.
    QivBlkRequest rd_keep{};
    rd_keep.req_id = 4u;
    rd_keep.op = QIV_BLK_OP_READ;
    rd_keep.sector = 0u;
    rd_keep.guest_gpa = 0x200000ULL;
    rd_keep.length = kKeepBytes;
    submit(rd_keep);
    QivBlkCompletion cmp{};
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);
    std::vector<std::byte> got_keep(kKeepBytes);
    REQUIRE(slabs.read_gpa(0x200000ULL, got_keep));
    REQUIRE(got_keep == keep_pat);

    QivBlkRequest rd_zero{};
    rd_zero.req_id = 5u;
    rd_zero.op = QIV_BLK_OP_READ;
    rd_zero.sector = kKeepBytes / QIV_BLK_SECTOR_SIZE;
    rd_zero.guest_gpa = 0x300000ULL;
    rd_zero.length = kKeepBytes;
    submit(rd_zero);
    REQUIRE(wait_for_completion(*rsp_ring, cmp));
    REQUIRE(cmp.status == QIV_BLK_STATUS_OK);
    std::vector<std::byte> got_zero(kKeepBytes, std::byte{0xFF});
    REQUIRE(slabs.read_gpa(0x300000ULL, got_zero));
    REQUIRE(got_zero == std::vector<std::byte>(kKeepBytes, std::byte{0x00}));

    rw_dev->stop();

    // NTFS allocated clusters shrunk by at least 1 MiB.
    const uint64_t size_after = compressed_size();
    INFO("size_before=" << size_before << " size_after=" << size_after);
    REQUIRE(size_after + (1ULL << 20) <= size_before);

    // Read-only device does NOT advertise discard and rejects forged QIV_BLK_OP_DISCARD with RO.
    auto ro_res = qiv::devices::QivBlkDevice::create(qbus, slabs, {.image_path = disk_path, .read_only = true});
    REQUIRE(ro_res.has_value());
    auto ro_dev = std::move(*ro_res);
    REQUIRE_FALSE(ro_dev->discard_enabled());

    auto ro_req = qiv::abi::SpscRingView::attach(
        ro_dev->ring_host_ptr() + QIV_BLK_REQ_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_REQ_RING_CAP);
    auto ro_rsp = qiv::abi::SpscRingView::attach(
        ro_dev->ring_host_ptr() + QIV_BLK_RSP_RING_OFFSET,
        sizeof(QivRingHeader) + QIV_BLK_RSP_RING_CAP);
    ro_dev->start();
    QivBlkRequest forged_trim{};
    forged_trim.req_id = 99u;
    forged_trim.op = QIV_BLK_OP_DISCARD;
    forged_trim.sector = 0u;
    forged_trim.length = 4096u;
    bool db = false;
    REQUIRE(ro_req->push(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(&forged_trim), sizeof(forged_trim)), db));
    if (db) {
        SetEvent(ro_dev->doorbell_event());
    }
    REQUIRE(wait_for_completion(*ro_rsp, cmp));
    REQUIRE(cmp.req_id == 99u);
    REQUIRE(cmp.status == QIV_BLK_STATUS_RO);
    ro_dev->stop();
}

TEST_CASE("DiskHandle safely ignores null and INVALID_HANDLE_VALUE and moves cleanly", "[qiv_blk][phase7b8]") {
    using qiv::devices::DiskHandle;

    {
        DiskHandle null_h(nullptr);
        REQUIRE_FALSE(null_h.valid());
        REQUIRE(null_h.get() == nullptr);
        null_h.reset();
        REQUIRE_FALSE(null_h.valid());
        REQUIRE(null_h.get() == INVALID_HANDLE_VALUE);
    }

    {
        DiskHandle invalid_h(INVALID_HANDLE_VALUE);
        REQUIRE_FALSE(invalid_h.valid());
        REQUIRE(invalid_h.get() == INVALID_HANDLE_VALUE);
        invalid_h.reset(nullptr);
        REQUIRE_FALSE(invalid_h.valid());
        REQUIRE(invalid_h.get() == nullptr);
    }

    HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(evt != nullptr);
    {
        DiskHandle h1(evt);
        REQUIRE(h1.valid());
        REQUIRE(h1.get() == evt);

        DiskHandle h2(std::move(h1));
        REQUIRE_FALSE(h1.valid());
        REQUIRE(h1.get() == INVALID_HANDLE_VALUE);
        REQUIRE(h2.valid());
        REQUIRE(h2.get() == evt);

        DiskHandle h3;
        h3 = std::move(h2);
        REQUIRE_FALSE(h2.valid());
        REQUIRE(h3.valid());
        REQUIRE(h3.get() == evt);
    }
    // After h3 goes out of scope, evt must be closed once (so CloseHandle returns FALSE / ERROR_INVALID_HANDLE).
    SetLastError(NO_ERROR);
    REQUIRE(CloseHandle(evt) == FALSE);
    REQUIRE(GetLastError() == ERROR_INVALID_HANDLE);
}

TEST_CASE("QivBlkDevice::adopt preserves discard flag and rejects invalid handle", "[qiv_blk][phase7b8]") {
    using qiv::devices::DiskHandle;
    using qiv::devices::QivBlkDevice;

    REQUIRE_FALSE(QivBlkDevice::adopt(DiskHandle(INVALID_HANDLE_VALUE), false).has_value());
    REQUIRE_FALSE(QivBlkDevice::adopt(DiskHandle(nullptr), true).has_value());

    const auto disk_path = create_temp_disk_file("qiv_test_blk_adopt.img", 1ULL << 20);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{disk_path};

    {
        DiskHandle rw_h(CreateFileW(
            disk_path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
            nullptr));
        REQUIRE(rw_h.valid());

        auto rw_res = QivBlkDevice::adopt(std::move(rw_h), false);
        INFO((rw_res.has_value() ? std::string("OK") : rw_res.error()));
        REQUIRE(rw_res.has_value());
        REQUIRE_FALSE(rw_h.valid());
        auto rw_dev = std::move(*rw_res);
        REQUIRE(rw_dev->capacity_sectors() == (1ULL << 20) / QIV_BLK_SECTOR_SIZE);
        REQUIRE_FALSE(rw_dev->read_only());
        REQUIRE(rw_dev->discard_enabled());
    }

    {
        DiskHandle ro_h(CreateFileW(
            disk_path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
            nullptr));
        REQUIRE(ro_h.valid());

        auto ro_res = QivBlkDevice::adopt(std::move(ro_h), true);
        INFO((ro_res.has_value() ? std::string("OK") : ro_res.error()));
        REQUIRE(ro_res.has_value());
        auto ro_dev = std::move(*ro_res);
        REQUIRE(ro_dev->capacity_sectors() == (1ULL << 20) / QIV_BLK_SECTOR_SIZE);
        REQUIRE(ro_dev->read_only());
        REQUIRE_FALSE(ro_dev->discard_enabled());
    }
}

TEST_CASE("QivBlkDevice::adopt attaches to QivBus and rejects double attach", "[qiv_blk][hw][phase7b8]") {
    using qiv::devices::DiskHandle;
    using qiv::devices::QivBlkDevice;

    const auto disk_path = create_temp_disk_file("qiv_test_blk_adopt_attach.img", 1ULL << 20);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{disk_path};

    DiskHandle rw_h(CreateFileW(
        disk_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
        nullptr));
    REQUIRE(rw_h.valid());

    auto rw_res = QivBlkDevice::adopt(std::move(rw_h), false);
    INFO((rw_res.has_value() ? std::string("OK") : rw_res.error()));
    REQUIRE(rw_res.has_value());
    auto rw_dev = std::move(*rw_res);
    REQUIRE(rw_dev->discard_enabled());

    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);
    auto slabs_res = qiv::vmm::SlabAllocator::create(part, 64ULL << 20);
    REQUIRE(slabs_res.has_value());
    auto slabs = std::move(*slabs_res);
    REQUIRE(slabs.commit_initial_ram(64ULL << 20).has_value());
    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    REQUIRE(rw_dev->attach(qbus, slabs).has_value());
    REQUIRE_FALSE(rw_dev->attach(qbus, slabs).has_value());
}

TEST_CASE("DeviceSet::attach_verified rejects mixed or null disks and attaches verified disks", "[qiv_blk][hw][phase7b8]") {
    using qiv::devices::DeviceSet;
    using qiv::devices::DeviceSetConfig;
    using qiv::devices::DiskHandle;
    using qiv::devices::QivBlkDevice;

    const auto disk_path = create_temp_disk_file("qiv_test_attach_verified.img", 1ULL << 20);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{disk_path};

    qiv::vmm::RawGuestConfig raw_cfg{};
    raw_cfg.vcpu_count = 1;
    raw_cfg.initial_ram_bytes = 64ULL << 20;
    raw_cfg.max_ram_bytes = 64ULL << 20;
    auto vm_res = qiv::vmm::Vm::create_raw_64bit(raw_cfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    // Non-empty cfg.blk_disks must fail closed when calling attach_verified.
    DeviceSetConfig mixed_cfg{};
    mixed_cfg.blk_disks.push_back({.image_path = disk_path, .read_only = true});
    REQUIRE_FALSE(DeviceSet::attach_verified(*vm, mixed_cfg, {}).has_value());

    // Null element in verified_disks must fail closed before attaching anything.
    std::vector<std::unique_ptr<QivBlkDevice>> null_disks;
    null_disks.push_back(nullptr);
    REQUIRE_FALSE(DeviceSet::attach_verified(*vm, DeviceSetConfig{}, std::move(null_disks)).has_value());

    // Happy path: adopt verified read-only handle and attach via DeviceSet::attach_verified.
    DiskHandle dh(CreateFileW(
        disk_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
        nullptr));
    REQUIRE(dh.valid());
    auto blk_res = QivBlkDevice::adopt(std::move(dh), true);
    REQUIRE(blk_res.has_value());

    std::vector<std::unique_ptr<QivBlkDevice>> verified;
    verified.push_back(std::move(*blk_res));
    auto ds_res = DeviceSet::attach_verified(*vm, DeviceSetConfig{}, std::move(verified));
    INFO((ds_res.has_value() ? std::string("OK") : ds_res.error()));
    REQUIRE(ds_res.has_value());
    REQUIRE((*ds_res)->blk_count() == 1u);
}

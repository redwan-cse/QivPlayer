#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_balloon_abi.h>
#include <qiv/abi/qiv_ring.h>
#include "devices/device_set.hpp"
#include "devices/qiv_balloon.hpp"
#include "shell/telemetry.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/slab_allocator.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

TEST_CASE("QivBalloonDevice respects min_committed_slabs floor and rolls back on active SlabLease", "[balloon][hw]") {
    qiv::vmm::PartitionConfig pcfg{};
    pcfg.vcpu_count = 1;
    auto part_res = qiv::vmm::WhpxPartition::create(pcfg);
    REQUIRE(part_res.has_value());
    auto ioapic = std::make_unique<qiv::vmm::VirtualIoApic>(*part_res);
    auto bus_res = qiv::vmm::QivBus::create(*part_res, ioapic.get());
    REQUIRE(bus_res.has_value());
    auto slabs_res = qiv::vmm::SlabAllocator::create(*part_res, 384ULL << 20); // 6 x 64 MiB slabs
    REQUIRE(slabs_res.has_value());
    REQUIRE(slabs_res->commit_initial_ram(384ULL << 20).has_value());

    qiv::devices::QivBalloonConfig bcfg{};
    bcfg.min_committed_slabs = 4u; // Protect slabs 0..3 (256 MiB floor)
    auto dev_res = qiv::devices::QivBalloonDevice::create(*bus_res, *slabs_res, bcfg);
    REQUIRE(dev_res.has_value());
    auto dev = std::move(*dev_res);
    dev->start();

    // Attach to the shared rings as a simulated guest kernel balloon driver.
    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_BALLOON_RING_CAPACITY;
    auto h2g = *qiv::abi::SpscRingView::attach(dev->ring_host_ptr() + QIV_BALLOON_H2G_OFFSET, kRingBytes);
    auto g2h = *qiv::abi::SpscRingView::attach(dev->ring_host_ptr() + QIV_BALLOON_G2H_OFFSET, kRingBytes);
    auto* ctrl = reinterpret_cast<QivBalloonControlPage*>(dev->aux_host_ptr());
    std::atomic_ref<uint32_t>(ctrl->guest_ready).store(1u, std::memory_order_release);

    std::atomic<bool> guest_stop{false};
    std::atomic<uint32_t> inflates_seen{0};
    std::thread mock_guest([&]() {
        while (!guest_stop.load(std::memory_order_acquire)) {
            QivBalloonReq req{};
            if (h2g.pop(std::as_writable_bytes(std::span<QivBalloonReq>(&req, 1u))) == sizeof(req)) {
                QivBalloonRsp rsp{};
                rsp.req_id = req.req_id;
                rsp.slab_index = req.slab_index;
                if (req.opcode == QIV_BALLOON_OP_DEFLATE_SLAB) {
                    rsp.status = (req.slab_index == 0u) ? QIV_BALLOON_STATUS_BUSY : QIV_BALLOON_STATUS_OK;
                } else if (req.opcode == QIV_BALLOON_OP_INFLATE_SLAB) {
                    inflates_seen.fetch_add(1u, std::memory_order_relaxed);
                    rsp.status = QIV_BALLOON_STATUS_OK;
                } else {
                    rsp.status = QIV_BALLOON_STATUS_OK;
                    rsp.guest_mem_free_kb = 128000u;
                    rsp.guest_mem_avail_kb = 256000u;
                }
                bool ring = false;
                (void)g2h.push(std::as_bytes(std::span<const QivBalloonRsp>(&rsp, 1u)), ring);
                bus_res->signal_doorbell_mmio(dev->doorbell_offset());
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    });

    // Review Focus #1: Slab 0 (unmovable kernel slab) must ALWAYS be refused.
    auto slab0_res = dev->request_deflate_slab(0u, 1000u);
    REQUIRE_FALSE(slab0_res.has_value());
    REQUIRE(slabs_res->is_slab_committed(0u));

    // Review Focus #1: Active SlabLease on slab 5 (simulating in-flight qiv_blk DMA) MUST refuse
    // decommit and automatically issue INFLATE_SLAB rollback to the guest!
    {
        auto lease = slabs_res->acquire_gpa_range(slabs_res->slab_gpa(5u), 4096u);
        REQUIRE(lease.has_value());
        auto busy_res = dev->request_deflate_slab(5u, 1000u);
        REQUIRE_FALSE(busy_res.has_value());
        REQUIRE(slabs_res->is_slab_committed(5u));
        REQUIRE(inflates_seen.load(std::memory_order_relaxed) >= 1u);
    }

    // Once SlabLease is dropped, reclaiming up to 4 slabs must stop at min_committed_slabs (4),
    // reclaiming only slabs 5 and 4 (2 slabs total = 128 MiB).
    auto reclaimed = dev->request_reclaim_slabs(4u, 2000u);
    REQUIRE(reclaimed.has_value());
    REQUIRE(*reclaimed == 2u);
    REQUIRE(slabs_res->committed_slab_count() == 4u);
    REQUIRE(dev->ballooned_slab_count() == 2u);

    // Direct request_deflate_slab() MUST ALSO enforce min_committed_slabs floor!
    auto floor_res = dev->request_deflate_slab(3u, 1000u);
    REQUIRE_FALSE(floor_res.has_value());
    REQUIRE(slabs_res->committed_slab_count() == 4u);

    // Re-inflating slab 4 restores committed count to 5.
    REQUIRE(dev->request_inflate_slab(4u, 1000u).has_value());
    REQUIRE(slabs_res->committed_slab_count() == 5u);
    REQUIRE(dev->ballooned_slab_count() == 1u);

    guest_stop.store(true, std::memory_order_release);
    mock_guest.join();
    dev->stop();

    // Stopped device MUST propagate fatal error immediately instead of silently returning 0.
    auto stopped_res = dev->request_reclaim_slabs(1u, 1000u);
    REQUIRE_FALSE(stopped_res.has_value());
}

TEST_CASE("Live Linux 6.1 qiv_balloon deflates 64 MiB ZONE_MOVABLE slabs, drops host PrivateUsage, and re-inflates cleanly", "[balloon][hw]") {
    const std::filesystem::path root(QIV_SOURCE_DIR);
    const auto bzimage = root / "build" / "guest" / "bzImage";
    const auto initramfs = root / "build" / "guest" / "initramfs.cpio.gz";
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = bzimage;
    vcfg.initramfs_path = initramfs;
    // kernelcore=256M keeps slabs 0..3 as ZONE_NORMAL/kernel and puts slabs 4..7 in ZONE_MOVABLE.
    vcfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet kernelcore=256M";
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 512ULL << 20; // 8 x 64 MiB slabs
    vcfg.max_ram_bytes = 512ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = 4u;
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    REQUIRE(devices->balloon_device() != nullptr);

    devices->start();
    vm->start();

    auto wait_for_serial = [&](const std::string& needle, int timeout_ms) -> bool {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < dl) {
            {
                std::lock_guard lock(serial_mu);
                if (serial_log.find(needle) != std::string::npos) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };

    auto send_cmd = [&](const std::string& cmd) {
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(cmd.data()), cmd.size()));
    };

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 5000));

    // Verify guest qiv_balloon driver probed and answers QUERY_STATS.
    auto stats_before = devices->balloon_device()->query_guest_stats(3000u);
    INFO((stats_before.has_value() ? std::string("OK") : stats_before.error()));
    REQUIRE(stats_before.has_value());
    REQUIRE(stats_before->guest_mem_avail_kb > 64000u);

    // Fault & dirty 192 MiB of guest movable pages via tmpfs so Windows backs those slabs in PrivateUsage,
    // then remove the file so the guest pages become reclaimable movable free pages.
    send_cmd("dd if=/dev/zero of=/tmp/balloon_fill bs=1M count=192 2>/dev/null; sync; rm -f /tmp/balloon_fill; printf 'FILL_%s\\n' DONE\n");
    REQUIRE(wait_for_serial("FILL_DONE", 8000));

    // Review Focus #1: Slab 0 (kernel slab) must be rejected cleanly with zero guest panic.
    REQUIRE_FALSE(devices->balloon_device()->request_deflate_slab(0u, 2000u).has_value());

    const uint64_t commit_before = vm->slabs().committed_bytes();
    const uint64_t priv_before = qiv::shell::query_process_memory().commit_charge_bytes;

    auto reclaimed = devices->balloon_device()->request_reclaim_slabs(2u, 5000u);
    INFO((reclaimed.has_value() ? std::to_string(*reclaimed) : reclaimed.error()));
    REQUIRE(reclaimed.has_value());
    REQUIRE(*reclaimed >= 1u);

    const uint64_t commit_after = vm->slabs().committed_bytes();
    const uint64_t priv_after = qiv::shell::query_process_memory().commit_charge_bytes;
    const uint64_t expected_drop = static_cast<uint64_t>(*reclaimed) * QIV_SLAB_SIZE;
    INFO("reclaimed=" << *reclaimed
         << " commit_before=" << commit_before << " commit_after=" << commit_after
         << " priv_before=" << priv_before << " priv_after=" << priv_after);
    REQUIRE(commit_before - commit_after == expected_drop);
    // Pitfall #3: Windows PrivateUsage commit charge must actually drop by >= 60 MiB per reclaimed 64 MiB slab.
    REQUIRE(priv_before > priv_after);
    REQUIRE(priv_before - priv_after >= static_cast<uint64_t>(*reclaimed) * (60ULL << 20));

    // Re-inflate all ballooned slabs and prove guest can allocate & touch 128 MiB again without fault!
    auto inflated = devices->balloon_device()->request_inflate_all(5000u);
    REQUIRE(inflated.has_value());
    REQUIRE(*inflated == *reclaimed);
    REQUIRE(devices->balloon_device()->ballooned_slab_count() == 0u);
    REQUIRE(vm->slabs().committed_bytes() == commit_before);

    send_cmd("dd if=/dev/zero of=/tmp/balloon_post bs=1M count=128 2>/dev/null; rm -f /tmp/balloon_post; printf 'POST_INFLATE_%s\\n' OK\n");
    REQUIRE(wait_for_serial("POST_INFLATE_OK", 8000));

    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_t0).count();
    const auto exit_stats = vm->aggregate_exit_stats();

    devices.reset();
    vm.reset();

    REQUIRE(exit_stats.halt_exits == 0u);
    REQUIRE(stop_ms < 500.0);
}

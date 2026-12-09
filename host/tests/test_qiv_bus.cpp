#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include "devices/device_set.hpp"
#include "vmm/io_bus.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

TEST_CASE("QivBus allocates non-overlapping shmem rings, unique legacy GSIs, doorbells, and serves MMIO discovery", "[vmm][qiv_bus][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    qiv::vmm::VirtualIoApic ioapic(part);
    auto bus_res = qiv::vmm::QivBus::create(part, &ioapic);
    INFO((bus_res.has_value() ? std::string("OK") : bus_res.error()));
    REQUIRE(bus_res.has_value());
    auto qbus = std::move(*bus_res);

    auto d0 = qbus.register_device(QIV_DEV_BLK, 0xA000, 0x1000, 0x1u);
    INFO((d0.has_value() ? std::string("OK") : d0.error()));
    REQUIRE(d0.has_value());
    REQUIRE(d0->slot == 0u);
    REQUIRE(d0->gsi == 10u);
    REQUIRE(d0->doorbell_offset == 0u);
    REQUIRE(d0->doorbell_event != nullptr);
    REQUIRE(d0->ring_gpa == QIV_GPA_RINGS_BASE);
    REQUIRE(d0->aux_gpa == QIV_GPA_RINGS_BASE + 0xA000ULL);
    REQUIRE(d0->ring_host_ptr != nullptr);
    REQUIRE(d0->aux_host_ptr != nullptr);

    auto d1 = qbus.register_device(QIV_DEV_BLK, 0xA000, 0x1000, 0x0u);
    REQUIRE(d1.has_value());
    REQUIRE(d1->slot == 1u);
    REQUIRE(d1->gsi == 11u);
    REQUIRE(d1->doorbell_offset == QIV_DOORBELL_STRIDE);
    REQUIRE(d1->ring_gpa >= d0->aux_gpa + d0->aux_size);

    auto d2 = qbus.register_device(QIV_DEV_ADB, 0x202000, 0x1000, 0x0u);
    INFO((d2.has_value() ? std::string("OK") : d2.error()));
    REQUIRE(d2.has_value());
    REQUIRE(d2->slot == 2u);
    REQUIRE(d2->gsi == 12u);
    REQUIRE(d2->ring_gpa >= d1->aux_gpa + d1->aux_size);
    REQUIRE(d2->aux_gpa + d2->aux_size <= qiv::vmm::QivBus::kRingsLimitGpa);

    // Verify IoBus MMIO reads at QIV_GPA_BUS_MMIO expose exact QivBusHeader and QivBusDeviceDesc entries.
    auto iobus_res = qiv::vmm::IoBus::create(part, nullptr, &ioapic, &qbus);
    REQUIRE(iobus_res.has_value());
    auto iobus = std::move(*iobus_res);

    auto read_mmio_u32 = [&](uint64_t gpa) -> uint32_t {
        std::array<uint8_t, 8> buf{};
        iobus.dispatch_mmio(gpa, false, 4, buf);
        uint32_t v = 0;
        std::memcpy(&v, buf.data(), sizeof(v));
        return v;
    };

    REQUIRE(read_mmio_u32(QIV_GPA_BUS_MMIO + offsetof(QivBusHeader, magic)) == QIV_BUS_MAGIC);
    REQUIRE(read_mmio_u32(QIV_GPA_BUS_MMIO + offsetof(QivBusHeader, version)) == QIV_BUS_VERSION);
    REQUIRE(read_mmio_u32(QIV_GPA_BUS_MMIO + offsetof(QivBusHeader, num_devices)) == 3u);

    const uint64_t desc2_gpa = QIV_GPA_BUS_MMIO + sizeof(QivBusHeader) + 2u * sizeof(QivBusDeviceDesc);
    REQUIRE(read_mmio_u32(desc2_gpa + offsetof(QivBusDeviceDesc, device_id)) == static_cast<uint32_t>(QIV_DEV_ADB));
    REQUIRE(read_mmio_u32(desc2_gpa + offsetof(QivBusDeviceDesc, gsi)) == 12u);
    REQUIRE(read_mmio_u32(desc2_gpa + offsetof(QivBusDeviceDesc, flags)) == QIV_DEV_FLAG_PRESENT);

    // Verify guest can write QIV_DEV_FLAG_READY into descriptor flags via MMIO.
    std::array<uint8_t, 8> ready_buf{};
    const uint32_t ready_val = QIV_DEV_FLAG_PRESENT | QIV_DEV_FLAG_READY;
    std::memcpy(ready_buf.data(), &ready_val, sizeof(ready_val));
    iobus.dispatch_mmio(desc2_gpa + offsetof(QivBusDeviceDesc, flags), true, 4, ready_buf);
    REQUIRE(read_mmio_u32(desc2_gpa + offsetof(QivBusDeviceDesc, flags)) == ready_val);

    // Exhausting the rings aperture must fail cleanly without corrupting prior registrations.
    auto too_big = qbus.register_device(
        QIV_DEV_NET,
        qiv::vmm::QivBus::kRingsLimitGpa - QIV_GPA_RINGS_BASE,
        0x1000,
        0);
    REQUIRE_FALSE(too_big.has_value());
    REQUIRE(read_mmio_u32(QIV_GPA_BUS_MMIO + offsetof(QivBusHeader, num_devices)) == 3u);
}

TEST_CASE("VirtualIoApic caches persistent WHvCreateTrigger for unmasked physical edge GSIs", "[vmm][qiv_bus][hw]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    qiv::vmm::VirtualIoApic ioapic(part);
    REQUIRE_FALSE(ioapic.has_cached_trigger(10));

    // Program GSI 10 (unmasked, edge, physical, vector 0x42, APIC ID 0).
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u);
    ioapic.write_mmio(0x10, 0x00000042u);
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u + 1u);
    ioapic.write_mmio(0x10, 0x00000000u);

    ioapic.raise_gsi(10);
    REQUIRE(ioapic.has_cached_trigger(10));

    // Reprogramming vector updates the cached trigger cleanly.
    ioapic.write_mmio(0x00, 0x10u + 10u * 2u);
    ioapic.write_mmio(0x10, 0x00000043u);
    ioapic.raise_gsi(10);
    REQUIRE(ioapic.has_cached_trigger(10));
}

TEST_CASE("Guest MMIO write to QIV_GPA_DOORBELL_BASE signals doorbell event cleanly via IoBus without SynIC ports", "[vmm][qiv_bus][hw]") {
    // 64-bit guest code loaded at 0x100000:
    //   mov eax, 0xFE001000        ; B8 00 10 00 FE
    //   mov edx, 1                 ; BA 01 00 00 00
    //   mov dword ptr [rax], edx   ; 89 10  (exact opcode emitted by Linux writel)
    //   cli                        ; FA
    //   hlt                        ; F4
    //   jmp short -3               ; EB FD
    const std::array<std::byte, 16> code = {
        std::byte{0xB8}, std::byte{0x00}, std::byte{0x10}, std::byte{0x00}, std::byte{0xFE},
        std::byte{0xBA}, std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x89}, std::byte{0x10},
        std::byte{0xFA},
        std::byte{0xF4},
        std::byte{0xEB}, std::byte{0xFD},
    };

    qiv::vmm::RawGuestConfig cfg{};
    cfg.vcpu_count = 1;
    cfg.initial_ram_bytes = 64ULL << 20;
    cfg.max_ram_bytes = 64ULL << 20;
    cfg.load_gpa = 0x100000ULL;
    cfg.entry_rip = 0x100000ULL;
    cfg.code.assign(code.begin(), code.end());

    auto vm_res = qiv::vmm::Vm::create_raw_64bit(cfg);
    INFO((vm_res.has_value() ? std::string("OK") : vm_res.error()));
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    auto dev_res = vm->qiv_bus().register_device(QIV_DEV_BLK, 0x2000, 0x1000, 0);
    INFO((dev_res.has_value() ? std::string("OK") : dev_res.error()));
    REQUIRE(dev_res.has_value());
    REQUIRE(dev_res->doorbell_offset == 0u);

    vm->start();
    const DWORD wait_rc = WaitForSingleObject(dev_res->doorbell_event, 1500);
    vm->request_stop();
    vm->join();

    const auto stats = vm->aggregate_exit_stats();
    INFO("wait_rc=" << wait_rc << " mmio_exits=" << stats.mmio_exits << " unhandled=" << stats.unhandled_exits);
    REQUIRE(wait_rc == WAIT_OBJECT_0);
    REQUIRE(stats.mmio_exits == 1);
    REQUIRE(stats.unhandled_exits == 0);
}

TEST_CASE("DeviceSet attaches block and loopback ADB devices to Vm and tears down cleanly", "[devices][qiv_bus][hw]") {
    const auto img_path = std::filesystem::temp_directory_path() / "qiv_deviceset_test.img";
    {
        std::ofstream ofs(img_path, std::ios::binary | std::ios::trunc);
        std::vector<char> zeros(65536, 0);
        ofs.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
    } cleanup{img_path};

    const std::array<std::byte, 4> halt_loop = {
        std::byte{0xFA}, std::byte{0xF4}, std::byte{0xEB}, std::byte{0xFD}};
    qiv::vmm::RawGuestConfig cfg{};
    cfg.vcpu_count = 1;
    cfg.initial_ram_bytes = 64ULL << 20;
    cfg.max_ram_bytes = 64ULL << 20;
    cfg.load_gpa = 0x100000ULL;
    cfg.entry_rip = 0x100000ULL;
    cfg.code.assign(halt_loop.begin(), halt_loop.end());

    auto vm_res = qiv::vmm::Vm::create_raw_64bit(cfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks.push_back({.image_path = img_path, .read_only = true});
    dcfg.enable_adb = true;
    dcfg.adb_port = 0; // Ephemeral loopback port

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    INFO((ds_res.has_value() ? std::string("OK") : ds_res.error()));
    REQUIRE(ds_res.has_value());
    auto ds = std::move(*ds_res);

    REQUIRE(vm->qiv_bus().device_count() == 2u);
    REQUIRE(ds->adb_bound_port() != 0u);
    REQUIRE(ds->blk_count() == 1u);

    ds->start();
    vm->start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    const auto t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    ds->stop();
    ds.reset();
    const double teardown_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(teardown_ms < 250.0);
}

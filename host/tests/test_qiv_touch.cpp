// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_ring.h>
#include <qiv/abi/qiv_touch_abi.h>
#include "devices/device_set.hpp"
#include "devices/qiv_touch.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

uint64_t filetime_to_u64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

double measure_process_cpu_percent(std::chrono::milliseconds window) {
    FILETIME c0{}, e0{}, k0{}, u0{};
    FILETIME c1{}, e1{}, k1{}, u1{};
    const HANDLE self = GetCurrentProcess();
    (void)GetProcessTimes(self, &c0, &e0, &k0, &u0);
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(window);
    const auto t1 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(self, &c1, &e1, &k1, &u1);
    const uint64_t proc_100ns = (filetime_to_u64(k1) - filetime_to_u64(k0)) +
                                (filetime_to_u64(u1) - filetime_to_u64(u0));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double cpus = static_cast<double>(si.dwNumberOfProcessors > 0 ? si.dwNumberOfProcessors : 1u);
    return (wall_100ns > 0.0) ? (100.0 * static_cast<double>(proc_100ns) / (wall_100ns * cpus)) : 0.0;
}

} // namespace

TEST_CASE("QivTouch ABI sanitization clamps coordinates and validates key/scroll events", "[input][touch]") {
    std::array<QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots{};
    for (auto& s : slots) {
        s.tracking_id = -1;
    }
    slots[0].tracking_id = 42;
    slots[0].x = 40000u; // Exceeds QIV_TOUCH_ABS_MAX (32767) -> must clamp!
    slots[0].y = 32767u;
    slots[0].pressure = 500u; // Exceeds 255 -> must clamp!
    slots[0].touch_major = 20u;

    const QivInputEvent ev = qiv::devices::build_sanitized_touch_event(0xFFFFu, slots, 12345ULL);
    REQUIRE(ev.kind == QIV_INPUT_KIND_TOUCH_FRAME);
    REQUIRE(ev.slot_mask == ((1u << QIV_TOUCH_MAX_SLOTS) - 1u));
    REQUIRE(ev.timestamp_us == 12345ULL);
    REQUIRE(ev.slots[0].tracking_id == 42);
    REQUIRE(ev.slots[0].x == QIV_TOUCH_ABS_MAX);
    REQUIRE(ev.slots[0].y == QIV_TOUCH_ABS_MAX);
    REQUIRE(ev.slots[0].pressure == 255u);
    REQUIRE(ev.slots[1].tracking_id == -1);
}

TEST_CASE("QivTouchDevice pushes sanitized MT/key/scroll frames and handles ring-full non-blockingly", "[input][touch][hw]") {
    qiv::vmm::PartitionConfig pcfg{};
    pcfg.vcpu_count = 1;
    auto part_res = qiv::vmm::WhpxPartition::create(pcfg);
    REQUIRE(part_res.has_value());
    auto ioapic = std::make_unique<qiv::vmm::VirtualIoApic>(*part_res);
    auto bus_res = qiv::vmm::QivBus::create(*part_res, ioapic.get());
    REQUIRE(bus_res.has_value());

    auto dev_res = qiv::devices::QivTouchDevice::create(*bus_res);
    REQUIRE(dev_res.has_value());
    auto dev = std::move(*dev_res);
    dev->start();

    constexpr size_t kRingBytes = sizeof(QivRingHeader) + QIV_TOUCH_RING_CAPACITY;
    auto h2g_res = qiv::abi::SpscRingView::attach(dev->ring_host_ptr() + QIV_TOUCH_H2G_OFFSET, kRingBytes);
    REQUIRE(h2g_res.has_value());
    auto h2g = *h2g_res;

    auto* ctrl = reinterpret_cast<QivTouchControlPage*>(dev->aux_host_ptr());
    REQUIRE(ctrl->magic == QIV_TOUCH_MAGIC);
    REQUIRE(ctrl->version == QIV_TOUCH_VERSION);
    REQUIRE(ctrl->max_slots == QIV_TOUCH_MAX_SLOTS);
    REQUIRE(ctrl->abs_max == QIV_TOUCH_ABS_MAX);
    REQUIRE(ctrl->host_ready == 1u);

    std::array<QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots{};
    for (auto& s : slots) {
        s.tracking_id = -1;
    }
    slots[0].tracking_id = 7;
    slots[0].x = 50000u;
    slots[0].y = 16384u;
    slots[0].pressure = 200u;

    REQUIRE(dev->push_touch_frame(1u, slots, 100ULL));
    REQUIRE(dev->push_key_event(28u /*KEY_ENTER*/, 1, 200ULL));
    REQUIRE(dev->push_scroll_event(0, -1, 300ULL));
    REQUIRE(dev->events_pushed() == 3u);
    REQUIRE(dev->events_dropped() == 0u);

    QivInputEvent e0{}, e1{}, e2{};
    REQUIRE(h2g.pop(std::as_writable_bytes(std::span<QivInputEvent>(&e0, 1u))) == sizeof(e0));
    REQUIRE(h2g.pop(std::as_writable_bytes(std::span<QivInputEvent>(&e1, 1u))) == sizeof(e1));
    REQUIRE(h2g.pop(std::as_writable_bytes(std::span<QivInputEvent>(&e2, 1u))) == sizeof(e2));
    REQUIRE(e0.kind == QIV_INPUT_KIND_TOUCH_FRAME);
    REQUIRE(e0.slots[0].tracking_id == 7);
    REQUIRE(e0.slots[0].x == QIV_TOUCH_ABS_MAX);
    REQUIRE(e0.slots[0].y == 16384u);
    REQUIRE(e1.kind == QIV_INPUT_KIND_KEY);
    REQUIRE(e1.key_code == 28u);
    REQUIRE(e1.key_value == 1);
    REQUIRE(e2.kind == QIV_INPUT_KIND_SCROLL);
    REQUIRE(e2.scroll_y == -1);

    // Fill ring completely without guest draining: must drop cleanly (non-blocking) and count drops.
    bool saw_drop = false;
    for (uint32_t i = 0; i < 300u; ++i) {
        if (!dev->push_key_event(30u, 1, 1000ULL + i)) {
            saw_drop = true;
            break;
        }
    }
    REQUIRE(saw_drop);
    REQUIRE(dev->events_dropped() >= 1u);

    dev->stop();
    REQUIRE_FALSE(dev->push_key_event(30u, 0, 2000ULL));
}

TEST_CASE("Live Linux 6.1 qiv_touch delivers multi-touch ABS_MT and keyboard EV_KEY events at <1% idle CPU", "[input][touch][hw]") {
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
    vcfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 256ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.enable_touch = true;
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    REQUIRE(devices->touch_device() != nullptr);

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
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        return false;
    };

    auto send_cmd = [&](const std::string& cmd) {
        const std::string line = cmd + "\n";
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(line.data()), line.size()));
    };

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 5000));
    REQUIRE(devices->touch_device()->is_guest_ready());

    // Confirm both evdev devices registered cleanly under /sys/class/input.
    // Use printf format placeholders so serial command echo never triggers false early matches.
    send_cmd("printf 'IN_%s=%s\\n' NAMES \"$(cat /sys/class/input/event*/device/name | tr '\\n' ',')\"");
    REQUIRE(wait_for_serial("IN_NAMES=", 3000));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard lock(serial_mu);
        INFO("serial_log=" << serial_log);
        REQUIRE(serial_log.find("qiv_touch") != std::string::npos);
        REQUIRE(serial_log.find("qiv_kbd") != std::string::npos);
    }

    // Read raw input_event structs from both event0 (touch) and event1 (kbd) in background.
    send_cmd("(dd if=/dev/input/event0 bs=24 count=6 2>/dev/null | wc -c > /tmp/tbytes; printf 'EVT_%s\\n' TOUCH_OK) &");
    send_cmd("(dd if=/dev/input/event1 bs=24 count=2 2>/dev/null | wc -c > /tmp/kbytes; printf 'EVT_%s\\n' KBD_OK) &");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Push 2-finger MT frame (Slot 0 + Slot 1 down), then release both, plus KEY_ENTER press/release.
    std::array<QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots{};
    for (auto& s : slots) {
        s.tracking_id = -1;
    }
    slots[0] = QivTouchSlot{10, 8192u, 16384u, 128u, 10u, 0u};
    slots[1] = QivTouchSlot{11, 24576u, 16384u, 128u, 10u, 0u};
    REQUIRE(devices->touch_device()->push_touch_frame(0x3u, slots, 1000ULL));
    slots[0].tracking_id = -1;
    slots[1].tracking_id = -1;
    REQUIRE(devices->touch_device()->push_touch_frame(0x3u, slots, 2000ULL));
    REQUIRE(devices->touch_device()->push_key_event(28u /*KEY_ENTER*/, 1, 3000ULL));
    REQUIRE(devices->touch_device()->push_key_event(28u /*KEY_ENTER*/, 0, 4000ULL));

    REQUIRE(wait_for_serial("EVT_TOUCH_OK", 4000));
    REQUIRE(wait_for_serial("EVT_KBD_OK", 4000));
    send_cmd("printf 'EVT_%s=%s:%s\\n' BYTES \"$(cat /tmp/tbytes)\" \"$(cat /tmp/kbytes)\"");
    REQUIRE(wait_for_serial("EVT_BYTES=144:48", 3000));

    // Verify guest_events_processed advanced and idle host CPU stays <1.0% with 0 HLT exits.
    REQUIRE(devices->touch_device()->guest_events_processed() >= 4u);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double idle_cpu_pct = measure_process_cpu_percent(std::chrono::milliseconds(1000));
    INFO("qiv_touch idle_cpu_pct=" << idle_cpu_pct);
    REQUIRE(idle_cpu_pct < 1.0);

    vm->request_stop();
    vm->join();
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    devices->stop();
}

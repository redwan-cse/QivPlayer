#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>

TEST_CASE("query_whpx_capabilities detects WHPX hypervisor and TSC frequency", "[vmm][whpx][hw]") {
    const auto caps = qiv::vmm::query_whpx_capabilities();
    REQUIRE(caps.has_value());
    REQUIRE(caps->hypervisor_present);
    REQUIRE(caps->tsc_frequency_hz > 0);
}

TEST_CASE("WhpxPartition creates x2APIC partition with interrupt triggers and doorbells", "[vmm][whpx][hw]") {
    qiv::vmm::PartitionConfig cfg{};
    cfg.vcpu_count = 2;

    auto part_res = qiv::vmm::WhpxPartition::create(cfg);
    INFO((part_res.has_value() ? std::string("OK") : part_res.error()));
    REQUIRE(part_res.has_value());
    auto part = std::move(*part_res);

    REQUIRE(part.handle() != nullptr);
    REQUIRE(part.vcpu_count() == 2);
    REQUIRE((part.apic_mode() == WHvX64LocalApicEmulationModeX2Apic ||
             part.apic_mode() == WHvX64LocalApicEmulationModeXApic));

    auto trig_res = part.create_interrupt_trigger(0, QIV_IRQ_VECTOR_BASE);
    INFO((trig_res.has_value() ? std::string("OK") : trig_res.error()));
    REQUIRE(trig_res.has_value());
    auto [trig_handle, trig_event] = *trig_res;
    REQUIRE(trig_handle != nullptr);
    REQUIRE(trig_event != nullptr);
    REQUIRE(SUCCEEDED(part.delete_trigger(trig_handle)));
    CloseHandle(trig_event);

    HANDLE doorbell_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(doorbell_evt != nullptr);
    auto db_res = part.create_doorbell(QIV_GPA_DOORBELL_BASE, 4, doorbell_evt);
    INFO((db_res.has_value() ? std::string("OK") : db_res.error()));
    REQUIRE(db_res.has_value());
    REQUIRE(*db_res != nullptr);
    REQUIRE(SUCCEEDED(part.delete_notification_port(*db_res)));
    CloseHandle(doorbell_evt);

    // Verify post-setup VP-specific Leaf 1 APIC ID CPUID override succeeds on created VPs.
    REQUIRE(SUCCEEDED(WHvCreateVirtualProcessor(part.handle(), 0, 0)));
    REQUIRE(SUCCEEDED(WHvCreateVirtualProcessor(part.handle(), 1, 0)));
    REQUIRE(SUCCEEDED(part.configure_vp_cpuid(0)));
    REQUIRE(SUCCEEDED(part.configure_vp_cpuid(1)));
    REQUIRE(FAILED(part.configure_vp_cpuid(2))); // Out-of-range VP index rejected
    WHvDeleteVirtualProcessor(part.handle(), 1);
    WHvDeleteVirtualProcessor(part.handle(), 0);
}

TEST_CASE("Vm executes 64-bit guest code outputting 'Q' to COM1, waits in HLT with 0 HLT exits, and cancels cleanly", "[vmm][vm][hw]") {
    // 64-bit guest payload loaded at 0x100000:
    //   mov dx, 0x03F8  ; 66 BA F8 03
    //   mov al, 'Q'     ; B0 51
    //   out dx, al      ; EE
    //   cli             ; FA
    //   hlt             ; F4
    //   jmp short -3    ; EB FD  (back to hlt)
    const std::array<std::byte, 11> payload = {
        std::byte{0x66}, std::byte{0xBA}, std::byte{0xF8}, std::byte{0x03},
        std::byte{0xB0}, std::byte{0x51},
        std::byte{0xEE},
        std::byte{0xFA},
        std::byte{0xF4},
        std::byte{0xEB}, std::byte{0xFD},
    };

    std::mutex tx_mu;
    std::condition_variable tx_cv;
    std::string serial_out;

    qiv::vmm::RawGuestConfig cfg{};
    cfg.vcpu_count = 1;
    cfg.initial_ram_bytes = 64ULL << 20;
    cfg.max_ram_bytes = 64ULL << 20;
    cfg.load_gpa = 0x100000ULL;
    cfg.entry_rip = 0x100000ULL;
    cfg.code.assign(payload.begin(), payload.end());
    cfg.serial_tx_cb = [&](uint8_t ch) {
        {
            std::lock_guard lock(tx_mu);
            serial_out.push_back(static_cast<char>(ch));
        }
        tx_cv.notify_all();
    };

    auto vm_res = qiv::vmm::Vm::create_raw_64bit(cfg);
    INFO((vm_res.has_value() ? std::string("OK") : vm_res.error()));
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    vm->start();

    {
        std::unique_lock lock(tx_mu);
        const bool got_q = tx_cv.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
            return serial_out.find('Q') != std::string::npos;
        });
        REQUIRE(got_q);
    }

    // Let vCPU 0 sit inside in-hypervisor HLT for 100 ms; verify 0 userspace HLT exits.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto cancel_start = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    const auto cancel_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - cancel_start).count();

    const auto stats = vm->aggregate_exit_stats();
    INFO("cancel_ms=" << cancel_ms << " io_exits=" << stats.io_exits
         << " halt_exits=" << stats.halt_exits << " canceled_exits=" << stats.canceled_exits
         << " unhandled_exits=" << stats.unhandled_exits);
    REQUIRE(stats.io_exits >= 1);
    REQUIRE(stats.halt_exits == 0);
    REQUIRE(stats.canceled_exits >= 1);
    REQUIRE(stats.unhandled_exits == 0);
    REQUIRE(cancel_ms < 200.0);
}

TEST_CASE("Vm preserves pre-start request_stop and cancels sibling vCPUs on unhandled fatal exit", "[vmm][vm][hw]") {
    // 1. Pre-start request_stop must not be overwritten by Vm::start().
    {
        const std::array<std::byte, 4> halt_loop = {
            std::byte{0xFA}, std::byte{0xF4}, std::byte{0xEB}, std::byte{0xFD}};
        qiv::vmm::RawGuestConfig cfg{};
        cfg.vcpu_count = 2;
        cfg.initial_ram_bytes = 64ULL << 20;
        cfg.max_ram_bytes = 64ULL << 20;
        cfg.load_gpa = 0x100000ULL;
        cfg.entry_rip = 0x100000ULL;
        cfg.code.assign(halt_loop.begin(), halt_loop.end());

        auto vm_res = qiv::vmm::Vm::create_raw_64bit(cfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        vm->request_stop();
        REQUIRE(vm->stop_requested());
        vm->start();
        REQUIRE(vm->stop_requested());

        const auto t0 = std::chrono::steady_clock::now();
        vm->join();
        const auto ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(ms < 250.0);
    }

    // 2. Fatal unhandled exit on BSP (UD2 with empty IDT -> TripleFault/UnrecoverableException)
    //    must stop and cancel sibling AP in StartupSuspend so join() finishes without hanging.
    {
        const std::array<std::byte, 2> ud2 = {std::byte{0x0F}, std::byte{0x0B}};
        qiv::vmm::RawGuestConfig cfg{};
        cfg.vcpu_count = 2;
        cfg.initial_ram_bytes = 64ULL << 20;
        cfg.max_ram_bytes = 64ULL << 20;
        cfg.load_gpa = 0x100000ULL;
        cfg.entry_rip = 0x100000ULL;
        cfg.code.assign(ud2.begin(), ud2.end());

        auto vm_res = qiv::vmm::Vm::create_raw_64bit(cfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        vm->start();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (!vm->stop_requested() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(vm->stop_requested());

        const auto t0 = std::chrono::steady_clock::now();
        vm->join();
        const auto join_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        REQUIRE(join_ms < 500.0);
        REQUIRE(vm->aggregate_exit_stats().unhandled_exits >= 1);
    }
}

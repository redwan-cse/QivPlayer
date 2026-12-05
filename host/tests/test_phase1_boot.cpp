#include <catch2/catch_test_macros.hpp>

#include "vmm/vm.hpp"

#include <Windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace {

uint64_t filetime_to_100ns(const FILETIME& ft) noexcept {
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return ui.QuadPart;
}

uint64_t query_process_cpu_100ns() noexcept {
    FILETIME create{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user)) {
        return 0;
    }
    return filetime_to_100ns(kernel) + filetime_to_100ns(user);
}

} // namespace

TEST_CASE("Phase 1 Gate: Linux 6.1 LTS boots to BusyBox shell in <1.0s with SMP and <1.0% idle CPU", "[vmm][boot][phase1][hw]") {
    const std::filesystem::path repo_root = QIV_SOURCE_DIR;
    const std::filesystem::path bzimage = repo_root / "build" / "guest" / "bzImage";
    const std::filesystem::path initramfs = repo_root / "build" / "guest" / "initramfs.cpio.gz";

    INFO("bzImage path: " << bzimage.string());
    INFO("initramfs path: " << initramfs.string());
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));

    std::mutex serial_mu;
    std::condition_variable serial_cv;
    std::string serial_log;

    qiv::vmm::VmConfig cfg{};
    cfg.bzimage_path = bzimage;
    cfg.initramfs_path = initramfs;
    cfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
    cfg.vcpu_count = 2;
    cfg.initial_ram_bytes = 256ULL << 20;
    cfg.max_ram_bytes = 512ULL << 20;
    cfg.serial_tx_cb = [&](uint8_t ch) {
        {
            std::lock_guard lock(serial_mu);
            serial_log.push_back(static_cast<char>(ch));
        }
        serial_cv.notify_all();
    };

    const auto boot_start = std::chrono::steady_clock::now();
    auto vm_res = qiv::vmm::Vm::create_and_load(cfg);
    INFO((vm_res.has_value() ? std::string("OK") : vm_res.error()));
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    vm->start();

    bool ready = false;
    {
        std::unique_lock lock(serial_mu);
        ready = serial_cv.wait_for(lock, std::chrono::milliseconds(5000), [&]() {
            return serial_log.find("QIV_PHASE1_READY") != std::string::npos || vm->stop_requested();
        });
    }
    const double boot_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - boot_start).count();

    {
        std::lock_guard lock(serial_mu);
        INFO("boot_ms=" << boot_ms << "\n--- SERIAL LOG ---\n" << serial_log << "\n------------------");
        REQUIRE(ready);
        REQUIRE(serial_log.find("QIV_PHASE1_READY") != std::string::npos);
        REQUIRE(boot_ms < 1000.0);
    }

    // Wait for BusyBox /bin/sh prompt ("~ # ") so ttyS0 RX is armed without a blind fixed sleep.
    size_t marker_pos = 0;
    {
        std::unique_lock lock(serial_mu);
        (void)serial_cv.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
            return serial_log.find("~ # ") != std::string::npos || vm->stop_requested();
        });
        marker_pos = serial_log.size();
    }

    const std::string cmd =
        "echo KERN=$(uname -r) CPUS=$(nproc) "
        "CLK=$(cat /sys/devices/system/clocksource/clocksource0/current_clocksource)\n";
    vm->send_serial_input(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(cmd.data()), cmd.size()));

    bool got_smp_reply = false;
    {
        std::unique_lock lock(serial_mu);
        got_smp_reply = serial_cv.wait_for(lock, std::chrono::milliseconds(3000), [&]() {
            const auto tail = serial_log.substr(marker_pos);
            const bool clk_ok =
                tail.find("CLK=hyperv_clocksource_tsc_page") != std::string::npos ||
                tail.find("CLK=tsc") != std::string::npos;
            return tail.find("KERN=6.1.") != std::string::npos &&
                   tail.find("CPUS=2") != std::string::npos &&
                   clk_ok;
        });
        INFO("--- SERIAL AFTER CMD ---\n" << serial_log.substr(marker_pos) << "\n------------------------");
        REQUIRE(got_smp_reply);
    }

    // Measure idle host CPU over 5.0 seconds at the idle shell prompt.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto idle_stats_before = vm->aggregate_exit_stats();
    const uint64_t cpu_start_100ns = query_process_cpu_100ns();
    const auto wall_start = std::chrono::steady_clock::now();

    std::this_thread::sleep_for(std::chrono::milliseconds(5000));

    const auto wall_end = std::chrono::steady_clock::now();
    const uint64_t cpu_end_100ns = query_process_cpu_100ns();
    const auto idle_stats_after = vm->aggregate_exit_stats();

    const double wall_sec = std::chrono::duration<double>(wall_end - wall_start).count();
    const double cpu_sec = static_cast<double>(cpu_end_100ns - cpu_start_100ns) / 1e7;

    const DWORD active_cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    const double logical_cpus = static_cast<double>(active_cpus ? active_cpus : 1u);
    const double single_core_pct = (cpu_sec / wall_sec) * 100.0;
    const double total_host_pct = (cpu_sec / (wall_sec * logical_cpus)) * 100.0;

    // Clean cancellation and join within 500 ms.
    const auto stop_start = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_start).count();

    const auto final_stats = vm->aggregate_exit_stats();
    std::printf(
        "[Phase 1 Gate] boot_ms=%.2f single_core_idle_cpu=%.3f%% total_host_idle_cpu=%.3f%% "
        "idle_io_delta=%llu halt_exits=%llu stop_ms=%.2f\n",
        boot_ms,
        single_core_pct,
        total_host_pct,
        static_cast<unsigned long long>(idle_stats_after.io_exits - idle_stats_before.io_exits),
        static_cast<unsigned long long>(final_stats.halt_exits),
        stop_ms);

    INFO("boot_ms=" << boot_ms << " single_core_pct=" << single_core_pct
         << " total_host_pct=" << total_host_pct << " halt_exits=" << final_stats.halt_exits
         << " stop_ms=" << stop_ms);
    REQUIRE(total_host_pct < 1.0);
    REQUIRE(single_core_pct < 1.0);
    REQUIRE(final_stats.halt_exits == 0);
    REQUIRE(final_stats.unhandled_exits == 0);
    REQUIRE(stop_ms < 500.0);
}

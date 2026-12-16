#include <catch2/catch_test_macros.hpp>

#include "vmm/vm.hpp"

#include <Windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <thread>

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
    const double cpus = si.dwNumberOfProcessors > 0 ? static_cast<double>(si.dwNumberOfProcessors) : 1.0;
    return (static_cast<double>(proc_100ns) / (wall_100ns * cpus)) * 100.0;
}

} // namespace

TEST_CASE("Linux 6.1 kernel exposes AOSP 16 SELinux, binderfs, dma-buf heap, ZRAM LZ4, PSI, and seccomp at <1s boot & <1% idle CPU", "[kernel][hw]") {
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
    vcfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet selinux=1 enforcing=0";
    vcfg.vcpu_count = 2;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 512ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    const auto boot_t0 = std::chrono::steady_clock::now();
    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);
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

    REQUIRE(wait_for_serial("QIV_PHASE1_READY", 3000));
    const double boot_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - boot_t0).count();
    INFO("boot_ms=" << boot_ms);
    REQUIRE(boot_ms < 1000.0);

    // Probe all AOSP 16 kernel subsystems cleanly (using printf %s to avoid serial echo false positives).
    send_cmd(
        "mkdir -p /sys/fs/selinux && mount -t selinuxfs selinuxfs /sys/fs/selinux && "
        "test -e /sys/fs/selinux/enforce && printf 'SELINUX_%s\\n' OK || printf 'SELINUX_%s\\n' FAIL\n");
    REQUIRE(wait_for_serial("SELINUX_OK", 2000));

    send_cmd(
        "mkdir -p /dev/binderfs && mount -t binder binder /dev/binderfs && "
        "test -c /dev/binderfs/binder-control && printf 'BINDERFS_%s\\n' OK || printf 'BINDERFS_%s\\n' FAIL\n");
    REQUIRE(wait_for_serial("BINDERFS_OK", 2000));

    send_cmd(
        "test -c /dev/dma_heap/system && printf 'DMAHEAP_%s\\n' OK || printf 'DMAHEAP_%s\\n' FAIL\n");
    REQUIRE(wait_for_serial("DMAHEAP_OK", 2000));

    send_cmd(
        "grep -q '\\[lz4\\]' /sys/block/zram0/comp_algorithm && "
        "echo 134217728 > /sys/block/zram0/disksize && "
        "mkswap /dev/zram0 >/dev/null && swapon /dev/zram0 && "
        "grep -q zram0 /proc/swaps && printf 'ZRAM_LZ4_%s\\n' OK || printf 'ZRAM_LZ4_%s\\n' FAIL\n");
    REQUIRE(wait_for_serial("ZRAM_LZ4_OK", 2000));

    send_cmd(
        "test -r /proc/pressure/memory && test -r /proc/sys/kernel/seccomp/actions_avail && "
        "grep -q overlay /proc/filesystems && printf 'PSI_SECCOMP_OVL_%s\\n' OK || printf 'PSI_SECCOMP_OVL_%s\\n' FAIL\n");
    REQUIRE(wait_for_serial("PSI_SECCOMP_OVL_OK", 2000));

    // S3.3 hardening checks: /proc/config.gz exposes required hardening flags and KASLR relocates _text.
    send_cmd(
        "zcat /proc/config.gz | grep -q '^CONFIG_RANDOMIZE_BASE=y$' && "
        "zcat /proc/config.gz | grep -q '^CONFIG_STACKPROTECTOR_STRONG=y$' && "
        "zcat /proc/config.gz | grep -q '^CONFIG_HARDENED_USERCOPY=y$' && "
        "zcat /proc/config.gz | grep -q '^CONFIG_MODULE_SIG_FORCE=y$' && "
        "zcat /proc/config.gz | grep -q '^CONFIG_SECURITY_DMESG_RESTRICT=y$' && "
        "printf 'HARDENING_%s\\n' OK || printf 'HARDENING_%s\\n' FAIL\n");
    REQUIRE(wait_for_serial("HARDENING_OK", 2000));

    auto extract_ktext = [](const std::string& log, const std::string& tag) -> std::string {
        const size_t pos = log.rfind(tag);
        if (pos == std::string::npos) {
            return {};
        }
        const size_t start = pos + tag.size();
        size_t end = log.find_first_of("\r\n ", start);
        if (end == std::string::npos) {
            end = log.size();
        }
        return log.substr(start, end - start);
    };

    send_cmd("printf 'QIV_KTEXT1=%s\\n' \"$(awk '$3==\"_text\"{print $1; exit}' /proc/kallsyms)\"\n");
    REQUIRE(wait_for_serial("QIV_KTEXT1=ffffffff", 2000));
    std::string ktext1;
    {
        std::lock_guard lock(serial_mu);
        ktext1 = extract_ktext(serial_log, "QIV_KTEXT1=");
    }
    INFO("ktext_boot1=" << ktext1);
    REQUIRE(ktext1.size() == 16u);

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double idle_cpu = measure_process_cpu_percent(std::chrono::milliseconds(1500));
    INFO("idle_cpu_pct=" << idle_cpu);
    REQUIRE(idle_cpu < 1.0);

    vm->request_stop();
    vm->join();
    const auto stats = vm->aggregate_exit_stats();
    REQUIRE(stats.halt_exits == 0u);
    vm.reset();

    // Boot a second VM to prove Linux 6.1 KASLR relocates _text across boots under WHPX.
    std::string ktext2;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::mutex s2_mu;
        std::string s2_log;
        qiv::vmm::VmConfig vcfg2 = vcfg;
        vcfg2.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(s2_mu);
            s2_log.push_back(static_cast<char>(ch));
        };
        auto vm2_res = qiv::vmm::Vm::create_and_load(vcfg2);
        INFO("vm2_err=" << (vm2_res.has_value() ? std::string("OK") : vm2_res.error()));
        REQUIRE(vm2_res.has_value());
        auto vm2 = std::move(*vm2_res);
        vm2->start();

        auto wait_s2 = [&](const std::string& needle, int timeout_ms) -> bool {
            const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            while (std::chrono::steady_clock::now() < dl) {
                {
                    std::lock_guard lock(s2_mu);
                    if (s2_log.find(needle) != std::string::npos) {
                        return true;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return false;
        };

        REQUIRE(wait_s2("QIV_PHASE1_READY", 3000));
        const std::string cmd2 =
            "printf 'QIV_KTEXT2=%s\\n' \"$(awk '$3==\"_text\"{print $1; exit}' /proc/kallsyms)\"\n";
        vm2->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(cmd2.data()), cmd2.size()));
        REQUIRE(wait_s2("QIV_KTEXT2=ffffffff", 2000));
        {
            std::lock_guard lock(s2_mu);
            ktext2 = extract_ktext(s2_log, "QIV_KTEXT2=");
        }
        vm2->request_stop();
        vm2->join();
        REQUIRE(vm2->aggregate_exit_stats().halt_exits == 0u);
        if (!ktext2.empty() && ktext2 != ktext1) {
            break;
        }
    }
    INFO("ktext_boot1=" << ktext1 << " ktext_boot2=" << ktext2);
    REQUIRE(ktext2.size() == 16u);
    REQUIRE(ktext1 != ktext2);
    std::printf(
        "[Kernel Readiness + KASLR] boot_ms=%.1f idle_cpu=%.3f%% ktext1=0x%s ktext2=0x%s hlt=0\n",
        boot_ms, idle_cpu, ktext1.c_str(), ktext2.c_str());
}

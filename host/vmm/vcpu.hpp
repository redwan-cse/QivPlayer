// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/io_bus.hpp"
#include "vmm/linux_boot_loader.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>
#include <WinHvPlatform.h>

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <thread>

namespace qiv::vmm {

struct VcpuExitStats {
    uint64_t io_exits = 0;
    uint64_t mmio_exits = 0;
    uint64_t halt_exits = 0;
    uint64_t msr_exits = 0;
    uint64_t cpuid_exits = 0;
    uint64_t canceled_exits = 0;
    uint64_t unhandled_exits = 0;
};

class Vcpu {
public:
    Vcpu(const WhpxPartition& partition,
         uint32_t vp_index,
         IoBus* io_bus,
         std::atomic<bool>* stop_flag,
         std::function<void()> on_fatal_exit = {}) noexcept;
    ~Vcpu();

    Vcpu(const Vcpu&) = delete;
    Vcpu& operator=(const Vcpu&) = delete;
    Vcpu(Vcpu&&) = delete;
    Vcpu& operator=(Vcpu&&) = delete;

    [[nodiscard]] std::expected<void, std::string> create_vp();
    [[nodiscard]] std::expected<void, std::string> set_initial_tsc(uint64_t tsc);
    [[nodiscard]] std::expected<void, std::string> init_bsp_long_mode(const LinuxBootResult& boot);
    [[nodiscard]] std::expected<void, std::string> init_ap_wait_for_sipi();

    void start();
    void cancel() noexcept;
    void join();

    [[nodiscard]] bool has_exited() const noexcept {
        return exited_.load(std::memory_order_acquire);
    }
    [[nodiscard]] VcpuExitStats stats() const noexcept;

private:
    void run_loop() noexcept;

    const WhpxPartition* partition_ = nullptr;
    uint32_t vp_index_ = 0;
    IoBus* io_bus_ = nullptr;
    std::atomic<bool>* stop_flag_ = nullptr;
    std::function<void()> on_fatal_exit_;

    bool created_ = false;
    std::atomic<bool> exited_{false};
    std::thread thread_;

    std::atomic<uint64_t> io_exits_{0};
    std::atomic<uint64_t> mmio_exits_{0};
    std::atomic<uint64_t> halt_exits_{0};
    std::atomic<uint64_t> msr_exits_{0};
    std::atomic<uint64_t> cpuid_exits_{0};
    std::atomic<uint64_t> canceled_exits_{0};
    std::atomic<uint64_t> unhandled_exits_{0};
};

} // namespace qiv::vmm

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/io_bus.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/linux_boot_loader.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/serial_uart.hpp"
#include "vmm/slab_allocator.hpp"
#include "vmm/vcpu.hpp"
#include "vmm/whpx_partition.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace qiv::vmm {

enum class VmExitReason : uint8_t {
    None = 0,
    HostStopRequested,
    GuestReboot,
    GuestPowerOff,
    FatalError,
};

struct VmConfig {
    std::filesystem::path bzimage_path;
    std::filesystem::path initramfs_path;
    std::vector<std::byte> extra_initramfs_cpio;
    std::string cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
    uint32_t vcpu_count = 2;
    uint64_t initial_ram_bytes = 256ULL << 20;
    uint64_t max_ram_bytes = 2ULL << 30;
    std::function<void(uint8_t)> serial_tx_cb;
    VerifiedLoader* verified_loader = nullptr;
};

struct RawGuestConfig {
    uint32_t vcpu_count = 1;
    uint64_t initial_ram_bytes = 64ULL << 20;
    uint64_t max_ram_bytes = 64ULL << 20;
    uint64_t load_gpa = 0x100000ULL;
    uint64_t entry_rip = 0x100000ULL;
    std::vector<std::byte> code;
    std::function<void(uint8_t)> serial_tx_cb;
};

class Vm {
public:
    ~Vm();

    Vm(const Vm&) = delete;
    Vm& operator=(const Vm&) = delete;
    Vm(Vm&&) = delete;
    Vm& operator=(Vm&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<Vm>, std::string> create_and_load(
        const VmConfig& cfg);

    [[nodiscard]] static std::expected<std::unique_ptr<Vm>, std::string> create_raw_64bit(
        const RawGuestConfig& cfg);

    void start();
    void send_serial_input(std::span<const uint8_t> bytes);
    void request_stop() noexcept;
    void join();

    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_flag_.load(std::memory_order_acquire);
    }
    [[nodiscard]] VmExitReason exit_reason() const noexcept {
        return exit_reason_.load(std::memory_order_acquire);
    }
    [[nodiscard]] VcpuExitStats aggregate_exit_stats() const noexcept;
    [[nodiscard]] const WhpxPartition& partition() const noexcept { return partition_; }
    [[nodiscard]] QivBus& qiv_bus() noexcept { return qiv_bus_; }
    [[nodiscard]] SlabAllocator& slabs() noexcept { return slabs_; }

private:
    Vm() = default;

    [[nodiscard]] std::expected<void, std::string> init_common(
        uint32_t vcpu_count,
        uint64_t initial_ram_bytes,
        uint64_t max_ram_bytes,
        std::function<void(uint8_t)> serial_tx_cb);

    [[nodiscard]] std::expected<void, std::string> init_vcpus(const LinuxBootResult& boot);

    WhpxPartition partition_;
    SlabAllocator slabs_;
    std::unique_ptr<VirtualIoApic> ioapic_;
    QivBus qiv_bus_;
    std::unique_ptr<SerialUart16550> uart_;
    IoBus io_bus_;
    std::atomic<bool> stop_flag_{false};
    std::atomic<VmExitReason> exit_reason_{VmExitReason::None};
    std::vector<std::unique_ptr<Vcpu>> vcpus_;
    bool started_ = false;
};

} // namespace qiv::vmm

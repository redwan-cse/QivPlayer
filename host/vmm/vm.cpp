// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/vm.hpp"

#include <qiv/abi/qiv_bus_abi.h>

#include <utility>

namespace qiv::vmm {

Vm::~Vm() {
    request_stop();
    join();
    // Strict LIFO WHPX teardown: release QivBus ring mappings and IOAPIC triggers while
    // vCPUs still exist, then delete vCPUs before SlabAllocator / WhpxPartition.
    qiv_bus_.reset();
    ioapic_.reset();
    vcpus_.clear();
}

std::expected<void, std::string> Vm::init_common(
    uint32_t vcpu_count,
    uint64_t initial_ram_bytes,
    uint64_t max_ram_bytes,
    std::function<void(uint8_t)> serial_tx_cb) {
    PartitionConfig pcfg{};
    pcfg.vcpu_count = vcpu_count;
    auto part_res = WhpxPartition::create(pcfg);
    if (!part_res.has_value()) {
        return std::unexpected(part_res.error());
    }
    partition_ = std::move(*part_res);

    const uint64_t effective_max = std::max(max_ram_bytes, initial_ram_bytes);
    auto slab_res = SlabAllocator::create(partition_, effective_max);
    if (!slab_res.has_value()) {
        return std::unexpected(slab_res.error());
    }
    slabs_ = std::move(*slab_res);

    auto commit_res = slabs_.commit_initial_ram(initial_ram_bytes);
    if (!commit_res.has_value()) {
        return std::unexpected(commit_res.error());
    }

    ioapic_ = std::make_unique<VirtualIoApic>(partition_);
    auto qbus_res = QivBus::create(partition_, ioapic_.get());
    if (!qbus_res.has_value()) {
        return std::unexpected(qbus_res.error());
    }
    qiv_bus_ = std::move(*qbus_res);

    uart_ = std::make_unique<SerialUart16550>(
        std::move(serial_tx_cb),
        [this]() {
            if (ioapic_) {
                ioapic_->raise_gsi(4); // COM1 ISA IRQ 4 -> IOAPIC GSI 4
            }
        });

    auto bus_res = IoBus::create(partition_, uart_.get(), ioapic_.get(), &qiv_bus_);
    if (!bus_res.has_value()) {
        return std::unexpected(bus_res.error());
    }
    io_bus_ = std::move(*bus_res);
    io_bus_.set_power_callbacks(
        [this]() {
            VmExitReason expected = VmExitReason::None;
            (void)exit_reason_.compare_exchange_strong(
                expected, VmExitReason::GuestReboot, std::memory_order_acq_rel);
            request_stop();
        },
        [this]() {
            VmExitReason expected = VmExitReason::None;
            (void)exit_reason_.compare_exchange_strong(
                expected, VmExitReason::GuestPowerOff, std::memory_order_acq_rel);
            request_stop();
        });

    return {};
}

std::expected<void, std::string> Vm::init_vcpus(const LinuxBootResult& boot) {
    const uint32_t count = partition_.vcpu_count();
    vcpus_.reserve(count);

    for (uint32_t vp = 0; vp < count; ++vp) {
        auto vcpu = std::make_unique<Vcpu>(
            partition_, vp, &io_bus_, &stop_flag_, [this]() {
                VmExitReason expected = VmExitReason::None;
                (void)exit_reason_.compare_exchange_strong(
                    expected, VmExitReason::FatalError, std::memory_order_acq_rel);
                request_stop();
            });
        auto res = vcpu->create_vp();
        if (!res.has_value()) {
            return std::unexpected(res.error());
        }
        vcpus_.push_back(std::move(vcpu));
    }

    // Freeze partition time while zeroing TSC identically across all vCPUs, then always resume.
    struct PartitionTimeResumeGuard {
        WHV_PARTITION_HANDLE handle = nullptr;
        ~PartitionTimeResumeGuard() {
            if (handle != nullptr) {
                (void)WHvResumePartitionTime(handle);
            }
        }
    };
    PartitionTimeResumeGuard time_guard{
        SUCCEEDED(WHvSuspendPartitionTime(partition_.handle())) ? partition_.handle() : nullptr};

    for (auto& vcpu : vcpus_) {
        auto res = vcpu->set_initial_tsc(0);
        if (!res.has_value()) {
            return std::unexpected(res.error());
        }
    }

    auto bsp_res = vcpus_[0]->init_bsp_long_mode(boot);
    if (!bsp_res.has_value()) {
        return std::unexpected(bsp_res.error());
    }

    for (uint32_t vp = 1; vp < count; ++vp) {
        auto ap_res = vcpus_[vp]->init_ap_wait_for_sipi();
        if (!ap_res.has_value()) {
            return std::unexpected(ap_res.error());
        }
    }

    return {};
}

std::expected<std::unique_ptr<Vm>, std::string> Vm::create_and_load(const VmConfig& cfg) {
    auto vm = std::unique_ptr<Vm>(new Vm());
    auto common_res = vm->init_common(
        cfg.vcpu_count, cfg.initial_ram_bytes, cfg.max_ram_bytes, cfg.serial_tx_cb);
    if (!common_res.has_value()) {
        return std::unexpected(common_res.error());
    }

    std::expected<LinuxBootResult, std::string> boot_res =
        std::unexpected(std::string("Vm::create_and_load: uninitialized loader"));
    if (cfg.verified_loader != nullptr) {
        boot_res = cfg.verified_loader->load(BootMemory(vm->slabs_));
    } else {
        LinuxBootConfig boot_cfg{};
        boot_cfg.bzimage_path = cfg.bzimage_path;
        boot_cfg.initramfs_path = cfg.initramfs_path;
        boot_cfg.extra_initramfs_cpio = cfg.extra_initramfs_cpio;
        boot_cfg.cmdline = cfg.cmdline;
        boot_cfg.vcpu_count = cfg.vcpu_count;
        boot_cfg.committed_ram_bytes = vm->slabs_.committed_bytes();
        boot_res = load_linux_64bit(vm->slabs_, boot_cfg);
    }
    if (!boot_res.has_value()) {
        return std::unexpected(boot_res.error());
    }

    auto vp_res = vm->init_vcpus(*boot_res);
    if (!vp_res.has_value()) {
        return std::unexpected(vp_res.error());
    }

    return vm;
}

std::expected<std::unique_ptr<Vm>, std::string> Vm::create_raw_64bit(const RawGuestConfig& cfg) {
    auto vm = std::unique_ptr<Vm>(new Vm());
    auto common_res = vm->init_common(
        cfg.vcpu_count, cfg.initial_ram_bytes, cfg.max_ram_bytes, cfg.serial_tx_cb);
    if (!common_res.has_value()) {
        return std::unexpected(common_res.error());
    }

    auto gdt_limit_res = write_long_mode_bootstrap_tables(vm->slabs_);
    if (!gdt_limit_res.has_value()) {
        return std::unexpected(gdt_limit_res.error());
    }

    if (!cfg.code.empty() && !vm->slabs_.write_gpa(cfg.load_gpa, cfg.code)) {
        return std::unexpected("Vm::create_raw_64bit: failed writing guest code");
    }

    LinuxBootResult boot{};
    boot.entry_rip = cfg.entry_rip;
    boot.boot_params_gpa = QIV_GPA_BOOT_PARAMS;
    boot.cr3_gpa = QIV_GPA_PAGE_TABLES;
    boot.gdtr_base = QIV_GPA_GDT;
    boot.gdtr_limit = *gdt_limit_res;
    boot.kernel_load_gpa = cfg.load_gpa;

    auto vp_res = vm->init_vcpus(boot);
    if (!vp_res.has_value()) {
        return std::unexpected(vp_res.error());
    }

    return vm;
}

void Vm::start() {
    if (started_ || stop_flag_.load(std::memory_order_acquire)) {
        return;
    }
    started_ = true;
    for (auto& vcpu : vcpus_) {
        vcpu->start();
    }
}

void Vm::send_serial_input(std::span<const uint8_t> bytes) {
    if (uart_) {
        uart_->enqueue_rx(bytes);
    }
}

void Vm::request_stop() noexcept {
    VmExitReason expected = VmExitReason::None;
    (void)exit_reason_.compare_exchange_strong(
        expected, VmExitReason::HostStopRequested, std::memory_order_acq_rel);
    stop_flag_.store(true, std::memory_order_release);
    for (auto& vcpu : vcpus_) {
        vcpu->cancel();
    }
}

void Vm::join() {
    for (auto& vcpu : vcpus_) {
        vcpu->join();
    }
    started_ = false;
}

VcpuExitStats Vm::aggregate_exit_stats() const noexcept {
    VcpuExitStats total{};
    for (const auto& vcpu : vcpus_) {
        const auto s = vcpu->stats();
        total.io_exits += s.io_exits;
        total.mmio_exits += s.mmio_exits;
        total.halt_exits += s.halt_exits;
        total.msr_exits += s.msr_exits;
        total.cpuid_exits += s.cpuid_exits;
        total.canceled_exits += s.canceled_exits;
        total.unhandled_exits += s.unhandled_exits;
    }
    return total;
}

} // namespace qiv::vmm

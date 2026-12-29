// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/vcpu.hpp"

#include "vmm/cpu_affinity.hpp"

#include <qiv/abi/qiv_bus_abi.h>

#include <array>
#include <chrono>
#include <cstdio>

namespace qiv::vmm {

namespace {

std::string format_hr(const char* step, uint32_t vp, HRESULT hr) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s(vp=%u) failed (HRESULT 0x%08X)",
                  step, vp, static_cast<unsigned>(hr));
    return std::string(buf);
}

WHV_REGISTER_VALUE make_reg64(uint64_t v) noexcept {
    WHV_REGISTER_VALUE r{};
    r.Reg64 = v;
    return r;
}

WHV_REGISTER_VALUE make_code64_seg(uint16_t selector) noexcept {
    WHV_REGISTER_VALUE r{};
    r.Segment.Base = 0;
    r.Segment.Limit = 0xFFFFFFFFu;
    r.Segment.Selector = selector;
    r.Segment.SegmentType = 0xBu; // Execute/Read/Accessed
    r.Segment.NonSystemSegment = 1u;
    r.Segment.DescriptorPrivilegeLevel = 0u;
    r.Segment.Present = 1u;
    r.Segment.Long = 1u;
    r.Segment.Default = 0u; // Must be 0 when Long=1 (Intel VT-x invariant)
    r.Segment.Granularity = 1u;
    return r;
}

WHV_REGISTER_VALUE make_data_seg(uint16_t selector) noexcept {
    WHV_REGISTER_VALUE r{};
    r.Segment.Base = 0;
    r.Segment.Limit = 0xFFFFFFFFu;
    r.Segment.Selector = selector;
    r.Segment.SegmentType = 0x3u; // Read/Write/Accessed
    r.Segment.NonSystemSegment = 1u;
    r.Segment.DescriptorPrivilegeLevel = 0u;
    r.Segment.Present = 1u;
    r.Segment.Long = 0u;
    r.Segment.Default = 1u;
    r.Segment.Granularity = 1u;
    return r;
}

WHV_REGISTER_VALUE make_tss64_seg(uint16_t selector, uint64_t base, uint32_t limit) noexcept {
    WHV_REGISTER_VALUE r{};
    r.Segment.Base = base;
    r.Segment.Limit = limit;
    r.Segment.Selector = selector;
    r.Segment.SegmentType = 0xBu; // 64-bit Busy TSS (Intel VT-x invariant)
    r.Segment.NonSystemSegment = 0u;
    r.Segment.DescriptorPrivilegeLevel = 0u;
    r.Segment.Present = 1u;
    r.Segment.Long = 0u;
    r.Segment.Default = 0u;
    r.Segment.Granularity = 0u;
    return r;
}

WHV_REGISTER_VALUE make_unusable_ldt() noexcept {
    WHV_REGISTER_VALUE r{};
    r.Segment.Base = 0;
    r.Segment.Limit = 0;
    r.Segment.Selector = 0;
    r.Segment.SegmentType = 0x2u; // LDT
    r.Segment.NonSystemSegment = 0u;
    r.Segment.DescriptorPrivilegeLevel = 0u;
    r.Segment.Present = 0u;
    return r;
}

} // namespace

Vcpu::Vcpu(
    const WhpxPartition& partition,
    uint32_t vp_index,
    IoBus* io_bus,
    std::atomic<bool>* stop_flag,
    std::function<void()> on_fatal_exit) noexcept
    : partition_(&partition),
      vp_index_(vp_index),
      io_bus_(io_bus),
      stop_flag_(stop_flag),
      on_fatal_exit_(std::move(on_fatal_exit)) {}

Vcpu::~Vcpu() {
    if (thread_.joinable()) {
        stop_flag_->store(true, std::memory_order_release);
        cancel();
        join();
    }
    if (created_ && partition_ != nullptr && partition_->handle() != nullptr) {
        WHvDeleteVirtualProcessor(partition_->handle(), vp_index_);
        created_ = false;
    }
}

std::expected<void, std::string> Vcpu::create_vp() {
    if (partition_ == nullptr || partition_->handle() == nullptr) {
        return std::unexpected("Vcpu::create_vp: invalid partition");
    }
    const HRESULT hr = WHvCreateVirtualProcessor(partition_->handle(), vp_index_, 0);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvCreateVirtualProcessor", vp_index_, hr));
    }
    created_ = true;

    const HRESULT cpuid_hr = partition_->configure_vp_cpuid(vp_index_);
    if (FAILED(cpuid_hr)) {
        return std::unexpected(format_hr("configure_vp_cpuid", vp_index_, cpuid_hr));
    }
    return {};
}

std::expected<void, std::string> Vcpu::set_initial_tsc(uint64_t tsc) {
    const WHV_REGISTER_NAME name = WHvX64RegisterTsc;
    const WHV_REGISTER_VALUE val = make_reg64(tsc);
    const HRESULT hr = WHvSetVirtualProcessorRegisters(
        partition_->handle(), vp_index_, &name, 1, &val);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvSetVirtualProcessorRegisters(TSC)", vp_index_, hr));
    }
    return {};
}

std::expected<void, std::string> Vcpu::init_bsp_long_mode(const LinuxBootResult& boot) {
    WHV_REGISTER_VALUE gdtr{};
    gdtr.Table.Base = boot.gdtr_base;
    gdtr.Table.Limit = boot.gdtr_limit;

    WHV_REGISTER_VALUE idtr{};
    idtr.Table.Base = 0;
    idtr.Table.Limit = 0;

    const WHV_REGISTER_VALUE cs = make_code64_seg(0x10u);
    const WHV_REGISTER_VALUE ds = make_data_seg(0x18u);
    const WHV_REGISTER_VALUE tr = make_tss64_seg(0x20u, QIV_GPA_TSS, 0x67u);
    const WHV_REGISTER_VALUE ldtr = make_unusable_ldt();

    constexpr uint64_t kCr0LongMode = 0x80050033ULL; // PE | MP | ET | NE | WP | AM | PG
    constexpr uint64_t kCr4Pae = 0x00000020ULL;      // PAE
    constexpr uint64_t kEferLongMode = 0x00000D01ULL; // SCE | LME | LMA | NXE
    constexpr uint64_t kInitialRsp = 0x00006FF0ULL;  // 16-byte aligned below boot_params

    const std::array<WHV_REGISTER_NAME, 22> names = {
        WHvX64RegisterCr0,
        WHvX64RegisterCr3,
        WHvX64RegisterCr4,
        WHvX64RegisterEfer,
        WHvX64RegisterGdtr,
        WHvX64RegisterIdtr,
        WHvX64RegisterCs,
        WHvX64RegisterDs,
        WHvX64RegisterEs,
        WHvX64RegisterSs,
        WHvX64RegisterFs,
        WHvX64RegisterGs,
        WHvX64RegisterTr,
        WHvX64RegisterLdtr,
        WHvX64RegisterRip,
        WHvX64RegisterRsp,
        WHvX64RegisterRsi,
        WHvX64RegisterRflags,
        WHvX64RegisterRax,
        WHvX64RegisterRbx,
        WHvX64RegisterRcx,
        WHvX64RegisterRdx,
    };

    const std::array<WHV_REGISTER_VALUE, 22> values = {
        make_reg64(kCr0LongMode),
        make_reg64(boot.cr3_gpa),
        make_reg64(kCr4Pae),
        make_reg64(kEferLongMode),
        gdtr,
        idtr,
        cs,
        ds,
        ds,
        ds,
        ds,
        ds,
        tr,
        ldtr,
        make_reg64(boot.entry_rip),
        make_reg64(kInitialRsp),
        make_reg64(boot.boot_params_gpa),
        make_reg64(0x2ULL), // Reserved bit 1 set, IF=0
        make_reg64(0ULL),
        make_reg64(0ULL),
        make_reg64(0ULL),
        make_reg64(0ULL),
    };

    const HRESULT hr = WHvSetVirtualProcessorRegisters(
        partition_->handle(),
        vp_index_,
        names.data(),
        static_cast<UINT32>(names.size()),
        values.data());
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvSetVirtualProcessorRegisters(BSP)", vp_index_, hr));
    }
    return {};
}

std::expected<void, std::string> Vcpu::init_ap_wait_for_sipi() {
    const WHV_REGISTER_NAME name = WHvRegisterInternalActivityState;
    WHV_REGISTER_VALUE val{};
    val.InternalActivity.StartupSuspend = 1;
    val.InternalActivity.HaltSuspend = 0;

    const HRESULT hr = WHvSetVirtualProcessorRegisters(
        partition_->handle(), vp_index_, &name, 1, &val);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("WHvSetVirtualProcessorRegisters(AP StartupSuspend)", vp_index_, hr));
    }
    return {};
}

void Vcpu::start() {
    exited_.store(false, std::memory_order_release);
    thread_ = std::thread([this]() { run_loop(); });
}

void Vcpu::cancel() noexcept {
    if (created_ && partition_ != nullptr && partition_->handle() != nullptr) {
        WHvCancelRunVirtualProcessor(partition_->handle(), vp_index_, 0);
    }
}

void Vcpu::join() {
    if (!thread_.joinable()) {
        return;
    }
    // Re-issue cancellation until the vCPU thread confirms exit, closing any race
    // where request_stop() fired just before WHvRunVirtualProcessor entered HLT.
    while (!exited_.load(std::memory_order_acquire)) {
        if (stop_flag_->load(std::memory_order_acquire)) {
            cancel();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    thread_.join();
}

VcpuExitStats Vcpu::stats() const noexcept {
    VcpuExitStats s{};
    s.io_exits = io_exits_.load(std::memory_order_relaxed);
    s.mmio_exits = mmio_exits_.load(std::memory_order_relaxed);
    s.halt_exits = halt_exits_.load(std::memory_order_relaxed);
    s.msr_exits = msr_exits_.load(std::memory_order_relaxed);
    s.cpuid_exits = cpuid_exits_.load(std::memory_order_relaxed);
    s.canceled_exits = canceled_exits_.load(std::memory_order_relaxed);
    s.unhandled_exits = unhandled_exits_.load(std::memory_order_relaxed);
    return s;
}

void Vcpu::run_loop() noexcept {
    (void)apply_soft_pcore_preference(GetCurrentThread());
    WHV_RUN_VP_EXIT_CONTEXT exit_ctx{};

    while (!stop_flag_->load(std::memory_order_acquire)) {
        const HRESULT hr = WHvRunVirtualProcessor(
            partition_->handle(), vp_index_, &exit_ctx, sizeof(exit_ctx));
        if (FAILED(hr)) {
            std::fprintf(stderr, "[QivVMM] WHvRunVirtualProcessor(vp=%u) failed: 0x%08X\n",
                         vp_index_, static_cast<unsigned>(hr));
            unhandled_exits_.fetch_add(1, std::memory_order_relaxed);
            stop_flag_->store(true, std::memory_order_release);
            if (on_fatal_exit_) {
                on_fatal_exit_();
            }
            break;
        }

        switch (exit_ctx.ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: {
            io_exits_.fetch_add(1, std::memory_order_relaxed);
            WHV_EMULATOR_STATUS status{};
            const HRESULT emu_hr = io_bus_->handle_io_exit(
                vp_index_, exit_ctx.VpContext, exit_ctx.IoPortAccess, status);
            if (FAILED(emu_hr) || !status.EmulationSuccessful) {
                std::fprintf(stderr,
                             "[QivVMM] IO emulation failed (vp=%u port=0x%X hr=0x%08X status=0x%08X)\n",
                             vp_index_, exit_ctx.IoPortAccess.PortNumber,
                             static_cast<unsigned>(emu_hr), status.AsUINT32);
                unhandled_exits_.fetch_add(1, std::memory_order_relaxed);
                stop_flag_->store(true, std::memory_order_release);
                if (on_fatal_exit_) {
                    on_fatal_exit_();
                }
            }
            break;
        }
        case WHvRunVpExitReasonMemoryAccess: {
            mmio_exits_.fetch_add(1, std::memory_order_relaxed);
            WHV_EMULATOR_STATUS status{};
            const HRESULT emu_hr = io_bus_->handle_mmio_exit(
                vp_index_, exit_ctx.VpContext, exit_ctx.MemoryAccess, status);
            if (FAILED(emu_hr) || !status.EmulationSuccessful) {
                std::fprintf(stderr,
                             "[QivVMM] MMIO emulation failed (vp=%u gpa=0x%llX rip=0x%llX hr=0x%08X status=0x%08X)\n",
                             vp_index_,
                             static_cast<unsigned long long>(exit_ctx.MemoryAccess.Gpa),
                             static_cast<unsigned long long>(exit_ctx.VpContext.Rip),
                             static_cast<unsigned>(emu_hr),
                             status.AsUINT32);
                unhandled_exits_.fetch_add(1, std::memory_order_relaxed);
                stop_flag_->store(true, std::memory_order_release);
                if (on_fatal_exit_) {
                    on_fatal_exit_();
                }
            }
            break;
        }
        case WHvRunVpExitReasonCanceled:
            canceled_exits_.fetch_add(1, std::memory_order_relaxed);
            break;
        case WHvRunVpExitReasonX64Halt:
            halt_exits_.fetch_add(1, std::memory_order_relaxed);
            break;
        case WHvRunVpExitReasonX64MsrAccess: {
            msr_exits_.fetch_add(1, std::memory_order_relaxed);
            // Advance RIP past unhandled RDMSR/WRMSR (read returns 0).
            const std::array<WHV_REGISTER_NAME, 3> names = {
                WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRdx};
            std::array<WHV_REGISTER_VALUE, 3> vals = {
                make_reg64(exit_ctx.VpContext.Rip + exit_ctx.VpContext.InstructionLength),
                make_reg64(0),
                make_reg64(0)};
            const UINT32 count = exit_ctx.MsrAccess.AccessInfo.IsWrite ? 1u : 3u;
            WHvSetVirtualProcessorRegisters(
                partition_->handle(), vp_index_, names.data(), count, vals.data());
            break;
        }
        case WHvRunVpExitReasonX64Cpuid:
            cpuid_exits_.fetch_add(1, std::memory_order_relaxed);
            {
                const std::array<WHV_REGISTER_NAME, 5> names = {
                    WHvX64RegisterRip,
                    WHvX64RegisterRax,
                    WHvX64RegisterRbx,
                    WHvX64RegisterRcx,
                    WHvX64RegisterRdx};
                const std::array<WHV_REGISTER_VALUE, 5> vals = {
                    make_reg64(exit_ctx.VpContext.Rip + exit_ctx.VpContext.InstructionLength),
                    make_reg64(0),
                    make_reg64(0),
                    make_reg64(0),
                    make_reg64(0)};
                WHvSetVirtualProcessorRegisters(
                    partition_->handle(), vp_index_, names.data(), static_cast<UINT32>(names.size()), vals.data());
            }
            break;
        case WHvRunVpExitReasonX64ApicEoi:
            break;
        default:
            std::fprintf(stderr,
                         "[QivVMM] Unexpected VM exit (vp=%u reason=%u rip=0x%llX)\n",
                         vp_index_,
                         static_cast<unsigned>(exit_ctx.ExitReason),
                         static_cast<unsigned long long>(exit_ctx.VpContext.Rip));
            unhandled_exits_.fetch_add(1, std::memory_order_relaxed);
            stop_flag_->store(true, std::memory_order_release);
            if (on_fatal_exit_) {
                on_fatal_exit_();
            }
            break;
        }
    }

    exited_.store(true, std::memory_order_release);
}

} // namespace qiv::vmm

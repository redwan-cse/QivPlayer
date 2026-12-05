// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/io_bus.hpp"

#include <qiv/abi/qiv_bus_abi.h>

#include <cstdio>
#include <cstring>
#include <utility>

namespace qiv::vmm {

IoBus::~IoBus() {
    reset();
}

IoBus::IoBus(IoBus&& other) noexcept
    : partition_(std::exchange(other.partition_, nullptr)),
      uart_(std::exchange(other.uart_, nullptr)),
      ioapic_(std::exchange(other.ioapic_, nullptr)),
      emulators_(std::move(other.emulators_)) {}

IoBus& IoBus::operator=(IoBus&& other) noexcept {
    if (this != &other) {
        reset();
        partition_ = std::exchange(other.partition_, nullptr);
        uart_ = std::exchange(other.uart_, nullptr);
        ioapic_ = std::exchange(other.ioapic_, nullptr);
        emulators_ = std::move(other.emulators_);
    }
    return *this;
}

void IoBus::reset() noexcept {
    for (WHV_EMULATOR_HANDLE emu : emulators_) {
        if (emu != nullptr) {
            WHvEmulatorDestroyEmulator(emu);
        }
    }
    emulators_.clear();
    partition_ = nullptr;
    uart_ = nullptr;
    ioapic_ = nullptr;
}

std::expected<IoBus, std::string> IoBus::create(
    const WhpxPartition& partition,
    SerialUart16550* uart,
    VirtualIoApic* ioapic) {
    if (partition.handle() == nullptr || partition.vcpu_count() == 0) {
        return std::unexpected("IoBus::create: invalid WHPX partition");
    }

    IoBus bus;
    bus.partition_ = partition.handle();
    bus.uart_ = uart;
    bus.ioapic_ = ioapic;

    WHV_EMULATOR_CALLBACKS cbs{};
    cbs.Size = sizeof(cbs);
    cbs.WHvEmulatorIoPortCallback = &IoBus::cb_io_port;
    cbs.WHvEmulatorMemoryCallback = &IoBus::cb_memory;
    cbs.WHvEmulatorGetVirtualProcessorRegisters = &IoBus::cb_get_regs;
    cbs.WHvEmulatorSetVirtualProcessorRegisters = &IoBus::cb_set_regs;
    cbs.WHvEmulatorTranslateGvaPage = &IoBus::cb_translate_gva;

    bus.emulators_.resize(partition.vcpu_count(), nullptr);
    for (uint32_t vp = 0; vp < partition.vcpu_count(); ++vp) {
        const HRESULT hr = WHvEmulatorCreateEmulator(&cbs, &bus.emulators_[vp]);
        if (FAILED(hr) || bus.emulators_[vp] == nullptr) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "WHvEmulatorCreateEmulator(vp=%u) failed (0x%08X)",
                          vp, static_cast<unsigned>(hr));
            return std::unexpected(std::string(buf));
        }
    }

    return bus;
}

HRESULT IoBus::handle_io_exit(
    uint32_t vp_index,
    const WHV_VP_EXIT_CONTEXT& vp_ctx,
    const WHV_X64_IO_PORT_ACCESS_CONTEXT& io_ctx,
    WHV_EMULATOR_STATUS& status) noexcept {
    if (vp_index >= emulators_.size()) {
        return E_INVALIDARG;
    }
    VpEmulCtx ctx{this, vp_index};
    return WHvEmulatorTryIoEmulation(emulators_[vp_index], &ctx, &vp_ctx, &io_ctx, &status);
}

HRESULT IoBus::handle_mmio_exit(
    uint32_t vp_index,
    const WHV_VP_EXIT_CONTEXT& vp_ctx,
    const WHV_MEMORY_ACCESS_CONTEXT& mmio_ctx,
    WHV_EMULATOR_STATUS& status) noexcept {
    if (vp_index >= emulators_.size()) {
        return E_INVALIDARG;
    }
    VpEmulCtx ctx{this, vp_index};
    return WHvEmulatorTryMmioEmulation(emulators_[vp_index], &ctx, &vp_ctx, &mmio_ctx, &status);
}

HRESULT CALLBACK IoBus::cb_io_port(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* io_access) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr || io_access == nullptr) {
        return E_INVALIDARG;
    }

    auto* bus = ctx->bus;
    const uint16_t port = io_access->Port;

    if (port >= SerialUart16550::kCom1BasePort &&
        port < SerialUart16550::kCom1BasePort + SerialUart16550::kCom1PortCount) {
        const uint16_t offset = static_cast<uint16_t>(port - SerialUart16550::kCom1BasePort);
        if (bus->uart_ != nullptr) {
            if (io_access->Direction == 0) {
                io_access->Data = bus->uart_->read_port(offset);
            } else {
                bus->uart_->write_port(offset, static_cast<uint8_t>(io_access->Data & 0xFFu));
            }
            return S_OK;
        }
    }

    // Safely ignore benign legacy x86 ports (0x80, 0x61, 0xCF8/0xCFC, 0x70/0x71, COM2, etc.).
    if (io_access->Direction == 0) {
        switch (io_access->AccessSize) {
        case 1:
            io_access->Data = 0xFFu;
            break;
        case 2:
            io_access->Data = 0xFFFFu;
            break;
        default:
            io_access->Data = 0xFFFFFFFFu;
            break;
        }
    }
    return S_OK;
}

HRESULT CALLBACK IoBus::cb_memory(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* mem_access) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr || mem_access == nullptr) {
        return E_INVALIDARG;
    }

    auto* bus = ctx->bus;
    const uint64_t gpa = mem_access->GpaAddress;

    if (gpa >= QIV_GPA_IOAPIC && gpa < QIV_GPA_IOAPIC + 0x1000ULL) {
        const uint64_t offset = gpa - QIV_GPA_IOAPIC;
        if (bus->ioapic_ != nullptr) {
            if (mem_access->Direction == 0) {
                const uint32_t val = bus->ioapic_->read_mmio(offset);
                std::memset(mem_access->Data, 0, sizeof(mem_access->Data));
                std::memcpy(mem_access->Data, &val, sizeof(val));
            } else {
                uint32_t val = 0;
                std::memcpy(&val, mem_access->Data, sizeof(val));
                bus->ioapic_->write_mmio(offset, val);
            }
            return S_OK;
        }
    }

    // Unhandled MMIO reads return all-1s (standard unpopulated bus behavior); writes no-op.
    if (mem_access->Direction == 0) {
        std::memset(mem_access->Data, 0xFF, sizeof(mem_access->Data));
    }
    return S_OK;
}

HRESULT CALLBACK IoBus::cb_get_regs(
    VOID* context,
    const WHV_REGISTER_NAME* names,
    UINT32 count,
    WHV_REGISTER_VALUE* values) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr) {
        return E_INVALIDARG;
    }
    return WHvGetVirtualProcessorRegisters(
        ctx->bus->partition_, ctx->vp_index, names, count, values);
}

HRESULT CALLBACK IoBus::cb_set_regs(
    VOID* context,
    const WHV_REGISTER_NAME* names,
    UINT32 count,
    const WHV_REGISTER_VALUE* values) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr) {
        return E_INVALIDARG;
    }
    return WHvSetVirtualProcessorRegisters(
        ctx->bus->partition_, ctx->vp_index, names, count, values);
}

HRESULT CALLBACK IoBus::cb_translate_gva(
    VOID* context,
    WHV_GUEST_VIRTUAL_ADDRESS gva,
    WHV_TRANSLATE_GVA_FLAGS flags,
    WHV_TRANSLATE_GVA_RESULT_CODE* result_code,
    WHV_GUEST_PHYSICAL_ADDRESS* gpa) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr || result_code == nullptr || gpa == nullptr) {
        return E_INVALIDARG;
    }
    WHV_TRANSLATE_GVA_RESULT res{};
    const HRESULT hr = WHvTranslateGva(ctx->bus->partition_, ctx->vp_index, gva, flags, &res, gpa);
    *result_code = res.ResultCode;
    return hr;
}

} // namespace qiv::vmm

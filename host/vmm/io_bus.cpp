// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/io_bus.hpp"

#include <qiv/abi/qiv_bus_abi.h>

#include <algorithm>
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
      emulators_(std::move(other.emulators_)),
      cmos_index_(other.cmos_index_.exchange(0, std::memory_order_relaxed)) {}

IoBus& IoBus::operator=(IoBus&& other) noexcept {
    if (this != &other) {
        reset();
        partition_ = std::exchange(other.partition_, nullptr);
        uart_ = std::exchange(other.uart_, nullptr);
        ioapic_ = std::exchange(other.ioapic_, nullptr);
        emulators_ = std::move(other.emulators_);
        cmos_index_.store(other.cmos_index_.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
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

    // Minimal CMOS RTC (0x70 index / 0x71 data) returning host UTC in BCD with UIP=0
    // so Linux reads wall-clock time immediately without a 1.2s RTC_UIP timeout spin.
    if (port == 0x70u) {
        if (io_access->Direction == 1) {
            bus->cmos_index_.store(static_cast<uint8_t>(io_access->Data & 0x7Fu), std::memory_order_relaxed);
        } else {
            io_access->Data = bus->cmos_index_.load(std::memory_order_relaxed);
        }
        return S_OK;
    }
    if (port == 0x71u) {
        if (io_access->Direction == 0) {
            auto to_bcd = [](WORD v) -> uint8_t {
                return static_cast<uint8_t>(((v / 10u) << 4) | (v % 10u));
            };
            SYSTEMTIME st{};
            GetSystemTime(&st);
            uint8_t val = 0x00u;
            switch (bus->cmos_index_.load(std::memory_order_relaxed)) {
            case 0x00: val = to_bcd(st.wSecond); break;
            case 0x02: val = to_bcd(st.wMinute); break;
            case 0x04: val = to_bcd(st.wHour); break;
            case 0x06: val = to_bcd(static_cast<WORD>(st.wDayOfWeek + 1u)); break;
            case 0x07: val = to_bcd(st.wDay); break;
            case 0x08: val = to_bcd(st.wMonth); break;
            case 0x09: val = to_bcd(static_cast<WORD>(st.wYear % 100u)); break;
            case 0x32: val = to_bcd(static_cast<WORD>(st.wYear / 100u)); break;
            case 0x0A: val = 0x26u; break; // UIP=0 (bit 7 clear), 32.768 kHz divider
            case 0x0B: val = 0x02u; break; // 24-hour BCD mode, no periodic IRQ
            case 0x0C: val = 0x00u; break;
            case 0x0D: val = 0x80u; break; // Valid RAM and time
            default:   val = 0x00u; break;
            }
            io_access->Data = val;
        }
        return S_OK;
    }

    // Minimal ACPI PM1a_EVT_BLK (0x0600..0x0603) and PM1a_CNT_BLK (0x0604..0x0605):
    // report no pending PM1 events (0) and SCI_EN=1 on PM1a_CNT so ACPICA sees ACPI mode active.
    if (port >= 0x0600u && port <= 0x0605u) {
        if (io_access->Direction == 0) {
            io_access->Data = (port == 0x0604u) ? 0x0001u : 0x0000u;
        }
        return S_OK;
    }

    // Safely ignore benign legacy x86 ports (0x80, 0x61, 0xCF8/0xCFC, COM2, etc.).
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
                const size_t copy_bytes = std::min<size_t>(mem_access->AccessSize, sizeof(val));
                std::memcpy(&val, mem_access->Data, copy_bytes);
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

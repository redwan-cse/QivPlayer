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
      qiv_bus_(std::exchange(other.qiv_bus_, nullptr)),
      emulators_(std::move(other.emulators_)),
      cmos_index_(other.cmos_index_.exchange(0, std::memory_order_relaxed)),
      on_reboot_(std::move(other.on_reboot_)),
      on_poweroff_(std::move(other.on_poweroff_)) {}

IoBus& IoBus::operator=(IoBus&& other) noexcept {
    if (this != &other) {
        reset();
        partition_ = std::exchange(other.partition_, nullptr);
        uart_ = std::exchange(other.uart_, nullptr);
        ioapic_ = std::exchange(other.ioapic_, nullptr);
        qiv_bus_ = std::exchange(other.qiv_bus_, nullptr);
        emulators_ = std::move(other.emulators_);
        cmos_index_.store(other.cmos_index_.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
        on_reboot_ = std::move(other.on_reboot_);
        on_poweroff_ = std::move(other.on_poweroff_);
    }
    return *this;
}

void IoBus::set_power_callbacks(
    std::function<void()> on_reboot,
    std::function<void()> on_poweroff) noexcept {
    on_reboot_ = std::move(on_reboot);
    on_poweroff_ = std::move(on_poweroff);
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
    qiv_bus_ = nullptr;
}

std::expected<IoBus, std::string> IoBus::create(
    const WhpxPartition& partition,
    SerialUart16550* uart,
    VirtualIoApic* ioapic,
    QivBus* qiv_bus) {
    if (partition.handle() == nullptr || partition.vcpu_count() == 0) {
        return std::unexpected("IoBus::create: invalid WHPX partition");
    }

    IoBus bus;
    bus.partition_ = partition.handle();
    bus.uart_ = uart;
    bus.ioapic_ = ioapic;
    bus.qiv_bus_ = qiv_bus;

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

void IoBus::dispatch_io_port(
    uint16_t port,
    bool is_write,
    uint16_t access_size,
    uint32_t& data) noexcept {
    if (port >= SerialUart16550::kCom1BasePort &&
        port < SerialUart16550::kCom1BasePort + SerialUart16550::kCom1PortCount) {
        const uint16_t offset = static_cast<uint16_t>(port - SerialUart16550::kCom1BasePort);
        if (uart_ != nullptr) {
            if (!is_write) {
                data = uart_->read_port(offset);
            } else {
                uart_->write_port(offset, static_cast<uint8_t>(data & 0xFFu));
            }
            return;
        }
    }

    // Minimal CMOS RTC (0x70 index / 0x71 data) returning host UTC in BCD with UIP=0
    // so Linux reads wall-clock time immediately without a 1.2s RTC_UIP timeout spin.
    if (port == 0x70u) {
        if (is_write) {
            cmos_index_.store(static_cast<uint8_t>(data & 0x7Fu), std::memory_order_relaxed);
        } else {
            data = cmos_index_.load(std::memory_order_relaxed);
        }
        return;
    }
    if (port == 0x71u) {
        if (!is_write) {
            auto to_bcd = [](WORD v) -> uint8_t {
                return static_cast<uint8_t>(((v / 10u) << 4) | (v % 10u));
            };
            SYSTEMTIME st{};
            GetSystemTime(&st);
            uint8_t val = 0x00u;
            switch (cmos_index_.load(std::memory_order_relaxed)) {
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
            data = val;
        }
        return;
    }

    // Minimal ACPI PM1a_EVT_BLK (0x0600..0x0603) and PM1a_CNT_BLK (0x0604..0x0605):
    // report no pending PM1 events (0) and SCI_EN=1 on PM1a_CNT so ACPICA sees ACPI mode active.
    // Trap SLP_EN (bit 13 = 0x2000) writes to PM1a_CNT as clean guest ACPI poweroff.
    if (port >= 0x0600u && port <= 0x0605u) {
        if (!is_write) {
            data = (port == 0x0604u) ? 0x0001u : 0x0000u;
        } else if (port == 0x0604u && (data & (1u << 13)) != 0u) {
            if (on_poweroff_) {
                on_poweroff_();
            }
        }
        return;
    }

    // x86 PCI/ACPI Reset Control Register (0xCF9): bit 2 (0x04, e.g. 0x06/0x0E) triggers CPU reset.
    if (port == 0x0CF9u) {
        if (!is_write) {
            data = 0x00u;
        } else if ((data & 0x04u) != 0u) {
            if (on_reboot_) {
                on_reboot_();
            }
        }
        return;
    }

    // Legacy 8042 keyboard controller command port (0x64): command 0xFE triggers CPU reset.
    if (port == 0x0064u && is_write && (data & 0xFFu) == 0xFEu) {
        if (on_reboot_) {
            on_reboot_();
        }
        return;
    }

    // Safely ignore benign legacy x86 ports (0x80, 0x61, 0xCF8/0xCFC, COM2, etc.).
    if (!is_write) {
        switch (access_size) {
        case 1:
            data = 0xFFu;
            break;
        case 2:
            data = 0xFFFFu;
            break;
        default:
            data = 0xFFFFFFFFu;
            break;
        }
    }
}

void IoBus::dispatch_mmio(
    uint64_t gpa,
    bool is_write,
    uint16_t access_size,
    std::span<uint8_t, 8> data) noexcept {
    if (gpa >= QIV_GPA_BUS_MMIO && gpa < QIV_GPA_BUS_MMIO + 0x1000ULL) {
        const uint64_t offset = gpa - QIV_GPA_BUS_MMIO;
        if (qiv_bus_ != nullptr) {
            if (!is_write) {
                std::memset(data.data(), 0, data.size());
                if (access_size == 8u && offset + 8ULL <= 0x1000ULL) {
                    const uint32_t lo = qiv_bus_->read_mmio(offset);
                    const uint32_t hi = qiv_bus_->read_mmio(offset + 4ULL);
                    std::memcpy(data.data(), &lo, 4);
                    std::memcpy(data.data() + 4, &hi, 4);
                } else {
                    const uint32_t val = qiv_bus_->read_mmio(offset);
                    std::memcpy(data.data(), &val, sizeof(val));
                }
            } else {
                uint32_t val = 0;
                const size_t copy_bytes = std::min<size_t>(access_size, sizeof(val));
                std::memcpy(&val, data.data(), copy_bytes);
                qiv_bus_->write_mmio(offset, val);
                if (access_size == 8u && offset + 8ULL <= 0x1000ULL) {
                    uint32_t hi = 0;
                    std::memcpy(&hi, data.data() + 4, sizeof(hi));
                    qiv_bus_->write_mmio(offset + 4ULL, hi);
                }
            }
            return;
        }
    }

    if (gpa >= QIV_GPA_DOORBELL_BASE && gpa < QIV_GPA_DOORBELL_BASE + 0x1000ULL) {
        if (is_write && qiv_bus_ != nullptr) {
            qiv_bus_->signal_doorbell_mmio(gpa - QIV_GPA_DOORBELL_BASE);
        } else if (!is_write) {
            std::memset(data.data(), 0, data.size());
        }
        return;
    }

    if (gpa >= QIV_GPA_IOAPIC && gpa < QIV_GPA_IOAPIC + 0x1000ULL) {
        const uint64_t offset = gpa - QIV_GPA_IOAPIC;
        if (ioapic_ != nullptr) {
            if (!is_write) {
                const uint32_t val = ioapic_->read_mmio(offset);
                std::memset(data.data(), 0, data.size());
                std::memcpy(data.data(), &val, sizeof(val));
            } else {
                uint32_t val = 0;
                const size_t copy_bytes = std::min<size_t>(access_size, sizeof(val));
                std::memcpy(&val, data.data(), copy_bytes);
                ioapic_->write_mmio(offset, val);
            }
            return;
        }
    }

    // Unhandled MMIO reads return all-1s (standard unpopulated bus behavior); writes no-op.
    if (!is_write) {
        std::memset(data.data(), 0xFF, data.size());
    }
}

HRESULT CALLBACK IoBus::cb_io_port(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* io_access) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr || io_access == nullptr) {
        return E_INVALIDARG;
    }
    uint32_t data = io_access->Data;
    ctx->bus->dispatch_io_port(
        io_access->Port, io_access->Direction != 0, io_access->AccessSize, data);
    if (io_access->Direction == 0) {
        io_access->Data = data;
    }
    return S_OK;
}

HRESULT CALLBACK IoBus::cb_memory(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* mem_access) {
    auto* ctx = static_cast<VpEmulCtx*>(context);
    if (ctx == nullptr || ctx->bus == nullptr || mem_access == nullptr) {
        return E_INVALIDARG;
    }
    ctx->bus->dispatch_mmio(
        mem_access->GpaAddress,
        mem_access->Direction != 0,
        mem_access->AccessSize,
        std::span<uint8_t, 8>(mem_access->Data, 8));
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

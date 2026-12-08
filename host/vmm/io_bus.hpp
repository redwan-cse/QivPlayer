// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/ioapic.hpp"
#include "vmm/qiv_bus.hpp"
#include "vmm/serial_uart.hpp"
#include "vmm/whpx_partition.hpp"

#include <Windows.h>
#include <WinHvEmulation.h>
#include <WinHvPlatform.h>

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace qiv::vmm {

class IoBus {
public:
    IoBus() = default;
    ~IoBus();

    IoBus(IoBus&& other) noexcept;
    IoBus& operator=(IoBus&& other) noexcept;
    IoBus(const IoBus&) = delete;
    IoBus& operator=(const IoBus&) = delete;

    [[nodiscard]] static std::expected<IoBus, std::string> create(
        const WhpxPartition& partition,
        SerialUart16550* uart,
        VirtualIoApic* ioapic,
        QivBus* qiv_bus = nullptr);

    [[nodiscard]] HRESULT handle_io_exit(
        uint32_t vp_index,
        const WHV_VP_EXIT_CONTEXT& vp_ctx,
        const WHV_X64_IO_PORT_ACCESS_CONTEXT& io_ctx,
        WHV_EMULATOR_STATUS& status) noexcept;

    [[nodiscard]] HRESULT handle_mmio_exit(
        uint32_t vp_index,
        const WHV_VP_EXIT_CONTEXT& vp_ctx,
        const WHV_MEMORY_ACCESS_CONTEXT& mmio_ctx,
        WHV_EMULATOR_STATUS& status) noexcept;

    // Direct bus dispatch helpers invoked by WinHvEmulation callbacks and unit tests.
    void dispatch_io_port(uint16_t port, bool is_write, uint16_t access_size, uint32_t& data) noexcept;
    void dispatch_mmio(uint64_t gpa, bool is_write, uint16_t access_size, std::span<uint8_t, 8> data) noexcept;

    void set_power_callbacks(
        std::function<void()> on_reboot,
        std::function<void()> on_poweroff) noexcept;

private:
    struct VpEmulCtx {
        IoBus* bus = nullptr;
        uint32_t vp_index = 0;
    };

    static HRESULT CALLBACK cb_io_port(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* io_access);
    static HRESULT CALLBACK cb_memory(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* mem_access);
    static HRESULT CALLBACK cb_get_regs(
        VOID* context,
        const WHV_REGISTER_NAME* names,
        UINT32 count,
        WHV_REGISTER_VALUE* values);
    static HRESULT CALLBACK cb_set_regs(
        VOID* context,
        const WHV_REGISTER_NAME* names,
        UINT32 count,
        const WHV_REGISTER_VALUE* values);
    static HRESULT CALLBACK cb_translate_gva(
        VOID* context,
        WHV_GUEST_VIRTUAL_ADDRESS gva,
        WHV_TRANSLATE_GVA_FLAGS flags,
        WHV_TRANSLATE_GVA_RESULT_CODE* result_code,
        WHV_GUEST_PHYSICAL_ADDRESS* gpa);

    void reset() noexcept;

    WHV_PARTITION_HANDLE partition_ = nullptr;
    SerialUart16550* uart_ = nullptr;
    VirtualIoApic* ioapic_ = nullptr;
    QivBus* qiv_bus_ = nullptr;
    std::vector<WHV_EMULATOR_HANDLE> emulators_;
    std::atomic<uint8_t> cmos_index_{0};
    std::function<void()> on_reboot_;
    std::function<void()> on_poweroff_;
};

} // namespace qiv::vmm

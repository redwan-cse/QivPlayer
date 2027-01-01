// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include "vmm/acpi_tables.hpp"
#include "vmm/boot_memory.hpp"
#include "vmm/io_bus.hpp"
#include "vmm/ioapic.hpp"
#include "vmm/linux_boot_loader.hpp"
#include "vmm/serial_uart.hpp"
#include "vmm/slab_allocator.hpp"
#include "vmm/vm.hpp"
#include "vmm/whpx_partition.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

TEST_CASE("SerialUart16550 supports TX, DLAB divisor, RX FIFO with IRQ, and 16550A loopback", "[vmm][uart]") {
    std::string tx_out;
    int irq_count = 0;

    qiv::vmm::SerialUart16550 uart(
        [&](uint8_t ch) { tx_out.push_back(static_cast<char>(ch)); },
        [&]() { ++irq_count; });

    // Idle LSR reports THRE | TEMT (0x60) and no Data Ready.
    REQUIRE(uart.read_port(5) == 0x60u);

    // Write "OK\n" to THR (offset 0).
    uart.write_port(0, 'O');
    uart.write_port(0, 'K');
    uart.write_port(0, '\n');
    REQUIRE(tx_out == "OK\n");

    // Configure DLAB baud divisor (DLL/DLM), clear DLAB, enable FIFO & RDA interrupt.
    uart.write_port(3, 0x80u); // LCR: DLAB=1
    uart.write_port(0, 0x01u); // DLL = 1 (115200 baud)
    uart.write_port(1, 0x00u); // DLM = 0
    REQUIRE(uart.read_port(0) == 0x01u);
    REQUIRE(uart.read_port(1) == 0x00u);
    uart.write_port(3, 0x03u); // LCR: 8N1, DLAB=0
    uart.write_port(2, 0x07u); // FCR: enable + clear FIFOs
    REQUIRE((uart.read_port(2) & 0xC0u) == 0xC0u); // 16550A FIFO enabled bits

    // With MCR OUT2 (bit 3) cleared, IIR reflects pending RDA interrupt but external irq_cb is gated.
    uart.write_port(4, 0x03u); // DTR | RTS, OUT2 = 0
    uart.write_port(1, 0x01u); // IER: enable Received Data Available (RDA)
    const int irqs_before_rx = irq_count;
    const std::array<uint8_t, 2> rx_bytes{'h', 'i'};
    uart.enqueue_rx(rx_bytes);

    REQUIRE(irq_count == irqs_before_rx);          // Gated while OUT2=0
    REQUIRE((uart.read_port(5) & 0x01u) == 0x01u); // LSR Data Ready
    REQUIRE((uart.read_port(2) & 0x0Fu) == 0x04u); // IIR RDA pending

    // Raising MCR OUT2 (0 -> 1) immediately asserts the pending interrupt line.
    uart.write_port(4, 0x0Bu); // DTR | RTS | OUT2
    REQUIRE(irq_count == irqs_before_rx + 1);
    REQUIRE(uart.read_port(0) == 'h');
    REQUIRE(uart.read_port(0) == 'i');
    REQUIRE((uart.read_port(5) & 0x01u) == 0x00u); // FIFO drained
    REQUIRE((uart.read_port(2) & 0x0Fu) == 0x01u); // No interrupt pending

    // THRE interrupt (IER=0x02): fires on enable, clears on IIR read, re-arms on THR write,
    // and FCR bit 2 (TX FIFO reset) clears pending THRE.
    const int irqs_before_thre = irq_count;
    uart.write_port(1, 0x02u); // Enable THRE
    REQUIRE(irq_count == irqs_before_thre + 1);
    REQUIRE((uart.read_port(2) & 0x0Fu) == 0x02u); // THRE pending (clears on read)
    REQUIRE((uart.read_port(2) & 0x0Fu) == 0x01u); // Cleared

    uart.write_port(0, '!'); // THR write re-arms THRE
    REQUIRE(irq_count == irqs_before_thre + 2);
    uart.write_port(2, 0x05u); // FCR: FIFO enable + bit 2 TX FIFO reset clears pending THRE
    REQUIRE((uart.read_port(2) & 0x0Fu) == 0x01u);
    uart.write_port(1, 0x00u); // Disable interrupts

    // Linux 8250 autoconfig loopback check (MCR bit 4 reflects RTS/DTR/OUT1/OUT2 into MSR).
    uart.write_port(4, 0x1Eu); // LOOP | OUT2 | OUT1 | RTS (DTR=0)
    REQUIRE((uart.read_port(6) & 0xF0u) == 0xD0u); // DCD|RI|CTS set, DSR clear
    uart.write_port(4, 0x0Bu); // Normal mode
}

TEST_CASE("VirtualIoApic stores 24 redirection entries and injects physical/logical vectors on raise_gsi", "[vmm][ioapic]") {
    struct InjectedIrq {
        uint32_t dest;
        uint32_t vector;
        bool level;
        bool logical_dest;
    };
    std::vector<InjectedIrq> injected;

    qiv::vmm::VirtualIoApic ioapic([&](uint32_t dest, uint32_t vector, bool level, bool logical_dest) {
        injected.push_back({dest, vector, level, logical_dest});
    });

    // IOAPICVER register (0x01) reports 24 pins (max_redir = 23) and version 0x11.
    ioapic.write_mmio(0x00, 0x01u);
    REQUIRE(ioapic.read_mmio(0x10) == ((23u << 16) | 0x11u));

    // GSI 4 starts masked; raising it must not inject.
    ioapic.raise_gsi(4);
    REQUIRE(injected.empty());

    // Program redirection entry 4 (regs 0x18 low, 0x19 high): unmasked, edge, physical, vector 0x34, APIC ID 0.
    ioapic.write_mmio(0x00, 0x10u + 4u * 2u);
    ioapic.write_mmio(0x10, 0x00000034u);
    ioapic.write_mmio(0x00, 0x10u + 4u * 2u + 1u);
    ioapic.write_mmio(0x10, 0x00000000u);

    // Read back both halves identically.
    ioapic.write_mmio(0x00, 0x10u + 4u * 2u);
    REQUIRE(ioapic.read_mmio(0x10) == 0x00000034u);
    ioapic.write_mmio(0x00, 0x10u + 4u * 2u + 1u);
    REQUIRE(ioapic.read_mmio(0x10) == 0x00000000u);

    ioapic.raise_gsi(4);
    REQUIRE(injected.size() == 1);
    REQUIRE(injected[0].dest == 0u);
    REQUIRE(injected[0].vector == 0x34u);
    REQUIRE(injected[0].level == false);
    REQUIRE(injected[0].logical_dest == false);

    // Program logical destination mode (bit 11 = 1) with destination mask 0x03 on entry 5.
    ioapic.write_mmio(0x00, 0x10u + 5u * 2u);
    ioapic.write_mmio(0x10, (1u << 11) | 0x35u);
    ioapic.write_mmio(0x00, 0x10u + 5u * 2u + 1u);
    ioapic.write_mmio(0x10, 0x03000000u);

    ioapic.raise_gsi(5);
    REQUIRE(injected.size() == 2);
    REQUIRE(injected[1].dest == 0x03u);
    REQUIRE(injected[1].vector == 0x35u);
    REQUIRE(injected[1].level == false);
    REQUIRE(injected[1].logical_dest == true);
}

namespace {

uint8_t acpi_checksum(std::span<const std::byte> bytes) {
    uint8_t sum = 0;
    for (std::byte b : bytes) {
        sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(b));
    }
    return sum;
}

template <typename T>
T read_le(std::span<const std::byte> buf, size_t offset) {
    T val{};
    std::memcpy(&val, buf.data() + offset, sizeof(T));
    return val;
}

} // namespace

TEST_CASE("write_minimal_acpi_tables emits checksummed RSDP, XSDT, FADT, and PCAT_COMPAT MADT for IOAPIC legacy IRQs", "[vmm][acpi]") {
    auto part = qiv::vmm::WhpxPartition::create({.vcpu_count = 4});
    REQUIRE(part.has_value());
    auto mem = qiv::vmm::SlabAllocator::create(*part, 128ULL << 20);
    REQUIRE(mem.has_value());
    REQUIRE(mem->commit_initial_ram(128ULL << 20).has_value());

    auto rsdp_res = qiv::vmm::write_minimal_acpi_tables(*mem, 4);
    INFO((rsdp_res.has_value() ? std::string("OK") : rsdp_res.error()));
    REQUIRE(rsdp_res.has_value());
    REQUIRE(*rsdp_res == QIV_GPA_ACPI_RSDP);

    std::array<std::byte, 36> rsdp{};
    REQUIRE(mem->read_gpa(QIV_GPA_ACPI_RSDP, rsdp));
    REQUIRE(std::memcmp(rsdp.data(), "RSD PTR ", 8) == 0);
    REQUIRE(acpi_checksum(std::span<const std::byte>(rsdp).first(20)) == 0);
    REQUIRE(acpi_checksum(rsdp) == 0);

    const uint64_t xsdt_gpa = read_le<uint64_t>(rsdp, 24);
    std::array<std::byte, 52> xsdt{};
    REQUIRE(mem->read_gpa(xsdt_gpa, xsdt));
    REQUIRE(std::memcmp(xsdt.data(), "XSDT", 4) == 0);
    const uint32_t xsdt_len = read_le<uint32_t>(xsdt, 4);
    REQUIRE(xsdt_len == 52u);
    REQUIRE(acpi_checksum(xsdt) == 0);

    const uint64_t fadt_gpa = read_le<uint64_t>(xsdt, 36);
    const uint64_t madt_gpa = read_le<uint64_t>(xsdt, 44);

    // Verify FADT signature, checksum, non-HW-reduced flags (required so Linux maps
    // IOAPIC GSI 0..15 1:1 as IOAPIC_DOMAIN_LEGACY for COM1 IRQ 4), and SCI IRQ 9.
    std::array<std::byte, 36> fadt_hdr{};
    REQUIRE(mem->read_gpa(fadt_gpa, fadt_hdr));
    REQUIRE(std::memcmp(fadt_hdr.data(), "FACP", 4) == 0);
    const uint32_t fadt_len = read_le<uint32_t>(fadt_hdr, 4);
    REQUIRE(fadt_len >= 276u);
    std::vector<std::byte> fadt(fadt_len);
    REQUIRE(mem->read_gpa(fadt_gpa, fadt));
    REQUIRE(acpi_checksum(fadt) == 0);
    REQUIRE(read_le<uint16_t>(fadt, 46) == 9u);                 // SCI_INT = 9 (does not collide with IRQ 0/4)
    REQUIRE((read_le<uint32_t>(fadt, 112) & (1u << 20)) == 0u); // HW_REDUCED_ACPI must be 0
    REQUIRE((read_le<uint32_t>(fadt, 112) & (1u << 10)) != 0u); // RESET_REG_SUP must be 1
    REQUIRE(static_cast<uint8_t>(fadt[116]) == 1u);             // RESET_REG GAS AddressSpace = SystemIO
    REQUIRE(read_le<uint64_t>(fadt, 120) == 0x0CF9ULL);         // RESET_REG I/O port 0xCF9
    REQUIRE(static_cast<uint8_t>(fadt[128]) == 0x06u);          // RESET_VALUE = 0x06
    REQUIRE(read_le<uint32_t>(fadt, 64) == 0x0604u);            // PM1a_CNT_BLK = 0x0604

    // Verify MADT signature, checksum, PCAT_COMPAT=1, 4 Local APICs (0..3), and 1 IOAPIC at 0xFEC00000.
    std::array<std::byte, 44> madt_hdr{};
    REQUIRE(mem->read_gpa(madt_gpa, madt_hdr));
    REQUIRE(std::memcmp(madt_hdr.data(), "APIC", 4) == 0);
    const uint32_t madt_len = read_le<uint32_t>(madt_hdr, 4);
    std::vector<std::byte> madt(madt_len);
    REQUIRE(mem->read_gpa(madt_gpa, madt));
    REQUIRE(acpi_checksum(madt) == 0);
    REQUIRE(read_le<uint32_t>(madt, 36) == QIV_GPA_LAPIC);
    REQUIRE(read_le<uint32_t>(madt, 40) == 1u); // PCAT_COMPAT=1 keeps nr_legacy_irqs()==16 without 8259A probing

    int lapic_count = 0;
    int ioapic_count = 0;
    bool found_iso_irq0_gsi2 = false;
    bool found_iso_irq4_gsi4 = false;
    size_t pos = 44;
    while (pos + 2 <= madt.size()) {
        const uint8_t type = static_cast<uint8_t>(madt[pos]);
        const uint8_t len = static_cast<uint8_t>(madt[pos + 1]);
        REQUIRE(len >= 2);
        if (type == 0) {
            REQUIRE(static_cast<uint8_t>(madt[pos + 3]) == static_cast<uint8_t>(lapic_count));
            ++lapic_count;
        } else if (type == 1) {
            REQUIRE(read_le<uint32_t>(madt, pos + 4) == QIV_GPA_IOAPIC);
            ++ioapic_count;
        } else if (type == 2) {
            REQUIRE(len == 10u);
            const uint8_t bus = static_cast<uint8_t>(madt[pos + 2]);
            const uint8_t src_irq = static_cast<uint8_t>(madt[pos + 3]);
            const uint32_t gsi = read_le<uint32_t>(madt, pos + 4);
            const uint16_t flags = read_le<uint16_t>(madt, pos + 8);
            REQUIRE(bus == 0u); // ISA
            if (src_irq == 0u && gsi == 2u) {
                found_iso_irq0_gsi2 = true;
            } else if (src_irq == 4u && gsi == 4u && flags == 0x05u) {
                found_iso_irq4_gsi4 = true;
            }
        }
        pos += len;
    }
    REQUIRE(lapic_count == 4);
    REQUIRE(ioapic_count == 1);
    REQUIRE(found_iso_irq0_gsi2);
    REQUIRE(found_iso_irq4_gsi4);
}

TEST_CASE("IoBus dispatches COM1, CMOS RTC, ACPI PM1a, benign legacy ports, and AccessSize-clamped IOAPIC MMIO", "[vmm][iobus]") {
    auto part_res = qiv::vmm::WhpxPartition::create({.vcpu_count = 1});
    REQUIRE(part_res.has_value());

    std::string tx_out;
    qiv::vmm::SerialUart16550 uart([&](uint8_t c) { tx_out.push_back(static_cast<char>(c)); }, {});
    qiv::vmm::VirtualIoApic ioapic([](uint32_t, uint32_t, bool, bool) {});

    auto bus_res = qiv::vmm::IoBus::create(*part_res, &uart, &ioapic);
    REQUIRE(bus_res.has_value());
    auto bus = std::move(*bus_res);

    // 1. COM1 TX write through IoBus.
    uint32_t data = 'Z';
    bus.dispatch_io_port(0x3F8u, true, 1, data);
    REQUIRE(tx_out == "Z");

    // 2. CMOS RTC (0x70/0x71): reg 0x0A UIP=0, reg 0x0D VRT=0x80, reg 0x08 month in valid BCD 0x01..0x12.
    data = 0x0Au;
    bus.dispatch_io_port(0x70u, true, 1, data);
    bus.dispatch_io_port(0x71u, false, 1, data);
    REQUIRE((data & 0x80u) == 0u); // UIP bit clear
    REQUIRE((data & 0xFFu) == 0x26u);

    data = 0x0Du;
    bus.dispatch_io_port(0x70u, true, 1, data);
    bus.dispatch_io_port(0x71u, false, 1, data);
    REQUIRE((data & 0xFFu) == 0x80u); // Valid RAM and time

    data = 0x08u;
    bus.dispatch_io_port(0x70u, true, 1, data);
    bus.dispatch_io_port(0x71u, false, 1, data);
    const uint8_t month_bcd = static_cast<uint8_t>(data & 0xFFu);
    const uint8_t month = static_cast<uint8_t>(((month_bcd >> 4) * 10u) + (month_bcd & 0x0Fu));
    REQUIRE(month >= 1u);
    REQUIRE(month <= 12u);

    // 3. ACPI PM1a_EVT_BLK (0x0600 -> 0) and PM1a_CNT_BLK (0x0604 -> SCI_EN=1).
    data = 0xDEADu;
    bus.dispatch_io_port(0x0600u, false, 2, data);
    REQUIRE(data == 0x0000u);
    bus.dispatch_io_port(0x0604u, false, 2, data);
    REQUIRE(data == 0x0001u);

    // 4. Benign legacy ports return all-1s matching access width (1/2/4 bytes).
    data = 0;
    bus.dispatch_io_port(0x80u, false, 1, data);
    REQUIRE(data == 0xFFu);
    bus.dispatch_io_port(0x61u, false, 2, data);
    REQUIRE(data == 0xFFFFu);
    bus.dispatch_io_port(0xCF8u, false, 4, data);
    REQUIRE(data == 0xFFFFFFFFu);

    // 5. AccessSize-clamped IOAPIC MMIO write: upper garbage bytes beyond AccessSize=1 must not leak.
    std::array<uint8_t, 8> mmio_buf = {0x01u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0xEEu, 0xFFu, 0x11u};
    bus.dispatch_mmio(QIV_GPA_IOAPIC + 0x00u, true, 1, mmio_buf); // Select IOAPICVER (0x01)
    mmio_buf.fill(0);
    bus.dispatch_mmio(QIV_GPA_IOAPIC + 0x10u, false, 4, mmio_buf);
    uint32_t ver = 0;
    std::memcpy(&ver, mmio_buf.data(), sizeof(ver));
    REQUIRE(ver == ((23u << 16) | 0x11u));
}

TEST_CASE("load_linux_64bit rejects corrupt bzImage and configures boot_params, E820, GDT, and identity paging", "[vmm][boot]") {
    auto part = qiv::vmm::WhpxPartition::create({.vcpu_count = 2});
    REQUIRE(part.has_value());
    auto mem = qiv::vmm::SlabAllocator::create(*part, 256ULL << 20);
    REQUIRE(mem.has_value());
    REQUIRE(mem->commit_initial_ram(256ULL << 20).has_value());

    // 1. Corrupt/truncated bzImage missing "HdrS" magic must be rejected cleanly.
    std::vector<std::byte> bad_img(1024, std::byte{0});
    auto bad_res = qiv::vmm::load_linux_64bit_from_bytes(
        *mem, bad_img, {}, "console=ttyS0", 2, 256ULL << 20);
    REQUIRE_FALSE(bad_res.has_value());

    // 1b. Tiny payload (<= 0x200 bytes) must be rejected so startup_64 (+0x200) stays in bounds.
    constexpr uint8_t kSetupSects = 4;
    constexpr size_t kPayloadOffset = (kSetupSects + 1) * 512;
    {
        std::vector<std::byte> tiny(kPayloadOffset + 0x100, std::byte{0});
        tiny[0x01F1] = static_cast<std::byte>(kSetupSects);
        tiny[0x0201] = static_cast<std::byte>(0x66);
        const uint32_t hdrs = 0x53726448u;
        const uint16_t proto = 0x020Fu;
        std::memcpy(tiny.data() + 0x0202, &hdrs, sizeof(hdrs));
        std::memcpy(tiny.data() + 0x0206, &proto, sizeof(proto));
        tiny[0x0234] = static_cast<std::byte>(1);
        REQUIRE_FALSE(qiv::vmm::load_linux_64bit_from_bytes(
            *mem, tiny, {}, "console=ttyS0", 2, 256ULL << 20).has_value());
    }

    // 2. Valid synthetic bzImage (relocatable, protocol 2.15).
    std::vector<std::byte> synth(kPayloadOffset + 4096, std::byte{0});
    synth[0x01F1] = static_cast<std::byte>(kSetupSects);
    synth[0x0201] = static_cast<std::byte>(0x66); // jump offset covering up to 0x268
    const uint32_t hdrs = 0x53726448u;            // "HdrS"
    const uint16_t proto = 0x020Fu;               // 2.15
    std::memcpy(synth.data() + 0x0202, &hdrs, sizeof(hdrs));
    std::memcpy(synth.data() + 0x0206, &proto, sizeof(proto));
    synth[0x0234] = static_cast<std::byte>(1);    // relocatable_kernel = 1
    synth[kPayloadOffset + 0x200] = static_cast<std::byte>(0x90); // NOP at startup_64

    // Over-length cmdline (>= 2048 bytes) must be rejected instead of silently truncated.
    REQUIRE_FALSE(qiv::vmm::load_linux_64bit_from_bytes(
        *mem, synth, {}, std::string(2048, 'a'), 2, 256ULL << 20).has_value());

    // Kernel payload overlapping initramfs at 0x0400_0000 (>48 MiB) must be rejected.
    {
        std::vector<std::byte> huge_kernel(kPayloadOffset + (49ULL << 20), std::byte{0});
        std::memcpy(huge_kernel.data(), synth.data(), kPayloadOffset + 0x201);
        std::vector<std::byte> one_byte_rd(1, std::byte{0x11});
        REQUIRE_FALSE(qiv::vmm::load_linux_64bit_from_bytes(
            *mem, huge_kernel, one_byte_rd, "console=ttyS0", 2, 256ULL << 20).has_value());
    }

    std::vector<std::byte> fake_initrd(512, std::byte{0x42});
    auto res = qiv::vmm::load_linux_64bit_from_bytes(
        *mem, synth, fake_initrd, "console=ttyS0 quiet", 2, 256ULL << 20);
    INFO((res.has_value() ? std::string("OK") : res.error()));
    REQUIRE(res.has_value());
    REQUIRE(res->kernel_load_gpa == QIV_GPA_KERNEL_PREF);
    REQUIRE(res->entry_rip == QIV_GPA_KERNEL_PREF + 0x200ULL);
    REQUIRE(res->cr3_gpa == QIV_GPA_PAGE_TABLES);
    REQUIRE(res->boot_params_gpa == QIV_GPA_BOOT_PARAMS);

    // Verify boot_params at 0x7000: acpi_rsdp_addr, cmd_line_ptr, ramdisk, and E820 low RAM.
    std::array<std::byte, 4096> bp{};
    REQUIRE(mem->read_gpa(QIV_GPA_BOOT_PARAMS, bp));
    REQUIRE(read_le<uint64_t>(bp, 0x0070) == QIV_GPA_ACPI_RSDP);
    REQUIRE(read_le<uint32_t>(bp, 0x0218) == QIV_GPA_INITRAMFS);
    REQUIRE(read_le<uint32_t>(bp, 0x021C) == 512u);
    REQUIRE(read_le<uint32_t>(bp, 0x0228) == QIV_GPA_CMDLINE);

    const uint8_t e820_count = static_cast<uint8_t>(bp[0x01E8]);
    REQUIRE(e820_count >= 3);
    // Entry 0 keeps low RAM (<0x9FC00) usable for SMP AP trampoline (Review Focus #4).
    REQUIRE(read_le<uint64_t>(bp, 0x02D0) == 0ULL);
    REQUIRE(read_le<uint64_t>(bp, 0x02D8) == 0x9FC00ULL);
    REQUIRE(read_le<uint32_t>(bp, 0x02E0) == 1u);

    // Verify 4-level identity page tables at 0x9000..0xEFFF (2 MiB huge pages).
    std::array<std::byte, 8> pml4_e0{};
    REQUIRE(mem->read_gpa(QIV_GPA_PAGE_TABLES, pml4_e0));
    REQUIRE(read_le<uint64_t>(pml4_e0, 0) == ((QIV_GPA_PAGE_TABLES + 0x1000ULL) | 0x03ULL));

    std::array<std::byte, 8> pd0_e0{};
    REQUIRE(mem->read_gpa(QIV_GPA_PAGE_TABLES + 0x2000ULL, pd0_e0));
    REQUIRE(read_le<uint64_t>(pd0_e0, 0) == 0x0000000000000083ULL); // Present|RW|PS(2MiB)

    // 3. Also test loading the real Phase 0 staged build/guest/bzImage if present.
    const std::filesystem::path real_bz = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::filesystem::path real_initrd = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "initramfs.cpio.gz";
    if (std::filesystem::exists(real_bz) && std::filesystem::exists(real_initrd)) {
        qiv::vmm::LinuxBootConfig cfg{};
        cfg.bzimage_path = real_bz;
        cfg.initramfs_path = real_initrd;
        cfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
        cfg.vcpu_count = 2;
        cfg.committed_ram_bytes = 256ULL << 20;
        auto real_res = qiv::vmm::load_linux_64bit(*mem, cfg);
        INFO((real_res.has_value() ? std::string("OK") : real_res.error()));
        REQUIRE(real_res.has_value());
        REQUIRE(real_res->entry_rip == QIV_GPA_KERNEL_PREF + 0x200ULL);
    }
}

TEST_CASE("IoBus traps x86 0x64/0xCF9 guest reboot and ACPI PM1a 0x604 poweroff cleanly", "[vmm][acpi][uart]") {
    qiv::vmm::IoBus bus;
    int reboot_hits = 0;
    int poweroff_hits = 0;
    bus.set_power_callbacks(
        [&]() { ++reboot_hits; },
        [&]() { ++poweroff_hits; });

    // Unrelated writes must not trigger reboot/poweroff.
    uint32_t val = 0x02u;
    bus.dispatch_io_port(0x0CF9u, true, 1u, val);
    val = 0x00u;
    bus.dispatch_io_port(0x0064u, true, 1u, val);
    val = 0x0001u;
    bus.dispatch_io_port(0x0604u, true, 2u, val);
    REQUIRE(reboot_hits == 0);
    REQUIRE(poweroff_hits == 0);

    // 0x64 write 0xFE -> keyboard controller CPU reset.
    val = 0xFEu;
    bus.dispatch_io_port(0x0064u, true, 1u, val);
    REQUIRE(reboot_hits == 1);

    // 0xCF9 write 0x06 (hard reset) and 0x0E (full reset) -> reboot.
    val = 0x06u;
    bus.dispatch_io_port(0x0CF9u, true, 1u, val);
    val = 0x0Eu;
    bus.dispatch_io_port(0x0CF9u, true, 1u, val);
    REQUIRE(reboot_hits == 3);

    // 0x604 write SLP_EN (bit 13 = 0x2000) -> ACPI poweroff.
    val = 0x2000u;
    bus.dispatch_io_port(0x0604u, true, 2u, val);
    REQUIRE(poweroff_hits == 1);
}

TEST_CASE("BootMemory loads ACPI and Linux bootstrap tables without WHPX", "[vmm][boot_memory][phase7b8]") {
    struct RamBuf {
        std::vector<std::byte> bytes;
        static bool write(void* ctx, uint64_t gpa, std::span<const std::byte> data) noexcept {
            auto* self = static_cast<RamBuf*>(ctx);
            if (self == nullptr || gpa > self->bytes.size() || data.size() > (self->bytes.size() - gpa)) {
                return false;
            }
            if (!data.empty()) {
                std::memcpy(self->bytes.data() + gpa, data.data(), data.size());
            }
            return true;
        }
    };

    RamBuf ram{std::vector<std::byte>(16ULL << 20, std::byte{0})};
    qiv::vmm::BootMemory mem(&ram, &RamBuf::write);
    REQUIRE(mem.valid());

    qiv::vmm::BootMemory invalid_mem(nullptr, nullptr);
    REQUIRE_FALSE(invalid_mem.valid());
    const std::array<std::byte, 1> one{std::byte{0xAA}};
    REQUIRE_FALSE(invalid_mem.write_gpa(0ULL, one));

    const auto rsdp_res = qiv::vmm::write_minimal_acpi_tables(mem, 2u);
    INFO((rsdp_res.has_value() ? std::string("OK") : rsdp_res.error()));
    REQUIRE(rsdp_res.has_value());
    REQUIRE(*rsdp_res == QIV_GPA_ACPI_RSDP);

    const std::span<const std::byte> rsdp(ram.bytes.data() + QIV_GPA_ACPI_RSDP, 36u);
    REQUIRE(std::memcmp(rsdp.data(), "RSD PTR ", 8) == 0);
    REQUIRE(acpi_checksum(rsdp.first(20u)) == 0);
    REQUIRE(acpi_checksum(rsdp) == 0);

    const auto gdt_res = qiv::vmm::write_long_mode_bootstrap_tables(mem);
    INFO((gdt_res.has_value() ? std::string("OK") : gdt_res.error()));
    REQUIRE(gdt_res.has_value());
    REQUIRE(*gdt_res == 47u);

    const std::span<const std::byte> gdt(ram.bytes.data() + QIV_GPA_GDT, 48u);
    REQUIRE(read_le<uint64_t>(gdt, 16u) == 0x00AF9A000000FFFFULL); // __BOOT_CS
    REQUIRE(read_le<uint64_t>(gdt, 24u) == 0x00CF92000000FFFFULL); // __BOOT_DS

    const std::span<const std::byte> pml4(ram.bytes.data() + QIV_GPA_PAGE_TABLES, 8u);
    REQUIRE(read_le<uint64_t>(pml4, 0u) == ((QIV_GPA_PAGE_TABLES + 0x1000ULL) | 0x03ULL));

    const std::span<const std::byte> pdpt(ram.bytes.data() + QIV_GPA_PAGE_TABLES + 0x1000ULL, 32u);
    REQUIRE(read_le<uint64_t>(pdpt, 0u) == ((QIV_GPA_PAGE_TABLES + 0x2000ULL) | 0x03ULL));
    REQUIRE(read_le<uint64_t>(pdpt, 24u) == ((QIV_GPA_PAGE_TABLES + 0x5000ULL) | 0x03ULL));

    // Verify overflow-safe initramfs window ceiling: min(committed_ram_bytes, 3 GiB) - 64 MiB.
    constexpr uint8_t kSetupSects = 4;
    constexpr size_t kPayloadOffset = (kSetupSects + 1) * 512;
    std::vector<std::byte> synth(kPayloadOffset + 4096, std::byte{0});
    synth[0x01F1] = static_cast<std::byte>(kSetupSects);
    synth[0x0201] = static_cast<std::byte>(0x66);
    const uint32_t hdrs = 0x53726448u;
    const uint16_t proto = 0x020Fu;
    std::memcpy(synth.data() + 0x0202, &hdrs, sizeof(hdrs));
    std::memcpy(synth.data() + 0x0206, &proto, sizeof(proto));
    synth[0x0234] = static_cast<std::byte>(1);
    synth[kPayloadOffset + 0x200] = static_cast<std::byte>(0x90);

    // At exactly 64 MiB committed RAM, even a 1-byte initramfs must be rejected.
    REQUIRE_FALSE(qiv::vmm::load_linux_64bit_from_bytes(
        mem, synth, one, "console=ttyS0", 2u, 64ULL << 20).has_value());

    // At 64 MiB + 4096 bytes committed RAM, a 4097-byte initramfs (1 byte too large) must be rejected.
    std::vector<std::byte> too_big_initrd(4097u, std::byte{0x42});
    REQUIRE_FALSE(qiv::vmm::load_linux_64bit_from_bytes(
        mem, synth, too_big_initrd, "console=ttyS0", 2u, (64ULL << 20) + 4096ULL).has_value());
}

TEST_CASE("Vm::create_and_load invokes verified_loader without opening disk paths", "[vmm][hw][phase7b8]") {
    struct StubLoader final : qiv::vmm::VerifiedLoader {
        bool called = false;
        bool mem_valid = false;
        std::expected<qiv::vmm::LinuxBootResult, std::string> load(qiv::vmm::BootMemory mem) override {
            called = true;
            mem_valid = mem.valid();
            return std::unexpected("stub-verified-loader-invoked");
        }
    };

    StubLoader loader;
    qiv::vmm::VmConfig cfg{};
    cfg.bzimage_path = "Z:/nonexistent/should_never_be_opened_bzImage";
    cfg.initramfs_path = "Z:/nonexistent/should_never_be_opened_initramfs";
    cfg.vcpu_count = 1;
    cfg.initial_ram_bytes = 64ULL << 20;
    cfg.max_ram_bytes = 64ULL << 20;
    cfg.verified_loader = &loader;

    auto vm_res = qiv::vmm::Vm::create_and_load(cfg);
    REQUIRE_FALSE(vm_res.has_value());
    REQUIRE(loader.called);
    REQUIRE(loader.mem_valid);
    REQUIRE(vm_res.error() == "stub-verified-loader-invoked");
}

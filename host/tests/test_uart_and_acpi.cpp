#include <catch2/catch_test_macros.hpp>

#include "vmm/ioapic.hpp"
#include "vmm/serial_uart.hpp"

#include <array>
#include <cstdint>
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

    uart.write_port(1, 0x01u); // IER: enable Received Data Available (RDA)
    const int irqs_before_rx = irq_count;
    const std::array<uint8_t, 2> rx_bytes{'h', 'i'};
    uart.enqueue_rx(rx_bytes);

    REQUIRE(irq_count > irqs_before_rx);
    REQUIRE((uart.read_port(5) & 0x01u) == 0x01u); // LSR Data Ready
    REQUIRE((uart.read_port(2) & 0x0Fu) == 0x04u); // IIR RDA pending
    REQUIRE(uart.read_port(0) == 'h');
    REQUIRE(uart.read_port(0) == 'i');
    REQUIRE((uart.read_port(5) & 0x01u) == 0x00u); // FIFO drained

    // Linux 8250 autoconfig loopback check (MCR bit 4 reflects RTS/DTR/OUT1/OUT2 into MSR).
    uart.write_port(4, 0x1Eu); // LOOP | OUT2 | OUT1 | RTS (DTR=0)
    REQUIRE((uart.read_port(6) & 0xF0u) == 0xD0u); // DCD|RI|CTS set, DSR clear
    uart.write_port(4, 0x0Bu); // Normal mode
}

TEST_CASE("VirtualIoApic stores 24 redirection entries and injects configured vectors on raise_gsi", "[vmm][ioapic]") {
    struct InjectedIrq {
        uint32_t apic_id;
        uint32_t vector;
        bool level;
    };
    std::vector<InjectedIrq> injected;

    qiv::vmm::VirtualIoApic ioapic([&](uint32_t apic_id, uint32_t vector, bool level) {
        injected.push_back({apic_id, vector, level});
    });

    // IOAPICVER register (0x01) reports 24 pins (max_redir = 23) and version 0x11.
    ioapic.write_mmio(0x00, 0x01u);
    REQUIRE(ioapic.read_mmio(0x10) == ((23u << 16) | 0x11u));

    // GSI 4 starts masked; raising it must not inject.
    ioapic.raise_gsi(4);
    REQUIRE(injected.empty());

    // Program redirection entry 4 (regs 0x18 low, 0x19 high): unmasked, edge, vector 0x34, APIC ID 0.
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
    REQUIRE(injected[0].apic_id == 0u);
    REQUIRE(injected[0].vector == 0x34u);
    REQUIRE(injected[0].level == false);
}

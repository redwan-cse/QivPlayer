// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/acpi_tables.hpp"

#include <qiv/abi/qiv_bus_abi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace qiv::vmm {

namespace {

constexpr uint64_t kRsdpGpa = QIV_GPA_ACPI_RSDP;
constexpr uint64_t kXsdtGpa = QIV_GPA_ACPI_RSDP + 0x0100ULL;
constexpr uint64_t kFadtGpa = QIV_GPA_ACPI_RSDP + 0x0200ULL;
constexpr uint64_t kDsdtGpa = QIV_GPA_ACPI_RSDP + 0x0380ULL;
constexpr uint64_t kMadtGpa = QIV_GPA_ACPI_RSDP + 0x0400ULL;

uint8_t compute_checksum(std::span<const uint8_t> data) noexcept {
    uint8_t sum = 0;
    for (uint8_t b : data) {
        sum = static_cast<uint8_t>(sum + b);
    }
    return static_cast<uint8_t>(0u - sum);
}

template <typename T>
void write_le(std::vector<uint8_t>& buf, size_t offset, T value) {
    std::memcpy(buf.data() + offset, &value, sizeof(T));
}

void init_sdt_header(
    std::vector<uint8_t>& table,
    const char sig[4],
    uint8_t revision,
    const char oem_table_id[8]) {
    std::memcpy(table.data() + 0, sig, 4);
    write_le<uint32_t>(table, 4, static_cast<uint32_t>(table.size()));
    table[8] = revision;
    table[9] = 0; // Checksum filled at finalize_sdt
    std::memcpy(table.data() + 10, "QIVVMM", 6);
    std::memcpy(table.data() + 16, oem_table_id, 8);
    write_le<uint32_t>(table, 24, 1u); // OEM revision
    std::memcpy(table.data() + 28, "QIVP", 4);
    write_le<uint32_t>(table, 32, 1u); // Creator revision
}

void finalize_sdt_checksum(std::vector<uint8_t>& table) noexcept {
    table[9] = 0;
    table[9] = compute_checksum(table);
}

bool write_bytes(BootMemory mem, uint64_t gpa, std::span<const uint8_t> data) noexcept {
    return mem.write_gpa(gpa, std::as_bytes(data));
}

} // namespace

std::expected<uint64_t, std::string> write_minimal_acpi_tables(
    BootMemory mem,
    uint32_t vcpu_count) {
    if (!mem.valid()) {
        return std::unexpected("write_minimal_acpi_tables: invalid BootMemory");
    }
    if (vcpu_count == 0 || vcpu_count > 64) {
        return std::unexpected("write_minimal_acpi_tables: vcpu_count must be between 1 and 64");
    }

    // 1. Minimal empty DSDT (36-byte header only) referenced by FADT.
    std::vector<uint8_t> dsdt(36, 0);
    init_sdt_header(dsdt, "DSDT", 2, "QIVDSDT ");
    finalize_sdt_checksum(dsdt);

    // 2. Minimal ACPI 6.x FADT (276 bytes).
    // Note: HW_REDUCED_ACPI (bit 20) is intentionally cleared so Linux does not force
    // null_legacy_pic (nr_legacy_irqs()==0), which would otherwise put IOAPIC0 into
    // IOAPIC_DOMAIN_DYNAMIC and prevent static COM1 serial8250 from binding Linux IRQ 4.
    std::vector<uint8_t> fadt(276, 0);
    init_sdt_header(fadt, "FACP", 6, "QIVFADT ");
    write_le<uint32_t>(fadt, 40, static_cast<uint32_t>(kDsdtGpa)); // DSDT (32-bit)
    write_le<uint16_t>(fadt, 46, 9u);                              // SCI_INT = 9 (avoid IRQ 0/4)
    write_le<uint32_t>(fadt, 56, 0x0600u);                         // PM1a_EVT_BLK
    write_le<uint32_t>(fadt, 64, 0x0604u);                         // PM1a_CNT_BLK
    fadt[88] = 4u;                                                 // PM1_EVT_LEN
    fadt[89] = 2u;                                                 // PM1_CNT_LEN
    write_le<uint16_t>(fadt, 109, 0u);                             // IAPC_BOOT_ARCH
    // WBINVD (0) | PROC_C1 (2) | PWR_BUTTON (4) | SLP_BUTTON (5) | FIX_RTC (6) | RESET_REG_SUP (10)
    write_le<uint32_t>(fadt, 112, (1u << 0) | (1u << 2) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 10));
    // RESET_REG (12-byte GAS at offset 116: SystemIO, 8-bit, byte access, port 0x0CF9) + RESET_VALUE (offset 128)
    fadt[116] = 1u;
    fadt[117] = 8u;
    fadt[118] = 0u;
    fadt[119] = 1u;
    write_le<uint64_t>(fadt, 120, 0x0CF9ULL);
    fadt[128] = 0x06u;
    fadt[131] = 4u;                                                // FADT minor version
    write_le<uint64_t>(fadt, 140, kDsdtGpa);                       // X_DSDT (64-bit)
    // X_PM1a_EVT_BLK (12-byte GAS at offset 148: SystemIO, 32-bit, word access, port 0x0600)
    fadt[148] = 1u;
    fadt[149] = 32u;
    fadt[150] = 0u;
    fadt[151] = 2u;
    write_le<uint64_t>(fadt, 152, 0x0600ULL);
    // X_PM1a_CNT_BLK (12-byte GAS at offset 172: SystemIO, 16-bit, word access, port 0x0604)
    fadt[172] = 1u;
    fadt[173] = 16u;
    fadt[174] = 0u;
    fadt[175] = 2u;
    write_le<uint64_t>(fadt, 176, 0x0604ULL);
    finalize_sdt_checksum(fadt);

    // 3. MADT ("APIC"): LAPICs 0..vcpu_count-1, 1 IOAPIC at 0xFEC00000, ISO IRQ0->GSI2 & IRQ4->GSI4.
    const size_t madt_size = 44u + (static_cast<size_t>(vcpu_count) * 8u) + 12u + 10u + 10u;
    std::vector<uint8_t> madt(madt_size, 0);
    init_sdt_header(madt, "APIC", 4, "QIVMADT ");
    write_le<uint32_t>(madt, 36, static_cast<uint32_t>(QIV_GPA_LAPIC));
    // PCAT_COMPAT (bit 0) tells Linux probe_8259A() to keep nr_legacy_irqs()==16 without
    // probing legacy 8259A hardware, enabling IOAPIC_DOMAIN_LEGACY 1:1 IRQ mapping.
    write_le<uint32_t>(madt, 40, 1u);

    size_t pos = 44;
    for (uint32_t vp = 0; vp < vcpu_count; ++vp) {
        madt[pos + 0] = 0u; // Type 0: Processor Local APIC
        madt[pos + 1] = 8u;
        madt[pos + 2] = static_cast<uint8_t>(vp); // ACPI Processor UID
        madt[pos + 3] = static_cast<uint8_t>(vp); // APIC ID
        write_le<uint32_t>(madt, pos + 4, 1u);    // Enabled
        pos += 8;
    }

    // Type 1: I/O APIC
    madt[pos + 0] = 1u;
    madt[pos + 1] = 12u;
    madt[pos + 2] = 0x10u; // IOAPIC ID (distinct from LAPIC IDs)
    madt[pos + 3] = 0u;
    write_le<uint32_t>(madt, pos + 4, static_cast<uint32_t>(QIV_GPA_IOAPIC));
    write_le<uint32_t>(madt, pos + 8, 0u); // Global System Interrupt Base = 0
    pos += 12;

    // Type 2: Interrupt Source Override (ISA IRQ 0 -> GSI 2)
    madt[pos + 0] = 2u;
    madt[pos + 1] = 10u;
    madt[pos + 2] = 0u; // Bus = ISA
    madt[pos + 3] = 0u; // Source = IRQ 0
    write_le<uint32_t>(madt, pos + 4, 2u);
    write_le<uint16_t>(madt, pos + 8, 0u);
    pos += 10;

    // Type 2: Interrupt Source Override (ISA IRQ 4 COM1 -> GSI 4, edge/active-high)
    madt[pos + 0] = 2u;
    madt[pos + 1] = 10u;
    madt[pos + 2] = 0u; // Bus = ISA
    madt[pos + 3] = 4u; // Source = IRQ 4
    write_le<uint32_t>(madt, pos + 4, 4u);
    write_le<uint16_t>(madt, pos + 8, 0x05u); // Polarity active-high (01) | Trigger edge (01<<2)

    finalize_sdt_checksum(madt);

    // 4. XSDT referencing FADT and MADT.
    std::vector<uint8_t> xsdt(36 + 2 * 8, 0);
    init_sdt_header(xsdt, "XSDT", 1, "QIVXSDT ");
    write_le<uint64_t>(xsdt, 36, kFadtGpa);
    write_le<uint64_t>(xsdt, 44, kMadtGpa);
    finalize_sdt_checksum(xsdt);

    // 5. RSDP v2 at QIV_GPA_ACPI_RSDP (36 bytes).
    std::vector<uint8_t> rsdp(36, 0);
    std::memcpy(rsdp.data() + 0, "RSD PTR ", 8);
    std::memcpy(rsdp.data() + 9, "QIVVMM", 6);
    rsdp[15] = 2u; // ACPI 2.0+
    write_le<uint32_t>(rsdp, 16, 0u);
    write_le<uint32_t>(rsdp, 20, 36u);
    write_le<uint64_t>(rsdp, 24, kXsdtGpa);
    rsdp[8] = compute_checksum(std::span<const uint8_t>(rsdp).first(20));
    rsdp[32] = compute_checksum(rsdp);

    if (!write_bytes(mem, kRsdpGpa, rsdp) ||
        !write_bytes(mem, kXsdtGpa, xsdt) ||
        !write_bytes(mem, kFadtGpa, fadt) ||
        !write_bytes(mem, kDsdtGpa, dsdt) ||
        !write_bytes(mem, kMadtGpa, madt)) {
        return std::unexpected("write_minimal_acpi_tables: failed writing ACPI tables into guest RAM");
    }

    return kRsdpGpa;
}

std::expected<uint64_t, std::string> write_minimal_acpi_tables(
    SlabAllocator& mem,
    uint32_t vcpu_count) {
    return write_minimal_acpi_tables(BootMemory(mem), vcpu_count);
}

} // namespace qiv::vmm

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/boot_memory.hpp"
#include "vmm/slab_allocator.hpp"

#include <cstdint>
#include <expected>
#include <string>

namespace qiv::vmm {

// Writes checksummed ACPI v2 RSDP, XSDT, FADT (+ minimal DSDT), and PCAT_COMPAT MADT
// at QIV_GPA_ACPI_RSDP (0x000E_0000). Returns the RSDP GPA on success.
[[nodiscard]] std::expected<uint64_t, std::string> write_minimal_acpi_tables(
    BootMemory mem,
    uint32_t vcpu_count);

[[nodiscard]] std::expected<uint64_t, std::string> write_minimal_acpi_tables(
    SlabAllocator& mem,
    uint32_t vcpu_count);

} // namespace qiv::vmm

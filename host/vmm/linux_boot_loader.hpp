// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_bus_abi.h>
#include "vmm/boot_memory.hpp"
#include "vmm/slab_allocator.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace qiv::vmm {

struct LinuxBootConfig {
    std::filesystem::path bzimage_path;
    std::filesystem::path initramfs_path;
    std::vector<std::byte> extra_initramfs_cpio;
    std::string cmdline;
    uint32_t vcpu_count = 2;
    uint64_t committed_ram_bytes = 256ULL << 20;
};

struct LinuxBootResult {
    uint64_t entry_rip = 0;
    uint64_t boot_params_gpa = QIV_GPA_BOOT_PARAMS;
    uint64_t cr3_gpa = QIV_GPA_PAGE_TABLES;
    uint64_t gdtr_base = QIV_GPA_GDT;
    uint16_t gdtr_limit = 0;
    uint64_t kernel_load_gpa = QIV_GPA_KERNEL_PREF;
};

// Seam for handing pre-verified kernel/initramfs bytes directly into Vm::create_and_load
// without re-opening paths on disk (eliminating verify-to-load TOCTOU).
struct VerifiedLoader {
    virtual ~VerifiedLoader() = default;
    [[nodiscard]] virtual std::expected<LinuxBootResult, std::string> load(BootMemory mem) = 0;
};

// Populates minimal GDT + 64-bit Busy TSS (0x1000/0x1100) and 4-level 2 MiB identity page
// tables (0x9000..0xEFFF) covering 0..4 GiB. Reusable by raw 64-bit guest smoke tests.
[[nodiscard]] std::expected<uint16_t, std::string> write_long_mode_bootstrap_tables(BootMemory mem);
[[nodiscard]] std::expected<uint16_t, std::string> write_long_mode_bootstrap_tables(SlabAllocator& mem);

[[nodiscard]] std::expected<LinuxBootResult, std::string> load_linux_64bit_from_bytes(
    BootMemory mem,
    std::span<const std::byte> bzimage,
    std::span<const std::byte> initramfs,
    const std::string& cmdline,
    uint32_t vcpu_count,
    uint64_t committed_ram_bytes);

[[nodiscard]] std::expected<LinuxBootResult, std::string> load_linux_64bit_from_bytes(
    SlabAllocator& mem,
    std::span<const std::byte> bzimage,
    std::span<const std::byte> initramfs,
    const std::string& cmdline,
    uint32_t vcpu_count,
    uint64_t committed_ram_bytes);

[[nodiscard]] std::expected<LinuxBootResult, std::string> load_linux_64bit(
    SlabAllocator& mem,
    const LinuxBootConfig& cfg);

} // namespace qiv::vmm

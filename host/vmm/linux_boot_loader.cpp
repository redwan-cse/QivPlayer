// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/linux_boot_loader.hpp"

#include "vmm/acpi_tables.hpp"
#include "vmm/adb_key_cpio.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

namespace qiv::vmm {

namespace {

static_assert(QIV_GPA_BOOT_PARAMS + 0x1000ULL <= QIV_GPA_CMDLINE,
              "boot_params must not overlap cmdline");
static_assert(QIV_GPA_CMDLINE + 0x1000ULL <= QIV_GPA_PAGE_TABLES,
              "cmdline must not overlap page tables");
static_assert(QIV_GPA_PAGE_TABLES + 6ULL * 0x1000ULL <= 0x0009FC00ULL,
              "page tables must stay below EBDA/ACPI reserved region");
static_assert(QIV_GPA_INITRAMFS == (64ULL << 20),
              "initramfs GPA expected at 64 MiB");
static_assert(QIV_GPA_LOW_RAM_LIMIT == (3ULL << 30),
              "low RAM ceiling expected at 3 GiB");

constexpr uint32_t kLinuxHeaderMagic = 0x53726448u; // "HdrS"
constexpr uint16_t kMinBootProtocol = 0x020Cu;      // 2.12+
constexpr uint64_t kLegacyKernelLoadGpa = 0x00100000ULL;
constexpr uint64_t kLowRamTop = 0x0009FC00ULL;
constexpr uint64_t kExtendedRamStart = 0x00100000ULL;

template <typename T>
T read_le(std::span<const std::byte> buf, size_t offset) noexcept {
    T val{};
    std::memcpy(&val, buf.data() + offset, sizeof(T));
    return val;
}

template <typename T>
void write_le(std::span<std::byte> buf, size_t offset, T val) noexcept {
    std::memcpy(buf.data() + offset, &val, sizeof(T));
}

std::expected<std::vector<std::byte>, std::string> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return std::unexpected("Unable to open file: " + path.string());
    }
    const std::streamsize sz = ifs.tellg();
    if (sz < 0) {
        return std::unexpected("Failed to determine file size: " + path.string());
    }
    std::vector<std::byte> buf(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(buf.data()), sz)) {
        return std::unexpected("Failed to read file bytes: " + path.string());
    }
    return buf;
}

} // namespace

std::expected<uint16_t, std::string> write_long_mode_bootstrap_tables(BootMemory mem) {
    if (!mem.valid()) {
        return std::unexpected("write_long_mode_bootstrap_tables: invalid BootMemory");
    }
    // 1. Minimal GDT at QIV_GPA_GDT (0x1000):
    //    0x00: Null
    //    0x08: Null/Reserved
    //    0x10: __BOOT_CS (64-bit code: L=1, D=0, P=1, DPL=0, S=1, Type=0xA)
    //    0x18: __BOOT_DS (flat R/W data: G=1, D/B=1, P=1, DPL=0, S=1, Type=0x2)
    //    0x20..0x2F: 16-byte 64-bit Busy TSS descriptor (base=QIV_GPA_TSS=0x1100, limit=0x67, type=0xB)
    constexpr uint64_t tss_base = QIV_GPA_TSS;
    constexpr uint64_t tss_limit = 0x67ULL; // 104 bytes - 1
    const uint64_t tss_desc_lo =
        (tss_limit & 0xFFFFULL) |
        ((tss_base & 0xFFFFFFULL) << 16) |
        (0x8BULL << 40) | // P=1, DPL=0, S=0, Type=0xB (64-bit Busy TSS)
        (((tss_limit >> 16) & 0xFULL) << 48) |
        (((tss_base >> 24) & 0xFFULL) << 56);
    const uint64_t tss_desc_hi = (tss_base >> 32);

    const std::array<uint64_t, 6> gdt = {
        0x0000000000000000ULL, // 0x00
        0x0000000000000000ULL, // 0x08
        0x00AF9A000000FFFFULL, // 0x10 __BOOT_CS
        0x00CF92000000FFFFULL, // 0x18 __BOOT_DS
        tss_desc_lo,           // 0x20 TSS low
        tss_desc_hi,           // 0x28 TSS high
    };

    if (!mem.write_gpa(QIV_GPA_GDT, std::as_bytes(std::span<const uint64_t>(gdt)))) {
        return std::unexpected("write_long_mode_bootstrap_tables: failed writing GDT");
    }

    std::array<std::byte, 104> tss{};
    if (!mem.write_gpa(QIV_GPA_TSS, tss)) {
        return std::unexpected("write_long_mode_bootstrap_tables: failed writing TSS");
    }

    // 2. 4-level identity page tables at QIV_GPA_PAGE_TABLES (0x9000..0xEFFF, 6 x 4 KiB pages):
    //    0x9000: PML4 -> 0xA000 (PDPT)
    //    0xA000: PDPT -> 4 x PD at 0xB000, 0xC000, 0xD000, 0xE000 (covers 0..4 GiB)
    //    0xB000..0xEFFF: 2048 x 2 MiB huge-page entries (Present | RW | PS = 0x83)
    constexpr uint64_t kPageFlagsTable = 0x03ULL; // Present | Write
    constexpr uint64_t kPageFlagsHuge = 0x83ULL;  // Present | Write | PS (2 MiB)

    std::array<uint64_t, 512> pml4{};
    pml4[0] = (QIV_GPA_PAGE_TABLES + 0x1000ULL) | kPageFlagsTable;
    if (!mem.write_gpa(QIV_GPA_PAGE_TABLES, std::as_bytes(std::span<const uint64_t>(pml4)))) {
        return std::unexpected("write_long_mode_bootstrap_tables: failed writing PML4");
    }

    std::array<uint64_t, 512> pdpt{};
    for (uint64_t i = 0; i < 4; ++i) {
        pdpt[i] = (QIV_GPA_PAGE_TABLES + 0x2000ULL + i * 0x1000ULL) | kPageFlagsTable;
    }
    if (!mem.write_gpa(QIV_GPA_PAGE_TABLES + 0x1000ULL, std::as_bytes(std::span<const uint64_t>(pdpt)))) {
        return std::unexpected("write_long_mode_bootstrap_tables: failed writing PDPT");
    }

    for (uint64_t pd_idx = 0; pd_idx < 4; ++pd_idx) {
        std::array<uint64_t, 512> pd{};
        for (uint64_t j = 0; j < 512; ++j) {
            const uint64_t phys = ((pd_idx * 512ULL) + j) * (2ULL << 20);
            pd[j] = phys | kPageFlagsHuge;
        }
        const uint64_t pd_gpa = QIV_GPA_PAGE_TABLES + 0x2000ULL + pd_idx * 0x1000ULL;
        if (!mem.write_gpa(pd_gpa, std::as_bytes(std::span<const uint64_t>(pd)))) {
            return std::unexpected("write_long_mode_bootstrap_tables: failed writing PD");
        }
    }

    return static_cast<uint16_t>(sizeof(gdt) - 1u);
}

std::expected<uint16_t, std::string> write_long_mode_bootstrap_tables(SlabAllocator& mem) {
    return write_long_mode_bootstrap_tables(BootMemory(mem));
}

std::expected<LinuxBootResult, std::string> load_linux_64bit_from_bytes(
    BootMemory mem,
    std::span<const std::byte> bzimage,
    std::span<const std::byte> initramfs,
    const std::string& cmdline,
    uint32_t vcpu_count,
    uint64_t committed_ram_bytes) {
    if (!mem.valid()) {
        return std::unexpected("load_linux_64bit: invalid BootMemory");
    }
    if (bzimage.size() < 0x0268u) {
        return std::unexpected("load_linux_64bit: bzImage smaller than x86 boot header");
    }

    const uint32_t magic = read_le<uint32_t>(bzimage, 0x0202u);
    if (magic != kLinuxHeaderMagic) {
        return std::unexpected("load_linux_64bit: missing Linux 'HdrS' magic at offset 0x0202");
    }

    const uint16_t protocol_ver = read_le<uint16_t>(bzimage, 0x0206u);
    if (protocol_ver < kMinBootProtocol) {
        return std::unexpected("load_linux_64bit: boot protocol older than 2.12");
    }

    const uint8_t raw_setup_sects = static_cast<uint8_t>(bzimage[0x01F1u]);
    const size_t setup_sects = (raw_setup_sects != 0u) ? raw_setup_sects : 4u;
    const size_t payload_offset = (setup_sects + 1u) * 512u;
    if (payload_offset >= bzimage.size()) {
        return std::unexpected("load_linux_64bit: truncated bzImage payload");
    }

    const uint8_t relocatable = static_cast<uint8_t>(bzimage[0x0234u]);
    const uint64_t kernel_load_gpa = (relocatable != 0u) ? QIV_GPA_KERNEL_PREF : kLegacyKernelLoadGpa;
    const auto payload = bzimage.subspan(payload_offset);

    if (payload.size() <= 0x200u) {
        return std::unexpected("load_linux_64bit: kernel payload too small for 64-bit startup_64 (+0x200) entry");
    }
    const uint64_t low_ram_avail = std::min<uint64_t>(committed_ram_bytes, QIV_GPA_LOW_RAM_LIMIT);
    if (kernel_load_gpa >= low_ram_avail || payload.size() > (low_ram_avail - kernel_load_gpa)) {
        return std::unexpected("load_linux_64bit: kernel payload exceeds low guest RAM window");
    }
    if (!initramfs.empty()) {
        if (kernel_load_gpa > QIV_GPA_INITRAMFS || payload.size() > (QIV_GPA_INITRAMFS - kernel_load_gpa)) {
            return std::unexpected("load_linux_64bit: kernel payload overlaps initramfs GPA (0x0400_0000)");
        }
        constexpr uint64_t kInitramfsBase = 64ULL << 20;
        constexpr uint64_t kLowRamCeiling = 3ULL << 30;
        if (committed_ram_bytes <= kInitramfsBase) {
            return std::unexpected("load_linux_64bit: committed RAM must exceed 64 MiB for initramfs");
        }
        const uint64_t max_initramfs_bytes =
            std::min<uint64_t>(committed_ram_bytes, kLowRamCeiling) - kInitramfsBase;
        if (initramfs.size() > max_initramfs_bytes ||
            initramfs.size() > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
            return std::unexpected("load_linux_64bit: initramfs exceeds low guest RAM window (<3 GiB MMIO hole)");
        }
    }

    constexpr size_t kMaxCmdlineBytes = 2048;
    if (cmdline.size() >= kMaxCmdlineBytes) {
        return std::unexpected("load_linux_64bit: kernel command line exceeds 2047-byte limit");
    }

    // 1. Write GDT, TSS, and 4-level identity page tables.
    auto gdt_limit_res = write_long_mode_bootstrap_tables(mem);
    if (!gdt_limit_res.has_value()) {
        return std::unexpected(gdt_limit_res.error());
    }

    // 2. Write minimal ACPI RSDP/XSDT/FADT/MADT tables at QIV_GPA_ACPI_RSDP.
    auto rsdp_res = write_minimal_acpi_tables(mem, vcpu_count);
    if (!rsdp_res.has_value()) {
        return std::unexpected(rsdp_res.error());
    }

    // 3. Populate 4,096-byte struct boot_params ("zero page") at QIV_GPA_BOOT_PARAMS (0x7000).
    std::array<std::byte, 4096> bp{};
    const uint8_t jump_len = static_cast<uint8_t>(bzimage[0x0201u]);
    const size_t setup_hdr_end = std::min<size_t>(0x0202u + jump_len, std::min<size_t>(bzimage.size(), 0x0290u));
    if (setup_hdr_end > 0x01F1u) {
        std::memcpy(bp.data() + 0x01F1u, bzimage.data() + 0x01F1u, setup_hdr_end - 0x01F1u);
    }

    write_le<uint64_t>(bp, 0x0070u, *rsdp_res); // acpi_rsdp_addr (protocol 2.14+)
    bp[0x0210u] = static_cast<std::byte>(0xFFu); // type_of_loader = undefined/custom
    uint8_t loadflags = static_cast<uint8_t>(bp[0x0211u]);
    loadflags |= 0x81u; // LOADED_HIGH (bit 0) | CAN_USE_HEAP (bit 7)
    bp[0x0211u] = static_cast<std::byte>(loadflags);
    write_le<uint32_t>(bp, 0x0214u, static_cast<uint32_t>(kernel_load_gpa)); // code32_start
    write_le<uint32_t>(bp, 0x0218u, initramfs.empty() ? 0u : static_cast<uint32_t>(QIV_GPA_INITRAMFS));
    write_le<uint32_t>(bp, 0x021Cu, static_cast<uint32_t>(initramfs.size()));
    write_le<uint16_t>(bp, 0x0224u, 0xFE00u);                                // heap_end_ptr
    write_le<uint32_t>(bp, 0x0228u, static_cast<uint32_t>(QIV_GPA_CMDLINE)); // cmd_line_ptr

    // E820 memory map at offset 0x02D0 (20 bytes per entry).
    struct E820Entry {
        uint64_t addr;
        uint64_t size;
        uint32_t type;
    };
    std::vector<E820Entry> e820;
    // Keep 0x00000..0x9FC00 usable RAM for Linux SMP AP trampoline (Review Focus #4).
    e820.push_back({0ULL, kLowRamTop, 1u});
    // Reserve 0x9FC00..0xFFFFF (EBDA + ACPI tables at 0xE0000).
    e820.push_back({kLowRamTop, kExtendedRamStart - kLowRamTop, 2u});

    const uint64_t low_ram_end = std::min<uint64_t>(committed_ram_bytes, QIV_GPA_LOW_RAM_LIMIT);
    if (low_ram_end > kExtendedRamStart) {
        e820.push_back({kExtendedRamStart, low_ram_end - kExtendedRamStart, 1u});
    }
    if (committed_ram_bytes > QIV_GPA_LOW_RAM_LIMIT) {
        e820.push_back({QIV_GPA_HIGH_RAM_BASE, committed_ram_bytes - QIV_GPA_LOW_RAM_LIMIT, 1u});
    }

    bp[0x01E8u] = static_cast<std::byte>(e820.size());
    for (size_t i = 0; i < e820.size(); ++i) {
        const size_t off = 0x02D0u + i * 20u;
        write_le<uint64_t>(bp, off + 0u, e820[i].addr);
        write_le<uint64_t>(bp, off + 8u, e820[i].size);
        write_le<uint32_t>(bp, off + 16u, e820[i].type);
    }

    if (!mem.write_gpa(QIV_GPA_BOOT_PARAMS, bp)) {
        return std::unexpected("load_linux_64bit: failed writing boot_params");
    }

    // 4. Write null-terminated kernel command line at QIV_GPA_CMDLINE (0x8000).
    std::vector<std::byte> cmd_buf(cmdline.size() + 1u, std::byte{0});
    if (!cmdline.empty()) {
        std::memcpy(cmd_buf.data(), cmdline.data(), cmdline.size());
    }
    if (!mem.write_gpa(QIV_GPA_CMDLINE, cmd_buf)) {
        return std::unexpected("load_linux_64bit: failed writing kernel command line");
    }

    // 5. Copy 64-bit kernel payload and optional initramfs into guest RAM.
    if (!mem.write_gpa(kernel_load_gpa, payload)) {
        return std::unexpected("load_linux_64bit: failed writing kernel payload");
    }
    if (!initramfs.empty() && !mem.write_gpa(QIV_GPA_INITRAMFS, initramfs)) {
        return std::unexpected("load_linux_64bit: failed writing initramfs");
    }

    LinuxBootResult out{};
    out.entry_rip = kernel_load_gpa + 0x200ULL; // 64-bit startup_64 entry point
    out.boot_params_gpa = QIV_GPA_BOOT_PARAMS;
    out.cr3_gpa = QIV_GPA_PAGE_TABLES;
    out.gdtr_base = QIV_GPA_GDT;
    out.gdtr_limit = *gdt_limit_res;
    out.kernel_load_gpa = kernel_load_gpa;
    return out;
}

std::expected<LinuxBootResult, std::string> load_linux_64bit_from_bytes(
    SlabAllocator& mem,
    std::span<const std::byte> bzimage,
    std::span<const std::byte> initramfs,
    const std::string& cmdline,
    uint32_t vcpu_count,
    uint64_t committed_ram_bytes) {
    return load_linux_64bit_from_bytes(
        BootMemory(mem), bzimage, initramfs, cmdline, vcpu_count, committed_ram_bytes);
}

std::expected<LinuxBootResult, std::string> load_linux_64bit(
    SlabAllocator& mem,
    const LinuxBootConfig& cfg) {
    auto bz_res = read_file_bytes(cfg.bzimage_path);
    if (!bz_res.has_value()) {
        return std::unexpected(bz_res.error());
    }

    std::vector<std::byte> initrd_bytes;
    if (!cfg.initramfs_path.empty()) {
        auto rd_res = read_file_bytes(cfg.initramfs_path);
        if (!rd_res.has_value()) {
            return std::unexpected(rd_res.error());
        }
        initrd_bytes = std::move(*rd_res);
    }
    if (!cfg.extra_initramfs_cpio.empty()) {
        initrd_bytes = concat_initramfs_cpio(initrd_bytes, cfg.extra_initramfs_cpio);
    }

    return load_linux_64bit_from_bytes(
        mem, *bz_res, initrd_bytes, cfg.cmdline, cfg.vcpu_count, cfg.committed_ram_bytes);
}

} // namespace qiv::vmm

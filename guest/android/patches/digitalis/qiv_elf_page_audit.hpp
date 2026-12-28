// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace qiv::elf_audit {

inline constexpr uint16_t kElfMachineAarch64 = 183u;
inline constexpr uint64_t kPageAlign4K = 4096ULL;
inline constexpr uint64_t kPageAlign16K = 16384ULL;

struct ElfLoadSummary {
    uint64_t min_pt_load_align = 0ULL;
    uint64_t max_pt_load_align = 0ULL;
    uint64_t exec_span_bytes = 0ULL;
    uint32_t load_segment_count = 0u;
    bool has_exec_load = false;
};

[[nodiscard]] inline constexpr bool is_power_of_two(uint64_t v) noexcept {
    return v != 0ULL && (v & (v - 1ULL)) == 0ULL;
}

namespace detail {

[[nodiscard]] inline uint16_t read_u16_le(std::span<const uint8_t> buf, size_t off) noexcept {
    return static_cast<uint16_t>(
        static_cast<uint16_t>(buf[off]) |
        static_cast<uint16_t>(static_cast<uint16_t>(buf[off + 1u]) << 8u));
}

[[nodiscard]] inline uint32_t read_u32_le(std::span<const uint8_t> buf, size_t off) noexcept {
    return static_cast<uint32_t>(buf[off]) |
           (static_cast<uint32_t>(buf[off + 1u]) << 8u) |
           (static_cast<uint32_t>(buf[off + 2u]) << 16u) |
           (static_cast<uint32_t>(buf[off + 3u]) << 24u);
}

[[nodiscard]] inline uint64_t read_u64_le(std::span<const uint8_t> buf, size_t off) noexcept {
    uint64_t val = 0ULL;
    for (size_t i = 0u; i < 8u; ++i) {
        val |= static_cast<uint64_t>(buf[off + i]) << (i * 8u);
    }
    return val;
}

} // namespace detail

// Parses a little-endian ELF64 AArch64 header and program-header table without
// unaligned pointer casts or unchecked offsets. Returns std::nullopt on any
// malformed, truncated, non-AArch64, overflowing, or zero-PT_LOAD input.
[[nodiscard]] inline std::optional<ElfLoadSummary> inspect_aarch64_elf_loads(
    std::span<const uint8_t> elf_bytes) noexcept {
    constexpr size_t kEhdrSize = 64u;
    constexpr uint16_t kPhdrMinSize = 56u;
    constexpr uint32_t kPtLoad = 1u;
    constexpr uint32_t kPfExec = 1u;

    if (elf_bytes.size() < kEhdrSize) {
        return std::nullopt;
    }

    // ELF identification: \x7FELF, ELFCLASS64 (2), ELFDATA2LSB (1), EV_CURRENT (1).
    if (elf_bytes[0] != 0x7Fu || elf_bytes[1] != static_cast<uint8_t>('E') ||
        elf_bytes[2] != static_cast<uint8_t>('L') || elf_bytes[3] != static_cast<uint8_t>('F') ||
        elf_bytes[4] != 2u || elf_bytes[5] != 1u || elf_bytes[6] != 1u) {
        return std::nullopt;
    }

    const uint16_t e_machine = detail::read_u16_le(elf_bytes, 18u);
    if (e_machine != kElfMachineAarch64) {
        return std::nullopt;
    }

    const uint64_t e_phoff = detail::read_u64_le(elf_bytes, 32u);
    const uint16_t e_phentsize = detail::read_u16_le(elf_bytes, 54u);
    const uint16_t e_phnum = detail::read_u16_le(elf_bytes, 56u);

    if (e_phnum == 0u || e_phentsize < kPhdrMinSize) {
        return std::nullopt;
    }

    const uint64_t total_bytes = static_cast<uint64_t>(elf_bytes.size());
    const uint64_t ph_table_bytes =
        static_cast<uint64_t>(e_phnum) * static_cast<uint64_t>(e_phentsize);
    if (e_phoff > total_bytes || ph_table_bytes > (total_bytes - e_phoff)) {
        return std::nullopt;
    }

    ElfLoadSummary summary{};
    uint64_t min_exec_va = std::numeric_limits<uint64_t>::max();
    uint64_t max_exec_end = 0ULL;

    for (uint16_t i = 0u; i < e_phnum; ++i) {
        const size_t base = static_cast<size_t>(
            e_phoff + static_cast<uint64_t>(i) * static_cast<uint64_t>(e_phentsize));
        const uint32_t p_type = detail::read_u32_le(elf_bytes, base + 0u);
        if (p_type != kPtLoad) {
            continue;
        }

        const uint32_t p_flags = detail::read_u32_le(elf_bytes, base + 4u);
        const uint64_t p_offset = detail::read_u64_le(elf_bytes, base + 8u);
        const uint64_t p_vaddr = detail::read_u64_le(elf_bytes, base + 16u);
        const uint64_t p_filesz = detail::read_u64_le(elf_bytes, base + 32u);
        const uint64_t p_memsz = detail::read_u64_le(elf_bytes, base + 40u);
        const uint64_t p_align = detail::read_u64_le(elf_bytes, base + 48u);

        if (p_memsz < p_filesz) {
            return std::nullopt;
        }
        if (p_vaddr > (std::numeric_limits<uint64_t>::max() - p_memsz)) {
            return std::nullopt;
        }
        if (p_offset > (std::numeric_limits<uint64_t>::max() - p_filesz)) {
            return std::nullopt;
        }
        if (!is_power_of_two(p_align)) {
            return std::nullopt;
        }
        if ((p_offset & (p_align - 1ULL)) != (p_vaddr & (p_align - 1ULL))) {
            return std::nullopt;
        }

        if (summary.load_segment_count == 0u) {
            summary.min_pt_load_align = p_align;
            summary.max_pt_load_align = p_align;
        } else {
            summary.min_pt_load_align = std::min(summary.min_pt_load_align, p_align);
            summary.max_pt_load_align = std::max(summary.max_pt_load_align, p_align);
        }
        ++summary.load_segment_count;

        if ((p_flags & kPfExec) != 0u && p_memsz > 0ULL) {
            summary.has_exec_load = true;
            min_exec_va = std::min(min_exec_va, p_vaddr);
            max_exec_end = std::max(max_exec_end, p_vaddr + p_memsz);
        }
    }

    if (summary.load_segment_count == 0u) {
        return std::nullopt;
    }
    if (summary.has_exec_load && max_exec_end >= min_exec_va) {
        summary.exec_span_bytes = max_exec_end - min_exec_va;
    }
    return summary;
}

// A 4 KB host/guest kernel can map both 4 KB-aligned and 16 KB-aligned (or larger power-of-two)
// PT_LOAD segments, because 16384 is an exact multiple of 4096.
[[nodiscard]] inline constexpr bool is_compatible_with_4k_host_kernel(
    const ElfLoadSummary& s) noexcept {
    return s.load_segment_count > 0u &&
           s.has_exec_load &&
           s.min_pt_load_align >= kPageAlign4K &&
           is_power_of_two(s.min_pt_load_align) &&
           is_power_of_two(s.max_pt_load_align) &&
           s.max_pt_load_align >= s.min_pt_load_align &&
           (s.min_pt_load_align % kPageAlign4K) == 0ULL;
}

} // namespace qiv::elf_audit

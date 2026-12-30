// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_asg_abi.h>
#include "vmm/whpx_partition.hpp"

#include <Windows.h>

#include <array>
#include <cstdint>
#include <expected>
#include <mutex>
#include <string>

namespace qiv::vmm {

struct AsgSlotAllocation {
    uint32_t slot_id = 0;
    uint64_t gpa = 0;
    uint64_t size = 0;
    uint8_t* host_ptr = nullptr;
    HANDLE section_handle = nullptr;
};

// Manages the fixed 512 MiB [0xC000_0000, 0xDFFF_FFFF) graphics shared-memory aperture.
// Reserves 512 MiB as 128 aligned 4 MiB VirtualAlloc2 placeholders (0 committed bytes)
// and backs each active slot with an unnamed pagefile-backed section (duplicatable into
// qiv_gpu_worker.exe with zero exposure of SlabAllocator guest RAM), releasing commit
// via WHvUnmapGpaRange + UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) + CloseHandle on free.
class AsgAperture {
public:
    AsgAperture() = default;
    ~AsgAperture();

    AsgAperture(AsgAperture&& other) noexcept;
    AsgAperture& operator=(AsgAperture&& other) noexcept;
    AsgAperture(const AsgAperture&) = delete;
    AsgAperture& operator=(const AsgAperture&) = delete;

    [[nodiscard]] static std::expected<AsgAperture, std::string> create(
        const WhpxPartition& partition);

    [[nodiscard]] std::expected<AsgSlotAllocation, std::string> allocate_slot();
    bool free_slot(uint32_t slot_id) noexcept;

    [[nodiscard]] uint8_t* slot_host_ptr(uint32_t slot_id) const noexcept;
    [[nodiscard]] HANDLE slot_section_handle(uint32_t slot_id) const noexcept;
    [[nodiscard]] uint32_t active_slot_count() const noexcept;
    [[nodiscard]] uint64_t committed_bytes() const noexcept;

private:
    void reset() noexcept;

    mutable std::mutex mutex_;
    WHV_PARTITION_HANDLE partition_ = nullptr;
    uint8_t* base_ptr_ = nullptr;
    std::array<bool, QIV_ASG_MAX_CONTEXTS> slot_active_{};
    std::array<HANDLE, QIV_ASG_MAX_CONTEXTS> slot_sections_{};
    uint32_t active_count_ = 0;
};

} // namespace qiv::vmm

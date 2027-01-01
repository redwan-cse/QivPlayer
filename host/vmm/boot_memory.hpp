// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "vmm/slab_allocator.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace qiv::vmm {

// Non-owning write sink decoupling guest boot-table and kernel loaders from SlabAllocator/WHPX.
class BootMemory {
public:
    using WriteFn = bool (*)(void* ctx, uint64_t gpa, std::span<const std::byte> data) noexcept;

    BootMemory(void* ctx, WriteFn write_fn) noexcept
        : ctx_(ctx), write_fn_(write_fn) {}

    explicit BootMemory(SlabAllocator& slabs) noexcept
        : ctx_(&slabs), write_fn_(&slab_write_gpa) {}

    [[nodiscard]] bool write_gpa(uint64_t gpa, std::span<const std::byte> data) const noexcept {
        if (write_fn_ == nullptr) {
            return false;
        }
        return write_fn_(ctx_, gpa, data);
    }

    [[nodiscard]] bool valid() const noexcept { return write_fn_ != nullptr; }

private:
    static bool slab_write_gpa(void* ctx, uint64_t gpa, std::span<const std::byte> data) noexcept {
        if (ctx == nullptr) {
            return false;
        }
        return static_cast<SlabAllocator*>(ctx)->write_gpa(gpa, data);
    }

    void* ctx_ = nullptr;
    WriteFn write_fn_ = nullptr;
};

} // namespace qiv::vmm

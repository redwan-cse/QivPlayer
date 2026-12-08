// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_bus_abi.h>
#include "vmm/whpx_partition.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace qiv::vmm {

// RAII lease pinning a committed 64 MiB slab against concurrent decommit.
// Caller MUST drop all SlabLease instances before destroying or moving-over the owning SlabAllocator.
class SlabLease {
public:
    SlabLease() = default;
    ~SlabLease();

    SlabLease(SlabLease&& other) noexcept;
    SlabLease& operator=(SlabLease&& other) noexcept;
    SlabLease(const SlabLease&) = delete;
    SlabLease& operator=(const SlabLease&) = delete;

    [[nodiscard]] uint8_t* data() const noexcept { return data_; }
    [[nodiscard]] size_t size() const noexcept { return size_; }

private:
    friend class SlabAllocator;
    SlabLease(std::atomic<uint64_t>* slot_state, uint8_t* data, size_t size) noexcept;
    void release() noexcept;

    std::atomic<uint64_t>* slot_state_ = nullptr;
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

class SlabAllocator {
public:
    SlabAllocator() noexcept;
    ~SlabAllocator();

    SlabAllocator(SlabAllocator&&) noexcept;
    SlabAllocator& operator=(SlabAllocator&&) noexcept;
    SlabAllocator(const SlabAllocator&) = delete;
    SlabAllocator& operator=(const SlabAllocator&) = delete;

    [[nodiscard]] static std::expected<SlabAllocator, std::string> create(
        const WhpxPartition& partition,
        uint64_t max_guest_ram_bytes);

    [[nodiscard]] std::expected<void, std::string> commit_slab(size_t slab_index);
    [[nodiscard]] std::expected<void, std::string> decommit_slab(size_t slab_index);
    [[nodiscard]] std::expected<void, std::string> commit_initial_ram(uint64_t initial_bytes);
    [[nodiscard]] std::expected<void, std::string> advise_pin_committed(bool pin);

    [[nodiscard]] std::optional<SlabLease> acquire_gpa_range(uint64_t gpa, size_t len) noexcept;
    [[nodiscard]] bool write_gpa(uint64_t gpa, std::span<const std::byte> src) noexcept;
    [[nodiscard]] bool read_gpa(uint64_t gpa, std::span<std::byte> dst) noexcept;

    [[nodiscard]] size_t slab_count() const noexcept;
    [[nodiscard]] size_t committed_slab_count() const noexcept;
    [[nodiscard]] bool is_slab_committed(size_t slab_index) const noexcept;
    [[nodiscard]] bool slabs_pinned() const noexcept;
    [[nodiscard]] uint64_t committed_bytes() const noexcept;
    [[nodiscard]] uint64_t slab_gpa(size_t slab_index) const noexcept;

private:
    struct State;
    explicit SlabAllocator(std::unique_ptr<State> state) noexcept;

    std::unique_ptr<State> state_;
};

} // namespace qiv::vmm

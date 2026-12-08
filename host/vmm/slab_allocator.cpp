// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/slab_allocator.hpp"

#include <Windows.h>
#include <WinHvPlatform.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace qiv::vmm {

namespace {

constexpr uint64_t kStateShift = 32;
constexpr uint64_t kRefMask = 0xFFFFFFFFULL;

enum class SlabState : uint32_t {
    Uncommitted = 0,
    Committed = 1,
    Transitioning = 2,
};

constexpr uint64_t pack_state(SlabState s, uint32_t refs = 0) noexcept {
    return (static_cast<uint64_t>(s) << kStateShift) | static_cast<uint64_t>(refs);
}

constexpr SlabState unpack_state(uint64_t v) noexcept {
    return static_cast<SlabState>(v >> kStateShift);
}

constexpr uint32_t unpack_refs(uint64_t v) noexcept {
    return static_cast<uint32_t>(v & kRefMask);
}

constexpr size_t kLowRamMaxSlabs = static_cast<size_t>(QIV_GPA_LOW_RAM_LIMIT / QIV_SLAB_SIZE);

uint64_t index_to_gpa(size_t slab_index) noexcept {
    if (slab_index < kLowRamMaxSlabs) {
        return static_cast<uint64_t>(slab_index) * QIV_SLAB_SIZE;
    }
    return QIV_GPA_HIGH_RAM_BASE + static_cast<uint64_t>(slab_index - kLowRamMaxSlabs) * QIV_SLAB_SIZE;
}

bool gpa_to_index(uint64_t gpa, size_t max_slabs, size_t& out_index, uint64_t& out_offset) noexcept {
    if (gpa < QIV_GPA_LOW_RAM_LIMIT) {
        out_index = static_cast<size_t>(gpa / QIV_SLAB_SIZE);
        out_offset = gpa % QIV_SLAB_SIZE;
        return out_index < max_slabs;
    }
    if (gpa >= QIV_GPA_HIGH_RAM_BASE) {
        const uint64_t rel = gpa - QIV_GPA_HIGH_RAM_BASE;
        out_index = kLowRamMaxSlabs + static_cast<size_t>(rel / QIV_SLAB_SIZE);
        out_offset = rel % QIV_SLAB_SIZE;
        return out_index < max_slabs;
    }
    return false;
}

std::string format_hr(const char* step, HRESULT hr) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

} // namespace

SlabLease::SlabLease(std::atomic<uint64_t>* slot_state, uint8_t* data, size_t size) noexcept
    : slot_state_(slot_state), data_(data), size_(size) {}

SlabLease::~SlabLease() {
    release();
}

SlabLease::SlabLease(SlabLease&& other) noexcept
    : slot_state_(std::exchange(other.slot_state_, nullptr)),
      data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0u)) {}

SlabLease& SlabLease::operator=(SlabLease&& other) noexcept {
    if (this != &other) {
        release();
        slot_state_ = std::exchange(other.slot_state_, nullptr);
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0u);
    }
    return *this;
}

void SlabLease::release() noexcept {
    if (slot_state_ != nullptr) {
        slot_state_->fetch_sub(1ULL, std::memory_order_release);
        slot_state_ = nullptr;
        data_ = nullptr;
        size_ = 0;
    }
}

struct SlabAllocator::State {
    WHV_PARTITION_HANDLE partition = nullptr;
    uint8_t* reserve_base = nullptr;
    size_t slab_count = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> slots;
    std::atomic<size_t> committed_slabs{0};
    std::atomic<bool> slabs_pinned{false};
    std::mutex lifecycle_mutex;

    ~State() {
        if (reserve_base != nullptr) {
            const bool was_pinned = slabs_pinned.load(std::memory_order_acquire);
            for (size_t i = 0; i < slab_count; ++i) {
                if (unpack_state(slots[i].load(std::memory_order_acquire)) == SlabState::Committed) {
                    const uint64_t gpa = index_to_gpa(i);
                    if (was_pinned) {
                        WHV_MEMORY_RANGE_ENTRY unpin_entry{};
                        unpin_entry.GuestAddress = gpa;
                        unpin_entry.SizeInBytes = QIV_SLAB_SIZE;
                        (void)WHvAdviseGpaRange(
                            partition, &unpin_entry, 1u, WHvAdviseGpaRangeCodeUnpin, nullptr, 0u);
                    }
                    WHvUnmapGpaRange(partition, gpa, QIV_SLAB_SIZE);
                }
            }
            VirtualFree(reserve_base, 0, MEM_RELEASE);
            reserve_base = nullptr;
        }
    }
};

SlabAllocator::SlabAllocator() noexcept = default;
SlabAllocator::SlabAllocator(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}

SlabAllocator::SlabAllocator(SlabAllocator&&) noexcept = default;
SlabAllocator& SlabAllocator::operator=(SlabAllocator&&) noexcept = default;
SlabAllocator::~SlabAllocator() = default;

std::expected<SlabAllocator, std::string> SlabAllocator::create(
    const WhpxPartition& partition,
    uint64_t max_guest_ram_bytes) {
    if (partition.handle() == nullptr) {
        return std::unexpected("SlabAllocator::create: invalid WHPX partition");
    }
    if (max_guest_ram_bytes == 0) {
        return std::unexpected("SlabAllocator::create: max_guest_ram_bytes must be non-zero");
    }

    // Overflow-safe ceiling division and sanity cap (1 TiB max reservation).
    constexpr uint64_t kMaxSupportedGuestRam = 1ULL << 40;
    if (max_guest_ram_bytes > kMaxSupportedGuestRam) {
        return std::unexpected("SlabAllocator::create: max_guest_ram_bytes exceeds 1 TiB limit");
    }
    const size_t slabs = static_cast<size_t>(((max_guest_ram_bytes - 1ULL) / QIV_SLAB_SIZE) + 1ULL);
    const uint64_t total_reserve = static_cast<uint64_t>(slabs) * QIV_SLAB_SIZE;

    // Reserve the full guest VA span upfront with zero physical RAM and zero commit charge.
    void* base = VirtualAlloc(nullptr, static_cast<SIZE_T>(total_reserve), MEM_RESERVE, PAGE_NOACCESS);
    if (base == nullptr) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "VirtualAlloc(MEM_RESERVE, %llu) failed (err=%lu)",
                      static_cast<unsigned long long>(total_reserve),
                      static_cast<unsigned long>(GetLastError()));
        return std::unexpected(std::string(buf));
    }

    auto state = std::make_unique<State>();
    state->partition = partition.handle();
    state->reserve_base = static_cast<uint8_t*>(base);
    state->slab_count = slabs;
    state->slots = std::make_unique<std::atomic<uint64_t>[]>(slabs);
    for (size_t i = 0; i < slabs; ++i) {
        state->slots[i].store(pack_state(SlabState::Uncommitted), std::memory_order_relaxed);
    }

    return SlabAllocator(std::move(state));
}

std::expected<void, std::string> SlabAllocator::commit_slab(size_t slab_index) {
    if (!state_ || slab_index >= state_->slab_count) {
        return std::unexpected("SlabAllocator::commit_slab: slab_index out of range");
    }

    std::lock_guard lifecycle_lock(state_->lifecycle_mutex);
    auto& slot = state_->slots[slab_index];
    uint64_t expected = pack_state(SlabState::Uncommitted);
    if (!slot.compare_exchange_strong(
            expected, pack_state(SlabState::Transitioning),
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        if (unpack_state(expected) == SlabState::Committed) {
            return {};
        }
        return std::unexpected("SlabAllocator::commit_slab: slab is currently transitioning");
    }

    uint8_t* host_ptr = state_->reserve_base + (static_cast<size_t>(slab_index) * static_cast<size_t>(QIV_SLAB_SIZE));
    void* committed = VirtualAlloc(host_ptr, static_cast<SIZE_T>(QIV_SLAB_SIZE), MEM_COMMIT, PAGE_READWRITE);
    if (committed == nullptr) {
        slot.store(pack_state(SlabState::Uncommitted), std::memory_order_release);
        char buf[160];
        std::snprintf(buf, sizeof(buf), "VirtualAlloc(MEM_COMMIT, slab %zu) failed (err=%lu)",
                      slab_index, static_cast<unsigned long>(GetLastError()));
        return std::unexpected(std::string(buf));
    }

    const uint64_t gpa = index_to_gpa(slab_index);
    const WHV_MAP_GPA_RANGE_FLAGS flags =
        WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute;
    const HRESULT hr = WHvMapGpaRange(state_->partition, host_ptr, gpa, QIV_SLAB_SIZE, flags);
    if (FAILED(hr)) {
        VirtualFree(host_ptr, static_cast<SIZE_T>(QIV_SLAB_SIZE), MEM_DECOMMIT);
        slot.store(pack_state(SlabState::Uncommitted), std::memory_order_release);
        return std::unexpected(format_hr("WHvMapGpaRange", hr));
    }

    if (state_->slabs_pinned.load(std::memory_order_acquire)) {
        WHV_MEMORY_RANGE_ENTRY pin_entry{};
        pin_entry.GuestAddress = gpa;
        pin_entry.SizeInBytes = QIV_SLAB_SIZE;
        WHV_ADVISE_GPA_RANGE pop_advice{};
        pop_advice.Populate.Flags.Prefetch = 1;
        pop_advice.Populate.AccessType = WHvMemoryAccessWrite;
        if (SUCCEEDED(WHvAdviseGpaRange(
                state_->partition, &pin_entry, 1u, WHvAdviseGpaRangeCodePopulate,
                &pop_advice, sizeof(pop_advice)))) {
            (void)WHvAdviseGpaRange(
                state_->partition, &pin_entry, 1u, WHvAdviseGpaRangeCodePin, nullptr, 0u);
        }
    }

    slot.store(pack_state(SlabState::Committed), std::memory_order_release);
    state_->committed_slabs.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::expected<void, std::string> SlabAllocator::decommit_slab(size_t slab_index) {
    if (!state_ || slab_index >= state_->slab_count) {
        return std::unexpected("SlabAllocator::decommit_slab: slab_index out of range");
    }

    std::lock_guard lifecycle_lock(state_->lifecycle_mutex);
    auto& slot = state_->slots[slab_index];
    uint64_t expected = pack_state(SlabState::Committed, 0);
    if (!slot.compare_exchange_strong(
            expected, pack_state(SlabState::Transitioning, 0),
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        if (unpack_state(expected) == SlabState::Uncommitted) {
            return {};
        }
        if (unpack_state(expected) == SlabState::Committed && unpack_refs(expected) > 0) {
            return std::unexpected("SlabAllocator::decommit_slab: refused while active SlabLease references exist");
        }
        return std::unexpected("SlabAllocator::decommit_slab: slab is currently transitioning");
    }

    const uint64_t gpa = index_to_gpa(slab_index);
    if (state_->slabs_pinned.load(std::memory_order_acquire)) {
        WHV_MEMORY_RANGE_ENTRY unpin_entry{};
        unpin_entry.GuestAddress = gpa;
        unpin_entry.SizeInBytes = QIV_SLAB_SIZE;
        (void)WHvAdviseGpaRange(
            state_->partition, &unpin_entry, 1u, WHvAdviseGpaRangeCodeUnpin, nullptr, 0u);
    }
    const HRESULT hr = WHvUnmapGpaRange(state_->partition, gpa, QIV_SLAB_SIZE);
    if (FAILED(hr)) {
        slot.store(pack_state(SlabState::Committed, 0), std::memory_order_release);
        return std::unexpected(format_hr("WHvUnmapGpaRange", hr));
    }

    uint8_t* host_ptr = state_->reserve_base + (static_cast<size_t>(slab_index) * static_cast<size_t>(QIV_SLAB_SIZE));
    if (!VirtualFree(host_ptr, static_cast<SIZE_T>(QIV_SLAB_SIZE), MEM_DECOMMIT)) {
        // Re-map on unexpected VirtualFree failure so state remains consistent.
        const WHV_MAP_GPA_RANGE_FLAGS flags =
            WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute;
        WHvMapGpaRange(state_->partition, host_ptr, gpa, QIV_SLAB_SIZE, flags);
        slot.store(pack_state(SlabState::Committed, 0), std::memory_order_release);
        return std::unexpected("SlabAllocator::decommit_slab: VirtualFree(MEM_DECOMMIT) failed");
    }

    slot.store(pack_state(SlabState::Uncommitted, 0), std::memory_order_release);
    state_->committed_slabs.fetch_sub(1, std::memory_order_relaxed);
    return {};
}

std::expected<void, std::string> SlabAllocator::commit_initial_ram(uint64_t initial_bytes) {
    if (!state_) {
        return std::unexpected("SlabAllocator::commit_initial_ram: uninitialized allocator");
    }
    if (initial_bytes == 0) {
        return {};
    }
    const uint64_t needed_slabs_u64 = ((initial_bytes - 1ULL) / QIV_SLAB_SIZE) + 1ULL;
    if (needed_slabs_u64 > state_->slab_count) {
        return std::unexpected("SlabAllocator::commit_initial_ram: initial_bytes exceeds max_guest_ram_bytes");
    }
    const size_t needed_slabs = static_cast<size_t>(needed_slabs_u64);
    for (size_t i = 0; i < needed_slabs; ++i) {
        auto res = commit_slab(i);
        if (!res.has_value()) {
            return res;
        }
    }
    return {};
}

std::expected<void, std::string> SlabAllocator::advise_pin_committed(bool pin) {
    if (!state_) {
        return std::unexpected("SlabAllocator::advise_pin_committed: uninitialized allocator");
    }

    std::lock_guard lifecycle_lock(state_->lifecycle_mutex);
    std::vector<WHV_MEMORY_RANGE_ENTRY> ranges;
    for (size_t i = 0; i < state_->slab_count; ++i) {
        if (unpack_state(state_->slots[i].load(std::memory_order_acquire)) == SlabState::Committed) {
            WHV_MEMORY_RANGE_ENTRY entry{};
            entry.GuestAddress = index_to_gpa(i);
            entry.SizeInBytes = QIV_SLAB_SIZE;
            ranges.push_back(entry);
        }
    }
    if (ranges.empty()) {
        state_->slabs_pinned.store(pin, std::memory_order_release);
        return {};
    }

    if (pin) {
        WHV_ADVISE_GPA_RANGE pop_advice{};
        pop_advice.Populate.Flags.Prefetch = 1;
        pop_advice.Populate.AccessType = WHvMemoryAccessWrite;
        HRESULT hr = WHvAdviseGpaRange(
            state_->partition,
            ranges.data(),
            static_cast<UINT32>(ranges.size()),
            WHvAdviseGpaRangeCodePopulate,
            &pop_advice,
            sizeof(pop_advice));
        if (FAILED(hr)) {
            return std::unexpected(format_hr("WHvAdviseGpaRange(Populate)", hr));
        }

        hr = WHvAdviseGpaRange(
            state_->partition,
            ranges.data(),
            static_cast<UINT32>(ranges.size()),
            WHvAdviseGpaRangeCodePin,
            nullptr,
            0);
        if (FAILED(hr)) {
            return std::unexpected(format_hr("WHvAdviseGpaRange(Pin)", hr));
        }
        state_->slabs_pinned.store(true, std::memory_order_release);
    } else {
        const HRESULT hr = WHvAdviseGpaRange(
            state_->partition,
            ranges.data(),
            static_cast<UINT32>(ranges.size()),
            WHvAdviseGpaRangeCodeUnpin,
            nullptr,
            0);
        if (FAILED(hr)) {
            return std::unexpected(format_hr("WHvAdviseGpaRange(Unpin)", hr));
        }
        state_->slabs_pinned.store(false, std::memory_order_release);
    }

    return {};
}

std::optional<SlabLease> SlabAllocator::acquire_gpa_range(uint64_t gpa, size_t len) noexcept {
    if (!state_ || len == 0) {
        return std::nullopt;
    }

    size_t slab_index = 0;
    uint64_t offset = 0;
    if (!gpa_to_index(gpa, state_->slab_count, slab_index, offset)) {
        return std::nullopt;
    }
    if (len > (QIV_SLAB_SIZE - offset)) {
        return std::nullopt;
    }

    auto& slot = state_->slots[slab_index];
    uint64_t cur = slot.load(std::memory_order_acquire);
    while (true) {
        if (unpack_state(cur) != SlabState::Committed) {
            return std::nullopt;
        }
        const uint32_t refs = unpack_refs(cur);
        if (refs == UINT32_MAX) {
            return std::nullopt;
        }
        const uint64_t next = pack_state(SlabState::Committed, refs + 1u);
        if (slot.compare_exchange_weak(cur, next, std::memory_order_acquire, std::memory_order_acquire)) {
            uint8_t* ptr = state_->reserve_base +
                           (static_cast<size_t>(slab_index) * static_cast<size_t>(QIV_SLAB_SIZE)) +
                           static_cast<size_t>(offset);
            return SlabLease(&slot, ptr, len);
        }
    }
}

bool SlabAllocator::write_gpa(uint64_t gpa, std::span<const std::byte> src) noexcept {
    if (!state_) {
        return false;
    }
    size_t written = 0;
    while (written < src.size()) {
        const uint64_t cur_gpa = gpa + written;
        size_t slab_index = 0;
        uint64_t offset = 0;
        if (!gpa_to_index(cur_gpa, state_->slab_count, slab_index, offset)) {
            return false;
        }
        const size_t chunk = static_cast<size_t>(
            std::min<uint64_t>(src.size() - written, QIV_SLAB_SIZE - offset));
        auto lease = acquire_gpa_range(cur_gpa, chunk);
        if (!lease.has_value()) {
            return false;
        }
        std::memcpy(lease->data(), src.data() + written, chunk);
        written += chunk;
    }
    return true;
}

bool SlabAllocator::read_gpa(uint64_t gpa, std::span<std::byte> dst) noexcept {
    if (!state_) {
        return false;
    }
    size_t copied = 0;
    while (copied < dst.size()) {
        const uint64_t cur_gpa = gpa + copied;
        size_t slab_index = 0;
        uint64_t offset = 0;
        if (!gpa_to_index(cur_gpa, state_->slab_count, slab_index, offset)) {
            return false;
        }
        const size_t chunk = static_cast<size_t>(
            std::min<uint64_t>(dst.size() - copied, QIV_SLAB_SIZE - offset));
        auto lease = acquire_gpa_range(cur_gpa, chunk);
        if (!lease.has_value()) {
            return false;
        }
        std::memcpy(dst.data() + copied, lease->data(), chunk);
        copied += chunk;
    }
    return true;
}

size_t SlabAllocator::slab_count() const noexcept {
    return state_ ? state_->slab_count : 0u;
}

size_t SlabAllocator::committed_slab_count() const noexcept {
    return state_ ? state_->committed_slabs.load(std::memory_order_relaxed) : 0u;
}

bool SlabAllocator::is_slab_committed(size_t slab_index) const noexcept {
    if (!state_ || slab_index >= state_->slab_count) {
        return false;
    }
    return unpack_state(state_->slots[slab_index].load(std::memory_order_acquire)) == SlabState::Committed;
}

bool SlabAllocator::slabs_pinned() const noexcept {
    return state_ ? state_->slabs_pinned.load(std::memory_order_acquire) : false;
}

uint64_t SlabAllocator::committed_bytes() const noexcept {
    return static_cast<uint64_t>(committed_slab_count()) * QIV_SLAB_SIZE;
}

uint64_t SlabAllocator::slab_gpa(size_t slab_index) const noexcept {
    return index_to_gpa(slab_index);
}

} // namespace qiv::vmm

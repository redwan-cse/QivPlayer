// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/asg_aperture.hpp"

#include <cstdio>
#include <cstring>
#include <utility>

namespace qiv::vmm {

namespace {

std::string format_hr(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

} // namespace

AsgAperture::~AsgAperture() {
    reset();
}

AsgAperture::AsgAperture(AsgAperture&& other) noexcept {
    std::lock_guard lock(other.mutex_);
    partition_ = std::exchange(other.partition_, nullptr);
    base_ptr_ = std::exchange(other.base_ptr_, nullptr);
    slot_active_ = other.slot_active_;
    other.slot_active_.fill(false);
    active_count_ = std::exchange(other.active_count_, 0u);
}

AsgAperture& AsgAperture::operator=(AsgAperture&& other) noexcept {
    if (this != &other) {
        reset();
        std::scoped_lock lock(mutex_, other.mutex_);
        partition_ = std::exchange(other.partition_, nullptr);
        base_ptr_ = std::exchange(other.base_ptr_, nullptr);
        slot_active_ = other.slot_active_;
        other.slot_active_.fill(false);
        active_count_ = std::exchange(other.active_count_, 0u);
    }
    return *this;
}

void AsgAperture::reset() noexcept {
    std::lock_guard lock(mutex_);
    if (base_ptr_ != nullptr) {
        for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
            if (slot_active_[i]) {
                const uint64_t gpa = QIV_GPA_ASG_BASE + static_cast<uint64_t>(i) * QIV_ASG_SLOT_SIZE;
                if (partition_ != nullptr) {
                    (void)WHvUnmapGpaRange(partition_, gpa, QIV_ASG_SLOT_SIZE);
                }
                uint8_t* ptr = base_ptr_ + static_cast<size_t>(i) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
                (void)VirtualFree(ptr, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE), MEM_DECOMMIT);
                slot_active_[i] = false;
            }
        }
        (void)VirtualFree(base_ptr_, 0, MEM_RELEASE);
        base_ptr_ = nullptr;
    }
    active_count_ = 0;
    partition_ = nullptr;
}

std::expected<AsgAperture, std::string> AsgAperture::create(const WhpxPartition& partition) {
    if (partition.handle() == nullptr) {
        return std::unexpected("AsgAperture::create: invalid WHPX partition");
    }

    void* reserved = VirtualAlloc(
        nullptr,
        static_cast<SIZE_T>(QIV_GPA_ASG_SIZE),
        MEM_RESERVE,
        PAGE_READWRITE);
    if (reserved == nullptr) {
        return std::unexpected("AsgAperture::create: VirtualAlloc(MEM_RESERVE, 512 MiB) failed");
    }

    AsgAperture ap;
    ap.partition_ = partition.handle();
    ap.base_ptr_ = static_cast<uint8_t*>(reserved);
    return ap;
}

std::expected<AsgSlotAllocation, std::string> AsgAperture::allocate_slot() {
    std::lock_guard lock(mutex_);
    if (partition_ == nullptr || base_ptr_ == nullptr) {
        return std::unexpected("AsgAperture::allocate_slot: uninitialized aperture");
    }

    uint32_t chosen = QIV_ASG_MAX_CONTEXTS;
    for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
        if (!slot_active_[i]) {
            chosen = i;
            break;
        }
    }
    if (chosen == QIV_ASG_MAX_CONTEXTS) {
        return std::unexpected("AsgAperture::allocate_slot: all 128 context slots exhausted");
    }

    uint8_t* const ptr = base_ptr_ + static_cast<size_t>(chosen) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
    void* const committed = VirtualAlloc(
        ptr,
        static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE),
        MEM_COMMIT,
        PAGE_READWRITE);
    if (committed == nullptr) {
        return std::unexpected("AsgAperture::allocate_slot: VirtualAlloc(MEM_COMMIT, 4 MiB) failed");
    }

    // Zero the slot before mapping into the guest to prevent stale data exposure.
    std::memset(ptr, 0, static_cast<size_t>(QIV_ASG_SLOT_SIZE));

    const uint64_t gpa = QIV_GPA_ASG_BASE + static_cast<uint64_t>(chosen) * QIV_ASG_SLOT_SIZE;
    const HRESULT hr = WHvMapGpaRange(
        partition_,
        ptr,
        gpa,
        QIV_ASG_SLOT_SIZE,
        WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite);
    if (FAILED(hr)) {
        (void)VirtualFree(ptr, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE), MEM_DECOMMIT);
        return std::unexpected(format_hr("WHvMapGpaRange(qiv_asg slot)", hr));
    }

    slot_active_[chosen] = true;
    ++active_count_;

    AsgSlotAllocation alloc{};
    alloc.slot_id = chosen;
    alloc.gpa = gpa;
    alloc.size = QIV_ASG_SLOT_SIZE;
    alloc.host_ptr = ptr;
    return alloc;
}

bool AsgAperture::free_slot(uint32_t slot_id) noexcept {
    std::lock_guard lock(mutex_);
    if (slot_id >= QIV_ASG_MAX_CONTEXTS || !slot_active_[slot_id] || base_ptr_ == nullptr) {
        return false;
    }

    const uint64_t gpa = QIV_GPA_ASG_BASE + static_cast<uint64_t>(slot_id) * QIV_ASG_SLOT_SIZE;
    if (partition_ != nullptr) {
        (void)WHvUnmapGpaRange(partition_, gpa, QIV_ASG_SLOT_SIZE);
    }
    uint8_t* const ptr = base_ptr_ + static_cast<size_t>(slot_id) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
    (void)VirtualFree(ptr, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE), MEM_DECOMMIT);
    slot_active_[slot_id] = false;
    --active_count_;
    return true;
}

uint8_t* AsgAperture::slot_host_ptr(uint32_t slot_id) const noexcept {
    std::lock_guard lock(mutex_);
    if (slot_id >= QIV_ASG_MAX_CONTEXTS || !slot_active_[slot_id] || base_ptr_ == nullptr) {
        return nullptr;
    }
    return base_ptr_ + static_cast<size_t>(slot_id) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
}

uint32_t AsgAperture::active_slot_count() const noexcept {
    std::lock_guard lock(mutex_);
    return active_count_;
}

uint64_t AsgAperture::committed_bytes() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<uint64_t>(active_count_) * QIV_ASG_SLOT_SIZE;
}

} // namespace qiv::vmm

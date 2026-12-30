// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vmm/asg_aperture.hpp"

#include <cstdio>
#include <cstring>
#include <utility>

namespace qiv::vmm {

namespace {

using VirtualAlloc2Fn = PVOID(WINAPI*)(
    HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(
    HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct PlaceholderApi {
    VirtualAlloc2Fn virtual_alloc2 = nullptr;
    MapViewOfFile3Fn map_view_of_file3 = nullptr;
    UnmapViewOfFile2Fn unmap_view_of_file2 = nullptr;

    [[nodiscard]] bool valid() const noexcept {
        return virtual_alloc2 != nullptr && map_view_of_file3 != nullptr && unmap_view_of_file2 != nullptr;
    }
};

template <typename Fn>
Fn resolve_proc(HMODULE mod, const char* name) noexcept {
    if (mod == nullptr) {
        return nullptr;
    }
    const FARPROC proc = GetProcAddress(mod, name);
    if (proc == nullptr) {
        return nullptr;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(proc);
    return reinterpret_cast<Fn>(addr);
}

PlaceholderApi load_placeholder_api() noexcept {
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    if (kernelbase == nullptr) {
        kernelbase = LoadLibraryW(L"kernelbase.dll");
    }
    PlaceholderApi api{};
    api.virtual_alloc2 = resolve_proc<VirtualAlloc2Fn>(kernelbase, "VirtualAlloc2");
    api.map_view_of_file3 = resolve_proc<MapViewOfFile3Fn>(kernelbase, "MapViewOfFile3");
    api.unmap_view_of_file2 = resolve_proc<UnmapViewOfFile2Fn>(kernelbase, "UnmapViewOfFile2");
    return api;
}

std::string format_hr(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

std::string format_win32(const char* step, DWORD err) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (Win32 error %lu)", step, static_cast<unsigned long>(err));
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
    slot_sections_ = other.slot_sections_;
    other.slot_sections_.fill(nullptr);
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
        slot_sections_ = other.slot_sections_;
        other.slot_sections_.fill(nullptr);
        active_count_ = std::exchange(other.active_count_, 0u);
    }
    return *this;
}

void AsgAperture::reset() noexcept {
    std::lock_guard lock(mutex_);
    if (base_ptr_ != nullptr) {
        const PlaceholderApi api = load_placeholder_api();
        for (uint32_t i = 0; i < QIV_ASG_MAX_CONTEXTS; ++i) {
            uint8_t* const ptr = base_ptr_ + static_cast<size_t>(i) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
            if (slot_active_[i]) {
                const uint64_t gpa = QIV_GPA_ASG_BASE + static_cast<uint64_t>(i) * QIV_ASG_SLOT_SIZE;
                if (partition_ != nullptr) {
                    (void)WHvUnmapGpaRange(partition_, gpa, QIV_ASG_SLOT_SIZE);
                }
                if (api.unmap_view_of_file2 != nullptr) {
                    (void)api.unmap_view_of_file2(GetCurrentProcess(), ptr, MEM_PRESERVE_PLACEHOLDER);
                } else {
                    (void)UnmapViewOfFile(ptr);
                }
                slot_active_[i] = false;
            }
            if (slot_sections_[i] != nullptr) {
                CloseHandle(slot_sections_[i]);
                slot_sections_[i] = nullptr;
            }
            // Each split 4 MiB placeholder is an independent virtual allocation that must be released.
            (void)VirtualFree(ptr, 0, MEM_RELEASE);
        }
        base_ptr_ = nullptr;
    }
    active_count_ = 0;
    partition_ = nullptr;
}

std::expected<AsgAperture, std::string> AsgAperture::create(const WhpxPartition& partition) {
    if (partition.handle() == nullptr) {
        return std::unexpected("AsgAperture::create: invalid WHPX partition");
    }

    const PlaceholderApi api = load_placeholder_api();
    if (!api.valid()) {
        return std::unexpected(
            "AsgAperture::create: Windows 10 1803+ placeholder APIs (VirtualAlloc2/MapViewOfFile3/UnmapViewOfFile2) unavailable");
    }

    void* const reserved = api.virtual_alloc2(
        nullptr,
        nullptr,
        static_cast<SIZE_T>(QIV_GPA_ASG_SIZE),
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
        PAGE_NOACCESS,
        nullptr,
        0u);
    if (reserved == nullptr) {
        return std::unexpected(format_win32("VirtualAlloc2(MEM_RESERVE_PLACEHOLDER, 512 MiB)", GetLastError()));
    }

    auto* const base = static_cast<uint8_t*>(reserved);
    // Split the 512 MiB placeholder into 128 independent 4 MiB placeholders.
    for (uint32_t i = 0; i + 1u < QIV_ASG_MAX_CONTEXTS; ++i) {
        uint8_t* const slot_ptr = base + static_cast<size_t>(i) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
        if (VirtualFree(slot_ptr, static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0) {
            const DWORD err = GetLastError();
            for (uint32_t j = 0; j <= i; ++j) {
                (void)VirtualFree(base + static_cast<size_t>(j) * static_cast<size_t>(QIV_ASG_SLOT_SIZE), 0, MEM_RELEASE);
            }
            return std::unexpected(format_win32("VirtualFree(MEM_PRESERVE_PLACEHOLDER split)", err));
        }
    }

    AsgAperture ap;
    ap.partition_ = partition.handle();
    ap.base_ptr_ = base;
    return ap;
}

std::expected<AsgSlotAllocation, std::string> AsgAperture::allocate_slot() {
    std::lock_guard lock(mutex_);
    if (partition_ == nullptr || base_ptr_ == nullptr) {
        return std::unexpected("AsgAperture::allocate_slot: uninitialized aperture");
    }

    const PlaceholderApi api = load_placeholder_api();
    if (!api.valid()) {
        return std::unexpected("AsgAperture::allocate_slot: placeholder APIs unavailable");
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

    // Create a dedicated unnamed 4 MiB pagefile-backed section (never globally named).
    constexpr DWORD kSlotSizeLo = static_cast<DWORD>(QIV_ASG_SLOT_SIZE & 0xFFFFFFFFULL);
    constexpr DWORD kSlotSizeHi = static_cast<DWORD>(QIV_ASG_SLOT_SIZE >> 32);
    HANDLE section = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE | SEC_COMMIT,
        kSlotSizeHi,
        kSlotSizeLo,
        nullptr);
    if (section == nullptr) {
        return std::unexpected(format_win32("CreateFileMappingW(qiv_asg 4 MiB slot)", GetLastError()));
    }

    uint8_t* const ptr = base_ptr_ + static_cast<size_t>(chosen) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
    void* const mapped = api.map_view_of_file3(
        section,
        GetCurrentProcess(),
        ptr,
        0ULL,
        static_cast<SIZE_T>(QIV_ASG_SLOT_SIZE),
        MEM_REPLACE_PLACEHOLDER,
        PAGE_READWRITE,
        nullptr,
        0u);
    if (mapped != ptr) {
        const DWORD err = GetLastError();
        if (mapped != nullptr) {
            (void)api.unmap_view_of_file2(GetCurrentProcess(), mapped, MEM_PRESERVE_PLACEHOLDER);
        }
        CloseHandle(section);
        return std::unexpected(format_win32("MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)", err));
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
        (void)api.unmap_view_of_file2(GetCurrentProcess(), ptr, MEM_PRESERVE_PLACEHOLDER);
        CloseHandle(section);
        return std::unexpected(format_hr("WHvMapGpaRange(qiv_asg slot)", hr));
    }

    slot_active_[chosen] = true;
    slot_sections_[chosen] = section;
    ++active_count_;

    AsgSlotAllocation alloc{};
    alloc.slot_id = chosen;
    alloc.gpa = gpa;
    alloc.size = QIV_ASG_SLOT_SIZE;
    alloc.host_ptr = ptr;
    alloc.section_handle = section;
    return alloc;
}

bool AsgAperture::free_slot(uint32_t slot_id) noexcept {
    std::lock_guard lock(mutex_);
    if (slot_id >= QIV_ASG_MAX_CONTEXTS || !slot_active_[slot_id] || base_ptr_ == nullptr) {
        return false;
    }

    const PlaceholderApi api = load_placeholder_api();
    const uint64_t gpa = QIV_GPA_ASG_BASE + static_cast<uint64_t>(slot_id) * QIV_ASG_SLOT_SIZE;
    if (partition_ != nullptr) {
        (void)WHvUnmapGpaRange(partition_, gpa, QIV_ASG_SLOT_SIZE);
    }
    uint8_t* const ptr = base_ptr_ + static_cast<size_t>(slot_id) * static_cast<size_t>(QIV_ASG_SLOT_SIZE);
    if (api.unmap_view_of_file2 != nullptr) {
        (void)api.unmap_view_of_file2(GetCurrentProcess(), ptr, MEM_PRESERVE_PLACEHOLDER);
    } else {
        (void)UnmapViewOfFile(ptr);
    }
    if (slot_sections_[slot_id] != nullptr) {
        CloseHandle(slot_sections_[slot_id]);
        slot_sections_[slot_id] = nullptr;
    }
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

HANDLE AsgAperture::slot_section_handle(uint32_t slot_id) const noexcept {
    std::lock_guard lock(mutex_);
    if (slot_id >= QIV_ASG_MAX_CONTEXTS || !slot_active_[slot_id]) {
        return nullptr;
    }
    return slot_sections_[slot_id];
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

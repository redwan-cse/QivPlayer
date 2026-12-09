// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/telemetry.hpp"

#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace qiv::shell {

namespace {

uint64_t query_private_ws_fallback(HANDLE process) noexcept {
    SYSTEM_INFO sys_info{};
    GetSystemInfo(&sys_info);
    const uint64_t page_size = sys_info.dwPageSize != 0 ? sys_info.dwPageSize : 4096u;

    size_t capacity = 16384;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::vector<ULONG_PTR> buffer(1 + capacity);
        const DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(ULONG_PTR));
        if (QueryWorkingSet(process, buffer.data(), bytes)) {
            const auto* info = reinterpret_cast<const PSAPI_WORKING_SET_INFORMATION*>(buffer.data());
            uint64_t private_pages = 0;
            for (ULONG_PTR i = 0; i < info->NumberOfEntries; ++i) {
                if (!info->WorkingSetInfo[i].Shared) {
                    ++private_pages;
                }
            }
            return private_pages * page_size;
        }
        if (GetLastError() != ERROR_BAD_LENGTH) {
            break;
        }
        const ULONG_PTR needed = buffer[0];
        capacity = static_cast<size_t>(needed) + (static_cast<size_t>(needed) / 4) + 1024;
    }
    return 0;
}

} // namespace

MemorySnapshot query_process_memory() noexcept {
    MemorySnapshot snap{};
    const HANDLE self = GetCurrentProcess();

    PROCESS_MEMORY_COUNTERS_EX2 pmc2{};
    pmc2.cb = sizeof(pmc2);
    if (GetProcessMemoryInfo(self, reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc2), sizeof(pmc2))) {
        snap.total_working_set_bytes = static_cast<uint64_t>(pmc2.WorkingSetSize);
        snap.commit_charge_bytes = static_cast<uint64_t>(pmc2.PrivateUsage);
        snap.private_working_set_bytes = static_cast<uint64_t>(pmc2.PrivateWorkingSetSize);
    } else {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(self, reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc), sizeof(pmc))) {
            snap.total_working_set_bytes = static_cast<uint64_t>(pmc.WorkingSetSize);
            snap.commit_charge_bytes = static_cast<uint64_t>(pmc.PrivateUsage);
        }
    }

    if (snap.private_working_set_bytes == 0 && snap.total_working_set_bytes > 0) {
        const uint64_t fallback = query_private_ws_fallback(self);
        snap.private_working_set_bytes = std::min(fallback, snap.total_working_set_bytes);
    }

    return snap;
}

const char* hardware_tier_name(HardwareTier tier) noexcept {
    switch (tier) {
    case HardwareTier::LowRamLaptop:
        return "LowRamLaptop";
    case HardwareTier::Balanced:
        return "Balanced";
    case HardwareTier::DesktopHighPerf:
        return "DesktopHighPerf";
    }
    return "Unknown";
}

HostResourceLimits compute_host_resource_limits(
    uint64_t host_ram_bytes,
    uint32_t logical_cpus) noexcept {
    HostResourceLimits lim{};
    lim.max_vcpus = std::clamp(logical_cpus / 2u, 1u, 8u);
    const uint64_t host_mb_u64 = host_ram_bytes >> 20;
    const uint32_t host_mb = static_cast<uint32_t>(std::min<uint64_t>(host_mb_u64, 1024ULL * 1024ULL));
    if (host_mb <= 2048u) {
        lim.max_ram_mb = 1024u;
    } else {
        const uint32_t headroom_mb = std::max<uint32_t>(2048u, host_mb / 6u);
        const uint32_t raw_avail = (host_mb > headroom_mb) ? (host_mb - headroom_mb) : 1024u;
        const uint32_t rounded_gb_mb = std::max<uint32_t>(1024u, (raw_avail / 1024u) * 1024u);
        lim.max_ram_mb = std::clamp(rounded_gb_mb, 1024u, 12288u);
        if (lim.max_ram_mb >= host_mb && host_mb > 1024u) {
            lim.max_ram_mb = std::max<uint32_t>(1024u, ((host_mb - 1u) / 1024u) * 1024u);
        }
    }
    return lim;
}

HardwareProfile classify_hardware(uint64_t host_ram_bytes, uint32_t logical_cpus) noexcept {
    constexpr uint64_t kGiB = 1ULL << 30;
    const uint32_t safe_cpus = std::max(1u, logical_cpus);

    HardwareProfile profile{};
    profile.host_ram_bytes = host_ram_bytes;
    profile.logical_cpus = safe_cpus;

    if (host_ram_bytes < 9ULL * kGiB) {
        profile.tier = HardwareTier::LowRamLaptop;
        profile.recommended_vcpus = std::min(safe_cpus, 2u);
        profile.initial_ram_mb = 1024;
        profile.max_ram_mb = 2048;
        profile.default_storage_gb = 64;
        profile.default_width = 1280;
        profile.default_height = 720;
        profile.default_dpi = 240;
        profile.default_refresh_hz = 60;
        profile.low_ram_guest = true;
        profile.pin_slabs = false;
        profile.prefer_angle_auto = true;
        profile.aggressive_balloon_reclaim = true;
    } else if (host_ram_bytes < 15ULL * kGiB) {
        profile.tier = HardwareTier::Balanced;
        profile.recommended_vcpus = std::min(safe_cpus, std::clamp(safe_cpus / 2u, 2u, 4u));
        profile.initial_ram_mb = 3072;
        profile.max_ram_mb = 6144;
        profile.default_storage_gb = 64;
        profile.default_width = 1920;
        profile.default_height = 1080;
        profile.default_dpi = 280;
        profile.default_refresh_hz = 60;
        profile.low_ram_guest = false;
        profile.pin_slabs = false;
        profile.prefer_angle_auto = false;
        profile.aggressive_balloon_reclaim = false;
    } else {
        profile.tier = HardwareTier::DesktopHighPerf;
        profile.recommended_vcpus = std::min(safe_cpus, 4u);
        profile.initial_ram_mb = 4096;
        profile.max_ram_mb = 8192;
        profile.default_storage_gb = 64;
        profile.default_width = 1920;
        profile.default_height = 1080;
        profile.default_dpi = 280;
        profile.default_refresh_hz = 120;
        profile.low_ram_guest = false;
        profile.pin_slabs = true;
        profile.prefer_angle_auto = false;
        profile.aggressive_balloon_reclaim = false;
    }

    const HostResourceLimits host_lim = compute_host_resource_limits(host_ram_bytes, safe_cpus);
    profile.recommended_vcpus = std::clamp(profile.recommended_vcpus, 1u, host_lim.max_vcpus);
    return profile;
}

bool should_pin_guest_slabs(const HardwareProfile& hw, bool window_minimized) noexcept {
    constexpr uint64_t kMinPinHostRamBytes = 9ULL << 30;
    return !window_minimized && hw.pin_slabs && hw.host_ram_bytes >= kMinPinHostRamBytes;
}

HardwareProfile detect_host_hardware() noexcept {
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    uint64_t total_ram = 0;
    if (GlobalMemoryStatusEx(&mem)) {
        total_ram = static_cast<uint64_t>(mem.ullTotalPhys);
    }

    SYSTEM_INFO sys_info{};
    GetNativeSystemInfo(&sys_info);
    const uint32_t cpus = sys_info.dwNumberOfProcessors != 0 ? sys_info.dwNumberOfProcessors : 1u;

    return classify_hardware(total_ram, cpus);
}

void FrameTimeTracker::record_frame_ms(double ms) noexcept {
    if (!std::isfinite(ms) || ms <= 0.0) {
        return;
    }
    samples_[write_pos_] = ms;
    write_pos_ = (write_pos_ + 1u) % kCapacity;
    if (count_ < kCapacity) {
        ++count_;
    }
}

double FrameTimeTracker::fps() const noexcept {
    if (count_ == 0) {
        return 0.0;
    }
    double sum = 0.0;
    for (size_t i = 0; i < count_; ++i) {
        sum += samples_[i];
    }
    const double avg_ms = sum / static_cast<double>(count_);
    return avg_ms > 0.0 ? (1000.0 / avg_ms) : 0.0;
}

double FrameTimeTracker::percentile_ms(double p) const noexcept {
    if (count_ == 0) {
        return 0.0;
    }
    std::array<double, kCapacity> sorted{};
    std::copy_n(samples_.begin(), count_, sorted.begin());
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(count_));

    const double clamped = std::clamp(p, 0.0, 1.0);
    const size_t idx = std::min(
        count_ - 1u,
        static_cast<size_t>(std::ceil(clamped * static_cast<double>(count_))));
    return sorted[idx];
}

double FrameTimeTracker::p50_ms() const noexcept {
    return percentile_ms(0.50);
}

double FrameTimeTracker::p99_ms() const noexcept {
    return percentile_ms(0.99);
}

} // namespace qiv::shell

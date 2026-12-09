// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace qiv::shell {

struct MemorySnapshot {
    uint64_t private_working_set_bytes = 0;
    uint64_t total_working_set_bytes = 0;
    uint64_t commit_charge_bytes = 0;
};

[[nodiscard]] MemorySnapshot query_process_memory() noexcept;

enum class HardwareTier {
    LowRamLaptop,
    Balanced,
    DesktopHighPerf,
};

[[nodiscard]] const char* hardware_tier_name(HardwareTier tier) noexcept;

struct HardwareProfile {
    uint64_t host_ram_bytes = 0;
    uint32_t logical_cpus = 0;
    HardwareTier tier = HardwareTier::LowRamLaptop;
    uint32_t recommended_vcpus = 2;
    uint32_t initial_ram_mb = 1024;
    uint32_t max_ram_mb = 2048;
    uint32_t default_storage_gb = 16;
    uint32_t default_width = 1280;
    uint32_t default_height = 720;
    uint32_t default_dpi = 240;
    uint32_t default_refresh_hz = 60;
    bool low_ram_guest = true;
    bool pin_slabs = false;
    bool prefer_angle_auto = true;
    bool aggressive_balloon_reclaim = true;
};

struct HostResourceLimits {
    uint32_t max_vcpus = 2u;
    uint32_t max_ram_mb = 4096u;
};

[[nodiscard]] HostResourceLimits compute_host_resource_limits(
    uint64_t host_ram_bytes,
    uint32_t logical_cpus) noexcept;
[[nodiscard]] HardwareProfile classify_hardware(uint64_t host_ram_bytes, uint32_t logical_cpus) noexcept;
[[nodiscard]] HardwareProfile detect_host_hardware() noexcept;
[[nodiscard]] bool should_pin_guest_slabs(const HardwareProfile& hw, bool window_minimized) noexcept;

class FrameTimeTracker {
public:
    static constexpr size_t kCapacity = 240;

    void record_frame_ms(double ms) noexcept;
    [[nodiscard]] double fps() const noexcept;
    [[nodiscard]] double p50_ms() const noexcept;
    [[nodiscard]] double p99_ms() const noexcept;
    [[nodiscard]] size_t sample_count() const noexcept { return count_; }

private:
    [[nodiscard]] double percentile_ms(double p) const noexcept;

    std::array<double, kCapacity> samples_{};
    size_t write_pos_ = 0;
    size_t count_ = 0;
};

} // namespace qiv::shell

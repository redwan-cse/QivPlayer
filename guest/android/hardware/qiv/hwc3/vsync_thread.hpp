// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

namespace qiv::hwc3 {

constexpr uint64_t kNsPerSecond = 1'000'000'000ULL;
constexpr uint64_t kMinHostVblankPeriodNs = 4'166'667ULL;   // 240 Hz ceiling
constexpr uint64_t kMaxHostVblankPeriodNs = 100'000'000ULL; // 10 Hz floor

[[nodiscard]] constexpr uint64_t vsync_period_ns_for_hz(uint32_t refresh_hz) noexcept {
    const uint32_t clamped = (refresh_hz == 0u) ? 60u : (refresh_hz > 240u ? 240u : refresh_hz);
    return kNsPerSecond / static_cast<uint64_t>(clamped);
}

[[nodiscard]] constexpr uint64_t next_vsync_deadline_ns(
    uint64_t origin_ns,
    uint64_t now_ns,
    uint64_t period_ns) noexcept {
    if (period_ns == 0ULL) {
        return now_ns;
    }
    if (now_ns < origin_ns) {
        return origin_ns;
    }
    const uint64_t elapsed = now_ns - origin_ns;
    const uint64_t ticks = (elapsed / period_ns) + 1ULL;
    if (ticks > (UINT64_MAX - origin_ns) / period_ns) {
        return UINT64_MAX;
    }
    return origin_ns + ticks * period_ns;
}

// Phase-locks guest HWC3 VSync deadlines to host DXGI/DWM VBlank phase and respects
// an optional lower host target_refresh_hz (e.g. 15 Hz AFK idle cap or 30 Hz FPS cap).
// Falls back cleanly to next_vsync_deadline_ns when host_period_ns is absent or invalid.
[[nodiscard]] constexpr uint64_t align_vsync_deadline_ns(
    uint64_t origin_ns,
    uint64_t now_ns,
    uint64_t active_period_ns,
    uint64_t host_phase_ns,
    uint64_t host_period_ns,
    uint32_t host_target_hz) noexcept {
    uint64_t eff_period = (active_period_ns == 0ULL) ? vsync_period_ns_for_hz(60u) : active_period_ns;
    if (host_target_hz >= 10u && host_target_hz <= 240u) {
        const uint64_t cap_period = vsync_period_ns_for_hz(host_target_hz);
        if (cap_period > eff_period) {
            eff_period = cap_period;
        }
    }
    if (host_period_ns < kMinHostVblankPeriodNs || host_period_ns > kMaxHostVblankPeriodNs) {
        return next_vsync_deadline_ns(origin_ns, now_ns, eff_period);
    }
    const uint64_t phase = host_phase_ns % eff_period;
    const uint64_t rem = now_ns % eff_period;
    uint64_t delta = (phase > rem) ? (phase - rem) : (eff_period - (rem - phase));
    if (delta == 0ULL) {
        delta = eff_period;
    }
    if (delta > UINT64_MAX - now_ns) {
        return UINT64_MAX;
    }
    return now_ns + delta;
}

} // namespace qiv::hwc3

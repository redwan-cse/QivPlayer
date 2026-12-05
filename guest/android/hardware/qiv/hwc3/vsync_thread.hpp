// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

namespace qiv::hwc3 {

constexpr uint64_t kNsPerSecond = 1'000'000'000ULL;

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
    return origin_ns + ticks * period_ns;
}

} // namespace qiv::hwc3

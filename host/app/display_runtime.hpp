// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <climits>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace qiv::app {

inline constexpr uint64_t kIdleFpsThresholdMs = 60'000ULL;

struct DisplayPacingDecision {
    uint32_t effective_fps = 60u;
    bool idle_throttled = false;
    uint64_t frame_interval_us = 16'666ULL;
};

// Computes live host/guest frame pacing from user FPS cap and Idle/AFK reduction preferences.
// Never throttles benchmark_mode, and wakes instantaneously on the first input event (ms == 0).
[[nodiscard]] DisplayPacingDecision compute_display_pacing(
    uint32_t max_fps,
    bool idle_reduction_enabled,
    uint32_t idle_fps_limit,
    uint64_t ms_since_last_input,
    bool benchmark_mode,
    bool minimized) noexcept;

struct WindowRect {
    int32_t x = INT32_MIN;
    int32_t y = INT32_MIN;
    uint32_t client_w = 0u;
    uint32_t client_h = 0u;
};

// Validates a saved window position/size against a target monitor work area.
// Rejects completely off-screen rects (e.g. disconnected monitor) and clamps partially clipped
// windows back inside monitor_work_area so the title bar and content stay reachable.
[[nodiscard]] std::optional<WindowRect> validate_restored_window_rect(
    const WindowRect& saved,
    const RECT& monitor_work_area) noexcept;

// Builds safe, injection-free ADB argv sequences to switch Android 16 display orientation & DPI
// live via HWC3 multi-mode without rebooting the VM.
[[nodiscard]] std::vector<std::vector<std::wstring>> build_live_rotate_adb_commands(
    uint32_t new_w,
    uint32_t new_h,
    uint32_t refresh_hz,
    uint32_t new_dpi);

} // namespace qiv::app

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

// Returns true when the host render loop should actively pace Present() to honor effective_fps
// (whenever idle-throttled, VSync is OFF, or target FPS is strictly below the host monitor's Hz).
[[nodiscard]] bool should_pace_host_present(
    const DisplayPacingDecision& pacing,
    bool vsync_enabled,
    uint64_t host_monitor_period_ns,
    bool benchmark_mode) noexcept;

struct WindowRect {
    int32_t x = INT32_MIN;
    int32_t y = INT32_MIN;
    uint32_t client_w = 0u;
    uint32_t client_h = 0u;
};

// Validates a saved window position/size against a target monitor work area.
// Rejects completely off-screen rects (e.g. disconnected monitor) and clamps partially clipped
// windows back inside monitor_work_area (accounting for Win32 non-client frame insets) so the
// title bar, borders and content stay reachable without clipping behind the taskbar.
[[nodiscard]] std::optional<WindowRect> validate_restored_window_rect(
    const WindowRect& saved,
    const RECT& monitor_work_area,
    uint32_t non_client_frame_w = 0u,
    uint32_t non_client_frame_h = 0u) noexcept;

// Builds safe, injection-free ADB argv sequences to switch Android 16 display orientation & DPI
// live via HWC3 multi-mode without rebooting the VM.
[[nodiscard]] std::vector<std::vector<std::wstring>> build_live_rotate_adb_commands(
    uint32_t new_w,
    uint32_t new_h,
    uint32_t refresh_hz,
    uint32_t new_dpi);

// Builds safe, injection-free ADB argv sequences to apply a new refresh rate (60/90/120/144/165/240 Hz)
// live via Android 16 DisplayModeDirector (peak/min_refresh_rate + preferred mode) without reboot.
[[nodiscard]] std::vector<std::vector<std::wstring>> build_live_refresh_adb_commands(
    uint32_t width,
    uint32_t height,
    uint32_t refresh_hz);

// Formats a Maximum FPS dropdown entry label, tagging the detected host monitor's native
// refresh rate with "(Monitor Max)" (e.g. "144 (Monitor Max)" or "165 (Monitor Max)").
[[nodiscard]] std::string format_max_fps_option_label(
    uint32_t fps,
    uint32_t monitor_max_hz);

} // namespace qiv::app

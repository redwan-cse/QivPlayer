// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/display_runtime.hpp"

#include <algorithm>

namespace qiv::app {

namespace {

[[nodiscard]] uint32_t sanitize_max_fps_value(uint32_t raw) noexcept {
    switch (raw) {
        case 15u:
        case 30u:
        case 60u:
        case 90u:
        case 120u:
        case 144u:
        case 165u:
        case 240u:
            return raw;
        default:
            return 60u;
    }
}

[[nodiscard]] uint32_t sanitize_hwc_refresh_hz(uint32_t raw) noexcept {
    switch (raw) {
        case 60u:
        case 90u:
        case 120u:
        case 144u:
        case 165u:
        case 240u:
            return raw;
        default:
            return 60u;
    }
}

[[nodiscard]] uint32_t sanitize_idle_fps_value(uint32_t raw) noexcept {
    switch (raw) {
        case 10u:
        case 15u:
        case 30u:
            return raw;
        default:
            return 15u;
    }
}

} // namespace

DisplayPacingDecision compute_display_pacing(
    uint32_t max_fps,
    bool idle_reduction_enabled,
    uint32_t idle_fps_limit,
    uint64_t ms_since_last_input,
    bool benchmark_mode,
    bool minimized) noexcept {
    const uint32_t base_fps = sanitize_max_fps_value(max_fps);
    const uint32_t idle_fps = sanitize_idle_fps_value(idle_fps_limit);

    if (!benchmark_mode && idle_reduction_enabled &&
        (minimized || ms_since_last_input >= kIdleFpsThresholdMs) &&
        idle_fps < base_fps) {
        return DisplayPacingDecision{
            idle_fps,
            true,
            1'000'000ULL / static_cast<uint64_t>(idle_fps),
        };
    }

    return DisplayPacingDecision{
        base_fps,
        false,
        1'000'000ULL / static_cast<uint64_t>(base_fps),
    };
}

bool should_pace_host_present(
    const DisplayPacingDecision& pacing,
    bool vsync_enabled,
    uint64_t host_monitor_period_ns,
    bool benchmark_mode) noexcept {
    if (benchmark_mode || pacing.effective_fps == 0u || pacing.frame_interval_us == 0ULL) {
        return false;
    }
    if (pacing.idle_throttled || !vsync_enabled) {
        return true;
    }
    if (host_monitor_period_ns == 0ULL) {
        return pacing.effective_fps < 60u;
    }
    // Pace whenever the target frame interval exceeds the monitor's VSync period by >0.5 ms
    // (e.g. 60/90 FPS on a 144 Hz display, or 120 FPS on a 240 Hz display) while avoiding
    // double-sleeping when VSync already matches the target refresh rate (e.g. 60 on 59.94/60 Hz).
    const uint64_t target_ns = pacing.frame_interval_us * 1000ULL;
    return target_ns > (host_monitor_period_ns + 500'000ULL);
}

std::optional<WindowRect> validate_restored_window_rect(
    const WindowRect& saved,
    const RECT& monitor_work_area,
    uint32_t non_client_frame_w,
    uint32_t non_client_frame_h) noexcept {
    if (saved.x == INT32_MIN || saved.y == INT32_MIN) {
        return std::nullopt;
    }
    if (saved.client_w < 320u || saved.client_h < 240u ||
        saved.client_w > 7680u || saved.client_h > 4320u) {
        return std::nullopt;
    }
    const int64_t frame_w = static_cast<int64_t>(std::min<uint32_t>(non_client_frame_w, 512u));
    const int64_t frame_h = static_cast<int64_t>(std::min<uint32_t>(non_client_frame_h, 512u));
    const int64_t work_w = static_cast<int64_t>(monitor_work_area.right) -
                           static_cast<int64_t>(monitor_work_area.left);
    const int64_t work_h = static_cast<int64_t>(monitor_work_area.bottom) -
                           static_cast<int64_t>(monitor_work_area.top);
    const int64_t max_client_w = work_w - frame_w;
    const int64_t max_client_h = work_h - frame_h;
    if (max_client_w < 320 || max_client_h < 240) {
        return std::nullopt;
    }

    const int64_t saved_l = static_cast<int64_t>(saved.x);
    const int64_t saved_t = static_cast<int64_t>(saved.y);
    const int64_t saved_r = saved_l + static_cast<int64_t>(saved.client_w) + frame_w;
    const int64_t saved_b = saved_t + static_cast<int64_t>(saved.client_h) + frame_h;

    // Reject completely off-screen rects (disconnected monitor or stale coordinates).
    if (saved_r <= monitor_work_area.left || saved_l >= monitor_work_area.right ||
        saved_b <= monitor_work_area.top || saved_t >= monitor_work_area.bottom) {
        return std::nullopt;
    }

    const uint32_t clamped_w = static_cast<uint32_t>(std::min<int64_t>(saved.client_w, max_client_w));
    const uint32_t clamped_h = static_cast<uint32_t>(std::min<int64_t>(saved.client_h, max_client_h));
    const int64_t max_x = static_cast<int64_t>(monitor_work_area.right) -
                          (static_cast<int64_t>(clamped_w) + frame_w);
    const int64_t max_y = static_cast<int64_t>(monitor_work_area.bottom) -
                          (static_cast<int64_t>(clamped_h) + frame_h);

    WindowRect out{};
    out.x = static_cast<int32_t>(std::clamp(saved_l, static_cast<int64_t>(monitor_work_area.left), max_x));
    out.y = static_cast<int32_t>(std::clamp(saved_t, static_cast<int64_t>(monitor_work_area.top), max_y));
    out.client_w = clamped_w;
    out.client_h = clamped_h;
    return out;
}

std::vector<std::vector<std::wstring>> build_live_rotate_adb_commands(
    uint32_t new_w,
    uint32_t new_h,
    uint32_t refresh_hz,
    uint32_t new_dpi) {
    const uint32_t safe_w = std::clamp(new_w, 540u, 3840u);
    const uint32_t safe_h = std::clamp(new_h, 540u, 3840u);
    const uint32_t safe_hz = sanitize_hwc_refresh_hz(refresh_hz);
    const std::wstring hz_str = std::to_wstring(safe_hz);
    const uint32_t safe_dpi = std::clamp(new_dpi, 120u, 640u);

    // Re-assert peak/min_refresh_rate so 90/120/144/165/240 Hz survives orientation switches cleanly.
    // Android 16 Display.Mode.matches() checks exact Float.floatToIntBits(refreshRate) (e.g.
    // 60.000004f from 16666666 ns), so passing "0" (INVALID_DISPLAY_REFRESH_RATE) matches by
    // resolution cleanly via matchesIfValid(). Explicit displayId "0" + storeMode "false" avoids
    // INVALID_DISPLAY early-return and shell UID 2000 Settings.Secure write denial.
    return {
        {L"shell", L"settings", L"put", L"system", L"peak_refresh_rate", hz_str},
        {L"shell", L"settings", L"put", L"system", L"min_refresh_rate", hz_str},
        {L"shell", L"cmd", L"display", L"set-user-preferred-display-mode",
         std::to_wstring(safe_w), std::to_wstring(safe_h), L"0", L"0", L"false"},
        {L"shell", L"wm", L"density", std::to_wstring(safe_dpi)},
        {L"shell", L"cmd", L"window", L"fixed-to-user-rotation", L"enabled"},
        {L"shell", L"cmd", L"window", L"user-rotation", L"lock", L"0"},
        {L"shell", L"cmd", L"window", L"set-ignore-orientation-request", L"true"},
    };
}

std::vector<std::vector<std::wstring>> build_live_refresh_adb_commands(
    uint32_t width,
    uint32_t height,
    uint32_t refresh_hz) {
    const uint32_t safe_w = std::clamp(width, 540u, 3840u);
    const uint32_t safe_h = std::clamp(height, 540u, 3840u);
    const uint32_t safe_hz = sanitize_hwc_refresh_hz(refresh_hz);
    const std::wstring hz_str = std::to_wstring(safe_hz);
    return {
        {L"shell", L"settings", L"put", L"system", L"peak_refresh_rate", hz_str},
        {L"shell", L"settings", L"put", L"system", L"min_refresh_rate", hz_str},
        {L"shell", L"cmd", L"display", L"set-user-preferred-display-mode",
         std::to_wstring(safe_w), std::to_wstring(safe_h), L"0", L"0", L"false"},
    };
}

std::string format_max_fps_option_label(uint32_t fps, uint32_t monitor_max_hz) {
    if (monitor_max_hz > 0u && fps == monitor_max_hz) {
        return std::to_string(fps) + " (Monitor Max)";
    }
    return std::to_string(fps);
}

} // namespace qiv::app

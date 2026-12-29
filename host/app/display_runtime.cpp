// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/display_runtime.hpp"

#include <algorithm>

namespace qiv::app {

namespace {

[[nodiscard]] uint32_t sanitize_max_fps_value(uint32_t raw) noexcept {
    switch (raw) {
        case 30u:
        case 60u:
        case 90u:
        case 120u:
        case 144u:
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

std::optional<WindowRect> validate_restored_window_rect(
    const WindowRect& saved,
    const RECT& monitor_work_area) noexcept {
    if (saved.x == INT32_MIN || saved.y == INT32_MIN) {
        return std::nullopt;
    }
    if (saved.client_w < 320u || saved.client_h < 240u ||
        saved.client_w > 7680u || saved.client_h > 4320u) {
        return std::nullopt;
    }
    const int64_t work_w = static_cast<int64_t>(monitor_work_area.right) -
                           static_cast<int64_t>(monitor_work_area.left);
    const int64_t work_h = static_cast<int64_t>(monitor_work_area.bottom) -
                           static_cast<int64_t>(monitor_work_area.top);
    if (work_w < 320 || work_h < 240) {
        return std::nullopt;
    }

    const int64_t saved_l = static_cast<int64_t>(saved.x);
    const int64_t saved_t = static_cast<int64_t>(saved.y);
    const int64_t saved_r = saved_l + static_cast<int64_t>(saved.client_w);
    const int64_t saved_b = saved_t + static_cast<int64_t>(saved.client_h);

    // Reject completely off-screen rects (disconnected monitor or stale coordinates).
    if (saved_r <= monitor_work_area.left || saved_l >= monitor_work_area.right ||
        saved_b <= monitor_work_area.top || saved_t >= monitor_work_area.bottom) {
        return std::nullopt;
    }

    const uint32_t clamped_w = static_cast<uint32_t>(std::min<int64_t>(saved.client_w, work_w));
    const uint32_t clamped_h = static_cast<uint32_t>(std::min<int64_t>(saved.client_h, work_h));
    const int64_t max_x = static_cast<int64_t>(monitor_work_area.right) - static_cast<int64_t>(clamped_w);
    const int64_t max_y = static_cast<int64_t>(monitor_work_area.bottom) - static_cast<int64_t>(clamped_h);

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
    (void)refresh_hz; // Refresh rate is controlled via peak/min_refresh_rate; "0" wildcards exact HWC float Hz.
    const uint32_t safe_dpi = std::clamp(new_dpi, 120u, 640u);

    // Android 16 Display.Mode.matches() checks exact Float.floatToIntBits(refreshRate) (e.g.
    // 60.000004f from 16666666 ns), so passing "0" (INVALID_DISPLAY_REFRESH_RATE) matches by
    // resolution cleanly via matchesIfValid(). Explicit displayId "0" + storeMode "false" avoids
    // INVALID_DISPLAY early-return and shell UID 2000 Settings.Secure write denial.
    return {
        {L"shell", L"cmd", L"display", L"set-user-preferred-display-mode",
         std::to_wstring(safe_w), std::to_wstring(safe_h), L"0", L"0", L"false"},
        {L"shell", L"wm", L"density", std::to_wstring(safe_dpi)},
    };
}

} // namespace qiv::app

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "input/keymap_profile.hpp"
#include "shell/fluent_theme.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qiv::shell {

// Projects normalized guest touch coordinates [0, 1]^2 into screen pixels inside the letterboxed guest rect.
[[nodiscard]] std::pair<float, float> guest_norm_to_screen_pos(
    const GuestViewportRect& letterbox_rect,
    float nx,
    float ny) noexcept;

// Projects a screen pixel position inside the letterboxed guest rect back to clamped [0, 1]^2 coordinates.
[[nodiscard]] std::pair<float, float> screen_pos_to_guest_norm(
    const GuestViewportRect& letterbox_rect,
    float sx,
    float sy) noexcept;

struct KeymapEditorResult {
    bool apply_live = false;
    bool request_save = false;
    bool request_load = false;
    bool request_close = false;
    std::string profile_name;
    qiv::input::KeymapProfile profile{};
};

// Interactive semi-transparent visual Keymap Editor drawn over the live Android viewport.
// Allows dragging WASD D-Pad (with radius handle), Aim Crosshair, and Tap Keys (Slots 2..9),
// rebinding hotkeys via live key capture, and saving/loading named JSON profiles without ADB polling.
class KeymapEditor {
public:
    KeymapEditor() = default;

    void open(
        const qiv::input::KeymapProfile& active_profile,
        std::string_view active_profile_name,
        std::vector<std::string> available_profiles);
    void set_available_profiles(std::vector<std::string> profiles);
    void set_draft(const qiv::input::KeymapProfile& profile, std::string_view profile_name);
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept { return open_; }
    [[nodiscard]] bool capturing_key() const noexcept { return capture_mode_ != CaptureMode::None; }
    [[nodiscard]] const qiv::input::KeymapProfile& draft() const noexcept { return draft_; }
    [[nodiscard]] std::string_view save_profile_name() const noexcept { return save_name_buf_; }

    // Pure interaction rule: key rebind capture starts ONLY on a clean click release (deactivated without dragging).
    [[nodiscard]] static constexpr bool should_trigger_rebind_on_release(
        bool deactivated,
        bool was_dragged) noexcept {
        return deactivated && !was_dragged;
    }

    void begin_capture_slot(size_t slot_index) noexcept;
    void begin_capture_aim_toggle() noexcept;

    // Consumes a Win32 virtual-key press while capturing a hotkey.
    // Returns true if consumed; VK_ESCAPE cancels capture without mutating the bound key.
    [[nodiscard]] bool on_key_capture(uint32_t win_vk) noexcept;

    [[nodiscard]] KeymapEditorResult render(
        const GuestViewportRect& guest_vp,
        uint32_t guest_w,
        uint32_t guest_h,
        const FluentFonts& fonts,
        bool dark_theme,
        float dpi_scale = 1.0f);

private:
    enum class CaptureMode : uint8_t {
        None = 0,
        AimToggle,
        TapSlot,
    };

    bool open_ = false;
    bool pending_live_apply_ = false;
    bool active_widget_dragged_ = false;
    CaptureMode capture_mode_ = CaptureMode::None;
    size_t capture_slot_idx_ = 0u;
    float overlay_opacity_ = 0.45f;
    qiv::input::KeymapProfile draft_ = qiv::input::default_fps_profile();
    std::string active_profile_name_ = "Default FPS";
    char save_name_buf_[48] = "Custom FPS";
    std::vector<std::string> available_profiles_;
};

} // namespace qiv::shell

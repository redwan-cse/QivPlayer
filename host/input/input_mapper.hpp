// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_touch_abi.h>
#include "input/keymap_profile.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_set>

namespace qiv::input {

enum class InputMode : uint8_t {
    UiCursorFree = 0,
    AimLocked = 1,
};

class IInputSink {
public:
    virtual ~IInputSink() = default;
    virtual bool send_touch_frame(
        uint32_t slot_mask,
        std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
        uint64_t timestamp_us) noexcept = 0;
    virtual bool send_key_event(
        uint32_t linux_keycode,
        int32_t value,
        uint64_t timestamp_us) noexcept = 0;
    virtual bool send_scroll_event(
        int32_t delta_x,
        int32_t delta_y,
        uint64_t timestamp_us) noexcept = 0;
};

// Translates a Win32 Virtual-Key code into a Linux input-event-codes KEY_* value (0 if unmapped).
[[nodiscard]] uint32_t win_vk_to_linux_key(uint32_t win_vk, uint16_t scancode, bool extended) noexcept;

// Deterministic 2-state input mapper:
//   - UiCursorFree: direct letterbox-aware mouse click/drag -> Touch Slot 0, right-click -> KEY_BACK,
//     wheel -> scroll, keyboard -> qiv_kbd.
//   - AimLocked: WASD -> Slot 0 virtual thumbstick, raw mouse deltas -> Slot 1 infinite 360 camera
//     with atomic boundary lift/re-touch, configurable hotkeys -> Slots 2..9.
class InputMapper {
public:
    InputMapper(IInputSink& sink, KeymapProfile profile = default_fps_profile()) noexcept;

    void set_viewport(uint32_t win_w, uint32_t win_h, uint32_t guest_w, uint32_t guest_h) noexcept;
    void set_profile(KeymapProfile profile, uint64_t now_us) noexcept;
    void set_mode(InputMode mode, uint64_t now_us) noexcept;
    void toggle_mode(uint64_t now_us) noexcept;

    [[nodiscard]] InputMode mode() const noexcept { return mode_; }
    [[nodiscard]] const KeymapProfile& profile() const noexcept { return profile_; }
    [[nodiscard]] uint32_t active_touch_count() const noexcept;

    void on_mouse_button(int button, bool down, int32_t client_x, int32_t client_y, uint64_t now_us) noexcept;
    void on_mouse_move(int32_t client_x, int32_t client_y, uint64_t now_us) noexcept;
    void on_raw_mouse_delta(int32_t dx, int32_t dy, uint64_t now_us) noexcept;
    void on_mouse_wheel(int32_t wheel_delta, int32_t client_x, int32_t client_y, uint64_t now_us) noexcept;
    void on_key(uint32_t win_vk, uint16_t scancode, bool extended, bool down, uint64_t now_us) noexcept;

    // Atomically releases every active touch slot (0..9) and every held keyboard key.
    void release_all(uint64_t now_us) noexcept;

private:
    struct NormPoint {
        float x = 0.0f;
        float y = 0.0f;
    };

    [[nodiscard]] std::optional<NormPoint> client_to_guest_norm(
        int32_t client_x,
        int32_t client_y,
        bool clamp_if_outside) const noexcept;
    [[nodiscard]] static uint16_t norm_to_abs(float v) noexcept;
    [[nodiscard]] int32_t alloc_tracking_id() noexcept;
    void emit_slots(uint32_t slot_mask, uint64_t now_us) noexcept;
    void update_wasd_slot(uint64_t now_us) noexcept;

    IInputSink& sink_;
    KeymapProfile profile_{};
    InputMode mode_ = InputMode::UiCursorFree;

    uint32_t win_w_ = 1280u;
    uint32_t win_h_ = 720u;
    uint32_t guest_w_ = 1280u;
    uint32_t guest_h_ = 720u;

    std::array<QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots_{};
    int32_t next_tracking_id_ = 1;

    // UI_CURSOR_FREE state
    bool ui_left_down_ = false;

    // AIM_LOCKED state
    bool wasd_w_ = false;
    bool wasd_a_ = false;
    bool wasd_s_ = false;
    bool wasd_d_ = false;
    bool aim_active_ = false;
    float aim_x_ = 0.65f;
    float aim_y_ = 0.50f;
    bool aim_fire_down_ = false;
    bool aim_ads_down_ = false;

    // Held Linux keycodes forwarded to qiv_kbd (for guaranteed release on focus loss).
    std::unordered_set<uint32_t> held_keys_;
};

} // namespace qiv::input

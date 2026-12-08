// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_touch.hpp"
#include "input/input_mapper.hpp"

#include <Windows.h>

#include <cstdint>
#include <functional>
#include <optional>

namespace qiv::input {

// Thin adapter bridging IInputSink -> QivTouchDevice.
class QivTouchInputSink final : public IInputSink {
public:
    explicit QivTouchInputSink(qiv::devices::QivTouchDevice* device) noexcept : device_(device) {}

    void set_device(qiv::devices::QivTouchDevice* device) noexcept { device_ = device; }

    bool send_touch_frame(
        uint32_t slot_mask,
        std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
        uint64_t timestamp_us) noexcept override;

    bool send_key_event(
        uint32_t linux_keycode,
        int32_t value,
        uint64_t timestamp_us) noexcept override;

    bool send_scroll_event(
        int32_t delta_x,
        int32_t delta_y,
        uint64_t timestamp_us) noexcept override;

private:
    qiv::devices::QivTouchDevice* device_ = nullptr;
};

// Computes the client-space cursor-clip rectangle for Aim Lock, excluding top bar and right dock.
// Returns std::nullopt when the remaining guest area is degenerate (<2 px wide or tall).
[[nodiscard]] std::optional<RECT> compute_aim_clip_rect(
    RECT client_rc,
    uint32_t y_offset,
    uint32_t right_inset) noexcept;

// Win32 Raw Input (GetRawInputBuffer) + window message bridge driving InputMapper.
// Strictly unclips and restores the cursor and releases all held slots on focus loss or teardown.
class RawInputBridge {
public:
    struct Callbacks {
        std::function<bool()> ui_wants_mouse;
        std::function<bool()> ui_wants_keyboard;
        std::function<void()> on_toggle_hud;
        std::function<void()> on_screenshot;
        std::function<void()> on_toggle_fullscreen;
    };

    RawInputBridge(
        HWND hwnd,
        qiv::devices::QivTouchDevice* device,
        KeymapProfile profile = default_fps_profile(),
        Callbacks callbacks = {});
    ~RawInputBridge();

    RawInputBridge(const RawInputBridge&) = delete;
    RawInputBridge& operator=(const RawInputBridge&) = delete;

    void set_viewport(
        uint32_t win_w,
        uint32_t win_h,
        uint32_t guest_w,
        uint32_t guest_h,
        uint32_t y_offset = 0u,
        uint32_t right_inset = 0u) noexcept {
        const bool geom_changed =
            (viewport_win_w_ != win_w) ||
            (viewport_y_offset_ != y_offset) ||
            (viewport_right_inset_ != right_inset);
        viewport_win_w_ = win_w;
        viewport_y_offset_ = y_offset;
        viewport_right_inset_ = right_inset;
        mapper_.set_viewport(win_w, win_h, guest_w, guest_h);
        if (geom_changed && mapper_.mode() == InputMode::AimLocked) {
            sync_cursor_capture();
        }
    }

    [[nodiscard]] std::optional<LRESULT> handle_message(
        HWND hwnd,
        UINT msg,
        WPARAM wparam,
        LPARAM lparam) noexcept;

    [[nodiscard]] InputMode mode() const noexcept { return mapper_.mode(); }
    [[nodiscard]] const KeymapProfile& profile() const noexcept { return mapper_.profile(); }
    [[nodiscard]] uint32_t active_touch_count() const noexcept { return mapper_.active_touch_count(); }
    void set_profile(KeymapProfile profile) noexcept;
    void toggle_aim_lock() noexcept;
    void send_android_key_click(uint32_t linux_keycode) noexcept;
    void force_release_and_unlock() noexcept;

private:
    void sync_cursor_capture() noexcept;
    void drain_raw_input_buffer(uint64_t now_us) noexcept;
    [[nodiscard]] static uint64_t now_us() noexcept;

    HWND hwnd_ = nullptr;
    QivTouchInputSink sink_;
    InputMapper mapper_;
    Callbacks callbacks_{};
    bool focused_ = true;
    bool cursor_clipped_ = false;
    bool cursor_hidden_ = false;
    bool ui_left_captured_ = false;
    bool ui_right_captured_ = false;
    bool releasing_capture_ = false;
    uint32_t viewport_win_w_ = 0u;
    uint32_t viewport_y_offset_ = 0u;
    uint32_t viewport_right_inset_ = 0u;
};

} // namespace qiv::input

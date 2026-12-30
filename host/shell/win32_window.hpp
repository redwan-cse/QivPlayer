// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace qiv::shell {

struct WindowConfig {
    std::wstring title = L"QivPlayer";
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t min_track_width = 420;
    uint32_t min_track_height = 420;
    bool visible = true;
};

struct WindowGeometry {
    int32_t x = 0;
    int32_t y = 0;
    uint32_t client_w = 0u;
    uint32_t client_h = 0u;
};

using WndProcHook = std::function<std::optional<LRESULT>(HWND, UINT, WPARAM, LPARAM)>;

class Win32Window {
public:
    Win32Window() = default;
    ~Win32Window();

    Win32Window(Win32Window&&) noexcept;
    Win32Window& operator=(Win32Window&&) noexcept;
    Win32Window(const Win32Window&) = delete;
    Win32Window& operator=(const Win32Window&) = delete;

    [[nodiscard]] static std::expected<Win32Window, std::string> create(const WindowConfig& cfg);

    [[nodiscard]] bool pump_messages() noexcept;
    void wait_for_ui_event(HANDLE ipc_event, uint32_t timeout_ms) noexcept;
    void set_bring_to_front_message(UINT msg) noexcept;
    [[nodiscard]] uint64_t last_input_tick_ms() const noexcept;
    [[nodiscard]] HWND hwnd() const noexcept;
    [[nodiscard]] uint32_t client_width() const noexcept;
    [[nodiscard]] uint32_t client_height() const noexcept;
    [[nodiscard]] bool is_minimized() const noexcept;
    [[nodiscard]] bool is_maximized() const noexcept;
    [[nodiscard]] bool consume_resize_pending(uint32_t& out_width, uint32_t& out_height) noexcept;
    [[nodiscard]] bool consume_dpi_changed(uint32_t& out_dpi) noexcept;

    void set_fullscreen(bool enable) noexcept;
    [[nodiscard]] bool is_fullscreen() const noexcept;
    void set_always_on_top(bool enable) noexcept;
    [[nodiscard]] bool is_always_on_top() const noexcept;
    void set_window_position_and_client_size(
        int32_t x,
        int32_t y,
        uint32_t client_w,
        uint32_t client_h,
        bool move_position = true) noexcept;
    [[nodiscard]] std::optional<WindowGeometry> query_window_geometry() const noexcept;
    void set_custom_cursor_enabled(bool enabled) noexcept;
    void set_custom_cursor_rect(const RECT& client_rect) noexcept;

    void set_wndproc_hook(WndProcHook hook);

private:
    struct Impl;
    explicit Win32Window(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

// Builds a WORD-aligned 1 bpp top-down monochrome AND mask from 32-bit ARGB pixels for
// Win32 CreateBitmap(w, h, 1, 1, mask.data()): bit=1 where alpha==0 (transparent),
// bit=0 where alpha!=0 (opaque). Padding bits past width remain 1 (transparent).
[[nodiscard]] std::vector<uint8_t> build_custom_cursor_and_mask(
    std::span<const uint32_t> argb_pixels,
    uint32_t width,
    uint32_t height);

} // namespace qiv::shell

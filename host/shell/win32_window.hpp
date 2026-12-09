// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace qiv::shell {

struct WindowConfig {
    std::wstring title = L"QivPlayer";
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t min_track_width = 420;
    uint32_t min_track_height = 420;
    bool visible = true;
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
    [[nodiscard]] bool consume_resize_pending(uint32_t& out_width, uint32_t& out_height) noexcept;
    [[nodiscard]] bool consume_dpi_changed(uint32_t& out_dpi) noexcept;

    void set_fullscreen(bool enable) noexcept;
    [[nodiscard]] bool is_fullscreen() const noexcept;
    void set_always_on_top(bool enable) noexcept;
    [[nodiscard]] bool is_always_on_top() const noexcept;

    void set_wndproc_hook(WndProcHook hook);

private:
    struct Impl;
    explicit Win32Window(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace qiv::shell

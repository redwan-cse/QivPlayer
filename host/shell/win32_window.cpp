// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/win32_window.hpp"

#include <mutex>

namespace qiv::shell {

struct Win32Window::Impl {
    HWND hwnd = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t min_track_width = 420;
    uint32_t min_track_height = 420;
    UINT bring_to_front_msg = 0u;
    uint64_t last_input_tick_ms = 0ULL;
    bool minimized = false;
    bool should_close = false;
    bool resize_pending = false;
    bool dpi_changed_pending = false;
    uint32_t pending_dpi = 96u;
    bool fullscreen = false;
    bool always_on_top = false;
    bool custom_cursor_enabled = false;
    RECT custom_cursor_rect{0, 0, 0, 0};
    HCURSOR custom_cursor = nullptr;
    LONG saved_style = 0;
    WINDOWPLACEMENT saved_placement{};
    WndProcHook hook;

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            auto* self = static_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }

        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self != nullptr) {
            if (self->bring_to_front_msg != 0u && msg == self->bring_to_front_msg) {
                self->last_input_tick_ms = GetTickCount64();
                if (IsIconic(hwnd)) {
                    ShowWindow(hwnd, SW_RESTORE);
                } else {
                    ShowWindow(hwnd, SW_SHOW);
                }
                SetForegroundWindow(hwnd);
                return 0;
            }
            switch (msg) {
            case WM_MOUSEMOVE:
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONUP:
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP:
            case WM_CHAR:
            case WM_ACTIVATE:
            case WM_SETFOCUS:
            case WM_KILLFOCUS:
            case WM_SIZE:
            case WM_PAINT:
            case WM_DPICHANGED:
                self->last_input_tick_ms = GetTickCount64();
                break;
            default:
                break;
            }
        }
        if (self != nullptr && self->hook) {
            if (auto handled = self->hook(hwnd, msg, wparam, lparam); handled.has_value()) {
                return *handled;
            }
        }

        if (self != nullptr) {
            switch (msg) {
            case WM_GETMINMAXINFO: {
                if (!self->fullscreen) {
                    auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
                    if (mmi != nullptr) {
                        const UINT dpi = GetDpiForWindow(hwnd);
                        const int eff_dpi = dpi >= 96u ? static_cast<int>(dpi) : 96;
                        mmi->ptMinTrackSize.x = MulDiv(static_cast<int>(self->min_track_width), eff_dpi, 96);
                        mmi->ptMinTrackSize.y = MulDiv(static_cast<int>(self->min_track_height), eff_dpi, 96);
                        return 0;
                    }
                }
                break;
            }
            case WM_SIZE: {
                const uint32_t w = LOWORD(lparam);
                const uint32_t h = HIWORD(lparam);
                if (wparam == SIZE_MINIMIZED || w == 0 || h == 0) {
                    self->minimized = true;
                    self->width = 0;
                    self->height = 0;
                } else {
                    self->minimized = false;
                    self->width = w;
                    self->height = h;
                    self->resize_pending = true;
                }
                return 0;
            }
            case WM_DPICHANGED: {
                const uint32_t new_dpi = HIWORD(wparam);
                if (new_dpi >= 96u) {
                    self->pending_dpi = new_dpi;
                    self->dpi_changed_pending = true;
                }
                const auto* suggested = reinterpret_cast<const RECT*>(lparam);
                if (suggested != nullptr && !self->fullscreen) {
                    SetWindowPos(
                        hwnd,
                        nullptr,
                        suggested->left,
                        suggested->top,
                        suggested->right - suggested->left,
                        suggested->bottom - suggested->top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                }
                return 0;
            }
            case WM_CLOSE:
                self->should_close = true;
                DestroyWindow(hwnd);
                return 0;
            case WM_SETCURSOR: {
                if (LOWORD(lparam) == HTCLIENT && self->custom_cursor_enabled && self->custom_cursor != nullptr) {
                    POINT pt{};
                    if (GetCursorPos(&pt) != FALSE && ScreenToClient(hwnd, &pt) != FALSE &&
                        PtInRect(&self->custom_cursor_rect, pt) != FALSE) {
                        SetCursor(self->custom_cursor);
                        return TRUE;
                    }
                }
                break;
            }
            case WM_DESTROY:
                self->should_close = true;
                self->hwnd = nullptr;
                return 0;
            default:
                break;
            }
        }

        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
};

namespace {

constexpr wchar_t kWindowClassName[] = L"QivPlayerHostWindowClass";

bool ensure_window_class_registered(HINSTANCE hinstance, WNDPROC wnd_proc) noexcept {
    static std::once_flag once;
    static bool registered = false;
    std::call_once(once, [hinstance, wnd_proc]() {
        // Per-Monitor V2 DPI awareness so client dimensions match physical pixels.
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = hinstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kWindowClassName;

        const ATOM atom = RegisterClassExW(&wc);
        registered = (atom != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
    });
    return registered;
}

} // namespace

Win32Window::Win32Window(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Win32Window::Win32Window(Win32Window&&) noexcept = default;
Win32Window& Win32Window::operator=(Win32Window&&) noexcept = default;

Win32Window::~Win32Window() {
    if (impl_ != nullptr) {
        if (impl_->custom_cursor != nullptr) {
            DestroyIcon(impl_->custom_cursor);
            impl_->custom_cursor = nullptr;
        }
        if (impl_->hwnd != nullptr) {
            SetWindowLongPtrW(impl_->hwnd, GWLP_USERDATA, 0);
            DestroyWindow(impl_->hwnd);
            impl_->hwnd = nullptr;
        }
    }
}

std::expected<Win32Window, std::string> Win32Window::create(const WindowConfig& cfg) {
    if (cfg.width == 0 || cfg.height == 0) {
        return std::unexpected("Win32Window::create: width and height must be non-zero");
    }

    const HINSTANCE hinstance = GetModuleHandleW(nullptr);
    if (!ensure_window_class_registered(hinstance, &Impl::wnd_proc)) {
        return std::unexpected("Win32Window::create: RegisterClassExW failed");
    }

    auto impl = std::make_unique<Impl>();
    impl->width = cfg.width;
    impl->height = cfg.height;
    impl->min_track_width = cfg.min_track_width >= 200u ? cfg.min_track_width : 420u;
    impl->min_track_height = cfg.min_track_height >= 200u ? cfg.min_track_height : 420u;
    impl->last_input_tick_ms = GetTickCount64();

    const DWORD style = WS_OVERLAPPEDWINDOW;
    const DWORD ex_style = 0;

    RECT rect{0, 0, static_cast<LONG>(cfg.width), static_cast<LONG>(cfg.height)};
    const UINT dpi = GetDpiForSystem();
    if (!AdjustWindowRectExForDpi(&rect, style, FALSE, ex_style, dpi)) {
        AdjustWindowRectEx(&rect, style, FALSE, ex_style);
    }

    const int outer_w = rect.right - rect.left;
    const int outer_h = rect.bottom - rect.top;

    HWND hwnd = CreateWindowExW(
        ex_style,
        kWindowClassName,
        cfg.title.c_str(),
        style,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        outer_w,
        outer_h,
        nullptr,
        nullptr,
        hinstance,
        impl.get());
    if (hwnd == nullptr) {
        return std::unexpected("Win32Window::create: CreateWindowExW failed");
    }

    impl->hwnd = hwnd;
    RECT client{};
    if (GetClientRect(hwnd, &client)) {
        impl->width = static_cast<uint32_t>(client.right - client.left);
        impl->height = static_cast<uint32_t>(client.bottom - client.top);
    }
    impl->resize_pending = false;

    if (cfg.visible) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }

    return Win32Window(std::move(impl));
}

bool Win32Window::pump_messages() noexcept {
    if (impl_ == nullptr || impl_->should_close) {
        return false;
    }

    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            impl_->should_close = true;
            return false;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return !impl_->should_close && impl_->hwnd != nullptr;
}

void Win32Window::wait_for_ui_event(HANDLE ipc_event, uint32_t timeout_ms) noexcept {
    if (impl_ == nullptr || impl_->should_close) {
        return;
    }
    HANDLE handles[1]{ipc_event};
    const DWORD count = (ipc_event != nullptr) ? 1u : 0u;
    (void)MsgWaitForMultipleObjectsEx(
        count,
        count > 0u ? handles : nullptr,
        static_cast<DWORD>(timeout_ms),
        QS_ALLINPUT,
        MWMO_INPUTAVAILABLE);
}

void Win32Window::set_bring_to_front_message(UINT msg) noexcept {
    if (impl_ != nullptr) {
        impl_->bring_to_front_msg = msg;
    }
}

uint64_t Win32Window::last_input_tick_ms() const noexcept {
    return impl_ != nullptr ? impl_->last_input_tick_ms : 0ULL;
}

HWND Win32Window::hwnd() const noexcept {
    return impl_ ? impl_->hwnd : nullptr;
}

uint32_t Win32Window::client_width() const noexcept {
    return impl_ ? impl_->width : 0u;
}

uint32_t Win32Window::client_height() const noexcept {
    return impl_ ? impl_->height : 0u;
}

bool Win32Window::is_minimized() const noexcept {
    return impl_ ? impl_->minimized : true;
}

bool Win32Window::consume_resize_pending(uint32_t& out_width, uint32_t& out_height) noexcept {
    if (impl_ == nullptr || !impl_->resize_pending) {
        return false;
    }
    impl_->resize_pending = false;
    out_width = impl_->width;
    out_height = impl_->height;
    return true;
}

bool Win32Window::consume_dpi_changed(uint32_t& out_dpi) noexcept {
    if (impl_ == nullptr || !impl_->dpi_changed_pending) {
        return false;
    }
    impl_->dpi_changed_pending = false;
    out_dpi = impl_->pending_dpi;
    return true;
}

void Win32Window::set_fullscreen(bool enable) noexcept {
    if (impl_ == nullptr || impl_->hwnd == nullptr || impl_->fullscreen == enable) {
        return;
    }
    HWND hwnd = impl_->hwnd;
    if (enable) {
        impl_->saved_style = GetWindowLongW(hwnd, GWL_STYLE);
        impl_->saved_placement.length = sizeof(WINDOWPLACEMENT);
        (void)GetWindowPlacement(hwnd, &impl_->saved_placement);

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (GetMonitorInfoW(mon, &mi) != FALSE) {
            impl_->fullscreen = true;
            SetWindowLongW(hwnd, GWL_STYLE, impl_->saved_style & ~static_cast<LONG>(WS_OVERLAPPEDWINDOW));
            const RECT& rc = mi.rcMonitor;
            SetWindowPos(
                hwnd,
                impl_->always_on_top ? HWND_TOPMOST : HWND_TOP,
                rc.left,
                rc.top,
                rc.right - rc.left,
                rc.bottom - rc.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
    } else {
        impl_->fullscreen = false;
        const LONG restore_style = (impl_->saved_style != 0)
                                       ? impl_->saved_style
                                       : static_cast<LONG>(WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowLongW(hwnd, GWL_STYLE, restore_style);
        (void)SetWindowPlacement(hwnd, &impl_->saved_placement);
        SetWindowPos(
            hwnd,
            impl_->always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

bool Win32Window::is_fullscreen() const noexcept {
    return impl_ != nullptr && impl_->fullscreen;
}

void Win32Window::set_always_on_top(bool enable) noexcept {
    if (impl_ == nullptr || impl_->hwnd == nullptr) {
        return;
    }
    impl_->always_on_top = enable;
    SetWindowPos(
        impl_->hwnd,
        enable ? HWND_TOPMOST : HWND_NOTOPMOST,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

bool Win32Window::is_always_on_top() const noexcept {
    return impl_ != nullptr && impl_->always_on_top;
}

bool Win32Window::is_maximized() const noexcept {
    return impl_ != nullptr && impl_->hwnd != nullptr && IsZoomed(impl_->hwnd) != FALSE;
}

void Win32Window::set_window_position_and_client_size(
    int32_t x,
    int32_t y,
    uint32_t client_w,
    uint32_t client_h,
    bool move_position) noexcept {
    if (impl_ == nullptr || impl_->hwnd == nullptr || impl_->fullscreen || impl_->minimized ||
        IsIconic(impl_->hwnd) != FALSE || IsZoomed(impl_->hwnd) != FALSE ||
        client_w < 200u || client_h < 200u) {
        return;
    }
    HWND hwnd = impl_->hwnd;
    const DWORD style = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
    const DWORD ex_style = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_EXSTYLE));
    RECT rc{0, 0, static_cast<LONG>(client_w), static_cast<LONG>(client_h)};
    const UINT dpi = GetDpiForWindow(hwnd);
    if (dpi >= 96u) {
        if (!AdjustWindowRectExForDpi(&rc, style, FALSE, ex_style, dpi)) {
            AdjustWindowRectEx(&rc, style, FALSE, ex_style);
        }
    } else {
        AdjustWindowRectEx(&rc, style, FALSE, ex_style);
    }
    const int outer_w = rc.right - rc.left;
    const int outer_h = rc.bottom - rc.top;
    UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
    if (!move_position) {
        flags |= SWP_NOMOVE;
    }
    SetWindowPos(hwnd, nullptr, x, y, outer_w, outer_h, flags);
}

std::optional<WindowGeometry> Win32Window::query_window_geometry() const noexcept {
    if (impl_ == nullptr || impl_->hwnd == nullptr || impl_->fullscreen || impl_->minimized ||
        IsIconic(impl_->hwnd) != FALSE || IsZoomed(impl_->hwnd) != FALSE) {
        return std::nullopt;
    }
    RECT wr{};
    RECT cr{};
    if (GetWindowRect(impl_->hwnd, &wr) == FALSE || GetClientRect(impl_->hwnd, &cr) == FALSE) {
        return std::nullopt;
    }
    const int32_t cw = static_cast<int32_t>(cr.right - cr.left);
    const int32_t ch = static_cast<int32_t>(cr.bottom - cr.top);
    if (cw < 200 || ch < 200) {
        return std::nullopt;
    }
    return WindowGeometry{
        static_cast<int32_t>(wr.left),
        static_cast<int32_t>(wr.top),
        static_cast<uint32_t>(cw),
        static_cast<uint32_t>(ch),
    };
}

std::vector<uint8_t> build_custom_cursor_and_mask(
    std::span<const uint32_t> argb_pixels,
    uint32_t width,
    uint32_t height) {
    if (width == 0u || height == 0u || width > 256u || height > 256u) {
        return {};
    }
    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (argb_pixels.size() < pixel_count) {
        return {};
    }
    // Win32 CreateBitmap(1, 1) requires each monochrome scanline to be 16-bit (WORD) aligned.
    const size_t row_bytes = ((static_cast<size_t>(width) + 15u) / 16u) * 2u;
    std::vector<uint8_t> mask(row_bytes * static_cast<size_t>(height), 0xFFu);
    for (uint32_t y = 0u; y < height; ++y) {
        const size_t row_off = static_cast<size_t>(y) * row_bytes;
        const size_t px_row = static_cast<size_t>(y) * static_cast<size_t>(width);
        for (uint32_t x = 0u; x < width; ++x) {
            if ((argb_pixels[px_row + x] & 0xFF000000u) != 0u) {
                const uint8_t bit = static_cast<uint8_t>(1u << (7u - (x & 7u)));
                mask[row_off + (x >> 3u)] &= static_cast<uint8_t>(~bit);
            }
        }
    }
    return mask;
}

namespace {

HCURSOR create_qiv_custom_cursor() noexcept {
    // Synthesize a clean 24x24 high-contrast QivPlayer pointer (crisp white outline + #2563EB fill).
    constexpr int kSz = 24;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = kSz;
    bi.bV5Height = -kSz; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP color_bmp = CreateDIBSection(
        hdc, reinterpret_cast<const BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (color_bmp == nullptr || bits == nullptr) {
        if (color_bmp != nullptr) {
            DeleteObject(color_bmp);
        }
        return nullptr;
    }

    auto* px = static_cast<uint32_t*>(bits);
    for (int i = 0; i < kSz * kSz; ++i) {
        px[i] = 0x00000000u;
    }
    // Classic clean arrow silhouette inside top-left 18x20 region (hotspot at 0,0).
    for (int y = 0; y < 18; ++y) {
        const int max_x = (y < 13) ? y : (y == 13 ? 8 : (y == 14 ? 5 : 17 - y));
        for (int x = 0; x <= max_x && x < kSz; ++x) {
            const bool border = (x == 0 || x == max_x || y == 17 || (y == 13 && x >= 5));
            px[y * kSz + x] = border ? 0xFFFFFFFFu : 0xFF2563EBu;
        }
    }

    const auto mask_bits = build_custom_cursor_and_mask(
        std::span<const uint32_t>(px, static_cast<size_t>(kSz * kSz)),
        static_cast<uint32_t>(kSz),
        static_cast<uint32_t>(kSz));
    if (mask_bits.empty()) {
        DeleteObject(color_bmp);
        return nullptr;
    }
    HBITMAP mask_bmp = CreateBitmap(kSz, kSz, 1, 1, mask_bits.data());
    if (mask_bmp == nullptr) {
        DeleteObject(color_bmp);
        return nullptr;
    }
    ICONINFO ii{};
    ii.fIcon = FALSE;
    ii.xHotspot = 0;
    ii.yHotspot = 0;
    ii.hbmMask = mask_bmp;
    ii.hbmColor = color_bmp;
    HCURSOR cur = CreateIconIndirect(&ii);
    DeleteObject(mask_bmp);
    DeleteObject(color_bmp);
    return cur;
}

} // namespace

void Win32Window::set_custom_cursor_enabled(bool enabled) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->custom_cursor_enabled = enabled;
    if (enabled && impl_->custom_cursor == nullptr) {
        impl_->custom_cursor = create_qiv_custom_cursor();
    }
}

void Win32Window::set_custom_cursor_rect(const RECT& client_rect) noexcept {
    if (impl_ != nullptr) {
        impl_->custom_cursor_rect = client_rect;
    }
}

void Win32Window::set_wndproc_hook(WndProcHook hook) {
    if (impl_ != nullptr) {
        impl_->hook = std::move(hook);
    }
}

} // namespace qiv::shell

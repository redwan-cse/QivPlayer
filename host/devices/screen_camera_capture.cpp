// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/screen_camera_capture.hpp"
#include "devices/webcam_capture.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstring>

namespace qiv::devices {

namespace {

constexpr wchar_t kOverlayClassName[] = L"QivPlayerScreenCameraFrame";
constexpr COLORREF kTransparentKey = RGB(255, 0, 255);
constexpr int kBorderThickness = 4;
constexpr int kTitleBarHeight = 24;

struct ScreenOverlayDragState {
    bool dragging = false;
    POINT grab_cursor{};
    RECT grab_rect{};
};

LRESULT CALLBACK screen_camera_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* drag = reinterpret_cast<ScreenOverlayDragState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCHITTEST: {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            RECT rc{};
            GetWindowRect(hwnd, &rc);
            if (pt.y - rc.top <= kTitleBarHeight + kBorderThickness ||
                pt.x - rc.left <= kBorderThickness + 4 ||
                rc.right - pt.x <= kBorderThickness + 4 ||
                rc.bottom - pt.y <= kBorderThickness + 4) {
                return HTCLIENT;
            }
            return HTTRANSPARENT;
        }
        case WM_LBUTTONDOWN: {
            if (drag != nullptr && GetCursorPos(&drag->grab_cursor) != FALSE &&
                GetWindowRect(hwnd, &drag->grab_rect) != FALSE) {
                drag->dragging = true;
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (drag != nullptr && drag->dragging) {
                if ((wp & MK_LBUTTON) == 0u) {
                    drag->dragging = false;
                    ReleaseCapture();
                } else {
                    POINT cur{};
                    if (GetCursorPos(&cur) != FALSE) {
                        const int nx = drag->grab_rect.left + (cur.x - drag->grab_cursor.x);
                        const int ny = drag->grab_rect.top + (cur.y - drag->grab_cursor.y);
                        SetWindowPos(hwnd, nullptr, nx, ny, 0, 0,
                                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                }
            }
            return 0;
        }
        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED: {
            if (drag != nullptr && drag->dragging) {
                drag->dragging = false;
                if (msg == WM_LBUTTONUP) {
                    ReleaseCapture();
                }
            }
            return 0;
        }
        case WM_CLOSE:
            // Overlay lifetime is owned strictly by the active guest camera stream.
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (hdc != nullptr) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                HBRUSH key_brush = CreateSolidBrush(kTransparentKey);
                FillRect(hdc, &rc, key_brush);
                DeleteObject(key_brush);

                // Top draggable header bar
                RECT header{0, 0, rc.right, kTitleBarHeight};
                HBRUSH hdr_brush = CreateSolidBrush(RGB(16, 132, 92));
                FillRect(hdc, &header, hdr_brush);
                DeleteObject(hdr_brush);

                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, RGB(255, 255, 255));
                RECT text_rc{8, 2, rc.right - 8, kTitleBarHeight - 2};
                DrawTextW(hdc, L"QivPlayer Virtual Camera (Drag to move)", -1, &text_rc,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE);

                // Outer green capture border around the transparent region
                HPEN pen = CreatePen(PS_SOLID, kBorderThickness, RGB(34, 197, 94));
                HGDIOBJ old_pen = SelectObject(hdc, pen);
                HGDIOBJ old_brush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
                Rectangle(hdc, kBorderThickness / 2, kTitleBarHeight,
                          rc.right - kBorderThickness / 2, rc.bottom - kBorderThickness / 2);
                SelectObject(hdc, old_brush);
                SelectObject(hdc, old_pen);
                DeleteObject(pen);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void ensure_overlay_class_registered() noexcept {
    static const bool kRegistered = []() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = screen_camera_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
        wc.lpszClassName = kOverlayClassName;
        return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }();
    (void)kRegistered;
}

} // namespace

struct ScreenCameraCaptureSession::Impl {
    HWND hwnd = nullptr;
    bool created_overlay = false;
    ScreenOverlayDragState drag_state{};
    HDC mem_dc = nullptr;
    HBITMAP dib_bmp = nullptr;
    HGDIOBJ old_bmp = nullptr;
    uint8_t* dib_bits = nullptr;
    uint32_t cap_w = 0u;
    uint32_t cap_h = 0u;

    void close() noexcept {
        if (mem_dc != nullptr) {
            if (old_bmp != nullptr) {
                SelectObject(mem_dc, old_bmp);
                old_bmp = nullptr;
            }
            DeleteDC(mem_dc);
            mem_dc = nullptr;
        }
        if (dib_bmp != nullptr) {
            DeleteObject(dib_bmp);
            dib_bmp = nullptr;
        }
        dib_bits = nullptr;
        if (hwnd != nullptr) {
            if (drag_state.dragging) {
                ReleaseCapture();
                drag_state.dragging = false;
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        created_overlay = false;
        cap_w = 0u;
        cap_h = 0u;
    }

    ~Impl() { close(); }
};

ScreenCameraCaptureSession::ScreenCameraCaptureSession() : impl_(std::make_unique<Impl>()) {}
ScreenCameraCaptureSession::~ScreenCameraCaptureSession() { close(); }

bool ScreenCameraCaptureSession::is_open() const noexcept {
    if (!impl_ || impl_->mem_dc == nullptr || impl_->dib_bits == nullptr) {
        return false;
    }
    if (impl_->created_overlay && (impl_->hwnd == nullptr || IsWindow(impl_->hwnd) == FALSE)) {
        return false;
    }
    return true;
}

void ScreenCameraCaptureSession::close() noexcept {
    if (impl_) {
        impl_->close();
    }
}

bool ScreenCameraCaptureSession::open(uint32_t width, uint32_t height) noexcept {
    close();
    const uint32_t w = std::clamp(width, 160u, 1280u);
    const uint32_t h = std::clamp(height, 120u, 720u);

    ensure_overlay_class_registered();

    const int screen_w = std::max(320, GetSystemMetrics(SM_CXSCREEN));
    const int screen_h = std::max(240, GetSystemMetrics(SM_CYSCREEN));
    const int win_w = static_cast<int>(w) + kBorderThickness * 2;
    const int win_h = static_cast<int>(h) + kTitleBarHeight + kBorderThickness * 2;
    const int pos_x = std::max(0, (screen_w - win_w) / 2);
    const int pos_y = std::max(0, (screen_h - win_h) / 2);

    impl_->hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOverlayClassName,
        L"QivPlayer Virtual Camera",
        WS_POPUP,
        pos_x, pos_y, win_w, win_h,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (impl_->hwnd != nullptr) {
        impl_->created_overlay = true;
        impl_->drag_state = {};
        SetWindowLongPtrW(impl_->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&impl_->drag_state));
        (void)SetLayeredWindowAttributes(impl_->hwnd, kTransparentKey, 230, LWA_COLORKEY | LWA_ALPHA);
        // Hide the overlay frame itself from desktop BitBlt / capture APIs.
        (void)SetWindowDisplayAffinity(impl_->hwnd, WDA_EXCLUDEFROMCAPTURE);
        ShowWindow(impl_->hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(impl_->hwnd);
    }

    HDC screen_dc = GetDC(nullptr);
    if (screen_dc == nullptr) {
        close();
        return false;
    }
    impl_->mem_dc = CreateCompatibleDC(screen_dc);
    ReleaseDC(nullptr, screen_dc);
    if (impl_->mem_dc == nullptr) {
        close();
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(w);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(h); // Top-down BGRA32
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    impl_->dib_bmp = CreateDIBSection(impl_->mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0u);
    if (impl_->dib_bmp == nullptr || bits == nullptr) {
        close();
        return false;
    }
    impl_->old_bmp = SelectObject(impl_->mem_dc, impl_->dib_bmp);
    impl_->dib_bits = static_cast<uint8_t*>(bits);
    impl_->cap_w = w;
    impl_->cap_h = h;
    return true;
}

bool ScreenCameraCaptureSession::capture_frame_nv12(
    uint8_t* dst_nv12,
    size_t dst_capacity,
    uint32_t dst_w,
    uint32_t dst_h,
    uint32_t dst_stride) noexcept {
    if (!is_open() || dst_nv12 == nullptr || dst_w < 2u || dst_h < 2u || dst_stride < dst_w) {
        return false;
    }
    const size_t needed =
        static_cast<size_t>(dst_stride) * dst_h + static_cast<size_t>(dst_stride) * (dst_h / 2u);
    if (dst_capacity < needed) {
        return false;
    }

    // Pump overlay window messages on this capture thread so dragging stays smooth.
    if (impl_->hwnd != nullptr) {
        MSG msg{};
        while (PeekMessageW(&msg, impl_->hwnd, 0u, 0u, PM_REMOVE) != FALSE) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    int src_x = 0;
    int src_y = 0;
    if (impl_->hwnd != nullptr && IsWindow(impl_->hwnd) != FALSE) {
        RECT rc{};
        if (GetWindowRect(impl_->hwnd, &rc) != FALSE) {
            src_x = rc.left + kBorderThickness;
            src_y = rc.top + kTitleBarHeight;
        }
    }

    HDC screen_dc = GetDC(nullptr);
    if (screen_dc == nullptr) {
        return false;
    }
    const BOOL blt_ok = BitBlt(
        impl_->mem_dc, 0, 0,
        static_cast<int>(impl_->cap_w), static_cast<int>(impl_->cap_h),
        screen_dc, src_x, src_y, SRCCOPY);
    ReleaseDC(nullptr, screen_dc);
    if (blt_ok == FALSE) {
        return false;
    }

    uint8_t* dst_y = dst_nv12;
    uint8_t* dst_uv = dst_nv12 + static_cast<size_t>(dst_stride) * dst_h;
    convert_bgra32_to_nv12(
        impl_->dib_bits, impl_->cap_w * 4u, impl_->cap_w, impl_->cap_h,
        dst_y, dst_uv, dst_w, dst_h, dst_stride);
    return true;
}

} // namespace qiv::devices

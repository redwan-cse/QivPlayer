// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "input/raw_input_bridge.hpp"

#include <windowsx.h>

#include <array>
#include <chrono>

namespace qiv::input {

bool QivTouchInputSink::send_touch_frame(
    uint32_t slot_mask,
    std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
    uint64_t timestamp_us) noexcept {
    return device_ != nullptr && device_->push_touch_frame(slot_mask, slots, timestamp_us);
}

bool QivTouchInputSink::send_key_event(
    uint32_t linux_keycode,
    int32_t value,
    uint64_t timestamp_us) noexcept {
    return device_ != nullptr && device_->push_key_event(linux_keycode, value, timestamp_us);
}

bool QivTouchInputSink::send_scroll_event(
    int32_t delta_x,
    int32_t delta_y,
    uint64_t timestamp_us) noexcept {
    return device_ != nullptr && device_->push_scroll_event(delta_x, delta_y, timestamp_us);
}

RawInputBridge::RawInputBridge(
    HWND hwnd,
    qiv::devices::QivTouchDevice* device,
    KeymapProfile profile,
    Callbacks callbacks)
    : hwnd_(hwnd),
      sink_(device),
      mapper_(sink_, profile),
      callbacks_(std::move(callbacks)),
      focused_(hwnd != nullptr && GetForegroundWindow() == hwnd) {
    if (hwnd_ != nullptr) {
        RAWINPUTDEVICE rids[1]{};
        rids[0].usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
        rids[0].usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
        rids[0].dwFlags = 0;
        rids[0].hwndTarget = hwnd_;
        (void)RegisterRawInputDevices(rids, 1u, sizeof(RAWINPUTDEVICE));
    }
}

RawInputBridge::~RawInputBridge() {
    force_release_and_unlock();
}

uint64_t RawInputBridge::now_us() noexcept {
    const auto dur = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(dur).count());
}

std::optional<RECT> compute_aim_clip_rect(
    RECT client_rc,
    uint32_t y_offset,
    uint32_t right_inset) noexcept {
    client_rc.top += static_cast<LONG>(y_offset);
    client_rc.right -= static_cast<LONG>(right_inset);
    if (client_rc.right - client_rc.left < 2 || client_rc.bottom - client_rc.top < 2) {
        return std::nullopt;
    }
    return client_rc;
}

void RawInputBridge::sync_cursor_capture() noexcept {
    const bool want_lock = focused_ && (mapper_.mode() == InputMode::AimLocked) && (hwnd_ != nullptr);
    if (want_lock) {
        RECT rc{};
        if (GetClientRect(hwnd_, &rc) != FALSE) {
            if (const auto clip = compute_aim_clip_rect(rc, viewport_y_offset_, viewport_right_inset_);
                clip.has_value()) {
                POINT tl{clip->left, clip->top};
                POINT br{clip->right, clip->bottom};
                ClientToScreen(hwnd_, &tl);
                ClientToScreen(hwnd_, &br);
                RECT screen_rc{tl.x, tl.y, br.x, br.y};
                if (ClipCursor(&screen_rc) != FALSE) {
                    cursor_clipped_ = true;
                }
            } else if (cursor_clipped_) {
                ClipCursor(nullptr);
                cursor_clipped_ = false;
            }
        }
        if (!cursor_hidden_) {
            ShowCursor(FALSE);
            cursor_hidden_ = true;
        }
    } else {
        if (cursor_clipped_) {
            ClipCursor(nullptr);
            cursor_clipped_ = false;
        }
        if (cursor_hidden_) {
            ShowCursor(TRUE);
            cursor_hidden_ = false;
        }
    }
}

void RawInputBridge::set_profile(KeymapProfile profile) noexcept {
    mapper_.set_profile(profile, now_us());
    sync_cursor_capture();
}

void RawInputBridge::toggle_aim_lock() noexcept {
    const uint64_t ts = now_us();
    const InputMode next = (mapper_.mode() == InputMode::AimLocked)
                               ? InputMode::UiCursorFree
                               : InputMode::AimLocked;
    mapper_.set_mode(next, ts);
    sync_cursor_capture();
}

void RawInputBridge::send_android_key_click(uint32_t linux_keycode) noexcept {
    if (linux_keycode == 0u) {
        return;
    }
    const uint64_t ts = now_us();
    (void)sink_.send_key_event(linux_keycode, 1, ts);
    (void)sink_.send_key_event(linux_keycode, 0, ts + 1000ULL);
}

void RawInputBridge::force_release_and_unlock() noexcept {
    const bool had_capture = ui_left_captured_;
    ui_left_captured_ = false;
    ui_right_captured_ = false;
    if (had_capture && hwnd_ != nullptr && GetCapture() == hwnd_) {
        releasing_capture_ = true;
        ReleaseCapture();
        releasing_capture_ = false;
    }
    mapper_.release_all(now_us());
    if (mapper_.mode() == InputMode::AimLocked) {
        mapper_.set_mode(InputMode::UiCursorFree, now_us());
    }
    sync_cursor_capture();
}

void RawInputBridge::drain_raw_input_buffer(uint64_t ts) noexcept {
    alignas(8) std::array<uint8_t, 4096> buf{};
    for (int iter = 0; iter < 8; ++iter) {
        UINT size = static_cast<UINT>(buf.size());
        const UINT count = GetRawInputBuffer(
            reinterpret_cast<PRAWINPUT>(buf.data()),
            &size,
            sizeof(RAWINPUTHEADER));
        if (count == 0u || count == static_cast<UINT>(-1)) {
            break;
        }
        size_t offset = 0u;
        for (UINT i = 0u; i < count && offset + sizeof(RAWINPUTHEADER) <= buf.size(); ++i) {
            const auto* cur = reinterpret_cast<const RAWINPUT*>(buf.data() + offset);
            const size_t item_size = cur->header.dwSize;
            if (item_size < sizeof(RAWINPUTHEADER) || offset + item_size > buf.size()) {
                break;
            }
            if (cur->header.dwType == RIM_TYPEMOUSE &&
                item_size >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) &&
                (cur->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0u) {
                const int32_t dx = static_cast<int32_t>(cur->data.mouse.lLastX);
                const int32_t dy = static_cast<int32_t>(cur->data.mouse.lLastY);
                if (dx != 0 || dy != 0) {
                    mapper_.on_raw_mouse_delta(dx, dy, ts);
                }
            }
            offset = (offset + item_size + 7u) & ~static_cast<size_t>(7u);
        }
    }
}

std::optional<LRESULT> RawInputBridge::handle_message(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    const uint64_t ts = now_us();

    switch (msg) {
        case WM_SETFOCUS:
            focused_ = true;
            sync_cursor_capture();
            return std::nullopt;

        case WM_MOVE:
        case WM_WINDOWPOSCHANGED:
            if (mapper_.mode() == InputMode::AimLocked) {
                sync_cursor_capture();
            }
            return std::nullopt;

        case WM_KILLFOCUS:
            focused_ = false;
            ui_left_captured_ = false;
            ui_right_captured_ = false;
            mapper_.release_all(ts);
            if (mapper_.mode() == InputMode::AimLocked) {
                mapper_.set_mode(InputMode::UiCursorFree, ts);
            }
            sync_cursor_capture();
            return std::nullopt;

        case WM_CAPTURECHANGED:
            // Do NOT clear focused_ on WM_CAPTURECHANGED: ReleaseCapture() on mouse-up and ImGui
            // drags dispatch WM_CAPTURECHANGED while the window still retains keyboard focus.
            if (!releasing_capture_ && reinterpret_cast<HWND>(lparam) != hwnd && ui_left_captured_) {
                ui_left_captured_ = false;
                mapper_.on_mouse_button(0, false, 0, 0, ts);
            }
            return std::nullopt;

        case WM_SIZE:
            if (wparam == SIZE_MINIMIZED) {
                focused_ = false;
                force_release_and_unlock();
            } else if (mapper_.mode() == InputMode::AimLocked) {
                sync_cursor_capture();
            }
            return std::nullopt;

        case WM_ACTIVATE:
            if (LOWORD(wparam) == WA_INACTIVE) {
                focused_ = false;
                ui_left_captured_ = false;
                ui_right_captured_ = false;
                mapper_.release_all(ts);
                if (mapper_.mode() == InputMode::AimLocked) {
                    mapper_.set_mode(InputMode::UiCursorFree, ts);
                }
                sync_cursor_capture();
            } else {
                focused_ = true;
                sync_cursor_capture();
            }
            return std::nullopt;

        case WM_INPUT: {
            if (mapper_.mode() != InputMode::AimLocked || !focused_) {
                return std::nullopt;
            }
            // Read the triggering RAWINPUT first, then drain any queued batched packets.
            alignas(8) std::array<uint8_t, 128> single{};
            UINT sz = static_cast<UINT>(single.size());
            if (GetRawInputData(
                    reinterpret_cast<HRAWINPUT>(lparam),
                    RID_INPUT,
                    single.data(),
                    &sz,
                    sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
                const auto* ri = reinterpret_cast<const RAWINPUT*>(single.data());
                if (sz >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) &&
                    ri->header.dwType == RIM_TYPEMOUSE &&
                    (ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0u) {
                    const int32_t dx = static_cast<int32_t>(ri->data.mouse.lLastX);
                    const int32_t dy = static_cast<int32_t>(ri->data.mouse.lLastY);
                    if (dx != 0 || dy != 0) {
                        mapper_.on_raw_mouse_delta(dx, dy, ts);
                    }
                }
            }
            drain_raw_input_buffer(ts);
            return 0;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP: {
            const bool down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN);
            const int button = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? 0 : 1;
            const int32_t raw_x = GET_X_LPARAM(lparam);
            const int32_t raw_y = GET_Y_LPARAM(lparam);
            const int32_t y_off = static_cast<int32_t>(viewport_y_offset_);
            if (mapper_.mode() == InputMode::UiCursorFree) {
                if (down) {
                    if (raw_y < y_off ||
                        (viewport_win_w_ > 0u && raw_x >= static_cast<int32_t>(viewport_win_w_))) {
                        return std::nullopt;
                    }
                    if (callbacks_.ui_wants_mouse && callbacks_.ui_wants_mouse()) {
                        return std::nullopt;
                    }
                    if (button == 0) {
                        SetCapture(hwnd);
                        ui_left_captured_ = true;
                    } else {
                        ui_right_captured_ = true;
                    }
                } else {
                    if (button == 0 && !ui_left_captured_) {
                        return std::nullopt;
                    }
                    if (button == 1 && !ui_right_captured_) {
                        return std::nullopt;
                    }
                }
            }
            const int32_t mapped_y = (raw_y >= y_off) ? (raw_y - y_off) : 0;
            mapper_.on_mouse_button(button, down, raw_x, mapped_y, ts);
            if (!down) {
                if (button == 0 && ui_left_captured_) {
                    ui_left_captured_ = false;
                    if (GetCapture() == hwnd) {
                        releasing_capture_ = true;
                        ReleaseCapture();
                        releasing_capture_ = false;
                    }
                } else if (button == 1) {
                    ui_right_captured_ = false;
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (mapper_.mode() == InputMode::UiCursorFree) {
                const int32_t raw_x = GET_X_LPARAM(lparam);
                const int32_t raw_y = GET_Y_LPARAM(lparam);
                const int32_t y_off = static_cast<int32_t>(viewport_y_offset_);
                if (!ui_left_captured_) {
                    if (raw_y < y_off ||
                        (viewport_win_w_ > 0u && raw_x >= static_cast<int32_t>(viewport_win_w_))) {
                        return std::nullopt;
                    }
                    if (callbacks_.ui_wants_mouse && callbacks_.ui_wants_mouse()) {
                        return std::nullopt;
                    }
                }
                const int32_t mapped_y = (raw_y >= y_off) ? (raw_y - y_off) : 0;
                mapper_.on_mouse_move(raw_x, mapped_y, ts);
            }
            return std::nullopt;
        }

        case WM_MOUSEWHEEL: {
            if (mapper_.mode() == InputMode::UiCursorFree) {
                if (callbacks_.ui_wants_mouse && callbacks_.ui_wants_mouse()) {
                    return std::nullopt;
                }
                POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                ScreenToClient(hwnd, &pt);
                const int32_t y_off = static_cast<int32_t>(viewport_y_offset_);
                if (pt.y < y_off ||
                    (viewport_win_w_ > 0u && pt.x >= static_cast<int32_t>(viewport_win_w_))) {
                    return std::nullopt;
                }
                mapper_.on_mouse_wheel(GET_WHEEL_DELTA_WPARAM(wparam), pt.x, pt.y - y_off, ts);
                return 0;
            }
            return std::nullopt;
        }

        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP: {
            const bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            const bool repeat = down && ((lparam & (1LL << 30)) != 0);
            const uint32_t vk = static_cast<uint32_t>(wparam);
            const uint16_t sc = static_cast<uint16_t>((lparam >> 16) & 0xFFu);
            const bool ext = (lparam & (1LL << 24)) != 0;

            if (vk == VK_F2) {
                if (down && !repeat && callbacks_.on_toggle_hud) {
                    callbacks_.on_toggle_hud();
                }
                return 0;
            }
            if (vk == VK_F11) {
                if (down && !repeat && callbacks_.on_toggle_fullscreen) {
                    callbacks_.on_toggle_fullscreen();
                }
                return 0;
            }
            if (vk == VK_F12) {
                if (down && !repeat && callbacks_.on_screenshot) {
                    callbacks_.on_screenshot();
                }
                return 0;
            }
            if (mapper_.mode() == InputMode::UiCursorFree &&
                callbacks_.ui_wants_keyboard && callbacks_.ui_wants_keyboard()) {
                return std::nullopt;
            }
            // Prevent repeat toggling of AimLocked mode when holding F1.
            if (vk == mapper_.profile().toggle_aim_vk) {
                if (down && !repeat) {
                    mapper_.on_key(vk, sc, ext, true, ts);
                    sync_cursor_capture();
                }
                return 0;
            }
            mapper_.on_key(vk, sc, ext, down, ts);
            sync_cursor_capture();
            return 0;
        }

        default:
            return std::nullopt;
    }
}

} // namespace qiv::input

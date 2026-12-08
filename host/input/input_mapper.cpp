// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "input/input_mapper.hpp"

#include <algorithm>
#include <cmath>

namespace qiv::input {

namespace {

constexpr uint32_t kLinuxKeyEsc = 1u;
constexpr uint32_t kLinuxKeyBackspace = 14u;
constexpr uint32_t kLinuxKeyTab = 15u;
constexpr uint32_t kLinuxKeyEnter = 28u;
constexpr uint32_t kLinuxKeyLeftCtrl = 29u;
constexpr uint32_t kLinuxKeyLeftShift = 42u;
constexpr uint32_t kLinuxKeyRightShift = 54u;
constexpr uint32_t kLinuxKeyKpAsterisk = 55u;
constexpr uint32_t kLinuxKeyLeftAlt = 56u;
constexpr uint32_t kLinuxKeySpace = 57u;
constexpr uint32_t kLinuxKeyCapsLock = 58u;
constexpr uint32_t kLinuxKeyKpMinus = 74u;
constexpr uint32_t kLinuxKeyKpPlus = 78u;
constexpr uint32_t kLinuxKeyRightCtrl = 97u;
constexpr uint32_t kLinuxKeyKpSlash = 98u;
constexpr uint32_t kLinuxKeyRightAlt = 100u;
constexpr uint32_t kLinuxKeyUp = 103u;
constexpr uint32_t kLinuxKeyPageUp = 104u;
constexpr uint32_t kLinuxKeyLeft = 105u;
constexpr uint32_t kLinuxKeyRight = 106u;
constexpr uint32_t kLinuxKeyEnd = 107u;
constexpr uint32_t kLinuxKeyDown = 108u;
constexpr uint32_t kLinuxKeyPageDown = 109u;
constexpr uint32_t kLinuxKeyInsert = 110u;
constexpr uint32_t kLinuxKeyDelete = 111u;
constexpr uint32_t kLinuxKeyVolumeDown = 114u;
constexpr uint32_t kLinuxKeyVolumeUp = 115u;
constexpr uint32_t kLinuxKeyPower = 116u;
constexpr uint32_t kLinuxKeyBack = 158u;
constexpr uint32_t kLinuxKeyHomepage = 172u;
constexpr uint32_t kLinuxKeyAppSelect = 580u;

constexpr float kDefaultAimFireX = 0.86f;
constexpr float kDefaultAimFireY = 0.78f;
constexpr float kDefaultAimAdsX = 0.86f;
constexpr float kDefaultAimAdsY = 0.52f;

} // namespace

uint32_t win_vk_to_linux_key(uint32_t win_vk, uint16_t /*scancode*/, bool /*extended*/) noexcept {
    // Letters A..Z -> Linux KEY_A..KEY_Z (QWERTY table)
    static constexpr uint32_t kAlphaKeys[26] = {
        30u /*A*/, 48u /*B*/, 46u /*C*/, 32u /*D*/, 18u /*E*/, 33u /*F*/, 34u /*G*/,
        35u /*H*/, 23u /*I*/, 36u /*J*/, 37u /*K*/, 38u /*L*/, 50u /*M*/, 49u /*N*/,
        24u /*O*/, 25u /*P*/, 16u /*Q*/, 19u /*R*/, 31u /*S*/, 20u /*T*/, 22u /*U*/,
        47u /*V*/, 17u /*W*/, 45u /*X*/, 21u /*Y*/, 44u /*Z*/,
    };
    if (win_vk >= 0x41u && win_vk <= 0x5Au) {
        return kAlphaKeys[win_vk - 0x41u];
    }
    if (win_vk == 0x30u || win_vk == 0x60u) {
        return 11u; // KEY_0 (also VK_NUMPAD0, avoids guest NumLock desync)
    }
    if (win_vk >= 0x31u && win_vk <= 0x39u) {
        return 2u + (win_vk - 0x31u); // KEY_1..KEY_9
    }
    if (win_vk >= 0x61u && win_vk <= 0x69u) {
        return 2u + (win_vk - 0x61u); // VK_NUMPAD1..VK_NUMPAD9 -> KEY_1..KEY_9
    }

    switch (win_vk) {
        case 0x1Bu: return kLinuxKeyBack;       // VK_ESCAPE -> Android Back
        case 0x24u: return kLinuxKeyHomepage;   // VK_HOME -> Android Home
        case 0x23u: return kLinuxKeyEnd;        // VK_END
        case 0x2Du: return kLinuxKeyInsert;     // VK_INSERT
        case 0x14u: return kLinuxKeyCapsLock;   // VK_CAPITAL
        case 0x72u: return kLinuxKeyAppSelect;  // VK_F3 -> Android Recents/Overview
        case 0x0Du: return kLinuxKeyEnter;      // VK_RETURN
        case 0x08u: return kLinuxKeyBackspace;  // VK_BACK
        case 0x09u: return kLinuxKeyTab;        // VK_TAB
        case 0x20u: return kLinuxKeySpace;      // VK_SPACE
        case 0x10u: case 0xA0u: return kLinuxKeyLeftShift;
        case 0xA1u: return kLinuxKeyRightShift;
        case 0x11u: case 0xA2u: return kLinuxKeyLeftCtrl;
        case 0xA3u: return kLinuxKeyRightCtrl;
        case 0x12u: case 0xA4u: return kLinuxKeyLeftAlt;
        case 0xA5u: return kLinuxKeyRightAlt;
        case 0x25u: return kLinuxKeyLeft;
        case 0x26u: return kLinuxKeyUp;
        case 0x27u: return kLinuxKeyRight;
        case 0x28u: return kLinuxKeyDown;
        case 0x21u: return kLinuxKeyPageUp;
        case 0x22u: return kLinuxKeyPageDown;
        case 0x2Eu: return kLinuxKeyDelete;
        case 0xAEu: return kLinuxKeyVolumeDown;
        case 0xAFu: return kLinuxKeyVolumeUp;
        case 0x73u: return kLinuxKeyPower;      // VK_F4 -> Power/Wake
        case 0x6Au: return kLinuxKeyKpAsterisk; // VK_MULTIPLY
        case 0x6Bu: return kLinuxKeyKpPlus;     // VK_ADD
        case 0x6Du: return kLinuxKeyKpMinus;    // VK_SUBTRACT
        case 0x6Eu: return 52u;                 // VK_DECIMAL -> KEY_DOT
        case 0x6Fu: return kLinuxKeyKpSlash;    // VK_DIVIDE
        case 0xBDu: return 12u; // KEY_MINUS
        case 0xBBu: return 13u; // KEY_EQUAL
        case 0xDBu: return 26u; // KEY_LEFTBRACE
        case 0xDDu: return 27u; // KEY_RIGHTBRACE
        case 0xBAu: return 39u; // KEY_SEMICOLON
        case 0xDEu: return 40u; // KEY_APOSTROPHE
        case 0xC0u: return 41u; // KEY_GRAVE
        case 0xDCu: return 43u; // KEY_BACKSLASH
        case 0xBCu: return 51u; // KEY_COMMA
        case 0xBEu: return 52u; // KEY_DOT
        case 0xBFu: return 53u; // KEY_SLASH
        default:
            (void)kLinuxKeyEsc;
            return 0u;
    }
}

InputMapper::InputMapper(IInputSink& sink, KeymapProfile profile) noexcept
    : sink_(sink), profile_(profile), aim_x_(profile.aim_anchor_x), aim_y_(profile.aim_anchor_y) {
    for (auto& s : slots_) {
        s.tracking_id = -1;
    }
}

void InputMapper::set_viewport(uint32_t win_w, uint32_t win_h, uint32_t guest_w, uint32_t guest_h) noexcept {
    if (win_w > 0u && win_h > 0u) {
        win_w_ = win_w;
        win_h_ = win_h;
    }
    if (guest_w > 0u && guest_h > 0u) {
        guest_w_ = guest_w;
        guest_h_ = guest_h;
    }
}

void InputMapper::set_profile(KeymapProfile profile, uint64_t now_us) noexcept {
    release_all(now_us);
    profile_ = profile;
    aim_x_ = profile_.aim_anchor_x;
    aim_y_ = profile_.aim_anchor_y;
}

void InputMapper::set_mode(InputMode mode, uint64_t now_us) noexcept {
    if (mode_ == mode) {
        return;
    }
    release_all(now_us);
    mode_ = mode;
    aim_x_ = profile_.aim_anchor_x;
    aim_y_ = profile_.aim_anchor_y;
}

void InputMapper::toggle_mode(uint64_t now_us) noexcept {
    set_mode(
        mode_ == InputMode::UiCursorFree ? InputMode::AimLocked : InputMode::UiCursorFree,
        now_us);
}

uint32_t InputMapper::active_touch_count() const noexcept {
    uint32_t count = 0u;
    for (const auto& s : slots_) {
        if (s.tracking_id >= 0) {
            ++count;
        }
    }
    return count;
}

std::optional<InputMapper::NormPoint> InputMapper::client_to_guest_norm(
    int32_t client_x,
    int32_t client_y,
    bool clamp_if_outside) const noexcept {
    if (win_w_ == 0u || win_h_ == 0u || guest_w_ == 0u || guest_h_ == 0u) {
        return std::nullopt;
    }

    const float dst_aspect = static_cast<float>(win_w_) / static_cast<float>(win_h_);
    const float src_aspect = static_cast<float>(guest_w_) / static_cast<float>(guest_h_);
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    if (src_aspect > dst_aspect) {
        scale_y = dst_aspect / src_aspect;
    } else if (src_aspect < dst_aspect) {
        scale_x = src_aspect / dst_aspect;
    }

    const float rect_w = static_cast<float>(win_w_) * scale_x;
    const float rect_h = static_cast<float>(win_h_) * scale_y;
    const float rect_x = (static_cast<float>(win_w_) - rect_w) * 0.5f;
    const float rect_y = (static_cast<float>(win_h_) - rect_h) * 0.5f;

    const float u = (static_cast<float>(client_x) - rect_x) / rect_w;
    const float v = (static_cast<float>(client_y) - rect_y) / rect_h;

    if (!clamp_if_outside && (u < 0.0f || u >= 1.0f || v < 0.0f || v >= 1.0f)) {
        return std::nullopt;
    }
    return NormPoint{std::clamp(u, 0.0f, 1.0f), std::clamp(v, 0.0f, 1.0f)};
}

uint16_t InputMapper::norm_to_abs(float v) noexcept {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint16_t>(std::lround(clamped * static_cast<float>(QIV_TOUCH_ABS_MAX)));
}

int32_t InputMapper::alloc_tracking_id() noexcept {
    int32_t id = next_tracking_id_++;
    if (next_tracking_id_ <= 0 || next_tracking_id_ > 0x3FFFFFFF) {
        next_tracking_id_ = 1;
    }
    return id;
}

void InputMapper::emit_slots(uint32_t slot_mask, uint64_t now_us) noexcept {
    if (slot_mask == 0u) {
        return;
    }
    (void)sink_.send_touch_frame(slot_mask, slots_, now_us);
}

void InputMapper::update_wasd_slot(uint64_t now_us) noexcept {
    float dx = 0.0f;
    float dy = 0.0f;
    if (wasd_w_) { dy -= 1.0f; }
    if (wasd_s_) { dy += 1.0f; }
    if (wasd_a_) { dx -= 1.0f; }
    if (wasd_d_) { dx += 1.0f; }

    const float mag = std::hypot(dx, dy);
    if (mag < 1e-4f) {
        if (slots_[0].tracking_id >= 0) {
            slots_[0].tracking_id = -1;
            emit_slots(1u << 0u, now_us);
        }
        return;
    }

    const float nx = std::clamp(profile_.wasd_center_x + (dx / mag) * profile_.wasd_radius, 0.0f, 1.0f);
    const float ny = std::clamp(profile_.wasd_center_y + (dy / mag) * profile_.wasd_radius, 0.0f, 1.0f);
    if (slots_[0].tracking_id < 0) {
        slots_[0].tracking_id = alloc_tracking_id();
    }
    slots_[0].x = norm_to_abs(nx);
    slots_[0].y = norm_to_abs(ny);
    slots_[0].pressure = 200u;
    slots_[0].touch_major = 24u;
    emit_slots(1u << 0u, now_us);
}

void InputMapper::on_mouse_button(
    int button,
    bool down,
    int32_t client_x,
    int32_t client_y,
    uint64_t now_us) noexcept {
    if (mode_ == InputMode::UiCursorFree) {
        if (button == 0) { // Left mouse button -> Touch Slot 0
            if (down) {
                const auto pt = client_to_guest_norm(client_x, client_y, false);
                if (!pt.has_value()) {
                    return;
                }
                ui_left_down_ = true;
                if (slots_[0].tracking_id < 0) {
                    slots_[0].tracking_id = alloc_tracking_id();
                }
                slots_[0].x = norm_to_abs(pt->x);
                slots_[0].y = norm_to_abs(pt->y);
                slots_[0].pressure = 200u;
                slots_[0].touch_major = 20u;
                emit_slots(1u << 0u, now_us);
            } else if (ui_left_down_) {
                ui_left_down_ = false;
                if (slots_[0].tracking_id >= 0) {
                    slots_[0].tracking_id = -1;
                    emit_slots(1u << 0u, now_us);
                }
            }
        } else if (button == 1) { // Right mouse button -> Android Back
            if (down) {
                if (held_keys_.insert(kLinuxKeyBack).second) {
                    (void)sink_.send_key_event(kLinuxKeyBack, 1, now_us);
                }
            } else if (held_keys_.erase(kLinuxKeyBack) > 0u) {
                (void)sink_.send_key_event(kLinuxKeyBack, 0, now_us);
            }
        }
        return;
    }

    // AIM_LOCKED mode: Left mouse = Slot 8 (Fire), Right mouse = Slot 9 (ADS).
    const uint32_t target_slot = (button == 0) ? 8u : ((button == 1) ? 9u : QIV_TOUCH_MAX_SLOTS);
    if (target_slot >= QIV_TOUCH_MAX_SLOTS) {
        return;
    }
    bool& flag = (button == 0) ? aim_fire_down_ : aim_ads_down_;
    if (down == flag) {
        return;
    }
    flag = down;
    if (down) {
        slots_[target_slot].tracking_id = alloc_tracking_id();
        slots_[target_slot].x = norm_to_abs(button == 0 ? kDefaultAimFireX : kDefaultAimAdsX);
        slots_[target_slot].y = norm_to_abs(button == 0 ? kDefaultAimFireY : kDefaultAimAdsY);
        slots_[target_slot].pressure = 220u;
        slots_[target_slot].touch_major = 24u;
    } else {
        slots_[target_slot].tracking_id = -1;
    }
    emit_slots(1u << target_slot, now_us);
}

void InputMapper::on_mouse_move(int32_t client_x, int32_t client_y, uint64_t now_us) noexcept {
    if (mode_ != InputMode::UiCursorFree || !ui_left_down_) {
        return;
    }
    const auto pt = client_to_guest_norm(client_x, client_y, true);
    if (!pt.has_value() || slots_[0].tracking_id < 0) {
        return;
    }
    slots_[0].x = norm_to_abs(pt->x);
    slots_[0].y = norm_to_abs(pt->y);
    emit_slots(1u << 0u, now_us);
}

void InputMapper::on_raw_mouse_delta(int32_t dx, int32_t dy, uint64_t now_us) noexcept {
    if (mode_ != InputMode::AimLocked || (dx == 0 && dy == 0)) {
        return;
    }

    const float step_x = static_cast<float>(dx) * profile_.aim_sensitivity;
    const float step_y = static_cast<float>(dy) * profile_.aim_sensitivity;
    const float min_bound = profile_.aim_margin;
    const float max_bound = 1.0f - profile_.aim_margin;

    if (!aim_active_) {
        aim_active_ = true;
        aim_x_ = std::clamp(profile_.aim_anchor_x, min_bound, max_bound);
        aim_y_ = std::clamp(profile_.aim_anchor_y, min_bound, max_bound);
        slots_[1].tracking_id = alloc_tracking_id();
        slots_[1].x = norm_to_abs(aim_x_);
        slots_[1].y = norm_to_abs(aim_y_);
        slots_[1].pressure = 200u;
        slots_[1].touch_major = 18u;
        emit_slots(1u << 1u, now_us);
    }

    const float next_x = aim_x_ + step_x;
    const float next_y = aim_y_ + step_y;
    if (next_x < min_bound || next_x > max_bound || next_y < min_bound || next_y > max_bound) {
        // Atomic boundary lift -> recenter -> apply step from anchor (infinite 360 rotation).
        slots_[1].tracking_id = -1;
        emit_slots(1u << 1u, now_us);

        aim_x_ = std::clamp(profile_.aim_anchor_x, min_bound, max_bound);
        aim_y_ = std::clamp(profile_.aim_anchor_y, min_bound, max_bound);
        slots_[1].tracking_id = alloc_tracking_id();
        slots_[1].x = norm_to_abs(aim_x_);
        slots_[1].y = norm_to_abs(aim_y_);
        slots_[1].pressure = 200u;
        slots_[1].touch_major = 18u;
        emit_slots(1u << 1u, now_us);

        aim_x_ = std::clamp(aim_x_ + step_x, min_bound, max_bound);
        aim_y_ = std::clamp(aim_y_ + step_y, min_bound, max_bound);
    } else {
        aim_x_ = next_x;
        aim_y_ = next_y;
    }

    slots_[1].x = norm_to_abs(aim_x_);
    slots_[1].y = norm_to_abs(aim_y_);
    emit_slots(1u << 1u, now_us);
}

void InputMapper::on_mouse_wheel(
    int32_t wheel_delta,
    int32_t /*client_x*/,
    int32_t /*client_y*/,
    uint64_t now_us) noexcept {
    if (mode_ != InputMode::UiCursorFree || wheel_delta == 0) {
        return;
    }
    int32_t ticks = wheel_delta / 120;
    if (ticks == 0) {
        ticks = (wheel_delta > 0) ? 1 : -1;
    }
    (void)sink_.send_scroll_event(0, ticks, now_us);
}

void InputMapper::on_key(
    uint32_t win_vk,
    uint16_t scancode,
    bool extended,
    bool down,
    uint64_t now_us) noexcept {
    if (win_vk == profile_.toggle_aim_vk) {
        if (down) {
            toggle_mode(now_us);
        }
        return;
    }

    if (mode_ == InputMode::AimLocked) {
        if (win_vk == 0x57u /*W*/) { wasd_w_ = down; update_wasd_slot(now_us); return; }
        if (win_vk == 0x41u /*A*/) { wasd_a_ = down; update_wasd_slot(now_us); return; }
        if (win_vk == 0x53u /*S*/) { wasd_s_ = down; update_wasd_slot(now_us); return; }
        if (win_vk == 0x44u /*D*/) { wasd_d_ = down; update_wasd_slot(now_us); return; }

        for (size_t i = 0u; i < KeymapProfile::kMaxTapSlots; ++i) {
            const auto& bind = profile_.slot_bindings[i];
            if (bind.win_vk != 0u && bind.win_vk == win_vk) {
                const uint32_t slot = static_cast<uint32_t>(i + 2u);
                if (down) {
                    if (slots_[slot].tracking_id < 0) {
                        slots_[slot].tracking_id = alloc_tracking_id();
                        slots_[slot].x = norm_to_abs(bind.x);
                        slots_[slot].y = norm_to_abs(bind.y);
                        slots_[slot].pressure = 220u;
                        slots_[slot].touch_major = 22u;
                        emit_slots(1u << slot, now_us);
                    }
                } else if (slots_[slot].tracking_id >= 0) {
                    slots_[slot].tracking_id = -1;
                    emit_slots(1u << slot, now_us);
                }
                return;
            }
        }
    }

    // Forward unmapped keys (and all keys in UI_CURSOR_FREE) to qiv_kbd.
    const uint32_t linux_key = win_vk_to_linux_key(win_vk, scancode, extended);
    if (linux_key == 0u) {
        return;
    }
    if (down) {
        const bool is_new = held_keys_.insert(linux_key).second;
        (void)sink_.send_key_event(linux_key, is_new ? 1 : 2, now_us);
    } else if (held_keys_.erase(linux_key) > 0u) {
        (void)sink_.send_key_event(linux_key, 0, now_us);
    }
}

void InputMapper::release_all(uint64_t now_us) noexcept {
    uint32_t release_mask = 0u;
    for (uint32_t i = 0u; i < QIV_TOUCH_MAX_SLOTS; ++i) {
        if (slots_[i].tracking_id >= 0) {
            slots_[i].tracking_id = -1;
            release_mask |= (1u << i);
        }
    }
    ui_left_down_ = false;
    wasd_w_ = false;
    wasd_a_ = false;
    wasd_s_ = false;
    wasd_d_ = false;
    aim_active_ = false;
    aim_fire_down_ = false;
    aim_ads_down_ = false;
    if (release_mask != 0u) {
        emit_slots(release_mask, now_us);
    }
    for (uint32_t k : held_keys_) {
        (void)sink_.send_key_event(k, 0, now_us);
    }
    held_keys_.clear();
}

} // namespace qiv::input

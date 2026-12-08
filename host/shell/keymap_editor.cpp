// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/keymap_editor.hpp"

#include "shell/fluent_icons.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qiv::shell {

namespace {

void copy_profile_name(char* dst, size_t dst_sz, std::string_view src) noexcept {
    if (dst == nullptr || dst_sz == 0u) {
        return;
    }
    const size_t n = std::min(src.size(), dst_sz - 1u);
    if (n > 0u) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

bool primary_editor_button(const char* label, const ImVec2& size = ImVec2(0.0f, 0.0f)) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.39f, 0.92f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.12f, 0.33f, 0.85f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.28f, 0.76f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return clicked;
}

} // namespace

std::pair<float, float> guest_norm_to_screen_pos(
    const GuestViewportRect& letterbox_rect,
    float nx,
    float ny) noexcept {
    const float cx = std::clamp(nx, 0.0f, 1.0f);
    const float cy = std::clamp(ny, 0.0f, 1.0f);
    const float sx = static_cast<float>(letterbox_rect.x) + cx * static_cast<float>(letterbox_rect.width);
    const float sy = static_cast<float>(letterbox_rect.y) + cy * static_cast<float>(letterbox_rect.height);
    return {sx, sy};
}

std::pair<float, float> screen_pos_to_guest_norm(
    const GuestViewportRect& letterbox_rect,
    float sx,
    float sy) noexcept {
    if (letterbox_rect.width == 0u || letterbox_rect.height == 0u) {
        return {0.5f, 0.5f};
    }
    const float nx = (sx - static_cast<float>(letterbox_rect.x)) / static_cast<float>(letterbox_rect.width);
    const float ny = (sy - static_cast<float>(letterbox_rect.y)) / static_cast<float>(letterbox_rect.height);
    return {std::clamp(nx, 0.0f, 1.0f), std::clamp(ny, 0.0f, 1.0f)};
}

void KeymapEditor::open(
    const qiv::input::KeymapProfile& active_profile,
    std::string_view active_profile_name,
    std::vector<std::string> available_profiles) {
    draft_ = active_profile;
    active_profile_name_ = active_profile_name.empty() ? "Default FPS" : std::string(active_profile_name);
    const std::string_view initial_save =
        qiv::input::is_reserved_keymap_profile_name(active_profile_name_)
            ? std::string_view("Custom FPS")
            : std::string_view(active_profile_name_);
    copy_profile_name(save_name_buf_, sizeof(save_name_buf_), initial_save);
    available_profiles_ = std::move(available_profiles);
    capture_mode_ = CaptureMode::None;
    capture_slot_idx_ = 0u;
    pending_live_apply_ = false;
    active_widget_dragged_ = false;
    open_ = true;
}

void KeymapEditor::set_available_profiles(std::vector<std::string> profiles) {
    available_profiles_ = std::move(profiles);
}

void KeymapEditor::set_draft(const qiv::input::KeymapProfile& profile, std::string_view profile_name) {
    draft_ = profile;
    active_profile_name_ = profile_name.empty() ? "Default FPS" : std::string(profile_name);
    const std::string_view initial_save =
        qiv::input::is_reserved_keymap_profile_name(active_profile_name_)
            ? std::string_view("Custom FPS")
            : std::string_view(active_profile_name_);
    copy_profile_name(save_name_buf_, sizeof(save_name_buf_), initial_save);
    capture_mode_ = CaptureMode::None;
}

void KeymapEditor::close() noexcept {
    open_ = false;
    capture_mode_ = CaptureMode::None;
    pending_live_apply_ = false;
    active_widget_dragged_ = false;
}

void KeymapEditor::begin_capture_slot(size_t slot_index) noexcept {
    if (slot_index < qiv::input::KeymapProfile::kMaxTapSlots) {
        capture_mode_ = CaptureMode::TapSlot;
        capture_slot_idx_ = slot_index;
    }
}

void KeymapEditor::begin_capture_aim_toggle() noexcept {
    capture_mode_ = CaptureMode::AimToggle;
}

bool KeymapEditor::on_key_capture(uint32_t win_vk) noexcept {
    if (!open_ || capture_mode_ == CaptureMode::None) {
        return false;
    }
    // VK_ESCAPE cancels capture cleanly without mutating the binding or leaking KEY_BACK to Android.
    if (win_vk == 0x1Bu) {
        capture_mode_ = CaptureMode::None;
        return true;
    }
    if (capture_mode_ == CaptureMode::TapSlot &&
        capture_slot_idx_ < qiv::input::KeymapProfile::kMaxTapSlots) {
        if (win_vk == 0x2Eu /*VK_DELETE*/ || win_vk == 0x08u /*VK_BACK*/) {
            draft_.slot_bindings[capture_slot_idx_].win_vk = 0u;
            pending_live_apply_ = true;
            capture_mode_ = CaptureMode::None;
            return true;
        }
        if (win_vk >= 1u && win_vk <= 255u) {
            draft_.slot_bindings[capture_slot_idx_].win_vk = win_vk;
            pending_live_apply_ = true;
            capture_mode_ = CaptureMode::None;
            return true;
        }
    } else if (capture_mode_ == CaptureMode::AimToggle) {
        if (win_vk >= 1u && win_vk <= 255u) {
            draft_.toggle_aim_vk = win_vk;
            pending_live_apply_ = true;
            capture_mode_ = CaptureMode::None;
            return true;
        }
    }
    return true;
}

KeymapEditorResult KeymapEditor::render(
    const GuestViewportRect& guest_vp,
    uint32_t guest_w,
    uint32_t guest_h,
    const FluentFonts& fonts,
    bool dark_theme,
    float dpi_scale) {
    KeymapEditorResult res{};
    if (!open_ || guest_vp.width < 120u || guest_vp.height < 120u) {
        return res;
    }
    const float sc = std::clamp(dpi_scale, 1.0f, 2.5f);

    if (pending_live_apply_) {
        res.apply_live = true;
        res.profile = draft_;
        pending_live_apply_ = false;
    }

    const GuestViewportRect lb = compute_letterboxed_guest_rect(guest_vp, guest_w, guest_h);
    const float min_dim = static_cast<float>(std::min(lb.width, lb.height));

    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(guest_vp.x), static_cast<float>(guest_vp.y)),
        ImGuiCond_Always);
    ImGui::SetNextWindowSize(
        ImVec2(static_cast<float>(guest_vp.width), static_cast<float>(guest_vp.height)),
        ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::PushStyleColor(
        ImGuiCol_WindowBg,
        ImVec4(0.05f, 0.07f, 0.11f, std::clamp(overlay_opacity_, 0.20f, 0.85f)));

    constexpr ImGuiWindowFlags kCanvasFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    if (ImGui::Begin("##QivKeymapEditorCanvas", nullptr, kCanvasFlags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();

        // Draw subtle frame outlining the active letterboxed Android display region.
        dl->AddRect(
            ImVec2(static_cast<float>(lb.x), static_cast<float>(lb.y)),
            ImVec2(static_cast<float>(lb.x + lb.width), static_cast<float>(lb.y + lb.height)),
            IM_COL32(96, 165, 250, 120),
            4.0f,
            0,
            1.5f);

        // ---- 1. WASD Virtual Thumbstick Widget ----
        {
            const auto [wx, wy] = guest_norm_to_screen_pos(lb, draft_.wasd_center_x, draft_.wasd_center_y);
            const float rad_px = std::clamp(draft_.wasd_radius * min_dim, 34.0f, min_dim * 0.35f);

            dl->AddCircleFilled(ImVec2(wx, wy), rad_px, IM_COL32(37, 99, 235, 62), 48);
            dl->AddCircle(ImVec2(wx, wy), rad_px, IM_COL32(96, 165, 250, 235), 48, 2.2f);
            dl->AddCircleFilled(ImVec2(wx, wy), 16.0f, IM_COL32(37, 99, 235, 215), 24);
            dl->AddCircle(ImVec2(wx, wy), 16.0f, IM_COL32(255, 255, 255, 235), 24, 1.5f);

            const float lbl_r = rad_px * 0.68f;
            auto draw_centered = [&](float cx, float cy, const char* txt, ImU32 col) {
                const ImVec2 sz = ImGui::CalcTextSize(txt);
                dl->AddText(ImVec2(cx - sz.x * 0.5f, cy - sz.y * 0.5f), col, txt);
            };
            draw_centered(wx, wy - lbl_r, "W", IM_COL32(255, 255, 255, 245));
            draw_centered(wx, wy + lbl_r, "S", IM_COL32(255, 255, 255, 245));
            draw_centered(wx - lbl_r, wy, "A", IM_COL32(255, 255, 255, 245));
            draw_centered(wx + lbl_r, wy, "D", IM_COL32(255, 255, 255, 245));

            // Center drag handle.
            ImGui::SetCursorScreenPos(ImVec2(wx - 24.0f * sc, wy - 24.0f * sc));
            ImGui::InvisibleButton("##WasdDrag", ImVec2(48.0f * sc, 48.0f * sc));
            if (ImGui::IsItemActivated()) {
                active_widget_dragged_ = false;
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
                active_widget_dragged_ = true;
                const ImVec2 mp = ImGui::GetIO().MousePos;
                const auto [nx, ny] = screen_pos_to_guest_norm(lb, mp.x, mp.y);
                draft_.wasd_center_x = nx;
                draft_.wasd_center_y = ny;
            }
            if (ImGui::IsItemDeactivated()) {
                if (active_widget_dragged_) {
                    res.apply_live = true;
                    res.profile = draft_;
                }
                active_widget_dragged_ = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Drag to reposition WASD D-Pad");
            }

            // Right-edge radius resize handle.
            const float handle_x = wx + rad_px;
            const float handle_y = wy;
            dl->AddCircleFilled(ImVec2(handle_x, handle_y), 8.0f * sc, IM_COL32(255, 255, 255, 240), 16);
            dl->AddCircle(ImVec2(handle_x, handle_y), 8.0f * sc, IM_COL32(37, 99, 235, 255), 16, 2.0f);
            ImGui::SetCursorScreenPos(ImVec2(handle_x - 10.0f * sc, handle_y - 10.0f * sc));
            ImGui::InvisibleButton("##WasdResize", ImVec2(20.0f * sc, 20.0f * sc));
            if (ImGui::IsItemActivated()) {
                active_widget_dragged_ = false;
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
                active_widget_dragged_ = true;
                const ImVec2 mp = ImGui::GetIO().MousePos;
                const float dist = std::hypot(mp.x - wx, mp.y - wy);
                if (min_dim > 1.0f) {
                    draft_.wasd_radius = std::clamp(dist / min_dim, 0.04f, 0.35f);
                }
            }
            if (ImGui::IsItemDeactivated()) {
                if (active_widget_dragged_) {
                    res.apply_live = true;
                    res.profile = draft_;
                }
                active_widget_dragged_ = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Drag to resize WASD D-Pad radius");
            }
        }

        // ---- 2. Aim Crosshair Anchor Widget ----
        {
            const auto [ax, ay] = guest_norm_to_screen_pos(lb, draft_.aim_anchor_x, draft_.aim_anchor_y);
            const bool capturing_aim = (capture_mode_ == CaptureMode::AimToggle);
            const ImU32 ring_col = capturing_aim ? IM_COL32(250, 204, 21, 255) : IM_COL32(245, 158, 11, 240);
            const float aim_r = 26.0f * sc;
            dl->AddCircleFilled(ImVec2(ax, ay), aim_r, IM_COL32(245, 158, 11, 55), 32);
            dl->AddCircle(ImVec2(ax, ay), aim_r, ring_col, 32, 2.2f);
            dl->AddLine(ImVec2(ax - 14.0f * sc, ay), ImVec2(ax + 14.0f * sc, ay), ring_col, 1.8f);
            dl->AddLine(ImVec2(ax, ay - 14.0f * sc), ImVec2(ax, ay + 14.0f * sc), ring_col, 1.8f);

            const std::string aim_lbl = capturing_aim
                                            ? "Press key..."
                                            : ("Aim: " + qiv::input::format_vk_label(draft_.toggle_aim_vk));
            const ImVec2 lsz = ImGui::CalcTextSize(aim_lbl.c_str());
            dl->AddRectFilled(
                ImVec2(ax - lsz.x * 0.5f - 7.0f * sc, ay + aim_r + 4.0f),
                ImVec2(ax + lsz.x * 0.5f + 7.0f * sc, ay + aim_r + 4.0f + lsz.y + 6.0f * sc),
                IM_COL32(20, 24, 34, 225),
                5.0f);
            dl->AddText(ImVec2(ax - lsz.x * 0.5f, ay + aim_r + 4.0f + 3.0f * sc), IM_COL32(255, 255, 255, 245), aim_lbl.c_str());

            ImGui::SetCursorScreenPos(ImVec2(ax - aim_r - 2.0f, ay - aim_r - 2.0f));
            ImGui::InvisibleButton("##AimDrag", ImVec2((aim_r + 2.0f) * 2.0f, (aim_r + 2.0f) * 2.0f));
            if (ImGui::IsItemActivated()) {
                active_widget_dragged_ = false;
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f)) {
                active_widget_dragged_ = true;
                const ImVec2 mp = ImGui::GetIO().MousePos;
                const auto [nx, ny] = screen_pos_to_guest_norm(lb, mp.x, mp.y);
                draft_.aim_anchor_x = nx;
                draft_.aim_anchor_y = ny;
            }
            if (ImGui::IsItemDeactivated()) {
                if (should_trigger_rebind_on_release(true, active_widget_dragged_)) {
                    begin_capture_aim_toggle();
                } else {
                    res.apply_live = true;
                    res.profile = draft_;
                }
                active_widget_dragged_ = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Drag Aim anchor; click to rebind Aim Lock toggle key");
            }
        }

        // ---- 3. Tap Key Circles (Slots 2..9) ----
        for (size_t i = 0u; i < qiv::input::KeymapProfile::kMaxTapSlots; ++i) {
            auto& slot = draft_.slot_bindings[i];
            if (slot.win_vk == 0u) {
                continue;
            }
            const auto [sx, sy] = guest_norm_to_screen_pos(lb, slot.x, slot.y);
            const bool capturing = (capture_mode_ == CaptureMode::TapSlot && capture_slot_idx_ == i);
            const ImU32 fill_col = capturing ? IM_COL32(234, 179, 8, 220) : IM_COL32(37, 99, 235, 205);
            const ImU32 border_col = capturing ? IM_COL32(254, 240, 138, 255) : IM_COL32(255, 255, 255, 240);
            const float tap_r = 22.0f * sc;

            dl->AddCircleFilled(ImVec2(sx, sy), tap_r, fill_col, 32);
            dl->AddCircle(ImVec2(sx, sy), tap_r, border_col, 32, 2.0f);

            const std::string lbl = capturing ? "..." : qiv::input::format_vk_label(slot.win_vk);
            const ImVec2 tsz = ImGui::CalcTextSize(lbl.c_str());
            dl->AddText(ImVec2(sx - tsz.x * 0.5f, sy - tsz.y * 0.5f), IM_COL32(255, 255, 255, 255), lbl.c_str());

            ImGui::PushID(static_cast<int>(i));

            // Submit the corner delete button BEFORE ##TapSlot so its hit-box is never occluded.
            const float del_x = sx + 18.0f * sc;
            const float del_y = sy - 18.0f * sc;
            const float del_r = 9.0f * sc;
            dl->AddCircleFilled(ImVec2(del_x, del_y), del_r, IM_COL32(220, 38, 38, 235), 16);
            const ImVec2 xsz = ImGui::CalcTextSize("x");
            dl->AddText(ImVec2(del_x - xsz.x * 0.5f, del_y - xsz.y * 0.5f - 1.0f), IM_COL32(255, 255, 255, 255), "x");
            ImGui::SetCursorScreenPos(ImVec2(del_x - del_r, del_y - del_r));
            bool deleted_this_frame = false;
            if (ImGui::InvisibleButton("##TapDel", ImVec2(del_r * 2.0f, del_r * 2.0f))) {
                slot.win_vk = 0u;
                if (capturing) {
                    capture_mode_ = CaptureMode::None;
                }
                res.apply_live = true;
                res.profile = draft_;
                deleted_this_frame = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Remove Slot %u key", static_cast<unsigned>(i + 2u));
            }

            if (!deleted_this_frame) {
                ImGui::SetCursorScreenPos(ImVec2(sx - tap_r, sy - tap_r));
                ImGui::InvisibleButton("##TapSlot", ImVec2(tap_r * 2.0f, tap_r * 2.0f));
                if (ImGui::IsItemActivated()) {
                    active_widget_dragged_ = false;
                }
                if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f)) {
                    active_widget_dragged_ = true;
                    const ImVec2 mp = ImGui::GetIO().MousePos;
                    const auto [nx, ny] = screen_pos_to_guest_norm(lb, mp.x, mp.y);
                    slot.x = nx;
                    slot.y = ny;
                }
                if (ImGui::IsItemDeactivated()) {
                    if (should_trigger_rebind_on_release(true, active_widget_dragged_)) {
                        begin_capture_slot(i);
                    } else {
                        res.apply_live = true;
                        res.profile = draft_;
                    }
                    active_widget_dragged_ = false;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Slot %u (%s) - Drag to move, click to rebind, right-click to remove",
                                      static_cast<unsigned>(i + 2u), lbl.c_str());
                }
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    slot.win_vk = 0u;
                    if (capturing) {
                        capture_mode_ = CaptureMode::None;
                    }
                    res.apply_live = true;
                    res.profile = draft_;
                }
            }
            ImGui::PopID();
        }

        // ---- 4. Top Floating Editor Palette Card (auto-height for 100%..250% DPI safety) ----
        const float bar_w = std::min(920.0f * sc, static_cast<float>(guest_vp.width) - 24.0f);
        const float bar_x = static_cast<float>(guest_vp.x) + (static_cast<float>(guest_vp.width) - bar_w) * 0.5f;
        const float bar_y = static_cast<float>(guest_vp.y) + 12.0f * sc;
        ImGui::SetCursorScreenPos(ImVec2(bar_x, bar_y));

        const ImVec4 card_bg = dark_theme
                                   ? ImVec4(0.11f, 0.13f, 0.17f, 0.96f)
                                   : ImVec4(0.98f, 0.99f, 1.00f, 0.96f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, card_bg);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * sc);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * sc, 8.0f * sc));

        if (ImGui::BeginChild(
                "##KeymapToolbar",
                ImVec2(bar_w, 0.0f),
                ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY)) {
            const bool compact_bar = should_wrap_keymap_toolbar(bar_w, sc);
            if (fonts.semibold != nullptr) {
                ImGui::PushFont(fonts.semibold);
            }
            ImGui::Text("%s Keymap Editor", icon_or_fallback(fonts.has_segoe_icons, icons::kKeyboard, "[Keys]"));
            if (fonts.semibold != nullptr) {
                ImGui::PopFont();
            }

            if (!compact_bar) {
                ImGui::SameLine(0.0f, 10.0f * sc);
            }
            ImGui::SetNextItemWidth(compact_bar ? std::min(150.0f * sc, bar_w * 0.44f) : 148.0f * sc);
            if (ImGui::BeginCombo("##ProfilePick", active_profile_name_.c_str())) {
                if (ImGui::Selectable("Default FPS", active_profile_name_ == "Default FPS")) {
                    res.request_load = true;
                    res.profile_name = "Default FPS";
                }
                for (const auto& pname : available_profiles_) {
                    if (ImGui::Selectable(pname.c_str(), active_profile_name_ == pname)) {
                        res.request_load = true;
                        res.profile_name = pname;
                    }
                }
                ImGui::EndCombo();
            }

            ImGui::SameLine(0.0f, 8.0f * sc);
            ImGui::SetNextItemWidth(compact_bar ? std::min(130.0f * sc, bar_w * 0.38f) : 138.0f * sc);
            ImGui::InputTextWithHint("##SaveProfileName", "Profile name...", save_name_buf_, sizeof(save_name_buf_));

            if (!compact_bar) {
                ImGui::SameLine(0.0f, 6.0f * sc);
            }
            if (primary_editor_button("Save")) {
                res.request_save = true;
                res.profile_name = save_name_buf_;
                res.profile = draft_;
            }

            ImGui::SameLine(0.0f, 6.0f * sc);
            if (ImGui::Button("+ Add Key")) {
                static constexpr std::array<uint32_t, 8> kDefaultAddVks = {
                    0x46u /*F*/, 0x47u /*G*/, 0x51u /*Q*/, 0x56u /*V*/,
                    0x33u /*3*/, 0x34u /*4*/, 0x5Au /*Z*/, 0x58u /*X*/};
                for (size_t i = 0u; i < qiv::input::KeymapProfile::kMaxTapSlots; ++i) {
                    if (draft_.slot_bindings[i].win_vk == 0u) {
                        draft_.slot_bindings[i] = {kDefaultAddVks[i], 0.50f, 0.50f};
                        begin_capture_slot(i);
                        res.apply_live = true;
                        res.profile = draft_;
                        break;
                    }
                }
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Add a new Tap Key circle (max 8 slots)");
            }

            ImGui::SameLine(0.0f, 6.0f * sc);
            if (ImGui::Button("Reset FPS")) {
                draft_ = qiv::input::default_fps_profile();
                capture_mode_ = CaptureMode::None;
                res.apply_live = true;
                res.profile = draft_;
            }

            ImGui::SameLine(0.0f, 8.0f * sc);
            if (primary_editor_button("Done")) {
                res.apply_live = true;
                res.request_close = true;
                res.profile = draft_;
                close();
            }

            // Second row: Aim sensitivity, overlay opacity (external readouts so knob never hides text).
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Aim Sens");
            ImGui::SameLine(0.0f, 6.0f * sc);
            ImGui::SetNextItemWidth(compact_bar ? 92.0f * sc : 118.0f * sc);
            float sens_x1000 = draft_.aim_sensitivity * 1000.0f;
            if (ImGui::SliderFloat("##AimSens", &sens_x1000, 0.5f, 5.0f, "")) {
                draft_.aim_sensitivity = sens_x1000 / 1000.0f;
                res.apply_live = true;
                res.profile = draft_;
            }
            ImGui::SameLine(0.0f, 6.0f * sc);
            ImGui::Text("%.2f", static_cast<double>(draft_.aim_sensitivity * 1000.0f));

            if (!compact_bar || bar_w >= 460.0f * sc) {
                ImGui::SameLine(0.0f, 12.0f * sc);
            }
            ImGui::TextUnformatted("Opacity");
            ImGui::SameLine(0.0f, 6.0f * sc);
            ImGui::SetNextItemWidth(compact_bar ? 84.0f * sc : 96.0f * sc);
            float opacity_pct = overlay_opacity_ * 100.0f;
            if (ImGui::SliderFloat("##OverlayOpacity", &opacity_pct, 20.0f, 85.0f, "")) {
                overlay_opacity_ = opacity_pct / 100.0f;
            }
            ImGui::SameLine(0.0f, 6.0f * sc);
            ImGui::Text("%.0f%%", static_cast<double>(overlay_opacity_ * 100.0f));

            if (!compact_bar) {
                ImGui::SameLine(0.0f, 14.0f * sc);
            }
            if (capture_mode_ != CaptureMode::None) {
                ImGui::TextColored(
                    ImVec4(0.95f, 0.72f, 0.08f, 1.0f),
                    "Press any key to bind (Esc to cancel, Del to unbind)...");
            } else {
                ImGui::TextDisabled("Drag circles onto game buttons | Click circle to rebind");
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    return res;
}

} // namespace qiv::shell

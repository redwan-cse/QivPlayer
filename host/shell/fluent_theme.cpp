// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/fluent_theme.hpp"

#include <Windows.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace qiv::shell {

GuestViewportRect compute_guest_viewport(
    uint32_t client_w,
    uint32_t client_h,
    uint32_t top_bar_h) noexcept {
    GuestViewportRect vp{};
    if (client_w == 0u || client_h <= top_bar_h) {
        return vp;
    }
    vp.x = 0u;
    vp.y = top_bar_h;
    vp.width = client_w;
    vp.height = client_h - top_bar_h;
    return vp;
}

std::pair<uint32_t, uint32_t> compute_fitted_window_client_size(
    uint32_t guest_w,
    uint32_t guest_h,
    uint32_t top_bar_h,
    uint32_t work_w,
    uint32_t work_h) noexcept {
    if (guest_w == 0u) {
        guest_w = 1280u;
    }
    if (guest_h == 0u) {
        guest_h = 720u;
    }
    if (work_w == 0u) {
        work_w = 1920u;
    }
    if (work_h == 0u) {
        work_h = 1040u;
    }
    const uint32_t max_client_w = std::max<uint32_t>(
        360u, static_cast<uint32_t>(static_cast<double>(work_w) * 0.88));
    const uint32_t max_total_h = std::max<uint32_t>(
        360u, static_cast<uint32_t>(static_cast<double>(work_h) * 0.88));
    const uint32_t max_guest_h = (max_total_h > top_bar_h) ? (max_total_h - top_bar_h) : 240u;

    const double sx = static_cast<double>(max_client_w) / static_cast<double>(guest_w);
    const double sy = static_cast<double>(max_guest_h) / static_cast<double>(guest_h);
    const double scale = std::min({1.0, sx, sy});
    const uint32_t fitted_gw = std::max<uint32_t>(
        240u, static_cast<uint32_t>(std::lround(static_cast<double>(guest_w) * scale)));
    const uint32_t fitted_gh = std::max<uint32_t>(
        240u, static_cast<uint32_t>(std::lround(static_cast<double>(guest_h) * scale)));
    return {fitted_gw, fitted_gh + top_bar_h};
}

std::optional<std::pair<float, float>> map_window_point_to_guest_uv(
    int32_t px,
    int32_t py,
    const GuestViewportRect& vp) noexcept {
    if (vp.width == 0u || vp.height == 0u) {
        return std::nullopt;
    }
    const int64_t x0 = static_cast<int64_t>(vp.x);
    const int64_t y0 = static_cast<int64_t>(vp.y);
    const int64_t x1 = x0 + static_cast<int64_t>(vp.width);
    const int64_t y1 = y0 + static_cast<int64_t>(vp.height);
    const int64_t px64 = static_cast<int64_t>(px);
    const int64_t py64 = static_cast<int64_t>(py);
    if (px64 < x0 || py64 < y0 || px64 > x1 || py64 > y1) {
        return std::nullopt;
    }
    const float u = std::clamp(
        static_cast<float>(px64 - x0) / static_cast<float>(vp.width), 0.0f, 1.0f);
    const float v = std::clamp(
        static_cast<float>(py64 - y0) / static_cast<float>(vp.height), 0.0f, 1.0f);
    return std::make_pair(u, v);
}

void apply_fluent_theme(bool dark_mode) noexcept {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 10.0f;
    s.ChildRounding = 8.0f;
    s.FrameRounding = 6.0f;
    s.PopupRounding = 8.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding = 6.0f;
    s.TabRounding = 6.0f;
    s.WindowBorderSize = 1.0f;
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.PopupBorderSize = 1.0f;
    s.WindowPadding = ImVec2(12.0f, 10.0f);
    s.FramePadding = ImVec2(10.0f, 6.0f);
    s.ItemSpacing = ImVec2(8.0f, 7.0f);
    s.ScrollbarSize = 10.0f;

    ImVec4* c = s.Colors;
    if (!dark_mode) {
        // Modern Windows 11 Fluent Light palette (crisp cards, subtle borders, #2563EB accent).
        ImGui::StyleColorsLight();
        c[ImGuiCol_Text]                 = ImVec4(0.08f, 0.10f, 0.14f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.42f, 0.46f, 0.53f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.96f, 0.97f, 0.98f, 1.00f);
        c[ImGuiCol_ChildBg]              = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        c[ImGuiCol_PopupBg]              = ImVec4(1.00f, 1.00f, 1.00f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.87f, 0.89f, 0.93f, 1.00f);
        c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.91f, 0.93f, 0.96f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.87f, 0.90f, 0.96f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.95f, 0.96f, 0.98f, 1.00f);
        c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.95f, 0.96f, 0.98f, 0.90f);
        c[ImGuiCol_MenuBarBg]            = ImVec4(0.96f, 0.97f, 0.98f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.94f, 0.95f, 0.97f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.89f, 0.92f, 0.96f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.83f, 0.88f, 0.96f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.90f, 0.93f, 0.98f, 1.00f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.86f, 0.91f, 0.98f, 1.00f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.80f, 0.87f, 0.98f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.15f, 0.39f, 0.92f, 1.00f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.15f, 0.39f, 0.92f, 1.00f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.11f, 0.31f, 0.82f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.88f, 0.90f, 0.94f, 1.00f);
        c[ImGuiCol_ModalWindowDimBg]     = ImVec4(0.08f, 0.10f, 0.14f, 0.38f);
    } else {
        // Modern Windows 11 Fluent Dark palette.
        ImGui::StyleColorsDark();
        c[ImGuiCol_Text]                 = ImVec4(0.94f, 0.95f, 0.97f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.56f, 0.60f, 0.67f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.10f, 0.11f, 0.13f, 1.00f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.14f, 0.15f, 0.18f, 1.00f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.14f, 0.15f, 0.18f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.24f, 0.26f, 0.31f, 1.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.18f, 0.19f, 0.23f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.22f, 0.24f, 0.29f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.26f, 0.29f, 0.36f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.10f, 0.11f, 0.13f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.10f, 0.11f, 0.13f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.19f, 0.21f, 0.25f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.25f, 0.28f, 0.34f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.20f, 0.36f, 0.72f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.18f, 0.27f, 0.45f, 0.75f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.21f, 0.34f, 0.58f, 0.85f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.23f, 0.40f, 0.70f, 0.95f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.32f, 0.58f, 0.98f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.24f, 0.26f, 0.31f, 1.00f);
        c[ImGuiCol_ModalWindowDimBg]     = ImVec4(0.02f, 0.03f, 0.05f, 0.60f);
    }
}

FluentFonts load_fluent_fonts(float dpi_scale) noexcept {
    FluentFonts out{};
    ImGuiIO& io = ImGui::GetIO();
    const float clamped_scale = std::clamp(dpi_scale, 1.0f, 2.5f);
    const std::filesystem::path segoe("C:\\Windows\\Fonts\\segoeui.ttf");
    const std::filesystem::path segoe_semi("C:\\Windows\\Fonts\\seguisb.ttf");
    std::error_code ec;
    if (std::filesystem::is_regular_file(segoe, ec) && !ec) {
        ImFontConfig cfg{};
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        out.body = io.Fonts->AddFontFromFileTTF(
            segoe.string().c_str(), 16.0f * clamped_scale, &cfg);
        const std::filesystem::path& title_path =
            std::filesystem::is_regular_file(segoe_semi, ec) ? segoe_semi : segoe;
        out.title = io.Fonts->AddFontFromFileTTF(
            title_path.string().c_str(), 21.0f * clamped_scale, &cfg);
        if (out.body != nullptr) {
            io.FontDefault = out.body;
        }
    }
    return out;
}

} // namespace qiv::shell

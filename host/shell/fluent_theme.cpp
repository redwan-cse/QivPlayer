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
    uint32_t top_bar_h,
    uint32_t right_dock_w) noexcept {
    GuestViewportRect vp{};
    if (client_w <= right_dock_w || client_h <= top_bar_h) {
        return vp;
    }
    vp.x = 0u;
    vp.y = top_bar_h;
    vp.width = client_w - right_dock_w;
    vp.height = client_h - top_bar_h;
    return vp;
}

GuestViewportRect compute_letterboxed_guest_rect(
    const GuestViewportRect& vp,
    uint32_t guest_w,
    uint32_t guest_h) noexcept {
    if (vp.width == 0u || vp.height == 0u || guest_w == 0u || guest_h == 0u) {
        return vp;
    }
    const double dst_aspect = static_cast<double>(vp.width) / static_cast<double>(vp.height);
    const double src_aspect = static_cast<double>(guest_w) / static_cast<double>(guest_h);
    GuestViewportRect out = vp;
    if (src_aspect > dst_aspect) {
        const uint32_t h = std::max<uint32_t>(
            1u, static_cast<uint32_t>(std::floor(static_cast<double>(vp.width) / src_aspect)));
        out.height = std::min(h, vp.height);
        out.y = vp.y + (vp.height - out.height) / 2u;
    } else if (src_aspect < dst_aspect) {
        const uint32_t w = std::max<uint32_t>(
            1u, static_cast<uint32_t>(std::floor(static_cast<double>(vp.height) * src_aspect)));
        out.width = std::min(w, vp.width);
        out.x = vp.x + (vp.width - out.width) / 2u;
    }
    return out;
}

std::pair<uint32_t, uint32_t> compute_fitted_window_client_size(
    uint32_t guest_w,
    uint32_t guest_h,
    uint32_t top_bar_h,
    uint32_t work_w,
    uint32_t work_h,
    uint32_t right_dock_w) noexcept {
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
    const uint32_t max_total_w = std::max<uint32_t>(
        360u, static_cast<uint32_t>(static_cast<double>(work_w) * 0.88));
    const uint32_t max_total_h = std::max<uint32_t>(
        360u, static_cast<uint32_t>(static_cast<double>(work_h) * 0.88));
    const uint32_t max_guest_w = (max_total_w > right_dock_w) ? (max_total_w - right_dock_w) : 240u;
    const uint32_t max_guest_h = (max_total_h > top_bar_h) ? (max_total_h - top_bar_h) : 240u;

    const double sx = static_cast<double>(max_guest_w) / static_cast<double>(guest_w);
    const double sy = static_cast<double>(max_guest_h) / static_cast<double>(guest_h);
    const double scale = std::min({1.0, sx, sy});
    const uint32_t fitted_gw = std::max<uint32_t>(
        240u, static_cast<uint32_t>(std::lround(static_cast<double>(guest_w) * scale)));
    const uint32_t fitted_gh = std::max<uint32_t>(
        240u, static_cast<uint32_t>(std::lround(static_cast<double>(guest_h) * scale)));
    return {fitted_gw + right_dock_w, fitted_gh + top_bar_h};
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

uint32_t scale_px(uint32_t base_px, float dpi_scale) noexcept {
    const float clamped = std::clamp(dpi_scale, 1.0f, 2.5f);
    return static_cast<uint32_t>(std::lround(static_cast<double>(base_px) * static_cast<double>(clamped)));
}

uint32_t clamp_even_resolution(int raw_px) noexcept {
    return static_cast<uint32_t>(std::clamp(raw_px, 540, 3840) & ~1);
}

uint32_t compute_recommended_android_dpi(uint32_t width, uint32_t height) noexcept {
    // Snap to standard Play Store density buckets {320, 420, 480} (plus 240 for < 640p
    // low-res windows and 640 for 4K Portrait so Portrait sw < 600 dp always holds).
    const uint32_t w = std::clamp(width, 540u, 3840u);
    const uint32_t h = std::clamp(height, 540u, 3840u);
    const uint32_t min_dim = std::min(w, h);
    if (min_dim < 640u) {
        return 240u;
    }
    if (h > w) {
        if (min_dim <= 900u) {
            return 320u;
        }
        if (min_dim <= 1200u) {
            return 420u;
        }
        if (min_dim <= 1600u) {
            return 480u;
        }
        return 640u;
    }
    if (min_dim <= 1200u) {
        return 320u;
    }
    if (min_dim <= 1600u) {
        return 420u;
    }
    return 480u;
}

TopBarLayout compute_top_bar_layout(
    float bar_w,
    bool has_segoe_icons,
    bool gms_installing,
    float dpi_scale) noexcept {
    const float sc = std::clamp(dpi_scale, 1.0f, 2.5f);
    const float gap = 4.0f * sc;
    const float side_pad = 14.0f * sc;
    const float left_reserved = 36.0f * sc; // status dot + outer left padding
    const float min_left_total = left_reserved + 84.0f * sc;

    TopBarLayout out{};
    const float compact_threshold = (has_segoe_icons ? 680.0f : 800.0f) * sc;
    out.compact_actions = (bar_w > 0.0f) && (bar_w < compact_threshold);

    if (out.compact_actions) {
        // Compact Portrait mode: fold Rotate/Screenshot/APK/Keymap into the '...' menu,
        // keeping Play Store + Devices + Settings + More (3 icon buttons) so Home + App Tabs fit cleanly.
        out.gms_btn_w = (gms_installing ? 76.0f : (has_segoe_icons ? 92.0f : 78.0f)) * sc;
        out.icon_btn_w = (has_segoe_icons ? 32.0f : 42.0f) * sc;
        auto calc_compact = [&](float gms_w, float icon_w) {
            return gms_w + 3.0f * (icon_w + gap) + side_pad;
        };
        out.right_cluster_w = calc_compact(out.gms_btn_w, out.icon_btn_w);
        if (bar_w > 0.0f && out.right_cluster_w + min_left_total > bar_w) {
            const float max_cluster = std::max(170.0f * sc, bar_w - min_left_total);
            const float per_icon = (max_cluster - out.gms_btn_w - side_pad) / 3.0f - gap;
            out.icon_btn_w = std::clamp(per_icon, 26.0f * sc, out.icon_btn_w);
            out.right_cluster_w = calc_compact(out.gms_btn_w, out.icon_btn_w);
        }
    } else {
        out.gms_btn_w = (gms_installing ? 86.0f : (has_segoe_icons ? 112.0f : 94.0f)) * sc;
        out.icon_btn_w = (has_segoe_icons ? 32.0f : 48.0f) * sc;

        // 7 icon buttons + Play Store pill + spacing; shrink icon buttons gracefully if needed.
        auto calc_cluster = [&](float gms_w, float icon_w) {
            return gms_w + 7.0f * (icon_w + gap) + side_pad;
        };
        out.right_cluster_w = calc_cluster(out.gms_btn_w, out.icon_btn_w);
        if (bar_w > 0.0f && out.right_cluster_w + min_left_total > bar_w) {
            const float max_cluster = std::max(220.0f * sc, bar_w - min_left_total);
            out.gms_btn_w = std::min(out.gms_btn_w, (gms_installing ? 76.0f : 86.0f) * sc);
            const float per_icon = (max_cluster - out.gms_btn_w - side_pad) / 7.0f - gap;
            out.icon_btn_w = std::clamp(per_icon, 26.0f * sc, out.icon_btn_w);
            out.right_cluster_w = calc_cluster(out.gms_btn_w, out.icon_btn_w);
        }
    }

    out.title_max_w = std::max(60.0f * sc, bar_w - out.right_cluster_w - left_reserved);
    out.show_status_chip = (bar_w >= 740.0f * sc) && (out.title_max_w >= 260.0f * sc);
    return out;
}

float compute_right_dock_button_height(float avail_h, float dpi_scale) noexcept {
    const float sc = std::clamp(dpi_scale, 1.0f, 2.5f);
    // 9 action icons (incl. Quick Mute) + 1 bottom Collapse button + 2 separators + padding/gaps (~76px scaled overhead).
    const float usable = std::max(1.0f, avail_h - 76.0f * sc);
    return std::clamp(usable / 10.0f, 18.0f * sc, 34.0f * sc);
}

std::pair<float, float> compute_modal_bounds(
    float work_w,
    float work_h,
    float base_w,
    float base_h,
    float dpi_scale) noexcept {
    const float sc = std::clamp(dpi_scale, 1.0f, 2.5f);
    const float max_w = std::max(280.0f, work_w - 24.0f * sc);
    const float max_h = std::max(260.0f, work_h - 40.0f * sc);
    return {std::min(base_w * sc, max_w), std::min(base_h * sc, max_h)};
}

bool should_use_compact_settings_tabs(float modal_w, float dpi_scale) noexcept {
    const float sc = std::clamp(dpi_scale, 1.0f, 2.5f);
    return modal_w < 580.0f * sc;
}

bool should_wrap_keymap_toolbar(float bar_w, float dpi_scale) noexcept {
    const float sc = std::clamp(dpi_scale, 1.0f, 2.5f);
    return bar_w < 780.0f * sc;
}

std::pair<uint32_t, uint32_t> resolve_keymap_guest_dimensions(
    uint32_t frame_w,
    uint32_t frame_h,
    uint32_t configured_w,
    uint32_t configured_h) noexcept {
    if (frame_w > 0u && frame_h > 0u) {
        return {frame_w, frame_h};
    }
    if (configured_w > 0u && configured_h > 0u) {
        return {configured_w, configured_h};
    }
    return {1920u, 1080u};
}

void apply_fluent_theme(bool dark_mode, float dpi_scale) noexcept {
    ImGuiStyle& s = ImGui::GetStyle();
    s = ImGuiStyle{};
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
    s.ScaleAllSizes(std::clamp(dpi_scale, 1.0f, 2.5f));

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
    const std::filesystem::path segoe_icons("C:\\Windows\\Fonts\\SegoeIcons.ttf");

    // Static storage required: Dear ImGui keeps the pointer until Fonts->Build().
    static const ImWchar kSegoeTextRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin-1 Supplement
        0x2013, 0x2014, // En-dash (U+2013) and Em-dash (U+2014)
        0,
    };
    static const ImWchar kSegoeIconsRanges[] = {0xE700, 0xF8FF, 0};

    std::error_code ec;
    const bool has_icons_file = std::filesystem::is_regular_file(segoe_icons, ec) && !ec;
    auto merge_icons = [&](float px_size) -> bool {
        if (!has_icons_file) {
            return false;
        }
        ImFontConfig icfg{};
        icfg.MergeMode = true;
        icfg.PixelSnapH = true;
        icfg.OversampleH = 2;
        icfg.OversampleV = 2;
        icfg.GlyphMinAdvanceX = px_size;
        icfg.GlyphOffset = ImVec2(0.0f, 1.0f);
        return io.Fonts->AddFontFromFileTTF(
                   segoe_icons.string().c_str(), px_size, &icfg, kSegoeIconsRanges) != nullptr;
    };

    ec.clear();
    if (std::filesystem::is_regular_file(segoe, ec) && !ec) {
        ImFontConfig cfg{};
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        const float body_px = 15.0f * clamped_scale;
        out.body = io.Fonts->AddFontFromFileTTF(
            segoe.string().c_str(), body_px, &cfg, kSegoeTextRanges);
        if (out.body != nullptr && merge_icons(body_px)) {
            out.has_segoe_icons = true;
        }

        ec.clear();
        const std::filesystem::path& semi_path =
            (std::filesystem::is_regular_file(segoe_semi, ec) && !ec) ? segoe_semi : segoe;
        out.semibold = io.Fonts->AddFontFromFileTTF(
            semi_path.string().c_str(), body_px, &cfg, kSegoeTextRanges);
        if (out.semibold != nullptr) {
            (void)merge_icons(body_px);
        }
        out.title = io.Fonts->AddFontFromFileTTF(
            semi_path.string().c_str(), 22.0f * clamped_scale, &cfg, kSegoeTextRanges);
        if (out.body != nullptr) {
            io.FontDefault = out.body;
        }
    } else {
        out.body = io.Fonts->AddFontDefault();
        if (has_icons_file && out.body != nullptr && merge_icons(15.0f * clamped_scale)) {
            out.has_segoe_icons = true;
        }
        out.semibold = out.body;
        out.title = out.body;
    }
    return out;
}

} // namespace qiv::shell

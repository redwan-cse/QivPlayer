// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <optional>
#include <utility>

struct ImFont;

namespace qiv::shell {

inline constexpr uint32_t kDefaultTopBarHeight = 40u;
inline constexpr uint32_t kDefaultRightDockWidth = 44u;

struct GuestViewportRect {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
};

// Computes the Android framebuffer viewport strictly beneath the dedicated top control bar
// and strictly to the left of the optional right-edge quick-tool dock.
[[nodiscard]] GuestViewportRect compute_guest_viewport(
    uint32_t client_w,
    uint32_t client_h,
    uint32_t top_bar_h = kDefaultTopBarHeight,
    uint32_t right_dock_w = 0u) noexcept;

// Computes the aspect-ratio-preserved inner guest display rectangle inside `vp`
// (matching D3D11Compositor's letterboxing/pillarboxing exactly).
[[nodiscard]] GuestViewportRect compute_letterboxed_guest_rect(
    const GuestViewportRect& vp,
    uint32_t guest_w,
    uint32_t guest_h) noexcept;

// Fits a guest resolution + top control bar + optional right dock cleanly inside 88% of the
// host monitor work area while preserving the exact guest aspect ratio.
[[nodiscard]] std::pair<uint32_t, uint32_t> compute_fitted_window_client_size(
    uint32_t guest_w,
    uint32_t guest_h,
    uint32_t top_bar_h,
    uint32_t work_w,
    uint32_t work_h,
    uint32_t right_dock_w = 0u) noexcept;

// Maps a client-area mouse coordinate into normalized [0, 1] guest UV coordinates.
// Returns std::nullopt when the point falls inside the top bar, right dock, or outside `vp`.
[[nodiscard]] std::optional<std::pair<float, float>> map_window_point_to_guest_uv(
    int32_t px,
    int32_t py,
    const GuestViewportRect& vp) noexcept;

struct FluentFonts {
    ImFont* body = nullptr;
    ImFont* semibold = nullptr;
    ImFont* title = nullptr;
    bool has_segoe_icons = false;
};

// Scales a base 100%-DPI pixel size cleanly using a clamped [1.0, 2.5] DPI scale factor.
[[nodiscard]] uint32_t scale_px(uint32_t base_px, float dpi_scale) noexcept;

// Clamps a manually entered display width/height into [540, 3840] and aligns to an even integer.
[[nodiscard]] uint32_t clamp_even_resolution(int raw_px) noexcept;

struct TopBarLayout {
    float icon_btn_w = 32.0f;
    float gms_btn_w = 112.0f;
    float right_cluster_w = 380.0f;
    float title_max_w = 240.0f;
    bool show_status_chip = true;
};

// Computes non-overlapping top-bar button widths and left-title budget across landscape & narrow portrait widths.
[[nodiscard]] TopBarLayout compute_top_bar_layout(
    float bar_w,
    bool has_segoe_icons,
    bool gms_installing,
    float dpi_scale) noexcept;

// Computes responsive right quick-tool dock button height so all 8 buttons + bottom Collapse chevron fit cleanly.
[[nodiscard]] float compute_right_dock_button_height(float avail_h, float dpi_scale) noexcept;

// Resolves guest aspect dimensions for the Keymap Editor: live frame -> configured instance dims -> 1920x1080.
[[nodiscard]] std::pair<uint32_t, uint32_t> resolve_keymap_guest_dimensions(
    uint32_t frame_w,
    uint32_t frame_h,
    uint32_t configured_w,
    uint32_t configured_h) noexcept;

// Applies QivPlayer's Windows 11 Fluent Light or Dark Dear ImGui theme with DPI-scaled style metrics.
void apply_fluent_theme(bool dark_mode, float dpi_scale = 1.0f) noexcept;

// Loads Windows native Segoe UI / Semibold fonts and merges SegoeIcons.ttf PUA glyphs when present.
[[nodiscard]] FluentFonts load_fluent_fonts(float dpi_scale = 1.0f) noexcept;

} // namespace qiv::shell

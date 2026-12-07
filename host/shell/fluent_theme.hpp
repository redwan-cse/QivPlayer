// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <optional>
#include <utility>

struct ImFont;

namespace qiv::shell {

inline constexpr uint32_t kDefaultTopBarHeight = 36u;

struct GuestViewportRect {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
};

// Computes the Android framebuffer viewport strictly beneath the dedicated top control bar.
[[nodiscard]] GuestViewportRect compute_guest_viewport(
    uint32_t client_w,
    uint32_t client_h,
    uint32_t top_bar_h = kDefaultTopBarHeight) noexcept;

// Fits a guest resolution + top control bar cleanly inside 88% of the host monitor work area
// while preserving the exact guest aspect ratio (prevents clipping on 4K/portrait configs).
[[nodiscard]] std::pair<uint32_t, uint32_t> compute_fitted_window_client_size(
    uint32_t guest_w,
    uint32_t guest_h,
    uint32_t top_bar_h,
    uint32_t work_w,
    uint32_t work_h) noexcept;

// Maps a client-area mouse coordinate into normalized [0, 1] guest UV coordinates.
// Returns std::nullopt when the point falls inside the top bar or outside the guest viewport.
[[nodiscard]] std::optional<std::pair<float, float>> map_window_point_to_guest_uv(
    int32_t px,
    int32_t py,
    const GuestViewportRect& vp) noexcept;

struct FluentFonts {
    ImFont* body = nullptr;
    ImFont* title = nullptr;
};

// Applies QivPlayer's Windows 11 Fluent Light or Dark Dear ImGui theme.
void apply_fluent_theme(bool dark_mode) noexcept;

// Loads Windows native Segoe UI fonts (falls back gracefully to Dear ImGui's built-in font).
[[nodiscard]] FluentFonts load_fluent_fonts(float dpi_scale = 1.0f) noexcept;

} // namespace qiv::shell

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace qiv::gfx {

// Decision D2 (Phase 7A.5 S0.4): ANGLE D3D11 is the default renderer and Vulkan
// is an explicit opt-in preview until the Phase 7A.5 proof gate (S6.1-S6.4) passes.
// Flipping this single switch at S6.5 restores Vulkan as the Auto default.
inline constexpr bool kDefaultAutoSelectsVulkan = false;

enum class GfxBackendChoice : uint8_t {
    Auto = 0,
    Angle,
    Vulkan,
    Software,
};

[[nodiscard]] constexpr std::optional<GfxBackendChoice> parse_gfx_backend_choice(
    std::string_view sv) noexcept {
    if (sv == "auto") {
        return GfxBackendChoice::Auto;
    }
    if (sv == "angle") {
        return GfxBackendChoice::Angle;
    }
    if (sv == "vulkan") {
        return GfxBackendChoice::Vulkan;
    }
    if (sv == "software") {
        return GfxBackendChoice::Software;
    }
    return std::nullopt;
}

[[nodiscard]] constexpr const char* gfx_backend_choice_name(GfxBackendChoice choice) noexcept {
    switch (choice) {
        case GfxBackendChoice::Auto:     return "auto";
        case GfxBackendChoice::Angle:    return "angle";
        case GfxBackendChoice::Vulkan:   return "vulkan";
        case GfxBackendChoice::Software: return "software";
    }
    return "angle";
}

[[nodiscard]] constexpr GfxBackendChoice resolve_gfx_backend_for_hardware(
    GfxBackendChoice requested,
    bool prefer_angle_auto,
    bool vulkan_interop_ok) noexcept {
    switch (requested) {
        case GfxBackendChoice::Angle:
            return GfxBackendChoice::Angle;
        case GfxBackendChoice::Software:
            return GfxBackendChoice::Software;
        case GfxBackendChoice::Auto:
            if (!kDefaultAutoSelectsVulkan || prefer_angle_auto) {
                return GfxBackendChoice::Angle;
            }
            return vulkan_interop_ok ? GfxBackendChoice::Vulkan : GfxBackendChoice::Angle;
        case GfxBackendChoice::Vulkan:
            return vulkan_interop_ok ? GfxBackendChoice::Vulkan : GfxBackendChoice::Angle;
    }
    return GfxBackendChoice::Angle;
}

[[nodiscard]] constexpr GfxBackendChoice resolve_gfx_backend(
    GfxBackendChoice requested,
    bool vulkan_interop_ok) noexcept {
    return resolve_gfx_backend_for_hardware(requested, false, vulkan_interop_ok);
}

} // namespace qiv::gfx

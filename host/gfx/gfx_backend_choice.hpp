// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace qiv::gfx {

// Decision D2 (Phase 7B.6B): Vulkan 1.3 + ANGLE Vulkan ES 3.2 is promoted to the Auto default
// on verified modern NVIDIA, AMD RDNA, and Intel Arc/Iris Xe GPUs when DXGI-Vulkan interop
// succeeds (backed by sandboxed Low-IL worker, dEQP-VK, dEQP-GLES31/32, and live WHPX gates),
// with automatic fallback to ANGLE D3D11 ES 3.0 on Intel UHD / legacy GPUs / low-RAM / failed interop.
inline constexpr bool kDefaultAutoSelectsVulkan = true;

enum class GfxBackendChoice : uint8_t {
    Auto = 0,
    Angle,
    Vulkan,
    Software,
};

enum class AngleSubBackend : uint8_t {
    Auto = 0,
    D3D11 = 1,
    Vulkan = 2,
};

[[nodiscard]] constexpr std::optional<AngleSubBackend> parse_angle_sub_backend(
    std::string_view sv) noexcept {
    if (sv == "auto") {
        return AngleSubBackend::Auto;
    }
    if (sv == "d3d11") {
        return AngleSubBackend::D3D11;
    }
    if (sv == "vulkan") {
        return AngleSubBackend::Vulkan;
    }
    return std::nullopt;
}

[[nodiscard]] constexpr const char* angle_sub_backend_name(AngleSubBackend mode) noexcept {
    switch (mode) {
        case AngleSubBackend::Auto:   return "auto";
        case AngleSubBackend::D3D11:  return "d3d11";
        case AngleSubBackend::Vulkan: return "vulkan";
    }
    return "d3d11";
}

struct CrossVendorGpuPlan {
    GfxBackendChoice primary = GfxBackendChoice::Angle;
    AngleSubBackend angle_mode = AngleSubBackend::D3D11;
    bool enable_vulkan = false;
    bool allow_angle_vulkan = false;
    const char* reason = "";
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

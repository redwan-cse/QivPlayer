// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Pure C++ helper for decoding QivPlayer boot GPU identity strings and inferring Vulkan vendor IDs.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace qiv::gfx {

struct QivAdrenoTierMetadata {
    uint32_t vulkan_vendor_id = 0x5143u;
    uint32_t vulkan_device_id = 0u;
    uint32_t vulkan_driver_version = 0u;
    const char* gl_vendor = "Qualcomm";
    const char* gl_renderer = "";
    const char* gl_version_string = "OpenGL ES 3.0 QivPlayer";
};

[[nodiscard]] inline std::string decode_qiv_boot_gpu_string(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (char ch : encoded) {
        out.push_back(ch == '~' ? ' ' : ch);
    }
    return out;
}

namespace detail {

[[nodiscard]] inline char ascii_lower(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

[[nodiscard]] inline bool contains_icase(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0u; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0u; j < needle.size(); ++j) {
            if (ascii_lower(haystack[i + j]) != ascii_lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

} // namespace detail

[[nodiscard]] inline uint32_t infer_vulkan_vendor_id(
    std::string_view vendor,
    std::string_view renderer,
    uint32_t fallback_id) noexcept {
    if (detail::contains_icase(vendor, "qualcomm") || detail::contains_icase(renderer, "adreno")) {
        return 0x5143u; // Qualcomm PCI/Khronos vendor ID
    }
    if (detail::contains_icase(vendor, "arm") ||
        detail::contains_icase(renderer, "mali") ||
        detail::contains_icase(renderer, "immortalis")) {
        return 0x13B5u; // ARM
    }
    if (detail::contains_icase(vendor, "samsung") || detail::contains_icase(renderer, "xclipse")) {
        return 0x144Du; // Samsung Electronics
    }
    if (detail::contains_icase(vendor, "huawei") ||
        detail::contains_icase(vendor, "hisilicon") ||
        detail::contains_icase(renderer, "maleoon")) {
        return 0x19E5u; // Huawei / HiSilicon
    }
    if (detail::contains_icase(vendor, "nvidia") || detail::contains_icase(renderer, "tegra")) {
        return 0x10DEu; // NVIDIA
    }
    if (detail::contains_icase(vendor, "amd") || detail::contains_icase(renderer, "radeon")) {
        return 0x1002u; // AMD
    }
    if (detail::contains_icase(vendor, "intel")) {
        return 0x8086u; // Intel
    }
    if (detail::contains_icase(vendor, "imagination") || detail::contains_icase(renderer, "powervr")) {
        return 0x1010u; // Imagination Technologies
    }
    return fallback_id;
}

// Qualcomm Adreno virtual GPU metadata ensuring consistent OpenGL ES 3.0 and Vulkan device identity
// without hybrid "(ANGLE ...)" GL_VERSION driver-parser collisions.
// Catalog tiers (Phase 6I, decision D18): 710, 740, 840. The 530, 540 and 640 rows serve a Custom
// GPU identity that names them (decisions D20 and D22).
[[nodiscard]] inline std::optional<QivAdrenoTierMetadata> lookup_adreno_tier_metadata(
    std::string_view renderer) noexcept {
    constexpr QivAdrenoTierMetadata kAdrenoTiers[] = {
        {0x5143u, 0x05030002u, 0x00500300u, "Qualcomm", "Adreno (TM) 530", "OpenGL ES 3.0 V@0615.0 QivPlayer"},
        {0x5143u, 0x05040001u, 0x00500400u, "Qualcomm", "Adreno (TM) 540", "OpenGL ES 3.0 V@0615.0 QivPlayer"},
        {0x5143u, 0x06040001u, 0x00600400u, "Qualcomm", "Adreno (TM) 640", "OpenGL ES 3.0 V@0676.0 QivPlayer"},
        {0x5143u, 0x07010000u, 0x00700100u, "Qualcomm", "Adreno (TM) 710", "OpenGL ES 3.0 V@0744.0 QivPlayer"},
        {0x5143u, 0x07040001u, 0x00700400u, "Qualcomm", "Adreno (TM) 740", "OpenGL ES 3.0 V@0744.0 QivPlayer"},
        {0x5143u, 0x08040001u, 0x00800400u, "Qualcomm", "Adreno (TM) 840", "OpenGL ES 3.0 V@0805.0 QivPlayer"},
    };
    for (const auto& tier : kAdrenoTiers) {
        if (detail::contains_icase(renderer, tier.gl_renderer)) {
            return tier;
        }
    }
    return std::nullopt;
}

// Formats an Adreno GL_VERSION string matching the active backed OpenGL ES version (3.0 vs 3.2)
// without falsely claiming 3.2 on ANGLE D3D11 (Review Focus #4).
[[nodiscard]] inline std::string format_adreno_gl_version(
    const QivAdrenoTierMetadata& tier,
    bool es32_active) {
    std::string out(tier.gl_version_string != nullptr ? tier.gl_version_string : "OpenGL ES 3.0 QivPlayer");
    if (es32_active) {
        constexpr std::string_view kPrefix30 = "OpenGL ES 3.0";
        if (out.starts_with(kPrefix30)) {
            out[12] = '2';
        }
    }
    return out;
}

} // namespace qiv::gfx

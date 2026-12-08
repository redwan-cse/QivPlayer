// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Pure C++ helper for decoding QivPlayer boot GPU identity strings and inferring Vulkan vendor IDs.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace qiv::gfx {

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

} // namespace qiv::gfx

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace qiv::tests {

// Test-only deterministic fixture generators (kept out of production qiv_devices).
[[nodiscard]] bool write_bgra32_png_for_test(
    std::string_view utf8_path,
    std::span<const uint8_t> bgra,
    uint32_t width,
    uint32_t height) noexcept;

[[nodiscard]] bool write_test_h264_mp4_for_test(
    std::string_view utf8_path,
    uint32_t width,
    uint32_t height,
    uint32_t frame_count) noexcept;

} // namespace qiv::tests

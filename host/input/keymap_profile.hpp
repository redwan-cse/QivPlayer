// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace qiv::input {

struct KeyTapBinding {
    uint32_t win_vk = 0u; // 0 = unbound
    float x = 0.5f;       // Normalized [0.0, 1.0]
    float y = 0.5f;       // Normalized [0.0, 1.0]
};

struct KeymapProfile {
    static constexpr size_t kMaxTapSlots = 8u; // Slots 2..9
    static constexpr size_t kMaxJsonBytes = 256u * 1024u;

    uint32_t toggle_aim_vk = 0x70u; // VK_F1
    float wasd_center_x = 0.18f;
    float wasd_center_y = 0.76f;
    float wasd_radius = 0.10f;
    float aim_anchor_x = 0.65f;
    float aim_anchor_y = 0.50f;
    float aim_sensitivity = 0.0015f;
    float aim_margin = 0.12f;
    std::array<KeyTapBinding, kMaxTapSlots> slot_bindings{};
};

[[nodiscard]] KeymapProfile default_fps_profile() noexcept;
[[nodiscard]] std::expected<KeymapProfile, std::string> parse_keymap_json(std::string_view json);
[[nodiscard]] std::expected<KeymapProfile, std::string> load_keymap_file(const std::filesystem::path& path);

} // namespace qiv::input

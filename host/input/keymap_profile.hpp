// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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

[[nodiscard]] std::string serialize_keymap_json(const KeymapProfile& profile);
[[nodiscard]] std::expected<void, std::string> save_keymap_file(
    const std::filesystem::path& path,
    const KeymapProfile& profile);

// Validates a keymap profile display name (1..40 chars in [A-Za-z0-9 _-], rejecting path traversal).
[[nodiscard]] std::optional<std::string> sanitize_keymap_profile_name(std::string_view raw);
[[nodiscard]] bool is_reserved_keymap_profile_name(std::string_view raw) noexcept;
[[nodiscard]] std::filesystem::path default_keymaps_dir();
[[nodiscard]] std::vector<std::string> list_keymap_profiles(const std::filesystem::path& dir);
[[nodiscard]] std::string format_vk_label(uint32_t win_vk);

} // namespace qiv::input

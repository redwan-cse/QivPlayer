// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "shell/fluent_theme.hpp"
#include "shell/screenshot.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(tick));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

TEST_CASE("Fluent top bar viewport reserves 36px cleanly and blocks top-bar clicks from leaking to guest", "[shell][fluent]") {
    // Review Focus #4: 1280x756 window with 36px top bar -> guest viewport is exact 1280x720 at y=36.
    const auto vp = qiv::shell::compute_guest_viewport(1280u, 756u, 36u);
    REQUIRE(vp.x == 0u);
    REQUIRE(vp.y == 36u);
    REQUIRE(vp.width == 1280u);
    REQUIRE(vp.height == 720u);

    // Click inside the 36px top bar MUST return nullopt (never forwarded to QivTouchDevice!).
    REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(640, 0, vp).has_value());
    REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(640, 18, vp).has_value());
    REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(640, 35, vp).has_value());

    // Click at top-left and bottom-right of guest viewport maps accurately to [0, 1].
    const auto top_left = qiv::shell::map_window_point_to_guest_uv(0, 36, vp);
    REQUIRE(top_left.has_value());
    REQUIRE(top_left->first == 0.0f);
    REQUIRE(top_left->second == 0.0f);

    const auto mid = qiv::shell::map_window_point_to_guest_uv(640, 36 + 360, vp);
    REQUIRE(mid.has_value());
    REQUIRE(mid->first > 0.49f);
    REQUIRE(mid->first < 0.51f);
    REQUIRE(mid->second > 0.49f);
    REQUIRE(mid->second < 0.51f);

    const auto bot_right = qiv::shell::map_window_point_to_guest_uv(1280, 756, vp);
    REQUIRE(bot_right.has_value());
    REQUIRE(bot_right->first == 1.0f);
    REQUIRE(bot_right->second == 1.0f);

    // Minimized / undersized windows MUST NOT underflow unsigned arithmetic.
    const auto zero_vp = qiv::shell::compute_guest_viewport(0u, 0u, 36u);
    REQUIRE(zero_vp.width == 0u);
    REQUIRE(zero_vp.height == 0u);
    REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(0, 0, zero_vp).has_value());

    const auto tiny_vp = qiv::shell::compute_guest_viewport(800u, 20u, 36u);
    REQUIRE(tiny_vp.height == 0u);
}

TEST_CASE("WIC screenshot encoder writes valid PNG files and rejects mismatched RGBA buffer sizes", "[shell][fluent]") {
    TempDir tmp("qiv_png_test");
    const auto out_png = tmp.path / "shot.png";

    // Reject wrong byte count cleanly.
    std::vector<uint8_t> short_buf(10u, 0u);
    REQUIRE_FALSE(qiv::shell::save_rgba_png(out_png, 16u, 16u, short_buf).has_value());

    // Encode 16x16 solid blue-green RGBA image.
    std::vector<uint8_t> rgba(16u * 16u * 4u, 0u);
    for (size_t i = 0u; i < 16u * 16u; ++i) {
        rgba[i * 4u + 0u] = 0x25u;
        rgba[i * 4u + 1u] = 0x63u;
        rgba[i * 4u + 2u] = 0xEBu;
        rgba[i * 4u + 3u] = 0xFFu;
    }
    auto res = qiv::shell::save_rgba_png(out_png, 16u, 16u, rgba);
    INFO((res.has_value() ? res->string() : res.error()));
    REQUIRE(res.has_value());
    REQUIRE(std::filesystem::is_regular_file(out_png));

    // Verify PNG signature (\x89PNG\r\n\x1a\n).
    std::ifstream ifs(out_png, std::ios::binary);
    uint8_t magic[8]{};
    ifs.read(reinterpret_cast<char*>(magic), 8);
    REQUIRE(ifs.gcount() == 8);
    REQUIRE(magic[0] == 0x89u);
    REQUIRE(magic[1] == 'P');
    REQUIRE(magic[2] == 'N');
    REQUIRE(magic[3] == 'G');
    REQUIRE(magic[4] == 0x0Du);
    REQUIRE(magic[5] == 0x0Au);
    REQUIRE(magic[6] == 0x1Au);
    REQUIRE(magic[7] == 0x0Au);
}

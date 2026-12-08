// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "input/input_mapper.hpp"
#include "input/keymap_profile.hpp"
#include "input/raw_input_bridge.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct RecordedTouch {
    uint32_t slot_mask = 0;
    std::array<QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots{};
    uint64_t ts = 0;
};

struct RecordedKey {
    uint32_t code = 0;
    int32_t value = 0;
    uint64_t ts = 0;
};

struct RecordedScroll {
    int32_t dx = 0;
    int32_t dy = 0;
    uint64_t ts = 0;
};

class MockInputSink final : public qiv::input::IInputSink {
public:
    bool send_touch_frame(
        uint32_t slot_mask,
        std::span<const QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots,
        uint64_t timestamp_us) noexcept override {
        RecordedTouch rec{};
        rec.slot_mask = slot_mask;
        for (size_t i = 0; i < QIV_TOUCH_MAX_SLOTS; ++i) {
            rec.slots[i] = slots[i];
        }
        rec.ts = timestamp_us;
        touches.push_back(rec);
        return true;
    }

    bool send_key_event(uint32_t linux_keycode, int32_t value, uint64_t timestamp_us) noexcept override {
        keys.push_back({linux_keycode, value, timestamp_us});
        return true;
    }

    bool send_scroll_event(int32_t delta_x, int32_t delta_y, uint64_t timestamp_us) noexcept override {
        scrolls.push_back({delta_x, delta_y, timestamp_us});
        return true;
    }

    void clear() {
        touches.clear();
        keys.clear();
        scrolls.clear();
    }

    std::vector<RecordedTouch> touches;
    std::vector<RecordedKey> keys;
    std::vector<RecordedScroll> scrolls;
};

} // namespace

TEST_CASE("KeymapProfile parses valid JSON and rejects malformed or oversized inputs", "[input][keymap]") {
    const std::string valid_json = R"({
        "toggle_aim_vk": 112,
        "wasd_center_x": 0.20,
        "wasd_center_y": 0.75,
        "wasd_radius": 0.12,
        "aim_anchor_x": 0.60,
        "aim_anchor_y": 0.50,
        "aim_sensitivity": 0.002,
        "aim_margin": 0.10,
        "slots": [
            {"slot": 2, "vk": 32, "x": 0.90, "y": 0.80},
            {"slot": 3, "vk": 82, "x": 0.82, "y": 0.70}
        ]
    })";
    auto res = qiv::input::parse_keymap_json(valid_json);
    REQUIRE(res.has_value());
    REQUIRE(res->toggle_aim_vk == 112u);
    REQUIRE(std::abs(res->wasd_center_x - 0.20f) < 1e-4f);
    REQUIRE(std::abs(res->wasd_radius - 0.12f) < 1e-4f);
    REQUIRE(res->slot_bindings[0].win_vk == 32u); // Slot 2 -> index 0
    REQUIRE(std::abs(res->slot_bindings[0].x - 0.90f) < 1e-4f);
    REQUIRE(res->slot_bindings[1].win_vk == 82u); // Slot 3 -> index 1

    // Out-of-bounds coordinates (> 1.0 or < 0.0) must fail cleanly.
    REQUIRE_FALSE(qiv::input::parse_keymap_json(R"({"wasd_center_x": 1.5})").has_value());
    REQUIRE_FALSE(qiv::input::parse_keymap_json(R"({"aim_margin": -0.1})").has_value());
    REQUIRE_FALSE(qiv::input::parse_keymap_json(R"({"slots": [{"slot": 1, "vk": 32, "x": 0.5, "y": 0.5}]})").has_value());
    REQUIRE_FALSE(qiv::input::parse_keymap_json(R"({"slots": [{"slot": 10, "vk": 32, "x": 0.5, "y": 0.5}]})").has_value());
    REQUIRE_FALSE(qiv::input::parse_keymap_json("{not valid json").has_value());

    // Oversized JSON (> 256 KiB) must be rejected immediately.
    std::string huge(qiv::input::KeymapProfile::kMaxJsonBytes + 16u, ' ');
    REQUIRE_FALSE(qiv::input::parse_keymap_json(huge).has_value());
}

TEST_CASE("InputMapper maps letterboxed UI_CURSOR_FREE mouse/keyboard accurately and ignores letterbox bars", "[input][keymap]") {
    MockInputSink sink;
    qiv::input::InputMapper mapper(sink, qiv::input::default_fps_profile());
    // 16:9 guest (1280x720) inside 4:3 window (1280x960) -> vertical letterbox bars: y in [120, 840).
    mapper.set_viewport(1280u, 960u, 1280u, 720u);
    REQUIRE(mapper.mode() == qiv::input::InputMode::UiCursorFree);

    // Click inside top black letterbox bar (y=50) MUST be ignored.
    mapper.on_mouse_button(0, true, 640, 50, 100ULL);
    REQUIRE(sink.touches.empty());

    // Click exact center of letterboxed viewport (640, 480) -> normalized (0.5, 0.5) -> (~16384, ~16384).
    mapper.on_mouse_button(0, true, 640, 480, 200ULL);
    REQUIRE(sink.touches.size() == 1u);
    REQUIRE((sink.touches[0].slot_mask & 1u) != 0u);
    REQUIRE(sink.touches[0].slots[0].tracking_id >= 0);
    REQUIRE(std::abs(static_cast<int>(sink.touches[0].slots[0].x) - 16384) <= 32);
    REQUIRE(std::abs(static_cast<int>(sink.touches[0].slots[0].y) - 16384) <= 32);

    // Drag to top-left of guest viewport (0, 120) -> (0, 0).
    mapper.on_mouse_move(0, 120, 300ULL);
    REQUIRE(sink.touches.size() == 2u);
    REQUIRE(sink.touches[1].slots[0].x == 0u);
    REQUIRE(sink.touches[1].slots[0].y == 0u);

    // Release emits tracking_id == -1.
    mapper.on_mouse_button(0, false, 0, 120, 400ULL);
    REQUIRE(sink.touches.size() == 3u);
    REQUIRE(sink.touches[2].slots[0].tracking_id == -1);
    REQUIRE(mapper.active_touch_count() == 0u);

    // Wheel & keyboard in UI_CURSOR_FREE.
    mapper.on_mouse_wheel(120, 640, 480, 500ULL);
    REQUIRE(sink.scrolls.size() == 1u);
    REQUIRE(sink.scrolls[0].dy == 1);

    mapper.on_key(0x1Bu /*VK_ESCAPE*/, 0, false, true, 600ULL);
    mapper.on_key(0x1Bu /*VK_ESCAPE*/, 0, false, false, 700ULL);
    REQUIRE(sink.keys.size() == 2u);
    REQUIRE(sink.keys[0].code == 158u /*KEY_BACK*/);
    REQUIRE(sink.keys[0].value == 1);
    REQUIRE(sink.keys[1].value == 0);

    // URL punctuation and numpad keys (regression for typing "google.com" in Chromium).
    REQUIRE(qiv::input::win_vk_to_linux_key(0xBEu /*VK_OEM_PERIOD*/, 0, false) == 52u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x6Eu /*VK_DECIMAL*/, 0, false) == 52u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0xBFu /*VK_OEM_2 slash*/, 0, false) == 53u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0xBAu /*VK_OEM_1 semicolon/colon*/, 0, false) == 39u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0xBDu /*VK_OEM_MINUS*/, 0, false) == 12u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0xBBu /*VK_OEM_PLUS*/, 0, false) == 13u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x60u /*VK_NUMPAD0*/, 0, false) == 11u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x61u /*VK_NUMPAD1*/, 0, false) == 2u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x69u /*VK_NUMPAD9*/, 0, false) == 10u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x14u /*VK_CAPITAL*/, 0, false) == 58u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x23u /*VK_END*/, 0, false) == 107u);
    REQUIRE(qiv::input::win_vk_to_linux_key(0x2Du /*VK_INSERT*/, 0, false) == 110u);
}

TEST_CASE("InputMapper AIM_LOCKED normalizes WASD, performs atomic 360 camera lift/re-touch, and releases all on focus loss", "[input][keymap]") {
    MockInputSink sink;
    auto prof = qiv::input::default_fps_profile();
    prof.wasd_center_x = 0.20f;
    prof.wasd_center_y = 0.75f;
    prof.wasd_radius = 0.10f;
    prof.aim_anchor_x = 0.65f;
    prof.aim_anchor_y = 0.50f;
    prof.aim_sensitivity = 0.01f;
    prof.aim_margin = 0.10f;
    prof.slot_bindings[0] = {0x20u /*VK_SPACE*/, 0.90f, 0.80f}; // Slot 2

    qiv::input::InputMapper mapper(sink, prof);
    mapper.set_viewport(1280u, 720u, 1280u, 720u);
    mapper.set_mode(qiv::input::InputMode::AimLocked, 100ULL);
    REQUIRE(mapper.mode() == qiv::input::InputMode::AimLocked);

    // Hold W + D -> Slot 0 moves 45 deg up-right at exact normalized distance wasd_radius.
    mapper.on_key(0x57u /*W*/, 0, false, true, 200ULL);
    mapper.on_key(0x44u /*D*/, 0, false, true, 210ULL);
    REQUIRE(sink.touches.size() >= 2u);
    const auto& diag = sink.touches.back().slots[0];
    REQUIRE(diag.tracking_id >= 0);
    const float nx = static_cast<float>(diag.x) / static_cast<float>(QIV_TOUCH_ABS_MAX);
    const float ny = static_cast<float>(diag.y) / static_cast<float>(QIV_TOUCH_ABS_MAX);
    const float dx = nx - prof.wasd_center_x;
    const float dy = ny - prof.wasd_center_y;
    REQUIRE(dx > 0.0f);
    REQUIRE(dy < 0.0f);
    REQUIRE(std::abs(std::hypot(dx, dy) - prof.wasd_radius) < 0.005f);

    // Press Space (Slot 2 hotkey) simultaneously with WASD (Slot 0).
    mapper.on_key(0x20u /*VK_SPACE*/, 0, false, true, 220ULL);
    REQUIRE((sink.touches.back().slot_mask & (1u << 2u)) != 0u);
    REQUIRE(sink.touches.back().slots[2].tracking_id >= 0);

    // Continuous raw mouse delta pushing Slot 1 past right margin (1.0 - 0.10 = 0.90)
    // MUST trigger atomic lift (tracking_id == -1) -> recenter (new tracking_id at anchor)!
    sink.clear();
    mapper.on_raw_mouse_delta(10, 0, 300ULL); // Anchor 0.65 -> 0.75 (active)
    REQUIRE(!sink.touches.empty());
    const int32_t first_aim_tid = sink.touches.back().slots[1].tracking_id;
    REQUIRE(first_aim_tid >= 0);

    sink.clear();
    mapper.on_raw_mouse_delta(20, 0, 310ULL); // 0.75 + 0.20 = 0.95 > 0.90 -> atomic lift + recenter!
    bool saw_lift = false;
    bool saw_recenter = false;
    int32_t recentered_tid = -1;
    for (const auto& t : sink.touches) {
        if ((t.slot_mask & (1u << 1u)) != 0u) {
            if (t.slots[1].tracking_id == -1) {
                saw_lift = true;
            } else if (saw_lift && t.slots[1].tracking_id != first_aim_tid) {
                saw_recenter = true;
                recentered_tid = t.slots[1].tracking_id;
            }
        }
    }
    REQUIRE(saw_lift);
    REQUIRE(saw_recenter);
    REQUIRE(recentered_tid > first_aim_tid);

    // Review Focus #1: Focus loss (release_all) MUST cleanly release EVERY active slot (0, 1, 2).
    sink.clear();
    mapper.release_all(400ULL);
    REQUIRE(mapper.active_touch_count() == 0u);
    REQUIRE(sink.touches.size() == 1u);
    REQUIRE((sink.touches[0].slot_mask & ((1u << 0u) | (1u << 1u) | (1u << 2u))) ==
            ((1u << 0u) | (1u << 1u) | (1u << 2u)));
    REQUIRE(sink.touches[0].slots[0].tracking_id == -1);
    REQUIRE(sink.touches[0].slots[1].tracking_id == -1);
    REQUIRE(sink.touches[0].slots[2].tracking_id == -1);
}

TEST_CASE("RawInputBridge preserves focus across WM_CAPTURECHANGED and unlocks on WM_SIZE(SIZE_MINIMIZED)", "[input]") {
    qiv::input::RawInputBridge bridge(nullptr, nullptr);
    (void)bridge.handle_message(nullptr, WM_SETFOCUS, 0u, 0);

    // Click + release + WM_CAPTURECHANGED must NOT drop focus or break subsequent AimLocked toggle.
    (void)bridge.handle_message(nullptr, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(100, 100));
    (void)bridge.handle_message(nullptr, WM_LBUTTONUP, 0u, MAKELPARAM(100, 100));
    (void)bridge.handle_message(nullptr, WM_CAPTURECHANGED, 0u, 0);

    bridge.toggle_aim_lock();
    REQUIRE(bridge.mode() == qiv::input::InputMode::AimLocked);

    // WM_CAPTURECHANGED while AimLocked must NOT drop AimLocked mode.
    (void)bridge.handle_message(nullptr, WM_CAPTURECHANGED, 0u, 0);
    REQUIRE(bridge.mode() == qiv::input::InputMode::AimLocked);

    // Minimizing the window MUST release all slots and exit AimLocked cleanly.
    (void)bridge.handle_message(nullptr, WM_SIZE, SIZE_MINIMIZED, 0);
    REQUIRE(bridge.mode() == qiv::input::InputMode::UiCursorFree);
    REQUIRE(bridge.active_touch_count() == 0u);
}

TEST_CASE("KeymapProfile JSON serialization round-trips cleanly, sanitizes profile names, and hot-reloads RawInputBridge", "[input][keymap]") {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("qiv_keymap_test_" + std::to_string(tick));
    std::filesystem::create_directories(tmp_dir);
    struct DirCleanup {
        std::filesystem::path p;
        ~DirCleanup() {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        }
    } cleanup{tmp_dir};

    qiv::input::KeymapProfile orig = qiv::input::default_fps_profile();
    orig.toggle_aim_vk = 0x72u; // VK_F3
    orig.wasd_center_x = 0.22f;
    orig.wasd_center_y = 0.74f;
    orig.wasd_radius = 0.13f;
    orig.aim_anchor_x = 0.68f;
    orig.aim_anchor_y = 0.48f;
    orig.aim_sensitivity = 0.0025f;
    orig.aim_margin = 0.15f;
    orig.slot_bindings = {};
    orig.slot_bindings[0] = {0x20u, 0.91f, 0.71f}; // Slot 2: Space
    orig.slot_bindings[2] = {0x46u, 0.75f, 0.60f}; // Slot 4: F
    orig.slot_bindings[7] = {0x39u, 0.50f, 0.92f}; // Slot 9: 9

    const auto file_path = tmp_dir / "PUBG_Mobile-1.json";
    auto saved = qiv::input::save_keymap_file(file_path, orig);
    INFO((saved.has_value() ? std::string("OK") : saved.error()));
    REQUIRE(saved.has_value());

    auto loaded = qiv::input::load_keymap_file(file_path);
    INFO((loaded.has_value() ? std::string("OK") : loaded.error()));
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->toggle_aim_vk == 0x72u);
    REQUIRE(std::fabs(loaded->wasd_center_x - 0.22f) < 1e-3f);
    REQUIRE(std::fabs(loaded->wasd_center_y - 0.74f) < 1e-3f);
    REQUIRE(std::fabs(loaded->wasd_radius - 0.13f) < 1e-3f);
    REQUIRE(std::fabs(loaded->aim_anchor_x - 0.68f) < 1e-3f);
    REQUIRE(std::fabs(loaded->aim_anchor_y - 0.48f) < 1e-3f);
    REQUIRE(std::fabs(loaded->aim_sensitivity - 0.0025f) < 1e-4f);
    REQUIRE(std::fabs(loaded->aim_margin - 0.15f) < 1e-3f);
    REQUIRE(loaded->slot_bindings[0].win_vk == 0x20u);
    REQUIRE(loaded->slot_bindings[1].win_vk == 0u);
    REQUIRE(loaded->slot_bindings[2].win_vk == 0x46u);
    REQUIRE(loaded->slot_bindings[7].win_vk == 0x39u);

    // Review Focus #4: Profile name sanitizer rejects traversal, separators, and control chars.
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("   ").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("..").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("..\\evil").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("../evil").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("foo/bar").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("C:drive").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name("bad\nname").has_value());
    REQUIRE_FALSE(qiv::input::sanitize_keymap_profile_name(std::string(41u, 'a')).has_value());
    REQUIRE(qiv::input::sanitize_keymap_profile_name("  PUBG_Mobile-1  ") == "PUBG_Mobile-1");
    REQUIRE(qiv::input::sanitize_keymap_profile_name("Genshin Impact") == "Genshin Impact");
    // Review Finding #5 (Important): Reserved built-in profile name is detected case-insensitively.
    REQUIRE(qiv::input::is_reserved_keymap_profile_name("Default FPS"));
    REQUIRE(qiv::input::is_reserved_keymap_profile_name("default fps"));
    REQUIRE_FALSE(qiv::input::is_reserved_keymap_profile_name("Custom FPS"));

    // Listing sorted profiles ignores non-.json files and unsafe stems.
    REQUIRE(qiv::input::save_keymap_file(tmp_dir / "Alpha.json", orig).has_value());
    {
        std::ofstream junk(tmp_dir / "notes.txt");
        junk << "ignore";
    }
    const auto listed = qiv::input::list_keymap_profiles(tmp_dir);
    REQUIRE(listed.size() == 2u);
    REQUIRE(listed[0] == "Alpha");
    REQUIRE(listed[1] == "PUBG_Mobile-1");

    REQUIRE(qiv::input::format_vk_label(0x20u) == "Space");
    REQUIRE(qiv::input::format_vk_label(0x70u) == "F1");
    REQUIRE(qiv::input::format_vk_label(0x52u) == "R");
    REQUIRE(qiv::input::format_vk_label(0x31u) == "1");
    REQUIRE(qiv::input::format_vk_label(0x10u) == "Shift");
    REQUIRE(qiv::input::format_vk_label(0x11u) == "Ctrl");
    REQUIRE(qiv::input::format_vk_label(0x09u) == "Tab");

    // Hot-reload updates RawInputBridge::profile() cleanly.
    qiv::input::RawInputBridge bridge(nullptr, nullptr);
    bridge.set_profile(*loaded);
    REQUIRE(bridge.profile().toggle_aim_vk == 0x72u);
    REQUIRE(bridge.profile().slot_bindings[2].win_vk == 0x46u);

    // Deferred Minor #2: Aim clip rect clamps cleanly on standard, snapped, and ultra-narrow (<44px) windows.
    {
        const auto normal = qiv::input::compute_aim_clip_rect(RECT{0, 0, 1280, 760}, 40u, 44u);
        REQUIRE(normal.has_value());
        REQUIRE(normal->left == 0);
        REQUIRE(normal->top == 40);
        REQUIRE(normal->right == 1236);
        REQUIRE(normal->bottom == 760);

        const auto narrow = qiv::input::compute_aim_clip_rect(RECT{0, 0, 30, 400}, 40u, 44u);
        REQUIRE_FALSE(narrow.has_value());

        const auto short_win = qiv::input::compute_aim_clip_rect(RECT{0, 0, 800, 30}, 40u, 44u);
        REQUIRE_FALSE(short_win.has_value());
    }
}

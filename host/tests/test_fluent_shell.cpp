// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "app/app_tab_bridge.hpp"
#include "app/boot_worker.hpp"
#include "app/cli_mode.hpp"
#include "app/device_presets.hpp"
#include "app/display_runtime.hpp"
#include "app/instance_manager.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/fluent_icons.hpp"
#include "shell/fluent_theme.hpp"
#include "shell/imgui_overlay.hpp"
#include "shell/keymap_editor.hpp"
#include "shell/screenshot.hpp"
#include "shell/thumbnail_cache.hpp"
#include "shell/win32_window.hpp"

#include <cmath>

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>
#include <thread>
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

    // Review Focus #3: Oversized 4K and portrait displays fit cleanly inside SPI_GETWORKAREA preserving aspect ratio.
    const auto fit_4k = qiv::shell::compute_fitted_window_client_size(3840u, 2160u, 36u, 1920u, 1040u);
    REQUIRE(fit_4k.first <= 1920u);
    REQUIRE(fit_4k.second <= 1040u);
    REQUIRE(fit_4k.second > 36u);
    const double ar_4k = static_cast<double>(fit_4k.first) / static_cast<double>(fit_4k.second - 36u);
    REQUIRE(ar_4k > 1.76);
    REQUIRE(ar_4k < 1.79);

    const auto fit_portrait = qiv::shell::compute_fitted_window_client_size(1080u, 1920u, 36u, 1920u, 1040u);
    REQUIRE(fit_portrait.first <= 1920u);
    REQUIRE(fit_portrait.second <= 1040u);
    REQUIRE(fit_portrait.second > 36u);
    const double ar_port = static_cast<double>(fit_portrait.first) / static_cast<double>(fit_portrait.second - 36u);
    REQUIRE(ar_port > 0.55);
    REQUIRE(ar_port < 0.58);

    // 1280x720 fits 1:1 inside 1920x1040 work area without downscaling.
    const auto fit_hd = qiv::shell::compute_fitted_window_client_size(1280u, 720u, 36u, 1920u, 1040u);
    REQUIRE(fit_hd.first == 1280u);
    REQUIRE(fit_hd.second == 756u);

    // Phase 6C: 40px top bar + 44px right quick-tool dock inset & letterbox projection.
    REQUIRE(qiv::shell::kDefaultTopBarHeight == 40u);
    REQUIRE(qiv::shell::kDefaultRightDockWidth == 44u);

    const auto vp_dock = qiv::shell::compute_guest_viewport(1324u, 760u, 40u, 44u);
    REQUIRE(vp_dock.x == 0u);
    REQUIRE(vp_dock.y == 40u);
    REQUIRE(vp_dock.width == 1280u);
    REQUIRE(vp_dock.height == 720u);

    // Review Focus #1: Clicks inside the 44px right dock MUST return nullopt.
    REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(1281, 400, vp_dock).has_value());
    REQUIRE_FALSE(qiv::shell::map_window_point_to_guest_uv(1323, 400, vp_dock).has_value());

    // Undersized width <= right_dock_w MUST NOT underflow unsigned arithmetic.
    const auto narrow_vp = qiv::shell::compute_guest_viewport(40u, 760u, 40u, 44u);
    REQUIRE(narrow_vp.width == 0u);
    REQUIRE(narrow_vp.height == 0u);

    // Fitted window reserves right_dock_w alongside top_bar_h cleanly.
    const auto fit_hd_dock = qiv::shell::compute_fitted_window_client_size(1280u, 720u, 40u, 1920u, 1040u, 44u);
    REQUIRE(fit_hd_dock.first == 1324u);
    REQUIRE(fit_hd_dock.second == 760u);

    // Letterboxed inner guest rect: portrait 1080x1920 inside 1280x720 -> centered 405x720.
    const auto lb = qiv::shell::compute_letterboxed_guest_rect(vp_dock, 1080u, 1920u);
    REQUIRE(lb.y == 40u);
    REQUIRE(lb.height == 720u);
    REQUIRE(lb.width == 405u);
    REQUIRE(lb.x == 437u);

    // Review Focus #2: icon_or_fallback returns crisp ASCII when SegoeIcons.ttf is unavailable.
    REQUIRE(std::string_view(qiv::shell::icon_or_fallback(false, qiv::shell::icons::kBack, "Back")) == "Back");
    REQUIRE(std::string_view(qiv::shell::icon_or_fallback(true, qiv::shell::icons::kBack, "Back")) ==
            qiv::shell::icons::kBack);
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

TEST_CASE("WIC thumbnail encoder downscales to <=320x180 atomically and ThumbnailCache loads/reloads/rejects corrupt PNGs", "[shell][fluent][thumb]") {
    TempDir tmp("qiv_thumb_test");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    const auto thumb_path = mgr.thumbnail_path("default");
    REQUIRE(thumb_path.filename() == "thumb.png");

    // Encode a 640x360 landscape image -> downscaled strictly to 320x180.
    std::vector<uint8_t> rgba_land(640u * 360u * 4u, 0xFFu);
    auto saved = qiv::shell::save_rgba_thumbnail_png(thumb_path, 640u, 360u, rgba_land);
    INFO((saved.has_value() ? saved->string() : saved.error()));
    REQUIRE(saved.has_value());
    REQUIRE(std::filesystem::is_regular_file(thumb_path));
    REQUIRE_FALSE(std::filesystem::exists(thumb_path.string() + ".tmp"));

    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u, nullptr, 0u, D3D11_SDK_VERSION,
        &dev, &fl, &ctx);
    REQUIRE(SUCCEEDED(hr));
    REQUIRE(dev != nullptr);

    qiv::shell::ThumbnailCache cache;
    const auto e1 = cache.get_or_load(dev.Get(), "default", thumb_path);
    REQUIRE(e1.has_value());
    REQUIRE(e1->srv != nullptr);
    REQUIRE(e1->width == 320u);
    REQUIRE(e1->height == 180u);
    REQUIRE(cache.size() == 1u);

    // Overwrite with portrait 180x360 -> downscaled to 90x180 and hot-reloaded.
    std::vector<uint8_t> rgba_port(180u * 360u * 4u, 0x80u);
    auto saved2 = qiv::shell::save_rgba_thumbnail_png(thumb_path, 180u, 360u, rgba_port);
    REQUIRE(saved2.has_value());
    const auto e2 = cache.get_or_load(dev.Get(), "default", thumb_path);
    REQUIRE(e2.has_value());
    REQUIRE(e2->srv != nullptr);
    REQUIRE(e2->width == 90u);
    REQUIRE(e2->height == 180u);

    // Review Focus #3: Corrupt and >4 MiB oversized files MUST be rejected cleanly.
    const auto bad_png = tmp.path / "bad.png";
    {
        std::ofstream ofs(bad_png, std::ios::binary);
        ofs << "NOT_A_VALID_PNG";
    }
    REQUIRE_FALSE(cache.get_or_load(dev.Get(), "bad_inst", bad_png).has_value());

    const auto huge_png = tmp.path / "huge.png";
    {
        std::ofstream ofs(huge_png, std::ios::binary);
        std::vector<char> chunk(1024u * 1024u, 0);
        for (int i = 0; i < 5; ++i) {
            ofs.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        }
    }
    REQUIRE_FALSE(cache.get_or_load(dev.Get(), "huge_inst", huge_png).has_value());

    cache.evict("default");
    REQUIRE(cache.size() == 0u);
    cache.clear();
    REQUIRE(cache.size() == 0u);

    // Review Finding #4 (Important): Displacing entries past kMaxEntries in a single frame
    // MUST defer ComPtr destruction until flush_deferred() so ImGui draw-list SRVs stay valid.
    std::vector<ID3D11ShaderResourceView*> live_srvs;
    for (size_t i = 0u; i < qiv::shell::ThumbnailCache::kMaxEntries + 4u; ++i) {
        const auto entry = cache.get_or_load(dev.Get(), "inst_" + std::to_string(i), thumb_path);
        REQUIRE(entry.has_value());
        REQUIRE(entry->srv != nullptr);
        live_srvs.push_back(entry->srv);
    }
    REQUIRE(cache.size() == qiv::shell::ThumbnailCache::kMaxEntries);
    REQUIRE(cache.deferred_release_count() == 4u);
    // Earlier evicted SRV MUST still hold a live COM refcount before flush_deferred().
    live_srvs.front()->AddRef();
    const ULONG refs_before_flush = live_srvs.front()->Release();
    REQUIRE(refs_before_flush >= 1u);
    cache.flush_deferred();
    REQUIRE(cache.deferred_release_count() == 0u);
    cache.clear();
}

TEST_CASE("KeymapEditor letterbox coordinate projection and key capture cancellation behave deterministically", "[shell][fluent][keymap_editor]") {
    // 1. Landscape 1920x1080 inside 1280x720 viewport offset by 40px top bar.
    const auto vp_land = qiv::shell::compute_guest_viewport(1324u, 760u, 40u, 44u);
    const auto lb_land = qiv::shell::compute_letterboxed_guest_rect(vp_land, 1920u, 1080u);
    const auto pt = qiv::shell::guest_norm_to_screen_pos(lb_land, 0.18f, 0.76f);
    const auto back = qiv::shell::screen_pos_to_guest_norm(lb_land, pt.first, pt.second);
    REQUIRE(std::fabs(back.first - 0.18f) < 1e-3f);
    REQUIRE(std::fabs(back.second - 0.76f) < 1e-3f);

    // 2. Portrait 1080x1920 pillarboxed inside 1280x720 viewport; out-of-bounds drags clamp to [0, 1].
    const auto lb_port = qiv::shell::compute_letterboxed_guest_rect(vp_land, 1080u, 1920u);
    const auto pt_p = qiv::shell::guest_norm_to_screen_pos(lb_port, 0.92f, 0.72f);
    const auto back_p = qiv::shell::screen_pos_to_guest_norm(lb_port, pt_p.first, pt_p.second);
    REQUIRE(std::fabs(back_p.first - 0.92f) < 1e-3f);
    REQUIRE(std::fabs(back_p.second - 0.72f) < 1e-3f);

    const auto clamped_lo = qiv::shell::screen_pos_to_guest_norm(lb_port, 0.0f, 0.0f);
    REQUIRE(clamped_lo.first == 0.0f);
    REQUIRE(clamped_lo.second == 0.0f);
    const auto clamped_hi = qiv::shell::screen_pos_to_guest_norm(lb_port, 9999.0f, 9999.0f);
    REQUIRE(clamped_hi.first == 1.0f);
    REQUIRE(clamped_hi.second == 1.0f);

    // 3. Review Focus #4: Key capture consumes VK_ESCAPE to cancel without mutating binding,
    //    and binds valid keys cleanly while marking live apply pending.
    qiv::shell::KeymapEditor editor;
    auto prof = qiv::input::default_fps_profile();
    editor.open(prof, "Default FPS", {"Alpha", "PUBG"});
    REQUIRE(editor.is_open());
    REQUIRE_FALSE(editor.capturing_key());

    editor.begin_capture_slot(0u);
    REQUIRE(editor.capturing_key());
    REQUIRE(editor.on_key_capture(0x1Bu /*VK_ESCAPE*/));
    REQUIRE_FALSE(editor.capturing_key());
    REQUIRE(editor.draft().slot_bindings[0].win_vk == prof.slot_bindings[0].win_vk);

    editor.begin_capture_slot(0u);
    REQUIRE(editor.on_key_capture(0x46u /*'F'*/));
    REQUIRE_FALSE(editor.capturing_key());
    REQUIRE(editor.draft().slot_bindings[0].win_vk == 0x46u);

    editor.begin_capture_aim_toggle();
    REQUIRE(editor.on_key_capture(0x73u /*VK_F4*/));
    REQUIRE(editor.draft().toggle_aim_vk == 0x73u);

    // Review Finding #1 & #5 (Important):
    // - Opening with reserved "Default FPS" defaults save buffer to "Custom FPS" (no combo collision).
    // - Drag release applies live WITHOUT entering key capture; pure click enters capture.
    REQUIRE(editor.save_profile_name() == "Custom FPS");
    REQUIRE(qiv::shell::KeymapEditor::should_trigger_rebind_on_release(true, false));
    REQUIRE_FALSE(qiv::shell::KeymapEditor::should_trigger_rebind_on_release(true, true));
    REQUIRE_FALSE(qiv::shell::KeymapEditor::should_trigger_rebind_on_release(false, false));

    editor.close();
    REQUIRE_FALSE(editor.is_open());
}

TEST_CASE("Device Manager card sorting orders by Index, Name, and Running state cleanly", "[shell][fluent][manager]") {
    qiv::shell::HudInstanceCard c0{};
    c0.id = "beta";
    c0.index = 2u;
    c0.display_name = "Beta";
    c0.running = false;

    qiv::shell::HudInstanceCard c1{};
    c1.id = "gamma";
    c1.index = 0u;
    c1.display_name = "Gamma";
    c1.running = true;

    qiv::shell::HudInstanceCard c2{};
    c2.id = "alpha";
    c2.index = 1u;
    c2.display_name = "alpha";
    c2.running = false;

    std::vector<qiv::shell::HudInstanceCard> cards = {c0, c1, c2};

    // Sort 0: Index ascending.
    qiv::shell::sort_instance_cards(cards, 0);
    REQUIRE(cards[0].index == 0u);
    REQUIRE(cards[1].index == 1u);
    REQUIRE(cards[2].index == 2u);

    // Sort 1: Display name case-insensitive ascending.
    qiv::shell::sort_instance_cards(cards, 1);
    REQUIRE(cards[0].display_name == "alpha");
    REQUIRE(cards[1].display_name == "Beta");
    REQUIRE(cards[2].display_name == "Gamma");

    // Sort 2: Running instances first, then index ascending.
    cards = {c0, c2, c1};
    qiv::shell::sort_instance_cards(cards, 2);
    REQUIRE(cards[0].id == "gamma");
    REQUIRE(cards[0].running);
    REQUIRE(cards[1].index == 1u);
    REQUIRE(cards[2].index == 2u);

    // Effective right dock width respects collapsed / manager / toolbar_visible state.
    qiv::shell::ImGuiOverlay overlay;
    qiv::shell::HudState st{};
    REQUIRE(overlay.effective_right_dock_width(st) == qiv::shell::kDefaultRightDockWidth);
    st.right_dock_collapsed = true;
    REQUIRE(overlay.effective_right_dock_width(st) == 0u);
    st.right_dock_collapsed = false;
    st.manager_mode = true;
    REQUIRE(overlay.effective_right_dock_width(st) == 0u);
    st.manager_mode = false;
    st.toolbar_visible = false;
    REQUIRE(overlay.effective_right_dock_width(st) == 0u);

    // Review Finding #2 (Important): DPI scaling scales chrome dimensions cleanly.
    REQUIRE(qiv::shell::scale_px(40u, 1.0f) == 40u);
    REQUIRE(qiv::shell::scale_px(40u, 1.5f) == 60u);
    REQUIRE(qiv::shell::scale_px(44u, 2.0f) == 88u);
    REQUIRE(qiv::shell::scale_px(40u, 4.0f) == 100u); // Clamped to 2.5x

    // Review Finding #3 (Important): Resolution clamping enforces [540, 3840] and even alignment on commit.
    REQUIRE(qiv::shell::clamp_even_resolution(1) == 540u);
    REQUIRE(qiv::shell::clamp_even_resolution(1281) == 1280u);
    REQUIRE(qiv::shell::clamp_even_resolution(9999) == 3840u);

    // Deferred Minor #1: Narrow portrait top bar fits without overflowing even without SegoeIcons.ttf.
    {
        const auto narrow_ascii = qiv::shell::compute_top_bar_layout(536.0f, false, false, 1.0f);
        REQUIRE(narrow_ascii.right_cluster_w < 430.0f);
        REQUIRE(narrow_ascii.title_max_w >= 80.0f);
        REQUIRE(narrow_ascii.right_cluster_w + narrow_ascii.title_max_w <= 536.0f);
        REQUIRE_FALSE(narrow_ascii.show_status_chip);

        const auto wide_ico = qiv::shell::compute_top_bar_layout(1280.0f, true, false, 1.0f);
        REQUIRE(wide_ico.show_status_chip);
        REQUIRE(wide_ico.title_max_w >= 200.0f);
    }

    // Screenshot #2 & Phase 6D fix: Right dock button height fits all 10 dock buttons (incl. Quick Mute + Collapse)
    // across compact (340-420px) and desktop/4K (720-1440px) heights and DPI scales [1.0..2.0].
    {
        const float tall_h = qiv::shell::compute_right_dock_button_height(720.0f, 1.0f);
        REQUIRE(tall_h >= 33.9f);
        REQUIRE(tall_h <= 34.1f);
        const float short_h = qiv::shell::compute_right_dock_button_height(340.0f, 1.0f);
        REQUIRE(short_h < 34.0f);
        REQUIRE(short_h >= 18.0f);
        REQUIRE(short_h * 10.0f + 76.0f <= 340.1f);

        for (float sc : {1.0f, 1.25f, 1.5f, 2.0f}) {
            for (float h : {420.0f, 540.0f, 720.0f, 1080.0f, 1440.0f}) {
                const float bh = qiv::shell::compute_right_dock_button_height(h, sc);
                REQUIRE(bh >= 18.0f * sc - 0.01f);
                REQUIRE(bh <= 34.0f * sc + 0.01f);
                if (h >= 260.0f * sc) {
                    REQUIRE(bh * 10.0f + 76.0f * sc <= h + 0.5f);
                }
            }
        }
    }

    // Phase 6D universal responsiveness: modal bounds, compact settings tabs, keymap toolbar wrap, and fullscreen chrome hide.
    {
        // Narrow portrait (480x850) clamps GMS & Settings modals safely inside viewport with padding.
        const auto gms_narrow = qiv::shell::compute_modal_bounds(480.0f, 850.0f, 580.0f, 430.0f, 1.0f);
        REQUIRE(gms_narrow.first <= 480.0f - 24.0f);
        REQUIRE(gms_narrow.second <= 850.0f - 40.0f);
        REQUIRE(gms_narrow.first >= 280.0f);

        // 4K at 200% DPI scales up cleanly without overflowing work area.
        const auto cfg_4k = qiv::shell::compute_modal_bounds(3840.0f, 2100.0f, 820.0f, 560.0f, 2.0f);
        REQUIRE(cfg_4k.first == 1640.0f);
        REQUIRE(cfg_4k.second == 1120.0f);

        // Compact settings tab bar activates on narrow portrait windows (< 580*sc) and stays sidebar on wide windows.
        REQUIRE(qiv::shell::should_use_compact_settings_tabs(480.0f, 1.0f));
        REQUIRE(qiv::shell::should_use_compact_settings_tabs(536.0f, 1.0f));
        REQUIRE_FALSE(qiv::shell::should_use_compact_settings_tabs(820.0f, 1.0f));
        REQUIRE(qiv::shell::should_use_compact_settings_tabs(960.0f, 2.0f));

        // Keymap toolbar wraps cleanly on portrait (536px) and compact (760px) widths, stays single-row on wide.
        REQUIRE(qiv::shell::should_wrap_keymap_toolbar(536.0f, 1.0f));
        REQUIRE(qiv::shell::should_wrap_keymap_toolbar(720.0f, 1.0f));
        REQUIRE_FALSE(qiv::shell::should_wrap_keymap_toolbar(960.0f, 1.0f));

        // Borderless Fullscreen hides top bar & right dock so guest viewport spans 100% of client area.
        qiv::shell::HudState fs_state{};
        fs_state.fullscreen = true;
        REQUIRE(overlay.effective_top_bar_height(fs_state) == 0u);
        REQUIRE(overlay.effective_right_dock_width(fs_state) == 0u);
        const auto fs_vp = qiv::shell::compute_guest_viewport(
            1920u, 1080u,
            overlay.effective_top_bar_height(fs_state),
            overlay.effective_right_dock_width(fs_state));
        REQUIRE(fs_vp.x == 0u);
        REQUIRE(fs_vp.y == 0u);
        REQUIRE(fs_vp.width == 1920u);
        REQUIRE(fs_vp.height == 1080u);
    }

    // Deferred Minor #3: Keymap guest dimensions prefer live frame, then configured instance dims, then 1920x1080.
    {
        const auto live_dims = qiv::shell::resolve_keymap_guest_dimensions(1280u, 720u, 720u, 1280u);
        REQUIRE(live_dims.first == 1280u);
        REQUIRE(live_dims.second == 720u);

        const auto pre_frame_portrait = qiv::shell::resolve_keymap_guest_dimensions(0u, 0u, 720u, 1280u);
        REQUIRE(pre_frame_portrait.first == 720u);
        REQUIRE(pre_frame_portrait.second == 1280u);

        const auto fallback_dims = qiv::shell::resolve_keymap_guest_dimensions(0u, 0u, 0u, 0u);
        REQUIRE(fallback_dims.first == 1920u);
        REQUIRE(fallback_dims.second == 1080u);
    }
}

TEST_CASE("BootWorker advances stages thread-safely, delivers results once, and aborts cleanly on cancel", "[shell][boot]") {
    using namespace qiv::app;

    struct LeakSentinel {
        std::shared_ptr<std::atomic<int>> alive;
        int value = 0;
        LeakSentinel(std::shared_ptr<std::atomic<int>> counter, int v)
            : alive(std::move(counter)), value(v) {
            alive->fetch_add(1, std::memory_order_acq_rel);
        }
        LeakSentinel(const LeakSentinel&) = delete;
        LeakSentinel& operator=(const LeakSentinel&) = delete;
        LeakSentinel(LeakSentinel&& other) noexcept
            : alive(std::move(other.alive)), value(other.value) {}
        LeakSentinel& operator=(LeakSentinel&& other) noexcept {
            if (this != &other) {
                if (alive) {
                    alive->fetch_sub(1, std::memory_order_acq_rel);
                }
                alive = std::move(other.alive);
                value = other.value;
            }
            return *this;
        }
        ~LeakSentinel() {
            if (alive) {
                alive->fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    };

    // 1. Happy path: runs off-thread, updates stages, delivers result once.
    {
        auto alive = std::make_shared<std::atomic<int>>(0);
        const auto main_tid = std::this_thread::get_id();
        std::atomic<bool> ran_off_thread{false};

        BootWorker<LeakSentinel> worker;
        REQUIRE(worker.start(
            [&](BootProgressSink& sink, const std::atomic<bool>& cancel)
                -> std::expected<LeakSentinel, std::string> {
                ran_off_thread.store(std::this_thread::get_id() != main_tid, std::memory_order_release);
                sink.update(BootStage::PreparingInstance, 0.2f, "Preparing Android 16 instance...");
                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }
                sink.update(BootStage::InitializingGraphics, 0.5f, "Initializing Vulkan / ANGLE graphics...");
                sink.update(BootStage::StartingHypervisor, 0.8f, "Starting WHPX hypervisor...");
                return LeakSentinel(alive, 42);
            },
            BootStage::BootingAndroid));

        worker.join();
        REQUIRE(ran_off_thread.load(std::memory_order_acquire));
        const auto snap = worker.snapshot();
        REQUIRE(snap.stage == BootStage::BootingAndroid);
        REQUIRE(snap.progress >= 0.8f);
        REQUIRE(snap.error_text.empty());

        auto res = worker.take_result();
        REQUIRE(res.has_value());
        REQUIRE(res->value == 42);
        REQUIRE(alive->load(std::memory_order_acquire) == 1);
        // Second call MUST return nullopt.
        REQUIRE_FALSE(worker.take_result().has_value());
        res.reset();
        REQUIRE(alive->load(std::memory_order_acquire) == 0);
    }

    // 2. Failure path: std::unexpected transitions snapshot to BootStage::Failed with error_text.
    {
        BootWorker<int> worker;
        REQUIRE(worker.start(
            [](BootProgressSink& sink, const std::atomic<bool>&) -> std::expected<int, std::string> {
                sink.update(BootStage::StartingHypervisor, 0.7f, "Starting WHPX hypervisor...");
                return std::unexpected(std::string("WHPX disabled"));
            }));
        worker.join();
        const auto snap = worker.snapshot();
        REQUIRE(snap.stage == BootStage::Failed);
        REQUIRE(snap.error_text == "WHPX disabled");
        REQUIRE_FALSE(worker.take_result().has_value());
    }

    // 3. Review Focus #2: Mid-boot cancellation stops within <500 ms with zero leaked resources.
    {
        auto alive = std::make_shared<std::atomic<int>>(0);
        std::atomic<bool> entered_stage{false};
        BootWorker<LeakSentinel> worker;
        REQUIRE(worker.start(
            [&](BootProgressSink& sink, const std::atomic<bool>& cancel)
                -> std::expected<LeakSentinel, std::string> {
                LeakSentinel local_res(alive, 99);
                sink.update(BootStage::InitializingGraphics, 0.4f, "Initializing graphics...");
                entered_stage.store(true, std::memory_order_release);
                for (int i = 0; i < 200; ++i) {
                    if (cancel.load(std::memory_order_acquire)) {
                        return std::unexpected("Cancelled");
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                return local_res;
            }));

        const auto wait_dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!entered_stage.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < wait_dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(entered_stage.load(std::memory_order_acquire));

        const auto t0 = std::chrono::steady_clock::now();
        worker.cancel();
        worker.join();
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        REQUIRE(elapsed_ms < 500);
        REQUIRE(worker.snapshot().stage == BootStage::Cancelled);
        REQUIRE_FALSE(worker.take_result().has_value());
        REQUIRE(alive->load(std::memory_order_acquire) == 0);
    }
}

TEST_CASE("Phase 6E Fluent display/performance presets and non-forced model suggestions preserve user choices", "[shell][fluent][settings]") {
    // 1. Categorized display presets cover all 17 Tablet/Phone/UltraWide modes (up to 4K UHD)
    //    with standard Play Store DPI buckets {320, 420, 480, 640} and 16:9 + 20:9 phone ratios.
    const auto disp = qiv::shell::display_presets();
    REQUIRE(disp.size() == 17u);
    size_t tablet_n = 0u;
    size_t phone_n = 0u;
    size_t uw_n = 0u;
    auto has_disp = [&](uint32_t w, uint32_t h, uint32_t dpi) {
        for (const auto& p : disp) {
            if (p.width == w && p.height == h && p.dpi == dpi) {
                return true;
            }
        }
        return false;
    };
    for (const auto& p : disp) {
        REQUIRE(p.width >= 540u);
        REQUIRE(p.height >= 540u);
        REQUIRE((p.dpi == 320u || p.dpi == 420u || p.dpi == 480u || p.dpi == 640u));
        if (p.category == qiv::shell::DisplayCategory::Tablet) {
            ++tablet_n;
            REQUIRE(p.width > p.height);
        } else if (p.category == qiv::shell::DisplayCategory::Phone) {
            ++phone_n;
            REQUIRE(p.height > p.width);
        } else if (p.category == qiv::shell::DisplayCategory::UltraWide) {
            ++uw_n;
            REQUIRE(p.width > p.height);
        }
    }
    REQUIRE(tablet_n == 5u);
    REQUIRE(phone_n == 8u);
    REQUIRE(uw_n == 4u);
    REQUIRE(has_disp(3840u, 2160u, 480u));
    REQUIRE(has_disp(2160u, 3840u, 640u));
    REQUIRE(has_disp(1440u, 2560u, 480u));
    REQUIRE(has_disp(900u, 1600u, 320u));
    REQUIRE(has_disp(720u, 1280u, 320u));
    REQUIRE(has_disp(720u, 1600u, 320u));
    REQUIRE(has_disp(1080u, 2400u, 420u));
    REQUIRE(has_disp(1440u, 3200u, 480u));
    REQUIRE(has_disp(1080u, 1920u, 420u));

    // 2. Performance presets cover Phase 6F RAM {1,2,4,6,8,12} GB and ROM {64,128,256} GB.
    const auto perf = qiv::shell::performance_presets();
    REQUIRE(perf.size() == 6u);
    auto has_perf = [&](uint32_t ram_mb, uint32_t storage_gb) {
        for (const auto& p : perf) {
            if (p.ram_mb == ram_mb && p.storage_gb == storage_gb) {
                return true;
            }
        }
        return false;
    };
    REQUIRE(has_perf(1024u, 64u));
    REQUIRE(has_perf(2048u, 64u));
    REQUIRE(has_perf(4096u, 64u));
    REQUIRE(has_perf(6144u, 128u));
    REQUIRE(has_perf(8192u, 128u));
    REQUIRE(has_perf(12288u, 256u));

    // 3. Selecting a Device Model preset updates ONLY brand/manufacturer/model/device_code/display_name
    //    and NEVER forces RAM, Storage, CPU, or GPU changes.
    qiv::shell::HudSettingsDraft draft{};
    draft.vcpus = 4u;
    draft.ram_mb = 3072u;
    draft.storage_gb = 32u;
    draft.min_storage_gb = 32u;
    draft.gpu_preset_id = "adreno_710";
    draft.gpu_vendor = "Qualcomm";
    draft.gpu_renderer = "Adreno (TM) 710";

    qiv::shell::apply_device_model_preset_to_draft(draft, "samsung_s26_ultra");
    REQUIRE(draft.model_preset_id == "samsung_s26_ultra");
    REQUIRE(draft.device_brand == "samsung");
    REQUIRE(draft.device_manufacturer == "samsung");
    REQUIRE(draft.device_model == "SM-S948B");
    REQUIRE(draft.device_code == "m3q");
    // User's RAM, Storage, CPU, and GPU MUST remain completely untouched!
    REQUIRE(draft.vcpus == 4u);
    REQUIRE(draft.ram_mb == 3072u);
    REQUIRE(draft.storage_gb == 32u);
    REQUIRE(draft.gpu_preset_id == "adreno_710");
    REQUIRE(draft.gpu_vendor == "Qualcomm");
    REQUIRE(draft.gpu_renderer == "Adreno (TM) 710");

    // 4. Explicit opt-in recommendation helper applies tier respecting grow-only storage floor.
    const auto* s26 = qiv::app::find_device_model_preset("samsung_s26_ultra");
    REQUIRE(s26 != nullptr);
    REQUIRE(s26->recommended_tier_count >= 1u);
    draft.min_storage_gb = 128u;
    draft.storage_gb = 128u;
    qiv::shell::apply_recommended_tier_to_draft(draft, s26->recommended_tiers[0]);
    REQUIRE(draft.ram_mb == s26->recommended_tiers[0].ram_mb);
    REQUIRE(draft.storage_gb >= 128u); // Grow-only floor never shrunk!

    // 5. Explicit GPU preset apply updates GPU fields cleanly.
    qiv::shell::apply_gpu_preset_to_draft(draft, s26->default_gpu_preset_id);
    REQUIRE(draft.gpu_preset_id == "adreno_840");
    REQUIRE(draft.gpu_vendor == "Qualcomm");
    REQUIRE(draft.gpu_renderer == "Adreno (TM) 840");

    // 6. Random IMEI generator produces valid 15-digit Luhn IMEIs.
    const std::string rand_imei = qiv::shell::generate_random_luhn_imei();
    REQUIRE(rand_imei.size() == 15u);
    REQUIRE(qiv::app::is_valid_luhn_imei(rand_imei));
}

TEST_CASE("Phase 7A Task 7: Vulkan-default renderer labels, instance.json keys, and F2 Vulkan 1.3 telemetry HUD", "[shell][fluent][settings]") {
    // 1. HudGraphicsSummary tracks live Vulkan submissions & active sessions with clean zero defaults.
    qiv::shell::HudGraphicsSummary gfx{};
    REQUIRE_FALSE(gfx.active);
    REQUIRE_FALSE(gfx.vulkan_active);
    REQUIRE_FALSE(gfx.vk_pipeline_cache_loaded);
    REQUIRE(gfx.vk_submissions == 0ULL);
    REQUIRE(gfx.vk_active_sessions == 0u);

    // 2. Updated Graphics Rendering Mode labels keep exact UTF-8 em-dash and map 1:1 to instance.json values.
    const auto opts = qiv::shell::gfx_backend_options();
    REQUIRE(opts.size() == 4u);

    // Verify UTF-8 em-dash (U+2014 = \xE2\x80\x94) is encoded intact and distinct from ASCII hyphen.
    // Decision D2 (Phase 7B.6B): Auto promotes Vulkan 1.3 + GLES 3.2 on verified GPUs with ANGLE D3D11 fallback.
    const std::string_view auto_label(opts[0].label);
    REQUIRE(auto_label == "Auto \xE2\x80\x94 Vulkan 1.3 + GLES 3.2 (Recommended)");
    REQUIRE(auto_label != "Auto - Vulkan 1.3 + GLES 3.2 (Recommended)");
    REQUIRE(auto_label.find("\xE2\x80\x94") != std::string_view::npos);
    REQUIRE(std::string_view(opts[0].value) == "auto");

    // Verify ASCII options and persisted values.
    auto is_pure_ascii = [](std::string_view sv) {
        for (unsigned char ch : sv) {
            if (ch >= 0x80u) {
                return false;
            }
        }
        return true;
    };
    REQUIRE(std::string_view(opts[1].label) == "Vulkan 1.3 + GLES 3.2");
    REQUIRE(std::string_view(opts[1].value) == "vulkan");
    REQUIRE(std::string_view(opts[2].label) == "DirectX 11 (ANGLE ES 3.0)");
    REQUIRE(std::string_view(opts[2].value) == "angle");
    REQUIRE(std::string_view(opts[3].label) == "Software (WARP)");
    REQUIRE(std::string_view(opts[3].value) == "software");
    for (size_t i = 0u; i < opts.size(); ++i) {
        REQUIRE(is_pure_ascii(opts[i].value));
        if (i > 0u) {
            REQUIRE(is_pure_ascii(opts[i].label));
        }
    }

    REQUIRE(qiv::shell::gfx_backend_option_index("auto") == 0);
    REQUIRE(qiv::shell::gfx_backend_option_index("") == 0);
    REQUIRE(qiv::shell::gfx_backend_option_index("unknown") == 0);
    REQUIRE(qiv::shell::gfx_backend_option_index("vulkan") == 1);
    REQUIRE(qiv::shell::gfx_backend_option_index("angle") == 2);
    REQUIRE(qiv::shell::gfx_backend_option_index("software") == 3);

    REQUIRE(std::string_view(qiv::shell::gfx_backend_value_for_index(0)) == "auto");
    REQUIRE(std::string_view(qiv::shell::gfx_backend_value_for_index(1)) == "vulkan");
    REQUIRE(std::string_view(qiv::shell::gfx_backend_value_for_index(2)) == "angle");
    REQUIRE(std::string_view(qiv::shell::gfx_backend_value_for_index(3)) == "software");
    REQUIRE(std::string_view(qiv::shell::gfx_backend_value_for_index(-1)) == "auto");
    REQUIRE(std::string_view(qiv::shell::gfx_backend_value_for_index(99)) == "auto");

    // 3. Round-trip all 4 combo values through InstanceManager (instance.json) cleanly.
    {
        TempDir tmp("qiv_gfx_backend_roundtrip");
        const auto dummy_userdata = tmp.path / "template_userdata.img";
        {
            std::ofstream ofs(dummy_userdata, std::ios::binary | std::ios::trunc);
            REQUIRE(ofs.is_open());
            ofs << "QIV_DUMMY_USERDATA";
        }
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto inst_res = mgr.ensure_default_instance(dummy_userdata);
        REQUIRE(inst_res.has_value());
        REQUIRE(inst_res->gfx_backend == "auto");
        for (int idx = 0; idx < static_cast<int>(opts.size()); ++idx) {
            auto loaded = mgr.load_instance(inst_res->id);
            REQUIRE(loaded.has_value());
            loaded->gfx_backend = qiv::shell::gfx_backend_value_for_index(idx);
            REQUIRE(mgr.save_instance(*loaded).has_value());

            auto reloaded = mgr.load_instance(inst_res->id);
            REQUIRE(reloaded.has_value());
            REQUIRE(reloaded->gfx_backend == opts[static_cast<size_t>(idx)].value);
            REQUIRE(qiv::shell::gfx_backend_option_index(reloaded->gfx_backend) == idx);
        }
    }

    // 4. F2 Telemetry HUD Vulkan 1.3 formatting (Cold/Warm) & clean non-Vulkan output.
    gfx.active = true;
    gfx.vulkan_active = false;
    gfx.renderer_name = "ANGLE D3D11";
    gfx.shader_cache_hits = 12ULL;
    gfx.shader_cache_bytes = 2ULL * 1024ULL * 1024ULL;
    gfx.vk_submissions = 99ULL;
    gfx.vk_active_sessions = 4u;
    gfx.vk_pipeline_cache_loaded = true;

    const std::string non_vk_line = qiv::shell::format_hud_vulkan_telemetry_line(gfx);
    const std::string non_vk_shader = qiv::shell::format_hud_shader_cache_line(gfx);
    REQUIRE(non_vk_line.empty());
    REQUIRE(non_vk_line.find("Vulkan 1.3 Active") == std::string::npos);
    REQUIRE(non_vk_shader.find("Vulkan 1.3 Active") == std::string::npos);
    REQUIRE(non_vk_shader.find("VkPipelineCache: Inactive") != std::string::npos);

    gfx.vulkan_active = true;
    gfx.renderer_name = "Native Vulkan 1.3 (Test GPU)";
    gfx.vk_submissions = 7ULL;
    gfx.vk_active_sessions = 1u;
    gfx.vk_pipeline_cache_loaded = false;
    REQUIRE(qiv::shell::format_hud_vulkan_telemetry_line(gfx) ==
            "Vulkan 1.3 Active | Submits: 7 | Sessions: 1 | VkCache: Cold");
    REQUIRE(qiv::shell::format_hud_shader_cache_line(gfx) ==
            "Shader Cache: 12 hits (2.00 MiB)");

    gfx.vk_submissions = 1234ULL;
    gfx.vk_active_sessions = 3u;
    gfx.vk_pipeline_cache_loaded = true;
    REQUIRE(qiv::shell::format_hud_vulkan_telemetry_line(gfx) ==
            "Vulkan 1.3 Active | Submits: 1234 | Sessions: 3 | VkCache: Warm");

    // 5. Headless WARP ImGuiOverlay render smoke test for Settings combo & F2 telemetry HUD.
    {
        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Task7 Overlay Smoke";
        wcfg.width = 960u;
        wcfg.height = 640u;
        wcfg.visible = false;
        auto win = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win.has_value());
        auto sc = qiv::shell::D3D11SwapChain::create(
            win->hwnd(), 960u, 640u, false, false, /*force_warp=*/true);
        REQUIRE(sc.has_value());

        qiv::shell::ImGuiOverlay overlay;
        REQUIRE(overlay.init(win->hwnd(), sc->device(), sc->context()));

        qiv::shell::HudState st{};
        st.settings_mode = true;
        st.settings_draft.instance_id = "default";
        st.settings_draft.display_name = "QivPlayer";
        st.settings_draft.gfx_backend = "auto";
        st.adapter = sc->adapter_info();
        const float clear_rgba[4] = {0.1f, 0.1f, 0.1f, 1.0f};
        sc->begin_frame(clear_rgba);
        overlay.render(st);

        st.settings_mode = false;
        st.visible = true;
        st.gfx = gfx;
        sc->begin_frame(clear_rgba);
        overlay.render(st);

        st.gfx.vulkan_active = false;
        st.gfx.renderer_name = "ANGLE D3D11";
        sc->begin_frame(clear_rgba);
        overlay.render(st);

        overlay.shutdown();
    }
}

TEST_CASE("Phase 7B.6B D2: Auto promotes Vulkan 1.3 on verified GPUs with ANGLE D3D11 fallback", "[shell][telemetry][s04]") {
    using qiv::gfx::GfxBackendChoice;
    using qiv::gfx::parse_gfx_backend_choice;
    using qiv::gfx::resolve_gfx_backend;
    using qiv::gfx::resolve_gfx_backend_for_hardware;

    // Decision D2 (Phase 7B.6B): default "auto" selects Vulkan on verified interop-ready GPUs,
    // and falls back cleanly to ANGLE on prefer_angle_auto (Intel UHD / legacy / low-RAM) or failed interop.
    const qiv::app::InstanceConfig default_cfg{};
    const qiv::app::RendererCliSelection default_cli{};
    const auto parsed_default = parse_gfx_backend_choice(default_cfg.gfx_backend);
    REQUIRE(parsed_default.has_value());
    const GfxBackendChoice resolved_default =
        qiv::app::resolve_renderer_selection(
            default_cli, default_cfg.gfx_backend, /*prefer_angle_auto=*/false, /*vulkan_interop_ok=*/true);
    REQUIRE(resolved_default == GfxBackendChoice::Vulkan);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Auto, /*vulkan_interop_ok=*/true) == GfxBackendChoice::Vulkan);
    REQUIRE(resolve_gfx_backend(GfxBackendChoice::Auto, /*vulkan_interop_ok=*/false) == GfxBackendChoice::Angle);
    REQUIRE(qiv::app::resolve_renderer_selection(
                default_cli, default_cfg.gfx_backend, /*prefer_angle_auto=*/true, /*vulkan_interop_ok=*/true) ==
            GfxBackendChoice::Angle);

    // Explicit CLI or persisted instance choices still override hardware preference and fall back when interop fails.
    REQUIRE(parse_gfx_backend_choice("vulkan") == GfxBackendChoice::Vulkan);
    const qiv::app::RendererCliSelection cli_vk{GfxBackendChoice::Vulkan, true};
    const qiv::app::RendererCliSelection cli_angle{GfxBackendChoice::Angle, true};
    REQUIRE(qiv::app::resolve_renderer_selection(cli_vk, "auto", false, true) == GfxBackendChoice::Vulkan);
    REQUIRE(qiv::app::resolve_renderer_selection(cli_vk, "auto", true, true) == GfxBackendChoice::Vulkan);
    REQUIRE(qiv::app::resolve_renderer_selection(cli_vk, "auto", false, false) == GfxBackendChoice::Angle);
    REQUIRE(qiv::app::resolve_renderer_selection(default_cli, "vulkan", false, true) == GfxBackendChoice::Vulkan);
    REQUIRE(qiv::app::resolve_renderer_selection(default_cli, "vulkan", false, false) == GfxBackendChoice::Angle);
    REQUIRE(qiv::app::resolve_renderer_selection(cli_angle, "vulkan", false, true) == GfxBackendChoice::Angle);

    // append_gfx_sku_cmdline follows the active renderer and honest guest Vulkan API:
    // vk13 on verified default Vulkan, angle when Vulkan is off/fallback.
    std::string cmdline = "console=ttyS0";
    qiv::app::append_gfx_sku_cmdline(
        cmdline, resolved_default == GfxBackendChoice::Vulkan, qiv::gfx::kVkApiVersion1_3);
    REQUIRE(cmdline.find("androidboot.product.vendor.sku=vk13") != std::string::npos);

    const GfxBackendChoice resolved_angle =
        resolve_gfx_backend_for_hardware(GfxBackendChoice::Angle, false, true);
    qiv::app::append_gfx_sku_cmdline(cmdline, resolved_angle == GfxBackendChoice::Vulkan, 0u);
    REQUIRE(cmdline.find("androidboot.product.vendor.sku=angle") != std::string::npos);
    REQUIRE(cmdline.find("androidboot.product.vendor.sku=vk13") == std::string::npos);
}

TEST_CASE("Phase 7B.4 display runtime: Idle-AFK FPS pacing, monitor-safe window restore, and live rotate ADB args",
          "[shell][fluent][display_runtime]") {
    using qiv::app::WindowRect;
    using qiv::app::build_live_rotate_adb_commands;
    using qiv::app::compute_display_pacing;
    using qiv::app::validate_restored_window_rect;

    // Review Focus #5: Idle-AFK FPS pacing & instant wake + benchmark immunity.
    const auto idle_hit = compute_display_pacing(120u, true, 15u, 65'000ULL, false, false);
    REQUIRE(idle_hit.effective_fps == 15u);
    REQUIRE(idle_hit.idle_throttled);
    REQUIRE(idle_hit.frame_interval_us == 66'666ULL);

    const auto instant_wake = compute_display_pacing(120u, true, 15u, 0ULL, false, false);
    REQUIRE(instant_wake.effective_fps == 120u);
    REQUIRE_FALSE(instant_wake.idle_throttled);
    REQUIRE(instant_wake.frame_interval_us == 8'333ULL);

    const auto before_threshold = compute_display_pacing(120u, true, 15u, 59'999ULL, false, false);
    REQUIRE(before_threshold.effective_fps == 120u);
    REQUIRE_FALSE(before_threshold.idle_throttled);

    // Benchmark mode is NEVER throttled regardless of idle time or minimized state.
    const auto bench_idle = compute_display_pacing(120u, true, 15u, 120'000ULL, true, true);
    REQUIRE(bench_idle.effective_fps == 120u);
    REQUIRE_FALSE(bench_idle.idle_throttled);

    // Minimized non-benchmark window throttles immediately when idle reduction is enabled.
    const auto min_idle = compute_display_pacing(120u, true, 10u, 100ULL, false, true);
    REQUIRE(min_idle.effective_fps == 10u);
    REQUIRE(min_idle.idle_throttled);

    // Disabled idle reduction stays at max_fps (including 30 FPS cap).
    const auto cap30 = compute_display_pacing(30u, false, 15u, 120'000ULL, false, false);
    REQUIRE(cap30.effective_fps == 30u);
    REQUIRE_FALSE(cap30.idle_throttled);
    REQUIRE(cap30.frame_interval_us == 33'333ULL);

    // Monitor-safe window rect validation.
    const RECT work{0, 0, 1920, 1040};
    const auto valid = validate_restored_window_rect(WindowRect{120, 80, 1280u, 720u}, work);
    REQUIRE(valid.has_value());
    REQUIRE(valid->x == 120);
    REQUIRE(valid->y == 80);
    REQUIRE(valid->client_w == 1280u);
    REQUIRE(valid->client_h == 720u);

    // Disconnected monitor / completely off-screen -> rejected (std::nullopt).
    REQUIRE_FALSE(validate_restored_window_rect(WindowRect{-4000, 100, 1280u, 720u}, work).has_value());
    REQUIRE_FALSE(validate_restored_window_rect(WindowRect{5000, 100, 1280u, 720u}, work).has_value());
    REQUIRE_FALSE(validate_restored_window_rect(WindowRect{100, 100, 0u, 720u}, work).has_value());
    REQUIRE_FALSE(validate_restored_window_rect(WindowRect{INT32_MIN, INT32_MIN, 1280u, 720u}, work).has_value());

    // Partially clipped right/bottom edge -> clamped back inside work area.
    const auto clipped = validate_restored_window_rect(WindowRect{1500, 600, 1280u, 720u}, work);
    REQUIRE(clipped.has_value());
    REQUIRE(clipped->x >= work.left);
    REQUIRE(clipped->y >= work.top);
    REQUIRE(clipped->x + static_cast<int32_t>(clipped->client_w) <= work.right);
    REQUIRE(clipped->y + static_cast<int32_t>(clipped->client_h) <= work.bottom);

    // Live rotate ADB command vectors: re-asserts peak/min_refresh_rate before
    // set-user-preferred-display-mode <w> <h> 0 0 false + wm density + upright lock.
    const auto cmds = build_live_rotate_adb_commands(1080u, 1920u, 120u, 420u);
    REQUIRE(cmds.size() == 7u);
    REQUIRE(cmds[0] == std::vector<std::wstring>{
        L"shell", L"settings", L"put", L"system", L"peak_refresh_rate", L"120"});
    REQUIRE(cmds[1] == std::vector<std::wstring>{
        L"shell", L"settings", L"put", L"system", L"min_refresh_rate", L"120"});
    REQUIRE(cmds[2] == std::vector<std::wstring>{
        L"shell", L"cmd", L"display", L"set-user-preferred-display-mode", L"1080", L"1920", L"0", L"0", L"false"});
    REQUIRE(cmds[3] == std::vector<std::wstring>{
        L"shell", L"wm", L"density", L"420"});
    REQUIRE(cmds[4] == std::vector<std::wstring>{
        L"shell", L"cmd", L"window", L"fixed-to-user-rotation", L"enabled"});
    REQUIRE(cmds[5] == std::vector<std::wstring>{
        L"shell", L"cmd", L"window", L"user-rotation", L"lock", L"0"});
    REQUIRE(cmds[6] == std::vector<std::wstring>{
        L"shell", L"cmd", L"window", L"set-ignore-orientation-request", L"true"});

    // Deferred Minors #4 & #7 static regression checks on host/app/main.cpp:
    // accurate boot-splash rotation toast wording + utility IPC Settings draft sync.
    {
        const std::filesystem::path p = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/main.cpp";
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.is_open());
        const std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        REQUIRE(src.find("applies once Android finishes booting") == std::string::npos);
        REQUIRE(src.find("Saved rotation — applies on next restart.") != std::string::npos);
        REQUIRE(src.find("hud.settings_draft.refresh_hz = fresh->refresh_hz;") != std::string::npos);
        REQUIRE(src.find("hud.settings_draft.auto_dpi = fresh->auto_dpi;") != std::string::npos);
        REQUIRE(src.find("hud.settings_draft.vsync = fresh->vsync;") != std::string::npos);
    }

    // Review Fix #1: Host present limiter must pace >= 60 FPS on high-Hz monitors and whenever VSync is OFF,
    // never double-sleep when VSync matches the target refresh rate, and never pace benchmark_mode.
    const auto pace60 = compute_display_pacing(60u, false, 15u, 0ULL, false, false);
    const auto pace90 = compute_display_pacing(90u, false, 15u, 0ULL, false, false);
    const auto pace120 = compute_display_pacing(120u, false, 15u, 0ULL, false, false);
    const auto pace144 = compute_display_pacing(144u, false, 15u, 0ULL, false, false);
    constexpr uint64_t kPeriod60Ns = 16'666'666ULL;
    constexpr uint64_t kPeriod144Ns = 6'944'444ULL;
    constexpr uint64_t kPeriod240Ns = 4'166'666ULL;
    REQUIRE(qiv::app::should_pace_host_present(pace60, true, kPeriod144Ns, false));
    REQUIRE(qiv::app::should_pace_host_present(pace90, true, kPeriod144Ns, false));
    REQUIRE(qiv::app::should_pace_host_present(pace120, true, kPeriod240Ns, false));
    REQUIRE(qiv::app::should_pace_host_present(pace60, false, kPeriod60Ns, false));
    REQUIRE(qiv::app::should_pace_host_present(pace120, false, kPeriod144Ns, false));
    REQUIRE(qiv::app::should_pace_host_present(pace144, false, kPeriod144Ns, false));
    REQUIRE_FALSE(qiv::app::should_pace_host_present(pace60, true, kPeriod60Ns, false));
    REQUIRE_FALSE(qiv::app::should_pace_host_present(pace144, true, kPeriod144Ns, false));
    REQUIRE_FALSE(qiv::app::should_pace_host_present(pace60, false, kPeriod144Ns, true));
    REQUIRE(qiv::app::should_pace_host_present(idle_hit, true, kPeriod60Ns, false));

    // Review Fix #1: Live refresh-rate ADB commands push peak/min_refresh_rate + preferred mode.
    const auto hz_cmds_120 = qiv::app::build_live_refresh_adb_commands(1920u, 1080u, 120u);
    REQUIRE(hz_cmds_120.size() == 3u);
    REQUIRE(hz_cmds_120[0] == std::vector<std::wstring>{
        L"shell", L"settings", L"put", L"system", L"peak_refresh_rate", L"120"});
    REQUIRE(hz_cmds_120[1] == std::vector<std::wstring>{
        L"shell", L"settings", L"put", L"system", L"min_refresh_rate", L"120"});
    REQUIRE(hz_cmds_120[2] == std::vector<std::wstring>{
        L"shell", L"cmd", L"display", L"set-user-preferred-display-mode", L"1920", L"1080", L"0", L"0", L"false"});
    // 30 FPS host cap maps guest HWC3 refresh cleanly to 60 Hz (lowest supported panel mode).
    const auto hz_cmds_30 = qiv::app::build_live_refresh_adb_commands(1920u, 1080u, 30u);
    REQUIRE(hz_cmds_30[0].back() == L"60");
    REQUIRE(hz_cmds_30[1].back() == L"60");

    // 15 / 165 / 240 FPS support (skipping 360/480) + dynamic (Monitor Max) dropdown label.
    const auto cap15 = compute_display_pacing(15u, false, 15u, 0ULL, false, false);
    REQUIRE(cap15.effective_fps == 15u);
    REQUIRE(cap15.frame_interval_us == 66'666ULL);
    const auto cap165 = compute_display_pacing(165u, false, 15u, 0ULL, false, false);
    REQUIRE(cap165.effective_fps == 165u);
    REQUIRE(cap165.frame_interval_us == 6'060ULL);
    const auto cap240 = compute_display_pacing(240u, false, 15u, 0ULL, false, false);
    REQUIRE(cap240.effective_fps == 240u);
    REQUIRE(cap240.frame_interval_us == 4'166ULL);
    REQUIRE(compute_display_pacing(360u, false, 15u, 0ULL, false, false).effective_fps == 60u);
    REQUIRE(qiv::app::build_live_refresh_adb_commands(2560u, 1440u, 165u)[0].back() == L"165");
    REQUIRE(qiv::app::build_live_refresh_adb_commands(3840u, 2160u, 240u)[0].back() == L"240");
    REQUIRE(qiv::app::build_live_refresh_adb_commands(1920u, 1080u, 15u)[0].back() == L"60");
    REQUIRE(qiv::app::format_max_fps_option_label(144u, 144u) == "144 (Monitor Max)");
    REQUIRE(qiv::app::format_max_fps_option_label(165u, 165u) == "165 (Monitor Max)");
    REQUIRE(qiv::app::format_max_fps_option_label(240u, 165u) == "240");
    REQUIRE(qiv::app::format_max_fps_option_label(60u, 0u) == "60");

    // Review Fix #4: Non-client frame insets prevent bottom/right edge clipping behind taskbar.
    const auto inset_clipped = validate_restored_window_rect(WindowRect{1500, 600, 1280u, 720u}, work, 16u, 39u);
    REQUIRE(inset_clipped.has_value());
    REQUIRE(inset_clipped->x + static_cast<int32_t>(inset_clipped->client_w) + 16 <= work.right);
    REQUIRE(inset_clipped->y + static_cast<int32_t>(inset_clipped->client_h) + 39 <= work.bottom);
    REQUIRE(inset_clipped->y == 281); // 1040 - (720 + 39)
    const auto oversized = validate_restored_window_rect(WindowRect{0, 0, 2560u, 1440u}, work, 16u, 39u);
    REQUIRE(oversized.has_value());
    REQUIRE(oversized->client_w == 1904u);
    REQUIRE(oversized->client_h == 1001u);
}

TEST_CASE("Phase 7B.4 Win32Window: initialized custom cursor AND mask & maximized window geometry guards",
          "[shell][fluent][win32_fixes]") {
    // Review Fix #2: WORD-aligned 1 bpp monochrome AND mask (1=transparent, 0=opaque).
    constexpr uint32_t kSz = 24u;
    std::vector<uint32_t> pixels(kSz * kSz, 0x00000000u);
    pixels[0] = 0xFFFFFFFFu;           // (0,0) opaque -> mask bit 7 of byte 0 == 0
    pixels[1] = 0xFF2563EBu;           // (1,0) opaque -> mask bit 6 of byte 0 == 0
    pixels[kSz * 5u + 9u] = 0x80FFFFFFu; // (9,5) semi-opaque -> byte 1, bit 6 == 0

    const auto mask = qiv::shell::build_custom_cursor_and_mask(pixels, kSz, kSz);
    REQUIRE(mask.size() == 96u); // ((24 + 15) / 16) * 2 = 4 bytes/row * 24 rows
    REQUIRE(mask[0] == 0x3Fu);   // bits 7,6 cleared (0), bits 5..0 transparent (1)
    REQUIRE(mask[1] == 0xFFu);
    REQUIRE(mask[2] == 0xFFu);
    REQUIRE(mask[3] == 0xFFu);   // WORD padding byte stays transparent (1)
    REQUIRE(mask[5u * 4u + 1u] == static_cast<uint8_t>(~(1u << 6u)));

    // Static check: win32_window.cpp must never create an uninitialized mask with nullptr lpBits.
    {
        const std::filesystem::path p = std::filesystem::path(QIV_SOURCE_DIR) / "host/shell/win32_window.cpp";
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.is_open());
        const std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        REQUIRE(src.find("CreateBitmap(kSz, kSz, 1, 1, nullptr)") == std::string::npos);
        REQUIRE(src.find("build_custom_cursor_and_mask") != std::string::npos);
    }

    // Review Fix #4: Maximized window must NOT persist maximized coords or shrink while WS_MAXIMIZE is set.
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Maximized Guard Test";
    wcfg.width = 640u;
    wcfg.height = 480u;
    wcfg.visible = false;
    auto win = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win.has_value());
    REQUIRE_FALSE(win->is_maximized());
    REQUIRE(win->query_window_geometry().has_value());

    // Set WS_MAXIMIZE directly without calling ShowWindow (keeps headless test invisible on desktop).
    const LONG orig_style = GetWindowLongW(win->hwnd(), GWL_STYLE);
    SetWindowLongW(win->hwnd(), GWL_STYLE, orig_style | WS_MAXIMIZE);
    REQUIRE(win->is_maximized());
    REQUIRE_FALSE(win->query_window_geometry().has_value());

    RECT before_rc{};
    REQUIRE(GetWindowRect(win->hwnd(), &before_rc) != FALSE);
    win->set_window_position_and_client_size(50, 50, 900u, 700u, true);
    RECT after_rc{};
    REQUIRE(GetWindowRect(win->hwnd(), &after_rc) != FALSE);
    REQUIRE(win->is_maximized());
    REQUIRE(before_rc.left == after_rc.left);
    REQUIRE(before_rc.top == after_rc.top);
    REQUIRE(before_rc.right == after_rc.right);
    REQUIRE(before_rc.bottom == after_rc.bottom);
}

TEST_CASE("Phase 7B.7 CLI LocationPicker mode and HudSettingsDraft camera_media_path / gnss_use_ip_center",
          "[shell][fluent][phase7b7]") {
    using namespace qiv::app;
    using namespace qiv::shell;

    LaunchModeInputs in{};
    in.explicit_location_picker = true;
    in.has_instance = true;
    REQUIRE(resolve_launch_mode(in) == LaunchMode::LocationPicker);

    HudInstanceCard card{};
    card.id = "inst1";
    card.camera_source = "image_file";
    card.camera_media_path = "C:\\Temp\\qr_code.png";
    card.gnss_use_ip_center = true;

    HudSettingsDraft draft{};
    populate_draft_from_card(draft, card);
    REQUIRE(draft.camera_source == "image_file");
    REQUIRE(draft.camera_media_path == "C:\\Temp\\qr_code.png");
    REQUIRE(draft.gnss_use_ip_center);

    HudUiAction act{};
    act.kind = HudUiActionKind::OpenLocationPicker;
    REQUIRE(act.kind == HudUiActionKind::OpenLocationPicker);
    act.kind = HudUiActionKind::BrowseCameraImageFile;
    REQUIRE(act.kind == HudUiActionKind::BrowseCameraImageFile);
    act.kind = HudUiActionKind::BrowseCameraVideoFile;
    REQUIRE(act.kind == HudUiActionKind::BrowseCameraVideoFile);
}

TEST_CASE("Phase 7B.7 Developer options draft & AppTabBridge disabled-ADB guard",
          "[shell][fluent][adb][phase7b7]") {
    using namespace qiv::shell;

    HudInstanceCard card{};
    card.id = "dev1";
    card.adb_port = 5561u;
    card.adb_enabled = false;

    HudSettingsDraft draft{};
    populate_draft_from_card(draft, card);
    REQUIRE(draft.adb_port == 5561u);
    REQUIRE_FALSE(draft.adb_enabled);

    card.adb_enabled = true;
    populate_draft_from_card(draft, card);
    REQUIRE(draft.adb_enabled);

    // Review Focus #5: AppTabBridge remains dormant when ADB port is 0 (adb_enabled == false).
    qiv::app::AppTabBridge tab_bridge;
    tab_bridge.start(0u);
    REQUIRE(tab_bridge.revision() == 0ULL);
    REQUIRE(tab_bridge.snapshot_tabs().empty());
    tab_bridge.stop();

    // Minor #8: Developer options ADB address formatter guards adb_port == 0 against showing 127.0.0.1:0.
    CHECK(format_local_adb_endpoint(5555u) == "127.0.0.1:5555");
    CHECK(format_local_adb_endpoint(0u).empty());
}

TEST_CASE("Root UI labels distinguish selected vs running vs stale observations and cover every errorCode",
          "[fluent_shell][phase7b8]") {
    using qiv::app::RootErrorCode;
    using qiv::app::RootManagerState;
    using qiv::app::RootMode;
    using qiv::app::RootPhase;
    using qiv::app::RootProgressStage;
    using qiv::app::RootRunningMode;
    using qiv::app::RootRuntimeState;
    using namespace qiv::shell;

    // 5-step progress stage labels + ReturningToStock + RemovingWorkspace + Idle.
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::CheckingCompatibility)) ==
          "Checking compatibility");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::VerifyingDownload)) ==
          "Verifying download");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::PreparingWorkspace)) ==
          "Preparing workspace");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::StartingAndroid)) ==
          "Starting Android");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::CheckingRuntime)) ==
          "Checking runtime");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::ReturningToStock)) ==
          "Returning to stock");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::RemovingWorkspace)) ==
          "Removing workspace");
    CHECK(std::string_view(root_progress_stage_label(RootProgressStage::Idle)) == "Idle");

    // Distinct Stock / Developer / Stopped / Status unknown labels.
    CHECK(std::string_view(root_running_mode_label(RootRunningMode::Stock)) == "Stock");
    CHECK(std::string_view(root_running_mode_label(RootRunningMode::Developer)) == "Developer");
    CHECK(std::string_view(root_running_mode_label(RootRunningMode::Stopped)) == "Stopped");
    CHECK(std::string_view(root_running_mode_label(RootRunningMode::Unknown)) == "Status unknown");
    CHECK(std::string_view(root_selected_mode_label(RootMode::Stock)) == "Stock");
    CHECK(std::string_view(root_selected_mode_label(RootMode::Developer)) == "Developer");
    CHECK(std::string_view(root_phase_label(RootPhase::Off)) == "Off");
    CHECK(std::string_view(root_phase_label(RootPhase::Active)) == "Active");
    CHECK(std::string_view(root_phase_label(RootPhase::Degraded)) == "Degraded");
    CHECK(std::string_view(root_phase_label(RootPhase::RecoveryRequired)) == "Recovery required");

    // Stale observations must NEVER claim active readiness.
    CHECK(std::string_view(root_runtime_evidence_label(RootRuntimeState::Responding, false)) ==
          "Responding");
    CHECK(std::string_view(root_runtime_evidence_label(RootRuntimeState::Unknown, false)) ==
          "Status unknown");
    const std::string_view stale_rt =
        root_runtime_evidence_label(RootRuntimeState::Responding, true);
    CHECK((stale_rt == "Stale \xE2\x80\x94 rechecking" || stale_rt == "Status unknown"));
    CHECK(stale_rt != "Responding");

    CHECK(std::string_view(root_manager_evidence_label(RootManagerState::Verified, false)) ==
          "Verified");
    CHECK(std::string_view(root_manager_evidence_label(RootManagerState::Unknown, false)) ==
          "Status unknown");
    const std::string_view stale_mgr =
        root_manager_evidence_label(RootManagerState::Verified, true);
    CHECK((stale_mgr == "Stale \xE2\x80\x94 rechecking" || stale_mgr == "Status unknown"));
    CHECK(stale_mgr != "Verified");

    // Non-empty sanitized guidance text for all 7 non-None RootErrorCode values.
    const std::array<RootErrorCode, 7> kAllErrors = {
        RootErrorCode::RuntimeUnavailable,
        RootErrorCode::ManagerUnavailable,
        RootErrorCode::Incompatible,
        RootErrorCode::AmbiguousPair,
        RootErrorCode::Busy,
        RootErrorCode::Timeout,
        RootErrorCode::StockMissing,
    };
    for (const auto code : kAllErrors) {
        const std::string_view msg = root_error_guidance_text(code);
        REQUIRE_FALSE(msg.empty());
        CHECK(msg.find("C:\\") == std::string_view::npos);
        CHECK(msg.find("J:\\") == std::string_view::npos);
        CHECK(msg.find("%LOCALAPPDATA%") == std::string_view::npos);
    }
    CHECK(std::string_view(root_error_guidance_text(RootErrorCode::None)).empty());

    // Gating helpers.
    HudRootUiState s{};
    s.supported_launch = true;
    s.tuple_supported = true;
    s.in_progress = false;
    CHECK(can_trigger_enable_root(s));

    s.supported_launch = false;
    CHECK_FALSE(can_trigger_enable_root(s));
    s.supported_launch = true;
    s.tuple_supported = false;
    CHECK_FALSE(can_trigger_enable_root(s));
    s.tuple_supported = true;
    s.in_progress = true;
    CHECK_FALSE(can_trigger_enable_root(s));
    s.in_progress = false;
    s.error_code = RootErrorCode::StockMissing;
    CHECK_FALSE(can_trigger_enable_root(s));
    s.error_code = RootErrorCode::None;

    CHECK_FALSE(can_trigger_boot_stock_offline(s));
    s.has_developer_workspace = true;
    CHECK(can_trigger_boot_stock_offline(s));
    s.has_developer_workspace = false;
    s.phase = RootPhase::RecoveryRequired;
    CHECK(can_trigger_boot_stock_offline(s));
    s.phase = RootPhase::Degraded;
    CHECK(can_trigger_boot_stock_offline(s));
    s.phase = RootPhase::Off;
    s.selected_mode = RootMode::Developer;
    CHECK(can_trigger_boot_stock_offline(s));

    s = HudRootUiState{};
    s.can_remove_workspace = true;
    s.has_developer_workspace = true;
    s.in_progress = false;
    s.running_mode = RootRunningMode::Stopped;
    CHECK(can_trigger_remove_dev_workspace(s));

    s.running_mode = RootRunningMode::Developer;
    CHECK_FALSE(can_trigger_remove_dev_workspace(s));
    s.running_mode = RootRunningMode::Stopped;
    s.in_progress = true;
    CHECK_FALSE(can_trigger_remove_dev_workspace(s));
    s.in_progress = false;
    s.has_developer_workspace = false;
    CHECK_FALSE(can_trigger_remove_dev_workspace(s));
    s.has_developer_workspace = true;
    s.can_remove_workspace = false;
    CHECK_FALSE(can_trigger_remove_dev_workspace(s));
}

TEST_CASE("Root confirmation summary binds to exact instance UUID, Magisk version, and disk budget without host paths",
          "[fluent_shell][phase7b8]") {
    using namespace qiv::shell;

    HudRootUiState s{};
    s.instance_display_name = "DevLab Phone";
    s.instance_uuid = "11111111-2222-4333-8444-555555555555";
    s.build_id = "qivplayer-aosp16-7b8-x86_64-magisk31.1-qivroot0.1.1";
    s.magisk_version = "31.1";
    s.qivroot_version = "0.1.1";
    s.required_disk_bytes = 3ULL * 1024ULL * 1024ULL * 1024ULL; // 3.00 GiB

    const std::string summary = format_root_confirmation_summary(s);
    CHECK(summary.find("DevLab Phone") != std::string::npos);
    CHECK(summary.find("11111111-2222-4333-8444-555555555555") != std::string::npos);
    CHECK(summary.find("qivplayer-aosp16-7b8-x86_64-magisk31.1-qivroot0.1.1") != std::string::npos);
    CHECK(summary.find("31.1") != std::string::npos);
    CHECK(summary.find("3.00 GiB") != std::string::npos);
    CHECK(summary.find("fresh developer workspace") != std::string::npos);
    CHECK(summary.find("Superuser") != std::string::npos);
    CHECK(summary.find("/data/adb/magisk") != std::string::npos);
    CHECK(summary.find("C:\\") == std::string::npos);
    CHECK(summary.find("J:\\") == std::string::npos);
    CHECK(summary.find("%LOCALAPPDATA%") == std::string::npos);

    // Ensure HudUiActionKind enum includes all 6 Root actions cleanly.
    HudUiAction act{};
    act.kind = HudUiActionKind::RequestEnableRoot;
    CHECK(act.kind == HudUiActionKind::RequestEnableRoot);
    act.kind = HudUiActionKind::CancelRootOperation;
    CHECK(act.kind == HudUiActionKind::CancelRootOperation);
    act.kind = HudUiActionKind::ReturnToStockAndRestart;
    CHECK(act.kind == HudUiActionKind::ReturnToStockAndRestart);
    act.kind = HudUiActionKind::BootStockNowOffline;
    CHECK(act.kind == HudUiActionKind::BootStockNowOffline);
    act.kind = HudUiActionKind::RemoveDeveloperWorkspace;
    CHECK(act.kind == HudUiActionKind::RemoveDeveloperWorkspace);
    act.kind = HudUiActionKind::ExportRootDiagnostic;
    CHECK(act.kind == HudUiActionKind::ExportRootDiagnostic);
}

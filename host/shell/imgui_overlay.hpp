// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "input/keymap_profile.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/fluent_theme.hpp"
#include "shell/keymap_editor.hpp"
#include "shell/telemetry.hpp"
#include "shell/thumbnail_cache.hpp"

#include <Windows.h>
#include <d3d11.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::shell {

struct HudInteropSummary {
    bool probed = false;
    bool ok = false;
    std::string device_name;
    uint32_t api_version = 0;
    std::string diagnostic;
};

struct HudGraphicsSummary {
    bool active = false;
    bool vulkan_active = false;
    std::string renderer_name;
    uint64_t guest_frames = 0;
    uint32_t active_contexts = 0;
    uint64_t cpu_readbacks = 0;
    uint64_t transcoded_textures = 0;
    uint64_t transcoded_vram_saved_bytes = 0;
    uint64_t shader_cache_hits = 0;
    uint64_t shader_cache_bytes = 0;
    bool vk_pipeline_cache_loaded = false;
    uint32_t frame_width = 0;
    uint32_t frame_height = 0;
    uint32_t configured_width = 0;
    uint32_t configured_height = 0;
};

struct HudMemorySummary {
    bool balloon_active = false;
    uint32_t total_slabs = 0;
    uint32_t committed_slabs = 0;
    uint32_t ballooned_slabs = 0;
    uint64_t guest_mem_total_kb = 0;
    uint64_t guest_mem_available_kb = 0;
    uint64_t guest_zram_used_kb = 0;
    bool slabs_pinned = false;
    bool auto_reclaim = false;
    bool request_reclaim_slabs = false;
};

struct HudInputSummary {
    bool active = false;
    bool aim_locked = false;
    uint32_t active_touches = 0;
    uint64_t events_pushed = 0;
    uint64_t events_dropped = 0;
};

enum class HudNavAction : uint8_t {
    None = 0,
    Back,
    Home,
    Recents,
    VolumeUp,
    VolumeDown,
    Power,
    ToggleAimLock,
    ToggleHud,
};

enum class HudUiActionKind : uint8_t {
    None = 0,
    InstallApk,
    TakeScreenshot,
    DiskCleanup,
    RestartDevice,
    RotateDevice,
    SaveSettings,
    SaveSettingsAndRestart,
    ToggleMute,
    ToggleFullscreen,
    ToggleAlwaysOnTop,
    CreateInstance,
    CloneInstance,
    RenameInstance,
    DeleteInstance,
    LaunchInstance,
    StopInstance,
    StartGmsInstall,
    CancelGmsInstall,
    BrowseLocalGmsZip,
    DisableGms,
    RefreshInstances,
    ApplyKeymapLive,
    SaveKeymapProfile,
    LoadKeymapProfile,
};

struct HudInstanceCard {
    std::string id;
    uint32_t index = 0;
    std::string display_name;
    std::string profile_name = "desktop";
    uint32_t vcpus = 4;
    uint32_t ram_mb = 2048;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t dpi = 280;
    bool auto_dpi = true;
    uint32_t refresh_hz = 60;
    uint16_t adb_port = 5555;
    std::string net_mode = "wifi";
    std::string gfx_backend = "auto";
    std::string wifi_ssid;
    std::string carrier_name = "T-Mobile";
    std::string carrier_mcc_mnc = "310260";
    std::string imei;
    std::string mac_address;
    std::filesystem::path thumbnail_path;
    bool audio_enabled = true;
    bool gms_enabled = false;
    bool gms_ever_booted = false;
    bool running = false;
    bool active_in_window = false;
    uint64_t disk_usage_bytes = 0;
};

struct HudSettingsDraft {
    std::string instance_id;
    std::string display_name;
    std::string profile_name = "desktop";
    uint32_t vcpus = 4;
    uint32_t ram_mb = 2048;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t dpi = 280;
    bool auto_dpi = true;
    uint32_t refresh_hz = 60;
    std::string gfx_backend = "auto";
    bool audio_enabled = true;
    std::string net_mode = "wifi";
    std::string wifi_ssid;
    std::string carrier_name = "T-Mobile";
    std::string carrier_mcc_mnc = "310260";
    std::string imei;
    bool gms_enabled = false;
    bool gms_ever_booted = false;
    bool dirty = false;
};

struct HudGmsUiState {
    std::string target_instance_id;
    bool overlay_present = false;
    bool enabled_for_instance = false;
    bool instance_gms_ever_booted = false;
    bool installing = false;
    bool disclaimer_accepted = false;
    bool use_local_zip = false;
    std::string local_zip_path;
    float progress = 0.0f;
    std::string stage_text;
    std::string error_text;
    bool restart_recommended = false;
};

struct HudBootSplashState {
    bool active = false;
    bool failed = false;
    bool request_close = false;
    float progress = 0.0f;
    std::string title = "QivPlayer";
    std::string stage_text;
    std::string error_text;
};

struct HudUiAction {
    HudUiActionKind kind = HudUiActionKind::None;
    std::string target_instance_id;
    std::vector<std::string> batch_instance_ids;
    std::string new_name;
    bool wipe_userdata = false;
    bool use_local_gms_zip = false;
    std::string local_gms_zip_path;
    HudSettingsDraft settings{};
    std::string keymap_profile_name;
    qiv::input::KeymapProfile keymap_profile{};
};

struct HudState {
    bool visible = false; // Telemetry HUD collapsed/hidden by default in consumer mode (F2 toggles).
    bool toolbar_visible = true;
    bool toolbar_collapsed = false;
    bool right_dock_collapsed = false;
    bool fullscreen = false;
    bool always_on_top = false;
    bool audio_muted = false;
    bool manager_mode = false; // Full-window Device Manager (--manager)
    bool has_vm_session = false; // True when this window owns a booting or active VM session
    bool show_instances_modal = false;
    bool show_settings_modal = false;
    bool show_gms_modal = false;
    bool show_gms_disable_confirm = false;
    bool request_open_keymap_editor = false;
    bool dark_theme = false; // Default Fluent Light matching modern Windows 11 style.
    uint32_t top_bar_height = kDefaultTopBarHeight;
    uint32_t right_dock_width = kDefaultRightDockWidth;
    HudNavAction pending_nav_action = HudNavAction::None;
    HudUiAction pending_ui_action{};
    std::string active_instance_id = "default";
    std::string active_instance_name = "QivPlayer";
    std::string active_net_mode = "wifi";
    std::string active_keymap_name = "Default FPS";
    std::vector<std::string> keymap_profiles;
    qiv::input::KeymapProfile active_keymap = qiv::input::default_fps_profile();
    std::string toast_message;
    double toast_expires_at_s = 0.0;
    double now_s = 0.0;
    std::vector<HudInstanceCard> instances;
    HudSettingsDraft settings_draft{};
    HudGmsUiState gms{};
    HudBootSplashState boot{};
    double fps = 0.0;
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    MemorySnapshot pre_d3d11_mem{};
    MemorySnapshot current_mem{};
    HardwareProfile hardware{};
    AdapterInfo adapter{};
    bool vsync = true;
    bool tearing_supported = false;
    HudInteropSummary interop{};
    HudGraphicsSummary gfx{};
    HudMemorySummary memory{};
    HudInputSummary input{};
    bool request_probe_interop = false;
};

// Sorts Device Manager cards deterministically: 0 = Index, 1 = Name (case-insensitive), 2 = Running first.
void sort_instance_cards(std::vector<HudInstanceCard>& cards, int sort_mode) noexcept;

class ImGuiOverlay {
public:
    ImGuiOverlay() = default;
    ~ImGuiOverlay();

    ImGuiOverlay(const ImGuiOverlay&) = delete;
    ImGuiOverlay& operator=(const ImGuiOverlay&) = delete;

    [[nodiscard]] bool init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context);
    void on_dpi_changed(uint32_t new_dpi) noexcept;
    [[nodiscard]] std::optional<LRESULT> wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    [[nodiscard]] bool wants_mouse() const noexcept;
    [[nodiscard]] bool wants_keyboard() const noexcept;
    [[nodiscard]] float dpi_scale() const noexcept { return dpi_scale_; }
    [[nodiscard]] uint32_t effective_top_bar_height(const HudState& state) const noexcept;
    [[nodiscard]] uint32_t effective_right_dock_width(const HudState& state) const noexcept;

    void open_keymap_editor(
        const qiv::input::KeymapProfile& profile,
        std::string_view profile_name,
        std::vector<std::string> available_profiles);
    void set_keymap_editor_profile(
        const qiv::input::KeymapProfile& profile,
        std::string_view profile_name);
    void set_keymap_available_profiles(std::vector<std::string> profiles);
    void close_keymap_editor() noexcept;
    [[nodiscard]] bool is_keymap_editor_open() const noexcept { return keymap_editor_.is_open(); }
    [[nodiscard]] bool on_keymap_key_capture(uint32_t win_vk) noexcept {
        return keymap_editor_.on_key_capture(win_vk);
    }

    void invalidate_thumbnail(std::string_view instance_id) noexcept {
        thumbnail_cache_.evict(instance_id);
    }

    void render(HudState& state);
    void shutdown() noexcept;

private:
    void render_top_control_bar(HudState& state);
    void render_right_quick_dock(HudState& state);
    void render_boot_splash(HudState& state);
    void render_telemetry_hud(HudState& state);
    void render_device_manager_content(HudState& state, bool standalone_window);
    void render_settings_modal(HudState& state);
    void render_gms_modal(HudState& state);
    void render_toast(const HudState& state);

    bool initialized_ = false;
    bool applied_dark_theme_ = false;
    float dpi_scale_ = 1.0f;
    ID3D11Device* device_ = nullptr;
    FluentFonts fonts_{};
    ThumbnailCache thumbnail_cache_;
    KeymapEditor keymap_editor_;
    int settings_tab_ = 0;
    int sort_mode_ = 0;
    int res_w_edit_ = 1920;
    int res_h_edit_ = 1080;
    std::string res_edit_instance_id_;
    char search_buf_[96]{};
    char new_instance_name_[64] = "Android Device";
    char rename_buf_[64]{};
    std::string rename_target_id_;
    bool open_rename_popup_ = false;
    std::string delete_target_id_;
    std::string delete_target_name_;
    bool open_delete_popup_ = false;
    bool batch_mode_ = false;
    std::vector<std::string> batch_selected_ids_;
};

} // namespace qiv::shell

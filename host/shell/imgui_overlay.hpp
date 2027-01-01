// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/device_presets.hpp"
#include "app/root_status_contract.hpp"
#include "input/keymap_profile.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/fluent_theme.hpp"
#include "shell/keymap_editor.hpp"
#include "shell/map_picker.hpp"
#include "shell/telemetry.hpp"
#include "shell/thumbnail_cache.hpp"

#include <Windows.h>
#include <d3d11.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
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
    uint64_t vk_submissions = 0ULL;
    uint32_t vk_active_sessions = 0u;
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
    SaveSettingsAndStart,
    CloseSettingsWindow,
    OpenManagerWindow,
    OpenSettingsWindow,
    ToggleTheme,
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
    ActivateAppTab,
    CloseAppTab,
    SetCameraSource,
    RefreshCameras,
    RefreshAudioDevices,
    SetGnssLocation,
    BrowseGpxFile,
    OpenLocationPicker,
    BrowseCameraImageFile,
    BrowseCameraVideoFile,
    RequestEnableRoot,
    CancelRootOperation,
    ReturnToStockAndRestart,
    BootStockNowOffline,
    RemoveDeveloperWorkspace,
    ExportRootDiagnostic,
};

struct HudCameraDevice {
    std::string id;
    std::string name;
};

struct HudAudioEndpoint {
    std::string id;
    std::string name;
    bool is_default = false;
};

struct HudAppTab {
    int32_t task_id = -1;
    std::string package_name;
    std::string title;
    bool active = false;
};

struct AppTabBarLayout {
    size_t visible_count = 0u;
    size_t overflow_count = 0u;
    float tab_width = 0.0f;
    float total_used_px = 0.0f;
    bool show_overflow_button = false;
};

[[nodiscard]] AppTabBarLayout compute_app_tab_bar_layout(
    float available_width_px,
    size_t total_app_tabs,
    float dpi_scale) noexcept;

struct HudInstanceCard {
    std::string id;
    uint32_t index = 0;
    std::string display_name;
    std::string profile_name = "desktop";
    uint32_t vcpus = 4;
    uint32_t ram_mb = 4096;
    uint32_t storage_gb = 64;
    uint32_t min_storage_gb = 2;
    uint64_t storage_allocated_bytes = 0;
    uint32_t shader_cache_max_mb = 256;
    bool prefer_discrete_gpu = true;
    bool smart_memory_opt = true;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t dpi = 320;
    bool auto_dpi = true;
    uint32_t refresh_hz = 60;
    uint32_t max_fps = 60;
    bool show_fps_overlay = false;
    bool idle_fps_reduction_enabled = false;
    uint32_t idle_fps_limit = 15;
    bool remember_window_geometry = true;
    bool custom_cursor = false;
    uint16_t adb_port = 5555;
    bool adb_enabled = true;
    std::string net_mode = "wifi";
    std::string gfx_backend = "auto";
    std::string wifi_ssid;
    std::string carrier_name = "T-Mobile";
    std::string carrier_mcc_mnc = "310260";
    std::string imei;
    std::string phone_number = "+15550100123";
    std::string model_preset_id = "qivplayer";
    std::string device_brand = "QivPlayer";
    std::string device_manufacturer = "QivPlayer";
    std::string device_model = "QivPlayer";
    std::string device_code = "qivplayer";
    std::string gpu_preset_id = "default";
    std::string gpu_vendor;
    std::string gpu_renderer;
    bool identity_overrides_enabled = false;
    std::string mac_address;
    std::filesystem::path thumbnail_path;
    bool audio_enabled = true;
    bool audio_auto_mute_minimized = false;
    bool audio_disabled = false;
    std::string audio_output_device_id = "default";
    std::string audio_input_device_id = "default";
    std::string camera_source = "auto_webcam";
    std::string camera_media_path;
    std::string gnss_mode = "fixed";
    std::string gnss_preset_id = "san_francisco";
    double gnss_latitude = 37.7749;
    double gnss_longitude = -122.4194;
    double gnss_altitude_m = 16.0;
    std::string gnss_gpx_path;
    double gnss_gpx_speed_mps = 10.0;
    bool gnss_gpx_loop = true;
    bool gnss_use_ip_center = false;
    bool vsync = true;
    bool show_right_dock = true;
    bool always_on_top = false;
    bool gms_enabled = false;
    bool gms_ever_booted = false;
    bool running = false;
    bool active_in_window = false;
    uint64_t disk_usage_bytes = 0;
};

// Any non-running instance (including "default") is deletable as long as at least one other remains.
[[nodiscard]] inline bool can_delete_instance_card(
    const HudInstanceCard& card,
    size_t total_instance_count) noexcept {
    return !card.running && total_instance_count > 1u;
}

struct HudSettingsDraft {
    std::string instance_id;
    std::string display_name;
    std::string profile_name = "desktop";
    uint32_t vcpus = 4;
    uint32_t ram_mb = 4096;
    uint32_t storage_gb = 64;
    uint32_t min_storage_gb = 2;
    uint64_t storage_allocated_bytes = 0;
    uint32_t shader_cache_max_mb = 256;
    bool prefer_discrete_gpu = true;
    bool smart_memory_opt = true;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t dpi = 320;
    bool auto_dpi = true;
    uint32_t refresh_hz = 60;
    uint32_t max_fps = 60;
    bool show_fps_overlay = false;
    bool idle_fps_reduction_enabled = false;
    uint32_t idle_fps_limit = 15;
    bool remember_window_geometry = true;
    bool custom_cursor = false;
    uint16_t adb_port = 5555;
    bool adb_enabled = true;
    std::string gfx_backend = "auto";
    bool audio_enabled = true;
    bool audio_auto_mute_minimized = false;
    bool audio_disabled = false;
    std::string audio_output_device_id = "default";
    std::string audio_input_device_id = "default";
    std::string camera_source = "auto_webcam";
    std::string camera_media_path;
    std::string gnss_mode = "fixed";
    std::string gnss_preset_id = "san_francisco";
    double gnss_latitude = 37.7749;
    double gnss_longitude = -122.4194;
    double gnss_altitude_m = 16.0;
    std::string gnss_gpx_path;
    double gnss_gpx_speed_mps = 10.0;
    bool gnss_gpx_loop = true;
    bool gnss_use_ip_center = false;
    bool vsync = true;
    bool show_right_dock = true;
    bool always_on_top = false;
    std::string net_mode = "wifi";
    std::string wifi_ssid;
    std::string carrier_name = "T-Mobile";
    std::string carrier_mcc_mnc = "310260";
    std::string imei;
    std::string phone_number = "+15550100123";
    std::string model_preset_id = "qivplayer";
    std::string device_brand = "QivPlayer";
    std::string device_manufacturer = "QivPlayer";
    std::string device_model = "QivPlayer";
    std::string device_code = "qivplayer";
    std::string gpu_preset_id = "default";
    std::string gpu_vendor;
    std::string gpu_renderer;
    bool identity_overrides_enabled = false;
    bool gms_enabled = false;
    bool gms_ever_booted = false;
    bool dirty = false;
};

enum class DisplayCategory : uint8_t {
    Tablet = 0,
    Phone,
    UltraWide,
};

struct DisplayPreset {
    DisplayCategory category = DisplayCategory::Tablet;
    const char* label = "";
    uint32_t width = 1920u;
    uint32_t height = 1080u;
    uint32_t dpi = 320u;
};

struct PerformancePreset {
    const char* label = "";
    const char* profile_name = "desktop";
    uint32_t vcpus = 4u;
    uint32_t ram_mb = 4096u;
    uint32_t storage_gb = 64u;
};

[[nodiscard]] std::span<const DisplayPreset> display_presets() noexcept;
[[nodiscard]] std::span<const PerformancePreset> performance_presets() noexcept;

struct GfxBackendOption {
    const char* value = "";
    const char* label = "";
};

// Returns Performance -> Graphics Rendering Mode combo options in display order.
[[nodiscard]] std::span<const GfxBackendOption> gfx_backend_options() noexcept;

// Maps a persisted instance.json gfx_backend value to its combo index (defaults to 0 / "auto").
[[nodiscard]] int gfx_backend_option_index(std::string_view value) noexcept;

// Maps a combo index back to its persisted instance.json gfx_backend value.
[[nodiscard]] const char* gfx_backend_value_for_index(int index) noexcept;

// Formats the F2 Telemetry HUD Vulkan 1.3 status line when Vulkan is active;
// returns an empty string when non-Vulkan (ANGLE / Software) is active.
[[nodiscard]] std::string format_hud_vulkan_telemetry_line(const HudGraphicsSummary& gfx);

// Formats the F2 Telemetry HUD shader cache summary line.
[[nodiscard]] std::string format_hud_shader_cache_line(const HudGraphicsSummary& gfx);

// Copies an instance card's persisted fields into an editable settings draft.
void populate_draft_from_card(HudSettingsDraft& draft, const HudInstanceCard& card);

// Applies ONLY brand/manufacturer/model/device_code from a verified preset.
// NEVER forces or mutates user-chosen vcpus, ram_mb, storage_gb, or GPU settings.
void apply_device_model_preset_to_draft(HudSettingsDraft& draft, std::string_view preset_id);

// Explicit user opt-in: applies a recommended RAM/Storage/CPU tier respecting grow-only
// min_storage_gb and optional dynamic host CPU/RAM ceilings.
void apply_recommended_tier_to_draft(
    HudSettingsDraft& draft,
    const qiv::app::RecommendedMemoryTier& tier,
    std::optional<HostResourceLimits> limits = std::nullopt);

// Applies a GPU model preset (or migrates/normalizes legacy IDs onto the Phase 6I catalog).
void apply_gpu_preset_to_draft(HudSettingsDraft& draft, std::string_view gpu_preset_id);

// Validates and applies a hand-entered Custom GPU vendor/renderer pair to the settings draft.
[[nodiscard]] bool apply_custom_gpu_to_draft(
    HudSettingsDraft& draft,
    std::string_view vendor,
    std::string_view renderer);

// Generates a valid 15-digit Luhn IMEI for the Model tab Randomize button.
[[nodiscard]] std::string generate_random_luhn_imei() noexcept;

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

struct HudRootUiState {
    bool supported_launch = true; // false for --headless / raw overrides
    bool tuple_supported = false;
    bool has_developer_workspace = false;
    bool can_remove_workspace = false; // true ONLY when target instance is stopped & has_developer_workspace
    bool in_progress = false;
    bool runtime_stale = false;
    bool manager_stale = false;
    bool retryable = false;
    qiv::app::RootRunningMode running_mode = qiv::app::RootRunningMode::Stopped;
    qiv::app::RootMode selected_mode = qiv::app::RootMode::Stock;
    std::optional<qiv::app::RootMode> requested_mode;
    qiv::app::RootPhase phase = qiv::app::RootPhase::Off;
    qiv::app::RootRuntimeState runtime_state = qiv::app::RootRuntimeState::Unknown;
    qiv::app::RootManagerState manager_state = qiv::app::RootManagerState::Unknown;
    qiv::app::RootErrorCode error_code = qiv::app::RootErrorCode::None;
    qiv::app::RootProgressStage progress_stage = qiv::app::RootProgressStage::Idle;
    uint64_t bytes_done = 0u;
    uint64_t bytes_total = 0u;
    uint64_t required_disk_bytes = 0u;
    uint64_t developer_workspace_bytes = 0u;
    std::string instance_display_name;
    std::string instance_uuid;
    std::string build_id;
    std::string magisk_version;
    std::string qivroot_version;
    std::string status_detail; // sanitized single-step operator hint, never paths/keys
};

[[nodiscard]] const char* root_running_mode_label(qiv::app::RootRunningMode m) noexcept;
[[nodiscard]] const char* root_selected_mode_label(qiv::app::RootMode m) noexcept;
[[nodiscard]] const char* root_phase_label(qiv::app::RootPhase p) noexcept;
[[nodiscard]] const char* root_runtime_evidence_label(
    qiv::app::RootRuntimeState state, bool stale) noexcept;
[[nodiscard]] const char* root_manager_evidence_label(
    qiv::app::RootManagerState state, bool stale) noexcept;
[[nodiscard]] const char* root_progress_stage_label(qiv::app::RootProgressStage s) noexcept;
[[nodiscard]] const char* root_error_guidance_text(qiv::app::RootErrorCode code) noexcept;
[[nodiscard]] std::string format_root_confirmation_summary(const HudRootUiState& s);
[[nodiscard]] bool can_trigger_enable_root(const HudRootUiState& s) noexcept;
[[nodiscard]] bool can_trigger_boot_stock_offline(const HudRootUiState& s) noexcept;
[[nodiscard]] bool can_trigger_remove_dev_workspace(const HudRootUiState& s) noexcept;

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
    int32_t target_task_id = -1;
    std::string target_package_name;
    std::string target_camera_source;
};

struct HudState {
    bool visible = false; // Telemetry HUD collapsed/hidden by default in consumer mode (F2 toggles).
    bool toolbar_visible = true;
    bool toolbar_collapsed = false;
    bool right_dock_collapsed = false;
    bool fullscreen = false;
    bool always_on_top = false;
    bool audio_muted = false;
    bool manager_mode = false; // Full-window Multi-Device Manager (--manager / default launch)
    bool settings_mode = false; // Full-window independent Device Settings (--settings --instance <id>)
    bool location_picker_mode = false; // Full-window Virtual Location picker (--location-picker --instance <id>)
    bool target_instance_running = false; // Live status of instance edited in settings_mode
    bool has_vm_session = false; // True when this window owns a booting or active VM session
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
    std::string active_camera_source = "auto_webcam";
    std::string active_camera_media_path;
    std::vector<HudCameraDevice> host_webcams;
    std::vector<HudAudioEndpoint> host_audio_outputs;
    std::vector<HudAudioEndpoint> host_audio_inputs;
    std::string active_keymap_name = "Default FPS";
    std::vector<std::string> keymap_profiles;
    qiv::input::KeymapProfile active_keymap = qiv::input::default_fps_profile();
    std::string toast_message;
    double toast_expires_at_s = 0.0;
    double now_s = 0.0;
    std::vector<HudInstanceCard> instances;
    std::vector<HudAppTab> app_tabs;
    HudSettingsDraft settings_draft{};
    HudGmsUiState gms{};
    HudRootUiState root_ui{};
    HudBootSplashState boot{};
    double fps = 0.0;
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    MemorySnapshot pre_d3d11_mem{};
    MemorySnapshot current_mem{};
    HardwareProfile hardware{};
    AdapterInfo adapter{};
    bool vsync = true;
    bool show_fps_overlay = false;
    bool idle_fps_throttled = false;
    uint32_t host_monitor_max_hz = 0u;
    bool tearing_supported = false;
    HudInteropSummary interop{};
    HudGraphicsSummary gfx{};
    HudMemorySummary memory{};
    HudInputSummary input{};
    bool request_probe_interop = false;
};

// Sorts Device Manager cards deterministically: 0 = Index, 1 = Name (case-insensitive), 2 = Running first.
void sort_instance_cards(std::vector<HudInstanceCard>& cards, int sort_mode) noexcept;

// Formats the loopback ADB endpoint ("127.0.0.1:<port>"), or empty when port == 0 (unassigned).
[[nodiscard]] std::string format_local_adb_endpoint(uint16_t adb_port);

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

    void render(
        HudState& state,
        MapPickerView* map_picker = nullptr,
        MapPickerUiActions* map_actions = nullptr);
    void shutdown() noexcept;

private:
    void render_top_control_bar(HudState& state);
    void render_right_quick_dock(HudState& state);
    void render_boot_splash(HudState& state);
    void render_fps_counter_pill(const HudState& state);
    void render_telemetry_hud(HudState& state);
    void render_device_manager_content(HudState& state, bool standalone_window);
    void render_settings_view(HudState& state);
    void render_gms_modal(HudState& state);
    void render_root_modals(HudState& state);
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
    bool open_custom_model_popup_ = false;
    char edit_brand_buf_[33]{};
    char edit_mfg_buf_[33]{};
    char edit_model_buf_[49]{};
    char edit_code_buf_[33]{};
    bool open_custom_gpu_popup_ = false;
    bool custom_gpu_error_ = false;
    char edit_gpu_vendor_buf_[33]{};
    char edit_gpu_renderer_buf_[49]{};
    std::string gnss_gpx_checked_path_;
    std::string gnss_gpx_status_;
    bool gnss_gpx_valid_ = false;
    bool open_root_confirm_popup_ = false;
    bool root_confirm_checked_ = false;
    std::string root_confirm_instance_uuid_;
    bool open_root_remove_popup_ = false;
    bool root_remove_checked_ = false;
    std::string root_remove_instance_uuid_;
    bool batch_mode_ = false;
    std::vector<std::string> batch_selected_ids_;
};

} // namespace qiv::shell

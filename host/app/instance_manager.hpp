// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/android_profile.hpp"
#include "shell/telemetry.hpp"

#include <Windows.h>

#include <array>
#include <climits>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::app {

enum class NetMode : uint8_t {
    Wifi = 0,
    Ethernet = 1,
};

struct InstanceConfig {
    std::string id = "default";
    std::string instance_uuid;
    std::string name = "QivPlayer (Default)";
    AndroidProfile profile = AndroidProfile::Desktop;
    uint32_t vcpu_count = 4u;
    uint32_t ram_mb = 4096u;
    uint32_t storage_gb = 32u;
    uint32_t width = 1920u;
    uint32_t height = 1080u;
    uint32_t dpi = 320u;
    bool auto_dpi = true;
    uint32_t refresh_hz = 60u;
    std::string device_name = "QivPlayer";
    std::string wifi_ssid = "TP-Link_5G_A4F2C1";
    std::string carrier_name = "T-Mobile";
    std::string mcc_mnc = "310260";
    std::string imei = "353918090000015";
    std::string phone_number = "+15550100123";
    std::array<uint8_t, 6> mac_addr{0x52u, 0x54u, 0x00u, 0x12u, 0x34u, 0x15u};
    uint16_t adb_port = 5555u;
    bool adb_enabled = true;
    NetMode net_mode = NetMode::Wifi;
    std::string gfx_backend = "auto";
    uint32_t shader_cache_max_mb = 256u;
    bool prefer_discrete_gpu = true;
    std::string model_preset_id = "qivplayer";
    std::string device_brand = "QivPlayer";
    std::string device_manufacturer = "QivPlayer";
    std::string device_model = "QivPlayer";
    std::string device_code = "qivplayer";
    std::string gpu_preset_id = "default";
    std::string gpu_vendor;
    std::string gpu_renderer;
    bool identity_overrides_enabled = false;
    bool smart_memory_reclaim = true;
    bool audio_muted = false;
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
    uint32_t max_fps = 60u;
    bool show_fps_overlay = false;
    bool idle_fps_reduction_enabled = false;
    uint32_t idle_fps_limit = 15u;
    bool remember_window_geometry = true;
    int32_t window_pos_x = INT32_MIN;
    int32_t window_pos_y = INT32_MIN;
    uint32_t window_client_w = 0u;
    uint32_t window_client_h = 0u;
    bool custom_cursor = false;
    bool show_right_dock = true;
    bool always_on_top = false;
    bool gms_enabled = false;
    bool gms_ever_booted = false;
};

// Sanitizes Phase 7B.4 display, FPS, Idle-AFK, and saved window geometry fields fail-closed.
void sanitize_display_config(InstanceConfig& cfg) noexcept;

// Validates and returns a cmdline-safe token: 1..max_len chars strictly in [A-Za-z0-9._-].
// Blocks whitespace, quotes, '=', ';', '`', newlines, and control chars (Review Focus #1).
[[nodiscard]] std::optional<std::string> sanitize_cmdline_token(
    std::string_view raw,
    size_t max_len = 32u) noexcept;

// Sanitizes a virtual camera source token to one of:
// "auto_webcam" (default), "virtual", "screen_region", "image_file", "video_file",
// or "webcam:<1..64 [A-Za-z0-9_-]>".
[[nodiscard]] std::string sanitize_camera_source(std::string_view raw);

// Sanitizes a UTF-8 virtual camera image/video path (<= 512 bytes, zero control chars; empty on invalid).
[[nodiscard]] std::string sanitize_camera_media_path(std::string_view raw);

// Validates that a virtual camera image or video file exists and fits within safety caps.
[[nodiscard]] std::expected<void, std::string> validate_camera_media_file(
    std::string_view source,
    std::string_view path);

// Sanitizes a Windows WASAPI endpoint ID (accepts printable ASCII up to 256 chars without quotes
// or control chars, otherwise falls back to "default").
[[nodiscard]] std::string sanitize_audio_endpoint_id(std::string_view raw);

// Sanitizes virtual GNSS location fields in-place so non-finite/out-of-range coordinates,
// unknown modes/presets, or hostile paths fail closed to safe neutral defaults.
void sanitize_gnss_config(InstanceConfig& cfg);

// Validates that a UTF-8 GPX path exists, fits within the 4 MiB safety cap, and parses
// at least one valid waypoint; returns the waypoint count on success.
[[nodiscard]] std::expected<size_t, std::string> validate_gnss_gpx_file(std::string_view gpx_path);

// Converts a human-friendly display name (e.g. "QivPlayer (Default)") into a guaranteed
// RFC 952/1123 DNS-safe Android hostname token strictly in [A-Za-z0-9-] (1..32 chars, fallback "QivPlayer").
[[nodiscard]] std::string sanitize_device_name_from_display(std::string_view display_name);

// Resolves a user-friendly Android device_name from an instance display name: preserves spaces
// when valid for boot cmdline encoding (<= kMaxBootIdentityShortLen), otherwise sanitizes cleanly.
[[nodiscard]] std::string resolve_device_name_from_display(std::string_view display_name);

// Validates 5- or 6-digit numeric MCC+MNC string (e.g. "310260", "23415").
[[nodiscard]] bool is_valid_mcc_mnc(std::string_view mcc_mnc) noexcept;

// Validates instance ID directory name: 1..48 chars strictly in [a-z0-9_-], no path traversal.
[[nodiscard]] bool is_valid_instance_id(std::string_view id) noexcept;

// Validates strict lowercase RFC 4122 UUIDv4 (8-4-4-4-12 with version '4' and variant [89ab]).
[[nodiscard]] bool is_valid_instance_uuid(std::string_view uuid) noexcept;

// Generates a random lowercase RFC 4122 UUIDv4 using BCryptGenRandom.
[[nodiscard]] std::string generate_instance_uuid();

// Returns true when Win32 GetFileAttributesW results imply a developer workspace directory
// or reparse point is present, failing closed on any error other than explicit non-existence.
[[nodiscard]] bool win32_attr_implies_workspace_present(
    DWORD attrs,
    DWORD last_error) noexcept;

// Generates realistic persisted home-router SSID (e.g. "Tenda_092f08c1f0ea", "TP-Link_5G_a4f2c1").
[[nodiscard]] std::string generate_realistic_router_ssid();

// Generates and validates Luhn-checked 15-digit synthetic IMEI.
[[nodiscard]] std::string generate_luhn_imei();
[[nodiscard]] bool is_valid_luhn_imei(std::string_view imei) noexcept;

// Generates a locally-administered unicast Ethernet/Wi-Fi MAC address ((mac[0] & 0x03) == 0x02).
[[nodiscard]] std::array<uint8_t, 6> generate_local_unicast_mac();
[[nodiscard]] std::string format_mac_address(const std::array<uint8_t, 6>& mac);
[[nodiscard]] std::optional<std::array<uint8_t, 6>> parse_mac_address(std::string_view text) noexcept;

[[nodiscard]] std::optional<NetMode> parse_net_mode(std::string_view mode) noexcept;
[[nodiscard]] const char* net_mode_to_string(NetMode mode) noexcept;

// Computes universal orientation-aware Android density (DPI) in [160..640] (step 20):
// - Portrait (h > w) and compact landscape (min < 900): phone ergonomics (sw ~ 480 dp, strictly < 600 dp).
// - Landscape >= 900p (w >= h && min >= 900): adaptive Launcher3QuickStep 6x5 grid (sw in [600..720] dp).
[[nodiscard]] uint32_t compute_recommended_dpi(uint32_t width, uint32_t height) noexcept;

// Applies Phase 6D.1 auto-detected hardware tier defaults (vCPUs, RAM, resolution, DPI, refresh, reclaim).
void apply_hardware_defaults(InstanceConfig& cfg, const qiv::shell::HardwareProfile& hw) noexcept;

// Sets the identity every new instance starts with (Phase 6I, D17):
// Samsung Galaxy S23 Ultra with Adreno (TM) 740.
void apply_default_identity(InstanceConfig& cfg);

// Resets the identity to the engineering baseline, which is what InstanceConfig{} holds: the
// launch plan then adds no identity arguments and the image reports its own names. For tests and
// direct boots only. The UI cannot reach it and load_instance() never returns it.
void apply_baseline_identity(InstanceConfig& cfg);

// Makes the identity safe to store and to boot (Phase 6I, D21). See normalize_device_identity()
// and normalize_gpu_identity() in device_presets.hpp. Touches the eight identity fields only.
void normalize_instance_identity(InstanceConfig& cfg);

struct StorageSizeInfo {
    uint64_t logical_bytes = 0ULL;
    uint64_t allocated_bytes = 0ULL;
    bool is_sparse = false;
};

// Computes decimal-GB sparse userdata logical byte capacity minus OS allowance (4 MiB aligned)
// so Android FileUtils.roundStorageSize() buckets total storage cleanly to 64/128/256 GB
// with realistic ~8-11 GB OS overhead instead of 50%.
[[nodiscard]] uint64_t compute_userdata_logical_bytes(uint32_t target_gb) noexcept;

// Inverse grow-only tier helper: returns the smallest storage_gb in [4..256] whose decimal
// logical byte size is >= logical_bytes (handles legacy binary 64/128 GiB images cleanly).
[[nodiscard]] uint32_t min_storage_tier_gb_for_logical_bytes(uint64_t logical_bytes) noexcept;

// Marks an instance userdata.ext4.img as an NTFS sparse file and grows its logical capacity
// to at least compute_userdata_logical_bytes(target_gb) (clamped [4..256]). Strictly grow-only.
[[nodiscard]] std::expected<StorageSizeInfo, std::string> ensure_userdata_sparse_size(
    const std::filesystem::path& img_path,
    uint32_t target_gb);

// Queries logical and NTFS-allocated (compressed/sparse) bytes of a userdata image without mutating it.
[[nodiscard]] std::optional<StorageSizeInfo> query_userdata_storage_stats(
    const std::filesystem::path& img_path) noexcept;

// Builds a validated launch plan from an InstanceConfig, protecting the staged template userdata.
[[nodiscard]] std::expected<AndroidLaunchPlan, std::string> build_android_launch_plan(
    const std::filesystem::path& android_dir,
    const std::filesystem::path& kernel_path,
    const InstanceConfig& cfg,
    const std::filesystem::path& userdata_override,
    const std::filesystem::path& gms_overlay_path = {});

// RAII exclusive Win32 lock on `<instance_dir>/instance.lock` preventing concurrent dual-launch.
class InstanceLock {
public:
    InstanceLock() = default;
    explicit InstanceLock(
        HANDLE handle,
        std::filesystem::path lock_path,
        std::string instance_id = {},
        std::string instance_uuid = {}) noexcept;
    ~InstanceLock();

    InstanceLock(InstanceLock&& other) noexcept;
    InstanceLock& operator=(InstanceLock&& other) noexcept;
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }
    [[nodiscard]] std::string_view instance_id() const noexcept { return instance_id_; }
    [[nodiscard]] std::string_view instance_uuid() const noexcept { return instance_uuid_; }
    [[nodiscard]] const std::filesystem::path& lock_path() const noexcept { return lock_path_; }
    void release() noexcept;

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::filesystem::path lock_path_;
    std::string instance_id_;
    std::string instance_uuid_;
};

// RAII Win32 named event allowing Device Manager (or another QivPlayer process) to request
// a clean, graceful WM_CLOSE shutdown of a running instance without ADB or TerminateProcess.
class InstanceStopSignal {
public:
    InstanceStopSignal() = default;
    explicit InstanceStopSignal(HANDLE handle) noexcept : handle_(handle) {}
    ~InstanceStopSignal();

    InstanceStopSignal(InstanceStopSignal&& other) noexcept;
    InstanceStopSignal& operator=(InstanceStopSignal&& other) noexcept;
    InstanceStopSignal(const InstanceStopSignal&) = delete;
    InstanceStopSignal& operator=(const InstanceStopSignal&) = delete;

    [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] bool is_signaled() const noexcept;
    void release() noexcept;

private:
    HANDLE handle_ = nullptr;
};

class InstanceManager {
public:
    explicit InstanceManager(std::filesystem::path instances_root);

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    [[nodiscard]] std::filesystem::path instance_dir(std::string_view id) const;
    [[nodiscard]] std::filesystem::path config_path(std::string_view id) const;
    [[nodiscard]] std::filesystem::path userdata_path(std::string_view id) const;
    [[nodiscard]] std::filesystem::path lock_path(std::string_view id) const;
    [[nodiscard]] std::filesystem::path thumbnail_path(std::string_view id) const;
    [[nodiscard]] std::filesystem::path developer_root() const;
    [[nodiscard]] std::filesystem::path developer_instance_dir(std::string_view instance_uuid) const;
    [[nodiscard]] bool has_developer_workspace(std::string_view instance_uuid) const noexcept;

    [[nodiscard]] std::expected<InstanceConfig, std::string> ensure_default_instance(
        const std::filesystem::path& template_userdata,
        AndroidProfile default_profile = AndroidProfile::Desktop,
        const qiv::shell::HardwareProfile* hardware_defaults = nullptr);

    [[nodiscard]] std::expected<InstanceConfig, std::string> create_instance(
        std::string_view display_name,
        const std::filesystem::path& template_userdata,
        AndroidProfile profile = AndroidProfile::Desktop,
        const qiv::shell::HardwareProfile* hardware_defaults = nullptr);

    [[nodiscard]] std::expected<InstanceConfig, std::string> clone_instance(
        std::string_view src_id,
        std::string_view new_display_name);

    [[nodiscard]] std::expected<InstanceConfig, std::string> rename_instance(
        std::string_view id,
        std::string_view new_display_name);

    [[nodiscard]] std::expected<void, std::string> delete_instance(std::string_view id);

    [[nodiscard]] std::expected<InstanceConfig, std::string> load_instance(std::string_view id) const;
    [[nodiscard]] std::expected<InstanceConfig, std::string> load_stock_instance_strict(
        std::string_view id) const;
    [[nodiscard]] std::expected<void, std::string> save_instance(const InstanceConfig& cfg) const;
    [[nodiscard]] std::vector<InstanceConfig> list_instances() const;
    [[nodiscard]] std::string resolve_preferred_instance_id() const;

    [[nodiscard]] std::expected<InstanceLock, std::string> acquire_lock(std::string_view id) const;
    [[nodiscard]] bool is_instance_running(std::string_view id) const;

    [[nodiscard]] std::wstring stop_event_name(std::string_view id) const;
    [[nodiscard]] std::expected<InstanceStopSignal, std::string> create_stop_signal(
        std::string_view id) const;
    [[nodiscard]] bool signal_instance_stop(std::string_view id) const noexcept;

    [[nodiscard]] std::expected<InstanceConfig, std::string> rotate_instance_display(
        std::string_view id);

    // Review Focus #5: Refuses silent GMS detach when gms_ever_booted==true unless wipe_userdata==true.
    [[nodiscard]] std::expected<InstanceConfig, std::string> disable_gms_safe(
        std::string_view id,
        bool wipe_userdata,
        const std::filesystem::path& template_userdata);

private:
    [[nodiscard]] std::expected<uint16_t, std::string> allocate_next_adb_port() const;
    [[nodiscard]] std::expected<std::string, std::string> make_unique_id(
        std::string_view display_name) const;

    std::filesystem::path root_;
};

} // namespace qiv::app

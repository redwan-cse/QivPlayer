// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/map_tile_math.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qiv::shell {

// Pure headless-testable pan/zoom/pin interaction state for the Virtual Location map picker.
struct MapPickerState {
    double center_lat = 37.7749;
    double center_lon = -122.4194;
    int zoom = 12;
    double pin_lat = 37.7749;
    double pin_lon = -122.4194;
    double pin_altitude_m = 16.0;
    std::string preset_id = "san_francisco";
    std::string status_text;

    bool dragging = false;
    double drag_total_px = 0.0;
    double drag_last_x = 0.0;
    double drag_last_y = 0.0;

    static constexpr double kClickDragThresholdPx = 5.0;

    void set_center(double lat_deg, double lon_deg) noexcept;
    void set_pin(
        double lat_deg,
        double lon_deg,
        double alt_m = 16.0,
        std::string_view preset = "custom");
    void pan_by_pixels(double dx_px, double dy_px) noexcept;
    void zoom_at_viewport_point(
        int delta_zoom,
        double cursor_x,
        double cursor_y,
        double vp_w,
        double vp_h) noexcept;

    [[nodiscard]] qiv::gnss::GnssWaypoint viewport_point_to_lat_lon(
        double cursor_x,
        double cursor_y,
        double vp_w,
        double vp_h) const noexcept;

    [[nodiscard]] std::pair<double, double> lat_lon_to_viewport_point(
        double lat_deg,
        double lon_deg,
        double vp_w,
        double vp_h) const noexcept;

    void begin_pointer(double x, double y) noexcept;
    void move_pointer(double x, double y) noexcept;
    // Returns true if gesture was a click (total movement <= 5 px) and dropped the pin.
    [[nodiscard]] bool end_pointer(double x, double y, double vp_w, double vp_h) noexcept;
};

struct MapPickerUiActions {
    std::vector<qiv::app::MapTileKey> tiles_to_request;
    std::optional<std::string> search_query;
    bool request_ip_geo = false;
    bool apply_live = false;
    bool close_window = false;
    bool auto_ip_center_changed = false;
    bool auto_ip_center_value = false;
};

// Neutralizes ImGui "##" label/ID delimiters in untrusted UTF-8 display names (e.g. Nominatim).
[[nodiscard]] std::string sanitize_imgui_display_label(std::string_view raw);

class MapPickerView {
public:
    static constexpr size_t kMaxTileTextures = 64u;
    static constexpr size_t kMaxFailedTiles = 256u;
    static constexpr uint32_t kMaxTileDimension = 512u;

    MapPickerView() = default;
    ~MapPickerView();

    MapPickerView(const MapPickerView&) = delete;
    MapPickerView& operator=(const MapPickerView&) = delete;

    void init(ID3D11Device* device) noexcept;
    void shutdown() noexcept;
    void flush_deferred() noexcept;

    void ingest_tile_png(const qiv::app::MapTileKey& key, std::span<const uint8_t> png_bytes);
    void note_tile_failed(
        const qiv::app::MapTileKey& key,
        std::chrono::milliseconds cooldown = std::chrono::seconds(15));
    [[nodiscard]] bool should_request_tile(
        const qiv::app::MapTileKey& key,
        std::chrono::steady_clock::time_point now) const noexcept;
    void set_search_results(std::vector<qiv::app::GeoSearchResult> results, std::string status);
    void set_ip_geo_result(const std::expected<qiv::app::IpGeoResult, std::string>& result);
    void set_offline_hint(bool offline) noexcept { offline_hint_ = offline; }
    void set_auto_ip_center(bool enabled) noexcept { auto_ip_center_ = enabled; }
    void set_instance_label(std::string label) { instance_label_ = std::move(label); }

    [[nodiscard]] MapPickerState& state() noexcept { return state_; }
    [[nodiscard]] const MapPickerState& state() const noexcept { return state_; }

    [[nodiscard]] MapPickerUiActions render_fullscreen(float dpi_scale, bool dark_theme);

private:
    struct TileKeyHash {
        size_t operator()(const qiv::app::MapTileKey& k) const noexcept {
            const uint64_t v =
                (static_cast<uint64_t>(static_cast<uint32_t>(k.z)) << 48) ^
                (static_cast<uint64_t>(static_cast<uint32_t>(k.x)) << 24) ^
                static_cast<uint64_t>(static_cast<uint32_t>(k.y));
            return std::hash<uint64_t>{}(v);
        }
    };

    struct CachedTileTexture {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        uint64_t last_used = 0ULL;
    };

    ID3D11Device* device_ = nullptr;
    MapPickerState state_{};
    std::string instance_label_ = "QivPlayer";
    bool auto_ip_center_ = false;
    bool offline_hint_ = false;
    bool search_busy_ = false;
    bool ip_geo_busy_ = false;

    char search_buf_[160]{};
    std::vector<qiv::app::GeoSearchResult> search_results_;

    struct FailedTileEntry {
        std::chrono::steady_clock::time_point retry_after{};
        bool permanent = false;
    };

    uint64_t use_counter_ = 0ULL;
    std::unordered_map<qiv::app::MapTileKey, CachedTileTexture, TileKeyHash> tile_cache_;
    std::unordered_map<qiv::app::MapTileKey, uint64_t, TileKeyHash> requested_tiles_;
    std::unordered_map<qiv::app::MapTileKey, FailedTileEntry, TileKeyHash> failed_tiles_;
    std::vector<CachedTileTexture> deferred_releases_;
};

} // namespace qiv::shell

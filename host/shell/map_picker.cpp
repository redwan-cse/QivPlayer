// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/map_picker.hpp"

#include <imgui.h>
#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace qiv::shell {

namespace {

struct MapComGuard {
    bool should_uninit = false;
    MapComGuard() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        should_uninit = (hr == S_OK || hr == S_FALSE);
    }
    ~MapComGuard() {
        if (should_uninit) {
            CoUninitialize();
        }
    }
};

struct DecodedTileRgba {
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::vector<uint8_t> pixels;
};

std::optional<DecodedTileRgba> decode_tile_png_memory(std::span<const uint8_t> png_bytes) {
    if (png_bytes.empty() || png_bytes.size() > qiv::app::kMaxTilePngBytes) {
        return std::nullopt;
    }
    MapComGuard com_guard;
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        !factory) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || !stream) {
        return std::nullopt;
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(png_bytes.data()), static_cast<DWORD>(png_bytes.size())))) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        !decoder) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0u, &frame)) || !frame) {
        return std::nullopt;
    }

    UINT w = 0u;
    UINT h = 0u;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0u || h == 0u ||
        w > MapPickerView::kMaxTileDimension || h > MapPickerView::kMaxTileDimension) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) {
        return std::nullopt;
    }
    if (FAILED(conv->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return std::nullopt;
    }

    DecodedTileRgba out{};
    out.width = w;
    out.height = h;
    const UINT stride = w * 4u;
    out.pixels.resize(static_cast<size_t>(stride) * static_cast<size_t>(h));
    if (FAILED(conv->CopyPixels(
            nullptr, stride, static_cast<UINT>(out.pixels.size()), out.pixels.data()))) {
        return std::nullopt;
    }
    return out;
}

double graticule_step_deg(int zoom) noexcept {
    if (zoom <= 3) {
        return 30.0;
    }
    if (zoom <= 5) {
        return 10.0;
    }
    if (zoom <= 8) {
        return 2.0;
    }
    if (zoom <= 11) {
        return 0.5;
    }
    if (zoom <= 14) {
        return 0.05;
    }
    return 0.01;
}

} // namespace

void MapPickerState::set_center(double lat_deg, double lon_deg) noexcept {
    center_lat = qiv::app::clamp_mercator_lat(lat_deg);
    center_lon = qiv::app::normalize_longitude(lon_deg);
}

void MapPickerState::set_pin(
    double lat_deg,
    double lon_deg,
    double alt_m,
    std::string_view preset) {
    pin_lat = std::isfinite(lat_deg) ? std::clamp(lat_deg, -90.0, 90.0) : 37.7749;
    pin_lon = qiv::app::normalize_longitude(lon_deg);
    pin_altitude_m = std::isfinite(alt_m) ? std::clamp(alt_m, -500.0, 100000.0) : 16.0;
    preset_id = preset.empty() ? std::string("custom") : std::string(preset);
}

void MapPickerState::pan_by_pixels(double dx_px, double dy_px) noexcept {
    if (!std::isfinite(dx_px) || !std::isfinite(dy_px)) {
        return;
    }
    zoom = qiv::app::clamp_map_zoom(zoom);
    const auto center_px = qiv::app::lat_lon_to_world_px(center_lat, center_lon, zoom);
    const auto next_geo =
        qiv::app::world_px_to_lat_lon(center_px.x - dx_px, center_px.y - dy_px, zoom);
    center_lat = qiv::app::clamp_mercator_lat(next_geo.latitude_deg);
    center_lon = qiv::app::normalize_longitude(next_geo.longitude_deg);
}

qiv::gnss::GnssWaypoint MapPickerState::viewport_point_to_lat_lon(
    double cursor_x,
    double cursor_y,
    double vp_w,
    double vp_h) const noexcept {
    const int z = qiv::app::clamp_map_zoom(zoom);
    const auto center_px = qiv::app::lat_lon_to_world_px(center_lat, center_lon, z);
    const double wx = center_px.x + (cursor_x - vp_w * 0.5);
    const double wy = center_px.y + (cursor_y - vp_h * 0.5);
    return qiv::app::world_px_to_lat_lon(wx, wy, z);
}

std::pair<double, double> MapPickerState::lat_lon_to_viewport_point(
    double lat_deg,
    double lon_deg,
    double vp_w,
    double vp_h) const noexcept {
    const int z = qiv::app::clamp_map_zoom(zoom);
    const auto center_px = qiv::app::lat_lon_to_world_px(center_lat, center_lon, z);
    const auto target_px = qiv::app::lat_lon_to_world_px(lat_deg, lon_deg, z);
    const double world_w = qiv::app::kMapTileSizePx * static_cast<double>(1 << z);
    double dx = target_px.x - center_px.x;
    if (dx > world_w * 0.5) {
        dx -= world_w;
    } else if (dx < -world_w * 0.5) {
        dx += world_w;
    }
    const double dy = target_px.y - center_px.y;
    return {vp_w * 0.5 + dx, vp_h * 0.5 + dy};
}

void MapPickerState::zoom_at_viewport_point(
    int delta_zoom,
    double cursor_x,
    double cursor_y,
    double vp_w,
    double vp_h) noexcept {
    const int old_z = qiv::app::clamp_map_zoom(zoom);
    const int new_z = qiv::app::clamp_map_zoom(old_z + delta_zoom);
    zoom = new_z;
    if (new_z == old_z || vp_w <= 1.0 || vp_h <= 1.0) {
        return;
    }
    const auto anchor = qiv::app::world_px_to_lat_lon(
        qiv::app::lat_lon_to_world_px(center_lat, center_lon, old_z).x + (cursor_x - vp_w * 0.5),
        qiv::app::lat_lon_to_world_px(center_lat, center_lon, old_z).y + (cursor_y - vp_h * 0.5),
        old_z);
    const auto anchor_new_px =
        qiv::app::lat_lon_to_world_px(anchor.latitude_deg, anchor.longitude_deg, new_z);
    const double new_center_wx = anchor_new_px.x - (cursor_x - vp_w * 0.5);
    const double new_center_wy = anchor_new_px.y - (cursor_y - vp_h * 0.5);
    const auto new_center = qiv::app::world_px_to_lat_lon(new_center_wx, new_center_wy, new_z);
    center_lat = qiv::app::clamp_mercator_lat(new_center.latitude_deg);
    center_lon = qiv::app::normalize_longitude(new_center.longitude_deg);
}

void MapPickerState::begin_pointer(double x, double y) noexcept {
    dragging = true;
    drag_total_px = 0.0;
    drag_last_x = x;
    drag_last_y = y;
}

void MapPickerState::move_pointer(double x, double y) noexcept {
    if (!dragging) {
        return;
    }
    const double dx = x - drag_last_x;
    const double dy = y - drag_last_y;
    drag_last_x = x;
    drag_last_y = y;
    const double step = std::hypot(dx, dy);
    const bool was_dragging = (drag_total_px > kClickDragThresholdPx);
    drag_total_px += step;
    if (was_dragging || drag_total_px > kClickDragThresholdPx) {
        pan_by_pixels(dx, dy);
    }
}

bool MapPickerState::end_pointer(double x, double y, double vp_w, double vp_h) noexcept {
    if (!dragging) {
        return false;
    }
    const double dx = x - drag_last_x;
    const double dy = y - drag_last_y;
    drag_total_px += std::hypot(dx, dy);
    dragging = false;
    if (drag_total_px <= kClickDragThresholdPx && vp_w > 1.0 && vp_h > 1.0) {
        const auto clicked = viewport_point_to_lat_lon(x, y, vp_w, vp_h);
        set_pin(clicked.latitude_deg, clicked.longitude_deg, pin_altitude_m, "custom");
        return true;
    }
    return false;
}

MapPickerView::~MapPickerView() {
    shutdown();
}

void MapPickerView::init(ID3D11Device* device) noexcept {
    device_ = device;
}

std::string sanitize_imgui_display_label(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 4u);
    bool prev_hash = false;
    for (unsigned char ch : raw) {
        if (ch < 0x20u || ch == 0x7Fu) {
            continue;
        }
        if (ch == '#') {
            if (prev_hash) {
                out.push_back(' ');
            }
            out.push_back('#');
            prev_hash = true;
        } else {
            out.push_back(static_cast<char>(ch));
            prev_hash = false;
        }
    }
    return out;
}

void MapPickerView::shutdown() noexcept {
    tile_cache_.clear();
    requested_tiles_.clear();
    failed_tiles_.clear();
    deferred_releases_.clear();
    device_ = nullptr;
}

void MapPickerView::flush_deferred() noexcept {
    deferred_releases_.clear();
}

void MapPickerView::note_tile_failed(
    const qiv::app::MapTileKey& key,
    std::chrono::milliseconds cooldown) {
    requested_tiles_.erase(key);
    if (failed_tiles_.size() >= kMaxFailedTiles && !failed_tiles_.contains(key)) {
        auto oldest = failed_tiles_.begin();
        for (auto it = failed_tiles_.begin(); it != failed_tiles_.end(); ++it) {
            if (it->second.retry_after < oldest->second.retry_after) {
                oldest = it;
            }
        }
        if (oldest != failed_tiles_.end()) {
            failed_tiles_.erase(oldest);
        }
    }
    failed_tiles_[key] = FailedTileEntry{
        .retry_after = std::chrono::steady_clock::now() + cooldown,
        .permanent = false,
    };
}

bool MapPickerView::should_request_tile(
    const qiv::app::MapTileKey& key,
    std::chrono::steady_clock::time_point now) const noexcept {
    if (tile_cache_.contains(key) || requested_tiles_.contains(key)) {
        return false;
    }
    if (const auto it = failed_tiles_.find(key); it != failed_tiles_.end()) {
        if (it->second.permanent || now < it->second.retry_after) {
            return false;
        }
    }
    return true;
}

void MapPickerView::ingest_tile_png(
    const qiv::app::MapTileKey& key,
    std::span<const uint8_t> png_bytes) {
    requested_tiles_.erase(key);
    if (device_ == nullptr) {
        return;
    }
    auto mark_decode_failed = [&]() {
        if (failed_tiles_.size() >= kMaxFailedTiles && !failed_tiles_.contains(key)) {
            failed_tiles_.erase(failed_tiles_.begin());
        }
        failed_tiles_[key] = FailedTileEntry{
            .retry_after = std::chrono::steady_clock::now() + std::chrono::minutes(10),
            .permanent = true,
        };
    };
    const auto decoded = decode_tile_png_memory(png_bytes);
    if (!decoded.has_value()) {
        mark_decode_failed();
        return;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = decoded->width;
    td.Height = decoded->height;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = decoded->pixels.data();
    init.SysMemPitch = decoded->width * 4u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device_->CreateTexture2D(&td, &init, &tex)) || !tex) {
        mark_decode_failed();
        return;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = td.Format;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1u;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device_->CreateShaderResourceView(tex.Get(), &srvd, &srv)) || !srv) {
        mark_decode_failed();
        return;
    }
    failed_tiles_.erase(key);

    if (const auto existing = tile_cache_.find(key); existing != tile_cache_.end()) {
        deferred_releases_.push_back(std::move(existing->second));
        tile_cache_.erase(existing);
    } else if (tile_cache_.size() >= kMaxTileTextures) {
        auto lru = tile_cache_.begin();
        for (auto it = tile_cache_.begin(); it != tile_cache_.end(); ++it) {
            if (it->second.last_used < lru->second.last_used) {
                lru = it;
            }
        }
        deferred_releases_.push_back(std::move(lru->second));
        tile_cache_.erase(lru);
    }

    CachedTileTexture item{};
    item.texture = std::move(tex);
    item.srv = std::move(srv);
    item.last_used = ++use_counter_;
    tile_cache_.emplace(key, std::move(item));
}

void MapPickerView::set_search_results(
    std::vector<qiv::app::GeoSearchResult> results,
    std::string status) {
    search_busy_ = false;
    search_results_ = std::move(results);
    state_.status_text = std::move(status);
}

void MapPickerView::set_ip_geo_result(const std::expected<qiv::app::IpGeoResult, std::string>& result) {
    ip_geo_busy_ = false;
    if (result.has_value()) {
        state_.set_center(result->latitude_deg, result->longitude_deg);
        state_.set_pin(result->latitude_deg, result->longitude_deg, state_.pin_altitude_m, "custom");
        state_.zoom = std::max(state_.zoom, 11);
        state_.status_text = "Centered via approximate IP geolocation: " + result->city_label;
    } else {
        state_.status_text = "Approximate IP lookup unavailable: " + result.error();
    }
}

MapPickerUiActions MapPickerView::render_fullscreen(float dpi_scale, bool dark_theme) {
    MapPickerUiActions actions{};
    const float sc = std::max(1.0f, dpi_scale);
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(vp->WorkPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vp->WorkSize, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * sc, 12.0f * sc));
    constexpr ImGuiWindowFlags kRootFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    if (ImGui::Begin("##QivMapPickerRoot", nullptr, kRootFlags)) {
        // Header row: title + privacy badge.
        ImGui::Text("Virtual Location — %s", instance_label_.c_str());
        ImGui::SameLine(0.0f, 12.0f * sc);
        ImGui::TextColored(
            dark_theme ? ImVec4(0.45f, 0.72f, 1.0f, 1.0f) : ImVec4(0.10f, 0.42f, 0.84f, 1.0f),
            "Virtual GPS only — never reads Windows OS location APIs");

        // Search & quick controls toolbar.
        const float avail_w = ImGui::GetContentRegionAvail().x;
        const float search_btn_w = 78.0f * sc;
        const float ip_btn_w = 186.0f * sc;
        const float preset_w = 175.0f * sc;
        const float search_w = std::max(160.0f * sc, avail_w - search_btn_w - ip_btn_w - preset_w - 28.0f * sc);

        ImGui::SetNextItemWidth(search_w);
        const bool submitted = ImGui::InputTextWithHint(
            "##map_search_input",
            "Search city, landmark, or address...",
            search_buf_,
            sizeof(search_buf_),
            ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0.0f, 6.0f * sc);
        const bool clicked_search = ImGui::Button(
            search_busy_ ? "Searching..." : "Search", ImVec2(search_btn_w, 0.0f));
        if ((submitted || clicked_search) && search_buf_[0] != '\0') {
            actions.search_query = std::string(search_buf_);
            search_busy_ = true;
            state_.status_text = "Searching OpenStreetMap Nominatim...";
        }

        ImGui::SameLine(0.0f, 8.0f * sc);
        ImGui::BeginDisabled(ip_geo_busy_);
        if (ImGui::Button(
                ip_geo_busy_ ? "Locating IP..." : "Approximate IP Location",
                ImVec2(ip_btn_w, 0.0f))) {
            actions.request_ip_geo = true;
            ip_geo_busy_ = true;
            state_.status_text = "Requesting opt-in approximate IP geolocation...";
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Uses an opt-in HTTPS IP geolocation lookup (get.geojs.io) to approximate your city.\n"
                "QivPlayer never queries Windows OS Location Services.");
        }

        ImGui::SameLine(0.0f, 8.0f * sc);
        const auto presets = qiv::gnss::city_presets();
        const auto* cur_preset = qiv::gnss::find_city_preset(state_.preset_id);
        const std::string preset_label =
            (cur_preset != nullptr) ? std::string(cur_preset->label) : std::string("City Preset...");
        ImGui::SetNextItemWidth(preset_w);
        if (ImGui::BeginCombo("##map_city_preset", preset_label.c_str())) {
            for (const auto& p : presets) {
                const bool sel = (state_.preset_id == p.id);
                const std::string item_lbl(p.label);
                if (ImGui::Selectable(item_lbl.c_str(), sel)) {
                    state_.set_center(p.latitude_deg, p.longitude_deg);
                    state_.set_pin(p.latitude_deg, p.longitude_deg, p.altitude_m, p.id);
                    state_.zoom = 12;
                    search_results_.clear();
                    state_.status_text = "Selected preset: " + item_lbl;
                }
            }
            ImGui::EndCombo();
        }

        // Optional search result picker strip (appears only when results exist).
        if (!search_results_.empty()) {
            ImGui::PushStyleColor(
                ImGuiCol_ChildBg,
                dark_theme ? ImVec4(0.14f, 0.16f, 0.20f, 1.0f) : ImVec4(0.95f, 0.96f, 0.99f, 1.0f));
            const float list_h = std::min(130.0f * sc, static_cast<float>(search_results_.size()) * 24.0f * sc + 10.0f * sc);
            if (ImGui::BeginChild("##map_search_results", ImVec2(avail_w, list_h), ImGuiChildFlags_Borders)) {
                for (size_t i = 0u; i < search_results_.size(); ++i) {
                    const auto& r = search_results_[i];
                    const std::string safe_lbl = sanitize_imgui_display_label(r.display_name);
                    ImGui::PushID(static_cast<int>(i));
                    const bool picked = ImGui::Selectable(safe_lbl.empty() ? "(Unnamed place)" : safe_lbl.c_str());
                    ImGui::PopID();
                    if (picked) {
                        state_.set_center(r.latitude_deg, r.longitude_deg);
                        state_.set_pin(r.latitude_deg, r.longitude_deg, state_.pin_altitude_m, "custom");
                        state_.zoom = 14;
                        state_.status_text = "Pinned: " + r.display_name;
                        search_results_.clear();
                        break;
                    }
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
        }

        // Reserve space at bottom for coordinates + opt-in toggle + Apply/Close footer.
        const float footer_h = 84.0f * sc;
        const ImVec2 canvas_avail = ImGui::GetContentRegionAvail();
        const ImVec2 canvas_sz(
            std::max(240.0f * sc, canvas_avail.x),
            std::max(180.0f * sc, canvas_avail.y - footer_h));
        const ImVec2 canvas_pos = ImGui::GetCursorScreenPos();
        const ImVec2 canvas_max(canvas_pos.x + canvas_sz.x, canvas_pos.y + canvas_sz.y);

        ImGui::InvisibleButton(
            "##qiv_map_canvas",
            canvas_sz,
            ImGuiButtonFlags_MouseButtonLeft);
        const bool canvas_hovered = ImGui::IsItemHovered();
        const bool canvas_active = ImGui::IsItemActive();

        // Pointer drag / click-to-drop-pin / wheel zoom handling.
        const ImGuiIO& io = ImGui::GetIO();
        const double local_mx = static_cast<double>(io.MousePos.x - canvas_pos.x);
        const double local_my = static_cast<double>(io.MousePos.y - canvas_pos.y);

        if (canvas_hovered && io.MouseWheel != 0.0f) {
            const int dz = (io.MouseWheel > 0.0f) ? 1 : -1;
            state_.zoom_at_viewport_point(dz, local_mx, local_my, canvas_sz.x, canvas_sz.y);
        }
        if (ImGui::IsItemActivated()) {
            state_.begin_pointer(local_mx, local_my);
        }
        if (canvas_active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
            state_.move_pointer(local_mx, local_my);
        }
        if (ImGui::IsItemDeactivated()) {
            if (state_.end_pointer(local_mx, local_my, canvas_sz.x, canvas_sz.y)) {
                char msg[96]{};
                std::snprintf(
                    msg, sizeof(msg), "Pin moved to %.5f, %.5f (click Apply Location Live)",
                    state_.pin_lat, state_.pin_lon);
                state_.status_text = msg;
            }
        }

        // Draw map background, offline vector graticule, cached OSM tiles, city markers, and blue pin.
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(canvas_pos, canvas_max, true);

        const ImU32 bg_col = dark_theme ? IM_COL32(20, 29, 43, 255) : IM_COL32(218, 232, 245, 255);
        const ImU32 grid_col = dark_theme ? IM_COL32(55, 76, 102, 130) : IM_COL32(150, 178, 206, 140);
        const ImU32 border_col = dark_theme ? IM_COL32(70, 82, 100, 255) : IM_COL32(175, 188, 204, 255);
        dl->AddRectFilled(canvas_pos, canvas_max, bg_col, 6.0f * sc);

        // Always draw offline vector graticule underneath tiles so map remains navigable offline.
        const int z = qiv::app::clamp_map_zoom(state_.zoom);
        const auto center_px = qiv::app::lat_lon_to_world_px(state_.center_lat, state_.center_lon, z);
        const double top_left_wx = center_px.x - static_cast<double>(canvas_sz.x) * 0.5;
        const double top_left_wy = center_px.y - static_cast<double>(canvas_sz.y) * 0.5;

        {
            const auto nw = state_.viewport_point_to_lat_lon(0.0, 0.0, canvas_sz.x, canvas_sz.y);
            const auto se = state_.viewport_point_to_lat_lon(canvas_sz.x, canvas_sz.y, canvas_sz.x, canvas_sz.y);
            const double step = graticule_step_deg(z);
            const int lat_idx_min = static_cast<int>(std::floor(std::min(nw.latitude_deg, se.latitude_deg) / step));
            const int lat_idx_max = static_cast<int>(std::ceil(std::max(nw.latitude_deg, se.latitude_deg) / step));
            const int capped_lat_max = std::min(lat_idx_max, lat_idx_min + 64);
            for (int li = lat_idx_min; li <= capped_lat_max; ++li) {
                const double lat = static_cast<double>(li) * step;
                if (lat < -85.0 || lat > 85.0) {
                    continue;
                }
                const auto pt = state_.lat_lon_to_viewport_point(lat, state_.center_lon, canvas_sz.x, canvas_sz.y);
                const float py = canvas_pos.y + static_cast<float>(pt.second);
                dl->AddLine(ImVec2(canvas_pos.x, py), ImVec2(canvas_max.x, py), grid_col, 1.0f);
            }
            for (int i = -18; i <= 18; ++i) {
                const double lon = std::floor(state_.center_lon / step) * step + static_cast<double>(i) * step;
                const auto pt = state_.lat_lon_to_viewport_point(state_.center_lat, lon, canvas_sz.x, canvas_sz.y);
                const float px = canvas_pos.x + static_cast<float>(pt.first);
                if (px >= canvas_pos.x && px <= canvas_max.x) {
                    dl->AddLine(ImVec2(px, canvas_pos.y), ImVec2(px, canvas_max.y), grid_col, 1.0f);
                }
            }
        }

        // Render visible 256x256 OSM tiles (requesting missing ones from MapGeoClient).
        const int num_tiles = 1 << z;
        const int min_tx = static_cast<int>(std::floor(top_left_wx / qiv::app::kMapTileSizePx));
        const int max_tx = static_cast<int>(std::floor((top_left_wx + canvas_sz.x) / qiv::app::kMapTileSizePx));
        const int min_ty = std::max(0, static_cast<int>(std::floor(top_left_wy / qiv::app::kMapTileSizePx)));
        const int max_ty = std::min(
            num_tiles - 1,
            static_cast<int>(std::floor((top_left_wy + canvas_sz.y) / qiv::app::kMapTileSizePx)));

        bool any_tile_drawn = false;
        const uint64_t frame_seq = ++use_counter_;
        const auto frame_now = std::chrono::steady_clock::now();
        for (int ty = min_ty; ty <= max_ty; ++ty) {
            for (int tx = min_tx; tx <= max_tx; ++tx) {
                const int wrapped_x = qiv::app::wrap_tile_x(tx, z);
                const qiv::app::MapTileKey key{z, wrapped_x, ty};
                const float sx0 = canvas_pos.x + static_cast<float>(static_cast<double>(tx) * qiv::app::kMapTileSizePx - top_left_wx);
                const float sy0 = canvas_pos.y + static_cast<float>(static_cast<double>(ty) * qiv::app::kMapTileSizePx - top_left_wy);
                const float sx1 = sx0 + static_cast<float>(qiv::app::kMapTileSizePx);
                const float sy1 = sy0 + static_cast<float>(qiv::app::kMapTileSizePx);

                if (auto it = tile_cache_.find(key); it != tile_cache_.end() && it->second.srv != nullptr) {
                    it->second.last_used = frame_seq;
                    dl->AddImage(
                        static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(it->second.srv.Get())),
                        ImVec2(sx0, sy0),
                        ImVec2(sx1, sy1));
                    any_tile_drawn = true;
                } else if (should_request_tile(key, frame_now) &&
                           actions.tiles_to_request.size() < 24u) {
                    failed_tiles_.erase(key);
                    requested_tiles_.emplace(key, frame_seq);
                    actions.tiles_to_request.push_back(key);
                }
            }
        }

        // Draw subtle preset city labels when tiles haven't loaded yet (offline fallback usability).
        if (!any_tile_drawn || offline_hint_) {
            const ImU32 dot_col = dark_theme ? IM_COL32(140, 195, 255, 220) : IM_COL32(40, 95, 165, 220);
            const ImU32 lbl_col = dark_theme ? IM_COL32(215, 228, 245, 235) : IM_COL32(30, 50, 75, 235);
            for (const auto& p : presets) {
                const auto pt = state_.lat_lon_to_viewport_point(
                    p.latitude_deg, p.longitude_deg, canvas_sz.x, canvas_sz.y);
                const float x = canvas_pos.x + static_cast<float>(pt.first);
                const float y = canvas_pos.y + static_cast<float>(pt.second);
                if (x >= canvas_pos.x - 12.0f && x <= canvas_max.x + 12.0f &&
                    y >= canvas_pos.y - 12.0f && y <= canvas_max.y + 12.0f) {
                    dl->AddCircleFilled(ImVec2(x, y), 3.5f * sc, dot_col);
                    dl->AddText(
                        ImVec2(x + 6.0f * sc, y - 6.0f * sc),
                        lbl_col,
                        p.label.data(),
                        p.label.data() + p.label.size());
                }
            }
        }

        // Draw active blue map pin marker.
        {
            const auto pin_pt = state_.lat_lon_to_viewport_point(
                state_.pin_lat, state_.pin_lon, canvas_sz.x, canvas_sz.y);
            const float px = canvas_pos.x + static_cast<float>(pin_pt.first);
            const float py = canvas_pos.y + static_cast<float>(pin_pt.second);
            const float r = 9.0f * sc;
            const ImVec2 head(px, py - 18.0f * sc);
            // Drop shadow
            dl->AddCircleFilled(ImVec2(px, py), 4.5f * sc, IM_COL32(0, 0, 0, 90));
            // Pin body + head
            dl->AddTriangleFilled(
                ImVec2(px - 6.5f * sc, head.y + 4.0f * sc),
                ImVec2(px + 6.5f * sc, head.y + 4.0f * sc),
                ImVec2(px, py),
                IM_COL32(24, 118, 242, 255));
            dl->AddCircleFilled(head, r, IM_COL32(24, 118, 242, 255));
            dl->AddCircle(head, r, IM_COL32(255, 255, 255, 245), 24, 2.0f * sc);
            dl->AddCircleFilled(head, 3.2f * sc, IM_COL32(255, 255, 255, 255));
        }

        // Offline badge (top-left) when offline hint active.
        if (offline_hint_) {
            const char* badge = "Offline vector map — drag, zoom & click pin still work";
            const ImVec2 tsz = ImGui::CalcTextSize(badge);
            const ImVec2 b0(canvas_pos.x + 10.0f * sc, canvas_pos.y + 10.0f * sc);
            const ImVec2 b1(b0.x + tsz.x + 14.0f * sc, b0.y + tsz.y + 8.0f * sc);
            dl->AddRectFilled(b0, b1, IM_COL32(25, 32, 44, 210), 4.0f * sc);
            dl->AddText(ImVec2(b0.x + 7.0f * sc, b0.y + 4.0f * sc), IM_COL32(240, 244, 250, 255), badge);
        }

        // Mandatory OpenStreetMap attribution pill (bottom-right).
        {
            const char* attr = "\xC2\xA9 OpenStreetMap contributors";
            const ImVec2 tsz = ImGui::CalcTextSize(attr);
            const ImVec2 a1(canvas_max.x - 8.0f * sc, canvas_max.y - 8.0f * sc);
            const ImVec2 a0(a1.x - tsz.x - 12.0f * sc, a1.y - tsz.y - 6.0f * sc);
            dl->AddRectFilled(a0, a1, IM_COL32(255, 255, 255, 215), 4.0f * sc);
            dl->AddText(ImVec2(a0.x + 6.0f * sc, a0.y + 3.0f * sc), IM_COL32(25, 32, 44, 255), attr);
        }

        dl->AddRect(canvas_pos, canvas_max, border_col, 6.0f * sc);
        dl->PopClipRect();

        // Floating +/- zoom buttons inside top-right corner of the canvas.
        const ImVec2 saved_cursor = ImGui::GetCursorScreenPos();
        const float zbtn = 28.0f * sc;
        ImGui::SetCursorScreenPos(ImVec2(canvas_max.x - zbtn - 10.0f * sc, canvas_pos.y + 10.0f * sc));
        if (ImGui::Button("+##map_zoom_in", ImVec2(zbtn, zbtn))) {
            state_.zoom_at_viewport_point(+1, canvas_sz.x * 0.5, canvas_sz.y * 0.5, canvas_sz.x, canvas_sz.y);
        }
        ImGui::SetCursorScreenPos(ImVec2(canvas_max.x - zbtn - 10.0f * sc, canvas_pos.y + 14.0f * sc + zbtn));
        if (ImGui::Button("-##map_zoom_out", ImVec2(zbtn, zbtn))) {
            state_.zoom_at_viewport_point(-1, canvas_sz.x * 0.5, canvas_sz.y * 0.5, canvas_sz.x, canvas_sz.y);
        }
        ImGui::SetCursorScreenPos(saved_cursor);

        // Coordinate inputs + opt-in auto-IP-center toggle.
        ImGui::Spacing();
        const float field_w = 124.0f * sc;
        double lat = state_.pin_lat;
        double lon = state_.pin_lon;
        double alt = state_.pin_altitude_m;
        ImGui::SetNextItemWidth(field_w);
        if (ImGui::InputDouble("Lat##mp_lat", &lat, 0.0, 0.0, "%.6f")) {
            state_.set_pin(lat, state_.pin_lon, state_.pin_altitude_m, "custom");
            state_.set_center(state_.pin_lat, state_.pin_lon);
        }
        ImGui::SameLine(0.0f, 10.0f * sc);
        ImGui::SetNextItemWidth(field_w);
        if (ImGui::InputDouble("Lon##mp_lon", &lon, 0.0, 0.0, "%.6f")) {
            state_.set_pin(state_.pin_lat, lon, state_.pin_altitude_m, "custom");
            state_.set_center(state_.pin_lat, state_.pin_lon);
        }
        ImGui::SameLine(0.0f, 10.0f * sc);
        ImGui::SetNextItemWidth(92.0f * sc);
        if (ImGui::InputDouble("Alt (m)##mp_alt", &alt, 0.0, 0.0, "%.1f")) {
            state_.set_pin(state_.pin_lat, state_.pin_lon, alt, state_.preset_id);
        }
        ImGui::SameLine(0.0f, 16.0f * sc);
        if (ImGui::Checkbox("Auto-center on IP (opt-in)##mp_ip_auto", &auto_ip_center_)) {
            actions.auto_ip_center_changed = true;
            actions.auto_ip_center_value = auto_ip_center_;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("When enabled, opening Virtual Location runs an approximate HTTPS IP lookup to center the map.");
        }

        // Bottom status + Close / Apply Location Live bar.
        const float apply_w = 176.0f * sc;
        const float close_w = 82.0f * sc;
        const float right_cluster = apply_w + close_w + 10.0f * sc;
        ImGui::AlignTextToFramePadding();
        if (!state_.status_text.empty()) {
            ImGui::TextUnformatted(state_.status_text.c_str());
        } else {
            ImGui::TextDisabled("Zoom %d  |  Click map to drop pin, drag to pan, scroll to zoom", state_.zoom);
        }
        ImGui::SameLine(std::max(10.0f * sc, avail_w - right_cluster));
        if (ImGui::Button("Close##mp_close", ImVec2(close_w, 30.0f * sc))) {
            actions.close_window = true;
        }
        ImGui::SameLine(0.0f, 8.0f * sc);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.46f, 0.90f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.14f, 0.53f, 0.96f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.06f, 0.38f, 0.78f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("Apply Location Live##mp_apply", ImVec2(apply_w, 30.0f * sc))) {
            actions.apply_live = true;
        }
        ImGui::PopStyleColor(4);
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    return actions;
}

} // namespace qiv::shell

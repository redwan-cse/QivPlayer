// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_gnss_location.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::app {

inline constexpr int kMinMapZoom = 2;
inline constexpr int kMaxMapZoom = 18;
inline constexpr double kMapTileSizePx = 256.0;
inline constexpr double kMaxMercatorLat = 85.05112878;
inline constexpr size_t kMaxNominatimJsonBytes = 64u * 1024u;
inline constexpr size_t kMaxIpGeoJsonBytes = 16u * 1024u;
inline constexpr size_t kMaxTilePngBytes = 512u * 1024u;
inline constexpr size_t kMaxSearchResults = 8u;

struct MapTileKey {
    int z = 12;
    int x = 0;
    int y = 0;

    bool operator==(const MapTileKey&) const noexcept = default;
};

struct WorldPixel {
    double x = 0.0;
    double y = 0.0;
};

struct GeoSearchResult {
    std::string display_name;
    double latitude_deg = 0.0;
    double longitude_deg = 0.0;
};

struct IpGeoResult {
    double latitude_deg = 0.0;
    double longitude_deg = 0.0;
    std::string city_label;
};

[[nodiscard]] inline int clamp_map_zoom(int z) noexcept {
    return std::clamp(z, kMinMapZoom, kMaxMapZoom);
}

[[nodiscard]] inline double clamp_mercator_lat(double lat_deg) noexcept {
    if (!std::isfinite(lat_deg)) {
        return 0.0;
    }
    return std::clamp(lat_deg, -kMaxMercatorLat, kMaxMercatorLat);
}

[[nodiscard]] inline double normalize_longitude(double lon_deg) noexcept {
    if (!std::isfinite(lon_deg)) {
        return 0.0;
    }
    double lon = std::fmod(lon_deg + 180.0, 360.0);
    if (lon < 0.0) {
        lon += 360.0;
    }
    lon -= 180.0;
    return std::clamp(lon, -180.0, 180.0);
}

[[nodiscard]] inline int wrap_tile_x(int x, int zoom) noexcept {
    const int z = clamp_map_zoom(zoom);
    const int n = 1 << z;
    int r = x % n;
    if (r < 0) {
        r += n;
    }
    return r;
}

[[nodiscard]] inline WorldPixel lat_lon_to_world_px(
    double lat_deg,
    double lon_deg,
    int zoom) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    const int z = clamp_map_zoom(zoom);
    const double lat = clamp_mercator_lat(lat_deg);
    const double lon = normalize_longitude(lon_deg);
    const double scale = kMapTileSizePx * static_cast<double>(1 << z);
    const double lat_rad = lat * (kPi / 180.0);
    const double sin_lat = std::clamp(std::sin(lat_rad), -0.9999999, 0.9999999);
    const double wx = ((lon + 180.0) / 360.0) * scale;
    const double wy = (0.5 - std::log((1.0 + sin_lat) / (1.0 - sin_lat)) / (4.0 * kPi)) * scale;
    return WorldPixel{wx, wy};
}

[[nodiscard]] inline qiv::gnss::GnssWaypoint world_px_to_lat_lon(
    double wx,
    double wy,
    int zoom) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    const int z = clamp_map_zoom(zoom);
    if (!std::isfinite(wx) || !std::isfinite(wy)) {
        return qiv::gnss::GnssWaypoint{0.0, 0.0, 0.0};
    }
    const double scale = kMapTileSizePx * static_cast<double>(1 << z);
    const double norm_x = wx / scale;
    const double norm_y = std::clamp(wy / scale, 0.0, 1.0);
    const double lon = normalize_longitude(norm_x * 360.0 - 180.0);
    const double n = kPi * (1.0 - 2.0 * norm_y);
    const double lat = clamp_mercator_lat(std::atan(std::sinh(n)) * (180.0 / kPi));
    return qiv::gnss::GnssWaypoint{lat, lon, 0.0};
}

[[nodiscard]] inline bool is_allowed_map_geo_url(std::string_view url) noexcept {
    if (url.empty() || url.size() > 1024u) {
        return false;
    }
    for (unsigned char c : url) {
        if (c <= 0x20u || c >= 0x7Fu) {
            return false;
        }
    }
    if (url.find("..") != std::string_view::npos ||
        url.find('\\') != std::string_view::npos ||
        url.find('@') != std::string_view::npos) {
        return false;
    }
    if (url.starts_with("https://tile.openstreetmap.org/")) {
        const std::string_view path = url.substr(std::string_view("https://tile.openstreetmap.org/").size());
        if (path.size() < 9u || !path.ends_with(".png")) {
            return false;
        }
        const std::string_view stem = path.substr(0u, path.size() - 4u);
        const size_t s1 = stem.find('/');
        if (s1 == std::string_view::npos) {
            return false;
        }
        const size_t s2 = stem.find('/', s1 + 1u);
        if (s2 == std::string_view::npos || stem.find('/', s2 + 1u) != std::string_view::npos) {
            return false;
        }
        auto parse_coord = [](std::string_view seg, uint32_t& out) noexcept -> bool {
            if (seg.empty() || seg.size() > 7u) {
                return false;
            }
            if (seg.size() > 1u && seg.front() == '0') {
                return false;
            }
            uint32_t v = 0u;
            for (char c : seg) {
                if (c < '0' || c > '9') {
                    return false;
                }
                v = v * 10u + static_cast<uint32_t>(c - '0');
            }
            out = v;
            return true;
        };
        uint32_t z = 0u;
        uint32_t x = 0u;
        uint32_t y = 0u;
        if (!parse_coord(stem.substr(0u, s1), z) ||
            !parse_coord(stem.substr(s1 + 1u, s2 - s1 - 1u), x) ||
            !parse_coord(stem.substr(s2 + 1u), y)) {
            return false;
        }
        if (z < static_cast<uint32_t>(kMinMapZoom) || z > static_cast<uint32_t>(kMaxMapZoom)) {
            return false;
        }
        const uint32_t max_xy = 1u << z;
        return x < max_xy && y < max_xy;
    }
    if (url.starts_with("https://nominatim.openstreetmap.org/search?")) {
        return url.size() > std::string_view("https://nominatim.openstreetmap.org/search?").size();
    }
    if (url == "https://get.geojs.io/v1/ip/geo.json") {
        return true;
    }
    return false;
}

[[nodiscard]] inline std::string encode_query_component(std::string_view raw) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(raw.size() * 2u);
    const size_t capped = std::min<size_t>(raw.size(), 200u);
    for (size_t i = 0u; i < capped; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        const bool unreserved =
            (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x20u) {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0Fu]);
            out.push_back(kHex[c & 0x0Fu]);
        }
    }
    return out;
}

namespace map_json_detail {

inline void skip_ws(std::string_view s, size_t& pos) noexcept {
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
        ++pos;
    }
}

[[nodiscard]] inline std::string sanitize_label_utf8(std::string_view raw, size_t max_len = 160u) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) {
            break;
        }
        if (c < 0x20u || c == 0x7Fu) {
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

inline void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp < 0x20u || cp == 0x7Fu || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
        return;
    }
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

[[nodiscard]] inline bool parse_hex4(std::string_view s, size_t pos, uint32_t& out) noexcept {
    if (pos + 4u > s.size()) {
        return false;
    }
    uint32_t v = 0u;
    for (size_t i = 0u; i < 4u; ++i) {
        const char ch = s[pos + i];
        uint32_t d = 0u;
        if (ch >= '0' && ch <= '9') {
            d = static_cast<uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            d = static_cast<uint32_t>(10 + (ch - 'a'));
        } else if (ch >= 'A' && ch <= 'F') {
            d = static_cast<uint32_t>(10 + (ch - 'A'));
        } else {
            return false;
        }
        v = (v << 4) | d;
    }
    out = v;
    return true;
}

[[nodiscard]] inline bool parse_json_string(std::string_view s, size_t& pos, std::string& out) {
    skip_ws(s, pos);
    if (pos >= s.size() || s[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < s.size()) {
        const char c = s[pos++];
        if (c == '"') {
            return true;
        }
        if (c == '\\') {
            if (pos >= s.size()) {
                return false;
            }
            const char esc = s[pos++];
            switch (esc) {
                case '"': case '\\': case '/': out.push_back(esc); break;
                case 'b': case 'f': case 'n': case 'r': case 't': out.push_back(' '); break;
                case 'u': {
                    uint32_t cp = 0u;
                    if (!parse_hex4(s, pos, cp)) {
                        return false;
                    }
                    pos += 4u;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos + 6u <= s.size() && s[pos] == '\\' && s[pos + 1u] == 'u') {
                            uint32_t lo = 0u;
                            if (parse_hex4(s, pos + 2u, lo) && lo >= 0xDC00u && lo <= 0xDFFFu) {
                                pos += 6u;
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                            } else {
                                break; // Unpaired high surrogate: skip cleanly without CESU-8 emission.
                            }
                        } else {
                            break; // Unpaired high surrogate: skip cleanly.
                        }
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        break; // Lone low surrogate: skip cleanly.
                    }
                    if (out.size() < 512u) {
                        append_utf8_codepoint(out, cp);
                    }
                    break;
                }
                default:
                    return false;
            }
        } else if (static_cast<unsigned char>(c) < 0x20u) {
            return false;
        } else if (out.size() < 512u) {
            out.push_back(c);
        }
    }
    return false;
}

[[nodiscard]] inline bool parse_json_scalar_as_string(std::string_view s, size_t& pos, std::string& out) {
    skip_ws(s, pos);
    if (pos >= s.size()) {
        return false;
    }
    if (s[pos] == '"') {
        return parse_json_string(s, pos, out);
    }
    const size_t start = pos;
    while (pos < s.size()) {
        const char c = s[pos];
        if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            break;
        }
        ++pos;
    }
    if (pos == start || (pos - start) > 64u) {
        return false;
    }
    out.assign(s.substr(start, pos - start));
    return true;
}

[[nodiscard]] inline bool skip_json_value(std::string_view s, size_t& pos, int depth = 0) {
    if (depth > 16) {
        return false;
    }
    skip_ws(s, pos);
    if (pos >= s.size()) {
        return false;
    }
    const char c = s[pos];
    if (c == '"') {
        std::string ignored;
        return parse_json_string(s, pos, ignored);
    }
    if (c == '{' || c == '[') {
        const char close = (c == '{') ? '}' : ']';
        ++pos;
        skip_ws(s, pos);
        if (pos < s.size() && s[pos] == close) {
            ++pos;
            return true;
        }
        while (pos < s.size()) {
            if (c == '{') {
                std::string k;
                if (!parse_json_string(s, pos, k)) {
                    return false;
                }
                skip_ws(s, pos);
                if (pos >= s.size() || s[pos] != ':') {
                    return false;
                }
                ++pos;
            }
            if (!skip_json_value(s, pos, depth + 1)) {
                return false;
            }
            skip_ws(s, pos);
            if (pos >= s.size()) {
                return false;
            }
            if (s[pos] == ',') {
                ++pos;
                continue;
            }
            if (s[pos] == close) {
                ++pos;
                return true;
            }
            return false;
        }
        return false;
    }
    std::string scalar;
    return parse_json_scalar_as_string(s, pos, scalar);
}

[[nodiscard]] inline bool parse_strict_double(std::string_view sv, double& out) noexcept {
    if (sv.empty() || sv.size() > 48u) {
        return false;
    }
    double v = 0.0;
    const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size() || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

} // namespace map_json_detail

[[nodiscard]] inline std::expected<std::vector<GeoSearchResult>, std::string> parse_nominatim_search_json(
    std::string_view body) {
    if (body.empty() || body.size() > kMaxNominatimJsonBytes) {
        return std::unexpected("Nominatim JSON response is empty or exceeds 64 KiB cap");
    }
    size_t pos = 0u;
    map_json_detail::skip_ws(body, pos);
    if (pos >= body.size() || body[pos] != '[') {
        return std::unexpected("Nominatim JSON response is not an array");
    }
    ++pos;
    std::vector<GeoSearchResult> results;
    map_json_detail::skip_ws(body, pos);
    if (pos < body.size() && body[pos] == ']') {
        return results;
    }

    while (pos < body.size() && results.size() < kMaxSearchResults) {
        map_json_detail::skip_ws(body, pos);
        if (pos >= body.size() || body[pos] != '{') {
            return std::unexpected("Expected JSON object in Nominatim array");
        }
        ++pos;
        bool has_lat = false;
        bool has_lon = false;
        double lat = 0.0;
        double lon = 0.0;
        std::string display;

        map_json_detail::skip_ws(body, pos);
        while (pos < body.size() && body[pos] != '}') {
            std::string key;
            if (!map_json_detail::parse_json_string(body, pos, key)) {
                return std::unexpected("Malformed key in Nominatim object");
            }
            map_json_detail::skip_ws(body, pos);
            if (pos >= body.size() || body[pos] != ':') {
                return std::unexpected("Missing colon in Nominatim object");
            }
            ++pos;

            if (key == "lat" || key == "lon") {
                std::string raw_num;
                if (!map_json_detail::parse_json_scalar_as_string(body, pos, raw_num)) {
                    return std::unexpected("Malformed coordinate in Nominatim object");
                }
                double parsed = 0.0;
                if (!map_json_detail::parse_strict_double(raw_num, parsed)) {
                    return std::unexpected("Non-finite coordinate in Nominatim object");
                }
                if (key == "lat") {
                    lat = parsed;
                    has_lat = true;
                } else {
                    lon = parsed;
                    has_lon = true;
                }
            } else if (key == "display_name") {
                std::string raw_name;
                if (!map_json_detail::parse_json_string(body, pos, raw_name)) {
                    return std::unexpected("Malformed display_name in Nominatim object");
                }
                display = map_json_detail::sanitize_label_utf8(raw_name, 160u);
            } else {
                if (!map_json_detail::skip_json_value(body, pos)) {
                    return std::unexpected("Malformed field value in Nominatim object");
                }
            }

            map_json_detail::skip_ws(body, pos);
            if (pos < body.size() && body[pos] == ',') {
                ++pos;
                map_json_detail::skip_ws(body, pos);
            } else if (pos >= body.size() || body[pos] != '}') {
                return std::unexpected("Unterminated Nominatim object");
            }
        }
        if (pos >= body.size() || body[pos] != '}') {
            return std::unexpected("Missing closing brace in Nominatim object");
        }
        ++pos;

        if (!has_lat || !has_lon || !qiv::gnss::is_valid_lat_lon(lat, lon)) {
            return std::unexpected("Out-of-range coordinate in Nominatim result");
        }
        if (display.empty()) {
            char fallback[64]{};
            std::snprintf(fallback, sizeof(fallback), "%.4f, %.4f", lat, lon);
            display = fallback;
        }
        results.push_back(GeoSearchResult{std::move(display), lat, lon});

        map_json_detail::skip_ws(body, pos);
        if (pos < body.size() && body[pos] == ',') {
            ++pos;
            continue;
        }
        break;
    }
    return results;
}

[[nodiscard]] inline std::expected<IpGeoResult, std::string> parse_ip_geo_json(std::string_view body) {
    if (body.empty() || body.size() > kMaxIpGeoJsonBytes) {
        return std::unexpected("IP geolocation JSON is empty or exceeds 16 KiB cap");
    }
    size_t pos = 0u;
    map_json_detail::skip_ws(body, pos);
    if (pos >= body.size() || body[pos] != '{') {
        return std::unexpected("IP geolocation JSON is not an object");
    }
    ++pos;

    bool has_lat = false;
    bool has_lon = false;
    double lat = 0.0;
    double lon = 0.0;
    std::string city;
    std::string country;

    map_json_detail::skip_ws(body, pos);
    while (pos < body.size() && body[pos] != '}') {
        std::string key;
        if (!map_json_detail::parse_json_string(body, pos, key)) {
            return std::unexpected("Malformed key in IP geolocation JSON");
        }
        map_json_detail::skip_ws(body, pos);
        if (pos >= body.size() || body[pos] != ':') {
            return std::unexpected("Missing colon in IP geolocation JSON");
        }
        ++pos;

        if (key == "latitude" || key == "longitude" || key == "lat" || key == "lon") {
            std::string raw_num;
            if (!map_json_detail::parse_json_scalar_as_string(body, pos, raw_num)) {
                return std::unexpected("Malformed coordinate in IP geolocation JSON");
            }
            double parsed = 0.0;
            if (!map_json_detail::parse_strict_double(raw_num, parsed)) {
                return std::unexpected("Non-finite coordinate in IP geolocation JSON");
            }
            if (key == "latitude" || key == "lat") {
                lat = parsed;
                has_lat = true;
            } else {
                lon = parsed;
                has_lon = true;
            }
        } else if (key == "city" || key == "country") {
            map_json_detail::skip_ws(body, pos);
            if (pos < body.size() && body[pos] == '"') {
                std::string raw_val;
                if (!map_json_detail::parse_json_string(body, pos, raw_val)) {
                    return std::unexpected("Malformed string label in IP geolocation JSON");
                }
                if (key == "city") {
                    city = map_json_detail::sanitize_label_utf8(raw_val, 80u);
                } else {
                    country = map_json_detail::sanitize_label_utf8(raw_val, 80u);
                }
            } else if (body.substr(pos).starts_with("null")) {
                pos += 4u;
                if (pos < body.size() && body[pos] != ' ' && body[pos] != '\t' &&
                    body[pos] != '\r' && body[pos] != '\n' &&
                    body[pos] != ',' && body[pos] != '}') {
                    return std::unexpected("Malformed null token in IP geolocation JSON");
                }
            } else {
                return std::unexpected("Expected JSON string or null for label in IP geolocation JSON");
            }
        } else {
            if (!map_json_detail::skip_json_value(body, pos)) {
                return std::unexpected("Malformed value in IP geolocation JSON");
            }
        }

        map_json_detail::skip_ws(body, pos);
        if (pos < body.size() && body[pos] == ',') {
            ++pos;
            map_json_detail::skip_ws(body, pos);
        } else if (pos >= body.size() || body[pos] != '}') {
            return std::unexpected("Unterminated IP geolocation JSON object");
        }
    }
    if (pos >= body.size() || body[pos] != '}') {
        return std::unexpected("Missing closing brace in IP geolocation JSON");
    }
    if (!has_lat || !has_lon || !qiv::gnss::is_valid_lat_lon(lat, lon)) {
        return std::unexpected("Invalid or missing coordinates in IP geolocation JSON");
    }

    std::string label = city;
    if (!country.empty()) {
        if (!label.empty()) {
            label += ", ";
        }
        label += country;
    }
    if (label.empty()) {
        label = "Approximate IP Location";
    }
    return IpGeoResult{lat, lon, std::move(label)};
}

} // namespace qiv::app

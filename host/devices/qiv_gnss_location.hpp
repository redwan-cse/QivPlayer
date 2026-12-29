// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_gnss_abi.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::gnss {

struct CityPreset {
    std::string_view id;
    std::string_view label;
    double latitude_deg;
    double longitude_deg;
    double altitude_m;
};

struct GnssWaypoint {
    double latitude_deg = 0.0;
    double longitude_deg = 0.0;
    double altitude_m = 0.0;
};

struct GnssRouteSample {
    GnssWaypoint point{};
    float speed_mps = 0.0f;
    float bearing_deg = 0.0f;
};

inline constexpr size_t kMaxGpxBytes = 4u * 1024u * 1024u;
inline constexpr size_t kMaxGpxWaypoints = 65536u;
inline constexpr double kMinAltitudeMeters = -500.0;
inline constexpr double kMaxAltitudeMeters = 50000.0;
inline constexpr double kMinGpxSpeedMps = 0.1;
inline constexpr double kMaxGpxSpeedMps = 300.0;

inline constexpr std::array<CityPreset, 8> kCityPresets = {{
    {"san_francisco", "San Francisco, US", 37.7749, -122.4194, 16.0},
    {"new_york", "New York, US", 40.7128, -74.0060, 10.0},
    {"london", "London, UK", 51.5074, -0.1278, 11.0},
    {"tokyo", "Tokyo, JP", 35.6762, 139.6503, 40.0},
    {"singapore", "Singapore, SG", 1.3521, 103.8198, 15.0},
    {"dhaka", "Dhaka, BD", 23.8103, 90.4125, 4.0},
    {"sydney", "Sydney, AU", -33.8688, 151.2093, 19.0},
    {"berlin", "Berlin, DE", 52.5200, 13.4050, 34.0},
}};

[[nodiscard]] inline std::span<const CityPreset> city_presets() noexcept {
    return kCityPresets;
}

[[nodiscard]] inline const CityPreset* find_city_preset(std::string_view id) noexcept {
    for (const auto& preset : kCityPresets) {
        if (preset.id == id) {
            return &preset;
        }
    }
    return nullptr;
}

[[nodiscard]] inline bool is_valid_lat_lon(double lat, double lon) noexcept {
    return std::isfinite(lat) && std::isfinite(lon) &&
           lat >= -90.0 && lat <= 90.0 &&
           lon >= -180.0 && lon <= 180.0;
}

[[nodiscard]] inline uint32_t clamp_gnss_interval_ms(uint32_t raw_ms) noexcept {
    if (raw_ms < QIV_GNSS_MIN_INTERVAL_MS) {
        return QIV_GNSS_MIN_INTERVAL_MS;
    }
    if (raw_ms > QIV_GNSS_MAX_INTERVAL_MS) {
        return QIV_GNSS_MAX_INTERVAL_MS;
    }
    return raw_ms;
}

[[nodiscard]] inline QivGnssFix sanitize_gnss_fix(const QivGnssFix& raw) noexcept {
    QivGnssFix out = raw;
    if (!is_valid_lat_lon(out.latitude_deg, out.longitude_deg)) {
        out.flags &= ~(QIV_GNSS_FIX_VALID | QIV_GNSS_FIX_HAS_LAT_LONG);
        out.latitude_deg = 0.0;
        out.longitude_deg = 0.0;
    }

    if (!std::isfinite(out.altitude_m)) {
        out.altitude_m = 0.0;
        out.flags &= ~QIV_GNSS_FIX_HAS_ALTITUDE;
    } else {
        out.altitude_m = std::clamp(out.altitude_m, kMinAltitudeMeters, kMaxAltitudeMeters);
    }

    if (!std::isfinite(out.speed_mps) || out.speed_mps < 0.0f) {
        out.speed_mps = 0.0f;
        out.flags &= ~QIV_GNSS_FIX_HAS_SPEED;
    } else if (out.speed_mps > 1000.0f) {
        out.speed_mps = 1000.0f;
    }

    if (!std::isfinite(out.bearing_deg)) {
        out.bearing_deg = 0.0f;
        out.flags &= ~QIV_GNSS_FIX_HAS_BEARING;
    } else {
        float b = std::fmod(out.bearing_deg, 360.0f);
        if (b < 0.0f) {
            b += 360.0f;
        }
        if (b >= 360.0f) {
            b = 0.0f;
        }
        out.bearing_deg = b;
    }

    auto sanitize_acc = [&](float& val, uint32_t flag_bit, float fallback) noexcept {
        if (!std::isfinite(val) || val <= 0.0f) {
            val = fallback;
            out.flags &= ~flag_bit;
        } else if (val > 10000.0f) {
            val = 10000.0f;
        }
    };
    sanitize_acc(out.horizontal_accuracy_m, QIV_GNSS_FIX_HAS_HORIZONTAL_ACCURACY, 5.0f);
    sanitize_acc(out.vertical_accuracy_m, QIV_GNSS_FIX_HAS_VERTICAL_ACCURACY, 8.0f);
    sanitize_acc(out.speed_accuracy_mps, QIV_GNSS_FIX_HAS_SPEED_ACCURACY, 0.5f);
    sanitize_acc(out.bearing_accuracy_deg, QIV_GNSS_FIX_HAS_BEARING_ACCURACY, 5.0f);

    if (out.sv_used_count > 16u) {
        out.sv_used_count = 16u;
    }
    out.reserved0 = 0u;
    return out;
}

namespace detail {

[[nodiscard]] inline std::string_view trim_ws(std::string_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1u);
    }
    return sv;
}

[[nodiscard]] inline bool parse_finite_double(std::string_view sv, double& out) noexcept {
    sv = trim_ws(sv);
    if (sv.empty() || sv.size() > 64u) {
        return false;
    }
    double val = 0.0;
    const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size() || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

[[nodiscard]] inline bool is_ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] inline bool is_attr_boundary(char c) noexcept {
    return is_ascii_space(c) || c == '<';
}

[[nodiscard]] inline bool extract_xml_attr(
    std::string_view tag,
    std::string_view name,
    std::string_view& out_val) noexcept {
    if (name.empty()) {
        return false;
    }
    size_t pos = tag.find(name);
    while (pos != std::string_view::npos) {
        const bool start_ok = (pos == 0u) || is_attr_boundary(tag[pos - 1u]);
        size_t i = pos + name.size();
        if (start_ok) {
            while (i < tag.size() && is_ascii_space(tag[i])) {
                ++i;
            }
            if (i < tag.size() && tag[i] == '=') {
                ++i;
                while (i < tag.size() && is_ascii_space(tag[i])) {
                    ++i;
                }
                if (i < tag.size() && (tag[i] == '"' || tag[i] == '\'')) {
                    const char quote = tag[i++];
                    const size_t end_q = tag.find(quote, i);
                    if (end_q == std::string_view::npos) {
                        return false;
                    }
                    out_val = tag.substr(i, end_q - i);
                    return true;
                }
            }
        }
        pos = tag.find(name, pos + 1u);
    }
    return false;
}

[[nodiscard]] inline bool contains_case_insensitive(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) {
        return false;
    }
    auto lower = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (size_t i = 0u; i + needle.size() <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0u; j < needle.size(); ++j) {
            if (lower(hay[i + j]) != lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline double deg_to_rad(double deg) noexcept {
    return deg * 0.017453292519943295769;
}

[[nodiscard]] inline double rad_to_deg(double rad) noexcept {
    return rad * 57.295779513082320877;
}

[[nodiscard]] inline double haversine_meters(const GnssWaypoint& a, const GnssWaypoint& b) noexcept {
    constexpr double kEarthRadiusM = 6371000.0;
    const double lat1 = deg_to_rad(a.latitude_deg);
    const double lat2 = deg_to_rad(b.latitude_deg);
    const double dlat = lat2 - lat1;
    const double dlon = deg_to_rad(b.longitude_deg - a.longitude_deg);
    const double s1 = std::sin(dlat * 0.5);
    const double s2 = std::sin(dlon * 0.5);
    const double h = s1 * s1 + std::cos(lat1) * std::cos(lat2) * s2 * s2;
    const double c = 2.0 * std::atan2(std::sqrt(std::clamp(h, 0.0, 1.0)), std::sqrt(std::clamp(1.0 - h, 0.0, 1.0)));
    return kEarthRadiusM * c;
}

[[nodiscard]] inline float initial_bearing_deg(const GnssWaypoint& a, const GnssWaypoint& b) noexcept {
    const double lat1 = deg_to_rad(a.latitude_deg);
    const double lat2 = deg_to_rad(b.latitude_deg);
    const double dlon = deg_to_rad(b.longitude_deg - a.longitude_deg);
    const double y = std::sin(dlon) * std::cos(lat2);
    const double x = std::cos(lat1) * std::sin(lat2) - std::sin(lat1) * std::cos(lat2) * std::cos(dlon);
    double brg = rad_to_deg(std::atan2(y, x));
    brg = std::fmod(brg + 360.0, 360.0);
    if (!std::isfinite(brg) || brg >= 360.0) {
        brg = 0.0;
    }
    return static_cast<float>(brg);
}

struct UtcCalendar {
    int year = 1970;
    unsigned month = 1u;
    unsigned day = 1u;
    unsigned hour = 0u;
    unsigned minute = 0u;
    unsigned second = 0u;
    unsigned millis = 0u;
};

[[nodiscard]] inline UtcCalendar utc_from_epoch_ms(int64_t epoch_ms) noexcept {
    UtcCalendar cal{};
    if (epoch_ms < 0) {
        epoch_ms = 0;
    }
    const int64_t total_sec = epoch_ms / 1000;
    cal.millis = static_cast<unsigned>(epoch_ms % 1000);
    const int64_t days = total_sec / 86400;
    const int64_t rem = total_sec % 86400;
    cal.hour = static_cast<unsigned>(rem / 3600);
    cal.minute = static_cast<unsigned>((rem % 3600) / 60);
    cal.second = static_cast<unsigned>(rem % 60);

    // Howard Hinnant civil-from-days algorithm (valid across 1970..9999).
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint64_t doe = static_cast<uint64_t>(z - era * 146097);
    const uint64_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const uint64_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint64_t mp = (5u * doy + 2u) / 153u;
    const uint64_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint64_t m = mp < 10u ? mp + 3u : mp - 9u;
    y += (m <= 2u ? 1 : 0);
    cal.year = static_cast<int>(y);
    cal.month = static_cast<unsigned>(m);
    cal.day = static_cast<unsigned>(d);
    return cal;
}

[[nodiscard]] inline std::string append_nmea_checksum(std::string_view body) {
    uint8_t x = 0u;
    for (char c : body) {
        x ^= static_cast<uint8_t>(c);
    }
    char tail[8]{};
    std::snprintf(tail, sizeof(tail), "*%02X\r\n", static_cast<unsigned>(x));
    std::string out;
    out.reserve(body.size() + 7u);
    out.push_back('$');
    out.append(body);
    out.append(tail);
    return out;
}

} // namespace detail

/// Strictly parses GPX 1.0/1.1 `<trkpt>`, `<rtept>`, or `<wpt>` points with optional `<ele>`.
/// Rejects `> 4 MiB` inputs, XML `DOCTYPE`/`ENTITY` declarations, unclosed tags/comments,
/// non-finite or out-of-range coordinates, `> 65,536` points, and empty tracks.
[[nodiscard]] inline std::expected<std::vector<GnssWaypoint>, std::string> parse_gpx_route(
    std::string_view xml_text) {
    if (xml_text.empty()) {
        return std::unexpected("GPX input is empty");
    }
    if (xml_text.size() > kMaxGpxBytes) {
        return std::unexpected("GPX input exceeds 4 MiB safety limit");
    }
    if (detail::contains_case_insensitive(xml_text, "<!DOCTYPE") ||
        detail::contains_case_insensitive(xml_text, "<!ENTITY")) {
        return std::unexpected("GPX XML DOCTYPE/ENTITY declarations are forbidden");
    }

    // Strip XML comments cleanly; reject unclosed comments.
    std::string clean;
    clean.reserve(xml_text.size());
    size_t pos = 0u;
    while (pos < xml_text.size()) {
        const size_t c0 = xml_text.find("<!--", pos);
        if (c0 == std::string_view::npos) {
            clean.append(xml_text.substr(pos));
            break;
        }
        clean.append(xml_text.substr(pos, c0 - pos));
        const size_t c1 = xml_text.find("-->", c0 + 4u);
        if (c1 == std::string_view::npos) {
            return std::unexpected("GPX contains unclosed XML comment");
        }
        pos = c1 + 3u;
    }

    const std::string_view sv(clean);
    std::vector<GnssWaypoint> pts;
    size_t scan = 0u;
    while (scan < sv.size()) {
        const size_t lt = sv.find('<', scan);
        if (lt == std::string_view::npos) {
            break;
        }
        const size_t gt = sv.find('>', lt + 1u);
        if (gt == std::string_view::npos) {
            return std::unexpected("GPX contains truncated/unclosed XML tag");
        }
        const std::string_view tag = sv.substr(lt, gt - lt + 1u);
        std::string_view pt_kind;
        for (const std::string_view cand : {"trkpt", "rtept", "wpt"}) {
            if (tag.size() > 1u + cand.size() &&
                tag.substr(1u, cand.size()) == cand &&
                (detail::is_ascii_space(tag[1u + cand.size()]) ||
                 tag[1u + cand.size()] == '/' || tag[1u + cand.size()] == '>')) {
                pt_kind = cand;
                break;
            }
        }
        if (pt_kind.empty()) {
            scan = gt + 1u;
            continue;
        }

        std::string_view lat_sv;
        std::string_view lon_sv;
        if (!detail::extract_xml_attr(tag, "lat", lat_sv) ||
            !detail::extract_xml_attr(tag, "lon", lon_sv)) {
            return std::unexpected("GPX point missing lat or lon attribute");
        }
        double lat = 0.0;
        double lon = 0.0;
        if (!detail::parse_finite_double(lat_sv, lat) ||
            !detail::parse_finite_double(lon_sv, lon) ||
            !is_valid_lat_lon(lat, lon)) {
            return std::unexpected("GPX point has invalid or out-of-range lat/lon");
        }

        double alt = 0.0;
        const bool self_closing = (tag.size() >= 2u && tag[tag.size() - 2u] == '/');
        size_t next_scan = gt + 1u;
        if (!self_closing) {
            const std::string close_tag = "</" + std::string(pt_kind) + ">";
            const size_t end_pt = sv.find(close_tag, gt + 1u);
            if (end_pt == std::string_view::npos) {
                return std::unexpected("GPX point missing closing tag");
            }
            const std::string_view inner = sv.substr(gt + 1u, end_pt - (gt + 1u));
            const size_t e0 = inner.find("<ele>");
            if (e0 != std::string_view::npos) {
                const size_t e1 = inner.find("</ele>", e0 + 5u);
                if (e1 == std::string_view::npos) {
                    return std::unexpected("GPX <ele> tag is unclosed");
                }
                double parsed_alt = 0.0;
                if (!detail::parse_finite_double(inner.substr(e0 + 5u, e1 - (e0 + 5u)), parsed_alt)) {
                    return std::unexpected("GPX <ele> value is non-finite");
                }
                alt = std::clamp(parsed_alt, kMinAltitudeMeters, kMaxAltitudeMeters);
            }
            next_scan = end_pt + close_tag.size();
        }

        if (pts.size() >= kMaxGpxWaypoints) {
            return std::unexpected("GPX exceeds maximum 65,536 waypoints");
        }
        pts.push_back(GnssWaypoint{lat, lon, alt});
        scan = next_scan;
    }

    if (pts.empty()) {
        return std::unexpected("GPX contains no valid track, route, or waypoint entries");
    }
    return pts;
}

/// Samples a GPX route at `elapsed_sec` moving at `speed_mps`, returning interpolated
/// coordinates, instantaneous speed, and forward bearing in `[0, 360)`.
[[nodiscard]] inline GnssRouteSample sample_gpx_route(
    std::span<const GnssWaypoint> route,
    double elapsed_sec,
    double speed_mps,
    bool loop) noexcept {
    GnssRouteSample out{};
    if (route.empty()) {
        return out;
    }
    if (route.size() == 1u) {
        out.point = route.front();
        return out;
    }
    if (!std::isfinite(elapsed_sec) || elapsed_sec <= 0.0) {
        out.point = route.front();
        out.bearing_deg = detail::initial_bearing_deg(route[0], route[1]);
        return out;
    }
    if (!std::isfinite(speed_mps) || speed_mps <= 0.0) {
        out.point = route.front();
        out.bearing_deg = detail::initial_bearing_deg(route[0], route[1]);
        return out;
    }
    const double clamped_speed = std::clamp(speed_mps, kMinGpxSpeedMps, kMaxGpxSpeedMps);

    double total_dist = 0.0;
    for (size_t i = 0u; i + 1u < route.size(); ++i) {
        total_dist += detail::haversine_meters(route[i], route[i + 1u]);
    }
    if (total_dist <= 1e-6) {
        out.point = route.front();
        return out;
    }

    double target_dist = elapsed_sec * clamped_speed;
    if (loop) {
        if (!std::isfinite(target_dist)) {
            const double period_s = total_dist / clamped_speed;
            const double rem_s = (std::isfinite(period_s) && period_s > 0.0)
                ? std::fmod(elapsed_sec, period_s)
                : 0.0;
            target_dist = std::isfinite(rem_s) ? (rem_s * clamped_speed) : 0.0;
        }
        target_dist = std::isfinite(target_dist) ? std::fmod(target_dist, total_dist) : 0.0;
        if (!std::isfinite(target_dist)) {
            target_dist = 0.0;
        } else if (target_dist < 0.0) {
            target_dist += total_dist;
        }
    } else if (!std::isfinite(target_dist) || target_dist >= total_dist) {
        out.point = route.back();
        out.speed_mps = 0.0f;
        out.bearing_deg = detail::initial_bearing_deg(route[route.size() - 2u], route.back());
        return out;
    }

    double accum = 0.0;
    for (size_t i = 0u; i + 1u < route.size(); ++i) {
        const double seg = detail::haversine_meters(route[i], route[i + 1u]);
        if (seg > 1e-6 && (accum + seg >= target_dist || i + 2u == route.size())) {
            const double raw_frac = (target_dist - accum) / seg;
            const double frac = std::isfinite(raw_frac) ? std::clamp(raw_frac, 0.0, 1.0) : 0.0;
            out.point.latitude_deg = route[i].latitude_deg + frac * (route[i + 1u].latitude_deg - route[i].latitude_deg);
            out.point.longitude_deg = route[i].longitude_deg + frac * (route[i + 1u].longitude_deg - route[i].longitude_deg);
            out.point.altitude_m = route[i].altitude_m + frac * (route[i + 1u].altitude_m - route[i].altitude_m);
            out.speed_mps = static_cast<float>(clamped_speed);
            out.bearing_deg = detail::initial_bearing_deg(route[i], route[i + 1u]);
            return out;
        }
        accum += seg;
    }

    out.point = route.back();
    return out;
}

[[nodiscard]] inline std::string format_nmea_gpgga(const QivGnssFix& raw_fix) {
    const QivGnssFix fix = sanitize_gnss_fix(raw_fix);
    const auto utc = detail::utc_from_epoch_ms(fix.utc_timestamp_ms);
    const double abs_lat = std::abs(fix.latitude_deg);
    const int lat_deg = static_cast<int>(abs_lat);
    const double lat_min = (abs_lat - static_cast<double>(lat_deg)) * 60.0;
    const char lat_hemi = (fix.latitude_deg >= 0.0) ? 'N' : 'S';

    const double abs_lon = std::abs(fix.longitude_deg);
    const int lon_deg = static_cast<int>(abs_lon);
    const double lon_min = (abs_lon - static_cast<double>(lon_deg)) * 60.0;
    const char lon_hemi = (fix.longitude_deg >= 0.0) ? 'E' : 'W';

    const unsigned fix_qual = ((fix.flags & QIV_GNSS_FIX_VALID) != 0u) ? 1u : 0u;
    const unsigned svs = (fix.sv_used_count > 0u) ? fix.sv_used_count : 8u;

    char body[160]{};
    std::snprintf(
        body, sizeof(body),
        "GPGGA,%02u%02u%02u.%03u,%02d%07.4f,%c,%03d%07.4f,%c,%u,%02u,0.9,%.1f,M,0.0,M,,",
        utc.hour, utc.minute, utc.second, utc.millis,
        lat_deg, lat_min, lat_hemi,
        lon_deg, lon_min, lon_hemi,
        fix_qual, svs, fix.altitude_m);
    return detail::append_nmea_checksum(body);
}

[[nodiscard]] inline std::string format_nmea_gprmc(const QivGnssFix& raw_fix) {
    const QivGnssFix fix = sanitize_gnss_fix(raw_fix);
    const auto utc = detail::utc_from_epoch_ms(fix.utc_timestamp_ms);
    const double abs_lat = std::abs(fix.latitude_deg);
    const int lat_deg = static_cast<int>(abs_lat);
    const double lat_min = (abs_lat - static_cast<double>(lat_deg)) * 60.0;
    const char lat_hemi = (fix.latitude_deg >= 0.0) ? 'N' : 'S';

    const double abs_lon = std::abs(fix.longitude_deg);
    const int lon_deg = static_cast<int>(abs_lon);
    const double lon_min = (abs_lon - static_cast<double>(lon_deg)) * 60.0;
    const char lon_hemi = (fix.longitude_deg >= 0.0) ? 'E' : 'W';

    const char status = ((fix.flags & QIV_GNSS_FIX_VALID) != 0u) ? 'A' : 'V';
    const double knots = static_cast<double>(fix.speed_mps) * 1.9438444924406;

    char body[160]{};
    std::snprintf(
        body, sizeof(body),
        "GPRMC,%02u%02u%02u.%03u,%c,%02d%07.4f,%c,%03d%07.4f,%c,%.2f,%.1f,%02u%02u%02d,,,A",
        utc.hour, utc.minute, utc.second, utc.millis, status,
        lat_deg, lat_min, lat_hemi,
        lon_deg, lon_min, lon_hemi,
        knots, static_cast<double>(fix.bearing_deg),
        utc.day, utc.month, utc.year % 100);
    return detail::append_nmea_checksum(body);
}

} // namespace qiv::gnss

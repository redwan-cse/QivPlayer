// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "devices/qiv_gnss_location.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr) {
        return 0;
    }

    // 1. Fuzz GPX XML route parser and route sampler on arbitrary bytes.
    const std::string_view sv(reinterpret_cast<const char*>(data), size);
    const auto route = qiv::gnss::parse_gpx_route(sv);
    if (route.has_value()) {
        for (const auto& pt : *route) {
            if (!qiv::gnss::is_valid_lat_lon(pt.latitude_deg, pt.longitude_deg)) {
                __builtin_trap();
            }
            if (!std::isfinite(pt.altitude_m) ||
                pt.altitude_m < qiv::gnss::kMinAltitudeMeters ||
                pt.altitude_m > qiv::gnss::kMaxAltitudeMeters) {
                __builtin_trap();
            }
        }
        double elapsed = 1.0;
        double speed = 10.0;
        if (size >= 2u * sizeof(double)) {
            std::memcpy(&elapsed, data, sizeof(double));
            std::memcpy(&speed, data + sizeof(double), sizeof(double));
        } else if (size >= 2u) {
            elapsed = static_cast<double>(data[0]) * 3.5;
            speed = static_cast<double>(data[1]) * 0.5;
        }
        for (const bool loop : {false, true}) {
            const auto sample = qiv::gnss::sample_gpx_route(*route, elapsed, speed, loop);
            if (!qiv::gnss::is_valid_lat_lon(sample.point.latitude_deg, sample.point.longitude_deg) ||
                !std::isfinite(sample.point.altitude_m) ||
                !std::isfinite(sample.speed_mps) ||
                !std::isfinite(sample.bearing_deg)) {
                __builtin_trap();
            }
        }
    }

    // 2. Fuzz wire QivGnssFix sanitization, interval clamping, and NMEA formatting.
    if (size >= sizeof(QivGnssFix)) {
        QivGnssFix raw{};
        std::memcpy(&raw, data, sizeof(raw));
        const QivGnssFix clean = qiv::gnss::sanitize_gnss_fix(raw);
        if ((clean.flags & QIV_GNSS_FIX_VALID) != 0u) {
            if (!qiv::gnss::is_valid_lat_lon(clean.latitude_deg, clean.longitude_deg)) {
                __builtin_trap();
            }
        }
        const uint32_t clamped = qiv::gnss::clamp_gnss_interval_ms(raw.fix_seq);
        if (clamped < QIV_GNSS_MIN_INTERVAL_MS || clamped > QIV_GNSS_MAX_INTERVAL_MS) {
            __builtin_trap();
        }
        const auto gga = qiv::gnss::format_nmea_gpgga(clean);
        const auto rmc = qiv::gnss::format_nmea_gprmc(clean);
        if (gga.empty() || rmc.empty() || gga.front() != '$' || rmc.front() != '$') {
            __builtin_trap();
        }
    }

    return 0;
}

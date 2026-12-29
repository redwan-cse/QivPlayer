// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include <qiv/abi/qiv_gnss_abi.h>
#include "devices/qiv_gnss_location.hpp"
#include "vmm/qiv_bus.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {

bool verify_nmea_checksum(std::string_view sentence) {
    if (sentence.size() < 6u || sentence.front() != '$') {
        return false;
    }
    const size_t star = sentence.find('*');
    if (star == std::string_view::npos || star + 3u > sentence.size()) {
        return false;
    }
    uint8_t x = 0u;
    for (size_t i = 1u; i < star; ++i) {
        x ^= static_cast<uint8_t>(sentence[i]);
    }
    auto hex_nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return -1;
    };
    const int hi = hex_nibble(sentence[star + 1u]);
    const int lo = hex_nibble(sentence[star + 2u]);
    if (hi < 0 || lo < 0) {
        return false;
    }
    return static_cast<uint8_t>((hi << 4) | lo) == x;
}

} // namespace

TEST_CASE("Phase 7B.2 GNSS ABI: QIV_DEV_GNSS slot, struct sizes, and QivBus aperture", "[phase7b][gnss]") {
    REQUIRE(static_cast<uint32_t>(QIV_DEV_GNSS) == 8u);
    REQUIRE(QIV_GNSS_MAGIC == 0x51474E53u);
    REQUIRE(QIV_GNSS_VERSION == 1u);
    REQUIRE(QIV_GNSS_RING_SIZE == 4096u);
    REQUIRE(QIV_GNSS_AUX_SIZE == 4096u);
    REQUIRE(QIV_GNSS_MIN_INTERVAL_MS == 200u);
    REQUIRE(QIV_GNSS_MAX_INTERVAL_MS == 60000u);
    REQUIRE(QIV_GNSS_DEFAULT_INTERVAL_MS == 1000u);

    REQUIRE(sizeof(QivGnssStartParams) == 16u);
    REQUIRE(sizeof(QivGnssFix) == 80u);
    REQUIRE(sizeof(QivGnssWaitReq) == 88u);
    REQUIRE(sizeof(QivGnssControlPage) == 4096u);

    // Existing devices (~3 MiB + camera 4.15 MiB) + GNSS (8 KiB) must fit cleanly below kRingsLimitGpa.
    constexpr uint64_t kExistingRingsOverhead = 0x300000ULL + QIV_CAMERA_RING_TOTAL_SIZE + QIV_CAMERA_AUX_SIZE;
    REQUIRE((qiv::vmm::QivBus::kRingsLimitGpa - QIV_GPA_RINGS_BASE) >=
            (kExistingRingsOverhead + QIV_GNSS_RING_SIZE + QIV_GNSS_AUX_SIZE));
}

TEST_CASE("Phase 7B.2 GNSS location presets, interval clamping, fix sanitization, and NMEA", "[phase7b][gnss]") {
    const auto presets = qiv::gnss::city_presets();
    REQUIRE(presets.size() >= 8u);
    const auto* sf = qiv::gnss::find_city_preset("san_francisco");
    REQUIRE(sf != nullptr);
    REQUIRE(std::abs(sf->latitude_deg - 37.7749) < 0.0001);
    REQUIRE(std::abs(sf->longitude_deg - (-122.4194)) < 0.0001);
    REQUIRE(qiv::gnss::find_city_preset("nonexistent_city") == nullptr);

    // Review Focus #2: hostile guest min_interval_ms clamped safely to [200, 60000].
    REQUIRE(qiv::gnss::clamp_gnss_interval_ms(0u) == 200u);
    REQUIRE(qiv::gnss::clamp_gnss_interval_ms(50u) == 200u);
    REQUIRE(qiv::gnss::clamp_gnss_interval_ms(1000u) == 1000u);
    REQUIRE(qiv::gnss::clamp_gnss_interval_ms(std::numeric_limits<uint32_t>::max()) == 60000u);

    // Valid fix passes sanitization cleanly.
    QivGnssFix valid{};
    valid.fix_seq = 2u;
    valid.flags = QIV_GNSS_FIX_VALID | QIV_GNSS_FIX_HAS_LAT_LONG | QIV_GNSS_FIX_HAS_ALTITUDE |
                  QIV_GNSS_FIX_HAS_SPEED | QIV_GNSS_FIX_HAS_BEARING | QIV_GNSS_FIX_HAS_HORIZONTAL_ACCURACY;
    valid.latitude_deg = 35.6762;
    valid.longitude_deg = 139.6503;
    valid.altitude_m = 40.0;
    valid.speed_mps = 3.5f;
    valid.bearing_deg = 90.0f;
    valid.horizontal_accuracy_m = 4.2f;
    valid.vertical_accuracy_m = 6.0f;
    valid.utc_timestamp_ms = 1735459200000LL;
    valid.sv_used_count = 8u;
    const QivGnssFix clean = qiv::gnss::sanitize_gnss_fix(valid);
    REQUIRE((clean.flags & QIV_GNSS_FIX_VALID) != 0u);
    REQUIRE(std::abs(clean.latitude_deg - 35.6762) < 1e-6);
    REQUIRE(std::abs(clean.longitude_deg - 139.6503) < 1e-6);

    // Non-finite or out-of-range coordinates fail closed (QIV_GNSS_FIX_VALID cleared).
    QivGnssFix bad_nan = valid;
    bad_nan.latitude_deg = std::numeric_limits<double>::quiet_NaN();
    REQUIRE((qiv::gnss::sanitize_gnss_fix(bad_nan).flags & QIV_GNSS_FIX_VALID) == 0u);

    QivGnssFix bad_range = valid;
    bad_range.longitude_deg = -181.5;
    REQUIRE((qiv::gnss::sanitize_gnss_fix(bad_range).flags & QIV_GNSS_FIX_VALID) == 0u);

    // Checksummed NMEA sentences.
    const std::string gga = qiv::gnss::format_nmea_gpgga(clean);
    const std::string rmc = qiv::gnss::format_nmea_gprmc(clean);
    REQUIRE(gga.starts_with("$GPGGA,"));
    REQUIRE(rmc.starts_with("$GPRMC,"));
    REQUIRE(verify_nmea_checksum(gga));
    REQUIRE(verify_nmea_checksum(rmc));
}

TEST_CASE("Phase 7B.2 GNSS GPX parser handles valid tracks, interpolation, and hostile inputs", "[phase7b][gnss]") {
    const std::string valid_gpx =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
        "<gpx version=\"1.1\" creator=\"QivPlayer\">\r\n"
        "  <trk><trkseg>\r\n"
        "    <trkpt lat=\"37.7749\" lon=\"-122.4194\"><ele>16.0</ele></trkpt>\r\n"
        "    <trkpt lon='-122.4094' lat='37.7749'><ele>26.0</ele></trkpt>\r\n"
        "  </trkseg></trk>\r\n"
        "</gpx>\r\n";
    const auto parsed = qiv::gnss::parse_gpx_route(valid_gpx);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 2u);
    REQUIRE(std::abs((*parsed)[0].latitude_deg - 37.7749) < 1e-6);
    REQUIRE(std::abs((*parsed)[0].longitude_deg - (-122.4194)) < 1e-6);
    REQUIRE(std::abs((*parsed)[0].altitude_m - 16.0) < 1e-6);
    REQUIRE(std::abs((*parsed)[1].longitude_deg - (-122.4094)) < 1e-6);
    REQUIRE(std::abs((*parsed)[1].altitude_m - 26.0) < 1e-6);

    // Route interpolation: distance between (-122.4194, 37.7749) and (-122.4094, 37.7749) is ~880 m due East (~90 deg).
    const auto s0 = qiv::gnss::sample_gpx_route(*parsed, 0.0, 10.0, false);
    REQUIRE(std::abs(s0.point.longitude_deg - (-122.4194)) < 1e-5);
    const auto smid = qiv::gnss::sample_gpx_route(*parsed, 44.0, 10.0, false);
    REQUIRE(smid.point.longitude_deg > -122.4194);
    REQUIRE(smid.point.longitude_deg < -122.4094);
    REQUIRE(smid.bearing_deg > 80.0f);
    REQUIRE(smid.bearing_deg < 100.0f);
    REQUIRE(smid.speed_mps > 9.0f);

    // Clamp at end when loop == false; wrap around when loop == true.
    const auto send = qiv::gnss::sample_gpx_route(*parsed, 5000.0, 10.0, false);
    REQUIRE(std::abs(send.point.longitude_deg - (-122.4094)) < 1e-5);
    REQUIRE(send.speed_mps == 0.0f);
    const auto swrap = qiv::gnss::sample_gpx_route(*parsed, 5000.0, 10.0, true);
    REQUIRE(swrap.point.longitude_deg >= -122.4195);
    REQUIRE(swrap.point.longitude_deg <= -122.4093);

    // Review Focus #1: hostile GPX inputs fail closed cleanly.
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route("").has_value());
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route("<gpx></gpx>").has_value());
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route(
        "<gpx><trkpt lat=\"95.0\" lon=\"0.0\"/></gpx>").has_value());
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route(
        "<gpx><trkpt lat=\"NaN\" lon=\"-122.0\"/></gpx>").has_value());
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route(
        "<gpx><trkpt lat=\"inf\" lon=\"-122.0\"/></gpx>").has_value());
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route(
        "<!DOCTYPE lolz [<!ENTITY lol \"lol\">]><gpx><trkpt lat=\"1.0\" lon=\"2.0\"/></gpx>").has_value());
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route(
        "<gpx><trkpt lat=\"37.0\" lon=\"-122.0\"").has_value());
    // Oversized GPX (> 4 MiB) rejected before scanning.
    const std::string huge(qiv::gnss::kMaxGpxBytes + 1u, ' ');
    REQUIRE_FALSE(qiv::gnss::parse_gpx_route(huge).has_value());
}

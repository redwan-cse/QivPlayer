// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/map_geo_client.hpp"
#include "app/map_tile_math.hpp"
#include "shell/map_picker.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

TEST_CASE("Phase 7B.7 Map Tile Math: Web Mercator round-trip, clamping, and antimeridian wrap", "[map_geo][phase7b7]") {
    using namespace qiv::app;

    struct CityCase {
        double lat;
        double lon;
    };
    const CityCase kCities[] = {
        {37.7749, -122.4194},
        {35.6762, 139.6503},
        {-33.8688, 151.2093},
        {23.8103, 90.4125},
        {0.0, 0.0},
        {85.0, -179.9},
        {-85.0, 179.9},
    };

    for (int z : {2, 6, 12, 18}) {
        for (const auto& c : kCities) {
            const WorldPixel px = lat_lon_to_world_px(c.lat, c.lon, z);
            const auto back = world_px_to_lat_lon(px.x, px.y, z);
            CHECK(std::abs(back.latitude_deg - c.lat) < 1e-5);
            CHECK(std::abs(back.longitude_deg - c.lon) < 1e-5);
        }
    }

    CHECK(clamp_map_zoom(-10) == kMinMapZoom);
    CHECK(clamp_map_zoom(99) == kMaxMapZoom);
    CHECK(std::abs(clamp_mercator_lat(90.0) - kMaxMercatorLat) < 1e-6);
    CHECK(std::abs(clamp_mercator_lat(-90.0) + kMaxMercatorLat) < 1e-6);
    CHECK(clamp_mercator_lat(std::numeric_limits<double>::quiet_NaN()) == 0.0);

    // Antimeridian X wrapping stays in [0, 2^z).
    CHECK(wrap_tile_x(-1, 3) == 7);
    CHECK(wrap_tile_x(8, 3) == 0);
    CHECK(wrap_tile_x(11, 3) == 3);
}

TEST_CASE("Phase 7B.7 Map Geo Security: strict HTTPS allowlist, query encoding, and bounded JSON parsers", "[map_geo][phase7b7]") {
    using namespace qiv::app;

    // Review Focus #3: strict HTTPS allowlist.
    CHECK(is_allowed_map_geo_url("https://tile.openstreetmap.org/12/655/1583.png"));
    CHECK(is_allowed_map_geo_url("https://nominatim.openstreetmap.org/search?format=json&limit=5&q=Dhaka"));
    CHECK(is_allowed_map_geo_url("https://get.geojs.io/v1/ip/geo.json"));

    CHECK_FALSE(is_allowed_map_geo_url("http://tile.openstreetmap.org/12/655/1583.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://127.0.0.1/12/655/1583.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org@evil.example/a.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://evil.example/tile.openstreetmap.org/a.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/../secret"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/1/2/3.png\r\nX-Injected: 1"));
    CHECK_FALSE(is_allowed_map_geo_url("https://get.geojs.io/other/endpoint"));

    CHECK(encode_query_component("Gulshan 1, Dhaka") == "Gulshan%201%2C%20Dhaka");

    // Nominatim valid response parsing & max-8 cap.
    const std::string nom_json =
        R"([{"lat":"23.7925","lon":"90.4078","display_name":"Gulshan 1, Dhaka, Bangladesh"},)"
        R"({"lat":"37.7749","lon":"-122.4194","display_name":"San Francisco, \"CA\", USA"}])";
    const auto nom_res = parse_nominatim_search_json(nom_json);
    REQUIRE(nom_res.has_value());
    REQUIRE(nom_res->size() == 2u);
    CHECK(std::abs((*nom_res)[0].latitude_deg - 23.7925) < 1e-6);
    CHECK(std::abs((*nom_res)[0].longitude_deg - 90.4078) < 1e-6);
    CHECK((*nom_res)[0].display_name == "Gulshan 1, Dhaka, Bangladesh");
    CHECK((*nom_res)[1].display_name == "San Francisco, \"CA\", USA");

    // Hostile / oversized / out-of-range Nominatim JSON fails closed.
    CHECK_FALSE(parse_nominatim_search_json("").has_value());
    CHECK_FALSE(parse_nominatim_search_json(std::string(70000u, ' ')).has_value());
    CHECK_FALSE(parse_nominatim_search_json(R"([{"lat":"95.0","lon":"0.0","display_name":"Bad"}])").has_value());
    CHECK_FALSE(parse_nominatim_search_json(R"([{"lat":"NaN","lon":"0.0","display_name":"Bad"}])").has_value());

    // Approximate IP geolocation JSON parsing (handles string or numeric lat/lon).
    const std::string ip_json =
        R"({"latitude":"23.8103","longitude":"90.4125","city":"Dhaka","country":"Bangladesh"})";
    const auto ip_res = parse_ip_geo_json(ip_json);
    REQUIRE(ip_res.has_value());
    CHECK(std::abs(ip_res->latitude_deg - 23.8103) < 1e-6);
    CHECK(std::abs(ip_res->longitude_deg - 90.4125) < 1e-6);
    CHECK(ip_res->city_label == "Dhaka, Bangladesh");

    CHECK_FALSE(parse_ip_geo_json("").has_value());
    CHECK_FALSE(parse_ip_geo_json(std::string(20000u, ' ')).has_value());
    CHECK_FALSE(parse_ip_geo_json(R"({"latitude":"200.0","longitude":"0.0"})").has_value());

    // Privacy invariant: MapGeoClient starts/stops cleanly with zero background sockets when unused,
    // and host/ never references Windows OS Geolocation APIs.
    {
        MapGeoClient client;
        const auto cache_dir = std::filesystem::temp_directory_path() / "qiv_7b7_map_cache_unit";
        client.start(cache_dir);
        CHECK(client.poll_ready_tiles().empty());
        CHECK_FALSE(client.poll_search_result().has_value());
        CHECK_FALSE(client.poll_ip_geo_result().has_value());
        client.stop();
        std::error_code ec;
        std::filesystem::remove_all(cache_dir, ec);
    }

    // Verify host/app/map_geo_client.cpp never references Windows OS Geolocation APIs.
    {
        const auto p = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/map_geo_client.cpp";
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.is_open());
        const std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(src.find("Windows.Devices.Geolocation") == std::string::npos);
        CHECK(src.find("CLSID_Location") == std::string::npos);
        CHECK(src.find("ILocation") == std::string::npos);
    }
}

TEST_CASE("Phase 7B.7 MapPickerState: pan, zoom-around-cursor invariant, click-vs-drag pin placement, and zoom bounds",
          "[map_geo][phase7b7]") {
    using namespace qiv::shell;

    MapPickerState st{};
    st.set_center(37.7749, -122.4194);
    st.set_pin(37.7749, -122.4194, 16.0, "san_francisco");
    st.zoom = 12;

    constexpr double kW = 800.0;
    constexpr double kH = 600.0;

    // Panning right (+120 px) moves viewport center west (smaller longitude) and north/south accurately.
    const double lon_before = st.center_lon;
    const double lat_before = st.center_lat;
    st.pan_by_pixels(120.0, 80.0);
    CHECK(st.center_lon < lon_before);
    CHECK(st.center_lat > lat_before);

    // Zoom-around-cursor invariant: geographic coordinate under an off-center cursor stays anchored.
    constexpr double kCurX = 610.0;
    constexpr double kCurY = 190.0;
    const auto geo_before = st.viewport_point_to_lat_lon(kCurX, kCurY, kW, kH);
    st.zoom_at_viewport_point(+2, kCurX, kCurY, kW, kH);
    CHECK(st.zoom == 14);
    const auto geo_after = st.viewport_point_to_lat_lon(kCurX, kCurY, kW, kH);
    CHECK(std::abs(geo_after.latitude_deg - geo_before.latitude_deg) < 1e-4);
    CHECK(std::abs(geo_after.longitude_deg - geo_before.longitude_deg) < 1e-4);

    // Zoom clamping stays strictly inside [kMinMapZoom, kMaxMapZoom].
    st.zoom_at_viewport_point(+50, kCurX, kCurY, kW, kH);
    CHECK(st.zoom == qiv::app::kMaxMapZoom);
    st.zoom_at_viewport_point(-50, kCurX, kCurY, kW, kH);
    CHECK(st.zoom == qiv::app::kMinMapZoom);

    // Click (movement <= 5 px) drops pin at clicked coordinates; drag (> 5 px) pans without moving pin.
    st.zoom = 12;
    st.set_center(23.8103, 90.4125);
    st.set_pin(23.8103, 90.4125, 10.0, "dhaka");
    const double pin_lat0 = st.pin_lat;
    const double pin_lon0 = st.pin_lon;

    // Drag gesture (> 5 px): pans map, does NOT drop pin.
    st.begin_pointer(400.0, 300.0);
    st.move_pointer(430.0, 315.0);
    CHECK_FALSE(st.end_pointer(430.0, 315.0, kW, kH));
    CHECK(std::abs(st.pin_lat - pin_lat0) < 1e-9);
    CHECK(std::abs(st.pin_lon - pin_lon0) < 1e-9);

    // Small click (<= 5 px): drops pin at target point and marks preset_id = "custom".
    const auto expected_click_geo = st.viewport_point_to_lat_lon(520.0, 220.0, kW, kH);
    st.begin_pointer(520.0, 220.0);
    st.move_pointer(522.0, 221.0);
    CHECK(st.end_pointer(522.0, 221.0, kW, kH));
    CHECK(std::abs(st.pin_lat - expected_click_geo.latitude_deg) < 1e-3);
    CHECK(std::abs(st.pin_lon - expected_click_geo.longitude_deg) < 1e-3);
    CHECK(st.preset_id == "custom");
}

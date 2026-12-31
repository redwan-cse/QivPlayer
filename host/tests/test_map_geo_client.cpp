// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/map_geo_client.hpp"
#include "app/map_tile_math.hpp"
#include "shell/map_picker.hpp"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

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

TEST_CASE("Phase 7B.7 MapGeoClient idle pending-work accounting, failed-tile cooldown, and checked TLS 1.2+ policy",
          "[map_geo][phase7b7]") {
    using namespace qiv::app;
    using namespace qiv::shell;

    // 1. MapGeoClient::has_pending_work() must never leak on unstarted/out-of-range/deduplicated/dropped requests.
    {
        MapGeoClient client;
        CHECK_FALSE(client.has_pending_work());
        // Out-of-range and unstarted requests never leak pending state.
        client.request_tile(MapTileKey{2, 0, -1});
        client.request_tile(MapTileKey{2, 0, 0});
        CHECK_FALSE(client.has_pending_work());

        const auto cache_dir = std::filesystem::temp_directory_path() / "qiv_7b7_map_pending_unit";
        std::error_code ec;
        std::filesystem::remove_all(cache_dir, ec);
        // Seed a valid cached PNG for tile (12, 655, 1583) so worker resolves offline without hitting the network.
        const auto tile_path = cache_dir / "12" / "655" / "1583.png";
        std::filesystem::create_directories(tile_path.parent_path(), ec);
        {
            const uint8_t fake_png[16] = {
                0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
                0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
            std::ofstream ofs(tile_path, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(fake_png), sizeof(fake_png));
        }

        client.start(cache_dir);
        CHECK_FALSE(client.has_pending_work());

        // Deduplicated requests for the same cached tile resolve cleanly to has_pending_work() == false.
        const MapTileKey k{12, 655, 1583};
        client.request_tile(k);
        client.request_tile(k);
        client.request_tile(k);

        bool got_tile = false;
        for (int i = 0; i < 100; ++i) {
            auto ready = client.poll_ready_tiles();
            if (!ready.empty()) {
                got_tile = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(got_tile);
        // Drain any failed tiles and verify pending work returns cleanly to false (0% idle CPU gate).
        (void)client.poll_failed_tiles();
        CHECK_FALSE(client.has_pending_work());

        client.stop();
        CHECK_FALSE(client.has_pending_work());
        std::filesystem::remove_all(cache_dir, ec);
    }

    // 2. MapPickerView failed-tile cooldown prevents immediate re-request loops and allows retry after cooldown.
    {
        MapPickerView view;
        const MapTileKey tk{10, 100, 200};
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(view.should_request_tile(tk, t0));

        view.note_tile_failed(tk, std::chrono::seconds(15));
        CHECK_FALSE(view.should_request_tile(tk, t0 + std::chrono::seconds(1)));
        CHECK(view.should_request_tile(tk, t0 + std::chrono::seconds(16)));
    }

    // 3. Checked TLS 1.2+ protocol policy tries TLS 1.2|1.3, falls back to TLS 1.2 alone, and fails closed if both fail.
    {
        constexpr uint32_t kTls12 = 0x0800u;
        constexpr uint32_t kTls13 = 0x2000u;

        // Case A: Both TLS 1.2 | 1.3 supported -> single call, returns true.
        std::vector<uint32_t> masks_a;
        CHECK(enforce_tls12_or_newer_policy(kTls12, kTls13, [&](uint32_t m) {
            masks_a.push_back(m);
            return true;
        }));
        REQUIRE(masks_a.size() == 1u);
        CHECK(masks_a[0] == (kTls12 | kTls13));

        // Case B: Older Windows 10 build rejects TLS 1.3 -> falls back cleanly to TLS 1.2 alone.
        std::vector<uint32_t> masks_b;
        CHECK(enforce_tls12_or_newer_policy(kTls12, kTls13, [&](uint32_t m) {
            masks_b.push_back(m);
            return m == kTls12;
        }));
        REQUIRE(masks_b.size() == 2u);
        CHECK(masks_b[0] == (kTls12 | kTls13));
        CHECK(masks_b[1] == kTls12);

        // Case C: Both fail -> fails closed (returns false).
        std::vector<uint32_t> masks_c;
        CHECK_FALSE(enforce_tls12_or_newer_policy(kTls12, kTls13, [&](uint32_t m) {
            masks_c.push_back(m);
            return false;
        }));
        REQUIRE(masks_c.size() == 2u);
    }

    // 4. Verify production code uses enforce_tls12_or_newer_policy and removed the leaking map_picker_pending_net counter.
    {
        const auto geo_p = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/map_geo_client.cpp";
        std::ifstream ifs(geo_p, std::ios::binary);
        REQUIRE(ifs.is_open());
        const std::string geo_src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(geo_src.find("enforce_tls12_or_newer_policy") != std::string::npos);
        CHECK(geo_src.find("(void)WinHttpSetOption(session.h, WINHTTP_OPTION_SECURE_PROTOCOLS") == std::string::npos);

        const auto main_p = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/main.cpp";
        std::ifstream mfs(main_p, std::ios::binary);
        REQUIRE(mfs.is_open());
        const std::string main_src((std::istreambuf_iterator<char>(mfs)), std::istreambuf_iterator<char>());
        CHECK(main_src.find("map_picker_pending_net") == std::string::npos);
        CHECK(main_src.find("has_pending_work()") != std::string::npos);
    }
}

TEST_CASE("Phase 7B.7 Map & Geo deferred minors: strict tile URL bounds, UTF-16 surrogates, IP-geo string types, ImGui ## escaping, and cache symlink safety",
          "[map_geo][phase7b7]") {
    using namespace qiv::app;
    using namespace qiv::shell;

    // Minor #1: Reject empty tile segments, out-of-range zoom, out-of-bounds x/y, and oversized numeric segments.
    CHECK(is_allowed_map_geo_url("https://tile.openstreetmap.org/2/0/0.png"));
    CHECK(is_allowed_map_geo_url("https://tile.openstreetmap.org/2/3/3.png"));
    CHECK(is_allowed_map_geo_url("https://tile.openstreetmap.org/18/262143/262143.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/1//.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/2//0.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org//2/0.png"));
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/1/0/0.png"));   // z < kMinMapZoom (2)
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/19/0/0.png"));  // z > kMaxMapZoom (18)
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/2/4/0.png"));   // x >= 2^2
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/2/0/4.png"));   // y >= 2^2
    CHECK_FALSE(is_allowed_map_geo_url("https://tile.openstreetmap.org/12/999999999999/0.png"));

    // Minor #2: Unpaired UTF-16 surrogates must be skipped (never emitted as CESU-8), while valid pairs decode.
    {
        const std::string lone_hi = R"([{"lat":"10.0","lon":"20.0","display_name":"A\uD800B"}])";
        const auto r_hi = parse_nominatim_search_json(lone_hi);
        REQUIRE(r_hi.has_value());
        REQUIRE(r_hi->size() == 1u);
        CHECK((*r_hi)[0].display_name == "AB");

        const std::string lone_lo = R"([{"lat":"10.0","lon":"20.0","display_name":"C\uDC00D"}])";
        const auto r_lo = parse_nominatim_search_json(lone_lo);
        REQUIRE(r_lo.has_value());
        REQUIRE(r_lo->size() == 1u);
        CHECK((*r_lo)[0].display_name == "CD");

        const std::string valid_pair = R"([{"lat":"10.0","lon":"20.0","display_name":"Hi \uD83D\uDE00"}])";
        const auto r_pair = parse_nominatim_search_json(valid_pair);
        REQUIRE(r_pair.has_value());
        REQUIRE(r_pair->size() == 1u);
        CHECK((*r_pair)[0].display_name == "Hi \xF0\x9F\x98\x80");
    }

    // Minor #3: parse_ip_geo_json requires JSON string or literal null for city/country (rejects numbers/bools).
    {
        CHECK(parse_ip_geo_json(R"({"latitude":"23.81","longitude":"90.41","city":null,"country":"Bangladesh"})").has_value());
        CHECK_FALSE(parse_ip_geo_json(R"({"latitude":"23.81","longitude":"90.41","city":123,"country":"Bangladesh"})").has_value());
        CHECK_FALSE(parse_ip_geo_json(R"({"latitude":"23.81","longitude":"90.41","city":"Dhaka","country":true})").has_value());
    }

    // Minor #4: ImGui display-name neutralization prevents ## truncation/ID collision.
    {
        const std::string clean = sanitize_imgui_display_label("Cafe ##Secret###Room");
        CHECK(clean.find("##") == std::string::npos);
        CHECK(clean.find("Cafe") != std::string::npos);
        CHECK(clean.find("Secret") != std::string::npos);

        const auto picker_p = std::filesystem::path(QIV_SOURCE_DIR) / "host/shell/map_picker.cpp";
        std::ifstream pfs(picker_p, std::ios::binary);
        REQUIRE(pfs.is_open());
        const std::string picker_src((std::istreambuf_iterator<char>(pfs)), std::istreambuf_iterator<char>());
        CHECK(picker_src.find("r.display_name + \"##msr_\"") == std::string::npos);
        CHECK(picker_src.find("ImGui::PushID(static_cast<int>(i))") != std::string::npos);
    }

    // Minor #5: Overflow-safe subtraction, tighter disk cache prune interval, and reparse/symlink guards.
    {
        const auto geo_p = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/map_geo_client.cpp";
        std::ifstream ifs(geo_p, std::ios::binary);
        REQUIRE(ifs.is_open());
        const std::string geo_src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(geo_src.find("static_cast<size_t>(avail) > max_bytes - body.size()") != std::string::npos);
        CHECK(geo_src.find("FILE_ATTRIBUTE_REPARSE_POINT") != std::string::npos);
        CHECK(geo_src.find("% 32u") == std::string::npos);
    }
}

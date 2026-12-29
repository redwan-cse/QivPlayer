// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_camera_abi.h>
#include <qiv/abi/qiv_gnss_abi.h>
#include "devices/device_set.hpp"
#include "devices/qiv_gnss.hpp"
#include "devices/qiv_gnss_location.hpp"
#include "vmm/qiv_bus.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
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

TEST_CASE("Phase 7B.2 QivGnssDevice: zero-idle when stopped, clamped pacing, live hot-switch, and GPX playback",
          "[phase7b][gnss]") {
    QivGnssControlPage ctrl{};
    HANDLE doorbell = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    REQUIRE(doorbell != nullptr);
    struct HandleGuard {
        HANDLE h = nullptr;
        ~HandleGuard() { if (h) CloseHandle(h); }
    } db_guard{doorbell};

    std::atomic<uint32_t> irq_count{0u};
    qiv::devices::QivGnssConfig cfg{};
    cfg.mode = "fixed";
    cfg.preset_id = "tokyo";
    cfg.latitude_deg = 35.6762;
    cfg.longitude_deg = 139.6503;
    cfg.altitude_m = 40.0;

    auto dev_res = qiv::devices::QivGnssDevice::create_detached(
        &ctrl, doorbell, [&]() { irq_count.fetch_add(1u, std::memory_order_relaxed); }, cfg);
    REQUIRE(dev_res.has_value());
    auto dev = std::move(*dev_res);
    REQUIRE(ctrl.magic == QIV_GNSS_MAGIC);
    REQUIRE(ctrl.version == QIV_GNSS_VERSION);
    REQUIRE(ctrl.host_ready == 1u);
    REQUIRE(ctrl.stream_state == QIV_GNSS_STATE_STOPPED);

    dev->start();

    // Review Focus #3: strictly zero fixes & zero IRQs while guest stream_state == STOPPED.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    REQUIRE_FALSE(dev->is_streaming());
    REQUIRE(dev->fixes_published() == 0ULL);
    REQUIRE(irq_count.load(std::memory_order_relaxed) == 0u);

    // Review Focus #2: start with hostile req_min_interval_ms = 0 -> must clamp to >= 200 ms.
    ctrl.req_min_interval_ms = 0u;
    std::atomic_ref<uint32_t>(ctrl.stream_state).store(QIV_GNSS_STATE_RUNNING, std::memory_order_release);
    SetEvent(doorbell);

    bool got_first = false;
    for (int i = 0; i < 40; ++i) {
        if (dev->fixes_published() >= 1ULL && (ctrl.fix_seq & 1u) == 0u && ctrl.fix_seq >= 2u) {
            got_first = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(got_first);
    REQUIRE(dev->is_streaming());
    REQUIRE(irq_count.load(std::memory_order_relaxed) >= 1u);
    REQUIRE((ctrl.latest_fix.flags & QIV_GNSS_FIX_VALID) != 0u);
    REQUIRE(std::abs(ctrl.latest_fix.latitude_deg - 35.6762) < 1e-6);
    REQUIRE(std::abs(ctrl.latest_fix.longitude_deg - 139.6503) < 1e-6);

    // Confirm clamped pacing: over 450 ms, <= 5 fixes (cannot spin-flood at 0 ms).
    const uint64_t f0 = dev->fixes_published();
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    const uint64_t f1 = dev->fixes_published();
    REQUIRE(f1 >= f0 + 1ULL);
    REQUIRE(f1 <= f0 + 5ULL);

    // Live hot-switch to London without restarting device; NaN rejected cleanly.
    REQUIRE_FALSE(dev->set_fixed_location(std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0));
    REQUIRE(dev->set_fixed_location(51.5074, -0.1278, 11.0));
    bool got_london = false;
    for (int i = 0; i < 40; ++i) {
        if ((ctrl.fix_seq & 1u) == 0u && std::abs(ctrl.latest_fix.latitude_deg - 51.5074) < 1e-5) {
            got_london = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(got_london);
    REQUIRE(std::abs(ctrl.latest_fix.longitude_deg - (-0.1278)) < 1e-5);

    // Live GPX route playback advances along waypoints while RUNNING.
    std::vector<qiv::gnss::GnssWaypoint> route = {
        {37.7749, -122.4194, 16.0},
        {37.7749, -122.4094, 26.0},
    };
    REQUIRE(dev->set_gpx_route(route, 50.0, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    REQUIRE(ctrl.latest_fix.latitude_deg > 37.774);
    REQUIRE(ctrl.latest_fix.latitude_deg < 37.776);
    REQUIRE(ctrl.latest_fix.longitude_deg >= -122.4195);
    REQUIRE(ctrl.latest_fix.longitude_deg <= -122.4093);

    // Guest STOP + doorbell returns device to zero-idle within <= 250 ms.
    std::atomic_ref<uint32_t>(ctrl.stream_state).store(QIV_GNSS_STATE_STOPPED, std::memory_order_release);
    SetEvent(doorbell);
    bool stopped = false;
    for (int i = 0; i < 20; ++i) {
        if (!dev->is_streaming()) {
            stopped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    REQUIRE(stopped);
    const uint64_t after_stop = dev->fixes_published();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    REQUIRE(dev->fixes_published() == after_stop);

    dev->stop();
    REQUIRE_FALSE(dev->is_failed());

    // DeviceSetConfig exposes enable_gnss and gnss_cfg cleanly.
    qiv::devices::DeviceSetConfig dcfg{};
    REQUIRE_FALSE(dcfg.enable_gnss);
    dcfg.enable_gnss = true;
    dcfg.gnss_cfg = cfg;
    REQUIRE(dcfg.gnss_cfg.preset_id == "tokyo");
}

TEST_CASE("Phase 7B.2 Kernel Driver: /dev/qiv_gnss driver, IRQ wakeup, auto-stop on release, and Kconfig wiring",
          "[phase7b][gnss]") {
    auto read_repo = [](const char* rel) -> std::string {
        const auto full = std::filesystem::path(QIV_SOURCE_DIR) / rel;
        std::ifstream ifs(full, std::ios::binary);
        REQUIRE(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    };

    const std::string drv = read_repo("guest/kernel/drivers/qiv/qiv_gnss.c");
    REQUIRE(drv.find("SPDX-License-Identifier: GPL-2.0-only") != std::string::npos);
    REQUIRE(drv.find("QIV_DEV_GNSS") != std::string::npos);
    REQUIRE(drv.find("request_irq(qdev->irq") != std::string::npos);
    REQUIRE(drv.find("wake_up_interruptible") != std::string::npos);
    REQUIRE(drv.find("QIV_GNSS_IOC_START") != std::string::npos);
    REQUIRE(drv.find("QIV_GNSS_IOC_STOP") != std::string::npos);
    REQUIRE(drv.find("QIV_GNSS_IOC_GET_FIX") != std::string::npos);
    REQUIRE(drv.find("QIV_GNSS_IOC_WAIT_FIX") != std::string::npos);
    // Review Focus #3: qiv_gnss_release must auto-stop on HAL crash / SIGKILL.
    const size_t rel_pos = drv.find("qiv_gnss_release(");
    REQUIRE(rel_pos != std::string::npos);
    const size_t rel_end = drv.find("\n}\n", rel_pos);
    REQUIRE(rel_end != std::string::npos);
    const std::string rel_body = drv.substr(rel_pos, rel_end - rel_pos);
    REQUIRE(rel_body.find("QIV_GNSS_STATE_STOPPED") != std::string::npos);
    REQUIRE(rel_body.find("qiv_bus_ring_doorbell") != std::string::npos);

    REQUIRE(read_repo("guest/kernel/drivers/qiv/Kconfig").find("config QIV_GNSS") != std::string::npos);
    REQUIRE(read_repo("guest/kernel/drivers/qiv/Makefile").find("obj-$(CONFIG_QIV_GNSS) += qiv_gnss.o") != std::string::npos);
    REQUIRE(read_repo("guest/kernel/configs/linux-6.1-qiv-x86_64.fragment").find("CONFIG_QIV_GNSS=y") != std::string::npos);
}

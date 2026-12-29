// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/audio_capture_util.hpp>
#include <qiv/battery_model.hpp>
#include <qiv/sensor_model.hpp>
#include "app/instance_ipc.hpp"
#include "app/instance_manager.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string read_repo_file_lf(const std::filesystem::path& rel_path) {
    const std::filesystem::path full = std::filesystem::path(QIV_SOURCE_DIR) / rel_path;
    std::ifstream ifs(full, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string out = oss.str();
    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    return out;
}

double compute_stddev(const std::vector<float>& vals) {
    if (vals.size() < 2u) {
        return 0.0;
    }
    double sum = 0.0;
    for (float v : vals) {
        sum += static_cast<double>(v);
    }
    const double mean = sum / static_cast<double>(vals.size());
    double var_sum = 0.0;
    for (float v : vals) {
        const double d = static_cast<double>(v) - mean;
        var_sum += d * d;
    }
    return std::sqrt(var_sum / static_cast<double>(vals.size()));
}

} // namespace

TEST_CASE("BatteryModel boots non-charging at 91..97%, drains to 50..60%, charges to 90..95%, and stops charging",
          "[phase7b][battery]") {
    using namespace qiv::battery;

    bool saw_distinct_boot_levels = false;
    int32_t first_boot_level = -1;

    for (uint64_t seed = 1u; seed <= 64u; ++seed) {
        BatteryModel model(seed, 100);
        const BatterySnapshot boot = model.sample(100);
        REQUIRE_FALSE(boot.charging);
        REQUIRE_FALSE(boot.ac_online);
        REQUIRE(boot.level_pct >= 91);
        REQUIRE(boot.level_pct <= 97);
        REQUIRE(boot.discharge_floor_pct >= 50);
        REQUIRE(boot.discharge_floor_pct <= 60);
        REQUIRE(boot.charge_stop_pct >= 90);
        REQUIRE(boot.charge_stop_pct <= 95);
        REQUIRE(boot.current_ua < 0);
        REQUIRE(boot.current_avg_ua < 0);
        REQUIRE(boot.voltage_mv >= 4100);
        REQUIRE(boot.voltage_mv <= 4400);
        REQUIRE(boot.temperature_tenths_c >= 280);
        REQUIRE(boot.temperature_tenths_c <= 350);
        REQUIRE(boot.full_charge_uah == 5000000);
        REQUIRE(boot.charge_counter_uah == boot.level_pct * 50000);
        REQUIRE(boot.energy_counter_nwh > 0);

        if (first_boot_level < 0) {
            first_boot_level = boot.level_pct;
        } else if (boot.level_pct != first_boot_level) {
            saw_distinct_boot_levels = true;
        }
    }
    REQUIRE(saw_distinct_boot_levels);

    // Full multi-cycle autonomous discharge -> charge -> stop-charging trajectory over 10 hours.
    BatteryModel model(0x9E3779B97F4A7C15ULL, 0);
    const BatterySnapshot s0 = model.sample(0);
    REQUIRE_FALSE(s0.charging);

    bool entered_charging = false;
    bool stopped_charging_again = false;
    int32_t min_level = s0.level_pct;
    int32_t max_charged_level = 0;

    for (int64_t t = 60; t <= 10 * 3600; t += 60) {
        const BatterySnapshot s = model.sample(t);
        REQUIRE(s.level_pct >= 50);
        REQUIRE(s.level_pct <= 97);
        REQUIRE(s.voltage_mv >= 3650);
        REQUIRE(s.voltage_mv <= 4400);
        REQUIRE(s.temperature_tenths_c >= 280);
        REQUIRE(s.temperature_tenths_c <= 380);
        REQUIRE(s.charge_counter_uah == s.level_pct * 50000);

        if (s.charging) {
            REQUIRE(s.ac_online);
            REQUIRE(s.current_ua > 0);
            entered_charging = true;
            if (s.level_pct > max_charged_level) {
                max_charged_level = s.level_pct;
            }
        } else {
            REQUIRE_FALSE(s.ac_online);
            REQUIRE(s.current_ua < 0);
            if (entered_charging) {
                stopped_charging_again = true;
            }
        }
        if (s.level_pct < min_level) {
            min_level = s.level_pct;
        }
    }

    REQUIRE(entered_charging);
    REQUIRE(stopped_charging_again);
    REQUIRE(min_level >= 50);
    REQUIRE(min_level <= 60);
    REQUIRE(max_charged_level >= 90);
    REQUIRE(max_charged_level <= 95);
    REQUIRE(model.sample(10 * 3600).cycle_count >= 1);

    // Review Focus #1: Clock-jump safety (backward, zero delta, and huge forward jump).
    BatteryModel jump_model(42u, 1000);
    const BatterySnapshot before_back = jump_model.sample(1200);
    const BatterySnapshot after_back = jump_model.sample(500);
    REQUIRE(after_back.level_pct == before_back.level_pct);
    REQUIRE(after_back.charging == before_back.charging);
    const BatterySnapshot after_zero = jump_model.sample(1200);
    REQUIRE(after_zero.level_pct == before_back.level_pct);
    const BatterySnapshot after_huge = jump_model.sample(10000000LL);
    REQUIRE(after_huge.level_pct >= 50);
    REQUIRE(after_huge.level_pct <= 97);
    REQUIRE(after_huge.voltage_mv >= 3650);
    REQUIRE(after_huge.voltage_mv <= 4400);

    // Extreme signed-int64 span (UBSan fuzzer regression: negative boot timestamp to large positive).
    BatteryModel extreme_model(7u, -6510615557607926529LL);
    const BatterySnapshot after_extreme = extreme_model.sample(3314930412658468261LL);
    REQUIRE(after_extreme.level_pct >= 50);
    REQUIRE(after_extreme.level_pct <= 97);
}

TEST_CASE("MemsSensorModel produces bounded non-zero variance and orientation-aware gravity",
          "[phase7b][sensors]") {
    using namespace qiv::sensors;

    MemsSensorModel model(0xC0FFEE1234567890ULL);
    std::vector<float> ax, ay, az, gx, gy, gz, mx, my, mz;
    ax.reserve(256u);
    ay.reserve(256u);
    az.reserve(256u);
    gx.reserve(256u);
    gy.reserve(256u);
    gz.reserve(256u);
    mx.reserve(256u);
    my.reserve(256u);
    mz.reserve(256u);

    for (size_t i = 0u; i < 256u; ++i) {
        const Vec3f a = model.sample_accel(0);
        REQUIRE(std::isfinite(a.x));
        REQUIRE(std::isfinite(a.y));
        REQUIRE(std::isfinite(a.z));
        const float amag = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
        REQUIRE(amag >= 9.75f);
        REQUIRE(amag <= 9.86f);
        ax.push_back(a.x);
        ay.push_back(a.y);
        az.push_back(a.z);

        const Vec3f g = model.sample_gyro();
        REQUIRE(std::isfinite(g.x));
        REQUIRE(std::isfinite(g.y));
        REQUIRE(std::isfinite(g.z));
        REQUIRE(std::fabs(g.x) <= 0.005f);
        REQUIRE(std::fabs(g.y) <= 0.005f);
        REQUIRE(std::fabs(g.z) <= 0.005f);
        gx.push_back(g.x);
        gy.push_back(g.y);
        gz.push_back(g.z);

        const Vec3f m = model.sample_magnetometer();
        REQUIRE(std::isfinite(m.x));
        REQUIRE(std::isfinite(m.y));
        REQUIRE(std::isfinite(m.z));
        const float mmag = std::sqrt(m.x * m.x + m.y * m.y + m.z * m.z);
        REQUIRE(mmag >= 25.0f);
        REQUIRE(mmag <= 65.0f);
        mx.push_back(m.x);
        my.push_back(m.y);
        mz.push_back(m.z);

        const float light = model.sample_light_lux();
        const float pressure = model.sample_pressure_hpa();
        const float temp = model.sample_ambient_temp_c();
        const float hum = model.sample_humidity_pct();
        const float prox = model.sample_proximity_cm();
        REQUIRE(std::isfinite(light));
        REQUIRE(light >= 150.0f);
        REQUIRE(light <= 350.0f);
        REQUIRE(std::isfinite(pressure));
        REQUIRE(pressure >= 1012.0f);
        REQUIRE(pressure <= 1014.5f);
        REQUIRE(std::isfinite(temp));
        REQUIRE(temp >= 23.5f);
        REQUIRE(temp <= 25.5f);
        REQUIRE(std::isfinite(hum));
        REQUIRE(hum >= 40.0f);
        REQUIRE(hum <= 60.0f);
        REQUIRE(prox == 5.0f);
    }

    REQUIRE(compute_stddev(ax) > 1e-4);
    REQUIRE(compute_stddev(ay) > 1e-4);
    REQUIRE(compute_stddev(az) > 1e-4);
    REQUIRE(compute_stddev(gx) > 1e-5);
    REQUIRE(compute_stddev(gy) > 1e-5);
    REQUIRE(compute_stddev(gz) > 1e-5);
    REQUIRE(compute_stddev(mx) > 1e-2);
    REQUIRE(compute_stddev(my) > 1e-2);
    REQUIRE(compute_stddev(mz) > 1e-2);

    // Orientation-aware gravity projection across 0 / 90 / 180 / 270 deg.
    const Vec3f a0 = model.sample_accel(0);
    const Vec3f a90 = model.sample_accel(90);
    const Vec3f a180 = model.sample_accel(180);
    const Vec3f a270 = model.sample_accel(270);
    REQUIRE(a0.z > 9.75f);
    REQUIRE(a90.x > 9.75f);
    REQUIRE(a180.y < -9.75f);
    REQUIRE(a270.x < -9.75f);
}

TEST_CASE("QivAudioControlPage validator rejects overlapping, misaligned, or out-of-bounds capture rings",
          "[phase7b][audio_abi]") {
    QivAudioControlPage ctrl{};
    ctrl.magic = QIV_AUDIO_MAGIC;
    ctrl.version = QIV_AUDIO_VERSION;
    ctrl.g2h_ring_offset = QIV_AUDIO_G2H_OFFSET;
    ctrl.g2h_ring_size = sizeof(QivRingHeader) + QIV_AUDIO_RING_CAPACITY;
    ctrl.features = QIV_AUDIO_FEAT_CAPTURE;
    ctrl.h2g_ring_offset = QIV_AUDIO_H2G_OFFSET;
    ctrl.h2g_ring_size = sizeof(QivRingHeader) + QIV_AUDIO_H2G_RING_CAPACITY;

    REQUIRE(qiv::audio::validate_audio_control_page(ctrl, QIV_AUDIO_RING_TOTAL_SIZE));

    // Legacy host without capture ring remains valid.
    QivAudioControlPage legacy = ctrl;
    legacy.features = 0u;
    legacy.h2g_ring_offset = 0u;
    legacy.h2g_ring_size = 0u;
    REQUIRE(qiv::audio::validate_audio_control_page(legacy, 32768u));

    // Overlapping g2h/h2g must fail closed.
    QivAudioControlPage overlap = ctrl;
    overlap.h2g_ring_offset = 0x1000u;
    REQUIRE_FALSE(qiv::audio::validate_audio_control_page(overlap, QIV_AUDIO_RING_TOTAL_SIZE));

    // Integer overflow offset + size must fail closed.
    QivAudioControlPage ovf = ctrl;
    ovf.h2g_ring_offset = 0xFFFFF000u;
    ovf.h2g_ring_size = 0x2000u;
    REQUIRE_FALSE(qiv::audio::validate_audio_control_page(ovf, QIV_AUDIO_RING_TOTAL_SIZE));

    // Non-power-of-two capacity must fail closed.
    QivAudioControlPage bad_cap = ctrl;
    bad_cap.h2g_ring_size = sizeof(QivRingHeader) + 1000u;
    REQUIRE_FALSE(qiv::audio::validate_audio_control_page(bad_cap, QIV_AUDIO_RING_TOTAL_SIZE));

    // Extreme upsampling (>65536 output frames, e.g. 12000 frames @ 8 kHz -> 72000 @ 48 kHz)
    // must fail closed (return 0) rather than silently truncating the tail.
    std::vector<int16_t> big_8k(12000u, 1000);
    std::vector<int16_t> out_pcm;
    REQUIRE(qiv::audio::convert_capture_pcm_to_48k_s16le(
                std::as_bytes(std::span<const int16_t>(big_8k)),
                8000u, 1u, 16u, false, false, out_pcm) == 0u);
    REQUIRE(out_pcm.empty());
}

TEST_CASE("qiv_audio.c enforces per-fd capture/playback refcounts, IRQ waitqueue, and SIGKILL release cleanup",
          "[phase7b][audio_driver]") {
    const std::string drv = read_repo_file_lf("guest/kernel/drivers/qiv/qiv_audio.c");
    REQUIRE_FALSE(drv.empty());

    REQUIRE(drv.find("struct qiv_audio_fh") != std::string::npos);
    REQUIRE(drv.find("playback_users") != std::string::npos);
    REQUIRE(drv.find("capture_users") != std::string::npos);
    REQUIRE(drv.find("qiv_audio_irq") != std::string::npos);
    REQUIRE(drv.find("request_irq") != std::string::npos);
    REQUIRE(drv.find("qiv_audio_read") != std::string::npos);
    REQUIRE(drv.find("QIV_AUDIO_IOC_CAPTURE_START") != std::string::npos);
    REQUIRE(drv.find("QIV_AUDIO_IOC_CAPTURE_STOP") != std::string::npos);
    REQUIRE(drv.find("QIV_AUDIO_IOC_GET_PERIOD") != std::string::npos);
    REQUIRE(drv.find("write_lock") != std::string::npos);
    REQUIRE(drv.find("read_lock") != std::string::npos);
    REQUIRE(drv.find("kref_init(") != std::string::npos);
    REQUIRE(drv.find("g_qiv_audio_lock") != std::string::npos);
    REQUIRE(drv.find("qiv_audio_dev_release") != std::string::npos);
    REQUIRE(drv.find("qdev->aux_size < sizeof(struct QivAudioControlPage)") != std::string::npos);

    // Final review #1 & #5: capture_active/playback_active must only be checked inside state_lock
    // (no unlocked fh->*_active reads in qiv_audio_read()/qiv_audio_write()), and 0->1 capture start
    // must drain stale h2g_ring bytes.
    REQUIRE(drv.find("qiv_audio_ensure_capture_active(") != std::string::npos);
    REQUIRE(drv.find("qiv_audio_ensure_playback_active(") != std::string::npos);
    const size_t rd_pos = drv.find("qiv_audio_read(");
    const size_t wr_pos = drv.find("qiv_audio_write(");
    REQUIRE(rd_pos != std::string::npos);
    REQUIRE(wr_pos != std::string::npos);
    const std::string rd_body = drv.substr(rd_pos, wr_pos - rd_pos);
    const size_t wr_end = drv.find("\n}\n", wr_pos);
    REQUIRE(wr_end != std::string::npos);
    const std::string wr_body = drv.substr(wr_pos, wr_end - wr_pos);
    REQUIRE(rd_body.find("fh->capture_active") == std::string::npos);
    REQUIRE(wr_body.find("fh->playback_active") == std::string::npos);
    const size_t set_cap_pos = drv.find("qiv_audio_set_capture_active(");
    REQUIRE(set_cap_pos != std::string::npos);
    const size_t set_cap_end = drv.find("\n}\n", set_cap_pos);
    REQUIRE(set_cap_end != std::string::npos);
    const std::string set_cap_body = drv.substr(set_cap_pos, set_cap_end - set_cap_pos);
    REQUIRE(set_cap_body.find("h2g_ring.hdr->read_idx") != std::string::npos);
    REQUIRE(set_cap_body.find("h2g_ring.hdr->write_idx") != std::string::npos);

    // Final review #2 & #3: WasapiCaptureSession supports AUTOCONVERTPCM fallback (24-bit / >8ch mics)
    // and paces capture open retries via backoff helper instead of 100 Hz COM churn.
    const std::string qaud_cpp = read_repo_file_lf("host/devices/qiv_audio.cpp");
    const size_t cap_open_pos = qaud_cpp.find("struct WasapiCaptureSession");
    REQUIRE(cap_open_pos != std::string::npos);
    const size_t cap_open_end = qaud_cpp.find("} // namespace", cap_open_pos);
    REQUIRE(cap_open_end != std::string::npos);
    const std::string cap_open_body = qaud_cpp.substr(cap_open_pos, cap_open_end - cap_open_pos);
    REQUIRE(cap_open_body.find("AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM") != std::string::npos);
    REQUIRE(qaud_cpp.find("should_retry_capture_open(") != std::string::npos);

    // Ensure qiv_audio_release resets capture_state on last capture fd close (SIGKILL recovery).
    const size_t rel_pos = drv.find("qiv_audio_release(");
    REQUIRE(rel_pos != std::string::npos);
    const size_t rel_end = drv.find("\n}\n", rel_pos);
    REQUIRE(rel_end != std::string::npos);
    const std::string rel_body = drv.substr(rel_pos, rel_end - rel_pos);
    REQUIRE(rel_body.find("capture_state") != std::string::npos);
    REQUIRE(rel_body.find("QIV_AUDIO_STATE_STOPPED") != std::string::npos);
    REQUIRE(rel_body.find("qiv_bus_ring_doorbell") != std::string::npos);
}

TEST_CASE("Phase 7B.3 AOSP health, sensors, audio FAST, feature evidence, and shipping exclusion contracts",
          "[phase7b][aosp_contracts]") {
    const std::string health_bp = read_repo_file_lf("guest/android/hardware/qiv/health/Android.bp");
    const std::string health_hpp = read_repo_file_lf("guest/android/hardware/qiv/health/QivHealth.hpp");
    const std::string health_rc = read_repo_file_lf("guest/android/hardware/qiv/health/android.hardware.health-service.qiv.rc");
    const std::string health_xml = read_repo_file_lf("guest/android/hardware/qiv/health/android.hardware.health-service.qiv.xml");
    REQUIRE(health_bp.find("android.hardware.health-service.qiv") != std::string::npos);
    REQUIRE(health_hpp.find("<qiv/battery_model.hpp>") != std::string::npos);
    REQUIRE(health_rc.find("/vendor/bin/hw/android.hardware.health-service.qiv") != std::string::npos);
    REQUIRE(health_xml.find("android.hardware.health") != std::string::npos);
    REQUIRE(health_xml.find("IHealth/default") != std::string::npos);

    const std::string fc = read_repo_file_lf("guest/android/device/qiv/qivplayer/sepolicy/file_contexts");
    REQUIRE(fc.find("android\\.hardware\\.health-service\\.qiv") != std::string::npos);
    REQUIRE(fc.find("hal_health_default_exec") != std::string::npos);

    const std::string mk = read_repo_file_lf("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    REQUIRE(mk.find("android.hardware.health-service.qiv") != std::string::npos);
    REQUIRE(mk.find("android.hardware.health-service.example") == std::string::npos);
    REQUIRE(mk.find("android.hardware.audio.low_latency.xml") != std::string::npos);

    const std::string sensors_patch = read_repo_file_lf("guest/android/patches/sensors/apply_sensors_patch.sh");
    REQUIRE_FALSE(sensors_patch.empty());
    REQUIRE(sensors_patch.find("qiv_sensor_model.hpp") != std::string::npos);
    REQUIRE(sensors_patch.find("QivPlayer") != std::string::npos);

    const std::string audio_patch = read_repo_file_lf("guest/android/patches/audio/apply_audio_patch.sh");
    const std::string audio_drv = read_repo_file_lf("guest/android/patches/audio/qiv_audio_driver.hpp");
    REQUIRE(audio_patch.find("Configuration.cpp") != std::string::npos);
    REQUIRE(audio_patch.find("AudioOutputFlags::FAST") != std::string::npos);
    REQUIRE(audio_patch.find("ModulePrimary.cpp") != std::string::npos);
    REQUIRE(audio_patch.find("isQivAudioStream()") != std::string::npos);
    REQUIRE(audio_drv.find("kIocCaptureStart") != std::string::npos);
    REQUIRE(audio_drv.find("kIocCaptureStop") != std::string::npos);
    REQUIRE(audio_drv.find("std::numeric_limits<size_t>::max() / 4u") != std::string::npos);
    REQUIRE(audio_drv.find("else if (mFormat == PCM_FORMAT_S16_LE)") != std::string::npos);

    const std::string apc = read_repo_file_lf("guest/android/device/qiv/qivplayer/audio_policy_configuration.xml");
    // AOSP audioPolicyConfiguration version="7.0" XSD uses xs:list (whitespace-separated flags, NOT '|').
    REQUIRE(apc.find("flags=\"AUDIO_OUTPUT_FLAG_PRIMARY AUDIO_OUTPUT_FLAG_FAST\"") != std::string::npos);
    REQUIRE(apc.find("AUDIO_OUTPUT_FLAG_PRIMARY|") == std::string::npos);
    // Single primary output mixPort prevents dual-writer PCM interleaving on /dev/qiv_audio.
    REQUIRE(apc.find("name=\"fast output\"") == std::string::npos);

    const std::string unavail = read_repo_file_lf("guest/android/device/qiv/qivplayer/qiv_unavailable_features.xml");
    REQUIRE(unavail.find("android.hardware.bluetooth") != std::string::npos);
    REQUIRE(unavail.find("android.hardware.bluetooth_le") != std::string::npos);
    REQUIRE(unavail.find("android.hardware.microphone") == std::string::npos);

    const std::string fe = read_repo_file_lf("guest/android/device/qiv/qivplayer/feature_evidence.tsv");
    REQUIRE(fe.find("android.hardware.audio.low_latency.xml\t") != std::string::npos);

    for (const char* sku : {"angle", "vk11", "vk12"}) {
        const std::string g = read_repo_file_lf(std::string("guest/tests/golden/features_") + sku + ".txt");
        REQUIRE(g.find("feature:android.hardware.audio.low_latency\n") != std::string::npos);
        REQUIRE(g.find("feature:android.hardware.microphone\n") != std::string::npos);
    }

    const std::string build_sh = read_repo_file_lf("tools/build_aosp16.sh");
    REQUIRE(build_sh.find("apply_sensors_patch.sh") != std::string::npos);
    REQUIRE(build_sh.find("QivHalProbeApk") != std::string::npos);
    REQUIRE(build_sh.find("qiv_hal_probe.apk") != std::string::npos);
    const std::string probe_bp = read_repo_file_lf("guest/tests/qiv_hal_probe_apk/Android.bp");
    REQUIRE(probe_bp.find("QivHalProbeApk") != std::string::npos);
    REQUIRE(probe_bp.find("use_embedded_native_libs: true") != std::string::npos);
    const std::string boot_sh = read_repo_file_lf("guest/android/device/qiv/qivplayer/qiv_boot_complete.sh");
    REQUIRE(boot_sh.find("cmd battery set") == std::string::npos);
}

TEST_CASE("InstanceConfig persists Sound Settings fields and sanitizes hostile endpoint IDs",
          "[phase7b][sound_settings]") {
    using namespace qiv::app;

    // 1. Endpoint ID sanitizer accepts Windows WASAPI endpoint IDs and rejects hostile strings.
    const std::string wasapi_id = "{0.0.0.00000000}.{11111111-2222-3333-4444-555555555555}";
    REQUIRE(sanitize_audio_endpoint_id(wasapi_id) == wasapi_id);
    REQUIRE(sanitize_audio_endpoint_id("") == "default");
    REQUIRE(sanitize_audio_endpoint_id("default") == "default");
    REQUIRE(sanitize_audio_endpoint_id("bad\"quote") == "default");
    REQUIRE(sanitize_audio_endpoint_id("bad\nnewline") == "default");
    REQUIRE(sanitize_audio_endpoint_id(std::string(300u, 'a')) == "default");

    // 2. Round-trip persistence in InstanceManager.
    const auto tmp_dir = std::filesystem::temp_directory_path() / "qiv_7b3_sound_settings_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "inst1", ec);

    InstanceManager mgr(tmp_dir);
    InstanceConfig cfg{};
    cfg.id = "inst1";
    cfg.name = "SoundTest";
    cfg.audio_muted = false;
    cfg.audio_auto_mute_minimized = true;
    cfg.audio_disabled = true;
    cfg.audio_output_device_id = wasapi_id;
    cfg.audio_input_device_id = "{0.0.1.00000000}.{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}";
    REQUIRE(mgr.save_instance(cfg).has_value());

    const auto loaded_res = mgr.load_instance("inst1");
    REQUIRE(loaded_res.has_value());
    const auto& loaded = *loaded_res;
    REQUIRE(loaded.audio_auto_mute_minimized);
    REQUIRE(loaded.audio_disabled);
    REQUIRE(loaded.audio_output_device_id == wasapi_id);
    REQUIRE(loaded.audio_input_device_id == "{0.0.1.00000000}.{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}");

    // 3. classify_settings_diff: speaker/mic/auto-mute are live_changed; audio_disabled is boot_only_changed.
    InstanceConfig live_change = loaded;
    live_change.audio_auto_mute_minimized = false;
    const auto d_auto = classify_settings_diff(loaded, live_change);
    REQUIRE(d_auto.live_changed);
    REQUIRE_FALSE(d_auto.boot_only_changed);

    InstanceConfig ep_change = loaded;
    ep_change.audio_output_device_id = "default";
    ep_change.audio_input_device_id = "default";
    const auto d_ep = classify_settings_diff(loaded, ep_change);
    REQUIRE(d_ep.live_changed);
    REQUIRE_FALSE(d_ep.boot_only_changed);

    InstanceConfig boot_change = loaded;
    boot_change.audio_disabled = false;
    const auto d_boot = classify_settings_diff(loaded, boot_change);
    REQUIRE(d_boot.boot_only_changed);

    std::filesystem::remove_all(tmp_dir, ec);
}

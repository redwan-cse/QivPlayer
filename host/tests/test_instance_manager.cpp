// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "app/device_presets.hpp"
#include "app/gms_installer.hpp"
#include "app/instance_ipc.hpp"
#include "app/instance_manager.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/telemetry.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(tick));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_dummy_file(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

} // namespace

TEST_CASE("Identity generators produce realistic router SSIDs, Luhn-valid IMEIs, and local unicast MACs", "[instance]") {
    const std::array<std::string_view, 6> prefixes = {
        "TP-Link_", "TP-Link_5G_", "Tenda_", "ASUS_5G_", "NETGEAR_", "Linksys_"
    };
    std::set<std::string> seen_ssids;
    std::set<std::string> seen_imeis;
    for (int i = 0; i < 8; ++i) {
        const std::string ssid = qiv::app::generate_realistic_router_ssid();
        REQUIRE(ssid.size() >= 12u);
        REQUIRE(ssid.size() <= 32u);
        const bool has_prefix = std::any_of(prefixes.begin(), prefixes.end(), [&](std::string_view p) {
            return ssid.starts_with(p);
        });
        REQUIRE(has_prefix);
        REQUIRE(qiv::app::sanitize_cmdline_token(ssid, 32u).has_value());
        seen_ssids.insert(ssid);

        const std::string imei = qiv::app::generate_luhn_imei();
        REQUIRE(imei.size() == 15u);
        REQUIRE(qiv::app::is_valid_luhn_imei(imei));
        std::string tampered = imei;
        tampered[14] = (tampered[14] == '0') ? '1' : '0';
        REQUIRE_FALSE(qiv::app::is_valid_luhn_imei(tampered));
        seen_imeis.insert(imei);

        const auto mac = qiv::app::generate_local_unicast_mac();
        REQUIRE((mac[0] & 0x03u) == 0x02u); // locally administered + unicast
    }
    REQUIRE(seen_ssids.size() >= 6u);
    REQUIRE(seen_imeis.size() >= 6u);
}

TEST_CASE("Cmdline sanitizer blocks injection characters and build_android_launch_plan validates instance metadata", "[instance]") {
    // Review Focus #1: spaces, quotes, semicolons, newlines, backticks, '=' MUST be rejected.
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("", 32u).has_value());
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("My WiFi", 32u).has_value());
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("Tenda_12;init=/bin/sh", 32u).has_value());
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("Bad\"Quote", 32u).has_value());
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("Line\nBreak", 32u).has_value());
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("Back`tick", 32u).has_value());
    REQUIRE_FALSE(qiv::app::sanitize_cmdline_token("Key=Val", 32u).has_value());
    REQUIRE(qiv::app::sanitize_cmdline_token("Tenda_092f08c1f0ea", 32u).value_or("") == "Tenda_092f08c1f0ea");
    REQUIRE(qiv::app::sanitize_cmdline_token("T-Mobile", 32u).value_or("") == "T-Mobile");

    TempDir tmp("qiv_inst_plan");
    const auto stage = tmp.path / "stage";
    const auto kernel = tmp.path / "bzImage";
    const auto userdata = tmp.path / "inst_userdata.ext4.img";
    const auto gms = tmp.path / "gms_overlay.ext4.img";
    write_dummy_file(kernel, "kernel");
    write_dummy_file(stage / "android-ramdisk.cpio.gz", "ramdisk");
    write_dummy_file(stage / "system.erofs.img", "system");
    write_dummy_file(stage / "vendor.erofs.img", "vendor");
    write_dummy_file(stage / "userdata.ext4.img", "template_userdata");
    write_dummy_file(stage / qiv::app::kImageManifestFileName, qiv::app::format_matching_image_manifest_json());
    write_dummy_file(userdata, "instance_userdata");
    write_dummy_file(gms, "gms_overlay");

    qiv::app::InstanceConfig cfg{};
    cfg.id = "default";
    cfg.name = "Default";
    cfg.profile = qiv::app::AndroidProfile::Desktop;
    cfg.vcpu_count = 4u;
    cfg.ram_mb = 2048u;
    cfg.device_name = "QivPlayer";
    cfg.wifi_ssid = "Tenda_092f08c1f0ea";
    cfg.carrier_name = "T-Mobile";
    cfg.mcc_mnc = "310260";
    cfg.imei = qiv::app::generate_luhn_imei();
    cfg.adb_port = 5555u;
    cfg.net_mode = qiv::app::NetMode::Wifi;
    cfg.gms_enabled = true;

    if constexpr (qiv::app::kExperimentalPlayFlowEnabled) {
        auto plan = qiv::app::build_android_launch_plan(stage, kernel, cfg, userdata, gms);
        REQUIRE(plan.has_value());
        REQUIRE(plan->userdata_img == userdata);
        REQUIRE(plan->gms_overlay_img == gms);
        REQUIRE(plan->cmdline.find("virt_wifi.ssid=Tenda_092f08c1f0ea") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_net_mode=wifi") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_device_name=QivPlayer") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_carrier=T-Mobile") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_mcc_mnc=310260") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_imei=" + cfg.imei) != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_gms_overlay=1") != std::string::npos);
    } else {
        // Public production builds refuse Play Store overlay attachment (S3.6 Owner Q3).
        REQUIRE_FALSE(qiv::app::build_android_launch_plan(stage, kernel, cfg, userdata, gms).has_value());
        auto plan = qiv::app::build_android_launch_plan(stage, kernel, cfg, userdata, {});
        REQUIRE(plan.has_value());
        REQUIRE(plan->userdata_img == userdata);
        REQUIRE(plan->gms_overlay_img.empty());
        REQUIRE(plan->cmdline.find("virt_wifi.ssid=Tenda_092f08c1f0ea") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_net_mode=wifi") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_device_name=QivPlayer") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_carrier=T-Mobile") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_mcc_mnc=310260") != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_imei=" + cfg.imei) != std::string::npos);
        REQUIRE(plan->cmdline.find("androidboot.qiv_gms_overlay=1") == std::string::npos);
    }

    // Unsafe SSID injected in config MUST be rejected.
    qiv::app::InstanceConfig bad_cfg = cfg;
    bad_cfg.wifi_ssid = "Tenda_1 init=/bin/sh";
    REQUIRE_FALSE(qiv::app::build_android_launch_plan(stage, kernel, bad_cfg, userdata, {}).has_value());
}

TEST_CASE("InstanceManager protects template userdata, enforces exclusive instance.lock, and guards GMS disable", "[instance]") {
    TempDir tmp("qiv_inst_mgr");
    const auto instances_root = tmp.path / "instances";
    const auto template_userdata = tmp.path / "stage" / "userdata.ext4.img";
    write_dummy_file(template_userdata, "CLEAN_TEMPLATE_DATA");

    qiv::app::InstanceManager mgr(instances_root);

    // 1. Default instance creation copies template without mutating template.
    auto def_res = mgr.ensure_default_instance(template_userdata, qiv::app::AndroidProfile::Desktop);
    REQUIRE(def_res.has_value());
    REQUIRE(def_res->id == "default");
    REQUIRE(def_res->adb_port == 5555u);
    REQUIRE(std::filesystem::exists(mgr.userdata_path("default")));

    // Mutate default instance userdata and verify template stayed untouched.
    write_dummy_file(mgr.userdata_path("default"), "DIRTY_DEFAULT_DATA");
    {
        std::ifstream tpl_in(template_userdata, std::ios::binary);
        std::string tpl_content((std::istreambuf_iterator<char>(tpl_in)), {});
        REQUIRE(tpl_content == "CLEAN_TEMPLATE_DATA");
    }

    // 2. Create & clone instances with unique ADB ports, SSIDs, IMEIs, and MACs.
    auto inst1 = mgr.create_instance("Gaming", template_userdata, qiv::app::AndroidProfile::Low);
    REQUIRE(inst1.has_value());
    REQUIRE(inst1->adb_port == 5557u);
    REQUIRE(inst1->wifi_ssid != def_res->wifi_ssid);
    REQUIRE(inst1->imei != def_res->imei);
    REQUIRE(inst1->mac_addr != def_res->mac_addr);

    auto cloned = mgr.clone_instance("default", "CloneAccount");
    REQUIRE(cloned.has_value());
    REQUIRE(cloned->adb_port == 5559u);
    REQUIRE(cloned->wifi_ssid != def_res->wifi_ssid);
    REQUIRE(cloned->imei != def_res->imei);
    {
        std::ifstream clone_in(mgr.userdata_path(cloned->id), std::ios::binary);
        std::string clone_content((std::istreambuf_iterator<char>(clone_in)), {});
        REQUIRE(clone_content == "DIRTY_DEFAULT_DATA");
    }

    // Round-trip save/load + rename + list.
    REQUIRE(mgr.rename_instance(inst1->id, "MOBA").has_value());
    auto loaded = mgr.load_instance(inst1->id);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->name == "MOBA");
    REQUIRE(mgr.list_instances().size() == 3u);

    // 3. Review Focus #2: Exclusive instance.lock blocks concurrent second launch of same instance.
    {
        auto lock1 = mgr.acquire_lock("default");
        REQUIRE(lock1.has_value());
        auto lock2 = mgr.acquire_lock("default");
        REQUIRE_FALSE(lock2.has_value());
        // Different instance can still lock concurrently!
        auto lock_other = mgr.acquire_lock(inst1->id);
        REQUIRE(lock_other.has_value());
    }
    // After RAII unlock, lock succeeds again.
    {
        auto lock3 = mgr.acquire_lock("default");
        REQUIRE(lock3.has_value());
    }

    // 4. Review Focus #5: Disabling GMS on an instance with gms_ever_booted==true requires explicit wipe!
    auto def_cfg = *mgr.load_instance("default");
    def_cfg.gms_enabled = true;
    def_cfg.gms_ever_booted = true;
    REQUIRE(mgr.save_instance(def_cfg).has_value());

    REQUIRE_FALSE(mgr.disable_gms_safe("default", /*wipe_userdata=*/false, template_userdata).has_value());
    auto wiped = mgr.disable_gms_safe("default", /*wipe_userdata=*/true, template_userdata);
    REQUIRE(wiped.has_value());
    REQUIRE_FALSE(wiped->gms_enabled);
    REQUIRE_FALSE(wiped->gms_ever_booted);
    {
        std::ifstream def_in(mgr.userdata_path("default"), std::ios::binary);
        std::string def_content((std::istreambuf_iterator<char>(def_in)), {});
        REQUIRE(def_content == "CLEAN_TEMPLATE_DATA");
    }

    REQUIRE(mgr.delete_instance(cloned->id).has_value());
    REQUIRE(mgr.list_instances().size() == 2u);
}

TEST_CASE("InstanceManager sanitizes display names into cmdline-safe device names and preserves default config on missing userdata", "[instance]") {
    // Regression for Critical #2: default display names with spaces/parens never brick boot!
    REQUIRE(qiv::app::sanitize_device_name_from_display("QivPlayer (Default)") == "QivPlayer-Default");
    REQUIRE(qiv::app::sanitize_device_name_from_display("QivPlayer 2") == "QivPlayer-2");
    REQUIRE(qiv::app::sanitize_device_name_from_display("!!!") == "QivPlayer");
    const std::string long_dev = qiv::app::sanitize_device_name_from_display(
        "My Very Long Custom Consumer Android Device Name 2026");
    REQUIRE(long_dev.size() <= 32u);
    REQUIRE(qiv::app::sanitize_cmdline_token(long_dev, 32u).has_value());

    REQUIRE(qiv::app::is_valid_mcc_mnc("310260"));
    REQUIRE(qiv::app::is_valid_mcc_mnc("23415"));
    REQUIRE_FALSE(qiv::app::is_valid_mcc_mnc("3102"));
    REQUIRE_FALSE(qiv::app::is_valid_mcc_mnc("3102601"));
    REQUIRE_FALSE(qiv::app::is_valid_mcc_mnc("31026a"));

    TempDir tmp("qiv_inst_preserve");
    const auto template_userdata = tmp.path / "template_userdata.ext4.img";
    write_dummy_file(template_userdata, "FRESH_TEMPLATE");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    // Path helpers must refuse invalid / traversal IDs.
    REQUIRE(mgr.instance_dir("../escape").empty());
    REQUIRE(mgr.config_path("bad id").empty());
    REQUIRE(mgr.userdata_path("").empty());
    REQUIRE(mgr.lock_path("-leadingdash").empty());

    auto def = mgr.ensure_default_instance(template_userdata);
    REQUIRE(def.has_value());
    const std::string saved_ssid = def->wifi_ssid;
    const std::string saved_imei = def->imei;
    const auto saved_mac = def->mac_addr;
    def->gms_enabled = true;
    def->gms_ever_booted = true;
    REQUIRE(mgr.save_instance(*def).has_value());

    // Delete only userdata.ext4.img; ensure_default_instance must preserve instance.json identity!
    std::error_code ec;
    std::filesystem::remove(mgr.userdata_path("default"), ec);
    auto restored = mgr.ensure_default_instance(template_userdata);
    REQUIRE(restored.has_value());
    REQUIRE(restored->wifi_ssid == saved_ssid);
    REQUIRE(restored->imei == saved_imei);
    REQUIRE(restored->mac_addr == saved_mac);
    REQUIRE(restored->gms_enabled);
    REQUIRE_FALSE(restored->gms_ever_booted);
    REQUIRE(std::filesystem::is_regular_file(mgr.userdata_path("default")));
}

TEST_CASE("InstanceManager defaults Desktop to 1920x1080@280dpi, Low to 1280x720@240dpi, and emits HWC3 display cmdline", "[instance]") {
    TempDir tmp("qiv_inst_display");
    const auto stage = tmp.path / "stage";
    const auto kernel = tmp.path / "bzImage";
    const auto template_ud = stage / "userdata.ext4.img";
    write_dummy_file(kernel, "kernel");
    write_dummy_file(stage / "android-ramdisk.cpio.gz", "ramdisk");
    write_dummy_file(stage / "system.erofs.img", "system");
    write_dummy_file(stage / "vendor.erofs.img", "vendor");
    write_dummy_file(template_ud, "template_userdata");
    write_dummy_file(stage / qiv::app::kImageManifestFileName, qiv::app::format_matching_image_manifest_json());

    qiv::app::InstanceManager mgr(tmp.path / "instances");

    auto desk = mgr.create_instance("DesktopHD", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(desk.has_value());
    REQUIRE(desk->width == 1920u);
    REQUIRE(desk->height == 1080u);
    REQUIRE(desk->dpi == 320u);
    REQUIRE(desk->refresh_hz == 60u);

    auto low = mgr.create_instance("LaptopLow", template_ud, qiv::app::AndroidProfile::Low);
    REQUIRE(low.has_value());
    REQUIRE(low->width == 1280u);
    REQUIRE(low->height == 720u);
    REQUIRE(low->dpi == 320u);
    REQUIRE(low->refresh_hz == 60u);

    // Round-trip portrait + 120 Hz through instance.json.
    desk->width = 1080u;
    desk->height = 1920u;
    desk->dpi = 420u;
    desk->refresh_hz = 120u;
    REQUIRE(mgr.save_instance(*desk).has_value());
    auto reloaded = mgr.load_instance(desk->id);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->width == 1080u);
    REQUIRE(reloaded->height == 1920u);
    REQUIRE(reloaded->dpi == 420u);
    REQUIRE(reloaded->refresh_hz == 120u);

    // Cmdline propagates exact dynamic display parameters and clamps invalid values safely.
    auto plan = qiv::app::build_android_launch_plan(
        stage, kernel, *reloaded, mgr.userdata_path(reloaded->id));
    REQUIRE(plan.has_value());
    REQUIRE(plan->cmdline.find("androidboot.qiv_width=1080") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_height=1920") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_dpi=420") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_refresh_hz=120") != std::string::npos);

    auto clamped_cfg = *reloaded;
    clamped_cfg.width = 99999u;
    clamped_cfg.height = 10u;
    clamped_cfg.dpi = 900u;
    clamped_cfg.refresh_hz = 999u;
    auto clamped_plan = qiv::app::build_android_launch_plan(
        stage, kernel, clamped_cfg, mgr.userdata_path(reloaded->id));
    REQUIRE(clamped_plan.has_value());
    REQUIRE(clamped_plan->cmdline.find("androidboot.qiv_width=3840") != std::string::npos);
    REQUIRE(clamped_plan->cmdline.find("androidboot.qiv_height=540") != std::string::npos);
    REQUIRE(clamped_plan->cmdline.find("androidboot.qiv_dpi=640") != std::string::npos);
    REQUIRE(clamped_plan->cmdline.find("androidboot.qiv_refresh_hz=60") != std::string::npos);
}

TEST_CASE("InstanceManager stop signal triggers cross-process shutdown cleanly and rotate swaps width/height", "[instance]") {
    TempDir tmp("qiv_inst_stop_rot");
    const auto template_ud = tmp.path / "template_userdata.ext4.img";
    write_dummy_file(template_ud, "template_userdata");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("RotStopTest", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->width == 1920u);
    REQUIRE(created->height == 1080u);

    // Review Focus #5: Non-running or invalid IDs MUST return false cleanly.
    REQUIRE_FALSE(mgr.signal_instance_stop("nonexistent_id"));
    REQUIRE_FALSE(mgr.signal_instance_stop("../bad"));
    REQUIRE_FALSE(mgr.signal_instance_stop(created->id));

    auto sig = mgr.create_stop_signal(created->id);
    REQUIRE(sig.has_value());
    REQUIRE(sig->valid());
    REQUIRE_FALSE(sig->is_signaled());

    REQUIRE(mgr.signal_instance_stop(created->id));
    REQUIRE(sig->is_signaled());

    sig->release();
    REQUIRE_FALSE(sig->valid());
    REQUIRE_FALSE(mgr.signal_instance_stop(created->id));

    // Rotate swaps width <-> height atomically while preserving identity.
    const std::string orig_imei = created->imei;
    const std::string orig_ssid = created->wifi_ssid;
    const uint16_t orig_port = created->adb_port;

    auto rot1 = mgr.rotate_instance_display(created->id);
    REQUIRE(rot1.has_value());
    REQUIRE(rot1->width == 1080u);
    REQUIRE(rot1->height == 1920u);
    REQUIRE(rot1->imei == orig_imei);
    REQUIRE(rot1->wifi_ssid == orig_ssid);
    REQUIRE(rot1->adb_port == orig_port);

    auto loaded = mgr.load_instance(created->id);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->width == 1080u);
    REQUIRE(loaded->height == 1920u);

    auto rot2 = mgr.rotate_instance_display(created->id);
    REQUIRE(rot2.has_value());
    REQUIRE(rot2->width == 1920u);
    REQUIRE(rot2->height == 1080u);

    REQUIRE_FALSE(mgr.rotate_instance_display("missing_id").has_value());
    REQUIRE_FALSE(mgr.rotate_instance_display("../escape").has_value());
}

TEST_CASE("Hardware-aware backend resolution and apply_hardware_defaults match Phase 6D.1 tiers", "[instance]") {
    using qiv::gfx::GfxBackendChoice;
    using qiv::gfx::resolve_gfx_backend_for_hardware;

    // Decision D2 (Phase 7B.6B): Auto promotes Vulkan on verified interop-ready GPUs and
    // falls back to ANGLE on low-RAM/legacy GPUs (prefer_angle_auto=true) or failed interop.
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Auto, true, true) == GfxBackendChoice::Angle);
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Auto, true, false) == GfxBackendChoice::Angle);
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Auto, false, true) == GfxBackendChoice::Vulkan);
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Auto, false, false) == GfxBackendChoice::Angle);

    // Explicit CLI/settings overrides always win over hardware preference (falling back to ANGLE if Vulkan unavailable).
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Vulkan, true, true) == GfxBackendChoice::Vulkan);
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Vulkan, true, false) == GfxBackendChoice::Angle);
    REQUIRE(resolve_gfx_backend_for_hardware(GfxBackendChoice::Angle, false, true) == GfxBackendChoice::Angle);

    const auto laptop = qiv::shell::classify_hardware(8ULL << 30, 8);
    qiv::app::InstanceConfig laptop_cfg{};
    qiv::app::apply_hardware_defaults(laptop_cfg, laptop);
    REQUIRE(laptop_cfg.profile == qiv::app::AndroidProfile::Low);
    REQUIRE(laptop_cfg.vcpu_count == 2u);
    REQUIRE(laptop_cfg.ram_mb == 1024u);
    REQUIRE(laptop_cfg.width == 1280u);
    REQUIRE(laptop_cfg.height == 720u);
    REQUIRE(laptop_cfg.dpi == 320u);
    REQUIRE(laptop_cfg.refresh_hz == 60u);
    REQUIRE(laptop_cfg.smart_memory_reclaim == true);

    const auto desktop = qiv::shell::classify_hardware(32ULL << 30, 16);
    qiv::app::InstanceConfig desk_cfg{};
    qiv::app::apply_hardware_defaults(desk_cfg, desktop);
    REQUIRE(desk_cfg.profile == qiv::app::AndroidProfile::Desktop);
    REQUIRE(desk_cfg.vcpu_count == 4u);
    REQUIRE(desk_cfg.ram_mb == 4096u);
    REQUIRE(desk_cfg.storage_gb == 64u);
    REQUIRE(desk_cfg.width == 1920u);
    REQUIRE(desk_cfg.height == 1080u);
    REQUIRE(desk_cfg.dpi == 320u);
    REQUIRE(desk_cfg.refresh_hz == 120u);
}

TEST_CASE("Universal compute_recommended_dpi and auto_dpi rotate behavior cover all resolutions and orientations", "[instance]") {
    using qiv::app::compute_recommended_dpi;

    // Landscape presets & ultrawide/laptop custom dimensions snap to standard Play Store buckets.
    REQUIRE(compute_recommended_dpi(960u, 540u) == 240u);
    REQUIRE(compute_recommended_dpi(1280u, 720u) == 320u);
    REQUIRE(compute_recommended_dpi(1366u, 768u) == 320u);
    REQUIRE(compute_recommended_dpi(1600u, 900u) == 320u);
    REQUIRE(compute_recommended_dpi(1920u, 1080u) == 320u);
    REQUIRE(compute_recommended_dpi(2560u, 1080u) == 320u);
    REQUIRE(compute_recommended_dpi(2560u, 1440u) == 420u);
    REQUIRE(compute_recommended_dpi(3840u, 2160u) == 480u);

    // Portrait 16:9 and 20:9 presets snap to standard {240, 320, 420, 480, 640} buckets with sw < 600 dp.
    REQUIRE(compute_recommended_dpi(540u, 960u) == 240u);
    REQUIRE(compute_recommended_dpi(720u, 1280u) == 320u);
    REQUIRE(compute_recommended_dpi(720u, 1600u) == 320u);
    REQUIRE(compute_recommended_dpi(1080u, 1920u) == 420u);
    REQUIRE(compute_recommended_dpi(1080u, 2400u) == 420u);
    REQUIRE(compute_recommended_dpi(1440u, 2560u) == 480u);
    REQUIRE(compute_recommended_dpi(1440u, 3200u) == 480u);
    REQUIRE(compute_recommended_dpi(2160u, 3840u) == 640u);

    // Exhaustive invariant across Portrait grid [540..2160] x [960..3840]: sw = min(w,h)*160/dpi < 600 dp.
    for (uint32_t w = 540u; w <= 2160u; w += 180u) {
        for (uint32_t h = w + 180u; h <= 3840u; h += 360u) {
            const uint32_t dpi = compute_recommended_dpi(w, h);
            REQUIRE((dpi == 240u || dpi == 320u || dpi == 420u || dpi == 480u || dpi == 640u));
            const uint32_t sw_dp = (w * 160u) / dpi;
            REQUIRE(sw_dp < 600u);
        }
    }

    // Rotate with auto_dpi=true updates DPI cleanly (1920x1080@320 -> 1080x1920@420 -> 1920x1080@320),
    // while auto_dpi=false preserves manual custom DPI across rotate and JSON round-trip.
    TempDir tmp("qiv_inst_autodpi");
    const auto template_ud = tmp.path / "template_userdata.ext4.img";
    write_dummy_file(template_ud, "template_userdata");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("AutoDpiTest", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->auto_dpi == true);
    REQUIRE(created->width == 1920u);
    REQUIRE(created->height == 1080u);
    REQUIRE(created->dpi == 320u);

    auto rot_port = mgr.rotate_instance_display(created->id);
    REQUIRE(rot_port.has_value());
    REQUIRE(rot_port->width == 1080u);
    REQUIRE(rot_port->height == 1920u);
    REQUIRE(rot_port->dpi == 420u);

    auto rot_land = mgr.rotate_instance_display(created->id);
    REQUIRE(rot_land.has_value());
    REQUIRE(rot_land->width == 1920u);
    REQUIRE(rot_land->height == 1080u);
    REQUIRE(rot_land->dpi == 320u);

    // Switch to manual DPI (auto_dpi=false) and verify persistence + preservation across rotation.
    auto manual_cfg = *rot_land;
    manual_cfg.auto_dpi = false;
    manual_cfg.dpi = 320u;
    REQUIRE(mgr.save_instance(manual_cfg).has_value());
    auto loaded_manual = mgr.load_instance(created->id);
    REQUIRE(loaded_manual.has_value());
    REQUIRE(loaded_manual->auto_dpi == false);
    REQUIRE(loaded_manual->dpi == 320u);

    auto rot_manual = mgr.rotate_instance_display(created->id);
    REQUIRE(rot_manual.has_value());
    REQUIRE(rot_manual->width == 1080u);
    REQUIRE(rot_manual->height == 1920u);
    REQUIRE(rot_manual->dpi == 320u);
}

TEST_CASE("Verified device/GPU preset catalog, boot prop encoding, and Phase 6E InstanceConfig round-trip", "[instance][presets]") {
    const auto models = qiv::app::device_model_presets();
    REQUIRE(models.size() == 8u);
    REQUIRE(std::string_view(models[0].id) == "samsung_s26_ultra");
    REQUIRE(std::string_view(models[0].model) == "SM-S948B");

    // Verify manufacturer-accurate fields for all 8 curated Adreno tier devices + linked GPUs.
    const std::array<std::tuple<const char*, const char*, const char*, const char*>, 8> expected_oems = {{
        {"samsung_s26_ultra", "samsung", "SM-S948B", "m3q"},
        {"oneplus_15", "OnePlus", "CPH2747", "OP60FFL1"},
        {"xiaomi_17", "Xiaomi", "25113PN0EG", "pudding"},
        {"samsung_s23_ultra", "samsung", "SM-S918B", "dm3q"},
        {"oneplus_11", "OnePlus", "CPH2449", "OP594DL1"},
        {"xiaomi_13", "Xiaomi", "2211133G", "fuxi"},
        {"samsung_tab_s9_ultra", "samsung", "SM-X910", "gts9uwifi"},
        {"samsung_a36_5g", "samsung", "SM-A366B", "a36xq"},
    }};
    for (const auto& [id, brand, model, dev] : expected_oems) {
        const auto* p = qiv::app::find_device_model_preset(id);
        REQUIRE(p != nullptr);
        REQUIRE(std::string_view(p->brand) == brand);
        REQUIRE(std::string_view(p->model) == model);
        REQUIRE(std::string_view(p->device_code) == dev);
        REQUIRE(qiv::app::find_gpu_model_preset(p->default_gpu_preset_id) != nullptr);
        REQUIRE(p->recommended_tier_count >= 1u);
    }

    // Boot property value encoding must prevent whitespace/shell/cmdline injection (Review Focus #1).
    const auto enc_gpu = qiv::app::encode_boot_prop_value("Adreno (TM) 750");
    REQUIRE(enc_gpu.has_value());
    REQUIRE(enc_gpu->find(' ') == std::string::npos);
    REQUIRE(qiv::app::decode_boot_prop_value(*enc_gpu) == "Adreno (TM) 750");

    const auto enc_pixel = qiv::app::encode_boot_prop_value("Pixel 9 Pro XL");
    REQUIRE(enc_pixel.has_value());
    REQUIRE(qiv::app::decode_boot_prop_value(*enc_pixel) == "Pixel 9 Pro XL");

    REQUIRE_FALSE(qiv::app::encode_boot_prop_value("bad=1 init=/bin/sh").has_value());
    REQUIRE_FALSE(qiv::app::encode_boot_prop_value("bad;rm").has_value());
    REQUIRE_FALSE(qiv::app::encode_boot_prop_value("line\nbreak").has_value());
    REQUIRE_FALSE(qiv::app::encode_boot_prop_value("has~tilde").has_value());
    REQUIRE_FALSE(qiv::app::encode_boot_prop_value("").has_value());
    REQUIRE(qiv::app::encode_boot_prop_value(std::string(qiv::app::kMaxBootIdentityShortLen, 'A'), qiv::app::kMaxBootIdentityShortLen).has_value());
    REQUIRE_FALSE(qiv::app::encode_boot_prop_value(std::string(qiv::app::kMaxBootIdentityShortLen + 1u, 'A'), qiv::app::kMaxBootIdentityShortLen).has_value());
    REQUIRE(qiv::app::encode_boot_prop_value(std::string(qiv::app::kMaxBootIdentityLongLen, 'B'), qiv::app::kMaxBootIdentityLongLen).has_value());
    REQUIRE_FALSE(qiv::app::encode_boot_prop_value(std::string(qiv::app::kMaxBootIdentityLongLen + 1u, 'B'), qiv::app::kMaxBootIdentityLongLen).has_value());

    REQUIRE(qiv::app::is_valid_msisdn("+15550100123"));
    REQUIRE(qiv::app::is_valid_msisdn("01711000000"));
    REQUIRE_FALSE(qiv::app::is_valid_msisdn(""));
    REQUIRE_FALSE(qiv::app::is_valid_msisdn("abc123"));
    REQUIRE_FALSE(qiv::app::is_valid_msisdn("+155;rm"));

    // JSON persistence + legacy Phase 6D JSON backward-compatibility + cmdline emission.
    TempDir tmp("qiv_inst_phase6e");
    const auto stage = tmp.path / "stage";
    const auto kernel = tmp.path / "bzImage";
    const auto template_ud = stage / "userdata.ext4.img";
    write_dummy_file(kernel, "kernel");
    write_dummy_file(stage / "android-ramdisk.cpio.gz", "ramdisk");
    write_dummy_file(stage / "system.erofs.img", "system");
    write_dummy_file(stage / "vendor.erofs.img", "vendor");
    write_dummy_file(template_ud, "template_userdata");
    write_dummy_file(stage / qiv::app::kImageManifestFileName, qiv::app::format_matching_image_manifest_json());

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("GamerPhone", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->ram_mb == 4096u);
    REQUIRE(created->storage_gb == 64u);
    REQUIRE(created->model_preset_id == "samsung_s23_ultra");
    REQUIRE(created->gpu_preset_id == "adreno_740");
    REQUIRE_FALSE(created->identity_overrides_enabled);

    // Configure verified Samsung S23 Ultra + Adreno 740 + explicit opt-in + custom MSISDN + 128 GB sparse storage.
    created->storage_gb = 128u;
    created->shader_cache_max_mb = 512u;
    created->prefer_discrete_gpu = true;
    created->model_preset_id = "samsung_s23_ultra";
    created->device_brand = "samsung";
    created->device_manufacturer = "samsung";
    created->device_model = "SM-S918B";
    created->device_code = "dm3q";
    created->phone_number = "+14155550199";
    created->gpu_preset_id = "adreno_740";
    created->gpu_vendor = "Qualcomm";
    created->gpu_renderer = "Adreno (TM) 740";
    created->identity_overrides_enabled = true;
    REQUIRE(mgr.save_instance(*created).has_value());

    auto reloaded = mgr.load_instance(created->id);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->storage_gb == 128u);
    REQUIRE(reloaded->shader_cache_max_mb == 512u);
    REQUIRE(reloaded->prefer_discrete_gpu == true);
    REQUIRE(reloaded->model_preset_id == "samsung_s23_ultra");
    REQUIRE(reloaded->device_brand == "samsung");
    REQUIRE(reloaded->device_manufacturer == "samsung");
    REQUIRE(reloaded->device_model == "SM-S918B");
    REQUIRE(reloaded->device_code == "dm3q");
    REQUIRE(reloaded->phone_number == "+14155550199");
    REQUIRE(reloaded->gpu_preset_id == "adreno_740");
    REQUIRE(reloaded->gpu_vendor == "Qualcomm");
    REQUIRE(reloaded->gpu_renderer == "Adreno (TM) 740");
    REQUIRE(reloaded->identity_overrides_enabled);

    auto plan = qiv::app::build_android_launch_plan(
        stage, kernel, *reloaded, mgr.userdata_path(reloaded->id));
    REQUIRE(plan.has_value());
    REQUIRE(plan->cmdline.find("androidboot.qiv_low_ram=0") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_brand=samsung") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_manufacturer=samsung") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_model=SM-S918B") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_device=dm3q") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_msisdn=+14155550199") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_gpu_vendor=Qualcomm") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_gpu_renderer=Adreno~(TM)~740") != std::string::npos);
    // Phase 7B.4 (Review Focus #3): S3.6-gated SoC metadata emitted for catalog GPU presets when opted in.
    REQUIRE(plan->cmdline.find("androidboot.qiv_board_platform=kalama") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_soc_manufacturer=Qualcomm") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_soc_model=SM8550") != std::string::npos);

    // Low/High tier GPU presets emit matching SoC metadata (parrot/SM6475 and sun/SM8750).
    {
        auto tier_cfg = *reloaded;
        tier_cfg.gpu_preset_id = "adreno_710";
        tier_cfg.gpu_renderer = "Adreno (TM) 710";
        const auto p710 = qiv::app::build_android_launch_plan(stage, kernel, tier_cfg, mgr.userdata_path(tier_cfg.id));
        REQUIRE(p710.has_value());
        REQUIRE(p710->cmdline.find("androidboot.qiv_board_platform=parrot") != std::string::npos);
        REQUIRE(p710->cmdline.find("androidboot.qiv_soc_model=SM6475") != std::string::npos);

        tier_cfg.gpu_preset_id = "adreno_840";
        tier_cfg.gpu_renderer = "Adreno (TM) 840";
        const auto p840 = qiv::app::build_android_launch_plan(stage, kernel, tier_cfg, mgr.userdata_path(tier_cfg.id));
        REQUIRE(p840.has_value());
        REQUIRE(p840->cmdline.find("androidboot.qiv_board_platform=sun") != std::string::npos);
        REQUIRE(p840->cmdline.find("androidboot.qiv_soc_model=SM8750") != std::string::npos);
    }

    // Review Focus #3: When identity overrides are OFF, ZERO SoC metadata tokens may leak onto cmdline.
    {
        auto neutral_cfg = *reloaded;
        neutral_cfg.identity_overrides_enabled = false;
        const auto neutral_plan = qiv::app::build_android_launch_plan(
            stage, kernel, neutral_cfg, mgr.userdata_path(neutral_cfg.id));
        REQUIRE(neutral_plan.has_value());
        REQUIRE(neutral_plan->cmdline.find("androidboot.qiv_board_platform=") == std::string::npos);
        REQUIRE(neutral_plan->cmdline.find("androidboot.qiv_soc_manufacturer=") == std::string::npos);
        REQUIRE(neutral_plan->cmdline.find("androidboot.qiv_soc_model=") == std::string::npos);
    }

    // Low RAM (< 3072 MiB) forces qiv_low_ram=1, while default GPU omits GPU & SoC override tokens.
    reloaded->ram_mb = 2048u;
    reloaded->gpu_preset_id = "default";
    reloaded->gpu_vendor.clear();
    reloaded->gpu_renderer.clear();
    auto low_plan = qiv::app::build_android_launch_plan(
        stage, kernel, *reloaded, mgr.userdata_path(reloaded->id));
    REQUIRE(low_plan.has_value());
    REQUIRE(low_plan->cmdline.find("androidboot.qiv_low_ram=1") != std::string::npos);
    REQUIRE(low_plan->cmdline.find("androidboot.qiv_gpu_renderer=") == std::string::npos);
    REQUIRE(low_plan->cmdline.find("androidboot.qiv_board_platform=") == std::string::npos);

    // Custom GPU with vendor-only still emits androidboot.qiv_gpu_vendor cleanly and omits bogus SoC tokens.
    reloaded->gpu_preset_id = "custom";
    reloaded->gpu_vendor = "ARM";
    reloaded->gpu_renderer.clear();
    auto custom_vendor_plan = qiv::app::build_android_launch_plan(
        stage, kernel, *reloaded, mgr.userdata_path(reloaded->id));
    REQUIRE(custom_vendor_plan.has_value());
    REQUIRE(custom_vendor_plan->cmdline.find("androidboot.qiv_gpu_vendor=ARM") != std::string::npos);
    REQUIRE(custom_vendor_plan->cmdline.find("androidboot.qiv_gpu_renderer=") == std::string::npos);
    REQUIRE(custom_vendor_plan->cmdline.find("androidboot.qiv_board_platform=") == std::string::npos);
    REQUIRE(custom_vendor_plan->cmdline.find("androidboot.qiv_soc_model=") == std::string::npos);

    // Legacy Phase 6D JSON without Phase 6E keys loads cleanly with safe upgrade defaults.
    const auto legacy_dir = tmp.path / "instances" / "legacy6d";
    std::filesystem::create_directories(legacy_dir);
    write_dummy_file(legacy_dir / "userdata.ext4.img", "legacy_ud");
    write_dummy_file(
        legacy_dir / "instance.json",
        "{\n  \"id\": \"legacy6d\",\n  \"name\": \"Legacy\",\n  \"profile\": \"desktop\",\n"
        "  \"vcpu_count\": 4,\n  \"ram_mb\": 2048,\n  \"width\": 1920,\n  \"height\": 1080,\n"
        "  \"dpi\": 280,\n  \"refresh_hz\": 60\n}\n");
    auto legacy = mgr.load_instance("legacy6d");
    REQUIRE(legacy.has_value());
    REQUIRE(legacy->storage_gb == 32u);
    REQUIRE(legacy->shader_cache_max_mb == 256u);
    REQUIRE(legacy->prefer_discrete_gpu == true);
    REQUIRE(legacy->model_preset_id == "samsung_s23_ultra");
    REQUIRE(legacy->gpu_preset_id == "adreno_740");
    REQUIRE_FALSE(legacy->identity_overrides_enabled);
}

TEST_CASE("ensure_userdata_sparse_size grows NTFS sparse userdata safely without shrinking or data loss", "[instance][storage]") {
    TempDir tmp("qiv_inst_sparse");
    const auto img = tmp.path / "userdata.ext4.img";
    {
        std::ofstream ofs(img, std::ios::binary | std::ios::trunc);
        REQUIRE(ofs.is_open());
        std::string payload(1024u * 1024u, '\0');
        const std::string sentinel = "QIV_EXT4_SENTINEL_PRESERVE_ME_2026";
        std::copy(sentinel.begin(), sentinel.end(), payload.begin() + 1024);
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }

    // Grow 1 MiB -> 16 GB decimal sparse NTFS file (minus OS reserve, 4 MiB aligned).
    const auto grown = qiv::app::ensure_userdata_sparse_size(img, 16u);
    INFO((grown.has_value() ? std::string("OK") : grown.error()));
    REQUIRE(grown.has_value());
    const uint64_t expected_16gb = qiv::app::compute_userdata_logical_bytes(16u);
    REQUIRE(grown->logical_bytes == expected_16gb);
    REQUIRE(grown->is_sparse);
    REQUIRE(grown->allocated_bytes < (8ULL << 20));

    // Grow-only guard: requesting 4 GB on an already-16 GB image MUST NOT shrink it.
    const auto no_shrink = qiv::app::ensure_userdata_sparse_size(img, 4u);
    REQUIRE(no_shrink.has_value());
    REQUIRE(no_shrink->logical_bytes == expected_16gb);

    // Sentinel payload at offset 1024 must remain byte-exact.
    {
        std::ifstream ifs(img, std::ios::binary);
        REQUIRE(ifs.is_open());
        ifs.seekg(1024);
        std::string readback(34u, '\0');
        ifs.read(readback.data(), static_cast<std::streamsize>(readback.size()));
        REQUIRE(readback == "QIV_EXT4_SENTINEL_PRESERVE_ME_2026");
    }

    // Query stats matches grown size.
    const auto stats = qiv::app::query_userdata_storage_stats(img);
    REQUIRE(stats.has_value());
    REQUIRE(stats->logical_bytes == expected_16gb);
    REQUIRE(stats->allocated_bytes < (8ULL << 20));

    // Cloning a 16 GiB sparse instance must preserve NTFS sparseness without materializing zeros.
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("SparseSrc", img, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    const auto cloned_stats = qiv::app::query_userdata_storage_stats(mgr.userdata_path(created->id));
    REQUIRE(cloned_stats.has_value());
    REQUIRE(cloned_stats->logical_bytes == expected_16gb);
    REQUIRE(cloned_stats->allocated_bytes < (16ULL << 20));
}

TEST_CASE("Phase 6H camera_source sanitization, JSON round-trip, and legacy/BOM load safety", "[instance][phase6h][camera]") {
    using qiv::app::sanitize_camera_source;

    REQUIRE(qiv::app::InstanceConfig{}.camera_source == "auto_webcam");
    REQUIRE(sanitize_camera_source("auto_webcam") == "auto_webcam");
    REQUIRE(sanitize_camera_source("virtual") == "virtual");
    REQUIRE(sanitize_camera_source("screen_region") == "screen_region");
    REQUIRE(sanitize_camera_source("image_file") == "image_file");
    REQUIRE(sanitize_camera_source("video_file") == "video_file");
    REQUIRE(sanitize_camera_source("webcam:0123456789abcdef") == "webcam:0123456789abcdef");

    // camera_media_path sanitization rejects control chars & >512 bytes fail-closed.
    REQUIRE(qiv::app::sanitize_camera_media_path("C:\\media\\qr.png") == "C:\\media\\qr.png");
    REQUIRE(qiv::app::sanitize_camera_media_path("bad\npath.png").empty());
    REQUIRE(qiv::app::sanitize_camera_media_path(std::string(600u, 'a')).empty());

    // Minor #8: validate_camera_media_file strictly rejects invalid UTF-8 bytes via MB_ERR_INVALID_CHARS.
    {
        const auto bad_utf8 = qiv::app::validate_camera_media_file("image_file", std::string("C:\\bad\xFF\xFE.png"));
        REQUIRE_FALSE(bad_utf8.has_value());
        CHECK(bad_utf8.error().find("UTF-8") != std::string::npos);
    }

    // classify_settings_diff treats camera_media_path changes as live-applicable (zero reboot).
    {
        qiv::app::InstanceConfig a{};
        qiv::app::InstanceConfig b = a;
        b.camera_media_path = "C:\\media\\demo.mp4";
        const auto d = qiv::app::classify_settings_diff(a, b);
        REQUIRE(d.live_changed);
        REQUIRE_FALSE(d.boot_only_changed);
    }

    // Invalid / injection strings must fall back cleanly to "auto_webcam".
    REQUIRE(sanitize_camera_source("") == "auto_webcam");
    REQUIRE(sanitize_camera_source("webcam:") == "auto_webcam");
    REQUIRE(sanitize_camera_source("webcam:../etc/passwd") == "auto_webcam");
    REQUIRE(sanitize_camera_source("webcam:has space") == "auto_webcam");
    REQUIRE(sanitize_camera_source("invalid_source") == "auto_webcam");

    TempDir tmp("qiv_inst_cam");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "ud");
    qiv::app::InstanceManager mgr(tmp.path / "instances");

    auto created = mgr.create_instance("CamInst", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->camera_source == "auto_webcam");

    for (const char* mode : {"virtual", "screen_region", "image_file", "video_file", "webcam:a1b2c3d4e5f60718"}) {
        created->camera_source = mode;
        created->camera_media_path = "C:\\Temp\\camera_qr.png";
        REQUIRE(mgr.save_instance(*created).has_value());
        auto reloaded = mgr.load_instance(created->id);
        REQUIRE(reloaded.has_value());
        REQUIRE(reloaded->camera_source == mode);
        REQUIRE(reloaded->camera_media_path == "C:\\Temp\\camera_qr.png");
    }

    // Legacy JSON without camera_source (and with optional UTF-8 BOM) loads safely with "auto_webcam".
    const auto bom_dir = tmp.path / "instances" / "bomcam";
    std::filesystem::create_directories(bom_dir);
    write_dummy_file(bom_dir / "userdata.ext4.img", "ud");
    write_dummy_file(
        bom_dir / "instance.json",
        "\xEF\xBB\xBF{\n  \"id\": \"bomcam\",\n  \"name\": \"BomCam\",\n  \"profile\": \"desktop\",\n"
        "  \"vcpu_count\": 4,\n  \"ram_mb\": 4096,\n  \"width\": 1920,\n  \"height\": 1080,\n"
        "  \"dpi\": 280,\n  \"refresh_hz\": 60\n}\n");
    auto bom_loaded = mgr.load_instance("bomcam");
    REQUIRE(bom_loaded.has_value());
    REQUIRE(bom_loaded->camera_source == "auto_webcam");
}

TEST_CASE("InstanceManager allows deleting any non-running instance (including default) whenever at least one other remains", "[instance]") {
    TempDir tmp("qiv_inst_delete_rule");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "CLEAN_TEMPLATE");

    qiv::app::InstanceManager mgr(tmp.path / "instances");

    // Empty root prefers "default" so first-run bootstrap creates it cleanly.
    REQUIRE(mgr.resolve_preferred_instance_id() == "default");
    REQUIRE_FALSE(mgr.delete_instance("default").has_value());

    // Create default instance; when it is the sole instance, deletion is refused.
    auto def = mgr.ensure_default_instance(template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(def.has_value());
    REQUIRE(mgr.list_instances().size() == 1u);
    REQUIRE(mgr.resolve_preferred_instance_id() == "default");
    {
        const auto sole_del = mgr.delete_instance("default");
        REQUIRE_FALSE(sole_del.has_value());
        REQUIRE(sole_del.error().find("at least one instance must remain") != std::string::npos);
        REQUIRE(mgr.list_instances().size() == 1u);
    }

    // Add a second instance ("Xiaomi 17"); both are now deletable when stopped, unless running.
    auto xiaomi = mgr.create_instance("Xiaomi 17", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(xiaomi.has_value());
    REQUIRE(mgr.list_instances().size() == 2u);
    REQUIRE(mgr.resolve_preferred_instance_id() == "default");

    // Non-existent ID must still fail cleanly even with 2+ instances present.
    REQUIRE_FALSE(mgr.delete_instance("nonexistent-id").has_value());

    // Running (locked) default instance cannot be deleted even while Xiaomi 17 exists.
    {
        auto lock = mgr.acquire_lock("default");
        REQUIRE(lock.has_value());
        const auto running_del = mgr.delete_instance("default");
        REQUIRE_FALSE(running_del.has_value());
        REQUIRE(running_del.error().find("running") != std::string::npos);
    }

    // Once powered off, default IS deletable because Xiaomi 17 remains.
    REQUIRE(mgr.delete_instance("default").has_value());
    const auto remaining = mgr.list_instances();
    REQUIRE(remaining.size() == 1u);
    REQUIRE(remaining.front().id == xiaomi->id);
    REQUIRE_FALSE(std::filesystem::exists(mgr.instance_dir("default")));

    // Preferred instance now resolves to the remaining Xiaomi 17 (never resurrects "default").
    REQUIRE(mgr.resolve_preferred_instance_id() == xiaomi->id);

    // Deleting the sole remaining non-default instance is now blocked.
    {
        const auto last_del = mgr.delete_instance(xiaomi->id);
        REQUIRE_FALSE(last_del.has_value());
        REQUIRE(last_del.error().find("at least one instance must remain") != std::string::npos);
        REQUIRE(mgr.list_instances().size() == 1u);
    }
}

TEST_CASE("Phase 7B.4 display/FPS/window InstanceConfig persistence, hostile JSON sanitization and live diff",
          "[instance][phase7b4][display]") {
    TempDir tmp("qiv_inst_7b4_disp");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "ud");
    qiv::app::InstanceManager mgr(tmp.path / "instances");

    auto created = mgr.create_instance("Display7B4", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->max_fps == 60u);
    REQUIRE_FALSE(created->show_fps_overlay);
    REQUIRE_FALSE(created->idle_fps_reduction_enabled);
    REQUIRE(created->idle_fps_limit == 15u);
    REQUIRE(created->remember_window_geometry);
    REQUIRE(created->window_pos_x == INT32_MIN);
    REQUIRE(created->window_pos_y == INT32_MIN);
    REQUIRE(created->window_client_w == 0u);
    REQUIRE(created->window_client_h == 0u);
    REQUIRE_FALSE(created->custom_cursor);

    // Round-trip all Phase 7B.4 display/FPS/window fields cleanly.
    created->max_fps = 120u;
    created->show_fps_overlay = true;
    created->idle_fps_reduction_enabled = true;
    created->idle_fps_limit = 30u;
    created->remember_window_geometry = false;
    created->window_pos_x = 180;
    created->window_pos_y = 95;
    created->window_client_w = 1324u;
    created->window_client_h = 760u;
    created->custom_cursor = true;
    REQUIRE(mgr.save_instance(*created).has_value());

    const auto reloaded = mgr.load_instance(created->id);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->max_fps == 120u);
    REQUIRE(reloaded->show_fps_overlay);
    REQUIRE(reloaded->idle_fps_reduction_enabled);
    REQUIRE(reloaded->idle_fps_limit == 30u);
    REQUIRE_FALSE(reloaded->remember_window_geometry);
    REQUIRE(reloaded->window_pos_x == 180);
    REQUIRE(reloaded->window_pos_y == 95);
    REQUIRE(reloaded->window_client_w == 1324u);
    REQUIRE(reloaded->window_client_h == 760u);
    REQUIRE(reloaded->custom_cursor);

    // Review Focus #3: Hostile JSON values sanitize fail-closed.
    const auto hostile_dir = tmp.path / "instances" / "hostiledisp";
    std::filesystem::create_directories(hostile_dir);
    write_dummy_file(hostile_dir / "userdata.ext4.img", "ud");
    write_dummy_file(
        hostile_dir / "instance.json",
        "{\n"
        "  \"id\": \"hostiledisp\",\n"
        "  \"name\": \"Hostile\",\n"
        "  \"max_fps\": 999,\n"
        "  \"idle_fps_limit\": 0,\n"
        "  \"window_pos_x\": -99999,\n"
        "  \"window_pos_y\": 99999,\n"
        "  \"window_client_w\": 50000,\n"
        "  \"window_client_h\": 50\n"
        "}\n");
    const auto hostile = mgr.load_instance("hostiledisp");
    REQUIRE(hostile.has_value());
    REQUIRE(hostile->max_fps == 60u);
    REQUIRE(hostile->idle_fps_limit == 15u);
    REQUIRE(hostile->window_pos_x == INT32_MIN);
    REQUIRE(hostile->window_pos_y == INT32_MIN);
    REQUIRE(hostile->window_client_w == 0u);
    REQUIRE(hostile->window_client_h == 0u);

    // classify_settings_diff: every new Display UX preference applies live (boot_only_changed == false).
    auto check_live_only = [&](auto mutator) {
        qiv::app::InstanceConfig a{};
        qiv::app::InstanceConfig b = a;
        mutator(b);
        const auto d = qiv::app::classify_settings_diff(a, b);
        REQUIRE(d.live_changed);
        REQUIRE_FALSE(d.boot_only_changed);
    };
    check_live_only([](auto& c) { c.max_fps = 120u; });
    check_live_only([](auto& c) { c.refresh_hz = 120u; c.max_fps = 120u; });
    check_live_only([](auto& c) { c.refresh_hz = 144u; });
    check_live_only([](auto& c) { c.refresh_hz = 165u; c.max_fps = 165u; });
    check_live_only([](auto& c) { c.refresh_hz = 240u; c.max_fps = 240u; });
    check_live_only([](auto& c) { c.max_fps = 15u; });
    check_live_only([](auto& c) { c.show_fps_overlay = true; });

    // Round-trip 165 Hz, 240 Hz, and 15 FPS cleanly; reject unsupported 360/480 fail-closed to 60.
    created->refresh_hz = 165u;
    created->max_fps = 165u;
    REQUIRE(mgr.save_instance(*created).has_value());
    const auto reloaded_165 = mgr.load_instance(created->id);
    REQUIRE(reloaded_165.has_value());
    REQUIRE(reloaded_165->refresh_hz == 165u);
    REQUIRE(reloaded_165->max_fps == 165u);

    created->refresh_hz = 240u;
    created->max_fps = 240u;
    REQUIRE(mgr.save_instance(*created).has_value());
    const auto reloaded_240 = mgr.load_instance(created->id);
    REQUIRE(reloaded_240.has_value());
    REQUIRE(reloaded_240->refresh_hz == 240u);
    REQUIRE(reloaded_240->max_fps == 240u);

    created->max_fps = 15u;
    created->refresh_hz = 60u;
    REQUIRE(mgr.save_instance(*created).has_value());
    const auto reloaded_15 = mgr.load_instance(created->id);
    REQUIRE(reloaded_15.has_value());
    REQUIRE(reloaded_15->max_fps == 15u);

    created->max_fps = 360u;
    created->refresh_hz = 480u;
    qiv::app::sanitize_display_config(*created);
    REQUIRE(created->max_fps == 60u);
    REQUIRE(created->refresh_hz == 60u);
    check_live_only([](auto& c) { c.idle_fps_reduction_enabled = true; });
    check_live_only([](auto& c) { c.idle_fps_limit = 10u; });
    check_live_only([](auto& c) { c.remember_window_geometry = false; });
    check_live_only([](auto& c) { c.custom_cursor = true; });
    check_live_only([](auto& c) { c.vsync = false; });
}

TEST_CASE("Phase 7B.7 gnss_use_ip_center persistence, live diff, and Local\\ location picker IPC names",
          "[instance][phase7b7]") {
    TempDir tmp("qiv_inst_7b7_loc");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "ud");
    qiv::app::InstanceManager mgr(tmp.path / "instances");

    auto created = mgr.create_instance("LocPicker7B7", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE_FALSE(created->gnss_use_ip_center);

    created->gnss_use_ip_center = true;
    REQUIRE(mgr.save_instance(*created).has_value());
    const auto reloaded = mgr.load_instance(created->id);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->gnss_use_ip_center);

    qiv::app::InstanceConfig a{};
    qiv::app::InstanceConfig b = a;
    b.gnss_use_ip_center = true;
    const auto diff = qiv::app::classify_settings_diff(a, b);
    REQUIRE(diff.live_changed);
    REQUIRE_FALSE(diff.boot_only_changed);
    REQUIRE_FALSE(qiv::app::has_non_gnss_settings_diff(a, b));

    const auto mtx = qiv::app::ipc_location_picker_mutex_name(tmp.path / "instances", created->id);
    const auto shm = qiv::app::ipc_location_picker_hwnd_shm_name(tmp.path / "instances", created->id);
    REQUIRE(mtx.starts_with(L"Local\\QivPlayer_"));
    REQUIRE(shm.starts_with(L"Local\\QivPlayer_"));
    REQUIRE(mtx != shm);
}

TEST_CASE("Phase 7B.7 Developer options: adb_enabled persistence, boot-only diff, launch plan isolation, and loopback-only invariant",
          "[instance][adb][phase7b7]") {
    TempDir tmp("qiv_inst_7b7_dev");
    const auto template_ud = tmp.path / "template.img";
    const auto android_dir = tmp.path / "aosp";
    std::filesystem::create_directories(android_dir);
    write_dummy_file(template_ud, "ud");
    write_dummy_file(android_dir / "system.erofs.img", "sys");
    write_dummy_file(android_dir / "vendor.erofs.img", "vnd");
    write_dummy_file(android_dir / "userdata.ext4.img", "ud");
    write_dummy_file(android_dir / "android-ramdisk.cpio.gz", "rd");
    write_dummy_file(
        android_dir / qiv::app::kImageManifestFileName,
        qiv::app::format_matching_image_manifest_json());
    const auto kernel_path = tmp.path / "bzImage";
    write_dummy_file(kernel_path, "kern");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("DevOpts7B7", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->adb_enabled);
    const uint16_t orig_port = created->adb_port;
    REQUIRE(orig_port >= 5555u);

    // Disable ADB: preserves adb_port in instance.json while setting adb_enabled=false.
    created->adb_enabled = false;
    REQUIRE(mgr.save_instance(*created).has_value());
    const auto reloaded = mgr.load_instance(created->id);
    REQUIRE(reloaded.has_value());
    REQUIRE_FALSE(reloaded->adb_enabled);
    REQUIRE(reloaded->adb_port == orig_port);

    // classify_settings_diff classifies adb_enabled as boot-only.
    qiv::app::InstanceConfig a{};
    qiv::app::InstanceConfig b = a;
    b.adb_enabled = false;
    const auto diff = qiv::app::classify_settings_diff(a, b);
    REQUIRE_FALSE(diff.live_changed);
    REQUIRE(diff.boot_only_changed);

    // build_android_launch_plan yields plan.adb_port == 0 when adb_enabled == false,
    // and preserves adb_port when adb_enabled == true.
    const auto disabled_plan = qiv::app::build_android_launch_plan(
        android_dir, kernel_path, *reloaded, mgr.userdata_path(reloaded->id));
    REQUIRE(disabled_plan.has_value());
    REQUIRE(disabled_plan->adb_port == 0u);

    qiv::app::InstanceConfig enabled_cfg = *reloaded;
    enabled_cfg.adb_enabled = true;
    const auto enabled_plan = qiv::app::build_android_launch_plan(
        android_dir, kernel_path, enabled_cfg, mgr.userdata_path(reloaded->id));
    REQUIRE(enabled_plan.has_value());
    REQUIRE(enabled_plan->adb_port == orig_port);

    // Review Focus #5: QivAdbBridge must never contain INADDR_ANY or 0.0.0.0 bind paths.
    {
        const auto p = std::filesystem::path(QIV_SOURCE_DIR) / "host/devices/qiv_adb.cpp";
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.is_open());
        const std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        CHECK(src.find("INADDR_ANY") == std::string::npos);
        CHECK(src.find("0.0.0.0") == std::string::npos);
    }
}

TEST_CASE("InstanceManager assigns persistent UUIDv4 and regenerates on clone", "[instance_manager][phase7b8]") {
    using qiv::app::generate_instance_uuid;
    using qiv::app::is_valid_instance_uuid;

    REQUIRE(is_valid_instance_uuid("550e8400-e29b-41d4-8716-446655440000"));
    REQUIRE(is_valid_instance_uuid("550e8400-e29b-41d4-9716-446655440000"));
    REQUIRE(is_valid_instance_uuid("550e8400-e29b-41d4-a716-446655440000"));
    REQUIRE(is_valid_instance_uuid("550e8400-e29b-41d4-b716-446655440000"));

    // Reject uppercase, wrong version digit, wrong variant nibble, traversal, and bad lengths.
    REQUIRE_FALSE(is_valid_instance_uuid("550E8400-E29B-41D4-A716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-41d4-A716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-31d4-a716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-51d4-a716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-41d4-0716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-41d4-c716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-41d4-f716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("../550e8400-e29b-41d4-a716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid(".."));
    REQUIRE_FALSE(is_valid_instance_uuid(""));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-41d4-a716-44665544000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400-e29b-41d4-a716-4466554400000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550e8400_e29b-41d4-a716-446655440000"));
    REQUIRE_FALSE(is_valid_instance_uuid("550g8400-e29b-41d4-a716-446655440000"));

    const std::string g1 = generate_instance_uuid();
    const std::string g2 = generate_instance_uuid();
    REQUIRE(is_valid_instance_uuid(g1));
    REQUIRE(is_valid_instance_uuid(g2));
    REQUIRE(g1 != g2);

    TempDir tmp("qiv_inst_uuid");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "CLEAN_TEMPLATE");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    REQUIRE(mgr.developer_root() == (tmp.path / "instances" / ".developer"));
    REQUIRE(mgr.developer_instance_dir("../escape").empty());
    REQUIRE(mgr.developer_instance_dir("not-a-uuid").empty());

    auto def = mgr.ensure_default_instance(template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(def.has_value());
    REQUIRE(is_valid_instance_uuid(def->instance_uuid));

    auto created = mgr.create_instance("UuidSource", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(is_valid_instance_uuid(created->instance_uuid));
    REQUIRE(created->instance_uuid != def->instance_uuid);

    // Clone must generate a strictly distinct UUID and never copy .developer/<src_uuid>/ state.
    const auto src_dev_dir = mgr.developer_instance_dir(created->instance_uuid);
    REQUIRE_FALSE(src_dev_dir.empty());
    write_dummy_file(src_dev_dir / "state.json", "{\"mode\":\"rooted\"}");

    auto cloned = mgr.clone_instance(created->id, "UuidClone");
    REQUIRE(cloned.has_value());
    REQUIRE(is_valid_instance_uuid(cloned->instance_uuid));
    REQUIRE(cloned->instance_uuid != created->instance_uuid);
    REQUIRE_FALSE(mgr.has_developer_workspace(cloned->instance_uuid));
    REQUIRE_FALSE(std::filesystem::exists(mgr.developer_instance_dir(cloned->instance_uuid)));

    // Legacy instance.json missing "instance_uuid" migrates on load_instance and persists stably.
    const auto legacy_dir = tmp.path / "instances" / "legacyuuid";
    std::filesystem::create_directories(legacy_dir);
    write_dummy_file(legacy_dir / "userdata.ext4.img", "ud");
    write_dummy_file(
        legacy_dir / "instance.json",
        "{\n  \"id\": \"legacyuuid\",\n  \"name\": \"LegacyUuid\",\n  \"profile\": \"desktop\",\n"
        "  \"vcpu_count\": 4,\n  \"ram_mb\": 4096,\n  \"width\": 1920,\n  \"height\": 1080,\n"
        "  \"dpi\": 320,\n  \"refresh_hz\": 60\n}\n");

    auto migrated1 = mgr.load_instance("legacyuuid");
    REQUIRE(migrated1.has_value());
    REQUIRE(is_valid_instance_uuid(migrated1->instance_uuid));
    auto migrated2 = mgr.load_instance("legacyuuid");
    REQUIRE(migrated2.has_value());
    REQUIRE(migrated2->instance_uuid == migrated1->instance_uuid);

    // Fail closed if legacy instance.json cannot be persisted with a new UUID.
    const auto ro_dir = tmp.path / "instances" / "readonlyuuid";
    std::filesystem::create_directories(ro_dir);
    write_dummy_file(ro_dir / "userdata.ext4.img", "ud");
    const auto ro_cfg_path = ro_dir / "instance.json";
    write_dummy_file(
        ro_cfg_path,
        "{\n  \"id\": \"readonlyuuid\",\n  \"name\": \"ReadOnlyUuid\"\n}\n");
    REQUIRE(SetFileAttributesW(ro_cfg_path.c_str(), FILE_ATTRIBUTE_READONLY) != FALSE);
    const auto ro_res = mgr.load_instance("readonlyuuid");
    (void)SetFileAttributesW(ro_cfg_path.c_str(), FILE_ATTRIBUTE_NORMAL);
    REQUIRE_FALSE(ro_res.has_value());
}

TEST_CASE("InstanceManager blocks delete when developer workspace exists and skips .developer dir", "[instance_manager][phase7b8]") {
    TempDir tmp("qiv_inst_dev_guard");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "CLEAN_TEMPLATE");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto def = mgr.ensure_default_instance(template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(def.has_value());
    auto inst = mgr.create_instance("RootedGuest", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst.has_value());

    const auto dev_state = mgr.developer_instance_dir(inst->instance_uuid) / "state.json";
    write_dummy_file(dev_state, "{\"mode\":\"rooted\"}");
    REQUIRE(mgr.has_developer_workspace(inst->instance_uuid));

    const auto listed = mgr.list_instances();
    REQUIRE(listed.size() == 2u);

    const auto blocked = mgr.delete_instance(inst->id);
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().find("developer workspace") != std::string::npos);
    REQUIRE(std::filesystem::exists(mgr.config_path(inst->id)));
    REQUIRE(std::filesystem::exists(dev_state));

    std::error_code ec;
    std::filesystem::remove_all(mgr.developer_instance_dir(inst->instance_uuid), ec);
    REQUIRE_FALSE(ec);
    REQUIRE_FALSE(mgr.has_developer_workspace(inst->instance_uuid));

    REQUIRE(mgr.delete_instance(inst->id).has_value());
    REQUIRE_FALSE(std::filesystem::exists(mgr.instance_dir(inst->id)));
}

TEST_CASE("load_stock_instance_strict never recreates missing stock userdata", "[instance_manager][phase7b8]") {
    TempDir tmp("qiv_inst_strict_stock");
    const auto template_ud = tmp.path / "template.img";
    write_dummy_file(template_ud, "CLEAN_TEMPLATE");

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto def = mgr.ensure_default_instance(template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(def.has_value());

    const auto valid_strict = mgr.load_stock_instance_strict("default");
    REQUIRE(valid_strict.has_value());
    REQUIRE(valid_strict->id == "default");
    REQUIRE(valid_strict->instance_uuid == def->instance_uuid);

    std::error_code ec;
    std::filesystem::remove(mgr.userdata_path("default"), ec);
    REQUIRE_FALSE(ec);
    REQUIRE_FALSE(std::filesystem::exists(mgr.userdata_path("default")));

    const auto missing_strict = mgr.load_stock_instance_strict("default");
    REQUIRE_FALSE(missing_strict.has_value());
    CHECK(missing_strict.error().find("stockMissing") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(mgr.userdata_path("default")));

    // Directory masquerading as userdata.ext4.img must also be rejected without recreation.
    std::filesystem::create_directories(mgr.userdata_path("default"), ec);
    REQUIRE_FALSE(ec);
    const auto dir_strict = mgr.load_stock_instance_strict("default");
    REQUIRE_FALSE(dir_strict.has_value());
    CHECK(dir_strict.error().find("stockMissing") != std::string::npos);
    REQUIRE(std::filesystem::is_directory(mgr.userdata_path("default"), ec));

    // Missing instance config also fails with stockMissing.
    const auto no_cfg_strict = mgr.load_stock_instance_strict("nonexistent-inst");
    REQUIRE_FALSE(no_cfg_strict.has_value());
    CHECK(no_cfg_strict.error().find("stockMissing") != std::string::npos);
}

TEST_CASE("has_developer_workspace fails closed on non-not-found Win32 errors", "[instance_manager][phase7b8]") {
    using qiv::app::win32_attr_implies_workspace_present;

    REQUIRE_FALSE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_FILE_NOT_FOUND));
    REQUIRE_FALSE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_PATH_NOT_FOUND));

    REQUIRE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_ACCESS_DENIED));
    REQUIRE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_SHARING_VIOLATION));
    REQUIRE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_LOCK_VIOLATION));
    REQUIRE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_CANT_ACCESS_FILE));
    REQUIRE(win32_attr_implies_workspace_present(INVALID_FILE_ATTRIBUTES, ERROR_IO_DEVICE));

    REQUIRE(win32_attr_implies_workspace_present(FILE_ATTRIBUTE_DIRECTORY, ERROR_SUCCESS));
    REQUIRE(win32_attr_implies_workspace_present(FILE_ATTRIBUTE_REPARSE_POINT, ERROR_SUCCESS));
    REQUIRE_FALSE(win32_attr_implies_workspace_present(FILE_ATTRIBUTE_NORMAL, ERROR_SUCCESS));

    TempDir tmp("qiv_inst_ws_fail_closed");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    REQUIRE_FALSE(mgr.has_developer_workspace(""));
    REQUIRE_FALSE(mgr.has_developer_workspace("../escape"));
    REQUIRE_FALSE(mgr.has_developer_workspace("550e8400-e29b-41d4-a716-446655440000"));
}

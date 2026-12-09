// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/device_presets.hpp"
#include "app/instance_manager.hpp"
#include "hardware/qiv/gl/qiv_gpu_identity.hpp"
#include "shell/imgui_overlay.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* prefix) {
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(GetTickCount64()));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_dummy_file(const std::filesystem::path& p, std::string_view content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

} // namespace

TEST_CASE("Phase 6F Catalog: 4-tier primary GPUs, 15 total GPUs, 26 verified devices, and auto-synced editable device name", "[phase6f][catalog]") {
    const auto gpus = qiv::app::gpu_model_presets();
    REQUIRE(gpus.size() == 15u);

    // Default native GPU must remain first with empty vendor/renderer.
    REQUIRE(std::string_view(gpus[0].id) == "default");
    REQUIRE(gpus[0].tier == qiv::app::GpuPresetTier::Default);
    REQUIRE(std::string_view(gpus[0].vendor).empty());
    REQUIRE(std::string_view(gpus[0].renderer).empty());

    // Verify all 4 primary selectable tiers.
    const std::array<std::tuple<const char*, qiv::app::GpuPresetTier, const char*, const char*, uint32_t>, 4> primary_tiers = {{
        {"adreno_540", qiv::app::GpuPresetTier::Low,    "Qualcomm", "Adreno (TM) 540", 0x5143u},
        {"adreno_640", qiv::app::GpuPresetTier::Medium, "Qualcomm", "Adreno (TM) 640", 0x5143u},
        {"adreno_740", qiv::app::GpuPresetTier::High,   "Qualcomm", "Adreno (TM) 740", 0x5143u},
        {"adreno_840", qiv::app::GpuPresetTier::Ultra,  "Qualcomm", "Adreno (TM) 840", 0x5143u},
    }};
    for (const auto& [id, tier, vendor, renderer, vk_vid] : primary_tiers) {
        const auto* g = qiv::app::find_gpu_model_preset(id);
        REQUIRE(g != nullptr);
        REQUIRE(g->tier == tier);
        REQUIRE(g->is_primary_tier);
        REQUIRE(std::string_view(g->vendor) == vendor);
        REQUIRE(std::string_view(g->renderer) == renderer);
        REQUIRE(g->vulkan_vendor_id == vk_vid);
        REQUIRE(qiv::gfx::infer_vulkan_vendor_id(g->vendor, g->renderer, 0u) == vk_vid);
        REQUIRE(qiv::app::encode_boot_prop_value(g->vendor, qiv::app::kMaxBootIdentityShortLen).has_value());
        REQUIRE(qiv::app::encode_boot_prop_value(g->renderer, qiv::app::kMaxBootIdentityLongLen).has_value());
    }

    // Verify the remaining 3 new GPUs + all retained presets (including Maleoon 910 as Advanced).
    const std::array<const char*, 10> extra_gpu_ids = {
        "adreno_830", "adreno_750", "adreno_650", "adreno_618", "adreno_530",
        "immortalis_g720", "mali_g715", "mali_g615_mc2", "xclipse_530", "maleoon_910"
    };
    for (const char* id : extra_gpu_ids) {
        const auto* g = qiv::app::find_gpu_model_preset(id);
        REQUIRE(g != nullptr);
        REQUIRE_FALSE(g->is_primary_tier);
        REQUIRE(qiv::gfx::infer_vulkan_vendor_id(g->vendor, g->renderer, 0u) == g->vulkan_vendor_id);
        REQUIRE(qiv::app::encode_boot_prop_value(g->vendor, qiv::app::kMaxBootIdentityShortLen).has_value());
        REQUIRE(qiv::app::encode_boot_prop_value(g->renderer, qiv::app::kMaxBootIdentityLongLen).has_value());
    }
    const auto* maleoon = qiv::app::find_gpu_model_preset("maleoon_910");
    REQUIRE(maleoon != nullptr);
    REQUIRE(maleoon->is_advanced);
    REQUIRE(maleoon->tier == qiv::app::GpuPresetTier::Advanced);

    // Verify all 26 device presets (14 existing + 12 new tier representatives) have unique IDs and valid fields.
    const auto models = qiv::app::device_model_presets();
    REQUIRE(models.size() == 26u);
    std::unordered_set<std::string_view> seen_ids;
    for (const auto& m : models) {
        REQUIRE(seen_ids.insert(m.id).second);
        REQUIRE(std::string_view(m.marketing_name).size() > 0u);
        REQUIRE(qiv::app::encode_boot_prop_value(m.marketing_name, qiv::app::kMaxBootIdentityShortLen).has_value());
        REQUIRE(qiv::app::find_gpu_model_preset(m.default_gpu_preset_id) != nullptr);
    }

    const std::array<std::tuple<const char*, const char*, const char*, const char*, const char*, const char*>, 12> new_tier_phones = {{
        {"samsung_s8",        "Galaxy S8",        "samsung", "SM-G950U",      "dreamqltesq", "adreno_540"},
        {"pixel_2",           "Pixel 2",          "google",  "Pixel 2",       "walleye",     "adreno_540"},
        {"oneplus_5t",        "OnePlus 5T",       "OnePlus", "ONEPLUS A5010", "OnePlus5T",   "adreno_540"},
        {"samsung_s10",       "Galaxy S10",       "samsung", "SM-G973U",      "beyond1q",    "adreno_640"},
        {"pixel_4",           "Pixel 4",          "google",  "Pixel 4",       "flame",       "adreno_640"},
        {"oneplus_7t",        "OnePlus 7T",       "OnePlus", "HD1905",        "OnePlus7T",   "adreno_640"},
        {"samsung_s23_ultra", "Galaxy S23 Ultra", "samsung", "SM-S918B",      "dm3q",        "adreno_740"},
        {"oneplus_11",        "OnePlus 11",       "OnePlus", "CPH2449",       "OP594DL1",    "adreno_740"},
        {"xiaomi_13",         "Xiaomi 13",        "Xiaomi",  "2211133G",      "fuxi",        "adreno_740"},
        {"samsung_s26_ultra", "Galaxy S26 Ultra", "samsung", "SM-S948B",      "m3q",         "adreno_840"},
        {"oneplus_15",        "OnePlus 15",       "OnePlus", "CPH2747",       "OP60FFL1",    "adreno_840"},
        {"xiaomi_17",         "Xiaomi 17",        "Xiaomi",  "25113PN0EG",    "pudding",     "adreno_840"},
    }};
    for (const auto& [id, mkt, brand, model, dev, gpu_id] : new_tier_phones) {
        const auto* p = qiv::app::find_device_model_preset(id);
        REQUIRE(p != nullptr);
        REQUIRE(std::string_view(p->marketing_name) == mkt);
        REQUIRE(std::string_view(p->brand) == brand);
        REQUIRE(std::string_view(p->model) == model);
        REQUIRE(std::string_view(p->device_code) == dev);
        REQUIRE(std::string_view(p->default_gpu_preset_id) == gpu_id);
    }

    // Selecting a model preset auto-syncs editable display_name WITHOUT forcing RAM/ROM/CPU/GPU.
    qiv::shell::HudSettingsDraft draft{};
    draft.display_name = "QivPlayer (Default)";
    draft.vcpus = 4u;
    draft.ram_mb = 6144u;
    draft.storage_gb = 128u;
    draft.gpu_preset_id = "adreno_640";
    draft.gpu_vendor = "Qualcomm";
    draft.gpu_renderer = "Adreno (TM) 640";

    qiv::shell::apply_device_model_preset_to_draft(draft, "samsung_s23_ultra");
    REQUIRE(draft.display_name == "Galaxy S23 Ultra");
    REQUIRE(draft.device_model == "SM-S918B");
    REQUIRE(draft.vcpus == 4u);
    REQUIRE(draft.ram_mb == 6144u);
    REQUIRE(draft.storage_gb == 128u);
    REQUIRE(draft.gpu_preset_id == "adreno_640");

    // User stays free to edit display_name afterwards.
    draft.display_name = "My Gaming S23";
    REQUIRE(draft.display_name == "My Gaming S23");

    // Review Focus #4: Space-preserving androidboot.qiv_device_name + DNS-safe androidboot.qiv_hostname.
    TempDir tmp("qiv_6f_devname");
    const auto stage = tmp.path / "stage";
    const auto kernel = tmp.path / "bzImage";
    const auto ud = stage / "userdata.ext4.img";
    write_dummy_file(kernel, "k");
    write_dummy_file(stage / "android-ramdisk.cpio.gz", "r");
    write_dummy_file(stage / "system.erofs.img", "s");
    write_dummy_file(stage / "vendor.erofs.img", "v");
    write_dummy_file(ud, "u");

    qiv::app::InstanceConfig cfg{};
    cfg.name = "Galaxy S23 Ultra";
    cfg.device_name = "Galaxy S23 Ultra";
    auto plan = qiv::app::build_android_launch_plan(stage, kernel, cfg, ud);
    REQUIRE(plan.has_value());
    REQUIRE(plan->cmdline.find("androidboot.qiv_device_name=Galaxy~S23~Ultra") != std::string::npos);
    REQUIRE(plan->cmdline.find("androidboot.qiv_hostname=Galaxy-S23-Ultra") != std::string::npos);

    // Unsafe shell metacharacters in device_name are rejected directly, and sanitize_device_name_from_display strips them cleanly.
    cfg.device_name = "Bad;rm -rf /";
    REQUIRE_FALSE(qiv::app::build_android_launch_plan(stage, kernel, cfg, ud).has_value());
    cfg.device_name = qiv::app::sanitize_device_name_from_display("Bad;rm -rf /");
    auto safe_plan = qiv::app::build_android_launch_plan(stage, kernel, cfg, ud);
    REQUIRE(safe_plan.has_value());
    REQUIRE(safe_plan->cmdline.find(';') == std::string::npos);
    REQUIRE(safe_plan->cmdline.find("androidboot.qiv_hostname=Bad-rm-rf") != std::string::npos);
}

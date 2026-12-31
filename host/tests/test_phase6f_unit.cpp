// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/device_presets.hpp"
#include "app/instance_manager.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "hardware/qiv/gl/qiv_egl_config_logic.hpp"
#include "hardware/qiv/gl/qiv_gpu_identity.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/imgui_overlay.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"
#include "vmm/adb_key_cpio.hpp"
#include "vmm/linux_boot_loader.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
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

TEST_CASE("Phase 6I Catalog: focused 3-tier Adreno GPUs, 8 matching devices, auto-synced name, and legacy migration", "[phase6g][catalog][phase6f]") {
    const auto gpus = qiv::app::gpu_model_presets();
    REQUIRE(gpus.size() == 3u);

    // Three Adreno tiers in list order (Low, Medium Default, High); no neutral entry.
    REQUIRE(std::string_view(gpus[0].id) == "adreno_710");
    REQUIRE(gpus[0].tier == qiv::app::GpuPresetTier::Low);
    REQUIRE(std::string_view(gpus[1].id) == "adreno_740");
    REQUIRE(gpus[1].tier == qiv::app::GpuPresetTier::Medium);
    REQUIRE(std::string_view(gpus[2].id) == "adreno_840");
    REQUIRE(gpus[2].tier == qiv::app::GpuPresetTier::High);

    // Verify all 3 canonical selectable tiers.
    const std::array<std::tuple<const char*, qiv::app::GpuPresetTier, const char*, const char*, uint32_t>, 3> primary_tiers = {{
        {"adreno_710", qiv::app::GpuPresetTier::Low,    "Qualcomm", "Adreno (TM) 710", 0x5143u},
        {"adreno_740", qiv::app::GpuPresetTier::Medium, "Qualcomm", "Adreno (TM) 740", 0x5143u},
        {"adreno_840", qiv::app::GpuPresetTier::High,   "Qualcomm", "Adreno (TM) 840", 0x5143u},
    }};
    for (const auto& [id, tier, vendor, renderer, vk_vid] : primary_tiers) {
        const auto* g = qiv::app::find_gpu_model_preset(id);
        REQUIRE(g != nullptr);
        REQUIRE(g->tier == tier);
        REQUIRE(std::string_view(g->vendor) == vendor);
        REQUIRE(std::string_view(g->renderer) == renderer);
        REQUIRE(g->vulkan_vendor_id == vk_vid);
        REQUIRE(qiv::gfx::infer_vulkan_vendor_id(g->vendor, g->renderer, 0u) == vk_vid);
        REQUIRE(qiv::app::encode_boot_prop_value(g->vendor, qiv::app::kMaxBootIdentityShortLen).has_value());
        REQUIRE(qiv::app::encode_boot_prop_value(g->renderer, qiv::app::kMaxBootIdentityLongLen).has_value());
    }

    // All dropped/neutral GPUs must no longer be exposed in the catalog.
    const std::array<const char*, 13> removed_gpu_ids = {
        "default", "adreno_540", "adreno_640",
        "adreno_830", "adreno_750", "adreno_650", "adreno_618", "adreno_530",
        "immortalis_g720", "mali_g715", "mali_g615_mc2", "xclipse_530", "maleoon_910"
    };
    for (const char* id : removed_gpu_ids) {
        REQUIRE(qiv::app::find_gpu_model_preset(id) == nullptr);
    }

    // Legacy GPU & device model preset migration helpers must map removed IDs cleanly (D21).
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_830") == "adreno_840");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_750") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_650") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_618") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_640") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_540") == "adreno_710");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_530") == "adreno_710");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("default") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("mali_g715") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("mali_g615_mc2") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("immortalis_g720") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("xclipse_530") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("maleoon_910") == "adreno_740");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("custom") == "custom");
    REQUIRE(qiv::app::migrate_legacy_gpu_preset_id("adreno_740") == "adreno_740");

    REQUIRE(qiv::app::migrate_legacy_model_preset_id("samsung_s25_ultra") == "samsung_s26_ultra");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("samsung_s24_ultra") == "samsung_s23_ultra");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("oneplus_13") == "oneplus_15");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("oneplus_12") == "oneplus_11");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("xiaomi_14_ultra") == "xiaomi_17");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("pixel_9_pro_xl") == "samsung_s23_ultra");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("pixel_8a") == "samsung_s23_ultra");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("huawei_mate_x5") == "samsung_s23_ultra");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("unknown_legacy_phone") == "samsung_s23_ultra");
    REQUIRE(qiv::app::migrate_legacy_model_preset_id("custom") == "custom");

    // Verify all 8 curated device presets (Adreno 710/740/840 devices; no neutral entry).
    const auto models = qiv::app::device_model_presets();
    REQUIRE(models.size() == 8u);
    std::unordered_set<std::string_view> seen_ids;
    for (const auto& m : models) {
        REQUIRE(seen_ids.insert(m.id).second);
        REQUIRE(std::string_view(m.marketing_name).size() > 0u);
        REQUIRE(qiv::app::encode_boot_prop_value(m.marketing_name, qiv::app::kMaxBootIdentityShortLen).has_value());
        const auto* linked_gpu = qiv::app::find_gpu_model_preset(m.default_gpu_preset_id);
        REQUIRE(linked_gpu != nullptr);
        REQUIRE(linked_gpu->tier == m.gpu_tier);
    }

    // Legacy instance.json referencing removed GPU/model auto-migrates on load while preserving custom device_name (Review Focus #2).
    {
        TempDir legacy_tmp("qiv_6g_legacy_mig");
        const auto inst_dir = legacy_tmp.path / "instances" / "legacy1";
        write_dummy_file(
            inst_dir / "instance.json",
            "{\n"
            "  \"id\": \"legacy1\",\n"
            "  \"name\": \"My Custom Phone\",\n"
            "  \"device_name\": \"My Custom Phone\",\n"
            "  \"model_preset_id\": \"samsung_s24_ultra\",\n"
            "  \"device_brand\": \"samsung\",\n"
            "  \"device_manufacturer\": \"samsung\",\n"
            "  \"device_model\": \"SM-S928B\",\n"
            "  \"device_code\": \"e3q\",\n"
            "  \"gpu_preset_id\": \"adreno_750\",\n"
            "  \"gpu_vendor\": \"Qualcomm\",\n"
            "  \"gpu_renderer\": \"Adreno (TM) 750\"\n"
            "}\n");
        qiv::app::InstanceManager mig_mgr(legacy_tmp.path / "instances");
        auto loaded = mig_mgr.load_instance("legacy1");
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->model_preset_id == "samsung_s23_ultra");
        REQUIRE(loaded->device_model == "SM-S918B");
        REQUIRE(loaded->device_code == "dm3q");
        REQUIRE(loaded->gpu_preset_id == "adreno_740");
        REQUIRE(loaded->gpu_vendor == "Qualcomm");
        REQUIRE(loaded->gpu_renderer == "Adreno (TM) 740");
        REQUIRE(loaded->device_name == "My Custom Phone");
    }

    const std::array<std::tuple<const char*, const char*, const char*, const char*, const char*, const char*>, 8> new_tier_phones = {{
        {"samsung_s26_ultra",    "Galaxy S26 Ultra",    "samsung", "SM-S948B",   "m3q",       "adreno_840"},
        {"oneplus_15",           "OnePlus 15",          "OnePlus", "CPH2747",    "OP60FFL1",  "adreno_840"},
        {"xiaomi_17",            "Xiaomi 17",           "Xiaomi",  "25113PN0EG", "pudding",   "adreno_840"},
        {"samsung_s23_ultra",    "Galaxy S23 Ultra",    "samsung", "SM-S918B",   "dm3q",      "adreno_740"},
        {"oneplus_11",           "OnePlus 11",          "OnePlus", "CPH2449",    "OP594DL1",  "adreno_740"},
        {"xiaomi_13",            "Xiaomi 13",           "Xiaomi",  "2211133G",   "fuxi",      "adreno_740"},
        {"samsung_tab_s9_ultra", "Galaxy Tab S9 Ultra", "samsung", "SM-X910",    "gts9uwifi", "adreno_740"},
        {"samsung_a36_5g",       "Galaxy A36 5G",       "samsung", "SM-A366B",   "a36xq",     "adreno_710"},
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
    draft.gpu_preset_id = "adreno_710";
    draft.gpu_vendor = "Qualcomm";
    draft.gpu_renderer = "Adreno (TM) 710";

    qiv::shell::apply_device_model_preset_to_draft(draft, "samsung_s23_ultra");
    REQUIRE(draft.display_name == "Galaxy S23 Ultra");
    REQUIRE(draft.device_model == "SM-S918B");
    REQUIRE(draft.vcpus == 4u);
    REQUIRE(draft.ram_mb == 6144u);
    REQUIRE(draft.storage_gb == 128u);
    REQUIRE(draft.gpu_preset_id == "adreno_710");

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
    write_dummy_file(stage / qiv::app::kImageManifestFileName, qiv::app::format_matching_image_manifest_json());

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

    // Review Important #3: RFC 952/1123 hostname sanitization rejects '_' and '.' strictly.
    REQUIRE(qiv::app::sanitize_device_name_from_display("My_Phone.1") == "My-Phone-1");
    REQUIRE(qiv::app::sanitize_device_name_from_display("___") == "QivPlayer");

    // Review Important #6: create/clone/rename preserve space-friendly device_name consistently.
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("My Gaming Phone", ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->device_name == "My Gaming Phone");
    auto cloned = mgr.clone_instance(created->id, "Galaxy S23 Ultra");
    REQUIRE(cloned.has_value());
    REQUIRE(cloned->device_name == "Galaxy S23 Ultra");
    auto renamed = mgr.rename_instance(created->id, "Pixel 9 Pro");
    REQUIRE(renamed.has_value());
    REQUIRE(renamed->device_name == "Pixel 9 Pro");
    auto default_create = mgr.create_instance("QivPlayer (Default)", ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(default_create.has_value());
    REQUIRE(default_create->device_name == "QivPlayer (Default)");
    auto sanitized_create = mgr.create_instance("Bad;Name", ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(sanitized_create.has_value());
    REQUIRE(sanitized_create->device_name == "Bad-Name");
}

TEST_CASE("Phase 6F Storage & Limits: decimal-GB sparse sizing avoids 50% Android rounding and enforces host ceilings", "[phase6f][storage_limits]") {
    // Exact Android AOSP FileUtils.roundStorageSize(long size) algorithm.
    auto android_round_storage_size = [](uint64_t size) -> uint64_t {
        uint64_t val = 1ULL;
        uint64_t pow = 1ULL;
        while ((val * pow) < size) {
            val <<= 1u;
            if (val > 512ULL) {
                val = 1ULL;
                pow *= 1000ULL;
            }
        }
        return val * pow;
    };

    constexpr uint64_t k4MiB = 4ULL * 1024ULL * 1024ULL;
    constexpr uint64_t k1GB = 1000000000ULL;

    const uint64_t b64 = qiv::app::compute_userdata_logical_bytes(64u);
    REQUIRE((b64 % k4MiB) == 0ULL);
    REQUIRE(b64 > 54ULL * k1GB);
    REQUIRE(b64 <= 56ULL * k1GB);
    REQUIRE(android_round_storage_size(b64) == 64ULL * k1GB);

    const uint64_t b128 = qiv::app::compute_userdata_logical_bytes(128u);
    REQUIRE((b128 % k4MiB) == 0ULL);
    REQUIRE(b128 > 118ULL * k1GB);
    REQUIRE(b128 <= 120ULL * k1GB);
    REQUIRE(android_round_storage_size(b128) == 128ULL * k1GB);

    const uint64_t b256 = qiv::app::compute_userdata_logical_bytes(256u);
    REQUIRE((b256 % k4MiB) == 0ULL);
    REQUIRE(b256 > 246ULL * k1GB);
    REQUIRE(b256 <= 248ULL * k1GB);
    REQUIRE(android_round_storage_size(b256) == 256ULL * k1GB);

    const uint64_t b32 = qiv::app::compute_userdata_logical_bytes(32u);
    REQUIRE(android_round_storage_size(b32) == 32ULL * k1GB);
    const uint64_t b16 = qiv::app::compute_userdata_logical_bytes(16u);
    REQUIRE(android_round_storage_size(b16) == 16ULL * k1GB);

    // Review Important #4: compute_userdata_logical_bytes must be monotonically non-decreasing across [4..256].
    for (uint32_t gb = 4u; gb < 256u; ++gb) {
        INFO("gb=" << gb);
        REQUIRE(qiv::app::compute_userdata_logical_bytes(gb) <=
                qiv::app::compute_userdata_logical_bytes(gb + 1u));
    }

    // Review Focus #2: Existing Phase 6E binary 64 GiB & 128 GiB images upgrade grow-only without shrinking.
    REQUIRE(qiv::app::min_storage_tier_gb_for_logical_bytes(b64) == 64u);
    REQUIRE(qiv::app::min_storage_tier_gb_for_logical_bytes(b128) == 128u);
    REQUIRE(qiv::app::min_storage_tier_gb_for_logical_bytes(b256) == 256u);
    const uint32_t min_for_64gib = qiv::app::min_storage_tier_gb_for_logical_bytes(64ULL << 30);
    REQUIRE(min_for_64gib > 64u);
    REQUIRE(min_for_64gib <= 128u);
    const uint32_t min_for_128gib = qiv::app::min_storage_tier_gb_for_logical_bytes(128ULL << 30);
    REQUIRE(min_for_128gib > 128u);
    REQUIRE(min_for_128gib <= 256u);

    // Dynamic host-aware CPU (1..8 <= logical/2) & RAM (< host RAM, max 12 GB) limits.
    constexpr uint64_t kGiB = 1ULL << 30;
    const auto lim_4g_4c = qiv::shell::compute_host_resource_limits(4ULL * kGiB, 4u);
    REQUIRE(lim_4g_4c.max_vcpus == 2u);
    REQUIRE(lim_4g_4c.max_ram_mb >= 1024u);
    REQUIRE(lim_4g_4c.max_ram_mb < 4096u);

    const auto lim_8g_8c = qiv::shell::compute_host_resource_limits(8ULL * kGiB, 8u);
    REQUIRE(lim_8g_8c.max_vcpus == 4u);
    REQUIRE(lim_8g_8c.max_ram_mb <= 6144u);
    REQUIRE(lim_8g_8c.max_ram_mb < 8192u);

    const auto lim_16g_12c = qiv::shell::compute_host_resource_limits(16ULL * kGiB, 12u);
    REQUIRE(lim_16g_12c.max_vcpus == 6u);
    REQUIRE(lim_16g_12c.max_ram_mb <= 12288u);
    REQUIRE(lim_16g_12c.max_ram_mb < 16384u);

    const auto lim_32g_24c = qiv::shell::compute_host_resource_limits(32ULL * kGiB, 24u);
    REQUIRE(lim_32g_24c.max_vcpus == 8u);
    REQUIRE(lim_32g_24c.max_ram_mb == 12288u);

    // 1-core host clamps safely to 1 vCPU.
    const auto lim_tiny = qiv::shell::compute_host_resource_limits(2ULL * kGiB, 1u);
    REQUIRE(lim_tiny.max_vcpus == 1u);
    REQUIRE(lim_tiny.max_ram_mb == 1024u);

    // Performance presets reflect Phase 6F RAM {1,2,4,6,8,12} GB & ROM {64,128,256} GB grid.
    const auto perf = qiv::shell::performance_presets();
    REQUIRE(perf.size() == 6u);
    for (const auto& p : perf) {
        REQUIRE(p.vcpus >= 1u);
        REQUIRE(p.vcpus <= 8u);
        REQUIRE((p.storage_gb == 64u || p.storage_gb == 128u || p.storage_gb == 256u));
    }

    // Applying a recommended tier clamps safely to host limits while preserving grow-only floor.
    qiv::shell::HudSettingsDraft draft{};
    draft.min_storage_gb = 128u;
    draft.storage_gb = 128u;
    qiv::app::RecommendedMemoryTier big_tier{"12 GB / 64 GB", 8u, 12288u, 64u};
    qiv::shell::apply_recommended_tier_to_draft(draft, big_tier, lim_8g_8c);
    REQUIRE(draft.vcpus <= lim_8g_8c.max_vcpus);
    REQUIRE(draft.ram_mb <= lim_8g_8c.max_ram_mb);
    REQUIRE(draft.storage_gb == 128u);
}

TEST_CASE("Phase 6F Gfx Modes: DXGI GPU-aware Auto classifier and Software WARP fallback", "[phase6f][gfx_mode]") {
    REQUIRE(qiv::gfx::parse_gfx_backend_choice("software") == qiv::gfx::GfxBackendChoice::Software);
    REQUIRE(std::string_view(qiv::gfx::gfx_backend_choice_name(qiv::gfx::GfxBackendChoice::Software)) == "software");
    REQUIRE(qiv::gfx::resolve_gfx_backend_for_hardware(
                qiv::gfx::GfxBackendChoice::Software, false, true) ==
            qiv::gfx::GfxBackendChoice::Software);

    constexpr uint64_t kGiB = 1ULL << 30;
    auto make_adapter = [](uint32_t vid, uint64_t vram, const wchar_t* desc, bool sw = false) {
        qiv::shell::AdapterInfo a{};
        a.vendor_id = vid;
        a.dedicated_vram_bytes = vram;
        a.description = desc;
        a.is_software = sw;
        return a;
    };

    // Software / Microsoft Basic Render Driver -> Software
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1414u, 0ULL, L"Microsoft Basic Render Driver", true), false)
                .target == qiv::shell::AutoGfxTarget::Software);

    // Modern NVIDIA RTX -> Vulkan; legacy GT 730 -> Angle
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x10DEu, 8ULL * kGiB, L"NVIDIA GeForce RTX 4060"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x10DEu, 2ULL * kGiB, L"NVIDIA GeForce GT 730"), false)
                .target == qiv::shell::AutoGfxTarget::Angle);

    // Modern AMD RX 5500/5700/6700 XT & 780M -> Vulkan; pre-RDNA Polaris RX 550/570 & Vega 8 -> Angle
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 8ULL * kGiB, L"AMD Radeon RX 5700 XT"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 8ULL * kGiB, L"AMD Radeon RX 5500 XT"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 8ULL * kGiB, L"AMD Radeon RX 570 Series"), false)
                .target == qiv::shell::AutoGfxTarget::Angle);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 4ULL * kGiB, L"AMD Radeon RX 550"), false)
                .target == qiv::shell::AutoGfxTarget::Angle);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 12ULL * kGiB, L"AMD Radeon RX 6700 XT"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 512ULL << 20, L"AMD Radeon 780M Graphics"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x1002u, 512ULL << 20, L"AMD Radeon(TM) Vega 8 Graphics"), false)
                .target == qiv::shell::AutoGfxTarget::Angle);

    // Intel Iris Xe & Arc -> Vulkan; UHD 630 -> Angle
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x8086u, 128ULL << 20, L"Intel(R) Iris(R) Xe Graphics"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x8086u, 8ULL * kGiB, L"Intel(R) Arc(TM) A770 Graphics"), false)
                .target == qiv::shell::AutoGfxTarget::Vulkan);
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x8086u, 128ULL << 20, L"Intel(R) UHD Graphics 630"), false)
                .target == qiv::shell::AutoGfxTarget::Angle);

    // Low-RAM host guard prefers ANGLE D3D11 even on a modern dGPU.
    REQUIRE(qiv::shell::classify_dxgi_adapter_for_auto(
                make_adapter(0x10DEu, 8ULL * kGiB, L"NVIDIA GeForce RTX 4060"), true)
                .target == qiv::shell::AutoGfxTarget::Angle);
}

TEST_CASE("Phase 7B.6B Cross-Vendor GPU Auto-Routing Policy", "[phase6f][unit][gfx_mode]") {
    using qiv::gfx::AngleSubBackend;
    using qiv::gfx::GfxBackendChoice;
    using qiv::gfx::parse_angle_sub_backend;
    using qiv::gfx::resolve_cross_vendor_gpu_plan;

    REQUIRE(parse_angle_sub_backend("auto") == AngleSubBackend::Auto);
    REQUIRE(parse_angle_sub_backend("d3d11") == AngleSubBackend::D3D11);
    REQUIRE(parse_angle_sub_backend("vulkan") == AngleSubBackend::Vulkan);
    REQUIRE_FALSE(parse_angle_sub_backend("opengl").has_value());

    constexpr uint64_t kGiB = 1ULL << 30;
    auto make_adapter = [](uint32_t vid, uint64_t vram, const wchar_t* desc, bool sw = false) {
        qiv::shell::AdapterInfo a{};
        a.vendor_id = vid;
        a.dedicated_vram_bytes = vram;
        a.description = desc;
        a.is_software = sw;
        return a;
    };

    const auto rtx3060 = make_adapter(0x10DEu, 12ULL * kGiB, L"NVIDIA GeForce RTX 3060");
    const auto gt710 = make_adapter(0x10DEu, 2ULL * kGiB, L"NVIDIA GeForce GT 710");
    const auto rx6700xt = make_adapter(0x1002u, 12ULL * kGiB, L"AMD Radeon RX 6700 XT");
    const auto ryzen780m = make_adapter(0x1002u, 512ULL << 20, L"AMD Radeon 780M Graphics");
    const auto rx580 = make_adapter(0x1002u, 8ULL * kGiB, L"AMD Radeon RX 580 Series");
    const auto arc_a770 = make_adapter(0x8086u, 16ULL * kGiB, L"Intel(R) Arc(TM) A770 Graphics");
    const auto iris_xe = make_adapter(0x8086u, 128ULL << 20, L"Intel(R) Iris(R) Xe Graphics");
    const auto uhd770 = make_adapter(0x8086u, 128ULL << 20, L"Intel(R) UHD Graphics 770");
    const auto warp = make_adapter(0x1414u, 0ULL, L"Microsoft Basic Render Driver", true);

    // Modern NVIDIA / AMD RDNA / Intel Arc & Iris Xe enable ANGLE Vulkan AND Vulkan 1.3 (D2) when interop is healthy.
    {
        REQUIRE(qiv::gfx::kDefaultAutoSelectsVulkan);
        const auto p = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE(p.primary == GfxBackendChoice::Vulkan);
        REQUIRE(p.allow_angle_vulkan);
        REQUIRE(p.angle_mode != AngleSubBackend::D3D11);
        REQUIRE(p.enable_vulkan);
    }
    {
        const auto p = resolve_cross_vendor_gpu_plan(gt710, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE_FALSE(p.allow_angle_vulkan);
        REQUIRE(p.angle_mode == AngleSubBackend::D3D11);
        REQUIRE_FALSE(p.enable_vulkan);
    }
    {
        const auto p1 = resolve_cross_vendor_gpu_plan(rx6700xt, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        const auto p2 = resolve_cross_vendor_gpu_plan(ryzen780m, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE(p1.allow_angle_vulkan);
        REQUIRE(p2.allow_angle_vulkan);
        const auto p3 = resolve_cross_vendor_gpu_plan(rx580, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE_FALSE(p3.allow_angle_vulkan);
        REQUIRE(p3.angle_mode == AngleSubBackend::D3D11);
    }
    {
        const auto p1 = resolve_cross_vendor_gpu_plan(arc_a770, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        const auto p2 = resolve_cross_vendor_gpu_plan(iris_xe, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE(p1.allow_angle_vulkan);
        REQUIRE(p2.allow_angle_vulkan);
        const auto p3 = resolve_cross_vendor_gpu_plan(uhd770, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE_FALSE(p3.allow_angle_vulkan);
        REQUIRE(p3.angle_mode == AngleSubBackend::D3D11);
    }

    // WARP, low-RAM host, or failed Vulkan interop always route to safe ANGLE D3D11.
    {
        const auto pw = resolve_cross_vendor_gpu_plan(warp, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, true);
        REQUIRE(pw.primary == GfxBackendChoice::Software);
        REQUIRE_FALSE(pw.allow_angle_vulkan);
        REQUIRE(pw.angle_mode == AngleSubBackend::D3D11);

        const auto pl = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Auto, AngleSubBackend::Auto, true, true);
        REQUIRE_FALSE(pl.allow_angle_vulkan);
        REQUIRE(pl.angle_mode == AngleSubBackend::D3D11);

        const auto pi = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Auto, AngleSubBackend::Auto, false, false);
        REQUIRE_FALSE(pi.allow_angle_vulkan);
        REQUIRE(pi.angle_mode == AngleSubBackend::D3D11);
    }

    // Explicit overrides: D3D11 forces D3D11 even on RTX 3060; Vulkan without interop fails closed to D3D11.
    {
        const auto force_d3d = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Vulkan, AngleSubBackend::D3D11, false, true);
        REQUIRE(force_d3d.enable_vulkan);
        REQUIRE_FALSE(force_d3d.allow_angle_vulkan);
        REQUIRE(force_d3d.angle_mode == AngleSubBackend::D3D11);

        const auto force_vk_ok = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Angle, AngleSubBackend::Vulkan, false, true);
        REQUIRE_FALSE(force_vk_ok.enable_vulkan);
        REQUIRE(force_vk_ok.allow_angle_vulkan);
        REQUIRE(force_vk_ok.angle_mode == AngleSubBackend::Vulkan);

        const auto force_vk_fail = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Angle, AngleSubBackend::Vulkan, false, false);
        REQUIRE_FALSE(force_vk_fail.allow_angle_vulkan);
        REQUIRE(force_vk_fail.angle_mode == AngleSubBackend::D3D11);

        // Review Important #1: Explicit Settings UI "DirectX 11 (ANGLE ES 3.0)" / `--gfx-backend angle`
        // without an explicit `--angle-backend vulkan` override must honor D3D11 instead of ANGLE Vulkan.
        const auto explicit_angle_d3d11 = resolve_cross_vendor_gpu_plan(rtx3060, GfxBackendChoice::Angle, AngleSubBackend::Auto, false, true);
        REQUIRE(explicit_angle_d3d11.primary == GfxBackendChoice::Angle);
        REQUIRE_FALSE(explicit_angle_d3d11.enable_vulkan);
        REQUIRE_FALSE(explicit_angle_d3d11.allow_angle_vulkan);
        REQUIRE(explicit_angle_d3d11.angle_mode == AngleSubBackend::D3D11);
    }
}

TEST_CASE("Phase 6F Gfx Modes: WARP swapchain and ANGLE initialization", "[phase6f][gfx_mode]") {
    // Low-RAM host guard already verified above.

    // Review Focus #5: Explicit Software (WARP) swapchain creation succeeds cleanly.
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer WARP Test";
    wcfg.width = 320u;
    wcfg.height = 240u;
    wcfg.visible = false;
    auto win = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win.has_value());
    auto sc = qiv::shell::D3D11SwapChain::create(
        win->hwnd(), 320u, 240u, false, false, /*force_warp=*/true);
    REQUIRE(sc.has_value());
    REQUIRE(sc->adapter_info().is_software);

    // Review Important #8: Verify ANGLE backend initializes cleanly on a WARP D3D11 device when ANGLE DLLs are staged.
    const auto angle_dll = std::filesystem::path(QIV_SOURCE_DIR).parent_path() /
                           "qiv-deps" / "stage" / "angle" / "bin" / "libEGL.dll";
    if (std::filesystem::exists(angle_dll)) {
        qiv::gfx::FramePresenter warp_presenter;
        auto angle_on_warp = qiv::gfx::AngleBackend::create(sc->device(), &warp_presenter);
        INFO("angle_on_warp_err=" << (angle_on_warp.has_value() ? std::string{} : angle_on_warp.error()));
        REQUIRE(angle_on_warp.has_value());
    }
}

TEST_CASE("Phase 6F ADB CPIO Overlay: strict pubkey validation, SVR4 newc format, and 4-byte alignment", "[phase6f][adb_cpio]") {
    const std::string valid_b64(256u, 'A');
    const std::string valid_line = valid_b64 + "= user@WORKSTATION-01\r\n";
    const auto cleaned = qiv::vmm::validate_adb_pubkey_line(valid_line);
    REQUIRE(cleaned.has_value());
    REQUIRE(*cleaned == (valid_b64 + "= user@WORKSTATION-01"));

    // Valid without comment.
    REQUIRE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + "==\n").has_value());

    // Reject empty, too short (<128), too long (>1536), multi-line injection, metacharacters, non-ASCII.
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line("").has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(std::string(64u, 'A')).has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(std::string(1600u, 'A')).has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + "\n" + valid_b64).has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + " user;rm-rf").has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + " $(id)").has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + " `id`").has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + " user\"x").has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + " user\xC3\xA9").has_value());
    REQUIRE_FALSE(qiv::vmm::validate_adb_pubkey_line(valid_b64 + " " + std::string(65u, 'x')).has_value());

    // Reject invalid CPIO filenames.
    REQUIRE_FALSE(qiv::vmm::build_single_file_newc_cpio("", "abc").has_value());
    REQUIRE_FALSE(qiv::vmm::build_single_file_newc_cpio("/leading", "abc").has_value());
    REQUIRE_FALSE(qiv::vmm::build_single_file_newc_cpio("../escape", "abc").has_value());

    // Build SVR4 newc CPIO for qiv_host_adb_key and verify header, alignment, payload, and TRAILER!!!.
    const std::string payload = *cleaned + "\n";
    const auto cpio = qiv::vmm::build_single_file_newc_cpio("qiv_host_adb_key", payload, 0100600u);
    REQUIRE(cpio.has_value());
    REQUIRE((cpio->size() % 4u) == 0u);
    const std::string_view sv(reinterpret_cast<const char*>(cpio->data()), cpio->size());
    REQUIRE(sv.starts_with("070701"));
    // c_mode (offset 14, len 8) = 0100600 octal = 0x00008180
    REQUIRE(sv.substr(14u, 8u) == "00008180");
    // c_filesize (offset 54, len 8)
    char expected_sz[16]{};
    std::snprintf(expected_sz, sizeof(expected_sz), "%08X", static_cast<unsigned>(payload.size()));
    REQUIRE(sv.substr(54u, 8u) == expected_sz);
    // c_namesize (offset 94, len 8) = strlen("qiv_host_adb_key") + 1 = 17 = 0x00000011
    REQUIRE(sv.substr(94u, 8u) == "00000011");
    REQUIRE(sv.substr(110u, 17u) == std::string_view("qiv_host_adb_key\0", 17u));
    // 110 + 17 = 127 -> padded by 1 NUL byte -> payload starts at offset 128.
    REQUIRE(sv[127u] == '\0');
    REQUIRE(sv.substr(128u, payload.size()) == payload);
    const size_t trailer_off = (128u + payload.size() + 3u) & ~size_t{3u};
    REQUIRE(sv.substr(trailer_off, 6u) == "070701");
    REQUIRE(sv.substr(trailer_off + 94u, 8u) == "0000000B");
    REQUIRE(sv.substr(trailer_off + 110u, 11u) == std::string_view("TRAILER!!!\0", 11u));

    // Concatenating onto an unaligned base initramfs pads base to 4-byte boundary without mutating base.
    const std::vector<std::byte> unaligned_base = {
        std::byte{0x1Fu}, std::byte{0x8Bu}, std::byte{0x08u}, std::byte{0x00u}, std::byte{0xAAu}};
    const auto combined = qiv::vmm::concat_initramfs_cpio(unaligned_base, *cpio);
    REQUIRE(combined.size() == 8u + cpio->size());
    REQUIRE(combined[5u] == std::byte{0x00u});
    REQUIRE(combined[6u] == std::byte{0x00u});
    REQUIRE(combined[7u] == std::byte{0x00u});
    REQUIRE(std::string_view(reinterpret_cast<const char*>(combined.data() + 8u), 6u) == "070701");

    // Loading from a synthetic adbkey.pub file on disk succeeds cleanly and leaves disk untouched.
    TempDir tmp("qiv_adb_cpio");
    const auto pub_path = tmp.path / "adbkey.pub";
    write_dummy_file(pub_path, valid_line);
    const auto overlay = qiv::vmm::load_adb_key_initramfs_overlay_from_file(pub_path);
    REQUIRE_FALSE(overlay.empty());
    REQUIRE((overlay.size() % 4u) == 0u);
    REQUIRE(std::string_view(reinterpret_cast<const char*>(overlay.data()), 6u) == "070701");

    // Review Important #5: Windows usernames with spaces or Unicode accents in adbkey.pub comment still load safely.
    const auto pub_space = tmp.path / "adbkey_space.pub";
    write_dummy_file(pub_space, valid_b64 + "= John Doe@WORKSTATION\r\n");
    const auto ov_space = qiv::vmm::load_adb_key_initramfs_overlay_from_file(pub_space);
    REQUIRE_FALSE(ov_space.empty());
    const std::string_view ov_space_sv(reinterpret_cast<const char*>(ov_space.data()), ov_space.size());
    REQUIRE(ov_space_sv.find(valid_b64 + "= qiv@host\n") != std::string_view::npos);

    const auto pub_utf8 = tmp.path / "adbkey_utf8.pub";
    write_dummy_file(pub_utf8, valid_b64 + "= Jos\xC3\xA9@PC\n");
    const auto ov_utf8 = qiv::vmm::load_adb_key_initramfs_overlay_from_file(pub_utf8);
    REQUIRE_FALSE(ov_utf8.empty());
    const std::string_view ov_utf8_sv(reinterpret_cast<const char*>(ov_utf8.data()), ov_utf8.size());
    REQUIRE(ov_utf8_sv.find(valid_b64 + "= qiv@host\n") != std::string_view::npos);

    // Shell metacharacters and multi-line injection in adbkey.pub remain strictly rejected.
    const auto pub_meta = tmp.path / "adbkey_meta.pub";
    write_dummy_file(pub_meta, valid_b64 + "= user;rm -rf /\n");
    REQUIRE(qiv::vmm::load_adb_key_initramfs_overlay_from_file(pub_meta).empty());
    const auto pub_multi = tmp.path / "adbkey_multi.pub";
    write_dummy_file(pub_multi, valid_b64 + "=\n" + valid_b64 + "=\n");
    REQUIRE(qiv::vmm::load_adb_key_initramfs_overlay_from_file(pub_multi).empty());
}

TEST_CASE("Phase 6H GPU: Adreno GL/Vulkan metadata parity, honest extensions, and EGL completeness", "[phase6h][gpu]") {
    auto read_repo_file = [](const char* rel_path) -> std::string {
        const auto full = std::filesystem::path(QIV_SOURCE_DIR) / rel_path;
        std::ifstream ifs(full, std::ios::binary);
        REQUIRE(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    };

    // 1. Canonical Adreno metadata table resolves distinct deviceIDs and clean GL_VERSION (no hybrid ANGLE suffix).
    const std::array<const char*, 6> renderers = {
        "Adreno (TM) 530",
        "Adreno (TM) 540",
        "Adreno (TM) 640",
        "Adreno (TM) 710",
        "Adreno (TM) 740",
        "Adreno (TM) 840",
    };
    std::unordered_set<uint32_t> seen_dev_ids;
    for (const char* r : renderers) {
        const auto meta = qiv::gfx::lookup_adreno_tier_metadata(r);
        REQUIRE(meta.has_value());
        CHECK(meta->vulkan_vendor_id == 0x5143u);
        CHECK(meta->vulkan_device_id != 0u);
        CHECK(seen_dev_ids.insert(meta->vulkan_device_id).second);
        CHECK(std::string_view(meta->gl_vendor) == "Qualcomm");
        CHECK(std::string_view(meta->gl_renderer) == r);
        const std::string_view ver(meta->gl_version_string);
        CHECK(ver.starts_with("OpenGL ES 3.0 V@0"));
        CHECK(ver.find("ANGLE") == std::string_view::npos);
        CHECK(qiv::gfx::format_adreno_gl_version(*meta, false).starts_with("OpenGL ES 3.0 V@0"));
        CHECK(qiv::gfx::format_adreno_gl_version(*meta, true).starts_with("OpenGL ES 3.2 V@0"));
    }
    CHECK_FALSE(qiv::gfx::lookup_adreno_tier_metadata("QivPlayer ANGLE D3D11").has_value());

    // 2. Honest Vulkan ICD & product feature claims (Review Focus #2): no unbacked Vulkan 1.2/1.3 extensions or ES 3.1 AEP.
    const std::string vk_icd = read_repo_file("guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp");
    CHECK(vk_icd.find("VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME") == std::string::npos);
    CHECK(vk_icd.find("VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME") == std::string::npos);
    CHECK(vk_icd.find("VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME") == std::string::npos);
    CHECK(vk_icd.find("VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES") != std::string::npos);
    CHECK(vk_icd.find("lookup_adreno_tier_metadata") != std::string::npos);

    const std::string egl_src = read_repo_file("guest/android/hardware/qiv/gl/egl_android.cpp");
    CHECK(egl_src.find("EGL_KHR_no_config_context") != std::string::npos);
    CHECK(egl_src.find("EGL_EXT_buffer_age") != std::string::npos);
    CHECK(egl_src.find("EGL_BUFFER_AGE_EXT") != std::string::npos);
    CHECK(egl_src.find("g_context_versions") != std::string::npos);

    const std::string gles_src = read_repo_file("guest/android/hardware/qiv/gl/gles2_android.cpp");
    CHECK(gles_src.find("lookup_adreno_tier_metadata") != std::string::npos);

    const std::string mk = read_repo_file("guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk");
    CHECK(mk.find("android.hardware.opengles.aep.xml") == std::string::npos);
}

TEST_CASE("Phase 7B.6B Deferred Minors: CLI help, MSAA sample resolution, glMapBufferRange overflow guard, and source/ext caps",
          "[phase6f][unit][phase7b6b_minors]") {
    auto read_repo_file = [](const char* rel_path) -> std::string {
        const auto full = std::filesystem::path(QIV_SOURCE_DIR) / rel_path;
        std::ifstream ifs(full, std::ios::binary);
        REQUIRE(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    };

    // Minor #1B: glRenderbufferStorageMultisample resolves smallest supported sample count >= requested
    // and rejects negative or > max_supported counts.
    {
        const int32_t supported[] = {4, 2};
        int32_t actual = -1;
        CHECK(qiv::gfx::qiv_gles_resolve_msaa_samples(0, supported, 2u, actual));
        CHECK(actual == 0);
        CHECK(qiv::gfx::qiv_gles_resolve_msaa_samples(2, supported, 2u, actual));
        CHECK(actual == 2);
        CHECK(qiv::gfx::qiv_gles_resolve_msaa_samples(3, supported, 2u, actual));
        CHECK(actual == 4);
        CHECK(qiv::gfx::qiv_gles_resolve_msaa_samples(4, supported, 2u, actual));
        CHECK(actual == 4);
        CHECK_FALSE(qiv::gfx::qiv_gles_resolve_msaa_samples(8, supported, 2u, actual));
        CHECK_FALSE(qiv::gfx::qiv_gles_resolve_msaa_samples(-1, supported, 2u, actual));
    }

    // Minor #4: glMapBufferRange rejects signed offset + length overflow near INT64_MAX.
    {
        constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
        CHECK(qiv::gfx::qiv_gles_valid_map_buffer_range(0, 1024));
        CHECK(qiv::gfx::qiv_gles_valid_map_buffer_range(kMax - 32, 32));
        CHECK_FALSE(qiv::gfx::qiv_gles_valid_map_buffer_range(-1, 16));
        CHECK_FALSE(qiv::gfx::qiv_gles_valid_map_buffer_range(0, 0));
        CHECK_FALSE(qiv::gfx::qiv_gles_valid_map_buffer_range(0, (64LL << 20) + 1));
        CHECK_FALSE(qiv::gfx::qiv_gles_valid_map_buffer_range(kMax, 1));
        CHECK_FALSE(qiv::gfx::qiv_gles_valid_map_buffer_range(kMax - 16, 32));
    }

    // Minor #2: --gfx-backend CLI help text reflects D2 default promotion (no stale ANGLE default / preview).
    {
        const std::string main_cpp = read_repo_file("host/app/main.cpp");
        CHECK(main_cpp.find("default: ANGLE") == std::string::npos);
        CHECK(main_cpp.find("'vulkan' (preview)") == std::string::npos);
    }

    // Minor #6: rt_glCreateShaderProgramString enforces explicit kMaxShaderSourceBytes cap.
    {
        const std::string rt_cpp = read_repo_file("host/gfx/render_thread.cpp");
        CHECK(rt_cpp.find("kMaxShaderSourceBytes") != std::string::npos);
    }

    // Minor #8: dev_exts scan cap raised to kMaxAngleVulkanDeviceExts (4096).
    {
        const std::string angle_cpp = read_repo_file("host/gfx/angle_backend.cpp");
        CHECK(angle_cpp.find("kMaxAngleVulkanDeviceExts") != std::string::npos);
    }
}

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Phase 6I: three GPU tiers, eight devices, default identity, Custom GPU, guest table rows.
#include <catch2/catch_test_macros.hpp>

#include "app/device_presets.hpp"
#include "app/gms_installer.hpp"
#include "app/instance_manager.hpp"
#include "hardware/qiv/gl/qiv_gpu_identity.hpp"
#include "shell/imgui_overlay.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>

TEST_CASE("Phase 6I Catalog: three Adreno tiers, eight devices, no neutral entry", "[phase6i][catalog]") {
    using namespace qiv::app;

    const auto gpus = gpu_model_presets();
    REQUIRE(gpus.size() == 3u);
    const std::array<std::tuple<const char*, GpuPresetTier, const char*, const char*>, 3> tiers = {{
        {"adreno_710", GpuPresetTier::Low, "Low: Adreno (TM) 710", "Adreno (TM) 710"},
        {"adreno_740", GpuPresetTier::Medium, "Medium (Default): Adreno (TM) 740", "Adreno (TM) 740"},
        {"adreno_840", GpuPresetTier::High, "High: Adreno (TM) 840", "Adreno (TM) 840"},
    }};
    for (size_t i = 0u; i < tiers.size(); ++i) {
        const auto& [id, tier, display, renderer] = tiers[i];
        INFO("gpu=" << id);
        CHECK(std::string_view(gpus[i].id) == id); // the list order is Low, Medium, High
        const auto* g = find_gpu_model_preset(id);
        REQUIRE(g != nullptr);
        CHECK(g->tier == tier);
        CHECK(std::string_view(g->display_name) == display);
        CHECK(std::string_view(g->vendor) == "Qualcomm");
        CHECK(std::string_view(g->renderer) == renderer);
        CHECK(g->vulkan_vendor_id == 0x5143u);
        CHECK(qiv::gfx::infer_vulkan_vendor_id(g->vendor, g->renderer, 0u) == 0x5143u);
        CHECK(is_valid_custom_gpu_identity(g->vendor, g->renderer));
    }
    for (const char* gone : {"default", "adreno_540", "adreno_640", "adreno_530", "adreno_618", "adreno_650",
                             "adreno_750", "adreno_830", "immortalis_g720", "mali_g715", "mali_g615_mc2",
                             "xclipse_530", "maleoon_910", "custom", ""}) {
        INFO("gone=" << gone);
        CHECK(find_gpu_model_preset(gone) == nullptr);
    }

    const auto models = device_model_presets();
    REQUIRE(models.size() == 8u);
    std::unordered_set<std::string_view> seen;
    for (const auto& m : models) {
        INFO("model=" << m.id);
        CHECK(seen.insert(m.id).second);
        CHECK(std::string_view(m.marketing_name).size() > 0u);
        CHECK(encode_boot_prop_value(m.marketing_name, kMaxBootIdentityShortLen).has_value());
        CHECK(is_valid_custom_device_identity(m.brand, m.manufacturer, m.model, m.device_code));
        const auto* linked = find_gpu_model_preset(m.default_gpu_preset_id);
        REQUIRE(linked != nullptr);
        CHECK(linked->tier == m.gpu_tier);
        CHECK(m.recommended_tier_count == 3u);
        for (size_t t = 0u; t < m.recommended_tier_count; ++t) {
            // Below 3 GB Android runs in low-RAM mode, which hides store listings.
            CHECK(m.recommended_tiers[t].ram_mb >= 4096u);
        }
    }
    const std::array<std::tuple<const char*, const char*, const char*, const char*, const char*, const char*>, 8> rows = {{
        {"samsung_s26_ultra", "Galaxy S26 Ultra", "samsung", "SM-S948B", "m3q", "adreno_840"},
        {"oneplus_15", "OnePlus 15", "OnePlus", "CPH2747", "OP60FFL1", "adreno_840"},
        {"xiaomi_17", "Xiaomi 17", "Xiaomi", "25113PN0EG", "pudding", "adreno_840"},
        {"samsung_s23_ultra", "Galaxy S23 Ultra", "samsung", "SM-S918B", "dm3q", "adreno_740"},
        {"oneplus_11", "OnePlus 11", "OnePlus", "CPH2449", "OP594DL1", "adreno_740"},
        {"xiaomi_13", "Xiaomi 13", "Xiaomi", "2211133G", "fuxi", "adreno_740"},
        {"samsung_tab_s9_ultra", "Galaxy Tab S9 Ultra", "samsung", "SM-X910", "gts9uwifi", "adreno_740"},
        {"samsung_a36_5g", "Galaxy A36 5G", "samsung", "SM-A366B", "a36xq", "adreno_710"},
    }};
    for (const auto& [id, mkt, brand, model, dev, gpu_id] : rows) {
        INFO("model=" << id);
        const auto* p = find_device_model_preset(id);
        REQUIRE(p != nullptr);
        CHECK(std::string_view(p->marketing_name) == mkt);
        CHECK(std::string_view(p->brand) == brand);
        CHECK(std::string_view(p->model) == model);
        CHECK(std::string_view(p->device_code) == dev);
        CHECK(std::string_view(p->default_gpu_preset_id) == gpu_id);
    }
    for (const char* gone : {"qivplayer", "samsung_s8", "pixel_2", "oneplus_5t", "samsung_s10", "pixel_4",
                             "oneplus_7t", "custom", ""}) {
        INFO("gone=" << gone);
        CHECK(find_device_model_preset(gone) == nullptr);
    }

    CHECK(kDefaultModelPresetId == "samsung_s23_ultra");
    CHECK(kDefaultGpuPresetId == "adreno_740");
    CHECK(std::string_view(default_device_model_preset().id) == kDefaultModelPresetId);
    CHECK(std::string_view(default_gpu_model_preset().id) == kDefaultGpuPresetId);
    CHECK(std::string_view(default_device_model_preset().default_gpu_preset_id) == kDefaultGpuPresetId);
}

TEST_CASE("Phase 6I Migration: retired, neutral and unknown ids move to the catalog", "[phase6i][migration]") {
    using namespace qiv::app;

    const std::array<std::pair<const char*, const char*>, 19> gpu_map = {{
        {"adreno_710", "adreno_710"}, {"adreno_740", "adreno_740"}, {"adreno_840", "adreno_840"},
        {"custom", "custom"},
        {"adreno_830", "adreno_840"},
        {"adreno_540", "adreno_710"}, {"adreno_530", "adreno_710"},
        {"default", "adreno_740"}, {"", "adreno_740"},
        {"adreno_640", "adreno_740"}, {"adreno_650", "adreno_740"}, {"adreno_618", "adreno_740"},
        {"adreno_750", "adreno_740"},
        {"immortalis_g720", "adreno_740"}, {"mali_g715", "adreno_740"}, {"mali_g615_mc2", "adreno_740"},
        {"xclipse_530", "adreno_740"}, {"maleoon_910", "adreno_740"},
        {"some_future_gpu", "adreno_740"},
    }};
    for (const auto& [from, to] : gpu_map) {
        INFO("gpu from=" << from);
        CHECK(migrate_legacy_gpu_preset_id(from) == to);
        // The map is idempotent: a migrated id maps to itself.
        CHECK(migrate_legacy_gpu_preset_id(migrate_legacy_gpu_preset_id(from)) == to);
    }

    const std::array<std::pair<const char*, const char*>, 29> model_map = {{
        {"samsung_s26_ultra", "samsung_s26_ultra"}, {"oneplus_15", "oneplus_15"}, {"xiaomi_17", "xiaomi_17"},
        {"samsung_s23_ultra", "samsung_s23_ultra"}, {"oneplus_11", "oneplus_11"}, {"xiaomi_13", "xiaomi_13"},
        {"samsung_tab_s9_ultra", "samsung_tab_s9_ultra"}, {"samsung_a36_5g", "samsung_a36_5g"},
        {"custom", "custom"},
        {"samsung_s25_ultra", "samsung_s26_ultra"}, {"oneplus_13", "oneplus_15"}, {"xiaomi_14_ultra", "xiaomi_17"},
        {"oneplus_12", "oneplus_11"}, {"oneplus_7t", "oneplus_11"},
        {"samsung_s8", "samsung_a36_5g"}, {"pixel_2", "samsung_a36_5g"}, {"oneplus_5t", "samsung_a36_5g"},
        {"qivplayer", "samsung_s23_ultra"}, {"", "samsung_s23_ultra"},
        {"samsung_s10", "samsung_s23_ultra"}, {"pixel_4", "samsung_s23_ultra"},
        {"pixel_9_pro_xl", "samsung_s23_ultra"}, {"pixel_8a", "samsung_s23_ultra"}, {"samsung_a55", "samsung_s23_ultra"},
        {"samsung_s24_ultra", "samsung_s23_ultra"}, {"asus_rog_8_pro", "samsung_s23_ultra"},
        {"redmagic_9_pro", "samsung_s23_ultra"}, {"sony_xperia_1_vi", "samsung_s23_ultra"},
        {"unknown_legacy_phone", "samsung_s23_ultra"},
    }};
    for (const auto& [from, to] : model_map) {
        INFO("model from=" << from);
        CHECK(migrate_legacy_model_preset_id(from) == to);
        CHECK(migrate_legacy_model_preset_id(migrate_legacy_model_preset_id(from)) == to);
    }
}

TEST_CASE("Phase 6I Identity rules: a catalog id carries the catalog strings and Custom must be valid", "[phase6i][identity]") {
    using namespace qiv::app;

    const DeviceIdentity s23{"samsung_s23_ultra", "samsung", "samsung", "SM-S918B", "dm3q"};
    const GpuIdentity a740{"adreno_740", "Qualcomm", "Adreno (TM) 740"};
    CHECK(default_reference_device_identity() == s23);
    CHECK(default_reference_gpu_identity() == a740);
    CHECK(default_device_identity() == default_device_identity_for_policy(kIdentityPolicy));
    CHECK(default_gpu_identity() == default_gpu_identity_for_policy(kIdentityPolicy));

    // The baseline (the InstanceConfig{} member defaults) never survives.
    CHECK(normalize_device_identity({"qivplayer", "QivPlayer", "QivPlayer", "QivPlayer", "qivplayer"}) == s23);
    CHECK(normalize_gpu_identity({"default", "", ""}) == a740);
    CHECK(normalize_device_identity({}) == s23);
    CHECK(normalize_gpu_identity({}) == a740);

    // Retired tiers.
    CHECK(normalize_gpu_identity({"adreno_540", "Qualcomm", "Adreno (TM) 540"}) ==
          (GpuIdentity{"adreno_710", "Qualcomm", "Adreno (TM) 710"}));
    CHECK(normalize_gpu_identity({"adreno_640", "Qualcomm", "Adreno (TM) 640"}) == a740);
    CHECK(normalize_device_identity({"samsung_s8", "samsung", "samsung", "SM-G950U", "dreamqltesq"}) ==
          (DeviceIdentity{"samsung_a36_5g", "samsung", "samsung", "SM-A366B", "a36xq"}));
    CHECK(normalize_device_identity({"oneplus_7t", "OnePlus", "OnePlus", "HD1905", "OnePlus7T"}) ==
          (DeviceIdentity{"oneplus_11", "OnePlus", "OnePlus", "CPH2449", "OP594DL1"}));

    // A catalog id always carries the catalog's strings.
    CHECK(normalize_device_identity({"samsung_s23_ultra", "", "x", "SM-OTHER", "zzz"}) == s23);
    CHECK(normalize_gpu_identity({"adreno_740", "", ""}) == a740);
    CHECK(normalize_gpu_identity({"adreno_840", "Qualcomm", "Adreno (TM) 740"}) ==
          (GpuIdentity{"adreno_840", "Qualcomm", "Adreno (TM) 840"}));

    // A valid Custom identity is kept byte for byte: the Pixel XL recipe (decision D20).
    const DeviceIdentity pixel_xl{"custom", "google", "Google", "Pixel XL", "marlin"};
    const GpuIdentity a530{"custom", "Qualcomm", "Adreno (TM) 530"};
    CHECK(normalize_device_identity(pixel_xl) == pixel_xl);
    CHECK(normalize_gpu_identity(a530) == a530);

    // An invalid Custom identity falls back to the default identity.
    CHECK(normalize_gpu_identity({"custom", "", ""}) == a740);
    CHECK(normalize_gpu_identity({"custom", "Qualcomm", ""}) == a740);
    CHECK(normalize_gpu_identity({"custom", "", "Adreno (TM) 530"}) == a740);
    CHECK(normalize_gpu_identity({"custom", "Qual=comm", "Adreno (TM) 530"}) == a740);
    CHECK(normalize_gpu_identity({"custom", "Qualcomm", std::string(49u, 'A')}) == a740);
    CHECK(normalize_device_identity({"custom", "google", "Google", "Pixel;XL", "marlin"}) == s23);
    CHECK(normalize_device_identity({"custom", "google", "Google", "", "marlin"}) == s23);

    // Normalising twice changes nothing, and the result is always storable.
    for (const auto& gpu : {a740, a530, GpuIdentity{"adreno_640", "x", "y"}, GpuIdentity{"custom", "", ""}}) {
        const GpuIdentity once = normalize_gpu_identity(gpu);
        CHECK(normalize_gpu_identity(once) == once);
        CHECK((once.preset_id == kCustomPresetId || find_gpu_model_preset(once.preset_id) != nullptr));
        CHECK(is_valid_custom_gpu_identity(once.vendor, once.renderer));
    }

    CHECK(is_valid_custom_gpu_identity("Qualcomm", "Adreno (TM) 530"));
    CHECK(is_valid_custom_gpu_identity(std::string(32u, 'v'), std::string(48u, 'r')));
    CHECK_FALSE(is_valid_custom_gpu_identity(std::string(33u, 'v'), "Adreno (TM) 530"));
    CHECK_FALSE(is_valid_custom_gpu_identity("Qualcomm", std::string(49u, 'r')));
    CHECK_FALSE(is_valid_custom_gpu_identity("", "Adreno (TM) 530"));
    CHECK_FALSE(is_valid_custom_gpu_identity("Qualcomm", ""));
    CHECK_FALSE(is_valid_custom_gpu_identity("Qualcomm", "Adreno~530"));
    CHECK_FALSE(is_valid_custom_gpu_identity("Qualcomm", "Adreno \"530\""));
}

TEST_CASE("Phase 6I Guest table: Adreno 530 and 710 rows, six distinct identities", "[phase6i][guest_table]") {
    using qiv::gfx::lookup_adreno_tier_metadata;

    const std::array<std::tuple<const char*, uint32_t, uint32_t, const char*>, 6> rows = {{
        {"Adreno (TM) 530", 0x05030002u, 0x00500300u, "OpenGL ES 3.0 V@0615.0 QivPlayer"},
        {"Adreno (TM) 540", 0x05040001u, 0x00500400u, "OpenGL ES 3.0 V@0615.0 QivPlayer"},
        {"Adreno (TM) 640", 0x06040001u, 0x00600400u, "OpenGL ES 3.0 V@0676.0 QivPlayer"},
        {"Adreno (TM) 710", 0x07010000u, 0x00700100u, "OpenGL ES 3.0 V@0744.0 QivPlayer"},
        {"Adreno (TM) 740", 0x07040001u, 0x00700400u, "OpenGL ES 3.0 V@0744.0 QivPlayer"},
        {"Adreno (TM) 840", 0x08040001u, 0x00800400u, "OpenGL ES 3.0 V@0805.0 QivPlayer"},
    }};
    std::unordered_set<uint32_t> device_ids;
    std::unordered_set<uint32_t> driver_versions;
    for (const auto& [renderer, device_id, driver_version, gl_version] : rows) {
        INFO("renderer=" << renderer);
        const auto meta = lookup_adreno_tier_metadata(renderer);
        REQUIRE(meta.has_value());
        CHECK(meta->vulkan_vendor_id == 0x5143u);
        CHECK(meta->vulkan_device_id == device_id);
        CHECK(meta->vulkan_driver_version == driver_version);
        CHECK(device_ids.insert(meta->vulkan_device_id).second);
        CHECK(driver_versions.insert(meta->vulkan_driver_version).second);
        CHECK(std::string_view(meta->gl_vendor) == "Qualcomm");
        CHECK(std::string_view(meta->gl_renderer) == renderer);
        CHECK(std::string_view(meta->gl_version_string) == gl_version);
        CHECK(std::string_view(meta->gl_version_string).starts_with("OpenGL ES 3.0 V@0"));
        CHECK(std::string_view(meta->gl_version_string).find("ANGLE") == std::string_view::npos);
    }
    // The lookup is by substring: no row's name may appear inside another row's name.
    for (const auto& row_a : rows) {
        for (const auto& row_b : rows) {
            const std::string_view a = std::get<0>(row_a);
            const std::string_view b = std::get<0>(row_b);
            if (a != b) {
                CHECK(a.find(b) == std::string_view::npos);
            }
        }
    }
    // Every catalog GPU has a row.
    for (const auto& g : qiv::app::gpu_model_presets()) {
        INFO("gpu=" << g.id);
        CHECK(lookup_adreno_tier_metadata(g.renderer).has_value());
    }
    CHECK_FALSE(lookup_adreno_tier_metadata("QivPlayer ANGLE D3D11").has_value());
    CHECK_FALSE(lookup_adreno_tier_metadata("Adreno (TM) 650").has_value());
    CHECK_FALSE(lookup_adreno_tier_metadata("").has_value());
    // The decimal forms the hardware matrix searches for in `cmd gpu vkjson`.
    CHECK(std::to_string(0x5143u) == "20803");
    CHECK(std::to_string(0x05030002u) == "84082690");
    CHECK(std::to_string(0x07010000u) == "117506048");
}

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

void write_text_file(const std::filesystem::path& p, std::string_view content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_repo_file(const char* rel_path) {
    std::ifstream ifs(std::filesystem::path(QIV_SOURCE_DIR) / rel_path, std::ios::binary);
    REQUIRE(ifs.is_open());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

struct FakeStage {
    std::filesystem::path stage;
    std::filesystem::path kernel;
    std::filesystem::path userdata;
};

// The same dummy files the Phase 6F unit test uses: enough for build_android_launch_plan().
FakeStage make_fake_stage(const std::filesystem::path& root) {
    FakeStage fake{root / "stage", root / "bzImage", root / "stage" / "userdata.ext4.img"};
    write_text_file(fake.kernel, "k");
    write_text_file(fake.stage / "android-ramdisk.cpio.gz", "r");
    write_text_file(fake.stage / "system.erofs.img", "s");
    write_text_file(fake.stage / "vendor.erofs.img", "v");
    write_text_file(fake.userdata, "u");
    write_text_file(
        fake.stage / qiv::app::kImageManifestFileName,
        qiv::app::format_matching_image_manifest_json());
    return fake;
}

// Writes <root>/<id>/instance.json with the given identity lines and loads it.
qiv::app::InstanceConfig load_with_identity(
    const std::filesystem::path& instances_root,
    const std::string& id,
    std::string_view identity_json_lines) {
    std::string json = "{\n  \"id\": \"" + id + "\",\n  \"name\": \"My Phone\",\n"
                       "  \"device_name\": \"My Phone\",\n  \"adb_port\": 5571";
    if (!identity_json_lines.empty()) {
        json += ",\n";
        json += identity_json_lines;
    }
    json += "\n}\n";
    write_text_file(instances_root / id / "instance.json", json);
    qiv::app::InstanceManager mgr(instances_root);
    auto loaded = mgr.load_instance(id);
    REQUIRE(loaded.has_value());
    return *loaded;
}

void expect_default_identity(const qiv::app::InstanceConfig& cfg) {
    CHECK(cfg.model_preset_id == "samsung_s23_ultra");
    CHECK(cfg.device_brand == "samsung");
    CHECK(cfg.device_manufacturer == "samsung");
    CHECK(cfg.device_model == "SM-S918B");
    CHECK(cfg.device_code == "dm3q");
    CHECK(cfg.gpu_preset_id == "adreno_740");
    CHECK(cfg.gpu_vendor == "Qualcomm");
    CHECK(cfg.gpu_renderer == "Adreno (TM) 740");
}

constexpr std::string_view kDefaultIdentityCmdline =
    " androidboot.qiv_brand=samsung androidboot.qiv_manufacturer=samsung androidboot.qiv_model=SM-S918B"
    " androidboot.qiv_device=dm3q androidboot.qiv_gpu_vendor=Qualcomm"
    " androidboot.qiv_gpu_renderer=Adreno~(TM)~740";

constexpr std::string_view kPixelXlCmdline =
    " androidboot.qiv_brand=google androidboot.qiv_manufacturer=Google androidboot.qiv_model=Pixel~XL"
    " androidboot.qiv_device=marlin androidboot.qiv_gpu_vendor=Qualcomm"
    " androidboot.qiv_gpu_renderer=Adreno~(TM)~530";

} // namespace

TEST_CASE("Phase 6I Instance: a new instance is a Galaxy S23 Ultra with Adreno 740 and load never returns the baseline", "[phase6i][instance]") {
    using namespace qiv::app;
    TempDir tmp("qiv_6i_instance");
    const FakeStage fake = make_fake_stage(tmp.path);
    const auto root = tmp.path / "instances";
    InstanceManager mgr(root);

    // The baseline constants are the InstanceConfig{} member defaults.
    const InstanceConfig base{};
    CHECK(base.model_preset_id == kBaselineModelPresetId);
    CHECK(base.gpu_preset_id == kBaselineGpuPresetId);
    CHECK(base.gpu_vendor.empty());
    CHECK(base.gpu_renderer.empty());

    // 1. create_instance (D17, D24).
    auto created = mgr.create_instance("Fresh Phone", fake.userdata, AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    expect_default_identity(*created);
    CHECK(created->device_name == "Fresh Phone"); // the name stays the user's
    auto reloaded = mgr.load_instance(created->id);
    REQUIRE(reloaded.has_value());
    expect_default_identity(*reloaded);
    CHECK(reloaded->name == created->name);
    CHECK(reloaded->adb_port == created->adb_port);

    // 2. First run, and the second call that loads what the first one saved.
    auto first_run = mgr.ensure_default_instance(fake.userdata);
    REQUIRE(first_run.has_value());
    CHECK(first_run->id == "default");
    expect_default_identity(*first_run);
    auto second_run = mgr.ensure_default_instance(fake.userdata);
    REQUIRE(second_run.has_value());
    expect_default_identity(*second_run);

    // 3. A clone keeps the identity of its source.
    InstanceConfig low = *created;
    low.model_preset_id = "samsung_a36_5g";
    low.gpu_preset_id = "adreno_710";
    normalize_instance_identity(low);
    CHECK(low.device_model == "SM-A366B");
    CHECK(low.device_code == "a36xq");
    CHECK(low.gpu_renderer == "Adreno (TM) 710");
    REQUIRE(mgr.save_instance(low).has_value());
    auto cloned = mgr.clone_instance(low.id, "Clone");
    REQUIRE(cloned.has_value());
    CHECK(cloned->model_preset_id == "samsung_a36_5g");
    CHECK(cloned->device_model == "SM-A366B");
    CHECK(cloned->gpu_preset_id == "adreno_710");
    CHECK(cloned->gpu_renderer == "Adreno (TM) 710");

    // 4. Load (D21). Nothing but the eight identity fields may change.
    {
        const InstanceConfig cfg = load_with_identity(root, "neutral1", R"json(  "model_preset_id": "qivplayer",
  "device_brand": "QivPlayer",
  "device_manufacturer": "QivPlayer",
  "device_model": "QivPlayer",
  "device_code": "qivplayer",
  "gpu_preset_id": "default",
  "gpu_vendor": "",
  "gpu_renderer": "")json");
        expect_default_identity(cfg);
        CHECK(cfg.name == "My Phone");
        CHECK(cfg.device_name == "My Phone");
        CHECK(cfg.adb_port == 5571u);
    }
    {
        // A file from before the identity fields existed.
        const InstanceConfig cfg = load_with_identity(root, "nofields1", "");
        expect_default_identity(cfg);
    }
    {
        const InstanceConfig cfg = load_with_identity(root, "retiredlow1", R"json(  "model_preset_id": "samsung_s8",
  "device_brand": "samsung",
  "device_manufacturer": "samsung",
  "device_model": "SM-G950U",
  "device_code": "dreamqltesq",
  "gpu_preset_id": "adreno_540",
  "gpu_vendor": "Qualcomm",
  "gpu_renderer": "Adreno (TM) 540")json");
        CHECK(cfg.model_preset_id == "samsung_a36_5g");
        CHECK(cfg.device_model == "SM-A366B");
        CHECK(cfg.device_code == "a36xq");
        CHECK(cfg.gpu_preset_id == "adreno_710");
        CHECK(cfg.gpu_renderer == "Adreno (TM) 710");
        CHECK(cfg.device_name == "My Phone");
    }
    {
        const InstanceConfig cfg = load_with_identity(root, "retiredmid1", R"json(  "model_preset_id": "oneplus_7t",
  "device_brand": "OnePlus",
  "device_manufacturer": "OnePlus",
  "device_model": "HD1905",
  "device_code": "OnePlus7T",
  "gpu_preset_id": "adreno_640",
  "gpu_vendor": "Qualcomm",
  "gpu_renderer": "Adreno (TM) 640")json");
        CHECK(cfg.model_preset_id == "oneplus_11");
        CHECK(cfg.device_model == "CPH2449");
        CHECK(cfg.gpu_preset_id == "adreno_740");
        CHECK(cfg.gpu_renderer == "Adreno (TM) 740");
    }
    {
        // A catalog id with strings that are not the catalog's.
        const InstanceConfig cfg = load_with_identity(root, "stale1", R"json(  "model_preset_id": "samsung_s23_ultra",
  "device_brand": "samsung",
  "device_manufacturer": "samsung",
  "device_model": "SM-OTHER",
  "device_code": "other",
  "gpu_preset_id": "adreno_840",
  "gpu_vendor": "",
  "gpu_renderer": "")json");
        CHECK(cfg.device_model == "SM-S918B");
        CHECK(cfg.device_code == "dm3q");
        CHECK(cfg.gpu_preset_id == "adreno_840");
        CHECK(cfg.gpu_vendor == "Qualcomm");
        CHECK(cfg.gpu_renderer == "Adreno (TM) 840");
    }
    {
        // A valid Custom identity is kept as it is: the Pixel XL recipe (D20).
        const InstanceConfig cfg = load_with_identity(root, "pixelxl1", R"json(  "model_preset_id": "custom",
  "device_brand": "google",
  "device_manufacturer": "Google",
  "device_model": "Pixel XL",
  "device_code": "marlin",
  "gpu_preset_id": "custom",
  "gpu_vendor": "Qualcomm",
  "gpu_renderer": "Adreno (TM) 530")json");
        CHECK(cfg.model_preset_id == "custom");
        CHECK(cfg.device_brand == "google");
        CHECK(cfg.device_manufacturer == "Google");
        CHECK(cfg.device_model == "Pixel XL");
        CHECK(cfg.device_code == "marlin");
        CHECK(cfg.gpu_preset_id == "custom");
        CHECK(cfg.gpu_vendor == "Qualcomm");
        CHECK(cfg.gpu_renderer == "Adreno (TM) 530");
    }
    {
        // A Custom GPU without a renderer cannot boot as Custom.
        const InstanceConfig cfg = load_with_identity(root, "badcustom1", R"json(  "model_preset_id": "samsung_s26_ultra",
  "gpu_preset_id": "custom",
  "gpu_vendor": "Qualcomm",
  "gpu_renderer": "")json");
        CHECK(cfg.model_preset_id == "samsung_s26_ultra");
        CHECK(cfg.device_model == "SM-S948B");
        CHECK(cfg.gpu_preset_id == "adreno_740");
        CHECK(cfg.gpu_renderer == "Adreno (TM) 740");
    }

    // 5. The kernel command line: neutral under PresetsOptIn until user explicitly opts in (S3.6 Q2).
    {
        auto neutral_plan = build_android_launch_plan(fake.stage, fake.kernel, *created, fake.userdata);
        REQUIRE(neutral_plan.has_value());
        CHECK_FALSE(created->identity_overrides_enabled);
        for (const char* arg : {"androidboot.qiv_brand=", "androidboot.qiv_manufacturer=", "androidboot.qiv_model=",
                                "androidboot.qiv_device=", "androidboot.qiv_gpu_vendor=",
                                "androidboot.qiv_gpu_renderer="}) {
            INFO("neutral_arg=" << arg);
            CHECK(neutral_plan->cmdline.find(arg) == std::string::npos);
        }
    }
    InstanceConfig opted_in = *created;
    opted_in.identity_overrides_enabled = true;
    auto plan = build_android_launch_plan(fake.stage, fake.kernel, opted_in, fake.userdata);
    REQUIRE(plan.has_value());
    CHECK(plan->cmdline.find(kDefaultIdentityCmdline) != std::string::npos);

    // 6. The engineering baseline adds no identity argument, and the default can be put back.
    InstanceConfig pinned = *created;
    apply_baseline_identity(pinned);
    CHECK(pinned.model_preset_id == kBaselineModelPresetId);
    CHECK(pinned.gpu_preset_id == kBaselineGpuPresetId);
    CHECK(pinned.gpu_renderer.empty());
    CHECK(pinned.name == created->name);
    auto base_plan = build_android_launch_plan(fake.stage, fake.kernel, pinned, fake.userdata);
    REQUIRE(base_plan.has_value());
    for (const char* arg : {"androidboot.qiv_brand=", "androidboot.qiv_manufacturer=", "androidboot.qiv_model=",
                            "androidboot.qiv_device=", "androidboot.qiv_gpu_vendor=",
                            "androidboot.qiv_gpu_renderer="}) {
        INFO("arg=" << arg);
        CHECK(base_plan->cmdline.find(arg) == std::string::npos);
    }
    apply_default_identity(pinned);
    expect_default_identity(pinned);
}

TEST_CASE("Phase 6I Draft: the settings draft never holds the baseline", "[phase6i][draft]") {
    // A card with the neutral member defaults, as a hand-built configuration would produce.
    const qiv::shell::HudInstanceCard card{};
    qiv::shell::HudSettingsDraft draft{};
    qiv::shell::populate_draft_from_card(draft, card);
    CHECK(draft.model_preset_id == "samsung_s23_ultra");
    CHECK(draft.device_brand == "samsung");
    CHECK(draft.device_model == "SM-S918B");
    CHECK(draft.device_code == "dm3q");
    CHECK(draft.gpu_preset_id == "adreno_740");
    CHECK(draft.gpu_vendor == "Qualcomm");
    CHECK(draft.gpu_renderer == "Adreno (TM) 740");
    CHECK_FALSE(draft.identity_overrides_enabled);
    CHECK_FALSE(draft.dirty);

    qiv::shell::apply_gpu_preset_to_draft(draft, "adreno_710");
    CHECK(draft.gpu_preset_id == "adreno_710");
    CHECK(draft.gpu_renderer == "Adreno (TM) 710");
    CHECK(draft.identity_overrides_enabled);
    CHECK(draft.dirty);

    // Retired and neutral ids can no longer be put into a draft.
    qiv::shell::apply_gpu_preset_to_draft(draft, "default");
    CHECK(draft.gpu_preset_id == "adreno_740");
    CHECK(draft.gpu_renderer == "Adreno (TM) 740");
    qiv::shell::apply_gpu_preset_to_draft(draft, "adreno_540");
    CHECK(draft.gpu_preset_id == "adreno_710");
    qiv::shell::apply_gpu_preset_to_draft(draft, "adreno_640");
    CHECK(draft.gpu_preset_id == "adreno_740");

    // Choosing a device still never changes the GPU.
    qiv::shell::apply_gpu_preset_to_draft(draft, "adreno_840");
    qiv::shell::apply_device_model_preset_to_draft(draft, "samsung_a36_5g");
    CHECK(draft.model_preset_id == "samsung_a36_5g");
    CHECK(draft.device_model == "SM-A366B");
    CHECK(draft.display_name == "Galaxy A36 5G");
    CHECK(draft.gpu_preset_id == "adreno_840");
}

TEST_CASE("Phase 6I UI text: the neutral entries are gone from the lists", "[phase6i][ui_text]") {
    // A guard for the list texts. It does not replace the owner's look at the real screen.
    const std::string overlay = read_repo_file("host/shell/imgui_overlay.cpp");
    for (const char* gone : {"Default (Native QivPlayer)", "Base Model", "4 Canonical Virtual GPU Tiers",
                             "Automatic (Recommended)", "Native QivPlayer ANGLE", "Ultra Tier",
                             "Adreno 540)", "Adreno 640)"}) {
        INFO("gone=" << gone);
        CHECK(overlay.find(gone) == std::string::npos);
    }
    for (const char* present : {"High Tier (Adreno 840)", "Medium Tier (Adreno 740)", "Low Tier (Adreno 710)",
                                "GPU Tier"}) {
        INFO("present=" << present);
        CHECK(overlay.find(present) != std::string::npos);
    }
    const std::string presets = read_repo_file("host/app/device_presets.cpp");
    CHECK(presets.find("QivPlayer (Default)") == std::string::npos);
    CHECK(presets.find("Default (Native QivPlayer)") == std::string::npos);
}

TEST_CASE("Phase 6I Custom GPU: validation, draft, save and load, and the Pixel XL recipe", "[phase6i][custom_gpu]") {
    using namespace qiv::app;

    qiv::shell::HudSettingsDraft draft{};
    qiv::shell::populate_draft_from_card(draft, qiv::shell::HudInstanceCard{});
    REQUIRE(draft.gpu_preset_id == "adreno_740");
    REQUIRE_FALSE(draft.dirty);

    // An invalid value changes nothing.
    CHECK_FALSE(qiv::shell::apply_custom_gpu_to_draft(draft, "Qualcomm", ""));
    CHECK_FALSE(qiv::shell::apply_custom_gpu_to_draft(draft, "", "Adreno (TM) 530"));
    CHECK_FALSE(qiv::shell::apply_custom_gpu_to_draft(draft, "Qualcomm", "Adreno=530"));
    CHECK_FALSE(qiv::shell::apply_custom_gpu_to_draft(draft, std::string(33u, 'v'), "Adreno (TM) 530"));
    CHECK(draft.gpu_preset_id == "adreno_740");
    CHECK(draft.gpu_renderer == "Adreno (TM) 740");
    CHECK_FALSE(draft.identity_overrides_enabled);
    CHECK_FALSE(draft.dirty);

    REQUIRE(qiv::shell::apply_custom_gpu_to_draft(draft, "Qualcomm", "Adreno (TM) 530"));
    CHECK(draft.gpu_preset_id == "custom");
    CHECK(draft.gpu_vendor == "Qualcomm");
    CHECK(draft.gpu_renderer == "Adreno (TM) 530");
    CHECK(draft.identity_overrides_enabled);
    CHECK(draft.dirty);

    // Choosing Custom again keeps the strings. Choosing a tier replaces them.
    qiv::shell::apply_gpu_preset_to_draft(draft, "custom");
    CHECK(draft.gpu_preset_id == "custom");
    CHECK(draft.gpu_renderer == "Adreno (TM) 530");
    qiv::shell::apply_gpu_preset_to_draft(draft, "adreno_840");
    CHECK(draft.gpu_preset_id == "adreno_840");
    CHECK(draft.gpu_renderer == "Adreno (TM) 840");

    // The Pixel XL recipe (D20) survives save and load and reaches the kernel command line.
    TempDir tmp("qiv_6i_custom_gpu");
    const FakeStage fake = make_fake_stage(tmp.path);
    InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("Pixel XL", fake.userdata, AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    created->model_preset_id = "custom";
    created->device_brand = "google";
    created->device_manufacturer = "Google";
    created->device_model = "Pixel XL";
    created->device_code = "marlin";
    created->gpu_preset_id = "custom";
    created->gpu_vendor = "Qualcomm";
    created->gpu_renderer = "Adreno (TM) 530";
    created->identity_overrides_enabled = true;
    normalize_instance_identity(*created); // a valid Custom identity is not touched
    CHECK(created->device_model == "Pixel XL");
    CHECK(created->gpu_renderer == "Adreno (TM) 530");
    REQUIRE(mgr.save_instance(*created).has_value());
    auto loaded = mgr.load_instance(created->id);
    REQUIRE(loaded.has_value());
    CHECK(loaded->model_preset_id == "custom");
    CHECK(loaded->device_brand == "google");
    CHECK(loaded->device_manufacturer == "Google");
    CHECK(loaded->device_model == "Pixel XL");
    CHECK(loaded->device_code == "marlin");
    CHECK(loaded->gpu_preset_id == "custom");
    CHECK(loaded->gpu_vendor == "Qualcomm");
    CHECK(loaded->gpu_renderer == "Adreno (TM) 530");
    auto plan = build_android_launch_plan(fake.stage, fake.kernel, *loaded, fake.userdata);
    REQUIRE(plan.has_value());
    CHECK(plan->cmdline.find(kPixelXlCmdline) != std::string::npos);

    // The way in exists in the UI source.
    const std::string overlay = read_repo_file("host/shell/imgui_overlay.cpp");
    CHECK(overlay.find("Custom GPU Identity##QivCustomGpuPopup") != std::string::npos);
    CHECK(overlay.find("\"Custom...\"") != std::string::npos);
}

TEST_CASE("S3.6 IdentityPolicy switch, Play flow policy, NOTICE.md, and owner legal sign-off",
          "[app][identity][phase7a5][s36]") {
    using namespace qiv::app;

    // Q2: kIdentityPolicy defaults to PresetsOptIn for initial public releases (NeutralOnly fallback).
    STATIC_REQUIRE(kIdentityPolicy == IdentityPolicy::PresetsOptIn);
    CHECK(presets_allowed_under_policy(IdentityPolicy::PresetsDefault));
    CHECK(presets_allowed_under_policy(IdentityPolicy::PresetsOptIn));
    CHECK_FALSE(presets_allowed_under_policy(IdentityPolicy::NeutralOnly));

    // Runtime override emission rules across all 3 policies.
    CHECK_FALSE(should_emit_identity_overrides(IdentityPolicy::NeutralOnly, false));
    CHECK_FALSE(should_emit_identity_overrides(IdentityPolicy::NeutralOnly, true));
    CHECK_FALSE(should_emit_identity_overrides(IdentityPolicy::PresetsOptIn, false));
    CHECK(should_emit_identity_overrides(IdentityPolicy::PresetsOptIn, true));
    CHECK(should_emit_identity_overrides(IdentityPolicy::PresetsDefault, false));
    CHECK(should_emit_identity_overrides(IdentityPolicy::PresetsDefault, true));

    // NeutralOnly and PresetsOptIn both yield pure QivPlayer neutral effective identity by default.
    const DeviceIdentity neutral_dev = default_device_identity_for_policy(IdentityPolicy::NeutralOnly);
    CHECK(neutral_dev.preset_id == kBaselineModelPresetId);
    CHECK(neutral_dev.brand == "QivPlayer");
    CHECK(neutral_dev.manufacturer == "QivPlayer");
    CHECK(neutral_dev.model == "QivPlayer");
    CHECK(neutral_dev.device_code == "qivplayer");
    CHECK(default_device_identity_for_policy(IdentityPolicy::PresetsOptIn) == neutral_dev);

    const GpuIdentity neutral_gpu = default_gpu_identity_for_policy(IdentityPolicy::NeutralOnly);
    CHECK(neutral_gpu.preset_id == kBaselineGpuPresetId);
    CHECK(neutral_gpu.vendor == "QivPlayer");
    CHECK(neutral_gpu.renderer == "QivPlayer Virtual GPU");
    CHECK(default_gpu_identity_for_policy(IdentityPolicy::PresetsOptIn) == neutral_gpu);

    // D17 remains the default reference preset (Q1 & Q2) without auto-activating OEM overrides.
    const DeviceIdentity ref_dev = default_reference_device_identity();
    CHECK(ref_dev.preset_id == "samsung_s23_ultra");
    CHECK(ref_dev.manufacturer == "samsung");
    CHECK(ref_dev.model == "SM-S918B");

    const GpuIdentity ref_gpu = default_reference_gpu_identity();
    CHECK(ref_gpu.preset_id == "adreno_740");
    CHECK(ref_gpu.vendor == "Qualcomm");
    CHECK(ref_gpu.renderer == "Adreno (TM) 740");

    // New instance under PresetsOptIn keeps D17 reference config with identity_overrides_enabled=false
    // and emits zero OEM overrides on the kernel cmdline until the user explicitly opts in.
    {
        TempDir tmp("qiv_s36_optin");
        const FakeStage fake = make_fake_stage(tmp.path);
        InstanceManager mgr(tmp.path / "instances");
        auto created = mgr.create_instance("OptInCheck", fake.userdata, AndroidProfile::Desktop);
        REQUIRE(created.has_value());
        CHECK(created->model_preset_id == "samsung_s23_ultra");
        CHECK(created->gpu_preset_id == "adreno_740");
        CHECK_FALSE(created->identity_overrides_enabled);

        auto neutral_plan = build_android_launch_plan(fake.stage, fake.kernel, *created, fake.userdata);
        REQUIRE(neutral_plan.has_value());
        for (const char* arg : {"androidboot.qiv_brand=", "androidboot.qiv_manufacturer=",
                                "androidboot.qiv_model=", "androidboot.qiv_device=",
                                "androidboot.qiv_gpu_vendor=", "androidboot.qiv_gpu_renderer="}) {
            CHECK(neutral_plan->cmdline.find(arg) == std::string::npos);
        }

        // Explicit user opt-in persists across save/load and activates Option A overrides.
        created->identity_overrides_enabled = true;
        REQUIRE(mgr.save_instance(*created).has_value());
        auto reloaded = mgr.load_instance(created->id);
        REQUIRE(reloaded.has_value());
        CHECK(reloaded->identity_overrides_enabled);
        auto optin_plan = build_android_launch_plan(fake.stage, fake.kernel, *reloaded, fake.userdata);
        REQUIRE(optin_plan.has_value());
        CHECK(optin_plan->cmdline.find(kDefaultIdentityCmdline) != std::string::npos);

        // Q3 runtime launch-plan enforcement for GMS overlay attachment.
        const auto dummy_gms = tmp.path / "gms_overlay.ext4.img";
        {
            std::ofstream ofs(dummy_gms, std::ios::binary | std::ios::trunc);
            ofs << "gms";
        }
        auto gms_plan = build_android_launch_plan(fake.stage, fake.kernel, *reloaded, fake.userdata, dummy_gms);
        if constexpr (kExperimentalPlayFlowEnabled) {
            REQUIRE(gms_plan.has_value());
            CHECK(gms_plan->gms_overlay_img == dummy_gms);
        } else {
            CHECK_FALSE(gms_plan.has_value());
        }
    }

    // Q3: Play Store policy refuses downloads/installs when disabled (public production builds) even
    // with disclaimer_accepted=true, and requires consent when DeveloperOptIn is active.
    CHECK_FALSE(validate_play_flow_policy(PlayFlowPolicy::Disabled, false).has_value());
    CHECK_FALSE(validate_play_flow_policy(PlayFlowPolicy::Disabled, true).has_value());
    CHECK_FALSE(validate_play_flow_policy(PlayFlowPolicy::DeveloperOptIn, false).has_value());
    CHECK(validate_play_flow_policy(PlayFlowPolicy::DeveloperOptIn, true).has_value());
#if defined(QIV_IS_PUBLIC_RELEASE_BUILD) && QIV_IS_PUBLIC_RELEASE_BUILD
    STATIC_REQUIRE_FALSE(kExperimentalPlayFlowEnabled);
    STATIC_REQUIRE(kPlayFlowPolicy == PlayFlowPolicy::Disabled);
#else
    STATIC_REQUIRE(kExperimentalPlayFlowEnabled);
    STATIC_REQUIRE(kPlayFlowPolicy == PlayFlowPolicy::DeveloperOptIn);
#endif
    GmsOverlayInstaller installer;
    GmsInstallRequest unconsented{};
    CHECK_FALSE(unconsented.disclaimer_accepted);
    CHECK_FALSE(installer.start_sdk_install(unconsented).has_value());
    CHECK_FALSE(installer.start_local_source_install(unconsented).has_value());

    // Q1/Q4: Trademark attribution in NOTICE.md, signed legal record, and verbatim UI notices.
    const std::string notice = read_repo_file("NOTICE.md");
    REQUIRE(notice.find("Samsung") != std::string::npos);
    REQUIRE(notice.find("Qualcomm") != std::string::npos);
    REQUIRE(notice.find("Adreno") != std::string::npos);
    REQUIRE(notice.find("not affiliated with or endorsed") != std::string::npos);

    const std::string legal = read_repo_file("docs/legal/identity-and-play-flow.md");
    REQUIRE(legal.find("Q1. Use of OEM manufacturer") != std::string::npos);
    REQUIRE(legal.find("Q2. What `ro.build.fingerprint`") != std::string::npos);
    REQUIRE(legal.find("Q3. Terms governing the opt-in Play Store flow") != std::string::npos);
    REQUIRE(legal.find("Q4. Exact user-facing notice") != std::string::npos);
    REQUIRE(legal.find("TBD") == std::string::npos);
    REQUIRE(legal.find("PresetsOptIn") != std::string::npos);

    const std::string overlay = read_repo_file("host/shell/imgui_overlay.cpp");
    REQUIRE(overlay.find("Google Play Integration") != std::string::npos);
    REQUIRE(overlay.find("QivPlayer is an independent Android emulator and is not Google Play Protect certified.") != std::string::npos);
    REQUIRE(overlay.find("I have reviewed the applicable Google terms and confirm that my intended use is authorized.") != std::string::npos);
    REQUIRE(overlay.find("Device and GPU presets are simulated compatibility profiles referencing existing hardware.") != std::string::npos);
}

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/android_profile.hpp"
#include "app/image_manifest.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>

namespace {

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const char* prefix) {
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_file(const std::filesystem::path& p, std::string_view body) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    REQUIRE(f.is_open());
    f.write(body.data(), static_cast<std::streamsize>(body.size()));
    REQUIRE(f.good());
}

void write_stub_stage_files(const std::filesystem::path& stage_dir, const std::filesystem::path& kernel) {
    write_file(kernel, "stub-kernel");
    write_file(stage_dir / "android-ramdisk.cpio.gz", "stub-ramdisk");
    write_file(stage_dir / "system.erofs.img", "stub-system");
    write_file(stage_dir / "vendor.erofs.img", "stub-vendor");
    write_file(stage_dir / "userdata.ext4.img", "stub-userdata");
}

std::string build_manifest_json(
    const qiv::app::ImageAbi& abi,
    std::string_view commit,
    std::string_view flavour = "dev") {
    return std::format(
        "{{\n"
        "  \"schema\": 1,\n"
        "  \"repo_commit\": \"{}\",\n"
        "  \"repo_dirty\": false,\n"
        "  \"flavour\": \"{}\",\n"
        "  \"lunch_target\": \"qivplayer_x86_64-bp4a-userdebug\",\n"
        "  \"aosp_manifest_sha256\": \"{}\",\n"
        "  \"kernel\": {{\n"
        "    \"version\": \"6.1.193\",\n"
        "    \"flavour\": \"{}\",\n"
        "    \"tarball_sha256\": \"{}\",\n"
        "    \"config_sha256\": \"{}\"\n"
        "  }},\n"
        "  \"signing\": {{\n"
        "    \"kind\": \"aosp-test-keys\",\n"
        "    \"cert_sha256\": [\"{}\"],\n"
        "    \"verified_boot\": \"off\"\n"
        "  }},\n"
        "  \"abi\": {{\n"
        "    \"asg\": {},\n"
        "    \"vk_wire\": {},\n"
        "    \"vk_opcode_hash\": \"0x{:016x}\",\n"
        "    \"gralloc_handle_ints\": {},\n"
        "    \"render_control_sha256\": \"{}\"\n"
        "  }},\n"
        "  \"images\": {{\n"
        "    \"system.erofs.img\": \"{}\"\n"
        "  }},\n"
        "  \"built_at_utc\": \"2026-12-16T00:00:00Z\"\n"
        "}}\n",
        commit,
        flavour,
        std::string(64u, 'a'),
        flavour,
        std::string(64u, 'b'),
        std::string(64u, 'c'),
        std::string(64u, 'd'),
        abi.asg,
        abi.vk_wire,
        abi.vk_opcode_hash,
        abi.gralloc_handle_ints,
        abi.render_control_sha256,
        std::string(64u, 'e'));
}

} // namespace

TEST_CASE("ImageManifest parser validates matching ABI, rejects each single mismatch, and enforces host preflight", "[app][manifest]") {
    using namespace qiv::app;

    const ImageAbi host = host_image_abi();
    REQUIRE(host.asg == 2u);
    REQUIRE(host.vk_wire == 4u);
    REQUIRE(host.vk_opcode_hash != 0ULL);
    REQUIRE(host.gralloc_handle_ints == 12u);
    REQUIRE(host.render_control_sha256.size() == 64u);

    constexpr std::string_view kCommit = "43e3f16100000000000000000000000000000000";

    // 1. Matching manifest parses cleanly and reports no ABI mismatch.
    const std::string good_json = build_manifest_json(host, kCommit, "dev");
    auto parsed = parse_image_manifest(good_json);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->schema == 1u);
    REQUIRE(parsed->repo_commit == kCommit);
    REQUIRE(parsed->flavour == "dev");
    REQUIRE(abi_mismatch(parsed->abi, host, parsed->repo_commit).empty());

    // 2. Each of the 5 single-field ABI mismatches produces a clear message naming
    //    the interface, both values, and the image commit.
    {
        ImageAbi bad = host;
        bad.asg = 1u;
        const std::string msg = abi_mismatch(bad, host, kCommit);
        REQUIRE_FALSE(msg.empty());
        REQUIRE(msg.find("graphics control ring version") != std::string::npos);
        REQUIRE(msg.find(kCommit) != std::string::npos);
        REQUIRE(msg.find("1") != std::string::npos);
        REQUIRE(msg.find("2") != std::string::npos);
    }
    {
        ImageAbi bad = host;
        bad.vk_wire = 3u;
        const std::string msg = abi_mismatch(bad, host, kCommit);
        REQUIRE_FALSE(msg.empty());
        REQUIRE(msg.find("Vulkan wire version") != std::string::npos);
        REQUIRE(msg.find(kCommit) != std::string::npos);
        REQUIRE(msg.find("3") != std::string::npos);
        REQUIRE(msg.find("4") != std::string::npos);
    }
    {
        ImageAbi bad = host;
        bad.vk_opcode_hash = host.vk_opcode_hash ^ 0x1ULL;
        const std::string msg = abi_mismatch(bad, host, kCommit);
        REQUIRE_FALSE(msg.empty());
        REQUIRE(msg.find("Vulkan opcode table") != std::string::npos);
        REQUIRE(msg.find(kCommit) != std::string::npos);
        REQUIRE(msg.find(std::format("0x{:016x}", bad.vk_opcode_hash)) != std::string::npos);
        REQUIRE(msg.find(std::format("0x{:016x}", host.vk_opcode_hash)) != std::string::npos);
    }
    {
        ImageAbi bad = host;
        bad.gralloc_handle_ints = 8u;
        const std::string msg = abi_mismatch(bad, host, kCommit);
        REQUIRE_FALSE(msg.empty());
        REQUIRE(msg.find("buffer handle size") != std::string::npos);
        REQUIRE(msg.find(kCommit) != std::string::npos);
        REQUIRE(msg.find("8") != std::string::npos);
        REQUIRE(msg.find("12") != std::string::npos);
    }
    {
        ImageAbi bad = host;
        bad.render_control_sha256 = std::string(64u, 'f');
        const std::string msg = abi_mismatch(bad, host, kCommit);
        REQUIRE_FALSE(msg.empty());
        REQUIRE(msg.find("renderControl opcode table") != std::string::npos);
        REQUIRE(msg.find(kCommit) != std::string::npos);
        REQUIRE(msg.find(bad.render_control_sha256) != std::string::npos);
        REQUIRE(msg.find(host.render_control_sha256) != std::string::npos);
    }

    // 3. Malformed / incomplete manifests are rejected.
    REQUIRE_FALSE(parse_image_manifest("").has_value());
    REQUIRE_FALSE(parse_image_manifest("{not json").has_value());
    REQUIRE_FALSE(parse_image_manifest("{\"schema\": 2}").has_value());
    REQUIRE_FALSE(parse_image_manifest("{\"schema\": 1, \"repo_commit\": \"abc\", \"flavour\": \"unknown\", \"abi\": {}}").has_value());

    // 4. Host preflight inside build_android_launch_plan:
    //    - Missing IMAGE_MANIFEST.json is refused before launching the VM.
    //    - Mismatched ABI manifest is refused with the interface + commit diagnostic.
    //    - Matching manifest passes and read_stage_image_flavour returns the exact flavour.
    ScopedTempDir tmp("qiv_s54_manifest");
    const auto stage_dir = tmp.path / "stage";
    const auto kernel = tmp.path / "bzImage";
    write_stub_stage_files(stage_dir, kernel);

    REQUIRE_FALSE(read_stage_image_flavour(stage_dir).has_value());
    const auto missing_plan = build_android_launch_plan(stage_dir, kernel, AndroidProfile::Low, 5555u);
    REQUIRE_FALSE(missing_plan.has_value());
    REQUIRE(missing_plan.error().find("IMAGE_MANIFEST.json") != std::string::npos);

    ImageAbi mismatch_abi = host;
    mismatch_abi.asg = 1u;
    write_file(stage_dir / kImageManifestFileName, build_manifest_json(mismatch_abi, kCommit, "shipping"));
    REQUIRE(read_stage_image_flavour(stage_dir) == std::optional<std::string>("shipping"));
    const auto mismatch_plan = build_android_launch_plan(stage_dir, kernel, AndroidProfile::Low, 5555u);
    REQUIRE_FALSE(mismatch_plan.has_value());
    REQUIRE(mismatch_plan.error().find("graphics control ring version") != std::string::npos);
    REQUIRE(mismatch_plan.error().find(kCommit) != std::string::npos);

    write_file(stage_dir / kImageManifestFileName, good_json);
    REQUIRE(read_stage_image_flavour(stage_dir) == std::optional<std::string>("dev"));
    const auto good_plan = build_android_launch_plan(stage_dir, kernel, AndroidProfile::Low, 5555u);
    REQUIRE(good_plan.has_value());
}

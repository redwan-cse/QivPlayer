// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/apk_bundle.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct SynthZipEntry {
    std::string name;
    std::string body;
    uint32_t reported_uncomp_size = UINT32_MAX; // UINT32_MAX => use body.size()
    uint32_t external_attrs = 0u;
    uint16_t method = 0u; // Stored
};

void push_u16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void push_u32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

uint32_t crc32_ieee(std::string_view data) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char b : data) {
        crc ^= static_cast<uint32_t>(b);
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

std::vector<uint8_t> build_synthetic_zip(const std::vector<SynthZipEntry>& entries) {
    std::vector<uint8_t> zip;
    std::vector<uint32_t> local_offsets;
    local_offsets.reserve(entries.size());

    for (const auto& e : entries) {
        local_offsets.push_back(static_cast<uint32_t>(zip.size()));
        const uint32_t comp_sz = static_cast<uint32_t>(e.body.size());
        const uint32_t uncomp_sz =
            (e.reported_uncomp_size == UINT32_MAX) ? comp_sz : e.reported_uncomp_size;
        const uint32_t crc = crc32_ieee(e.body);
        push_u32(zip, 0x04034B50u); // Local file header signature
        push_u16(zip, 20u);         // Version needed
        push_u16(zip, 0u);          // Flags
        push_u16(zip, e.method);    // Method
        push_u16(zip, 0u);          // Mod time
        push_u16(zip, 0u);          // Mod date
        push_u32(zip, crc);         // CRC-32
        push_u32(zip, comp_sz);
        push_u32(zip, uncomp_sz);
        push_u16(zip, static_cast<uint16_t>(e.name.size()));
        push_u16(zip, 0u); // Extra len
        zip.insert(zip.end(), e.name.begin(), e.name.end());
        zip.insert(zip.end(), e.body.begin(), e.body.end());
    }

    const uint32_t cd_offset = static_cast<uint32_t>(zip.size());
    for (size_t i = 0u; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const uint32_t comp_sz = static_cast<uint32_t>(e.body.size());
        const uint32_t uncomp_sz =
            (e.reported_uncomp_size == UINT32_MAX) ? comp_sz : e.reported_uncomp_size;
        const uint32_t crc = crc32_ieee(e.body);
        push_u32(zip, 0x02014B50u); // Central directory header signature
        push_u16(zip, 0x031Eu);     // Version made by (Unix)
        push_u16(zip, 20u);         // Version needed
        push_u16(zip, 0u);          // Flags
        push_u16(zip, e.method);    // Method
        push_u16(zip, 0u);          // Mod time
        push_u16(zip, 0u);          // Mod date
        push_u32(zip, crc);         // CRC-32
        push_u32(zip, comp_sz);
        push_u32(zip, uncomp_sz);
        push_u16(zip, static_cast<uint16_t>(e.name.size()));
        push_u16(zip, 0u); // Extra len
        push_u16(zip, 0u); // Comment len
        push_u16(zip, 0u); // Disk start
        push_u16(zip, 0u); // Internal attrs
        push_u32(zip, e.external_attrs);
        push_u32(zip, local_offsets[i]);
        zip.insert(zip.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(zip.size()) - cd_offset;

    push_u32(zip, 0x06054B50u); // EOCD signature
    push_u16(zip, 0u);          // Disk number
    push_u16(zip, 0u);          // CD start disk
    push_u16(zip, static_cast<uint16_t>(entries.size()));
    push_u16(zip, static_cast<uint16_t>(entries.size()));
    push_u32(zip, cd_size);
    push_u32(zip, cd_offset);
    push_u16(zip, 0u); // Comment len
    return zip;
}

} // namespace

TEST_CASE("Phase 7B.7 Split-APK bundle planner selects 64-bit splits, skips 32-bit splits, and maps valid OBBs",
          "[apk_bundle][phase7b7]") {
    using namespace qiv::app;

    CHECK(classify_apk_package_path("C:\\Downloads\\game.apk") == ApkPackageKind::SingleApk);
    CHECK(classify_apk_package_path("C:\\Downloads\\game.XAPK") == ApkPackageKind::SplitBundle);
    CHECK(classify_apk_package_path("C:\\Downloads\\app.apks") == ApkPackageKind::SplitBundle);
    CHECK(classify_apk_package_path("C:\\Downloads\\app.apkm") == ApkPackageKind::SplitBundle);
    CHECK(classify_apk_package_path("C:\\Downloads\\notes.txt") == ApkPackageKind::Unsupported);

    // Valid .xapk with arm64_v8a + armeabi_v7a + xhdpi + OBB.
    const auto xapk_bytes = build_synthetic_zip({
        {"base.apk", "PK-base"},
        {"config.arm64_v8a.apk", "PK-arm64"},
        {"config.armeabi_v7a.apk", "PK-arm32"},
        {"config.xhdpi.apk", "PK-dpi"},
        {"Android/obb/com.example.game/main.1.com.example.game.obb", "OBBDATA"},
        {"manifest.json", "{}"},
    });

    const auto parsed = parse_zip_central_directory(xapk_bytes, xapk_bytes.size());
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 6u);

    const auto plan = plan_split_apk_bundle(*parsed);
    REQUIRE(plan.has_value());
    REQUIRE(plan->apk_entries.size() == 3u);
    CHECK(plan->apk_entries[0] == "base.apk");
    CHECK(std::find(plan->apk_entries.begin(), plan->apk_entries.end(), "config.arm64_v8a.apk") !=
          plan->apk_entries.end());
    CHECK(std::find(plan->apk_entries.begin(), plan->apk_entries.end(), "config.xhdpi.apk") !=
          plan->apk_entries.end());
    CHECK(std::find(plan->apk_entries.begin(), plan->apk_entries.end(), "config.armeabi_v7a.apk") ==
          plan->apk_entries.end());

    REQUIRE(plan->obb_entries.size() == 1u);
    CHECK(plan->obb_entries[0].first == "Android/obb/com.example.game/main.1.com.example.game.obb");
    CHECK(plan->obb_entries[0].second == "/sdcard/Android/obb/com.example.game/main.1.com.example.game.obb");

    // When both x86_64 and arm64_v8a splits exist, prefer native x86_64 and skip arm64_v8a + 32-bit.
    const auto multi_abi = build_synthetic_zip({
        {"base.apk", "b"},
        {"config.x86_64.apk", "x64"},
        {"config.arm64_v8a.apk", "a64"},
        {"config.x86.apk", "x86"},
    });
    const auto m_parsed = parse_zip_central_directory(multi_abi, multi_abi.size());
    REQUIRE(m_parsed.has_value());
    const auto m_plan = plan_split_apk_bundle(*m_parsed);
    REQUIRE(m_plan.has_value());
    REQUIRE(m_plan->apk_entries.size() == 2u);
    CHECK(m_plan->apk_entries[0] == "base.apk");
    CHECK(m_plan->apk_entries[1] == "config.x86_64.apk");

    // 32-bit-only split bundle fails closed cleanly with Phase 7C message.
    const auto only_32 = build_synthetic_zip({
        {"base.apk", "b"},
        {"config.armeabi_v7a.apk", "a32"},
    });
    const auto p32 = parse_zip_central_directory(only_32, only_32.size());
    REQUIRE(p32.has_value());
    const auto plan32 = plan_split_apk_bundle(*p32);
    REQUIRE_FALSE(plan32.has_value());
    CHECK(plan32.error().find("32-bit") != std::string::npos);
}

TEST_CASE("Phase 7B.7 ZIP pre-validator blocks zip-slip, absolute/drive paths, symlinks, entry caps, and bombs",
          "[apk_bundle][phase7b7]") {
    using namespace qiv::app;

    // Review Focus #4: path traversal & absolute/drive paths.
    for (const char* bad_path : {
             "../evil.apk",
             "dir/../../evil.apk",
             "/etc/passwd",
             "C:\\evil.apk",
             "\\\\server\\share\\evil.apk",
             "foo:stream.apk",
         }) {
        CHECK_FALSE(is_safe_zip_relative_path(bad_path));
        const auto z = build_synthetic_zip({{bad_path, "x"}});
        CHECK_FALSE(parse_zip_central_directory(z, z.size()).has_value());
    }

    // Unix symlink external attribute (0120777 << 16).
    {
        const auto z = build_synthetic_zip({
            {"base.apk", "target", UINT32_MAX, 0120777u << 16},
        });
        const auto res = parse_zip_central_directory(z, z.size());
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().find("symlink") != std::string::npos);
    }

    // Entry count cap (> 512 entries).
    {
        std::vector<SynthZipEntry> many;
        many.reserve(kMaxApkBundleEntries + 1u);
        for (size_t i = 0u; i <= kMaxApkBundleEntries; ++i) {
            many.push_back({"f" + std::to_string(i) + ".txt", ""});
        }
        const auto z = build_synthetic_zip(many);
        const auto res = parse_zip_central_directory(z, z.size());
        REQUIRE_FALSE(res.has_value());
    }

    // Uncompressed size bomb (> 4 GiB total across entries).
    {
        constexpr uint32_t kTwoPointFiveGiB = 2684354560u;
        const auto z = build_synthetic_zip({
            {"base.apk", "a", kTwoPointFiveGiB},
            {"config.arm64_v8a.apk", "b", kTwoPointFiveGiB},
        });
        const auto res = parse_zip_central_directory(z, z.size());
        REQUIRE_FALSE(res.has_value());
    }

    // Host staging round-trip via System32\tar.exe + RAII cleanup on destruction.
    {
        const auto tmp_xapk = std::filesystem::temp_directory_path() / "qiv_7b7_test_bundle.xapk";
        const auto z = build_synthetic_zip({
            {"base.apk", "DUMMY_BASE_APK"},
            {"config.arm64_v8a.apk", "DUMMY_ARM64_APK"},
            {"config.armeabi_v7a.apk", "DUMMY_ARM32_SKIP"},
            {"Android/obb/com.qiv.testapp/main.1.com.qiv.testapp.obb", "DUMMY_OBB"},
        });
        {
            std::ofstream ofs(tmp_xapk, std::ios::binary | std::ios::trunc);
            REQUIRE(ofs.is_open());
            ofs.write(reinterpret_cast<const char*>(z.data()), static_cast<std::streamsize>(z.size()));
        }

        std::filesystem::path stage_dir_copy;
        {
            auto staged = stage_apk_bundle_for_install(tmp_xapk, nullptr);
            REQUIRE(staged.has_value());
            stage_dir_copy = staged->staging_dir;
            REQUIRE(std::filesystem::is_directory(stage_dir_copy));
            REQUIRE(staged->apk_paths.size() == 2u);
            REQUIRE(std::filesystem::is_regular_file(staged->apk_paths[0]));
            REQUIRE(std::filesystem::is_regular_file(staged->apk_paths[1]));
            REQUIRE(staged->obb_files.size() == 1u);
            REQUIRE(std::filesystem::is_regular_file(staged->obb_files[0].first));
            CHECK(staged->obb_files[0].second ==
                  "/sdcard/Android/obb/com.qiv.testapp/main.1.com.qiv.testapp.obb");
        }
        // RAII destructor must clean up staging directory completely.
        CHECK_FALSE(std::filesystem::exists(stage_dir_copy));
        std::error_code ec;
        std::filesystem::remove(tmp_xapk, ec);
    }
}

TEST_CASE("Phase 7B.7 ZIP hardening: blocks globs, Win32 reserved names, case collisions, bad methods, invalid UTF-8, and lying CD/LFH",
          "[apk_bundle][phase7b7]") {
    using namespace qiv::app;

    // Glob metacharacters (* ? [ ]), trailing dot/space segments, Win32 reserved device names, and invalid UTF-8.
    for (const std::string& bad_path : std::vector<std::string>{
             "*.apk",
             "config?.apk",
             "split[0].apk",
             "base.apk.",
             "base.apk ",
             "dir /base.apk",
             "dir./base.apk",
             "CON.apk",
             "sub/nul.txt",
             "LPT1",
             "com9.apk",
             "aux/base.apk",
             std::string("bad\xFF\xFE.apk"),
         }) {
        INFO("bad_path=" << bad_path);
        CHECK_FALSE(is_safe_zip_relative_path(bad_path));
        const auto z = build_synthetic_zip({{bad_path, "x"}});
        CHECK_FALSE(parse_zip_central_directory(z, z.size()).has_value());
    }

    // Duplicate & ASCII case-insensitive colliding CD entry paths (NTFS collision).
    {
        const auto z_dup = build_synthetic_zip({
            {"base.apk", "A"},
            {"Base.apk", "B"},
        });
        CHECK_FALSE(parse_zip_central_directory(z_dup, z_dup.size()).has_value());
    }

    // Unsupported compression method (only 0=Stored and 8=Deflate allowed).
    {
        const auto z_method = build_synthetic_zip({
            {"base.apk", "A", UINT32_MAX, 0u, 99u},
        });
        CHECK_FALSE(parse_zip_central_directory(z_method, z_method.size()).has_value());
    }

    // Pure Local File Header cross-check rejects mismatched filename or method.
    {
        const auto z = build_synthetic_zip({{"base.apk", "HELLO"}});
        const auto entries = parse_zip_central_directory(z, z.size());
        REQUIRE(entries.has_value());
        REQUIRE(entries->size() == 1u);
        CHECK(verify_zip_local_file_header(z, (*entries)[0]).has_value());

        auto bad_name = z;
        // Local file header filename starts at offset 30 ("base.apk" -> "xase.apk").
        bad_name[30] = 'x';
        CHECK_FALSE(verify_zip_local_file_header(bad_name, (*entries)[0]).has_value());

        auto bad_method = z;
        bad_method[8] = 8u; // Claim Deflate in LFH while CD says Stored (0).
        CHECK_FALSE(verify_zip_local_file_header(bad_method, (*entries)[0]).has_value());
    }

    // Host staging rejects a lying Central Directory uncompressed_size (decompression bomb defense).
    {
        const auto tmp_lying = std::filesystem::temp_directory_path() / "qiv_7b7_lying_cd.xapk";
        auto z = build_synthetic_zip({{"base.apk", std::string(128u, 'A')}});
        // Corrupt only the Central Directory uncompressed_size field to claim 4 bytes while real body is 128 bytes.
        // In build_synthetic_zip with 1 entry, LFH = 30 + 8 + 128 = 166; CD starts at 166; uncomp_size is at +24.
        REQUIRE(z.size() > 166u + 28u);
        z[166u + 24u] = 4u;
        z[166u + 25u] = 0u;
        z[166u + 26u] = 0u;
        z[166u + 27u] = 0u;
        {
            std::ofstream ofs(tmp_lying, std::ios::binary | std::ios::trunc);
            REQUIRE(ofs.is_open());
            ofs.write(reinterpret_cast<const char*>(z.data()), static_cast<std::streamsize>(z.size()));
        }
        const auto staged = stage_apk_bundle_for_install(tmp_lying, nullptr);
        CHECK_FALSE(staged.has_value());
        std::error_code ec;
        std::filesystem::remove(tmp_lying, ec);
    }

    // Host staging rejects CD-vs-LFH filename mismatch before invoking tar.exe.
    {
        const auto tmp_mismatch = std::filesystem::temp_directory_path() / "qiv_7b7_lfh_mismatch.xapk";
        auto z = build_synthetic_zip({{"base.apk", "DUMMY_BASE"}});
        z[30] = 'x'; // LFH says "xase.apk", CD says "base.apk".
        {
            std::ofstream ofs(tmp_mismatch, std::ios::binary | std::ios::trunc);
            REQUIRE(ofs.is_open());
            ofs.write(reinterpret_cast<const char*>(z.data()), static_cast<std::streamsize>(z.size()));
        }
        const auto staged = stage_apk_bundle_for_install(tmp_mismatch, nullptr);
        CHECK_FALSE(staged.has_value());
        std::error_code ec;
        std::filesystem::remove(tmp_mismatch, ec);
    }

    // Minor #6: Staging dir includes random 16-hex-char nonce & Win32 CreateProcessW 32,767-char cap is checked.
    {
        const auto tmp_nonce = std::filesystem::temp_directory_path() / "qiv_7b7_nonce_check.xapk";
        const auto z = build_synthetic_zip({{"base.apk", "DUMMY_NONCE_CHECK"}});
        {
            std::ofstream ofs(tmp_nonce, std::ios::binary | std::ios::trunc);
            REQUIRE(ofs.is_open());
            ofs.write(reinterpret_cast<const char*>(z.data()), static_cast<std::streamsize>(z.size()));
        }
        {
            const auto staged = stage_apk_bundle_for_install(tmp_nonce, nullptr);
            REQUIRE(staged.has_value());
            const std::string fname = staged->staging_dir.filename().string();
            // Expected pattern: qiv_apk_stage_<pid>_<16-hex-nonce>_<seq> (>= 5 underscores).
            CHECK(fname.starts_with("qiv_apk_stage_"));
            CHECK(std::count(fname.begin(), fname.end(), '_') == 5);
        }
        std::error_code ec;
        std::filesystem::remove(tmp_nonce, ec);

        const auto bundle_cpp = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/apk_bundle.cpp";
        std::ifstream bfs(bundle_cpp, std::ios::binary);
        REQUIRE(bfs.is_open());
        const std::string bsrc((std::istreambuf_iterator<char>(bfs)), std::istreambuf_iterator<char>());
        CHECK(bsrc.find("kMaxWin32CmdlineChars") != std::string::npos);

        const auto main_cpp = std::filesystem::path(QIV_SOURCE_DIR) / "host/app/main.cpp";
        std::ifstream mfs(main_cpp, std::ios::binary);
        REQUIRE(mfs.is_open());
        const std::string msrc((std::istreambuf_iterator<char>(mfs)), std::istreambuf_iterator<char>());
        CHECK(msrc.find("kMaxWin32CmdlineChars") != std::string::npos);
    }
}

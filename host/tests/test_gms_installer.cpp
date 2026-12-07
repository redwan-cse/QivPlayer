// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/gms_installer.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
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

} // namespace

TEST_CASE("GmsOverlayInstaller parses official Google Android 16 Play Store SDK XML manifest cleanly", "[gms]") {
    constexpr const char* kSampleManifest = R"xml(
<?xml version="1.0" encoding="UTF-8"?>
<sys-img:sdk-sys-img xmlns:sys-img="http://schemas.android.com/sdk/android/repo/sys-img2/03">
  <remotePackage path="system-images;android-35;google_apis_playstore;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>35</api-level>
      <abi>x86_64</abi>
    </type-details>
    <archives>
      <archive>
        <complete>
          <size>999999</size>
          <checksum type="sha1">1111111111111111111111111111111111111111</checksum>
          <url>x86_64-35_r01.zip</url>
        </complete>
      </archive>
    </archives>
  </remotePackage>
  <remotePackage path="system-images;android-36;google_apis_playstore;arm64-v8a">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <abi>arm64-v8a</abi>
    </type-details>
    <archives>
      <archive>
        <complete>
          <size>888888</size>
          <checksum type="sha1">2222222222222222222222222222222222222222</checksum>
          <url>arm64-v8a-36_r02.zip</url>
        </complete>
      </archive>
    </archives>
  </remotePackage>
  <remotePackage path="system-images;android-36;google_apis_playstore;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <abi>x86_64</abi>
    </type-details>
    <archives>
      <archive>
        <complete>
          <size>1234567890</size>
          <checksum type="sha1">a94a8fe5ccb19ba61c4c0873d391e987982fbbd3</checksum>
          <url>x86_64-36_r05.zip</url>
        </complete>
      </archive>
    </archives>
  </remotePackage>
</sys-img:sdk-sys-img>
)xml";

    auto desc = qiv::app::parse_sdk_playstore_manifest(kSampleManifest, "36", "x86_64");
    REQUIRE(desc.has_value());
    REQUIRE(desc->api_level == "36");
    REQUIRE(desc->abi == "x86_64");
    REQUIRE(desc->size_bytes == 1234567890ULL);
    REQUIRE(desc->sha1_hex == "a94a8fe5ccb19ba61c4c0873d391e987982fbbd3");
    REQUIRE(desc->url == "https://dl.google.com/android/repository/sys-img/google_apis_playstore/x86_64-36_r05.zip");

    // Missing API level returns clean error.
    REQUIRE_FALSE(qiv::app::parse_sdk_playstore_manifest(kSampleManifest, "99", "x86_64").has_value());
}

TEST_CASE("GmsOverlayInstaller filters variants, ranks stable revisions, validates redirects, and checks packer files upfront", "[gms]") {
    constexpr const char* kMultiVariantManifest = R"xml(
<?xml version="1.0" encoding="UTF-8"?>
<sys-img:sdk-sys-img xmlns:sys-img="http://schemas.android.com/sdk/android/repo/sys-img2/03">
  <remotePackage path="system-images;android-36;google_apis_playstore_ps16k;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <tag><id>google_apis_playstore_ps16k</id></tag>
      <abi>x86_64</abi>
    </type-details>
    <revision><major>99</major></revision>
    <channelRef ref="channel-0"/>
    <archives><archive><complete>
      <size>100</size>
      <checksum type="sha1">1111111111111111111111111111111111111111</checksum>
      <url>x86_64-36_ps16k.zip</url>
    </complete></archive></archives>
  </remotePackage>
  <remotePackage path="system-images;android-36;google_apis_playstore;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <tag><id>google_apis_playstore</id></tag>
      <abi>x86_64</abi>
    </type-details>
    <revision><major>12</major></revision>
    <channelRef ref="channel-1"/>
    <archives><archive><complete>
      <size>200</size>
      <checksum type="sha1">2222222222222222222222222222222222222222</checksum>
      <url>x86_64-36_r12_beta.zip</url>
    </complete></archive></archives>
  </remotePackage>
  <remotePackage path="system-images;android-36;google_apis_playstore;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <tag><id>google_apis_playstore</id></tag>
      <abi>x86_64</abi>
    </type-details>
    <revision><major>5</major></revision>
    <channelRef ref="channel-0"/>
    <archives><archive><complete>
      <size>300</size>
      <checksum type="sha256">3333333333333333333333333333333333333333</checksum>
      <url>x86_64-36_r05_wronghash.zip</url>
    </complete></archive></archives>
  </remotePackage>
  <remotePackage path="system-images;android-36;google_apis_playstore;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <tag><id>google_apis_playstore</id></tag>
      <abi>x86_64</abi>
    </type-details>
    <revision><major>4</major></revision>
    <channelRef ref="channel-0"/>
    <archives><archive><complete>
      <size>400</size>
      <checksum type="sha1">4444444444444444444444444444444444444444</checksum>
      <url />
      <url>x86_64-36_r04.zip</url>
    </complete></archive></archives>
  </remotePackage>
  <remotePackage path="system-images;android-36;google_apis_playstore;x86_64">
    <type-details xsi:type="sys-img:sysImgDetailsType">
      <api-level>36</api-level>
      <tag><id>google_apis_playstore</id></tag>
      <abi>x86_64</abi>
    </type-details>
    <revision><major>8</major></revision>
    <channelRef ref="channel-0"/>
    <archives><archive><complete>
      <size>800</size>
      <checksum type="sha1">8888888888888888888888888888888888888888</checksum>
      <url>x86_64-36_r08.zip</url>
    </complete></archive></archives>
  </remotePackage>
</sys-img:sdk-sys-img>
)xml";

    auto best = qiv::app::parse_sdk_playstore_manifest(kMultiVariantManifest, "36", "x86_64");
    REQUIRE(best.has_value());
    REQUIRE(best->url == "https://dl.google.com/android/repository/sys-img/google_apis_playstore/x86_64-36_r08.zip");
    REQUIRE(best->sha1_hex == "8888888888888888888888888888888888888888");
    REQUIRE(best->size_bytes == 800ULL);

    // Self-closing <url /> is skipped cleanly without poisoning subsequent <url> extraction.
    constexpr const char* kSelfClosingUrlXml = R"xml(
<remotePackage path="system-images;android-36;google_apis_playstore;x86_64">
  <type-details><api-level>36</api-level><abi>x86_64</abi></type-details>
  <archives><archive><complete>
    <size>400</size>
    <checksum type="sha1">4444444444444444444444444444444444444444</checksum>
    <url />
    <url>x86_64-36_r04.zip</url>
  </complete></archive></archives>
</remotePackage>
)xml";
    auto sc = qiv::app::parse_sdk_playstore_manifest(kSelfClosingUrlXml, "36", "x86_64");
    REQUIRE(sc.has_value());
    REQUIRE(sc->url == "https://dl.google.com/android/repository/sys-img/google_apis_playstore/x86_64-36_r04.zip");

    // Redirect validation: only trusted https://dl.google.com/android/repository/... hops allowed.
    const std::string_view src = qiv::app::kGooglePlayStoreManifestUrl;
    REQUIRE(qiv::app::resolve_trusted_redirect_url(
                src, "https://dl.google.com/android/repository/sys-img/google_apis_playstore/r08.zip")
                .has_value());
    auto rel = qiv::app::resolve_trusted_redirect_url(
        src, "/android/repository/sys-img/google_apis_playstore/r08.zip");
    REQUIRE(rel.has_value());
    REQUIRE(*rel == "https://dl.google.com/android/repository/sys-img/google_apis_playstore/r08.zip");
    REQUIRE_FALSE(qiv::app::resolve_trusted_redirect_url(src, "https://evil.example.com/pkg.zip").has_value());
    REQUIRE_FALSE(qiv::app::resolve_trusted_redirect_url(src, "https://127.0.0.1/pkg.zip").has_value());
    REQUIRE_FALSE(qiv::app::resolve_trusted_redirect_url(src, "http://dl.google.com/android/repository/pkg.zip").has_value());
    REQUIRE_FALSE(qiv::app::resolve_trusted_redirect_url(src, "//evil.example.com/android/repository/pkg.zip").has_value());
    REQUIRE_FALSE(qiv::app::resolve_trusted_redirect_url(src, "/other/path.zip").has_value());

    // Missing kernel or packer initramfs MUST fail upfront BEFORE starting any worker/download.
    TempDir tmp("qiv_gms_precheck");
    qiv::app::GmsOverlayInstaller installer;
    qiv::app::GmsInstallRequest req{};
    req.disclaimer_accepted = true;
    req.output_overlay_path = tmp.path / "gms_overlay.ext4.img";
    req.kernel_path = tmp.path / "missing_bzImage";
    req.packer_initramfs_path = tmp.path / "missing_packer.cpio.gz";
    REQUIRE_FALSE(installer.start_sdk_install(req).has_value());
    REQUIRE_FALSE(installer.is_running());

    // find_extracted_system_image discovers regular system.img cleanly.
    const auto nested = tmp.path / "x86_64" / "system.img";
    std::filesystem::create_directories(nested.parent_path());
    {
        std::ofstream ofs(nested, std::ios::binary);
        ofs << "IMG";
    }
    auto found = qiv::app::find_extracted_system_image(tmp.path);
    REQUIRE(found.has_value());
    REQUIRE(*found == nested);
}

TEST_CASE("GmsOverlayInstaller enforces trusted HTTPS dl.google.com URLs, SHA-1 integrity, and consent gate", "[gms]") {
    // Review Focus #3: Only HTTPS dl.google.com/android/repository/ URLs allowed.
    REQUIRE(qiv::app::is_trusted_google_sdk_url(
        "https://dl.google.com/android/repository/sys-img/google_apis_playstore/x86_64-36_r05.zip"));
    REQUIRE_FALSE(qiv::app::is_trusted_google_sdk_url(
        "http://dl.google.com/android/repository/sys-img/google_apis_playstore/x86_64-36_r05.zip"));
    REQUIRE_FALSE(qiv::app::is_trusted_google_sdk_url(
        "https://evil.example.com/dl.google.com/android/repository/x86_64-36_r05.zip"));
    REQUIRE_FALSE(qiv::app::is_trusted_google_sdk_url("file:///C:/Windows/win.ini"));
    REQUIRE_FALSE(qiv::app::is_trusted_google_sdk_url("https://127.0.0.1/x86_64-36_r05.zip"));

    // Review Focus #3: SHA-1 verification catches 1-byte tamper cleanly.
    TempDir tmp("qiv_gms_sha1");
    const auto fpath = tmp.path / "sample.bin";
    {
        std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
        ofs << "test";
    }
    // SHA-1("test") == a94a8fe5ccb19ba61c4c0873d391e987982fbbd3
    auto digest = qiv::app::compute_file_sha1_hex(fpath);
    REQUIRE(digest.has_value());
    REQUIRE(*digest == "a94a8fe5ccb19ba61c4c0873d391e987982fbbd3");
    REQUIRE(qiv::app::verify_file_sha1(fpath, "A94A8FE5CCB19BA61C4C0873D391E987982FBBD3").has_value());
    REQUIRE_FALSE(qiv::app::verify_file_sha1(fpath, "0000000000000000000000000000000000000000").has_value());

    // Review Focus #3: Installer MUST refuse to start if disclaimer_accepted == false!
    qiv::app::GmsOverlayInstaller installer;
    qiv::app::GmsInstallRequest req{};
    req.disclaimer_accepted = false;
    req.output_overlay_path = tmp.path / "gms_overlay.ext4.img";
    REQUIRE_FALSE(installer.start_sdk_install(req).has_value());
    REQUIRE_FALSE(installer.is_running());

    // Local ZIP with disclaimer accepted but missing file fails cleanly before launching any VM.
    req.disclaimer_accepted = true;
    req.local_source_path = tmp.path / "nonexistent_gapps.zip";
    REQUIRE_FALSE(installer.start_local_source_install(req).has_value());
    REQUIRE_FALSE(installer.is_running());
}

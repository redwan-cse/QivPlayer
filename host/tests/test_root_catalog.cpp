// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/root_catalog.hpp"

#include <Windows.h>
#include <bcrypt.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::string_view kValidMagiskUrl =
    "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";

constexpr uint32_t kApkSigBlockV2Id = 0x7109871au;
constexpr uint32_t kBenignPaddingBlockId = 0x42726577u;

constexpr std::array<std::string_view, 7> kRequiredX86_64Elfs = {
    "lib/x86_64/libbootctl.so",
    "lib/x86_64/libbusybox.so",
    "lib/x86_64/libinit-ld.so",
    "lib/x86_64/libmagisk.so",
    "lib/x86_64/libmagiskboot.so",
    "lib/x86_64/libmagiskinit.so",
    "lib/x86_64/libmagiskpolicy.so",
};

struct TempDir {
    std::filesystem::path path;
    std::vector<std::filesystem::path> junctions;

    explicit TempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(tick));
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        for (const auto& j : junctions) {
            (void)RemoveDirectoryW(j.c_str());
        }
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

bool create_dir_junction(const std::filesystem::path& link_path, const std::filesystem::path& target_path) {
    const std::wstring cmd =
        L"cmd.exe /d /c mklink /J \"" + link_path.wstring() + L"\" \"" + target_path.wstring() + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            nullptr, cmd_mut.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) == FALSE) {
        return false;
    }
    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 10000u);
    DWORD exit_code = 1u;
    if (wait_rc == WAIT_OBJECT_0) {
        (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        (void)TerminateProcess(pi.hProcess, 1u);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (wait_rc != WAIT_OBJECT_0 || exit_code != 0u) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(link_path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
}

void write_bytes_file(const std::filesystem::path& p, std::span<const uint8_t> data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    REQUIRE_FALSE(ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    REQUIRE(ofs.good());
}

std::string sha256_hex_bcrypt(std::span<const uint8_t> data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    REQUIRE(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) == 0);
    BCRYPT_HASH_HANDLE hash = nullptr;
    const NTSTATUS create_st = BCryptCreateHash(alg, &hash, nullptr, 0u, nullptr, 0u, 0u);
    REQUIRE(create_st == 0);
    if (!data.empty()) {
        REQUIRE(BCryptHashData(
                    hash,
                    const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(data.data())),
                    static_cast<ULONG>(data.size()),
                    0u) == 0);
    }
    std::array<uint8_t, 32> digest{};
    REQUIRE(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0u) == 0);
    (void)BCryptDestroyHash(hash);
    (void)BCryptCloseAlgorithmProvider(alg, 0u);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64u);
    for (uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

void append_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void append_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void append_u64_le(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void append_bytes(std::vector<uint8_t>& out, std::span<const uint8_t> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_str(std::vector<uint8_t>& out, std::string_view sv) {
    out.insert(out.end(), sv.begin(), sv.end());
}

void append_u32_prefixed(std::vector<uint8_t>& out, std::span<const uint8_t> bytes) {
    append_u32_le(out, static_cast<uint32_t>(bytes.size()));
    append_bytes(out, bytes);
}

std::vector<uint8_t> make_synthetic_der_cert(uint8_t tag_byte) {
    // Deterministic fake DER X.509 payload for unit testing only (never used for TLS/crypto trust).
    return {
        0x30u, 0x16u, 0x02u, 0x01u, tag_byte,
        0x51u, 0x49u, 0x56u, 0x52u, 0x4Fu, 0x4Fu, 0x54u,
        0x5Fu, 0x54u, 0x45u, 0x53u, 0x54u, 0x5Fu, 0x43u,
        0x45u, 0x52u, 0x54u, 0x5Fu, tag_byte,
    };
}

std::vector<uint8_t> build_v2_signer_blob(
    const std::vector<std::vector<uint8_t>>& certs,
    bool include_full_signer_envelope = true,
    bool include_additional_attributes = true,
    bool add_trailing_cert_byte = false,
    bool add_trailing_signed_data_byte = false) {
    std::vector<uint8_t> digests;
    const std::array<uint8_t, 4> fake_digest = {0xDEu, 0xADu, 0xBEu, 0xEFu};
    append_u32_prefixed(digests, fake_digest);

    std::vector<uint8_t> certs_buf;
    for (const auto& c : certs) {
        append_u32_prefixed(certs_buf, c);
    }
    if (add_trailing_cert_byte) {
        certs_buf.push_back(0xAAu);
    }

    std::vector<uint8_t> signed_data;
    append_u32_prefixed(signed_data, digests);
    append_u32_prefixed(signed_data, certs_buf);
    if (include_additional_attributes) {
        append_u32_le(signed_data, 0u);
    }
    if (add_trailing_signed_data_byte) {
        signed_data.push_back(0x55u);
    }

    std::vector<uint8_t> signer;
    append_u32_prefixed(signer, signed_data);
    if (include_full_signer_envelope) {
        const std::array<uint8_t, 4> fake_sig = {0x01u, 0x02u, 0x03u, 0x04u};
        const std::array<uint8_t, 4> fake_pub = {0x05u, 0x06u, 0x07u, 0x08u};
        append_u32_prefixed(signer, fake_sig);
        append_u32_prefixed(signer, fake_pub);
    }
    return signer;
}

std::vector<uint8_t> build_v2_block_value(
    const std::vector<std::vector<uint8_t>>& signer_blobs,
    bool add_trailing_signers_byte = false) {
    std::vector<uint8_t> signers;
    for (const auto& s : signer_blobs) {
        append_u32_prefixed(signers, s);
    }
    if (add_trailing_signers_byte) {
        signers.push_back(0x77u);
    }
    std::vector<uint8_t> out;
    append_u32_prefixed(out, signers);
    return out;
}

struct ZipEntrySpec {
    std::string name;
    std::vector<uint8_t> data;
};

struct SigBlockPairSpec {
    uint32_t id = 0u;
    std::vector<uint8_t> value;
};

std::vector<ZipEntrySpec> make_all_x86_64_magisk_entries() {
    std::vector<ZipEntrySpec> entries;
    entries.reserve(kRequiredX86_64Elfs.size());
    for (size_t i = 0u; i < kRequiredX86_64Elfs.size(); ++i) {
        entries.push_back(ZipEntrySpec{
            std::string(kRequiredX86_64Elfs[i]),
            {0x7Fu, 'E', 'L', 'F', static_cast<uint8_t>(i)},
        });
    }
    return entries;
}

std::vector<uint8_t> build_synthetic_apk(
    const std::vector<ZipEntrySpec>& entries,
    const std::vector<SigBlockPairSpec>& sig_pairs,
    bool include_sig_block = true,
    bool mismatch_head_tail = false,
    uint64_t override_tail_size = 0u,
    bool duplicate_last_cd_entry = false,
    bool use_zip64_sentinel = false) {
    std::vector<uint8_t> out;
    std::vector<uint32_t> local_offsets;
    local_offsets.reserve(entries.size());

    // Local file headers + stored payloads.
    for (const auto& e : entries) {
        local_offsets.push_back(static_cast<uint32_t>(out.size()));
        append_u32_le(out, 0x04034b50u); // Local file header signature
        append_u16_le(out, 20u);         // Version needed
        append_u16_le(out, 0u);          // Flags
        append_u16_le(out, 0u);          // Compression: store
        append_u16_le(out, 0u);          // Mod time
        append_u16_le(out, 0u);          // Mod date
        append_u32_le(out, 0u);          // CRC-32 (unused by CD/v2 structural check)
        append_u32_le(out, static_cast<uint32_t>(e.data.size()));
        append_u32_le(out, static_cast<uint32_t>(e.data.size()));
        append_u16_le(out, static_cast<uint16_t>(e.name.size()));
        append_u16_le(out, 0u);          // Extra len
        append_str(out, e.name);
        append_bytes(out, e.data);
    }

    // Optional APK Signing Block immediately before Central Directory.
    if (include_sig_block) {
        std::vector<uint8_t> pairs_buf;
        for (const auto& p : sig_pairs) {
            const uint64_t pair_len = 4ULL + static_cast<uint64_t>(p.value.size());
            append_u64_le(pairs_buf, pair_len);
            append_u32_le(pairs_buf, p.id);
            append_bytes(pairs_buf, p.value);
        }
        const uint64_t size_of_block = static_cast<uint64_t>(pairs_buf.size()) + 8ULL + 16ULL;
        const uint64_t head_size = mismatch_head_tail ? (size_of_block + 8ULL) : size_of_block;
        const uint64_t tail_size = (override_tail_size != 0u) ? override_tail_size : size_of_block;
        append_u64_le(out, head_size);
        append_bytes(out, pairs_buf);
        append_u64_le(out, tail_size);
        append_str(out, "APK Sig Block 42");
    }

    // Central Directory.
    const uint32_t cd_offset = static_cast<uint32_t>(out.size());
    auto append_cd_entry = [&](const ZipEntrySpec& e, uint32_t local_off) {
        append_u32_le(out, 0x02014b50u); // Central directory signature
        append_u16_le(out, 20u);         // Version made by
        append_u16_le(out, 20u);         // Version needed
        append_u16_le(out, 0u);          // Flags
        append_u16_le(out, 0u);          // Compression: store
        append_u16_le(out, 0u);          // Mod time
        append_u16_le(out, 0u);          // Mod date
        append_u32_le(out, 0u);          // CRC-32
        append_u32_le(out, static_cast<uint32_t>(e.data.size()));
        append_u32_le(out, static_cast<uint32_t>(e.data.size()));
        append_u16_le(out, static_cast<uint16_t>(e.name.size()));
        append_u16_le(out, 0u);          // Extra len
        append_u16_le(out, 0u);          // Comment len
        append_u16_le(out, 0u);          // Disk start
        append_u16_le(out, 0u);          // Internal attrs
        append_u32_le(out, 0u);          // External attrs
        append_u32_le(out, local_off);   // Local header offset
        append_str(out, e.name);
    };

    uint16_t cd_count = static_cast<uint16_t>(entries.size());
    for (size_t i = 0u; i < entries.size(); ++i) {
        append_cd_entry(entries[i], local_offsets[i]);
    }
    if (duplicate_last_cd_entry && !entries.empty()) {
        append_cd_entry(entries.back(), local_offsets.back());
        ++cd_count;
    }

    const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;

    // EOCD.
    append_u32_le(out, 0x06054b50u);
    append_u16_le(out, 0u);
    append_u16_le(out, 0u);
    append_u16_le(out, use_zip64_sentinel ? 0xFFFFu : cd_count);
    append_u16_le(out, use_zip64_sentinel ? 0xFFFFu : cd_count);
    append_u32_le(out, use_zip64_sentinel ? 0xFFFFFFFFu : cd_size);
    append_u32_le(out, use_zip64_sentinel ? 0xFFFFFFFFu : cd_offset);
    append_u16_le(out, 0u);
    return out;
}

qiv::app::RootTupleEntry make_tuple_for_apk(
    std::span<const uint8_t> apk_bytes,
    std::span<const uint8_t> signer_cert) {
    qiv::app::RootTupleEntry entry{};
    entry.tuple_id = "lab-synthetic-tuple";
    entry.abi = "x86_64";
    entry.magisk_version = "31.1";
    entry.magisk_version_code = 31100u;
    entry.magisk_url = std::string(kValidMagiskUrl);
    entry.magisk_apk_sha256 = sha256_hex_bcrypt(apk_bytes);
    entry.magisk_signer_sha256 = sha256_hex_bcrypt(signer_cert);
    entry.magisk_expected_bytes = static_cast<uint64_t>(apk_bytes.size());
    return entry;
}

} // namespace

TEST_CASE("builtin_approved_root_catalog registers single G0/G1 qualified tuple and URL allowlist is strict", "[root_catalog][phase7b8]") {
    using namespace qiv::app;

    const auto catalog = builtin_approved_root_catalog();
    REQUIRE(catalog.size() == 1u);
    const RootTupleEntry& q = catalog[0];
    CHECK(q.tuple_id == "qivplayer-aosp16-7b8-x86_64-magisk31.1-qivroot0.1.1");
    CHECK(q.host_commit == "4f75169");
    CHECK(q.abi == "x86_64");
    CHECK(q.system_sha256 == "5fd5fbf0a86bbae8930785d2c59b7bcca01b0dae11f437a71371fd137a06ea52");
    CHECK(q.vendor_sha256 == "36a3e1de5d28f5521baff16f70ebc8118fe88e7e57f8aee384083c4ba0d573bd");
    CHECK(q.pristine_ramdisk_sha256 == "fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53");
    CHECK(q.kernel_sha256 == "32767c092d8669f25e4b282e870ddc7f41986b3deaeb50b868d0e6b7215b5399");
    CHECK(q.userdata_template_sha256 == "cddf1e0e6484caf1fe5346355b6794b5aacebb1d9ae162fddc8a0b4e13294ed1");
    CHECK(q.derived_ramdisk_sha256 == "71c937dd238946d95cd3178dc7e825bdff9dd928a986ae38e08f611150a57754");
    CHECK(q.qivroot_apk_sha256 == "4a54a95a35d4c3158feaf56d4125b8a5551a013a482c1911ba36d02ad8516576");
    CHECK(q.qivroot_signer_sha256 == "46e3194ec1843cafa78b27b4b0f35fbb2f3c7afbdee8e5668846c8b909e83be8");
    CHECK(q.magisk_version == "31.1");
    CHECK(q.magisk_version_code == 31100u);
    CHECK(q.magisk_url == kValidMagiskUrl);
    CHECK(is_allowed_magisk_download_url(q.magisk_url));
    CHECK(q.magisk_apk_sha256 == kMagiskV311ResearchSha256);
    CHECK(q.magisk_signer_sha256 == kMagiskV311ResearchSignerSha256);
    CHECK(q.magisk_expected_bytes == kMagiskV311ResearchBytes);

    // Lookup helpers match exact qualified tuple and fail closed on any mismatch.
    CHECK(find_approved_root_tuple_by_id(q.tuple_id) == &q);
    CHECK(find_approved_root_tuple_by_id("unknown-tuple") == nullptr);
    CHECK(find_approved_root_tuple_by_id("") == nullptr);
    CHECK(find_approved_root_tuple_for_hashes(
              q.kernel_sha256,
              q.system_sha256,
              q.vendor_sha256,
              q.derived_ramdisk_sha256,
              q.userdata_template_sha256) == &q);
    std::string bad_hash = q.system_sha256;
    bad_hash[0] = (bad_hash[0] == '0') ? '1' : '0';
    CHECK(find_approved_root_tuple_for_hashes(
              q.kernel_sha256,
              bad_hash,
              q.vendor_sha256,
              q.derived_ramdisk_sha256,
              q.userdata_template_sha256) == nullptr);
    CHECK(find_approved_root_tuple_for_hashes(
              q.kernel_sha256,
              q.system_sha256,
              q.vendor_sha256,
              q.pristine_ramdisk_sha256,
              q.userdata_template_sha256) == nullptr);

    // Pinned Magisk v31.1 constants stay exact.
    CHECK(kMagiskV311ResearchSha256 == "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7");
    CHECK(kMagiskV311ResearchSignerSha256 == "b4cb83b4dad99f997dbe872f013aa16c14eec41d167021f371f7e1330f273ee6");
    CHECK(kMagiskV311ResearchBytes == 10679283ULL);

    // Download URL allowlist.
    CHECK(is_allowed_magisk_download_url(kValidMagiskUrl));
    CHECK_FALSE(is_allowed_magisk_download_url(""));
    CHECK_FALSE(is_allowed_magisk_download_url("http://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://192.30.255.112/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://127.0.0.1/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk?token=evil"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk#frag"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/../v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/../Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://user@github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/other/Magisk/releases/download/v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Other/releases/download/v31.1/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.zip"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/sub/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk\r\nX-Inject: 1"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk\\v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_download_url("https://github.com:443/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk"));

    // Redirect URL allowlist.
    CHECK(is_allowed_magisk_redirect_url(kValidMagiskUrl));
    CHECK(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com/github-production-release-asset-123/Magisk-v31.1.apk?sp=r&sig=abc%2Bdef"));
    CHECK(is_allowed_magisk_redirect_url("https://release-assets.githubusercontent.com/assets/Magisk-v31.1.apk?token=xyz"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("http://objects.githubusercontent.com/assets/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("http://release-assets.githubusercontent.com/assets/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://evil.example/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://github.com.evil.example/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://185.199.108.133/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com:443/assets/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://user@objects.githubusercontent.com/assets/Magisk-v31.1.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com/assets/../secret.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com/assets/%2e%2e/secret.apk"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com/assets/Magisk.apk#frag"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com/assets/Magisk.apk\nBad: 1"));
    CHECK_FALSE(is_allowed_magisk_redirect_url("https://objects.githubusercontent.com"));
}

TEST_CASE("verify_apk_v2_and_sha256 parses APK Signing Block v2 and rejects tampered, dual-signed, or malformed APKs", "[root_catalog][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_catalog_test");
    const auto entries_all = make_all_x86_64_magisk_entries();
    const auto cert1 = make_synthetic_der_cert(0x01u);
    const auto cert2 = make_synthetic_der_cert(0x02u);

    // 1. Valid synthetic APK with benign extra block ID + single v2 signer + all 7 x86_64 Magisk ELFs.
    const auto signer1 = build_v2_signer_blob({cert1});
    const auto v2_single = build_v2_block_value({signer1});
    const auto valid_apk = build_synthetic_apk(
        entries_all,
        {
            SigBlockPairSpec{kBenignPaddingBlockId, {0x00u, 0x00u, 0x00u, 0x00u}},
            SigBlockPairSpec{kApkSigBlockV2Id, v2_single},
        });
    const auto valid_path = tmp.path / "valid.apk";
    write_bytes_file(valid_path, valid_apk);

    const auto certs_res = extract_apk_v2_signer_certs(valid_apk);
    REQUIRE(certs_res.has_value());
    REQUIRE(certs_res->size() == 1u);
    CHECK((*certs_res)[0] == cert1);

    const auto verify_res = verify_apk_v2_and_sha256(valid_path);
    REQUIRE(verify_res.has_value());
    CHECK(verify_res->file_size == valid_apk.size());
    CHECK(verify_res->file_sha256 == sha256_hex_bcrypt(valid_apk));
    REQUIRE(verify_res->v2_signer_cert_sha256s.size() == 1u);
    CHECK(verify_res->v2_signer_cert_sha256s[0] == sha256_hex_bcrypt(cert1));
    CHECK(verify_res->has_x86_64_magisk_elfs);

    const auto tuple_ok = make_tuple_for_apk(valid_apk, cert1);
    CHECK(verify_magisk_apk_against_tuple(valid_path, tuple_ok).has_value());

    // 2. Flip 1 byte inside the APK -> SHA-256 mismatch.
    {
        auto tampered = valid_apk;
        tampered[entries_all[0].name.size() + 30u] ^= 0x01u;
        const auto p = tmp.path / "tampered.apk";
        write_bytes_file(p, tampered);
        const auto r = verify_magisk_apk_against_tuple(p, tuple_ok);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().find("SHA-256 mismatch") != std::string::npos);
    }

    // 3. Dual-signed APK -> fails closed (single exact signer required).
    {
        const auto signer2 = build_v2_signer_blob({cert2});
        const auto v2_dual = build_v2_block_value({signer1, signer2});
        const auto dual_apk = build_synthetic_apk(entries_all, {SigBlockPairSpec{kApkSigBlockV2Id, v2_dual}});
        const auto p = tmp.path / "dual.apk";
        write_bytes_file(p, dual_apk);
        auto t = make_tuple_for_apk(dual_apk, cert1);
        const auto r = verify_magisk_apk_against_tuple(p, t);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().find("single exact signer") != std::string::npos);
    }

    // 4. Wrong expected cert SHA-256 -> signer mismatch.
    {
        auto wrong_signer = tuple_ok;
        wrong_signer.magisk_signer_sha256 = sha256_hex_bcrypt(cert2);
        const auto r = verify_magisk_apk_against_tuple(valid_path, wrong_signer);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().find("signer mismatch") != std::string::npos);
    }

    // 5. Missing one of the 7 required lib/x86_64/*.so entries.
    {
        std::vector<ZipEntrySpec> missing_one(entries_all.begin(), entries_all.end() - 1);
        const auto apk_missing = build_synthetic_apk(missing_one, {SigBlockPairSpec{kApkSigBlockV2Id, v2_single}});
        const auto p = tmp.path / "missing_elf.apk";
        write_bytes_file(p, apk_missing);
        const auto vr = verify_apk_v2_and_sha256(p);
        REQUIRE(vr.has_value());
        CHECK_FALSE(vr->has_x86_64_magisk_elfs);

        const auto t = make_tuple_for_apk(apk_missing, cert1);
        CHECK_FALSE(verify_magisk_apk_against_tuple(p, t, true).has_value());
        CHECK(verify_magisk_apk_against_tuple(p, t, false).has_value());
    }

    // 6. Duplicate CD entry for one of the 7 required lib/x86_64/*.so entries.
    {
        const auto dup_cd = build_synthetic_apk(
            entries_all, {SigBlockPairSpec{kApkSigBlockV2Id, v2_single}}, true, false, 0u, true);
        const auto p = tmp.path / "dup_cd.apk";
        write_bytes_file(p, dup_cd);
        CHECK_FALSE(verify_apk_v2_and_sha256(p).has_value());
    }

    // 7. Unsigned ZIP (no APK Signing Block v2).
    {
        const auto unsigned_apk = build_synthetic_apk(entries_all, {}, false);
        CHECK_FALSE(extract_apk_v2_signer_certs(unsigned_apk).has_value());
    }

    // 8. Overflowing tail block length (0xFFFFFFFFFFFFFFFFULL).
    {
        const auto overflow_apk = build_synthetic_apk(
            entries_all,
            {SigBlockPairSpec{kApkSigBlockV2Id, v2_single}},
            true,
            false,
            0xFFFFFFFFFFFFFFFFULL);
        CHECK_FALSE(extract_apk_v2_signer_certs(overflow_apk).has_value());
    }

    // 9. Mismatched head/tail block sizes.
    {
        const auto mismatch_apk = build_synthetic_apk(
            entries_all, {SigBlockPairSpec{kApkSigBlockV2Id, v2_single}}, true, true);
        CHECK_FALSE(extract_apk_v2_signer_certs(mismatch_apk).has_value());
    }

    // 10. Duplicate v2 block ID (0x7109871au).
    {
        const auto dup_v2 = build_synthetic_apk(
            entries_all,
            {
                SigBlockPairSpec{kApkSigBlockV2Id, v2_single},
                SigBlockPairSpec{kApkSigBlockV2Id, v2_single},
            });
        CHECK_FALSE(extract_apk_v2_signer_certs(dup_v2).has_value());
    }

    // 11. Trailing bytes / empty cert list / ZIP64 sentinel / oversized max_bytes.
    {
        const auto bad_cert_trail = build_synthetic_apk(
            entries_all,
            {SigBlockPairSpec{kApkSigBlockV2Id, build_v2_block_value({build_v2_signer_blob({cert1}, true, true, true, false)})}});
        CHECK_FALSE(extract_apk_v2_signer_certs(bad_cert_trail).has_value());

        const auto bad_sd_trail = build_synthetic_apk(
            entries_all,
            {SigBlockPairSpec{kApkSigBlockV2Id, build_v2_block_value({build_v2_signer_blob({cert1}, true, true, false, true)})}});
        CHECK_FALSE(extract_apk_v2_signer_certs(bad_sd_trail).has_value());

        // Android apksig V2SchemeSigner appends a 4-byte zero reserved uint32 after additionalAttributes;
        // accept zero uint32 while rejecting non-zero 4-byte trailing data.
        {
            auto make_reserved_tail_signer = [&](uint32_t tail_word) {
                std::vector<uint8_t> digests;
                const std::array<uint8_t, 4> fake_digest = {0xDEu, 0xADu, 0xBEu, 0xEFu};
                append_u32_prefixed(digests, fake_digest);
                std::vector<uint8_t> certs_buf;
                append_u32_prefixed(certs_buf, cert1);
                std::vector<uint8_t> signed_data;
                append_u32_prefixed(signed_data, digests);
                append_u32_prefixed(signed_data, certs_buf);
                append_u32_le(signed_data, 0u);        // empty additionalAttributes
                append_u32_le(signed_data, tail_word); // reserved trailing uint32
                std::vector<uint8_t> signer;
                append_u32_prefixed(signer, signed_data);
                const std::array<uint8_t, 4> fake_sig = {0x01u, 0x02u, 0x03u, 0x04u};
                const std::array<uint8_t, 4> fake_pub = {0x05u, 0x06u, 0x07u, 0x08u};
                append_u32_prefixed(signer, fake_sig);
                append_u32_prefixed(signer, fake_pub);
                return signer;
            };
            const auto ok_reserved = build_synthetic_apk(
                entries_all,
                {SigBlockPairSpec{kApkSigBlockV2Id, build_v2_block_value({make_reserved_tail_signer(0u)})}});
            CHECK(extract_apk_v2_signer_certs(ok_reserved).has_value());

            const auto bad_reserved = build_synthetic_apk(
                entries_all,
                {SigBlockPairSpec{kApkSigBlockV2Id, build_v2_block_value({make_reserved_tail_signer(1u)})}});
            CHECK_FALSE(extract_apk_v2_signer_certs(bad_reserved).has_value());
        }

        const auto bad_signers_trail = build_synthetic_apk(
            entries_all,
            {SigBlockPairSpec{kApkSigBlockV2Id, build_v2_block_value({signer1}, true)}});
        CHECK_FALSE(extract_apk_v2_signer_certs(bad_signers_trail).has_value());

        const auto empty_certs = build_synthetic_apk(
            entries_all,
            {SigBlockPairSpec{kApkSigBlockV2Id, build_v2_block_value({build_v2_signer_blob({})})}});
        CHECK_FALSE(extract_apk_v2_signer_certs(empty_certs).has_value());

        const auto zip64_apk = build_synthetic_apk(
            entries_all, {SigBlockPairSpec{kApkSigBlockV2Id, v2_single}}, true, false, 0u, false, true);
        CHECK_FALSE(extract_apk_v2_signer_certs(zip64_apk).has_value());

        CHECK_FALSE(verify_apk_v2_and_sha256(valid_path, valid_apk.size() - 1u).has_value());
    }

    // 12. Reparse point / junction at apk_path fails closed.
    {
        const auto target_dir = tmp.path / "junction_target";
        const auto link_path = tmp.path / "junction_apk.apk";
        std::filesystem::create_directories(target_dir);
        REQUIRE(create_dir_junction(link_path, target_dir));
        tmp.junctions.push_back(link_path);
        CHECK_FALSE(verify_apk_v2_and_sha256(link_path).has_value());
    }

    // 13. Comment-hidden EOCD polyglots fail closed; benign ZIP comment still succeeds.
    {
        // (a) Benign trailing ZIP comment is allowed.
        auto benign_comment = valid_apk;
        const std::string_view ok_comment = "qiv-ok";
        const uint16_t ok_len = static_cast<uint16_t>(ok_comment.size());
        benign_comment[benign_comment.size() - 2u] = static_cast<uint8_t>(ok_len & 0xFFu);
        benign_comment[benign_comment.size() - 1u] = static_cast<uint8_t>((ok_len >> 8) & 0xFFu);
        append_str(benign_comment, ok_comment);
        CHECK(extract_apk_v2_signer_certs(benign_comment).has_value());

        // (b) Polyglot with two tail-matching EOCDs (inner valid EOCD with comment_len=0 hidden in outer comment).
        auto polyglot_dual = valid_apk;
        std::vector<uint8_t> inner_eocd;
        append_u32_le(inner_eocd, 0x06054b50u);
        append_u16_le(inner_eocd, 0u);
        append_u16_le(inner_eocd, 0u);
        append_u16_le(inner_eocd, 0u);
        append_u16_le(inner_eocd, 0u);
        append_u32_le(inner_eocd, 0u);
        append_u32_le(inner_eocd, 0u);
        append_u16_le(inner_eocd, 0u);
        const uint16_t dual_comment_len = static_cast<uint16_t>(inner_eocd.size());
        polyglot_dual[polyglot_dual.size() - 2u] = static_cast<uint8_t>(dual_comment_len & 0xFFu);
        polyglot_dual[polyglot_dual.size() - 1u] = static_cast<uint8_t>((dual_comment_len >> 8) & 0xFFu);
        append_bytes(polyglot_dual, inner_eocd);
        const auto polyglot_dual_path = tmp.path / "polyglot_dual_eocd.apk";
        write_bytes_file(polyglot_dual_path, polyglot_dual);
        CHECK_FALSE(extract_apk_v2_signer_certs(polyglot_dual).has_value());
        CHECK_FALSE(verify_apk_v2_and_sha256(polyglot_dual_path).has_value());

        // (c) Polyglot smuggling raw EOCD signature inside comment with mismatched inner length.
        auto polyglot_sig = valid_apk;
        std::vector<uint8_t> smuggled = {0x50u, 0x4Bu, 0x05u, 0x06u, 0x00u, 0x00u};
        const uint16_t sig_comment_len = static_cast<uint16_t>(smuggled.size());
        polyglot_sig[polyglot_sig.size() - 2u] = static_cast<uint8_t>(sig_comment_len & 0xFFu);
        polyglot_sig[polyglot_sig.size() - 1u] = static_cast<uint8_t>((sig_comment_len >> 8) & 0xFFu);
        append_bytes(polyglot_sig, smuggled);
        const auto polyglot_sig_path = tmp.path / "polyglot_sig_comment.apk";
        write_bytes_file(polyglot_sig_path, polyglot_sig);
        CHECK_FALSE(extract_apk_v2_signer_certs(polyglot_sig).has_value());
        CHECK_FALSE(verify_apk_v2_and_sha256(polyglot_sig_path).has_value());
    }
}

TEST_CASE("ScopedTempFile closes exclusive handle before deleting temp file on scope exit", "[root_catalog][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_tmpfile_test");
    const auto tmp_path = tmp.path / "download.tmp";

    // Scope exit while handle is still exclusively open must close handle first, then delete file.
    {
        auto tf = detail::ScopedTempFile::create_exclusive(tmp_path);
        REQUIRE(tf.has_value());
        REQUIRE(tf->is_open());
        CHECK(std::filesystem::exists(tmp_path));

        // Prove handle is exclusive (dwShareMode = 0) and CREATE_NEW rejects collisions.
        const auto second = detail::ScopedTempFile::create_exclusive(tmp_path);
        CHECK_FALSE(second.has_value());

        const std::array<uint8_t, 4> payload = {'T', 'E', 'S', 'T'};
        DWORD written = 0u;
        REQUIRE(WriteFile(
                    static_cast<HANDLE>(tf->native_handle()),
                    payload.data(),
                    static_cast<DWORD>(payload.size()),
                    &written,
                    nullptr) != FALSE);
        REQUIRE(written == payload.size());
        // Intentionally do NOT call close_handle() or keep() before leaving scope.
    }
    CHECK_FALSE(std::filesystem::exists(tmp_path));
    CHECK(std::filesystem::is_empty(tmp.path));

    // Committed path: close_handle() + keep() leaves the file intact.
    {
        auto tf = detail::ScopedTempFile::create_exclusive(tmp_path);
        REQUIRE(tf.has_value());
        tf->close_handle();
        CHECK_FALSE(tf->is_open());
        tf->keep();
    }
    CHECK(std::filesystem::exists(tmp_path));
}

TEST_CASE("download_verified_magisk_apk fails closed before network on invalid URL, empty hash, cancellation, or reparse cache_dir", "[root_catalog][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_dl_test");
    const auto cache_dir = tmp.path / "cache";
    std::filesystem::create_directories(cache_dir);
    std::atomic<bool> not_cancelled{false};
    std::atomic<bool> cancelled{true};

    const std::string valid_hash(64u, 'a');
    RootTupleEntry base{};
    base.magisk_url = std::string(kValidMagiskUrl);
    base.magisk_apk_sha256 = valid_hash;
    base.magisk_signer_sha256 = valid_hash;
    base.magisk_expected_bytes = 1024u;

    // Disallowed URL.
    {
        auto e = base;
        e.magisk_url = "https://evil.example/Magisk-v31.1.apk";
        CHECK_FALSE(download_verified_magisk_apk(e, cache_dir, not_cancelled).has_value());
    }

    // Empty or malformed SHA-256.
    {
        auto e = base;
        e.magisk_apk_sha256.clear();
        CHECK_FALSE(download_verified_magisk_apk(e, cache_dir, not_cancelled).has_value());

        auto e2 = base;
        e2.magisk_signer_sha256 = std::string(64u, 'A'); // uppercase rejected
        CHECK_FALSE(download_verified_magisk_apk(e2, cache_dir, not_cancelled).has_value());
    }

    // Oversized expected bytes (> 32 MiB).
    {
        auto e = base;
        e.magisk_expected_bytes = (32ULL << 20) + 1ULL;
        CHECK_FALSE(download_verified_magisk_apk(e, cache_dir, not_cancelled).has_value());
    }

    // Pre-cancelled flag.
    CHECK_FALSE(download_verified_magisk_apk(base, cache_dir, cancelled).has_value());

    // Junction cache_dir fails closed without writing into target.
    {
        const auto target_dir = tmp.path / "real_cache";
        const auto junction_cache = tmp.path / "junction_cache";
        std::filesystem::create_directories(target_dir);
        REQUIRE(create_dir_junction(junction_cache, target_dir));
        tmp.junctions.push_back(junction_cache);
        CHECK_FALSE(download_verified_magisk_apk(base, junction_cache, not_cancelled).has_value());
        CHECK(std::filesystem::is_empty(target_dir));
    }
}

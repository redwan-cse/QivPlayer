// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::app {

inline constexpr uint64_t kMaxMagiskApkBytes = 32ULL << 20;

struct RootTupleEntry {
    std::string tuple_id;
    std::string host_commit;
    std::string abi;                      // "x86_64"
    std::string system_sha256;
    std::string vendor_sha256;
    std::string pristine_ramdisk_sha256;
    std::string kernel_sha256;
    std::string userdata_template_sha256;
    std::string derived_ramdisk_sha256;   // Pre-ADB-overlay derived ramdisk hash
    std::string qivroot_apk_sha256;       // Empty allowed only for explicit G0 lab tuples
    std::string qivroot_signer_sha256;
    std::string magisk_version;           // e.g. "31.1"
    uint64_t magisk_version_code = 0u;    // e.g. 31100
    std::string magisk_url;               // Strictly https://github.com/topjohnwu/Magisk/releases/download/.../*.apk
    std::string magisk_apk_sha256;
    std::string magisk_signer_sha256;     // Exact lowercase hex SHA-256 of X.509 DER cert from APK Signing Block v2
    uint64_t magisk_expected_bytes = 0u;
};

struct ApkV2VerifyResult {
    uint64_t file_size = 0u;
    std::string file_sha256;
    std::vector<std::string> v2_signer_cert_sha256s;
    bool has_x86_64_magisk_elfs = false;
};

struct ApkZipInspection {
    uint64_t cd_offset = 0u;
    uint64_t cd_size = 0u;
    uint64_t eocd_offset = 0u;
    bool has_x86_64_magisk_elfs = false;
};

// Pinned Magisk v31.1 metadata matching the qualified G0/G1 tuple in builtin_approved_root_catalog().
inline constexpr std::string_view kMagiskV311ResearchSha256 =
    "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7";
inline constexpr std::string_view kMagiskV311ResearchSignerSha256 =
    "b4cb83b4dad99f997dbe872f013aa16c14eec41d167021f371f7e1330f273ee6";
inline constexpr uint64_t kMagiskV311ResearchBytes = 10679283ULL;

[[nodiscard]] std::span<const RootTupleEntry> builtin_approved_root_catalog() noexcept;
[[nodiscard]] const RootTupleEntry* find_approved_root_tuple_by_id(
    std::string_view tuple_id) noexcept;
[[nodiscard]] const RootTupleEntry* find_approved_root_tuple_for_hashes(
    std::string_view kernel_sha256,
    std::string_view system_sha256,
    std::string_view vendor_sha256,
    std::string_view ramdisk_sha256,
    std::string_view userdata_template_sha256) noexcept;
[[nodiscard]] bool is_allowed_magisk_download_url(std::string_view url) noexcept;
[[nodiscard]] bool is_allowed_magisk_redirect_url(std::string_view url) noexcept;

// Pure byte-span ZIP CD and APK Signing Block v2 parsers (zero raw pointer arithmetic).
[[nodiscard]] std::expected<ApkZipInspection, std::string> inspect_apk_zip_entries(
    std::span<const uint8_t> apk_bytes);
[[nodiscard]] std::expected<std::vector<std::vector<uint8_t>>, std::string>
    parse_apk_signing_block_v2_certs(std::span<const uint8_t> apk_bytes, uint64_t cd_offset);
// Structural APK Signing Block v2 leaf-certificate extraction ONLY (does NOT perform
// cryptographic v2 signature verification). MUST be paired with pinned full-file SHA-256
// (`verify_magisk_apk_against_tuple`) or an external cryptographic verifier
// (`apksigner` / `verify_release.py`) before trusting any extracted certificate.
[[nodiscard]] std::expected<std::vector<std::vector<uint8_t>>, std::string>
    extract_apk_v2_signer_certs(std::span<const uint8_t> apk_bytes);

// Structural APK Signing Block v2 leaf-certificate extraction and full-file SHA-256 hashing
// ONLY (does NOT perform cryptographic v2 signature verification). MUST be paired with pinned
// full-file SHA-256 (`verify_magisk_apk_against_tuple`) or an external cryptographic verifier
// (`apksigner` / `verify_release.py`).
[[nodiscard]] std::expected<ApkV2VerifyResult, std::string> verify_apk_v2_and_sha256(
    const std::filesystem::path& apk_path,
    uint64_t max_bytes = kMaxMagiskApkBytes);
[[nodiscard]] std::expected<void, std::string> verify_magisk_apk_against_tuple(
    const std::filesystem::path& apk_path,
    const RootTupleEntry& entry,
    bool require_x86_64_elfs = true);
[[nodiscard]] std::expected<std::filesystem::path, std::string> download_verified_magisk_apk(
    const RootTupleEntry& entry,
    const std::filesystem::path& cache_dir,
    const std::atomic<bool>& cancel_flag,
    std::function<void(uint64_t done, uint64_t total)> progress_cb = {});

namespace detail {

// Owns an exclusive temp-file handle (dwShareMode = 0) and guarantees CloseHandle
// completes before DeleteFileW on every scope exit unless keep() is called.
class ScopedTempFile {
public:
    ScopedTempFile() = default;
    ~ScopedTempFile() noexcept;

    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;
    ScopedTempFile(ScopedTempFile&& other) noexcept;
    ScopedTempFile& operator=(ScopedTempFile&& other) noexcept;

    [[nodiscard]] static std::expected<ScopedTempFile, std::string> create_exclusive(
        const std::filesystem::path& path);

    [[nodiscard]] bool is_open() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] void* native_handle() const noexcept { return handle_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    void close_handle() noexcept;
    void keep() noexcept { keep_ = true; }

private:
    std::filesystem::path path_;
    void* handle_ = nullptr;
    bool keep_ = false;
};

} // namespace detail

} // namespace qiv::app

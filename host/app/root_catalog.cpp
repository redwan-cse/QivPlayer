// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/root_catalog.hpp"

#include "app/map_geo_client.hpp"
#include "app/root_status_contract.hpp"

#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qiv::app {

namespace {

constexpr std::string_view kMagiskDownloadPrefix =
    "https://github.com/topjohnwu/Magisk/releases/download/";
constexpr std::string_view kApkSigBlockMagic = "APK Sig Block 42";

constexpr uint32_t kZipLocalEocdSig = 0x06054b50u;
constexpr uint32_t kZip64EocdLocatorSig = 0x07064b50u;
constexpr uint32_t kZipCentralDirSig = 0x02014b50u;
constexpr uint32_t kApkSigBlockV2Id = 0x7109871au;

constexpr uint64_t kZipEocdMinBytes = 22ULL;
constexpr uint64_t kZipMaxCommentBytes = 65535ULL;
constexpr uint64_t kZipCdFixedBytes = 46ULL;
constexpr uint64_t kApkSigBlockMinBytes = 32ULL;
constexpr uint64_t kApkSigBlockTailFieldsBytes = 24ULL; // uint64 size + 16-byte magic
constexpr uint64_t kMaxUrlBytes = 2048ULL;
constexpr size_t kMaxV2Signers = 64u;
constexpr uint64_t kMaxDerCertBytes = 1ULL << 20;
constexpr int kMaxRedirects = 3;
constexpr size_t kDownloadChunkBytes = 65536u;
constexpr DWORD kMaxFileReadChunkBytes = 1024u * 1024u;

constexpr std::array<std::string_view, 7> kRequiredX86_64MagiskElfs = {
    "lib/x86_64/libbootctl.so",
    "lib/x86_64/libbusybox.so",
    "lib/x86_64/libinit-ld.so",
    "lib/x86_64/libmagisk.so",
    "lib/x86_64/libmagiskboot.so",
    "lib/x86_64/libmagiskinit.so",
    "lib/x86_64/libmagiskpolicy.so",
};

constexpr std::array<std::string_view, 3> kAllowedRedirectHosts = {
    "github.com",
    "objects.githubusercontent.com",
    "release-assets.githubusercontent.com",
};

struct UniqueHandle {
    HANDLE value = INVALID_HANDLE_VALUE;

    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : value(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : value(other.value) {
        other.value = INVALID_HANDLE_VALUE;
    }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            value = other.value;
            other.value = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return value != nullptr && value != INVALID_HANDLE_VALUE;
    }

    void reset() noexcept {
        if (valid()) {
            (void)CloseHandle(value);
            value = INVALID_HANDLE_VALUE;
        }
    }
};

struct WinHttpGuard {
    HINTERNET h = nullptr;

    WinHttpGuard() = default;
    explicit WinHttpGuard(HINTERNET handle) noexcept : h(handle) {}
    ~WinHttpGuard() {
        if (h != nullptr) {
            (void)WinHttpCloseHandle(h);
        }
    }

    WinHttpGuard(const WinHttpGuard&) = delete;
    WinHttpGuard& operator=(const WinHttpGuard&) = delete;
};

struct BCryptAlgGuard {
    BCRYPT_ALG_HANDLE h = nullptr;

    ~BCryptAlgGuard() {
        if (h != nullptr) {
            (void)BCryptCloseAlgorithmProvider(h, 0u);
        }
    }

    BCryptAlgGuard() = default;
    BCryptAlgGuard(const BCryptAlgGuard&) = delete;
    BCryptAlgGuard& operator=(const BCryptAlgGuard&) = delete;
};

struct BCryptHashGuard {
    BCRYPT_HASH_HANDLE h = nullptr;

    ~BCryptHashGuard() {
        if (h != nullptr) {
            (void)BCryptDestroyHash(h);
        }
    }

    BCryptHashGuard() = default;
    BCryptHashGuard(const BCryptHashGuard&) = delete;
    BCryptHashGuard& operator=(const BCryptHashGuard&) = delete;
};

[[nodiscard]] bool has_safe_ascii_url_chars(std::string_view url) noexcept {
    if (url.empty() || url.size() > kMaxUrlBytes) {
        return false;
    }
    for (const char ch : url) {
        const auto u = static_cast<unsigned char>(ch);
        if (u < 0x21u || u > 0x7Eu) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_safe_release_segment_char(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') ||
           ch == '.' || ch == '_' || ch == '+' || ch == '-';
}

[[nodiscard]] bool is_safe_release_segment(std::string_view seg) noexcept {
    if (seg.empty() || seg == "." || seg == ".." || seg.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char ch : seg) {
        if (!is_safe_release_segment_char(ch)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] char to_lower_ascii_char(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

[[nodiscard]] bool contains_encoded_token_ci(std::string_view sv, std::string_view lower_hex_pair) noexcept {
    if (lower_hex_pair.size() != 2u || sv.size() < 3u) {
        return false;
    }
    for (size_t i = 0u; i + 2u < sv.size(); ++i) {
        if (sv[i] == '%' &&
            to_lower_ascii_char(sv[i + 1u]) == lower_hex_pair[0] &&
            to_lower_ascii_char(sv[i + 2u]) == lower_hex_pair[1]) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool constant_time_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    uint8_t diff = 0u;
    for (size_t i = 0u; i < a.size(); ++i) {
        diff |= static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i]);
    }
    return diff == 0u;
}

[[nodiscard]] bool slice_checked(
    std::span<const uint8_t> buf,
    uint64_t offset,
    uint64_t len,
    std::span<const uint8_t>& out) noexcept {
    const uint64_t buf_size = static_cast<uint64_t>(buf.size());
    if (offset > buf_size || len > buf_size - offset) {
        return false;
    }
    out = buf.subspan(static_cast<size_t>(offset), static_cast<size_t>(len));
    return true;
}

[[nodiscard]] bool read_u16_le(
    std::span<const uint8_t> buf,
    uint64_t offset,
    uint16_t& out) noexcept {
    std::span<const uint8_t> s;
    if (!slice_checked(buf, offset, 2ULL, s)) {
        return false;
    }
    out = static_cast<uint16_t>(
        static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8));
    return true;
}

[[nodiscard]] bool read_u32_le(
    std::span<const uint8_t> buf,
    uint64_t offset,
    uint32_t& out) noexcept {
    std::span<const uint8_t> s;
    if (!slice_checked(buf, offset, 4ULL, s)) {
        return false;
    }
    out = static_cast<uint32_t>(s[0]) |
          (static_cast<uint32_t>(s[1]) << 8) |
          (static_cast<uint32_t>(s[2]) << 16) |
          (static_cast<uint32_t>(s[3]) << 24);
    return true;
}

[[nodiscard]] bool read_u64_le(
    std::span<const uint8_t> buf,
    uint64_t offset,
    uint64_t& out) noexcept {
    std::span<const uint8_t> s;
    if (!slice_checked(buf, offset, 8ULL, s)) {
        return false;
    }
    uint64_t val = 0ULL;
    for (size_t i = 0u; i < 8u; ++i) {
        val |= static_cast<uint64_t>(s[i]) << (i * 8u);
    }
    out = val;
    return true;
}

[[nodiscard]] bool read_u32_prefixed(
    std::span<const uint8_t> buf,
    uint64_t& cursor,
    uint64_t end,
    std::span<const uint8_t>& out) noexcept {
    if (cursor > end || end - cursor < 4ULL) {
        return false;
    }
    uint32_t len = 0u;
    if (!read_u32_le(buf, cursor, len)) {
        return false;
    }
    const uint64_t payload_start = cursor + 4ULL;
    const uint64_t len64 = static_cast<uint64_t>(len);
    if (len64 > end - payload_start) {
        return false;
    }
    if (!slice_checked(buf, payload_start, len64, out)) {
        return false;
    }
    cursor = payload_start + len64;
    return true;
}

[[nodiscard]] std::expected<std::string, std::string> sha256_bytes_hex(
    std::span<const uint8_t> data) {
    BCryptAlgGuard alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) != 0) {
        return std::unexpected("BCryptOpenAlgorithmProvider(SHA256) failed");
    }
    BCryptHashGuard hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0u, nullptr, 0u, 0u) != 0) {
        return std::unexpected("BCryptCreateHash(SHA256) failed");
    }

    size_t offset = 0u;
    while (offset < data.size()) {
        const size_t remaining = data.size() - offset;
        const auto chunk = static_cast<ULONG>(std::min<size_t>(remaining, kMaxFileReadChunkBytes));
        const auto slice = data.subspan(offset, static_cast<size_t>(chunk));
        if (BCryptHashData(
                hash.h,
                const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(slice.data())),
                chunk,
                0u) != 0) {
            return std::unexpected("BCryptHashData(SHA256) failed");
        }
        offset += static_cast<size_t>(chunk);
    }

    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.h, digest.data(), static_cast<ULONG>(digest.size()), 0u) != 0) {
        return std::unexpected("BCryptFinishHash(SHA256) failed");
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64u);
    for (const uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> generate_random_nonce_hex() {
    uint64_t nonce = 0ULL;
    const NTSTATUS st = BCryptGenRandom(
        nullptr,
        reinterpret_cast<PUCHAR>(&nonce),
        static_cast<ULONG>(sizeof(nonce)),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st != 0) {
        return std::unexpected("BCryptGenRandom failed creating temporary download nonce");
    }
    char buf[17]{};
    (void)std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(nonce));
    return std::string(buf, 16u);
}

[[nodiscard]] std::wstring ascii_to_wide(std::string_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (const char ch : sv) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    return out;
}

[[nodiscard]] std::expected<std::string, std::string> wide_ascii_to_string(
    std::wstring_view wsv) {
    std::string out;
    out.reserve(wsv.size());
    for (const wchar_t wc : wsv) {
        if (wc < 0x21 || wc > 0x7E) {
            return std::unexpected("HTTP redirect Location header contains non-ASCII or control character");
        }
        out.push_back(static_cast<char>(wc));
    }
    return out;
}

[[nodiscard]] std::expected<uint64_t, std::string> parse_decimal_u64_strict(
    std::wstring_view wsv) {
    if (wsv.empty() || wsv.size() > 20u) {
        return std::unexpected("Invalid HTTP Content-Length header");
    }
    std::string ascii;
    ascii.reserve(wsv.size());
    for (const wchar_t wc : wsv) {
        if (wc < L'0' || wc > L'9') {
            return std::unexpected("Non-numeric HTTP Content-Length header");
        }
        ascii.push_back(static_cast<char>(wc));
    }
    uint64_t val = 0ULL;
    const auto [ptr, ec] = std::from_chars(ascii.data(), ascii.data() + ascii.size(), val, 10);
    if (ec != std::errc{} || ptr != ascii.data() + ascii.size()) {
        return std::unexpected("Overflow in HTTP Content-Length header");
    }
    return val;
}

[[nodiscard]] std::expected<std::vector<uint8_t>, std::string> read_regular_non_reparse_file(
    const std::filesystem::path& path,
    uint64_t max_bytes) {
    if (max_bytes == 0ULL) {
        return std::unexpected("Invalid zero max_bytes limit for APK verification");
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected("APK path could not be accessed");
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected("APK path rejected as directory or reparse point");
    }

    UniqueHandle h(CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr));
    if (!h.valid()) {
        return std::unexpected("Failed opening APK file for verification");
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h.value, &info) == FALSE) {
        return std::unexpected("Failed querying APK handle information");
    }
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected("APK handle rejected as directory or reparse point");
    }

    const uint64_t file_size =
        (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
    if (file_size == 0ULL) {
        return std::unexpected("APK file is empty");
    }
    if (file_size > max_bytes) {
        return std::unexpected("APK file exceeds maximum allowed size");
    }

    std::vector<uint8_t> bytes(static_cast<size_t>(file_size));
    size_t offset = 0u;
    const auto span_all = std::span<uint8_t>(bytes);
    while (offset < bytes.size()) {
        const size_t remaining = bytes.size() - offset;
        const auto to_read = static_cast<DWORD>(std::min<size_t>(remaining, kMaxFileReadChunkBytes));
        DWORD got = 0u;
        const auto dst = span_all.subspan(offset, static_cast<size_t>(to_read));
        if (ReadFile(h.value, dst.data(), to_read, &got, nullptr) == FALSE || got == 0u) {
            return std::unexpected("Failed reading full APK file bytes");
        }
        offset += static_cast<size_t>(got);
    }

    // Confirm EOF so a concurrent writer cannot append bytes beyond max_bytes.
    uint8_t probe = 0u;
    DWORD probe_got = 0u;
    if (ReadFile(h.value, &probe, 1u, &probe_got, nullptr) == FALSE || probe_got != 0u) {
        return std::unexpected("APK file size changed during verification read");
    }
    return bytes;
}

[[nodiscard]] std::expected<void, std::string> ensure_non_reparse_cache_dir(
    const std::filesystem::path& cache_dir) {
    if (cache_dir.empty()) {
        return std::unexpected("Cache directory path is empty");
    }

    // Verify existing cache_dir or existing ancestors up to the root are not reparse points.
    std::filesystem::path cur = cache_dir;
    for (;;) {
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                return std::unexpected("Failed inspecting cache directory attributes");
            }
        } else {
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                return std::unexpected("Cache directory or ancestor rejected as reparse point");
            }
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                return std::unexpected("Cache directory path is not a directory");
            }
            break;
        }
        const auto parent = cur.parent_path();
        if (parent.empty() || parent == cur) {
            break;
        }
        cur = parent;
    }

    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    if (ec) {
        return std::unexpected("Failed creating cache directory");
    }

    const DWORD final_attrs = GetFileAttributesW(cache_dir.c_str());
    if (final_attrs == INVALID_FILE_ATTRIBUTES ||
        (final_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
        (final_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return std::unexpected("Cache directory rejected as invalid or reparse point");
    }
    return {};
}

[[nodiscard]] std::expected<std::string, std::string> query_location_header(HINTERNET req) {
    DWORD loc_bytes = 0u;
    (void)WinHttpQueryHeaders(
        req,
        WINHTTP_QUERY_LOCATION,
        WINHTTP_HEADER_NAME_BY_INDEX,
        WINHTTP_NO_OUTPUT_BUFFER,
        &loc_bytes,
        WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return std::unexpected("HTTP redirect missing Location header");
    }
    constexpr DWORD kMaxLocBytes = static_cast<DWORD>((kMaxUrlBytes + 1ULL) * sizeof(wchar_t));
    if (loc_bytes < sizeof(wchar_t) || loc_bytes > kMaxLocBytes || (loc_bytes % sizeof(wchar_t)) != 0u) {
        return std::unexpected("HTTP redirect Location header length out of bounds");
    }
    std::wstring buf(loc_bytes / sizeof(wchar_t), L'\0');
    if (WinHttpQueryHeaders(
            req,
            WINHTTP_QUERY_LOCATION,
            WINHTTP_HEADER_NAME_BY_INDEX,
            buf.data(),
            &loc_bytes,
            WINHTTP_NO_HEADER_INDEX) == FALSE) {
        return std::unexpected("Failed reading HTTP redirect Location header");
    }
    size_t wchar_len = static_cast<size_t>(loc_bytes / sizeof(wchar_t));
    while (wchar_len > 0u && buf[wchar_len - 1u] == L'\0') {
        --wchar_len;
    }
    return wide_ascii_to_string(std::wstring_view(buf.data(), wchar_len));
}

[[nodiscard]] std::expected<bool, std::string> query_optional_content_length(
    HINTERNET req,
    uint64_t& out_length) {
    wchar_t len_buf[32]{};
    DWORD len_bytes = sizeof(len_buf);
    if (WinHttpQueryHeaders(
            req,
            WINHTTP_QUERY_CONTENT_LENGTH,
            WINHTTP_HEADER_NAME_BY_INDEX,
            len_buf,
            &len_bytes,
            WINHTTP_NO_HEADER_INDEX) == FALSE) {
        if (GetLastError() == ERROR_WINHTTP_HEADER_NOT_FOUND) {
            out_length = 0ULL;
            return false;
        }
        return std::unexpected("Failed reading HTTP Content-Length header");
    }
    size_t wchar_len = static_cast<size_t>(len_bytes / sizeof(wchar_t));
    while (wchar_len > 0u && len_buf[wchar_len - 1u] == L'\0') {
        --wchar_len;
    }
    auto parsed = parse_decimal_u64_strict(std::wstring_view(len_buf, wchar_len));
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    out_length = *parsed;
    return true;
}

[[nodiscard]] std::expected<void, std::string> write_all_bytes(
    HANDLE file_handle,
    std::span<const uint8_t> data) {
    size_t offset = 0u;
    while (offset < data.size()) {
        const size_t remaining = data.size() - offset;
        const auto chunk = static_cast<DWORD>(std::min<size_t>(remaining, kMaxFileReadChunkBytes));
        const auto slice = data.subspan(offset, static_cast<size_t>(chunk));
        DWORD written = 0u;
        if (WriteFile(file_handle, slice.data(), chunk, &written, nullptr) == FALSE || written == 0u) {
            return std::unexpected("Failed writing downloaded APK bytes to temporary file");
        }
        offset += static_cast<size_t>(written);
    }
    return {};
}

[[nodiscard]] std::expected<std::pair<std::wstring, std::wstring>, std::string> split_https_host_and_target(
    std::string_view url) {
    constexpr std::string_view kScheme = "https://";
    if (!url.starts_with(kScheme)) {
        return std::unexpected("Download URL must use https://");
    }
    const std::string_view rest = url.substr(kScheme.size());
    const size_t slash = rest.find('/');
    if (slash == std::string_view::npos || slash == 0u) {
        return std::unexpected("Malformed HTTPS URL");
    }
    return std::make_pair(ascii_to_wide(rest.substr(0u, slash)), ascii_to_wide(rest.substr(slash)));
}

[[nodiscard]] std::expected<void, std::string> validate_tuple_metadata(
    const RootTupleEntry& entry,
    bool require_url) {
    if (require_url || !entry.magisk_url.empty()) {
        if (!is_allowed_magisk_download_url(entry.magisk_url)) {
            return std::unexpected("Disallowed Magisk download URL");
        }
    }
    if (!is_valid_sha256_hex(entry.magisk_apk_sha256)) {
        return std::unexpected("Invalid expected Magisk APK SHA-256 digest");
    }
    if (!is_valid_sha256_hex(entry.magisk_signer_sha256)) {
        return std::unexpected("Invalid expected Magisk signer SHA-256 digest");
    }
    if (entry.magisk_expected_bytes > kMaxMagiskApkBytes) {
        return std::unexpected("Expected Magisk APK byte size exceeds 32 MiB cap");
    }
    return {};
}

} // namespace

namespace detail {

ScopedTempFile::~ScopedTempFile() noexcept {
    close_handle();
    if (!keep_ && !path_.empty()) {
        (void)DeleteFileW(path_.c_str());
    }
}

ScopedTempFile::ScopedTempFile(ScopedTempFile&& other) noexcept
    : path_(std::move(other.path_)),
      handle_(other.handle_),
      keep_(other.keep_) {
    other.path_.clear();
    other.handle_ = nullptr;
    other.keep_ = true;
}

ScopedTempFile& ScopedTempFile::operator=(ScopedTempFile&& other) noexcept {
    if (this != &other) {
        close_handle();
        if (!keep_ && !path_.empty()) {
            (void)DeleteFileW(path_.c_str());
        }
        path_ = std::move(other.path_);
        handle_ = other.handle_;
        keep_ = other.keep_;
        other.path_.clear();
        other.handle_ = nullptr;
        other.keep_ = true;
    }
    return *this;
}

std::expected<ScopedTempFile, std::string> ScopedTempFile::create_exclusive(
    const std::filesystem::path& path) {
    if (path.empty()) {
        return std::unexpected("Temporary download file path is empty");
    }
    HANDLE raw = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0u,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
        nullptr);
    if (raw == nullptr || raw == INVALID_HANDLE_VALUE) {
        return std::unexpected("Failed creating temporary Magisk download file");
    }
    ScopedTempFile out;
    out.path_ = path;
    out.handle_ = raw;
    out.keep_ = false;
    return out;
}

void ScopedTempFile::close_handle() noexcept {
    if (handle_ != nullptr) {
        (void)CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
}

} // namespace detail

std::span<const RootTupleEntry> builtin_approved_root_catalog() noexcept {
    static const std::array<RootTupleEntry, 1> kApproved = {
        RootTupleEntry{
            .tuple_id = "qivplayer-aosp16-7b8-x86_64-magisk31.1-qivroot0.1.1",
            .host_commit = "4f75169",
            .abi = "x86_64",
            .system_sha256 = "5fd5fbf0a86bbae8930785d2c59b7bcca01b0dae11f437a71371fd137a06ea52",
            .vendor_sha256 = "36a3e1de5d28f5521baff16f70ebc8118fe88e7e57f8aee384083c4ba0d573bd",
            .pristine_ramdisk_sha256 = "fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53",
            .kernel_sha256 = "32767c092d8669f25e4b282e870ddc7f41986b3deaeb50b868d0e6b7215b5399",
            .userdata_template_sha256 = "cddf1e0e6484caf1fe5346355b6794b5aacebb1d9ae162fddc8a0b4e13294ed1",
            .derived_ramdisk_sha256 = "71c937dd238946d95cd3178dc7e825bdff9dd928a986ae38e08f611150a57754",
            .qivroot_apk_sha256 = "4a54a95a35d4c3158feaf56d4125b8a5551a013a482c1911ba36d02ad8516576",
            .qivroot_signer_sha256 = "46e3194ec1843cafa78b27b4b0f35fbb2f3c7afbdee8e5668846c8b909e83be8",
            .magisk_version = "31.1",
            .magisk_version_code = 31100u,
            .magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk",
            .magisk_apk_sha256 = "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7",
            .magisk_signer_sha256 = "b4cb83b4dad99f997dbe872f013aa16c14eec41d167021f371f7e1330f273ee6",
            .magisk_expected_bytes = 10679283ULL,
        },
    };
    return kApproved;
}

const RootTupleEntry* find_approved_root_tuple_by_id(std::string_view tuple_id) noexcept {
    if (tuple_id.empty()) {
        return nullptr;
    }
    for (const auto& entry : builtin_approved_root_catalog()) {
        if (entry.tuple_id == tuple_id) {
            return &entry;
        }
    }
    return nullptr;
}

const RootTupleEntry* find_approved_root_tuple_for_hashes(
    std::string_view kernel_sha256,
    std::string_view system_sha256,
    std::string_view vendor_sha256,
    std::string_view ramdisk_sha256,
    std::string_view userdata_template_sha256) noexcept {
    if (!is_valid_sha256_hex(kernel_sha256) ||
        !is_valid_sha256_hex(system_sha256) ||
        !is_valid_sha256_hex(vendor_sha256) ||
        !is_valid_sha256_hex(ramdisk_sha256) ||
        !is_valid_sha256_hex(userdata_template_sha256)) {
        return nullptr;
    }
    for (const auto& entry : builtin_approved_root_catalog()) {
        if (constant_time_equal(entry.kernel_sha256, kernel_sha256) &&
            constant_time_equal(entry.system_sha256, system_sha256) &&
            constant_time_equal(entry.vendor_sha256, vendor_sha256) &&
            constant_time_equal(entry.derived_ramdisk_sha256, ramdisk_sha256) &&
            constant_time_equal(entry.userdata_template_sha256, userdata_template_sha256)) {
            return &entry;
        }
    }
    return nullptr;
}

bool is_allowed_magisk_download_url(std::string_view url) noexcept {
    if (!has_safe_ascii_url_chars(url) || !url.starts_with(kMagiskDownloadPrefix)) {
        return false;
    }
    if (url.find('?') != std::string_view::npos ||
        url.find('#') != std::string_view::npos ||
        url.find('\\') != std::string_view::npos ||
        url.find('@') != std::string_view::npos ||
        url.find('%') != std::string_view::npos ||
        url.find("..") != std::string_view::npos) {
        return false;
    }
    const std::string_view tail = url.substr(kMagiskDownloadPrefix.size());
    const size_t slash = tail.find('/');
    if (slash == std::string_view::npos || tail.find('/', slash + 1u) != std::string_view::npos) {
        return false;
    }
    const std::string_view tag = tail.substr(0u, slash);
    const std::string_view filename = tail.substr(slash + 1u);
    if (!is_safe_release_segment(tag) || !is_safe_release_segment(filename)) {
        return false;
    }
    return filename.size() > 4u && filename.ends_with(".apk");
}

bool is_allowed_magisk_redirect_url(std::string_view url) noexcept {
    constexpr std::string_view kScheme = "https://";
    if (!has_safe_ascii_url_chars(url) || !url.starts_with(kScheme)) {
        return false;
    }
    if (url.find('#') != std::string_view::npos ||
        url.find('@') != std::string_view::npos ||
        url.find('\\') != std::string_view::npos ||
        url.find("..") != std::string_view::npos ||
        contains_encoded_token_ci(url, "00") ||
        contains_encoded_token_ci(url, "0a") ||
        contains_encoded_token_ci(url, "0d")) {
        return false;
    }

    const std::string_view rest = url.substr(kScheme.size());
    const size_t slash = rest.find('/');
    if (slash == std::string_view::npos || slash == 0u) {
        return false;
    }
    const std::string_view host = rest.substr(0u, slash);
    if (host.find(':') != std::string_view::npos) {
        return false;
    }
    const bool host_ok = std::any_of(
        kAllowedRedirectHosts.begin(),
        kAllowedRedirectHosts.end(),
        [host](std::string_view allowed) noexcept { return host == allowed; });
    if (!host_ok) {
        return false;
    }

    const std::string_view path_and_query = rest.substr(slash);
    const size_t q = path_and_query.find('?');
    const std::string_view path =
        (q == std::string_view::npos) ? path_and_query : path_and_query.substr(0u, q);
    if (path.size() < 2u || path.front() != '/') {
        return false;
    }
    if (path.find("/./") != std::string_view::npos ||
        path.ends_with("/.") ||
        contains_encoded_token_ci(path, "2e") ||
        contains_encoded_token_ci(path, "2f") ||
        contains_encoded_token_ci(path, "5c")) {
        return false;
    }
    return true;
}

std::expected<ApkZipInspection, std::string> inspect_apk_zip_entries(
    std::span<const uint8_t> apk_bytes) {
    const uint64_t total_size = static_cast<uint64_t>(apk_bytes.size());
    if (total_size < kZipEocdMinBytes) {
        return std::unexpected("APK is smaller than minimum ZIP EOCD size");
    }

    const uint64_t max_back = kZipEocdMinBytes + kZipMaxCommentBytes;
    const uint64_t search_floor = (total_size > max_back) ? (total_size - max_back) : 0ULL;
    uint64_t eocd_offset = 0ULL;
    bool found_eocd = false;

    uint64_t off = total_size - kZipEocdMinBytes;
    for (;;) {
        uint32_t sig = 0u;
        if (read_u32_le(apk_bytes, off, sig) && sig == kZipLocalEocdSig) {
            uint16_t comment_len = 0u;
            if (read_u16_le(apk_bytes, off + 20ULL, comment_len) &&
                (total_size - kZipEocdMinBytes - off) == static_cast<uint64_t>(comment_len)) {
                if (found_eocd) {
                    return std::unexpected(
                        "Ambiguous ZIP archive: multiple EOCD records match file tail");
                }
                eocd_offset = off;
                found_eocd = true;
            }
        }
        if (off == search_floor) {
            break;
        }
        --off;
    }

    if (!found_eocd) {
        return std::unexpected("ZIP End of Central Directory record not found");
    }

    // Reject any inner EOCD signature smuggled inside the trailing ZIP comment.
    const uint64_t comment_start = eocd_offset + kZipEocdMinBytes;
    if (total_size - comment_start >= 4ULL) {
        const uint64_t scan_end = total_size - 4ULL;
        for (uint64_t cpos = comment_start; cpos <= scan_end; ++cpos) {
            uint32_t inner_sig = 0u;
            if (read_u32_le(apk_bytes, cpos, inner_sig) && inner_sig == kZipLocalEocdSig) {
                return std::unexpected(
                    "Ambiguous ZIP archive: EOCD signature found inside ZIP comment");
            }
        }
    }

    // Reject ZIP64 EOCD locator immediately preceding classic EOCD.
    if (eocd_offset >= 20ULL) {
        uint32_t loc_sig = 0u;
        if (read_u32_le(apk_bytes, eocd_offset - 20ULL, loc_sig) && loc_sig == kZip64EocdLocatorSig) {
            return std::unexpected("ZIP64 APK format is rejected");
        }
    }

    uint16_t disk_num = 0u;
    uint16_t cd_disk = 0u;
    uint16_t entries_on_disk = 0u;
    uint16_t entries_total = 0u;
    uint32_t cd_size32 = 0u;
    uint32_t cd_offset32 = 0u;
    if (!read_u16_le(apk_bytes, eocd_offset + 4ULL, disk_num) ||
        !read_u16_le(apk_bytes, eocd_offset + 6ULL, cd_disk) ||
        !read_u16_le(apk_bytes, eocd_offset + 8ULL, entries_on_disk) ||
        !read_u16_le(apk_bytes, eocd_offset + 10ULL, entries_total) ||
        !read_u32_le(apk_bytes, eocd_offset + 12ULL, cd_size32) ||
        !read_u32_le(apk_bytes, eocd_offset + 16ULL, cd_offset32)) {
        return std::unexpected("Failed reading ZIP EOCD fields");
    }

    if (disk_num != 0u || cd_disk != 0u) {
        return std::unexpected("Multi-disk ZIP archives are rejected");
    }
    if (entries_on_disk != entries_total ||
        entries_total == 0xFFFFu ||
        cd_size32 == 0xFFFFFFFFu ||
        cd_offset32 == 0xFFFFFFFFu) {
        return std::unexpected("ZIP64 or inconsistent EOCD counts are rejected");
    }

    const uint64_t cd_offset = static_cast<uint64_t>(cd_offset32);
    const uint64_t cd_size = static_cast<uint64_t>(cd_size32);
    if (cd_offset > eocd_offset || cd_size != eocd_offset - cd_offset) {
        return std::unexpected("ZIP Central Directory offset/size does not abut EOCD");
    }

    uint64_t cursor = cd_offset;
    uint32_t seen_entries = 0u;
    uint8_t required_mask = 0u;

    while (cursor < eocd_offset) {
        if (eocd_offset - cursor < kZipCdFixedBytes) {
            return std::unexpected("Truncated ZIP Central Directory entry");
        }
        uint32_t sig = 0u;
        uint16_t name_len = 0u;
        uint16_t extra_len = 0u;
        uint16_t comment_len = 0u;
        uint32_t local_hdr_offset = 0u;
        if (!read_u32_le(apk_bytes, cursor, sig) || sig != kZipCentralDirSig) {
            return std::unexpected("Invalid ZIP Central Directory entry signature");
        }
        if (!read_u16_le(apk_bytes, cursor + 28ULL, name_len) ||
            !read_u16_le(apk_bytes, cursor + 30ULL, extra_len) ||
            !read_u16_le(apk_bytes, cursor + 32ULL, comment_len) ||
            !read_u32_le(apk_bytes, cursor + 42ULL, local_hdr_offset)) {
            return std::unexpected("Failed reading ZIP Central Directory header");
        }
        if (static_cast<uint64_t>(local_hdr_offset) > cd_offset) {
            return std::unexpected("ZIP Central Directory entry local header offset exceeds CD offset");
        }

        const uint64_t var_len =
            static_cast<uint64_t>(name_len) +
            static_cast<uint64_t>(extra_len) +
            static_cast<uint64_t>(comment_len);
        const uint64_t entry_end_rem = eocd_offset - cursor - kZipCdFixedBytes;
        if (var_len > entry_end_rem) {
            return std::unexpected("ZIP Central Directory variable fields overflow CD bounds");
        }

        std::span<const uint8_t> name_bytes;
        if (!slice_checked(apk_bytes, cursor + kZipCdFixedBytes, static_cast<uint64_t>(name_len), name_bytes)) {
            return std::unexpected("Failed slicing ZIP Central Directory filename");
        }
        const std::string_view entry_name(reinterpret_cast<const char*>(name_bytes.data()), name_bytes.size());
        for (size_t i = 0u; i < kRequiredX86_64MagiskElfs.size(); ++i) {
            if (entry_name == kRequiredX86_64MagiskElfs[i]) {
                const auto bit = static_cast<uint8_t>(1u << i);
                if ((required_mask & bit) != 0u) {
                    return std::unexpected("Duplicate required lib/x86_64 Magisk ELF entry in ZIP CD");
                }
                required_mask |= bit;
                break;
            }
        }

        cursor += kZipCdFixedBytes + var_len;
        ++seen_entries;
        if (seen_entries > static_cast<uint32_t>(entries_total)) {
            return std::unexpected("ZIP Central Directory contains more entries than declared in EOCD");
        }
    }

    if (cursor != eocd_offset || seen_entries != static_cast<uint32_t>(entries_total)) {
        return std::unexpected("ZIP Central Directory entry count mismatch");
    }

    constexpr uint8_t kAllSevenMask = static_cast<uint8_t>((1u << 7) - 1u);
    return ApkZipInspection{
        cd_offset,
        cd_size,
        eocd_offset,
        required_mask == kAllSevenMask,
    };
}

std::expected<std::vector<std::vector<uint8_t>>, std::string> parse_apk_signing_block_v2_certs(
    std::span<const uint8_t> apk_bytes,
    uint64_t cd_offset) {
    if (cd_offset > static_cast<uint64_t>(apk_bytes.size()) || cd_offset < kApkSigBlockMinBytes) {
        return std::unexpected("APK Signing Block v2 missing or offset out of bounds");
    }

    std::span<const uint8_t> magic_bytes;
    if (!slice_checked(apk_bytes, cd_offset - 16ULL, 16ULL, magic_bytes)) {
        return std::unexpected("Failed reading APK Signing Block magic");
    }
    const std::string_view magic(reinterpret_cast<const char*>(magic_bytes.data()), magic_bytes.size());
    if (magic != kApkSigBlockMagic) {
        return std::unexpected("APK Signing Block 42 magic not found");
    }

    uint64_t size_tail = 0ULL;
    if (!read_u64_le(apk_bytes, cd_offset - kApkSigBlockTailFieldsBytes, size_tail)) {
        return std::unexpected("Failed reading APK Signing Block tail size");
    }
    if (size_tail < kApkSigBlockTailFieldsBytes ||
        size_tail > std::numeric_limits<uint64_t>::max() - 8ULL) {
        return std::unexpected("Invalid or overflowing APK Signing Block tail size");
    }

    const uint64_t block_total = size_tail + 8ULL;
    if (block_total > cd_offset) {
        return std::unexpected("APK Signing Block size exceeds Central Directory offset");
    }
    const uint64_t block_start = cd_offset - block_total;

    uint64_t size_head = 0ULL;
    if (!read_u64_le(apk_bytes, block_start, size_head) || size_head != size_tail) {
        return std::unexpected("APK Signing Block head/tail size mismatch");
    }

    uint64_t pos = block_start + 8ULL;
    const uint64_t pairs_end = cd_offset - kApkSigBlockTailFieldsBytes;
    bool found_v2 = false;
    std::span<const uint8_t> v2_value;

    while (pos < pairs_end) {
        if (pairs_end - pos < 8ULL) {
            return std::unexpected("Truncated APK Signing Block pair length");
        }
        uint64_t pair_len = 0ULL;
        if (!read_u64_le(apk_bytes, pos, pair_len)) {
            return std::unexpected("Failed reading APK Signing Block pair length");
        }
        const uint64_t id_start = pos + 8ULL;
        if (pair_len < 4ULL || pair_len > pairs_end - id_start) {
            return std::unexpected("Invalid or overflowing APK Signing Block pair length");
        }
        uint32_t id = 0u;
        if (!read_u32_le(apk_bytes, id_start, id)) {
            return std::unexpected("Failed reading APK Signing Block pair ID");
        }
        const uint64_t value_len = pair_len - 4ULL;
        if (id == kApkSigBlockV2Id) {
            if (found_v2) {
                return std::unexpected("Duplicate APK Signature Scheme v2 block ID rejected");
            }
            if (!slice_checked(apk_bytes, id_start + 4ULL, value_len, v2_value)) {
                return std::unexpected("Failed slicing APK Signature Scheme v2 block value");
            }
            found_v2 = true;
        }
        pos = id_start + pair_len;
    }

    if (pos != pairs_end) {
        return std::unexpected("APK Signing Block pair cursor did not match block boundary");
    }
    if (!found_v2) {
        return std::unexpected("APK Signature Scheme v2 block (0x7109871a) not found");
    }

    const uint64_t v2_end = static_cast<uint64_t>(v2_value.size());
    uint64_t v2_cursor = 0ULL;
    std::span<const uint8_t> signers_buf;
    if (!read_u32_prefixed(v2_value, v2_cursor, v2_end, signers_buf) || v2_cursor != v2_end) {
        return std::unexpected("Malformed APK v2 signers sequence");
    }

    const uint64_t signers_end = static_cast<uint64_t>(signers_buf.size());
    uint64_t signers_cursor = 0ULL;
    std::vector<std::vector<uint8_t>> leaf_certs;

    while (signers_cursor < signers_end) {
        if (leaf_certs.size() >= kMaxV2Signers) {
            return std::unexpected("APK v2 signer count exceeds safety cap");
        }
        std::span<const uint8_t> signer_buf;
        if (!read_u32_prefixed(signers_buf, signers_cursor, signers_end, signer_buf)) {
            return std::unexpected("Truncated or malformed APK v2 signer entry");
        }

        const uint64_t signer_end = static_cast<uint64_t>(signer_buf.size());
        uint64_t signer_cursor = 0ULL;
        std::span<const uint8_t> signed_data_buf;
        if (!read_u32_prefixed(signer_buf, signer_cursor, signer_end, signed_data_buf)) {
            return std::unexpected("Truncated or malformed APK v2 signed_data");
        }
        if (signer_cursor < signer_end) {
            std::span<const uint8_t> signatures_buf;
            std::span<const uint8_t> public_key_buf;
            if (!read_u32_prefixed(signer_buf, signer_cursor, signer_end, signatures_buf) ||
                !read_u32_prefixed(signer_buf, signer_cursor, signer_end, public_key_buf) ||
                signer_cursor != signer_end) {
                return std::unexpected("Trailing or malformed bytes in APK v2 signer envelope");
            }
        }

        const uint64_t sd_end = static_cast<uint64_t>(signed_data_buf.size());
        uint64_t sd_cursor = 0ULL;
        std::span<const uint8_t> digests_buf;
        std::span<const uint8_t> certs_buf;
        if (!read_u32_prefixed(signed_data_buf, sd_cursor, sd_end, digests_buf) ||
            !read_u32_prefixed(signed_data_buf, sd_cursor, sd_end, certs_buf)) {
            return std::unexpected("Truncated or malformed APK v2 signed_data fields");
        }
        if (sd_cursor < sd_end) {
            std::span<const uint8_t> additional_attrs_buf;
            if (!read_u32_prefixed(signed_data_buf, sd_cursor, sd_end, additional_attrs_buf)) {
                return std::unexpected("Trailing or malformed bytes in APK v2 signed_data");
            }
            if (sd_cursor != sd_end) {
                // Standard Android apksig V2SchemeSigner appends a 4-byte reserved zero uint32
                // after additionalAttributes (present in real signed APKs including Magisk v31.1).
                uint32_t reserved_tail = 1u;
                if (sd_end - sd_cursor != 4ULL ||
                    !read_u32_le(signed_data_buf, sd_cursor, reserved_tail) ||
                    reserved_tail != 0u) {
                    return std::unexpected("Trailing or malformed bytes in APK v2 signed_data");
                }
            }
        }

        const uint64_t certs_end = static_cast<uint64_t>(certs_buf.size());
        uint64_t certs_cursor = 0ULL;
        bool got_leaf = false;
        std::vector<uint8_t> leaf_cert;
        while (certs_cursor < certs_end) {
            std::span<const uint8_t> cert_buf;
            if (!read_u32_prefixed(certs_buf, certs_cursor, certs_end, cert_buf)) {
                return std::unexpected("Truncated or malformed APK v2 certificate entry");
            }
            if (cert_buf.empty() || static_cast<uint64_t>(cert_buf.size()) > kMaxDerCertBytes) {
                return std::unexpected("APK v2 DER certificate size is invalid");
            }
            if (!got_leaf) {
                leaf_cert.assign(cert_buf.begin(), cert_buf.end());
                got_leaf = true;
            }
        }
        if (!got_leaf || certs_cursor != certs_end) {
            return std::unexpected("APK v2 signer has no X.509 certificate");
        }
        leaf_certs.push_back(std::move(leaf_cert));
    }

    if (leaf_certs.empty() || signers_cursor != signers_end) {
        return std::unexpected("APK v2 signing block contains no valid signers");
    }
    return leaf_certs;
}

std::expected<std::vector<std::vector<uint8_t>>, std::string> extract_apk_v2_signer_certs(
    std::span<const uint8_t> apk_bytes) {
    auto zip_info = inspect_apk_zip_entries(apk_bytes);
    if (!zip_info.has_value()) {
        return std::unexpected(zip_info.error());
    }
    return parse_apk_signing_block_v2_certs(apk_bytes, zip_info->cd_offset);
}

std::expected<ApkV2VerifyResult, std::string> verify_apk_v2_and_sha256(
    const std::filesystem::path& apk_path,
    uint64_t max_bytes) {
    auto bytes = read_regular_non_reparse_file(apk_path, max_bytes);
    if (!bytes.has_value()) {
        return std::unexpected(bytes.error());
    }

    const std::span<const uint8_t> span_all(*bytes);
    auto zip_info = inspect_apk_zip_entries(span_all);
    if (!zip_info.has_value()) {
        return std::unexpected(zip_info.error());
    }

    auto certs = parse_apk_signing_block_v2_certs(span_all, zip_info->cd_offset);
    if (!certs.has_value()) {
        return std::unexpected(certs.error());
    }

    auto file_sha = sha256_bytes_hex(span_all);
    if (!file_sha.has_value()) {
        return std::unexpected(file_sha.error());
    }

    ApkV2VerifyResult result{};
    result.file_size = static_cast<uint64_t>(bytes->size());
    result.file_sha256 = std::move(*file_sha);
    result.has_x86_64_magisk_elfs = zip_info->has_x86_64_magisk_elfs;
    result.v2_signer_cert_sha256s.reserve(certs->size());

    for (const auto& cert : *certs) {
        auto cert_sha = sha256_bytes_hex(cert);
        if (!cert_sha.has_value()) {
            return std::unexpected(cert_sha.error());
        }
        result.v2_signer_cert_sha256s.push_back(std::move(*cert_sha));
    }
    return result;
}

std::expected<void, std::string> verify_magisk_apk_against_tuple(
    const std::filesystem::path& apk_path,
    const RootTupleEntry& entry,
    bool require_x86_64_elfs) {
    if (auto meta = validate_tuple_metadata(entry, false); !meta.has_value()) {
        return std::unexpected(meta.error());
    }

    auto verified = verify_apk_v2_and_sha256(apk_path, kMaxMagiskApkBytes);
    if (!verified.has_value()) {
        return std::unexpected(verified.error());
    }

    if (entry.magisk_expected_bytes > 0ULL && verified->file_size != entry.magisk_expected_bytes) {
        return std::unexpected("Magisk APK byte size mismatch");
    }
    if (!constant_time_equal(verified->file_sha256, entry.magisk_apk_sha256)) {
        return std::unexpected("Magisk APK SHA-256 mismatch");
    }
    if (verified->v2_signer_cert_sha256s.size() != 1u) {
        return std::unexpected("Magisk APK single exact signer required");
    }
    if (!constant_time_equal(verified->v2_signer_cert_sha256s[0], entry.magisk_signer_sha256)) {
        return std::unexpected("Magisk APK signer mismatch");
    }
    if (require_x86_64_elfs && !verified->has_x86_64_magisk_elfs) {
        return std::unexpected("Magisk APK is missing required lib/x86_64 ELF entries");
    }
    return {};
}

std::expected<std::filesystem::path, std::string> download_verified_magisk_apk(
    const RootTupleEntry& entry,
    const std::filesystem::path& cache_dir,
    const std::atomic<bool>& cancel_flag,
    std::function<void(uint64_t done, uint64_t total)> progress_cb) {
    const auto on_progress = std::move(progress_cb);
    if (cancel_flag.load(std::memory_order_acquire)) {
        return std::unexpected("Magisk download cancelled");
    }
    if (auto meta = validate_tuple_metadata(entry, true); !meta.has_value()) {
        return std::unexpected(meta.error());
    }
    if (auto dir_ok = ensure_non_reparse_cache_dir(cache_dir); !dir_ok.has_value()) {
        return std::unexpected(dir_ok.error());
    }

    std::filesystem::path final_path = cache_dir / (entry.magisk_apk_sha256 + ".apk");
    const DWORD existing_attrs = GetFileAttributesW(final_path.c_str());
    if (existing_attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND) {
            return std::unexpected("Failed inspecting destination cache APK path");
        }
    } else if ((existing_attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected("Destination cache APK path rejected as directory or reparse point");
    }

    auto nonce = generate_random_nonce_hex();
    if (!nonce.has_value()) {
        return std::unexpected(nonce.error());
    }
    const std::filesystem::path tmp_path =
        cache_dir / (entry.magisk_apk_sha256 + "." + *nonce + ".tmp");

    auto tmp_file = detail::ScopedTempFile::create_exclusive(tmp_path);
    if (!tmp_file.has_value()) {
        return std::unexpected(tmp_file.error());
    }

    WinHttpGuard session(WinHttpOpen(
        L"QivPlayer-RootCatalog/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0u));
    if (session.h == nullptr) {
        return std::unexpected("WinHttpOpen failed for Magisk download");
    }
    (void)WinHttpSetTimeouts(session.h, 15000, 15000, 30000, 30000);

    const bool tls_ok = enforce_tls12_or_newer_policy(
        WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2,
        WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3,
        [&](uint32_t mask) noexcept -> bool {
            DWORD flags = static_cast<DWORD>(mask);
            return WinHttpSetOption(
                       session.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &flags, sizeof(flags)) != FALSE;
        });
    if (!tls_ok) {
        return std::unexpected("Failed enforcing TLS 1.2+ protocol policy");
    }

    std::string current_url = entry.magisk_url;
    uint64_t bytes_written = 0ULL;
    uint64_t reported_total = entry.magisk_expected_bytes;
    bool completed = false;

    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected("Magisk download cancelled");
        }
        const bool url_ok = (hop == 0)
            ? is_allowed_magisk_download_url(current_url)
            : is_allowed_magisk_redirect_url(current_url);
        if (!url_ok) {
            return std::unexpected("Refused disallowed Magisk URL or redirect target");
        }

        auto parts = split_https_host_and_target(current_url);
        if (!parts.has_value()) {
            return std::unexpected(parts.error());
        }

        WinHttpGuard connect(WinHttpConnect(
            session.h, parts->first.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0u));
        if (connect.h == nullptr) {
            return std::unexpected("WinHttpConnect failed for Magisk download");
        }

        WinHttpGuard req(WinHttpOpenRequest(
            connect.h,
            L"GET",
            parts->second.c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE));
        if (req.h == nullptr) {
            return std::unexpected("WinHttpOpenRequest failed for Magisk download");
        }

        DWORD disable_redirects = WINHTTP_DISABLE_REDIRECTS;
        if (WinHttpSetOption(
                req.h,
                WINHTTP_OPTION_DISABLE_FEATURE,
                &disable_redirects,
                sizeof(disable_redirects)) == FALSE) {
            return std::unexpected("Failed disabling automatic WinHTTP redirects");
        }

        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected("Magisk download cancelled");
        }

        if (WinHttpSendRequest(
                req.h,
                WINHTTP_NO_ADDITIONAL_HEADERS,
                0u,
                WINHTTP_NO_REQUEST_DATA,
                0u,
                0u,
                0u) == FALSE ||
            WinHttpReceiveResponse(req.h, nullptr) == FALSE) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                return std::unexpected("Magisk download cancelled");
            }
            return std::unexpected("HTTPS request failed while downloading Magisk APK");
        }

        DWORD status_code = 0u;
        DWORD status_size = sizeof(status_code);
        if (WinHttpQueryHeaders(
                req.h,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status_code,
                &status_size,
                WINHTTP_NO_HEADER_INDEX) == FALSE) {
            return std::unexpected("Failed querying HTTP status code");
        }

        if (status_code == 301u || status_code == 302u || status_code == 303u ||
            status_code == 307u || status_code == 308u) {
            if (hop == kMaxRedirects) {
                return std::unexpected("Exceeded maximum HTTP redirect limit (3 hops)");
            }
            auto loc = query_location_header(req.h);
            if (!loc.has_value()) {
                return std::unexpected(loc.error());
            }
            if (!is_allowed_magisk_redirect_url(*loc)) {
                return std::unexpected("Refused non-allowlisted Magisk redirect Location");
            }
            current_url = std::move(*loc);
            continue;
        }

        if (status_code != 200u) {
            return std::unexpected("Unexpected HTTP status " + std::to_string(status_code));
        }

        uint64_t content_length = 0ULL;
        auto has_cl = query_optional_content_length(req.h, content_length);
        if (!has_cl.has_value()) {
            return std::unexpected(has_cl.error());
        }
        if (*has_cl) {
            if (content_length == 0ULL || content_length > kMaxMagiskApkBytes) {
                return std::unexpected("HTTP Content-Length exceeds 32 MiB cap or is zero");
            }
            if (entry.magisk_expected_bytes > 0ULL && content_length != entry.magisk_expected_bytes) {
                return std::unexpected("HTTP Content-Length does not match expected Magisk APK size");
            }
            reported_total = content_length;
        }

        std::vector<uint8_t> chunk_buf(kDownloadChunkBytes);
        for (;;) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                return std::unexpected("Magisk download cancelled");
            }
            DWORD avail = 0u;
            if (WinHttpQueryDataAvailable(req.h, &avail) == FALSE) {
                if (cancel_flag.load(std::memory_order_acquire)) {
                    return std::unexpected("Magisk download cancelled");
                }
                return std::unexpected("WinHttpQueryDataAvailable failed");
            }
            if (avail == 0u) {
                break;
            }
            const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(chunk_buf.size()));
            DWORD got = 0u;
            if (WinHttpReadData(req.h, chunk_buf.data(), to_read, &got) == FALSE) {
                if (cancel_flag.load(std::memory_order_acquire)) {
                    return std::unexpected("Magisk download cancelled");
                }
                return std::unexpected("WinHttpReadData failed");
            }
            if (got == 0u) {
                break;
            }
            const uint64_t got64 = static_cast<uint64_t>(got);
            if (got64 > kMaxMagiskApkBytes - bytes_written) {
                return std::unexpected("Magisk download exceeded 32 MiB safety cap");
            }
            if (entry.magisk_expected_bytes > 0ULL &&
                got64 > entry.magisk_expected_bytes - bytes_written) {
                return std::unexpected("Magisk download exceeded expected APK byte size");
            }
            if (auto wr = write_all_bytes(
                    static_cast<HANDLE>(tmp_file->native_handle()),
                    std::span<const uint8_t>(chunk_buf.data(), static_cast<size_t>(got)));
                !wr.has_value()) {
                return std::unexpected(wr.error());
            }
            bytes_written += got64;
            if (on_progress) {
                on_progress(bytes_written, reported_total);
            }
        }
        completed = true;
        break;
    }

    if (!completed) {
        return std::unexpected("Exceeded maximum HTTP redirect limit (3 hops)");
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        return std::unexpected("Magisk download cancelled");
    }
    if (bytes_written == 0ULL) {
        return std::unexpected("Downloaded Magisk APK is empty");
    }
    if (entry.magisk_expected_bytes > 0ULL && bytes_written != entry.magisk_expected_bytes) {
        return std::unexpected("Downloaded Magisk APK size mismatch");
    }

    if (FlushFileBuffers(static_cast<HANDLE>(tmp_file->native_handle())) == FALSE) {
        return std::unexpected("Failed flushing temporary Magisk download file");
    }
    tmp_file->close_handle();

    if (auto verified = verify_magisk_apk_against_tuple(tmp_path, entry, true);
        !verified.has_value()) {
        return std::unexpected(verified.error());
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        return std::unexpected("Magisk download cancelled");
    }
    if (auto dir_still_ok = ensure_non_reparse_cache_dir(cache_dir); !dir_still_ok.has_value()) {
        return std::unexpected(dir_still_ok.error());
    }
    const DWORD pre_move_attrs = GetFileAttributesW(final_path.c_str());
    if (pre_move_attrs == INVALID_FILE_ATTRIBUTES) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) {
            return std::unexpected("Failed re-inspecting destination cache APK path");
        }
    } else if ((pre_move_attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected("Destination cache APK path rejected as directory or reparse point");
    }

    if (MoveFileExW(
            tmp_path.c_str(),
            final_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        return std::unexpected("Failed atomically moving verified Magisk APK into cache directory");
    }
    tmp_file->keep();
    return final_path;
}

} // namespace qiv::app

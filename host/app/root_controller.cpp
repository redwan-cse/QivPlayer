// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/root_controller.hpp"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qiv::app {

namespace {

constexpr uint64_t kMaxBzImageBytes = 64ULL << 20;
constexpr uint64_t kMaxRamdiskBytes = 256ULL << 20;
constexpr size_t kHashChunkBytes = 1024u * 1024u;
constexpr uint32_t kProbeTimeoutMs = 15000u;
constexpr size_t kMaxProbeOutputBytes = 4096u;
constexpr std::string_view kLoopbackPrefix = "127.0.0.1:";

struct UniqueHandle {
    HANDLE value = INVALID_HANDLE_VALUE;

    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : value(h) {}
    ~UniqueHandle() noexcept { reset(); }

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

struct BCryptAlgGuard {
    BCRYPT_ALG_HANDLE h = nullptr;
    BCryptAlgGuard() = default;
    ~BCryptAlgGuard() noexcept {
        if (h != nullptr) {
            (void)BCryptCloseAlgorithmProvider(h, 0u);
        }
    }
    BCryptAlgGuard(const BCryptAlgGuard&) = delete;
    BCryptAlgGuard& operator=(const BCryptAlgGuard&) = delete;
};

struct BCryptHashGuard {
    BCRYPT_HASH_HANDLE h = nullptr;
    BCryptHashGuard() = default;
    ~BCryptHashGuard() noexcept {
        if (h != nullptr) {
            (void)BCryptDestroyHash(h);
        }
    }
    BCryptHashGuard(const BCryptHashGuard&) = delete;
    BCryptHashGuard& operator=(const BCryptHashGuard&) = delete;
};

struct ScopedTempDir {
    std::filesystem::path path;
    ScopedTempDir() = default;
    explicit ScopedTempDir(std::filesystem::path p) : path(std::move(p)) {}
    ~ScopedTempDir() noexcept {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

RootWorkspaceError make_ws_err(RootErrorCode code, std::string msg) {
    return RootWorkspaceError{code, std::move(msg)};
}

bool constant_time_eq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    uint8_t diff = 0u;
    for (size_t i = 0u; i < a.size(); ++i) {
        diff |= static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i]);
    }
    return diff == 0u;
}

std::string digest_to_hex(std::span<const uint8_t, 32> digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64u);
    for (const uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

std::expected<std::string, std::string> sha256_buffer_hex(std::span<const uint8_t> data) {
    BCryptAlgGuard alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) != 0) {
        return std::unexpected("BCryptOpenAlgorithmProvider failed");
    }
    BCryptHashGuard hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0u, nullptr, 0u, 0u) != 0) {
        return std::unexpected("BCryptCreateHash failed");
    }
    size_t offset = 0u;
    while (offset < data.size()) {
        const size_t remaining = data.size() - offset;
        const auto chunk = static_cast<ULONG>(std::min<size_t>(remaining, kHashChunkBytes));
        const auto slice = data.subspan(offset, static_cast<size_t>(chunk));
        if (BCryptHashData(
                hash.h,
                const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(slice.data())),
                chunk,
                0u) != 0) {
            return std::unexpected("BCryptHashData failed");
        }
        offset += static_cast<size_t>(chunk);
    }
    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.h, digest.data(), static_cast<ULONG>(digest.size()), 0u) != 0) {
        return std::unexpected("BCryptFinishHash failed");
    }
    return digest_to_hex(digest);
}

std::expected<std::string, std::string> sha256_regular_file_hex(const std::filesystem::path& path) {
    if (path.empty()) {
        return std::unexpected("empty file path for SHA-256");
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected("file path could not be accessed");
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected("file rejected as directory or reparse point");
    }
    UniqueHandle h(CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr));
    if (!h.valid()) {
        return std::unexpected("failed opening file for SHA-256");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h.value, &info) == FALSE ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected("file handle rejected as directory or reparse point");
    }
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h.value, &sz) == FALSE || sz.QuadPart <= 0) {
        return std::unexpected("file size invalid or empty");
    }
    BCryptAlgGuard alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) != 0) {
        return std::unexpected("BCryptOpenAlgorithmProvider failed");
    }
    BCryptHashGuard hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0u, nullptr, 0u, 0u) != 0) {
        return std::unexpected("BCryptCreateHash failed");
    }
    std::vector<uint8_t> buf(kHashChunkBytes);
    uint64_t remaining = static_cast<uint64_t>(sz.QuadPart);
    while (remaining > 0u) {
        const auto to_read = static_cast<DWORD>(std::min<uint64_t>(remaining, buf.size()));
        DWORD got = 0u;
        if (ReadFile(h.value, buf.data(), to_read, &got, nullptr) == FALSE || got == 0u) {
            return std::unexpected("truncated read during file SHA-256");
        }
        if (BCryptHashData(hash.h, buf.data(), got, 0u) != 0) {
            return std::unexpected("BCryptHashData failed");
        }
        remaining -= static_cast<uint64_t>(got);
    }
    uint8_t probe = 0u;
    DWORD probe_got = 0u;
    if (ReadFile(h.value, &probe, 1u, &probe_got, nullptr) == FALSE || probe_got != 0u) {
        return std::unexpected("file size changed during SHA-256 verification");
    }
    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.h, digest.data(), static_cast<ULONG>(digest.size()), 0u) != 0) {
        return std::unexpected("BCryptFinishHash failed");
    }
    return digest_to_hex(digest);
}

std::expected<std::string, std::string> sha256_overlapped_handle_hex(HANDLE handle, uint64_t expected_size) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return std::unexpected("invalid file handle for SHA-256");
    }
    BCryptAlgGuard alg;
    if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) != 0) {
        return std::unexpected("BCryptOpenAlgorithmProvider failed");
    }
    BCryptHashGuard hash;
    if (BCryptCreateHash(alg.h, &hash.h, nullptr, 0u, nullptr, 0u, 0u) != 0) {
        return std::unexpected("BCryptCreateHash failed");
    }
    UniqueHandle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev.valid()) {
        return std::unexpected("CreateEventW failed for overlapped hash read");
    }

    std::vector<uint8_t> buf(kHashChunkBytes);
    uint64_t offset = 0u;
    while (offset < expected_size) {
        const uint64_t remaining = expected_size - offset;
        const auto to_read = static_cast<DWORD>(std::min<uint64_t>(remaining, buf.size()));
        (void)ResetEvent(ev.value);
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
        ov.OffsetHigh = static_cast<DWORD>((offset >> 32) & 0xFFFFFFFFULL);
        ov.hEvent = ev.value;
        DWORD got = 0u;
        BOOL ok = ReadFile(handle, buf.data(), to_read, &got, &ov);
        if (ok == FALSE) {
            if (GetLastError() != ERROR_IO_PENDING) {
                return std::unexpected("overlapped ReadFile failed during SHA-256");
            }
            ok = GetOverlappedResult(handle, &ov, &got, TRUE);
        }
        if (ok == FALSE || got == 0u) {
            return std::unexpected("truncated overlapped read during SHA-256");
        }
        if (BCryptHashData(hash.h, buf.data(), got, 0u) != 0) {
            return std::unexpected("BCryptHashData failed");
        }
        offset += static_cast<uint64_t>(got);
    }

    // Confirm EOF at expected_size so concurrent growth is detected immediately.
    uint8_t probe = 0u;
    DWORD probe_got = 0u;
    (void)ResetEvent(ev.value);
    OVERLAPPED probe_ov{};
    probe_ov.Offset = static_cast<DWORD>(expected_size & 0xFFFFFFFFULL);
    probe_ov.OffsetHigh = static_cast<DWORD>((expected_size >> 32) & 0xFFFFFFFFULL);
    probe_ov.hEvent = ev.value;
    BOOL probe_ok = ReadFile(handle, &probe, 1u, &probe_got, &probe_ov);
    DWORD probe_err = probe_ok ? ERROR_SUCCESS : GetLastError();
    if (probe_ok == FALSE && probe_err == ERROR_IO_PENDING) {
        probe_ok = GetOverlappedResult(handle, &probe_ov, &probe_got, TRUE);
        probe_err = probe_ok ? ERROR_SUCCESS : GetLastError();
    }
    if ((probe_ok != FALSE && probe_got != 0u) ||
        (probe_ok == FALSE && probe_err != ERROR_HANDLE_EOF)) {
        return std::unexpected("file size changed during SHA-256 verification");
    }

    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.h, digest.data(), static_cast<ULONG>(digest.size()), 0u) != 0) {
        return std::unexpected("BCryptFinishHash failed");
    }
    return digest_to_hex(digest);
}

std::expected<void, RootWorkspaceError> check_no_reparse_chain_under_root(
    const std::filesystem::path& root,
    const std::filesystem::path& target) {
    const auto norm_root = root.lexically_normal();
    const auto norm_target = target.lexically_normal();
    const auto root_attrs = GetFileAttributesW(norm_root.c_str());
    if (root_attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "developer root directory is missing or inaccessible"));
    }
    if ((root_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
        (root_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "developer root directory rejected as reparse point"));
    }
    const auto rel = norm_target.lexically_relative(norm_root);
    if (rel.empty() || rel.native().starts_with(L"..")) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "developer boot path escaped developer root"));
    }
    std::filesystem::path cur = norm_root;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") {
            continue;
        }
        cur /= part;
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible, "developer boot path could not be accessed"));
        }
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible, "reparse point rejected in developer boot path"));
        }
    }
    return {};
}

std::expected<void, RootWorkspaceError> check_dir_no_reparse(
    const std::filesystem::path& dir,
    RootErrorCode missing_code,
    std::string_view label) {
    if (dir.empty()) {
        return std::unexpected(make_ws_err(missing_code, "missing " + std::string(label)));
    }
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(make_ws_err(missing_code, "missing " + std::string(label)));
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "invalid or reparse " + std::string(label)));
    }
    return {};
}

std::expected<std::vector<uint8_t>, RootWorkspaceError> read_and_optional_verify_file(
    const std::filesystem::path& path,
    uint64_t max_bytes,
    std::optional<std::string_view> expected_sha256,
    RootErrorCode missing_code,
    std::string_view label) {
    if (path.empty()) {
        return std::unexpected(make_ws_err(missing_code, "missing " + std::string(label)));
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(make_ws_err(missing_code, "missing " + std::string(label)));
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "non-regular or reparse " + std::string(label)));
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
        return std::unexpected(make_ws_err(missing_code, "failed opening " + std::string(label)));
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h.value, &info) == FALSE ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "rejected non-regular or reparse " + std::string(label)));
    }

    const uint64_t sz =
        (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
    if (sz == 0u || sz > max_bytes) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, std::string(label) + " size out of allowed bounds"));
    }

    std::vector<uint8_t> bytes(static_cast<size_t>(sz));
    const auto dst_all = std::span<uint8_t>(bytes);
    size_t offset = 0u;
    while (offset < bytes.size()) {
        const auto to_read = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, kHashChunkBytes));
        DWORD got = 0u;
        const auto dst = dst_all.subspan(offset, static_cast<size_t>(to_read));
        if (ReadFile(h.value, dst.data(), to_read, &got, nullptr) == FALSE || got == 0u) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible, "failed reading " + std::string(label)));
        }
        offset += static_cast<size_t>(got);
    }

    uint8_t probe = 0u;
    DWORD probe_got = 0u;
    if (ReadFile(h.value, &probe, 1u, &probe_got, nullptr) == FALSE || probe_got != 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, std::string(label) + " changed size during verification"));
    }

    if (expected_sha256.has_value()) {
        auto digest = sha256_buffer_hex(bytes);
        if (!digest.has_value()) {
            return std::unexpected(make_ws_err(RootErrorCode::Incompatible, digest.error()));
        }
        if (!constant_time_eq(*digest, *expected_sha256)) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible, std::string(label) + " SHA-256 mismatch"));
        }
    }
    return bytes;
}

std::expected<std::unique_ptr<qiv::devices::QivBlkDevice>, RootWorkspaceError>
open_verify_and_adopt_blk(
    const std::filesystem::path& path,
    bool read_only,
    std::optional<std::string_view> expected_sha256,
    RootErrorCode missing_code,
    std::string_view label) {
    if (path.empty()) {
        return std::unexpected(make_ws_err(missing_code, "missing " + std::string(label)));
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(make_ws_err(missing_code, "missing " + std::string(label)));
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "non-regular or reparse " + std::string(label)));
    }

    const DWORD access = read_only ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    const DWORD share = read_only ? FILE_SHARE_READ : 0u;
    qiv::devices::DiskHandle handle(CreateFileW(
        path.c_str(),
        access,
        share,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS |
            FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr));
    if (!handle.valid()) {
        return std::unexpected(make_ws_err(missing_code, "failed opening " + std::string(label)));
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(handle.get(), &info) == FALSE ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, "rejected non-regular or reparse " + std::string(label)));
    }

    LARGE_INTEGER sz{};
    if (GetFileSizeEx(handle.get(), &sz) == FALSE ||
        sz.QuadPart < static_cast<LONGLONG>(QIV_BLK_SECTOR_SIZE)) {
        return std::unexpected(make_ws_err(
            RootErrorCode::Incompatible, std::string(label) + " must be >= 512 bytes"));
    }

    if (expected_sha256.has_value()) {
        auto digest = sha256_overlapped_handle_hex(handle.get(), static_cast<uint64_t>(sz.QuadPart));
        if (!digest.has_value()) {
            return std::unexpected(make_ws_err(RootErrorCode::Incompatible, digest.error()));
        }
        if (!constant_time_eq(*digest, *expected_sha256)) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible, std::string(label) + " SHA-256 mismatch"));
        }
    }

    auto adopted = qiv::devices::QivBlkDevice::adopt(std::move(handle), read_only);
    if (!adopted.has_value()) {
        return std::unexpected(make_ws_err(RootErrorCode::Incompatible, adopted.error()));
    }
    return std::move(*adopted);
}

std::expected<uint16_t, std::string> parse_loopback_serial_port(std::string_view serial) {
    if (!serial.starts_with(kLoopbackPrefix)) {
        return std::unexpected("ADB serial must be strictly loopback 127.0.0.1:<port>");
    }
    const std::string_view port_sv = serial.substr(kLoopbackPrefix.size());
    if (port_sv.empty() || port_sv.size() > 5u || port_sv[0] == '0') {
        return std::unexpected("ADB loopback port is malformed");
    }
    uint32_t port = 0u;
    const auto [ptr, ec] = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), port, 10);
    if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() ||
        port == 0u || port > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected("ADB loopback port is out of range");
    }
    return static_cast<uint16_t>(port);
}

std::string_view trim_ascii_ws(std::string_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1u);
    }
    return sv;
}

std::optional<uint64_t> parse_strict_version_code(std::string_view raw) noexcept {
    const std::string_view s = trim_ascii_ws(raw);
    if (s.empty() || s.size() > 12u) {
        return std::nullopt;
    }
    for (const char ch : s) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
    }
    uint64_t val = 0u;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val, 10);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return val;
}

std::wstring ascii_to_wide_safe(std::string_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (const char ch : sv) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool validate_tuple_for_enable(const RootTupleEntry& t) noexcept {
    return !t.tuple_id.empty() &&
           !t.magisk_version.empty() &&
           t.magisk_version_code > 0u &&
           is_allowed_magisk_download_url(t.magisk_url) &&
           is_valid_sha256_hex(t.kernel_sha256) &&
           is_valid_sha256_hex(t.system_sha256) &&
           is_valid_sha256_hex(t.vendor_sha256) &&
           is_valid_sha256_hex(t.pristine_ramdisk_sha256) &&
           is_valid_sha256_hex(t.userdata_template_sha256) &&
           is_valid_sha256_hex(t.derived_ramdisk_sha256) &&
           is_valid_sha256_hex(t.magisk_apk_sha256) &&
           is_valid_sha256_hex(t.magisk_signer_sha256);
}

std::string sanitize_error_detail(RootErrorCode code, bool retryable) {
    switch (code) {
        case RootErrorCode::None:
            return "Ready.";
        case RootErrorCode::RuntimeUnavailable:
            return "Root runtime did not respond. Developer mode was not activated.";
        case RootErrorCode::ManagerUnavailable:
            return "Root manager app is missing or unverified.";
        case RootErrorCode::Incompatible:
            return "Installed images do not match the approved developer tuple.";
        case RootErrorCode::AmbiguousPair:
            return "Developer workspace requires recovery. Use offline Stock recovery.";
        case RootErrorCode::Busy:
            return "Instance is busy or already running.";
        case RootErrorCode::Timeout:
            return retryable
                       ? "Instance did not stop in time. Close it manually and retry."
                       : "Operation timed out.";
        case RootErrorCode::StockMissing:
            return "Stock instance files are missing. Stock disk was not recreated.";
    }
    return "Root operation failed.";
}

} // namespace

RootProbeTransitionDecision evaluate_probe_transition(
    bool is_pending_activation,
    const RootProbeObservation& obs,
    std::string_view expected_magisk_version) noexcept {
    RootProbeTransitionDecision out{};
    out.preserve_developer_data = true;
    out.commit_allowed = false;

    if (obs.runtime_state == RootRuntimeState::Incompatible ||
        obs.manager_state == RootManagerState::Incompatible) {
        out.next_phase = is_pending_activation ? RootPhase::RecoveryRequired : RootPhase::Degraded;
        out.error_code = RootErrorCode::Incompatible;
        out.retryable = false;
        return out;
    }

    if (obs.runtime_state == RootRuntimeState::Responding &&
        obs.manager_state == RootManagerState::Verified) {
        const bool version_ok = !expected_magisk_version.empty() &&
                                obs.magisk_version.has_value() &&
                                (*obs.magisk_version == expected_magisk_version);
        if (!version_ok) {
            out.next_phase = is_pending_activation ? RootPhase::RecoveryRequired : RootPhase::Degraded;
            out.error_code = RootErrorCode::Incompatible;
            out.retryable = false;
            return out;
        }
        out.next_phase = RootPhase::Active;
        out.error_code = RootErrorCode::None;
        out.commit_allowed = true;
        out.retryable = false;
        return out;
    }

    if (obs.runtime_state != RootRuntimeState::Responding) {
        out.next_phase = is_pending_activation ? RootPhase::RecoveryRequired : RootPhase::Degraded;
        out.error_code = RootErrorCode::RuntimeUnavailable;
        out.retryable = !is_pending_activation || (obs.runtime_state == RootRuntimeState::Unknown);
        return out;
    }

    // runtime == Responding, manager != Verified
    out.next_phase = is_pending_activation ? RootPhase::RecoveryRequired : RootPhase::Degraded;
    out.error_code = RootErrorCode::ManagerUnavailable;
    out.retryable = true;
    return out;
}

bool is_safe_guest_apk_path(std::string_view path) noexcept {
    if (!path.starts_with("/data/app/") || !path.ends_with(".apk") ||
        path.size() > 256u ||
        path.find("..") != std::string_view::npos ||
        path.find("//") != std::string_view::npos) {
        return false;
    }
    for (const char ch : path) {
        const bool ok = (ch >= 'A' && ch <= 'Z') ||
                        (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') ||
                        ch == '.' || ch == '_' || ch == '/' || ch == '=' || ch == '-' ||
                        ch == '~';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::expected<RootProbeObservation, std::string> probe_developer_guest_health(
    const PrivateAdbSupervisor& adb,
    std::string_view serial,
    const RootTupleEntry& expected_tuple,
    const std::atomic<bool>* cancel) {
    auto is_cancelled = [cancel]() noexcept -> bool {
        return cancel != nullptr && cancel->load(std::memory_order_acquire);
    };
    if (is_cancelled()) {
        return std::unexpected("cancelled");
    }
    auto port_res = parse_loopback_serial_port(serial);
    if (!port_res.has_value()) {
        return std::unexpected(port_res.error());
    }
    if (expected_tuple.magisk_version.empty() ||
        expected_tuple.magisk_version_code == 0u ||
        !is_valid_sha256_hex(expected_tuple.magisk_apk_sha256) ||
        !is_valid_sha256_hex(expected_tuple.magisk_signer_sha256)) {
        return std::unexpected("invalid expected root tuple metadata for guest health probe");
    }

    const uint16_t port = *port_res;
    RootProbeObservation obs{};

    // 1. Unprivileged daemon version check (`magisk -V`, fallback `/debug_ramdisk/magisk -V`).
    {
        static constexpr std::array<std::wstring_view, 3> kPrimaryCmd = {
            L"shell", L"magisk", L"-V",
        };
        static constexpr std::array<std::wstring_view, 3> kFallbackCmd = {
            L"shell", L"/debug_ramdisk/magisk", L"-V",
        };
        auto res = adb.run_for_device(port, kPrimaryCmd, kProbeTimeoutMs, kMaxProbeOutputBytes, cancel);
        if (is_cancelled()) {
            return std::unexpected("cancelled");
        }
        if (!res.has_value() || res->timed_out) {
            obs.runtime_state = RootRuntimeState::Unknown;
        } else {
            bool fallback_indeterminate = false;
            auto parsed = (res->exit_code == 0) ? parse_strict_version_code(res->stdout_text) : std::nullopt;
            if (!parsed.has_value() && (res->exit_code != 0 || trim_ascii_ws(res->stdout_text).empty())) {
                auto fb = adb.run_for_device(port, kFallbackCmd, kProbeTimeoutMs, kMaxProbeOutputBytes, cancel);
                if (is_cancelled()) {
                    return std::unexpected("cancelled");
                }
                if (!fb.has_value() || fb->timed_out) {
                    obs.runtime_state = RootRuntimeState::Unknown;
                    fallback_indeterminate = true;
                } else if (fb->exit_code == 0) {
                    parsed = parse_strict_version_code(fb->stdout_text);
                    if (!parsed.has_value()) {
                        obs.runtime_state = RootRuntimeState::Incompatible;
                    }
                } else {
                    obs.runtime_state = RootRuntimeState::Absent;
                }
            }
            if (obs.runtime_state == RootRuntimeState::Unknown && parsed.has_value()) {
                if (*parsed == expected_tuple.magisk_version_code) {
                    obs.runtime_state = RootRuntimeState::Responding;
                    obs.magisk_version = expected_tuple.magisk_version;
                } else {
                    obs.runtime_state = RootRuntimeState::Incompatible;
                    obs.magisk_version = std::to_string(*parsed);
                }
            } else if (obs.runtime_state == RootRuntimeState::Unknown &&
                       !fallback_indeterminate && res->exit_code == 0) {
                obs.runtime_state = RootRuntimeState::Incompatible;
                obs.magisk_version.reset();
            } else if (obs.runtime_state == RootRuntimeState::Absent ||
                       obs.runtime_state == RootRuntimeState::Unknown) {
                obs.magisk_version.reset();
            }
            if (obs.magisk_version.has_value() && obs.magisk_version->empty()) {
                obs.magisk_version.reset();
            }
        }
    }

    if (is_cancelled()) {
        return std::unexpected("cancelled");
    }

    // 2. Unprivileged package identity check (`pm path --user 0 com.topjohnwu.magisk` + APK verification).
    {
        static constexpr std::array<std::wstring_view, 5> kPmPathCmd = {
            L"shell", L"pm", L"path", L"--user", L"0",
        };
        std::array<std::wstring_view, 6> pm_args = {
            kPmPathCmd[0], kPmPathCmd[1], kPmPathCmd[2],
            kPmPathCmd[3], kPmPathCmd[4], L"com.topjohnwu.magisk",
        };
        auto pm_res = adb.run_for_device(port, pm_args, kProbeTimeoutMs, kMaxProbeOutputBytes, cancel);
        if (is_cancelled()) {
            return std::unexpected("cancelled");
        }
        if (!pm_res.has_value() || pm_res->timed_out) {
            obs.manager_state = RootManagerState::Unknown;
        } else {
            const std::string_view out = trim_ascii_ws(pm_res->stdout_text);
            if (pm_res->exit_code != 0 || out.empty()) {
                obs.manager_state = RootManagerState::Absent;
            } else if (out.find('\n') != std::string_view::npos ||
                       out.find('\r') != std::string_view::npos ||
                       !out.starts_with("package:")) {
                obs.manager_state = RootManagerState::Incompatible;
            } else {
                const std::string_view guest_apk = out.substr(8u);
                if (!is_safe_guest_apk_path(guest_apk)) {
                    obs.manager_state = RootManagerState::Incompatible;
                } else {
                    std::error_code ec;
                    const auto temp_root = std::filesystem::temp_directory_path(ec);
                    auto temp_dir_res = ec
                                            ? std::unexpected(std::string("temp directory unavailable"))
                                            : create_unique_private_adb_temp_dir(temp_root, L"qiv_magisk_probe");
                    if (!temp_dir_res.has_value()) {
                        obs.manager_state = RootManagerState::Unknown;
                    } else {
                        ScopedTempDir guard(*temp_dir_res);
                        const std::filesystem::path local_apk = *temp_dir_res / "magisk.apk";
                        const std::wstring guest_apk_w = ascii_to_wide_safe(guest_apk);
                        const std::wstring local_apk_w = local_apk.wstring();
                        const std::array<std::wstring_view, 3> pull_args = {
                            L"pull", guest_apk_w, local_apk_w,
                        };
                        auto pull_res = adb.run_for_device(
                            port, pull_args, 30000u, kMaxProbeOutputBytes, cancel);
                        if (is_cancelled()) {
                            return std::unexpected("cancelled");
                        }
                        if (!pull_res.has_value() || pull_res->timed_out || pull_res->exit_code != 0) {
                            obs.manager_state = RootManagerState::Unknown;
                        } else if (auto v = verify_magisk_apk_against_tuple(local_apk, expected_tuple, true);
                                   v.has_value()) {
                            obs.manager_state = RootManagerState::Verified;
                        } else {
                            obs.manager_state = RootManagerState::Incompatible;
                        }
                    }
                }
            }
        }
    }

    if (is_cancelled()) {
        return std::unexpected("cancelled");
    }

    // 3. Read guest monotonic uptime ms.
    auto uptime_res = read_guest_monotonic_ms(adb, serial, cancel);
    if (!uptime_res.has_value()) {
        return std::unexpected(uptime_res.error());
    }
    obs.guest_observed_ms = *uptime_res;
    return obs;
}

std::filesystem::path resolve_developer_stage_dir(
    const std::filesystem::path& stock_stage_dir) {
    if (stock_stage_dir.empty()) {
        return {};
    }
    std::filesystem::path clean = stock_stage_dir;
    while (clean.filename().empty() && clean != clean.parent_path()) {
        clean = clean.parent_path();
    }
    if (clean.filename() == "aosp16-7b8-dev") {
        return clean;
    }
    return clean.parent_path() / "aosp16-7b8-dev";
}

std::expected<VerifiedManagedBootArtifacts, RootWorkspaceError>
prepare_verified_managed_boot_artifacts(
    const RootWorkspaceStore& store,
    const InstanceManager& mgr,
    std::string_view instance_id,
    const std::filesystem::path& stock_stage_dir,
    const std::filesystem::path& dev_stage_dir,
    const std::filesystem::path& kernel_path,
    const RootTupleEntry* approved_tuple,
    bool force_stock_offline,
    std::string_view pending_activation_boot_id) {
    const std::filesystem::path stock_ramdisk = stock_stage_dir / "android-ramdisk.cpio.gz";
    auto pair_res = force_stock_offline
                        ? store.select_stock_offline(mgr, instance_id, stock_ramdisk)
                        : (!pending_activation_boot_id.empty()
                               ? store.resolve_pending_boot_pair(
                                     mgr, instance_id, pending_activation_boot_id)
                               : store.resolve_boot_pair(mgr, instance_id, stock_ramdisk));
    if (!pair_res.has_value()) {
        return std::unexpected(pair_res.error());
    }

    const RootBootPair& pair = *pair_res;
    const bool is_dev = (pair.mode == RootMode::Developer);
    const std::filesystem::path& stage_dir = is_dev ? dev_stage_dir : stock_stage_dir;
    const RootErrorCode stage_missing_code =
        is_dev ? RootErrorCode::Incompatible : RootErrorCode::StockMissing;

    if (auto d_ok = check_dir_no_reparse(stage_dir, stage_missing_code, "stage directory");
        !d_ok.has_value()) {
        return std::unexpected(d_ok.error());
    }

    std::optional<std::string_view> exp_kernel;
    std::optional<std::string_view> exp_system;
    std::optional<std::string_view> exp_vendor;
    std::optional<std::string_view> exp_ramdisk;
    if (is_dev) {
        if (approved_tuple == nullptr || !pair.boot_hashes.has_value()) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible,
                "approved root tuple and boot manifest required for developer launch"));
        }
        if (auto hv = validate_root_generation_hashes(*pair.boot_hashes); !hv.has_value()) {
            return std::unexpected(make_ws_err(RootErrorCode::Incompatible, hv.error()));
        }
        const RootGenerationHashes& h = *pair.boot_hashes;
        if (!constant_time_eq(h.kernel_sha256, approved_tuple->kernel_sha256) ||
            !constant_time_eq(h.system_sha256, approved_tuple->system_sha256) ||
            !constant_time_eq(h.vendor_sha256, approved_tuple->vendor_sha256) ||
            !constant_time_eq(h.ramdisk_sha256, approved_tuple->derived_ramdisk_sha256) ||
            !constant_time_eq(h.initial_userdata_sha256, approved_tuple->userdata_template_sha256)) {
            return std::unexpected(make_ws_err(
                RootErrorCode::Incompatible,
                "developer boot manifest does not match approved root tuple"));
        }
        if (auto rc = check_no_reparse_chain_under_root(store.developer_root(), pair.ramdisk_path);
            !rc.has_value()) {
            return std::unexpected(rc.error());
        }
        if (auto uc = check_no_reparse_chain_under_root(store.developer_root(), pair.userdata_path);
            !uc.has_value()) {
            return std::unexpected(uc.error());
        }
        exp_kernel = approved_tuple->kernel_sha256;
        exp_system = approved_tuple->system_sha256;
        exp_vendor = approved_tuple->vendor_sha256;
        exp_ramdisk = approved_tuple->derived_ramdisk_sha256;
    }

    VerifiedManagedBootArtifacts out{};
    out.mode = pair.mode;
    out.generation = pair.generation;
    out.android_dir = stage_dir;
    out.kernel_path = kernel_path;
    out.ramdisk_path = pair.ramdisk_path;
    out.system_img = stage_dir / "system.erofs.img";
    out.vendor_img = stage_dir / "vendor.erofs.img";
    out.userdata_img = pair.userdata_path;

    auto bz_res = read_and_optional_verify_file(
        out.kernel_path, kMaxBzImageBytes, exp_kernel, stage_missing_code, "kernel bzImage");
    if (!bz_res.has_value()) {
        return std::unexpected(bz_res.error());
    }
    out.verified_bzimage = std::move(*bz_res);

    auto rd_res = read_and_optional_verify_file(
        out.ramdisk_path, kMaxRamdiskBytes, exp_ramdisk, stage_missing_code, "ramdisk");
    if (!rd_res.has_value()) {
        return std::unexpected(rd_res.error());
    }
    out.verified_ramdisk = std::move(*rd_res);

    auto sys_blk = open_verify_and_adopt_blk(
        out.system_img, true, exp_system, stage_missing_code, "system.erofs.img");
    if (!sys_blk.has_value()) {
        return std::unexpected(sys_blk.error());
    }
    auto ven_blk = open_verify_and_adopt_blk(
        out.vendor_img, true, exp_vendor, stage_missing_code, "vendor.erofs.img");
    if (!ven_blk.has_value()) {
        return std::unexpected(ven_blk.error());
    }
    auto usr_blk = open_verify_and_adopt_blk(
        out.userdata_img, false, std::nullopt,
        is_dev ? RootErrorCode::AmbiguousPair : RootErrorCode::StockMissing,
        "userdata.ext4.img");
    if (!usr_blk.has_value()) {
        return std::unexpected(usr_blk.error());
    }

    out.adopted_blks.reserve(3u);
    out.adopted_blks.push_back(std::move(*sys_blk));
    out.adopted_blks.push_back(std::move(*ven_blk));
    out.adopted_blks.push_back(std::move(*usr_blk));
    return out;
}

RootControllerStatus finalize_child_commit_under_lock(
    RootWorkspaceStore& store,
    const InstanceLock& lock,
    std::string_view instance_uuid,
    std::string_view boot_id,
    const std::expected<RootProbeObservation, std::string>& probe_res,
    std::string_view expected_magisk_version) {
    RootControllerStatus out{};
    (void)lock;
    const auto locked_insp = store.inspect(instance_uuid);
    if (locked_insp.has_value() &&
        !locked_insp->pending_generation.has_value() &&
        locked_insp->selected_mode == RootMode::Developer &&
        locked_insp->committed_generation.has_value()) {
        out.error_code = RootErrorCode::None;
        out.retryable = false;
        out.detail = "Developer root access is active.";
        return out;
    }
    if (const auto ex = store.record_writer_exit(instance_uuid, boot_id);
        !ex.has_value()) {
        std::fprintf(stderr, "[QivRoot] Warning: failed recording writer exit (%d).\n",
                     static_cast<int>(ex.error().code));
    }
    if (probe_res.has_value()) {
        const auto decision = evaluate_probe_transition(true, *probe_res, expected_magisk_version);
        if (decision.error_code != RootErrorCode::None) {
            out.error_code = decision.error_code;
            out.retryable = decision.retryable;
            out.detail = sanitize_error_detail(decision.error_code, decision.retryable);
            return out;
        }
    }
    out.error_code = RootErrorCode::RuntimeUnavailable;
    out.retryable = true;
    out.detail = sanitize_error_detail(RootErrorCode::RuntimeUnavailable, true);
    return out;
}

RootActivationController::~RootActivationController() noexcept {
    request_cancel();
    join();
}

bool RootActivationController::try_launch_operation(
    RootProgressStage initial_stage,
    std::string detail,
    std::function<void()> task) {
    if (!task) {
        return false;
    }
    std::thread prev_worker;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (status_.in_progress) {
            return false;
        }
        if (worker_.joinable()) {
            prev_worker = std::move(worker_);
        }
        cancel_.store(false, std::memory_order_release);
        status_ = RootControllerStatus{
            .in_progress = true,
            .retryable = false,
            .stage = initial_stage,
            .error_code = RootErrorCode::None,
            .bytes_done = 0u,
            .bytes_total = 0u,
            .detail = std::move(detail),
        };
    }
    if (prev_worker.joinable()) {
        try {
            prev_worker.join();
        } catch (...) {
            std::fprintf(stderr, "[QivRoot] Warning: prior worker thread join threw.\n");
        }
    }
    std::lock_guard<std::mutex> lock(mu_);
    try {
        worker_ = std::thread(std::move(task));
    } catch (...) {
        status_.in_progress = false;
        status_.stage = RootProgressStage::Idle;
        status_.error_code = RootErrorCode::Busy;
        status_.retryable = true;
        status_.detail = "Unable to start background root operation.";
        return false;
    }
    return true;
}

void RootActivationController::set_progress(
    RootProgressStage stage,
    std::string detail,
    uint64_t bytes_done,
    uint64_t bytes_total) {
    std::lock_guard<std::mutex> lock(mu_);
    status_.stage = stage;
    status_.detail = std::move(detail);
    status_.bytes_done = bytes_done;
    status_.bytes_total = bytes_total;
}

void RootActivationController::finish_operation(
    RootErrorCode error_code,
    bool retryable,
    std::string detail) {
    std::lock_guard<std::mutex> lock(mu_);
    status_.in_progress = false;
    status_.stage = RootProgressStage::Idle;
    status_.error_code = error_code;
    status_.retryable = retryable;
    status_.detail = std::move(detail);
}

void RootActivationController::request_cancel() noexcept {
    cancel_.store(true, std::memory_order_release);
}

void RootActivationController::join() noexcept {
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (worker_.joinable()) {
            to_join = std::move(worker_);
        }
    }
    if (to_join.joinable()) {
        try {
            to_join.join();
        } catch (...) {
            std::fprintf(stderr, "[QivRoot] Warning: worker thread join threw during teardown.\n");
        }
    }
}

RootControllerStatus RootActivationController::status() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

bool RootActivationController::start_enable(EnableRequest req) {
    return try_launch_operation(
        RootProgressStage::CheckingCompatibility,
        "Checking compatibility...",
        [this, req = std::move(req)]() mutable {
        if (req.store == nullptr || req.mgr == nullptr || !is_valid_instance_id(req.instance_id) ||
            !validate_tuple_for_enable(req.tuple)) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                sanitize_error_detail(RootErrorCode::Incompatible, false));
            return;
        }
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }

        auto stock_cfg = req.mgr->load_stock_instance_strict(req.instance_id);
        if (!stock_cfg.has_value()) {
            finish_operation(
                RootErrorCode::StockMissing,
                false,
                sanitize_error_detail(RootErrorCode::StockMissing, false));
            return;
        }
        if (!check_dir_no_reparse(req.stock_stage_dir, RootErrorCode::StockMissing, "stock stage").has_value() ||
            !check_dir_no_reparse(req.dev_stage_dir, RootErrorCode::Incompatible, "developer stage").has_value()) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                sanitize_error_detail(RootErrorCode::Incompatible, false));
            return;
        }

        if (req.stop_session && !req.stop_session(req.stop_timeout_ms, cancel_)) {
            if (cancel_.load(std::memory_order_acquire)) {
                finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            } else {
                finish_operation(
                    RootErrorCode::Timeout,
                    true,
                    sanitize_error_detail(RootErrorCode::Timeout, true));
            }
            return;
        }
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }

        set_progress(
            RootProgressStage::VerifyingDownload,
            "Downloading and verifying Magisk...",
            0u,
            req.tuple.magisk_expected_bytes);
        auto progress_cb = [this](uint64_t done, uint64_t total) {
            set_progress(
                RootProgressStage::VerifyingDownload,
                "Downloading and verifying Magisk...",
                done,
                total);
        };
        auto dl_res = req.download_magisk
                          ? req.download_magisk(req.tuple, req.cache_dir, cancel_, progress_cb)
                          : download_verified_magisk_apk(req.tuple, req.cache_dir, cancel_, progress_cb);
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }
        if (!dl_res.has_value()) {
            finish_operation(
                RootErrorCode::Incompatible,
                true,
                "Failed downloading or verifying Magisk package.");
            return;
        }
        if (!verify_magisk_apk_against_tuple(*dl_res, req.tuple, true).has_value()) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                "Downloaded Magisk package failed integrity verification.");
            return;
        }
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }

        set_progress(RootProgressStage::PreparingWorkspace, "Preparing developer workspace...");
        if (!req.derive_ramdisk) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                "Developer ramdisk derivation is unavailable.");
            return;
        }
        std::error_code tmp_ec;
        const auto tmp_root = std::filesystem::temp_directory_path(tmp_ec);
        auto tmp_dir_res = tmp_ec
                               ? std::unexpected(std::string("temp dir unavailable"))
                               : create_unique_private_adb_temp_dir(tmp_root, L"qiv_root_derive");
        if (!tmp_dir_res.has_value()) {
            finish_operation(
                RootErrorCode::Incompatible,
                true,
                "Unable to create temporary workspace for ramdisk derivation.");
            return;
        }
        ScopedTempDir tmp_guard(*tmp_dir_res);
        const std::filesystem::path pristine_rd = req.dev_stage_dir / "android-ramdisk.cpio.gz";
        const std::filesystem::path out_rd = *tmp_dir_res / "derived-ramdisk.cpio.gz";
        auto derived_res = req.derive_ramdisk(pristine_rd, *dl_res, out_rd, req.tuple, cancel_);
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }
        if (!derived_res.has_value()) {
            finish_operation(
                RootErrorCode::Incompatible,
                true,
                "Failed preparing developer ramdisk.");
            return;
        }
        auto rd_check = read_and_optional_verify_file(
            *derived_res,
            kMaxRamdiskBytes,
            std::string_view(req.tuple.derived_ramdisk_sha256),
            RootErrorCode::Incompatible,
            "derived ramdisk");
        if (!rd_check.has_value()) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                "Derived ramdisk failed integrity verification.");
            return;
        }
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }

        const std::string boot_id = generate_instance_uuid();
        {
            auto lock_res = req.mgr->acquire_lock(req.instance_id);
            if (!lock_res.has_value()) {
                finish_operation(
                    RootErrorCode::Busy,
                    true,
                    sanitize_error_detail(RootErrorCode::Busy, true));
                return;
            }

            auto cur_insp = req.store->inspect(stock_cfg->instance_uuid);
            if (!cur_insp.has_value()) {
                finish_operation(
                    cur_insp.error().code,
                    false,
                    sanitize_error_detail(cur_insp.error().code, false));
                return;
            }
            if (cur_insp->journal_corrupt || cur_insp->pointer_ambiguous) {
                finish_operation(
                    RootErrorCode::AmbiguousPair,
                    false,
                    sanitize_error_detail(RootErrorCode::AmbiguousPair, false));
                return;
            }
            // Exclusive InstanceLock proves no active writer owns any stale uncommitted journal.
            if (cur_insp->pending_generation.has_value()) {
                auto rec = req.store->reconcile_after_crash(*lock_res, stock_cfg->instance_uuid);
                if (!rec.has_value()) {
                    finish_operation(
                        rec.error().code,
                        false,
                        sanitize_error_detail(rec.error().code, false));
                    return;
                }
                cur_insp = std::move(rec);
            }

            if (cur_insp->selected_mode == RootMode::Developer &&
                cur_insp->committed_generation.has_value()) {
                finish_operation(
                    RootErrorCode::None,
                    false,
                    "Developer root access is already active.");
                return;
            }
            if (cur_insp->selected_mode == RootMode::Stock &&
                cur_insp->last_committed_generation.has_value()) {
                auto rep = req.store->begin_reopen(
                    *lock_res, stock_cfg->instance_uuid, *cur_insp->last_committed_generation, boot_id);
                if (!rep.has_value()) {
                    finish_operation(
                        rep.error().code,
                        rep.error().code == RootErrorCode::Busy,
                        sanitize_error_detail(rep.error().code, rep.error().code == RootErrorCode::Busy));
                    return;
                }
            } else {
                RootGenerationHashes hashes{};
                hashes.kernel_sha256 = req.tuple.kernel_sha256;
                hashes.system_sha256 = req.tuple.system_sha256;
                hashes.vendor_sha256 = req.tuple.vendor_sha256;
                hashes.ramdisk_sha256 = req.tuple.derived_ramdisk_sha256;
                hashes.initial_userdata_sha256 = req.tuple.userdata_template_sha256;

                const std::filesystem::path template_ud = req.stock_stage_dir / "userdata.clean.ext4.img";
                std::error_code tpl_ec;
                const std::filesystem::path effective_template_ud =
                    std::filesystem::is_regular_file(template_ud, tpl_ec) && !tpl_ec
                        ? template_ud
                        : (req.stock_stage_dir / "userdata.ext4.img");

                auto tpl_sha = sha256_regular_file_hex(effective_template_ud);
                if (!tpl_sha.has_value() ||
                    !constant_time_eq(*tpl_sha, req.tuple.userdata_template_sha256)) {
                    finish_operation(
                        RootErrorCode::Incompatible,
                        false,
                        "Userdata template failed integrity verification.");
                    return;
                }

                auto beg = req.store->begin_enable(
                    *lock_res, *req.mgr, req.instance_id, *derived_res,
                    effective_template_ud, hashes, boot_id);
                if (!beg.has_value()) {
                    finish_operation(
                        beg.error().code,
                        beg.error().code == RootErrorCode::Busy,
                        sanitize_error_detail(beg.error().code, beg.error().code == RootErrorCode::Busy));
                    return;
                }
            }

            if (cancel_.load(std::memory_order_acquire)) {
                if (const auto ex = req.store->record_writer_exit(stock_cfg->instance_uuid, boot_id);
                    !ex.has_value()) {
                    finish_operation(ex.error().code, false, sanitize_error_detail(ex.error().code, false));
                    return;
                }
                if (const auto rec = req.store->reconcile_after_crash(*lock_res, stock_cfg->instance_uuid);
                    !rec.has_value()) {
                    finish_operation(rec.error().code, false, sanitize_error_detail(rec.error().code, false));
                    return;
                }
                finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
                return;
            }
            // lock_res drops here so a managed child process can acquire InstanceLock exclusively.
        }

        if (!req.launch_pending && !req.start_and_probe) {
            finish_operation(
                RootErrorCode::None,
                false,
                "Developer workspace prepared. Start instance to verify activation.");
            return;
        }

        set_progress(RootProgressStage::StartingAndroid, "Starting Android...");
        auto mark_checking_runtime = [this]() {
            set_progress(RootProgressStage::CheckingRuntime, "Checking root runtime...");
        };
        auto probe_res = req.launch_pending
                             ? req.launch_pending(boot_id, req.tuple, cancel_, mark_checking_runtime)
                             : req.start_and_probe(boot_id, req.tuple, cancel_);
        if (cancel_.load(std::memory_order_acquire)) {
            auto relock = req.mgr->acquire_lock(req.instance_id);
            if (!relock.has_value()) {
                finish_operation(
                    RootErrorCode::Timeout,
                    true,
                    sanitize_error_detail(RootErrorCode::Timeout, true));
                return;
            }
            if (const auto ex = req.store->record_writer_exit(stock_cfg->instance_uuid, boot_id);
                !ex.has_value()) {
                finish_operation(ex.error().code, false, sanitize_error_detail(ex.error().code, false));
                return;
            }
            if (const auto rec = req.store->reconcile_after_crash(*relock, stock_cfg->instance_uuid);
                !rec.has_value()) {
                finish_operation(rec.error().code, false, sanitize_error_detail(rec.error().code, false));
                return;
            }
            const auto post_cancel_insp = req.store->inspect(stock_cfg->instance_uuid);
            if (post_cancel_insp.has_value() &&
                post_cancel_insp->selected_mode == RootMode::Developer &&
                post_cancel_insp->committed_generation.has_value()) {
                finish_operation(
                    RootErrorCode::None,
                    false,
                    "Developer activation completed before cancellation took effect. "
                    "Use Return to stock to switch back.");
                return;
            }
            finish_operation(RootErrorCode::None, false, "Cancelled. Stock instance unchanged.");
            return;
        }
        if (req.child_commits_candidate) {
            const auto post_insp = req.store->inspect(stock_cfg->instance_uuid);
            if (post_insp.has_value() &&
                !post_insp->pending_generation.has_value() &&
                post_insp->selected_mode == RootMode::Developer &&
                post_insp->committed_generation.has_value()) {
                finish_operation(RootErrorCode::None, false, "Developer root access is active.");
                return;
            }
            // Acquire exclusive InstanceLock before mutating operation.json so we never race a live writer.
            auto relock = req.mgr->acquire_lock(req.instance_id);
            if (!relock.has_value()) {
                finish_operation(
                    RootErrorCode::Timeout,
                    true,
                    sanitize_error_detail(RootErrorCode::Timeout, true));
                return;
            }
            const auto locked_status = finalize_child_commit_under_lock(
                *req.store,
                *relock,
                stock_cfg->instance_uuid,
                boot_id,
                probe_res,
                req.tuple.magisk_version);
            finish_operation(locked_status.error_code, locked_status.retryable, locked_status.detail);
            return;
        }
        if (!probe_res.has_value()) {
            auto relock = req.mgr->acquire_lock(req.instance_id);
            if (!relock.has_value()) {
                finish_operation(
                    RootErrorCode::Timeout,
                    true,
                    sanitize_error_detail(RootErrorCode::Timeout, true));
                return;
            }
            if (const auto ex = req.store->record_writer_exit(stock_cfg->instance_uuid, boot_id);
                !ex.has_value()) {
                std::fprintf(stderr, "[QivRoot] Warning: failed recording writer exit (%d).\n",
                             static_cast<int>(ex.error().code));
            }
            finish_operation(
                RootErrorCode::RuntimeUnavailable,
                true,
                sanitize_error_detail(RootErrorCode::RuntimeUnavailable, true));
            return;
        }

        set_progress(RootProgressStage::CheckingRuntime, "Checking root runtime...");
        const auto decision = evaluate_probe_transition(true, *probe_res, req.tuple.magisk_version);
        if (!decision.commit_allowed) {
            auto relock = req.mgr->acquire_lock(req.instance_id);
            if (!relock.has_value()) {
                finish_operation(
                    RootErrorCode::Timeout,
                    true,
                    sanitize_error_detail(RootErrorCode::Timeout, true));
                return;
            }
            if (const auto ex = req.store->record_writer_exit(stock_cfg->instance_uuid, boot_id);
                !ex.has_value()) {
                std::fprintf(stderr, "[QivRoot] Warning: failed recording writer exit (%d).\n",
                             static_cast<int>(ex.error().code));
            }
            finish_operation(
                decision.error_code,
                decision.retryable,
                sanitize_error_detail(decision.error_code, decision.retryable));
            return;
        }

        auto relock = req.mgr->acquire_lock(req.instance_id);
        if (!relock.has_value()) {
            finish_operation(
                RootErrorCode::Busy,
                true,
                sanitize_error_detail(RootErrorCode::Busy, true));
            return;
        }
        auto commit_res = req.store->commit_candidate(
            *relock, stock_cfg->instance_uuid, boot_id, true, true);
        if (!commit_res.has_value()) {
            finish_operation(
                commit_res.error().code,
                false,
                sanitize_error_detail(commit_res.error().code, false));
            return;
        }
        finish_operation(RootErrorCode::None, false, "Developer root access is active.");
    });
}

bool RootActivationController::start_return_to_stock(ReturnToStockRequest req) {
    return try_launch_operation(
        RootProgressStage::ReturningToStock,
        "Returning to Stock mode...",
        [this, req = std::move(req)]() mutable {
        if (req.store == nullptr || req.mgr == nullptr || !is_valid_instance_id(req.instance_id)) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                sanitize_error_detail(RootErrorCode::Incompatible, false));
            return;
        }
        if (req.stop_session && !req.stop_session(req.stop_timeout_ms, cancel_)) {
            finish_operation(
                RootErrorCode::Timeout,
                true,
                sanitize_error_detail(RootErrorCode::Timeout, true));
            return;
        }
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled.");
            return;
        }
        auto stock_pair = req.store->select_stock_offline(
            *req.mgr, req.instance_id, req.stock_ramdisk_path);
        if (!stock_pair.has_value()) {
            finish_operation(
                stock_pair.error().code,
                false,
                sanitize_error_detail(stock_pair.error().code, false));
            return;
        }
        auto lock_res = req.mgr->acquire_lock(req.instance_id);
        if (!lock_res.has_value()) {
            finish_operation(
                RootErrorCode::Busy,
                true,
                sanitize_error_detail(RootErrorCode::Busy, true));
            return;
        }
        auto cfg = req.mgr->load_stock_instance_strict(req.instance_id);
        if (!cfg.has_value()) {
            finish_operation(
                RootErrorCode::StockMissing,
                false,
                sanitize_error_detail(RootErrorCode::StockMissing, false));
            return;
        }
        const auto insp = req.store->inspect(cfg->instance_uuid);
        if (!insp.has_value()) {
            finish_operation(
                insp.error().code,
                false,
                sanitize_error_detail(insp.error().code, false));
            return;
        }
        if (insp->journal_corrupt || insp->pointer_ambiguous) {
            finish_operation(
                RootErrorCode::None,
                false,
                "Stock recovery verified. Corrupt developer metadata was preserved.");
            return;
        }
        if (insp->has_developer_dir) {
            const auto sw = req.store->switch_to_stock(*lock_res, cfg->instance_uuid);
            if (!sw.has_value()) {
                finish_operation(
                    sw.error().code,
                    false,
                    sanitize_error_detail(sw.error().code, false));
                return;
            }
        }
        finish_operation(RootErrorCode::None, false, "Stock mode verified and ready.");
    });
}

bool RootActivationController::start_remove_workspace(RemoveWorkspaceRequest req) {
    return try_launch_operation(
        RootProgressStage::RemovingWorkspace,
        "Removing developer workspace...",
        [this, req = std::move(req)]() mutable {
        if (req.store == nullptr || req.mgr == nullptr || !is_valid_instance_id(req.instance_id)) {
            finish_operation(
                RootErrorCode::Incompatible,
                false,
                sanitize_error_detail(RootErrorCode::Incompatible, false));
            return;
        }
        if (req.stop_session && !req.stop_session(req.stop_timeout_ms, cancel_)) {
            finish_operation(
                RootErrorCode::Timeout,
                true,
                sanitize_error_detail(RootErrorCode::Timeout, true));
            return;
        }
        if (cancel_.load(std::memory_order_acquire)) {
            finish_operation(RootErrorCode::None, false, "Cancelled.");
            return;
        }
        auto rm_res = req.store->remove_developer_workspace(*req.mgr, req.instance_id);
        if (!rm_res.has_value()) {
            finish_operation(
                rm_res.error().code,
                rm_res.error().code == RootErrorCode::Busy,
                sanitize_error_detail(rm_res.error().code, rm_res.error().code == RootErrorCode::Busy));
            return;
        }
        finish_operation(RootErrorCode::None, false, "Developer workspace removed. Stock instance unchanged.");
    });
}

} // namespace qiv::app

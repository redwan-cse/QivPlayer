// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/apk_bundle.hpp"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qiv::app {

namespace {

constexpr size_t kMaxWin32CmdlineChars = 32700u;
std::atomic<uint64_t> g_stage_seq{0ULL};

std::string generate_stage_nonce_hex() noexcept {
    uint64_t nonce = 0ULL;
    const NTSTATUS st = BCryptGenRandom(
        nullptr,
        reinterpret_cast<PUCHAR>(&nonce),
        static_cast<ULONG>(sizeof(nonce)),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st != 0) {
        LARGE_INTEGER qpc{};
        (void)QueryPerformanceCounter(&qpc);
        nonce = GetTickCount64() ^ static_cast<uint64_t>(qpc.QuadPart);
    }
    char buf[17]{};
    (void)std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(nonce));
    return std::string(buf, 16u);
}

std::optional<std::wstring> utf8_to_wide_strict(std::string_view s) {
    if (s.empty()) {
        return std::wstring{};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return std::nullopt;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()),
            out.data(), needed) <= 0) {
        return std::nullopt;
    }
    return out;
}

bool staging_dir_exceeds_budget(const std::filesystem::path& dir, uint64_t max_bytes) noexcept {
    std::error_code ec;
    uint64_t total = 0ULL;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        const DWORD attrs = GetFileAttributesW(entry.path().c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            return true;
        }
        if (entry.is_regular_file(ec) && !ec) {
            const uint64_t sz = entry.file_size(ec);
            if (!ec) {
                if (sz > max_bytes || total > max_bytes - sz) {
                    return true;
                }
                total += sz;
            }
        }
    }
    return false;
}

std::wstring quote_win32_arg(const std::wstring& arg) {
    std::wstring out;
    out.push_back(L'"');
    size_t backslashes = 0u;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2u + 1u, L'\\');
            out.push_back(L'"');
            backslashes = 0u;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0u;
            out.push_back(ch);
        }
    }
    out.append(backslashes * 2u, L'\\');
    out.push_back(L'"');
    return out;
}

std::filesystem::path find_system32_tar_exe() {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len == 0u || len >= MAX_PATH) {
        return {};
    }
    std::filesystem::path tar_path = std::filesystem::path(sys_dir) / L"tar.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(tar_path, ec) || ec) {
        return {};
    }
    return tar_path;
}

std::expected<void, std::string> run_system32_tar_extract(
    const std::filesystem::path& tar_exe,
    const std::filesystem::path& archive_path,
    const std::filesystem::path& dst_dir,
    const std::vector<std::string>& rel_entries,
    const std::atomic<bool>* cancel) {
    std::wstring cmdline = quote_win32_arg(tar_exe.wstring()) +
                           L" -xf " + quote_win32_arg(archive_path.wstring()) +
                           L" -C " + quote_win32_arg(dst_dir.wstring()) +
                           L" --";
    for (const auto& entry : rel_entries) {
        const auto wide_entry = utf8_to_wide_strict(entry);
        if (!wide_entry.has_value() || wide_entry->empty()) {
            return std::unexpected("Invalid UTF-8 entry path in split APK bundle");
        }
        cmdline.push_back(L' ');
        cmdline += quote_win32_arg(*wide_entry);
        if (cmdline.size() >= kMaxWin32CmdlineChars) {
            return std::unexpected("Split APK bundle command line exceeds Windows 32,767-character limit");
        }
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            tar_exe.c_str(),
            cmdline.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            dst_dir.c_str(),
            &si,
            &pi) == FALSE) {
        return std::unexpected("Failed launching System32\\tar.exe to unpack split APK bundle");
    }

    const ULONGLONG deadline_ms = GetTickCount64() + 180'000ULL;
    bool canceled = false;
    bool timed_out = false;
    bool exceeded_budget = false;
    for (;;) {
        const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 100u);
        if (wait_rc == WAIT_OBJECT_0) {
            break;
        }
        if (staging_dir_exceeds_budget(dst_dir, kMaxApkBundleUncompressedBytes)) {
            exceeded_budget = true;
            (void)TerminateProcess(pi.hProcess, 1u);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            break;
        }
        if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
            canceled = true;
            (void)TerminateProcess(pi.hProcess, 1u);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            break;
        }
        if (GetTickCount64() >= deadline_ms) {
            timed_out = true;
            (void)TerminateProcess(pi.hProcess, 1u);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            break;
        }
    }

    DWORD exit_code = 1u;
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exceeded_budget) {
        return std::unexpected("Split APK bundle exceeded 4 GiB uncompressed cap or created symlink during extraction");
    }
    if (canceled) {
        return std::unexpected("Split APK bundle extraction canceled");
    }
    if (timed_out) {
        return std::unexpected("Split APK bundle extraction timed out");
    }
    if (exit_code != 0u) {
        return std::unexpected("System32\\tar.exe failed extracting split APK bundle (exit " +
                               std::to_string(exit_code) + ")");
    }
    return {};
}

bool verify_extracted_regular_file(
    const std::filesystem::path& canon_root,
    const std::filesystem::path& candidate) noexcept {
    const DWORD attrs = GetFileAttributesW(candidate.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(candidate, ec) || ec) {
        return false;
    }
    const auto canon_file = std::filesystem::canonical(candidate, ec);
    if (ec) {
        return false;
    }
    // Check that every path component of canon_root is a prefix of canon_file.
    auto it_r = canon_root.begin();
    auto it_f = canon_file.begin();
    for (; it_r != canon_root.end(); ++it_r, ++it_f) {
        if (it_f == canon_file.end() || *it_r != *it_f) {
            return false;
        }
    }
    return it_f != canon_file.end();
}

} // namespace

StagedApkBundle::~StagedApkBundle() noexcept {
    cleanup();
}

StagedApkBundle::StagedApkBundle(StagedApkBundle&& other) noexcept
    : staging_dir(std::move(other.staging_dir)),
      apk_paths(std::move(other.apk_paths)),
      obb_files(std::move(other.obb_files)) {
    other.staging_dir.clear();
}

StagedApkBundle& StagedApkBundle::operator=(StagedApkBundle&& other) noexcept {
    if (this != &other) {
        cleanup();
        staging_dir = std::move(other.staging_dir);
        apk_paths = std::move(other.apk_paths);
        obb_files = std::move(other.obb_files);
        other.staging_dir.clear();
    }
    return *this;
}

void StagedApkBundle::cleanup() noexcept {
    if (!staging_dir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(staging_dir, ec);
        staging_dir.clear();
    }
    apk_paths.clear();
    obb_files.clear();
}

std::expected<StagedApkBundle, std::string> stage_apk_bundle_for_install(
    const std::filesystem::path& bundle_path,
    const std::atomic<bool>* cancel) {
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        return std::unexpected("Split APK staging canceled");
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(bundle_path, ec) || ec) {
        return std::unexpected("Split APK bundle file not found or unreadable");
    }
    const uint64_t fsize = std::filesystem::file_size(bundle_path, ec);
    if (ec || fsize < 22ULL || fsize > kMaxApkBundleUncompressedBytes) {
        return std::unexpected("Split APK bundle size is invalid or exceeds 4 GiB cap");
    }

    // Read tail slice (<= 2 MiB) sufficient for EOCD + 512-entry Central Directory.
    constexpr uint64_t kMaxTailRead = 2ULL * 1024ULL * 1024ULL;
    const uint64_t read_len = std::min<uint64_t>(fsize, kMaxTailRead);
    const uint64_t read_off = fsize - read_len;

    std::vector<uint8_t> tail(static_cast<size_t>(read_len));
    {
        std::ifstream ifs(bundle_path, std::ios::binary);
        if (!ifs.is_open()) {
            return std::unexpected("Unable to open split APK bundle for ZIP pre-validation");
        }
        ifs.seekg(static_cast<std::streamoff>(read_off), std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(read_len))) {
            return std::unexpected("Failed reading ZIP Central Directory from split APK bundle");
        }
    }

    // Review Focus #4: Pre-validate ZIP Central Directory BEFORE invoking System32\tar.exe.
    const auto entries = parse_zip_central_directory(tail, fsize);
    if (!entries.has_value()) {
        return std::unexpected("Rejected split APK bundle: " + entries.error());
    }
    const auto plan = plan_split_apk_bundle(*entries);
    if (!plan.has_value()) {
        return std::unexpected("Rejected split APK bundle: " + plan.error());
    }

    const auto tar_exe = find_system32_tar_exe();
    if (tar_exe.empty()) {
        return std::unexpected("Windows System32\\tar.exe is unavailable to extract split APK bundle");
    }

    std::vector<std::string> to_extract = plan->apk_entries;
    for (const auto& [obb_rel, _remote] : plan->obb_entries) {
        to_extract.push_back(obb_rel);
    }

    // Cross-check each selected entry's Local File Header against the Central Directory
    // before invoking System32\tar.exe (blocks CD-vs-LFH spoofing).
    std::unordered_map<std::string, const ZipEntryMeta*> entry_by_path;
    entry_by_path.reserve(entries->size());
    for (const auto& meta : *entries) {
        entry_by_path.emplace(meta.path, &meta);
    }
    {
        std::ifstream ifs(bundle_path, std::ios::binary);
        if (!ifs.is_open()) {
            return std::unexpected("Unable to open split APK bundle for Local File Header verification");
        }
        std::vector<uint8_t> lfh_buf;
        for (const auto& rel : to_extract) {
            const auto it = entry_by_path.find(rel);
            if (it == entry_by_path.end()) {
                return std::unexpected("Planned entry missing from ZIP Central Directory: " + rel);
            }
            const ZipEntryMeta& meta = *it->second;
            const size_t lfh_need = 30u + meta.path.size();
            if (meta.local_header_offset > fsize || fsize - meta.local_header_offset < lfh_need) {
                return std::unexpected("ZIP Local File Header lies outside archive bounds: " + rel);
            }
            lfh_buf.resize(lfh_need);
            ifs.seekg(static_cast<std::streamoff>(meta.local_header_offset), std::ios::beg);
            if (!ifs.read(reinterpret_cast<char*>(lfh_buf.data()), static_cast<std::streamsize>(lfh_need))) {
                return std::unexpected("Failed reading ZIP Local File Header: " + rel);
            }
            if (const auto chk = verify_zip_local_file_header(lfh_buf, meta); !chk.has_value()) {
                return std::unexpected("Rejected split APK bundle: " + chk.error());
            }
        }
    }

    const uint64_t seq = g_stage_seq.fetch_add(1ULL, std::memory_order_relaxed);
    const std::string dir_name =
        "qiv_apk_stage_" + std::to_string(GetCurrentProcessId()) + "_" +
        generate_stage_nonce_hex() + "_" + std::to_string(seq);
    StagedApkBundle staged{};
    staged.staging_dir = std::filesystem::temp_directory_path(ec) / dir_name;
    if (ec || !std::filesystem::create_directories(staged.staging_dir, ec) || ec) {
        return std::unexpected("Failed creating temporary staging directory for split APK bundle");
    }

    if (const auto ext = run_system32_tar_extract(
            tar_exe, bundle_path, staged.staging_dir, to_extract, cancel);
        !ext.has_value()) {
        return std::unexpected(ext.error());
    }

    const auto canon_root = std::filesystem::canonical(staged.staging_dir, ec);
    if (ec) {
        return std::unexpected("Failed resolving canonical staging directory");
    }

    std::unordered_set<std::wstring> expected_canon_files;
    expected_canon_files.reserve(to_extract.size());
    uint64_t total_extracted_bytes = 0ULL;

    auto verify_and_account = [&](const std::string& rel) -> std::expected<std::filesystem::path, std::string> {
        const auto wide_rel = utf8_to_wide_strict(rel);
        if (!wide_rel.has_value() || wide_rel->empty()) {
            return std::unexpected("Invalid UTF-8 path in extracted split APK bundle");
        }
        auto host_path = staged.staging_dir / *wide_rel;
        if (!verify_extracted_regular_file(canon_root, host_path)) {
            return std::unexpected("Extracted file failed safety verification: " + rel);
        }
        std::error_code f_ec;
        const uint64_t actual_sz = std::filesystem::file_size(host_path, f_ec);
        if (f_ec) {
            return std::unexpected("Failed measuring extracted file size: " + rel);
        }
        const auto meta_it = entry_by_path.find(rel);
        if (meta_it == entry_by_path.end() || actual_sz != meta_it->second->uncompressed_size) {
            return std::unexpected("Extracted file size disagrees with ZIP Central Directory: " + rel);
        }
        if (actual_sz > kMaxApkBundleUncompressedBytes ||
            total_extracted_bytes > kMaxApkBundleUncompressedBytes - actual_sz) {
            return std::unexpected("Extracted split APK bundle exceeds 4 GiB total byte cap");
        }
        total_extracted_bytes += actual_sz;
        const auto canon_file = std::filesystem::canonical(host_path, f_ec);
        if (f_ec) {
            return std::unexpected("Failed canonicalizing extracted file: " + rel);
        }
        expected_canon_files.insert(canon_file.wstring());
        return host_path;
    };

    for (const auto& rel : plan->apk_entries) {
        auto verified = verify_and_account(rel);
        if (!verified.has_value()) {
            return std::unexpected(verified.error());
        }
        staged.apk_paths.push_back(std::move(*verified));
    }
    for (const auto& [rel, remote_dst] : plan->obb_entries) {
        auto verified = verify_and_account(rel);
        if (!verified.has_value()) {
            return std::unexpected(verified.error());
        }
        staged.obb_files.emplace_back(std::move(*verified), remote_dst);
    }

    // Audit the full staging tree to verify no unexpected extra files or reparse points were extracted.
    uint64_t tree_bytes = 0ULL;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             staged.staging_dir, std::filesystem::directory_options::none, ec)) {
        if (ec) {
            return std::unexpected("Failed auditing extracted split APK staging directory");
        }
        const DWORD attrs = GetFileAttributesW(entry.path().c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            return std::unexpected("Extracted split APK staging directory contains forbidden reparse point");
        }
        if (entry.is_directory(ec)) {
            continue;
        }
        if (!entry.is_regular_file(ec) || ec) {
            return std::unexpected("Extracted split APK staging directory contains non-regular entry");
        }
        const auto canon_entry = std::filesystem::canonical(entry.path(), ec);
        if (ec || !expected_canon_files.contains(canon_entry.wstring())) {
            return std::unexpected("Unexpected extra file extracted into split APK staging directory");
        }
        const uint64_t sz = entry.file_size(ec);
        if (ec || sz > kMaxApkBundleUncompressedBytes ||
            tree_bytes > kMaxApkBundleUncompressedBytes - sz) {
            return std::unexpected("Split APK staging directory exceeded 4 GiB cap");
        }
        tree_bytes += sz;
    }

    return staged;
}

} // namespace qiv::app

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/apk_bundle.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace qiv::app {

namespace {

std::atomic<uint64_t> g_stage_seq{0ULL};

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    (void)MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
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
        cmdline.push_back(L' ');
        cmdline += quote_win32_arg(utf8_to_wide(entry));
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
    for (;;) {
        const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 100u);
        if (wait_rc == WAIT_OBJECT_0) {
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

    const uint64_t seq = g_stage_seq.fetch_add(1ULL, std::memory_order_relaxed);
    const std::string dir_name =
        "qiv_apk_stage_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(seq);
    StagedApkBundle staged{};
    staged.staging_dir = std::filesystem::temp_directory_path(ec) / dir_name;
    if (ec || !std::filesystem::create_directories(staged.staging_dir, ec) || ec) {
        return std::unexpected("Failed creating temporary staging directory for split APK bundle");
    }

    std::vector<std::string> to_extract = plan->apk_entries;
    for (const auto& [obb_rel, _remote] : plan->obb_entries) {
        to_extract.push_back(obb_rel);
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

    for (const auto& rel : plan->apk_entries) {
        const auto host_path = staged.staging_dir / utf8_to_wide(rel);
        if (!verify_extracted_regular_file(canon_root, host_path)) {
            return std::unexpected("Extracted APK failed safety verification: " + rel);
        }
        staged.apk_paths.push_back(host_path);
    }
    for (const auto& [rel, remote_dst] : plan->obb_entries) {
        const auto host_path = staged.staging_dir / utf8_to_wide(rel);
        if (!verify_extracted_regular_file(canon_root, host_path)) {
            return std::unexpected("Extracted OBB failed safety verification: " + rel);
        }
        staged.obb_files.emplace_back(host_path, remote_dst);
    }

    return staged;
}

} // namespace qiv::app

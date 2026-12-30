// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/gms_installer.hpp"

#include "devices/device_set.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace qiv::app {

namespace {

struct TempDirGuard {
    std::filesystem::path dir;
    ~TempDirGuard() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

struct TempFileGuard {
    std::filesystem::path file;
    bool keep = false;
    ~TempFileGuard() {
        if (!keep && !file.empty()) {
            std::error_code ec;
            std::filesystem::remove(file, ec);
        }
    }
};

struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) noexcept : h(handle) {}
    ~WinHttpHandle() {
        if (h != nullptr) {
            WinHttpCloseHandle(h);
        }
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

std::string trim_ws(std::string_view sv) {
    size_t start = 0u;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1u]))) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::optional<std::string> extract_xml_tag_value(std::string_view block, std::string_view tag_name) {
    const std::string open_prefix = "<" + std::string(tag_name);
    const std::string close_tag = "</" + std::string(tag_name) + ">";
    size_t pos = 0u;
    while (pos < block.size()) {
        const size_t open_pos = block.find(open_prefix, pos);
        if (open_pos == std::string_view::npos) {
            return std::nullopt;
        }
        const size_t after_name = open_pos + open_prefix.size();
        if (after_name < block.size()) {
            const char next = block[after_name];
            if (next != '>' && next != '/' && next != ' ' && next != '\t' && next != '\r' && next != '\n') {
                pos = after_name;
                continue;
            }
        }
        const size_t gt_pos = block.find('>', after_name);
        if (gt_pos == std::string_view::npos) {
            return std::nullopt;
        }
        // Skip self-closing tags such as <url/> or <url />.
        if (gt_pos > after_name) {
            size_t prev = gt_pos - 1u;
            while (prev > after_name &&
                   (block[prev] == ' ' || block[prev] == '\t' || block[prev] == '\r' || block[prev] == '\n')) {
                --prev;
            }
            if (block[prev] == '/') {
                pos = gt_pos + 1u;
                continue;
            }
        }
        const size_t close_pos = block.find(close_tag, gt_pos + 1u);
        if (close_pos == std::string_view::npos) {
            return std::nullopt;
        }
        return trim_ws(block.substr(gt_pos + 1u, close_pos - (gt_pos + 1u)));
    }
    return std::nullopt;
}

std::optional<std::string> extract_xml_tag_attr(
    std::string_view block,
    std::string_view tag_name,
    std::string_view attr_name) {
    const std::string open_prefix = "<" + std::string(tag_name);
    const std::string attr_prefix = std::string(attr_name) + "=\"";
    size_t pos = 0u;
    while (pos < block.size()) {
        const size_t open_pos = block.find(open_prefix, pos);
        if (open_pos == std::string_view::npos) {
            return std::nullopt;
        }
        const size_t after_name = open_pos + open_prefix.size();
        if (after_name < block.size()) {
            const char next = block[after_name];
            if (next != '>' && next != '/' && next != ' ' && next != '\t' && next != '\r' && next != '\n') {
                pos = after_name;
                continue;
            }
        }
        const size_t gt_pos = block.find('>', after_name);
        if (gt_pos == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view attrs = block.substr(after_name, gt_pos - after_name);
        const size_t ap = attrs.find(attr_prefix);
        if (ap != std::string_view::npos) {
            const size_t val_start = ap + attr_prefix.size();
            const size_t val_end = attrs.find('"', val_start);
            if (val_end != std::string_view::npos) {
                return std::string(attrs.substr(val_start, val_end - val_start));
            }
        }
        pos = gt_pos + 1u;
    }
    return std::nullopt;
}

uint32_t parse_u32_or_zero(const std::optional<std::string>& s) noexcept {
    if (!s.has_value() || s->empty()) {
        return 0u;
    }
    uint32_t val = 0u;
    const auto [ptr, ec] = std::from_chars(s->data(), s->data() + s->size(), val);
    return (ec == std::errc{} && ptr == s->data() + s->size()) ? val : 0u;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring w(static_cast<size_t>(n), L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) {
        return {};
    }
    const int n = WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string s(static_cast<size_t>(n), '\0');
    (void)WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

struct ParsedHttpsUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
};

std::expected<ParsedHttpsUrl, std::string> crack_trusted_url(std::string_view url) {
    if (!is_trusted_google_sdk_url(url)) {
        return std::unexpected("Refusing untrusted download URL: " + std::string(url));
    }
    const std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host_buf[256]{};
    wchar_t path_buf[2048]{};
    uc.lpszHostName = host_buf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host_buf));
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path_buf));
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0u, &uc)) {
        return std::unexpected("Failed parsing download URL");
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
        return std::unexpected("Only HTTPS downloads are permitted");
    }
    ParsedHttpsUrl out{};
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    out.port = uc.nPort;
    return out;
}

struct ScopedActiveHttpRequest {
    std::mutex* mu = nullptr;
    void** slot = nullptr;
    HINTERNET h = nullptr;

    ScopedActiveHttpRequest(std::mutex* m, void** s, HINTERNET req) : mu(m), slot(s), h(req) {
        if (mu != nullptr && slot != nullptr && h != nullptr) {
            std::lock_guard lock(*mu);
            *slot = h;
        }
    }
    ~ScopedActiveHttpRequest() {
        HINTERNET to_close = h;
        if (mu != nullptr && slot != nullptr) {
            std::lock_guard lock(*mu);
            if (*slot == h) {
                *slot = nullptr;
            } else {
                // cancel() already claimed and closed this request handle.
                to_close = nullptr;
            }
        }
        if (to_close != nullptr) {
            WinHttpCloseHandle(to_close);
        }
    }
    ScopedActiveHttpRequest(const ScopedActiveHttpRequest&) = delete;
    ScopedActiveHttpRequest& operator=(const ScopedActiveHttpRequest&) = delete;
};

template <typename SinkFn>
std::expected<void, std::string> winhttp_get_stream(
    std::string_view url,
    const std::atomic<bool>& cancel_flag,
    std::mutex* active_http_mu,
    void** active_http_req,
    SinkFn&& on_chunk,
    uint64_t* out_content_length = nullptr) {
    WinHttpHandle session(WinHttpOpen(
        L"QivPlayer-GmsInstaller/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0u));
    if (session.h == nullptr) {
        return std::unexpected("WinHttpOpen failed");
    }
    (void)WinHttpSetTimeouts(session.h, 15000, 15000, 30000, 30000);
    DWORD tls_flags = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    (void)WinHttpSetOption(session.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls_flags, sizeof(tls_flags));

    constexpr int kMaxRedirects = 5;
    std::string current_url(url);

    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected("Cancelled by user");
        }
        auto parsed = crack_trusted_url(current_url);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }

        WinHttpHandle connect(WinHttpConnect(session.h, parsed->host.c_str(), parsed->port, 0u));
        if (connect.h == nullptr) {
            return std::unexpected("WinHttpConnect failed");
        }
        HINTERNET raw_req = WinHttpOpenRequest(
            connect.h,
            L"GET",
            parsed->path.c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE);
        if (raw_req == nullptr) {
            return std::unexpected("WinHttpOpenRequest failed");
        }
        ScopedActiveHttpRequest req(active_http_mu, active_http_req, raw_req);

        // Disable automatic redirects so every hop is re-validated against the dl.google.com allowlist.
        DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        (void)WinHttpSetOption(
            req.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected("Cancelled by user");
        }
        if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0u, WINHTTP_NO_REQUEST_DATA, 0u, 0u, 0u) ||
            !WinHttpReceiveResponse(req.h, nullptr)) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                return std::unexpected("Cancelled by user");
            }
            return std::unexpected("HTTPS request failed (check internet connection)");
        }

        DWORD status_code = 0u;
        DWORD status_sz = sizeof(status_code);
        if (!WinHttpQueryHeaders(
                req.h,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                &status_code,
                &status_sz,
                WINHTTP_NO_HEADER_INDEX)) {
            return std::unexpected("Failed reading HTTP status code");
        }

        if (status_code == 301u || status_code == 302u || status_code == 303u ||
            status_code == 307u || status_code == 308u) {
            if (hop == kMaxRedirects) {
                return std::unexpected("Too many HTTP redirects while downloading Google SDK");
            }
            wchar_t loc_buf[2048]{};
            DWORD loc_sz = sizeof(loc_buf);
            if (!WinHttpQueryHeaders(
                    req.h,
                    WINHTTP_QUERY_LOCATION,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    loc_buf,
                    &loc_sz,
                    WINHTTP_NO_HEADER_INDEX)) {
                return std::unexpected("HTTP redirect missing Location header");
            }
            const std::string loc_utf8 = wide_to_utf8(loc_buf);
            auto next_url = resolve_trusted_redirect_url(current_url, loc_utf8);
            if (!next_url.has_value()) {
                return std::unexpected(next_url.error());
            }
            current_url = std::move(*next_url);
            continue;
        }

        if (status_code != 200u) {
            return std::unexpected("Unexpected HTTP status " + std::to_string(status_code));
        }

        if (out_content_length != nullptr) {
            wchar_t len_buf[64]{};
            DWORD len_sz = sizeof(len_buf);
            if (WinHttpQueryHeaders(
                    req.h,
                    WINHTTP_QUERY_CONTENT_LENGTH,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    len_buf,
                    &len_sz,
                    WINHTTP_NO_HEADER_INDEX)) {
                *out_content_length = _wcstoui64(len_buf, nullptr, 10);
            }
        }

        std::vector<uint8_t> buf(65536u);
        for (;;) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                return std::unexpected("Cancelled by user");
            }
            DWORD avail = 0u;
            if (!WinHttpQueryDataAvailable(req.h, &avail)) {
                if (cancel_flag.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled by user");
                }
                return std::unexpected("WinHttpQueryDataAvailable failed");
            }
            if (avail == 0u) {
                break;
            }
            const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
            DWORD read_now = 0u;
            if (!WinHttpReadData(req.h, buf.data(), to_read, &read_now)) {
                if (cancel_flag.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled by user");
                }
                return std::unexpected("WinHttpReadData failed");
            }
            if (read_now == 0u) {
                break;
            }
            if (!on_chunk(buf.data(), static_cast<size_t>(read_now))) {
                return std::unexpected("Download interrupted or write failed");
            }
        }
        return {};
    }
    return std::unexpected("Too many HTTP redirects");
}

std::expected<void, std::string> extract_zip_with_windows_tar(
    const std::filesystem::path& zip_path,
    const std::filesystem::path& dest_dir,
    const std::atomic<bool>& cancel_flag) {
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        return std::unexpected("Failed creating extract directory: " + dest_dir.string());
    }

    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return std::unexpected("Failed locating System32 directory");
    }
    const std::filesystem::path tar_exe = std::filesystem::path(sys_dir) / "tar.exe";
    if (!std::filesystem::is_regular_file(tar_exe, ec)) {
        return std::unexpected("Windows tar.exe not found at " + tar_exe.string());
    }

    std::wstring cmdline = L"\"" + tar_exe.wstring() + L"\" -xf \"" + zip_path.wstring() +
                           L"\" -C \"" + dest_dir.wstring() + L"\"";
    std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            tar_exe.c_str(), cmd_mut.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &si, &pi)) {
        return std::unexpected("Failed launching Windows tar.exe to extract archive");
    }

    for (;;) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            TerminateProcess(pi.hProcess, 1u);
            WaitForSingleObject(pi.hProcess, 3000u);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return std::unexpected("Cancelled by user");
        }
        if (WaitForSingleObject(pi.hProcess, 100u) == WAIT_OBJECT_0) {
            break;
        }
    }

    DWORD exit_code = 1u;
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exit_code != 0u) {
        return std::unexpected("Archive extraction failed with exit code " + std::to_string(exit_code));
    }
    return {};
}

} // namespace

std::optional<std::filesystem::path> find_extracted_system_image(const std::filesystem::path& root) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        std::error_code stat_ec;
        if (entry.is_symlink(stat_ec) || stat_ec) {
            continue;
        }
        if (!entry.is_regular_file(stat_ec) || stat_ec) {
            continue;
        }
        const std::string name = to_lower_ascii(entry.path().filename().string());
        if (name == "system.img" || name == "super.img") {
            return entry.path();
        }
    }
    return std::nullopt;
}

namespace {

std::expected<void, std::string> create_sparse_blank_image(
    const std::filesystem::path& path,
    uint64_t size_bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0u,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return std::unexpected("Failed creating blank overlay image: " + path.string());
    }
    DWORD bytes_ret = 0u;
    (void)DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0u, nullptr, 0u, &bytes_ret, nullptr);
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(size_bytes);
    const bool ok = (SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0) && (SetEndOfFile(h) != 0);
    CloseHandle(h);
    if (!ok) {
        std::filesystem::remove(path, ec);
        return std::unexpected("Failed sizing sparse overlay image: " + path.string());
    }
    return {};
}

} // namespace

bool is_trusted_google_sdk_url(std::string_view url) noexcept {
    static constexpr std::string_view kAllowedPrefix = "https://dl.google.com/android/repository/";
    if (!url.starts_with(kAllowedPrefix) || url.size() <= kAllowedPrefix.size() || url.size() > 1024u) {
        return false;
    }
    if (url.find("..") != std::string_view::npos || url.find('@') != std::string_view::npos) {
        return false;
    }
    for (char c : url) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20u || uc >= 0x7Fu) {
            return false;
        }
    }
    return true;
}

std::expected<std::string, std::string> resolve_trusted_redirect_url(
    std::string_view current_url,
    std::string_view location_header) {
    if (!is_trusted_google_sdk_url(current_url)) {
        return std::unexpected("Refusing redirect from untrusted source URL");
    }
    const std::string loc = trim_ws(location_header);
    if (loc.empty()) {
        return std::unexpected("Empty HTTP redirect Location header");
    }
    std::string candidate;
    if (loc.starts_with('/') && !loc.starts_with("//")) {
        candidate = "https://dl.google.com" + loc;
    } else {
        candidate = loc;
    }
    if (!is_trusted_google_sdk_url(candidate)) {
        return std::unexpected("Refusing untrusted redirect URL: " + candidate);
    }
    return candidate;
}

std::expected<SdkImageDescriptor, std::string> parse_sdk_playstore_manifest(
    std::string_view xml,
    std::string_view api_level,
    std::string_view abi) {
    struct RankedCandidate {
        int channel_tier = 1; // 0 = stable (channel-0 or omitted), 1 = preview/other
        uint32_t rev_major = 0u;
        uint32_t rev_minor = 0u;
        uint32_t rev_micro = 0u;
        SdkImageDescriptor desc{};
    };
    std::optional<RankedCandidate> best;

    size_t pos = 0u;
    while (pos < xml.size()) {
        const size_t start = xml.find("<remotePackage", pos);
        if (start == std::string_view::npos) {
            break;
        }
        const size_t end = xml.find("</remotePackage>", start);
        if (end == std::string_view::npos) {
            break;
        }
        const std::string_view block = xml.substr(start, end - start);
        pos = end + 16u;

        // Require exact google_apis_playstore variant (exclude _ps16k / tablet variants).
        if (const auto pkg_path = extract_xml_tag_attr(block, "remotePackage", "path")) {
            if (pkg_path->find(";google_apis_playstore;") == std::string::npos) {
                continue;
            }
        }
        if (const auto tag_block = extract_xml_tag_value(block, "tag")) {
            const auto tag_id = extract_xml_tag_value(*tag_block, "id");
            if (!tag_id.has_value() || *tag_id != "google_apis_playstore") {
                continue;
            }
        }

        const auto blk_api = extract_xml_tag_value(block, "api-level");
        const auto blk_abi = extract_xml_tag_value(block, "abi");
        if (!blk_api.has_value() || !blk_abi.has_value() ||
            *blk_api != api_level || *blk_abi != abi) {
            continue;
        }

        // Verify checksum algorithm is SHA-1 when type attribute is specified.
        if (const auto chk_type = extract_xml_tag_attr(block, "checksum", "type")) {
            if (to_lower_ascii(*chk_type) != "sha1") {
                continue;
            }
        }

        const auto blk_url = extract_xml_tag_value(block, "url");
        const auto blk_sha1 = extract_xml_tag_value(block, "checksum");
        const auto blk_size = extract_xml_tag_value(block, "size");
        if (!blk_url.has_value() || !blk_sha1.has_value() || !blk_size.has_value() ||
            blk_sha1->size() != 40u) {
            continue;
        }

        std::string full_url = *blk_url;
        if (!full_url.starts_with("https://")) {
            full_url.insert(0u, kGooglePlayStoreBaseUrl);
        }
        if (!is_trusted_google_sdk_url(full_url)) {
            continue;
        }

        uint64_t sz = 0ULL;
        const auto [ptr, ec] = std::from_chars(
            blk_size->data(), blk_size->data() + blk_size->size(), sz);
        if (ec != std::errc{} || ptr != blk_size->data() + blk_size->size() || sz == 0ULL) {
            continue;
        }

        int channel_tier = 0;
        if (const auto ch_ref = extract_xml_tag_attr(block, "channelRef", "ref")) {
            channel_tier = (*ch_ref == "channel-0") ? 0 : 1;
        }

        uint32_t rev_major = 0u;
        uint32_t rev_minor = 0u;
        uint32_t rev_micro = 0u;
        if (const auto rev_block = extract_xml_tag_value(block, "revision")) {
            rev_major = parse_u32_or_zero(extract_xml_tag_value(*rev_block, "major"));
            rev_minor = parse_u32_or_zero(extract_xml_tag_value(*rev_block, "minor"));
            rev_micro = parse_u32_or_zero(extract_xml_tag_value(*rev_block, "micro"));
        }

        RankedCandidate cand{};
        cand.channel_tier = channel_tier;
        cand.rev_major = rev_major;
        cand.rev_minor = rev_minor;
        cand.rev_micro = rev_micro;
        cand.desc.api_level = *blk_api;
        cand.desc.abi = *blk_abi;
        cand.desc.url = std::move(full_url);
        cand.desc.sha1_hex = to_lower_ascii(*blk_sha1);
        cand.desc.size_bytes = sz;

        const bool is_better = !best.has_value() ||
            (cand.channel_tier < best->channel_tier) ||
            (cand.channel_tier == best->channel_tier &&
             std::tie(cand.rev_major, cand.rev_minor, cand.rev_micro) >
                 std::tie(best->rev_major, best->rev_minor, best->rev_micro));
        if (is_better) {
            best = std::move(cand);
        }
    }

    if (best.has_value()) {
        return std::move(best->desc);
    }

    return std::unexpected(
        "No matching Android API " + std::string(api_level) + " (" + std::string(abi) +
        ") Play Store package found in SDK manifest");
}

std::expected<std::string, std::string> compute_file_sha1_hex(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return std::unexpected("Unable to open file for SHA-1 verification: " + path.string());
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0u) != 0) {
        return std::unexpected("BCryptOpenAlgorithmProvider(SHA1) failed");
    }
    struct AlgGuard {
        BCRYPT_ALG_HANDLE h = nullptr;
        ~AlgGuard() { if (h != nullptr) { BCryptCloseAlgorithmProvider(h, 0u); } }
    } alg_guard{alg};

    DWORD hash_obj_len = 0u;
    DWORD hash_len = 0u;
    DWORD cb_data = 0u;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hash_obj_len), sizeof(hash_obj_len), &cb_data, 0u) != 0 ||
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(hash_len), &cb_data, 0u) != 0 ||
        hash_len != 20u) {
        return std::unexpected("BCryptGetProperty(SHA1) failed");
    }

    std::vector<uint8_t> hash_obj(hash_obj_len);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(alg, &hash, hash_obj.data(), hash_obj_len, nullptr, 0u, 0u) != 0) {
        return std::unexpected("BCryptCreateHash(SHA1) failed");
    }
    struct HashGuard {
        BCRYPT_HASH_HANDLE h = nullptr;
        ~HashGuard() { if (h != nullptr) { BCryptDestroyHash(h); } }
    } hash_guard{hash};

    std::vector<uint8_t> buf(65536u);
    while (ifs) {
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (BCryptHashData(hash, buf.data(), static_cast<ULONG>(got), 0u) != 0) {
                return std::unexpected("BCryptHashData failed");
            }
        }
    }
    if (!ifs.eof() && ifs.fail()) {
        return std::unexpected("I/O error while reading file for SHA-1");
    }

    std::array<uint8_t, 20> digest{};
    if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0u) != 0) {
        return std::unexpected("BCryptFinishHash failed");
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(40u);
    for (uint8_t b : digest) {
        hex.push_back(kHex[(b >> 4) & 0x0Fu]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return hex;
}

std::expected<void, std::string> verify_file_sha1(
    const std::filesystem::path& path,
    std::string_view expected_sha1_hex) {
    const std::string expected = to_lower_ascii(expected_sha1_hex);
    if (expected.size() != 40u) {
        return std::unexpected("Malformed expected SHA-1 checksum");
    }
    auto actual = compute_file_sha1_hex(path);
    if (!actual.has_value()) {
        return std::unexpected(actual.error());
    }
    if (*actual != expected) {
        return std::unexpected("SHA-1 checksum mismatch (expected " + expected + ", got " + *actual + ")");
    }
    return {};
}

std::expected<void, std::string> pack_gms_overlay_via_microvm(
    const std::filesystem::path& kernel_path,
    const std::filesystem::path& packer_initramfs_path,
    const std::filesystem::path& source_image_path,
    const std::filesystem::path& output_overlay_path,
    const std::atomic<bool>& cancel_flag,
    std::string* out_serial_diag) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(kernel_path, ec) || ec) {
        return std::unexpected("Missing Linux kernel for GMS packer: " + kernel_path.string());
    }
    if (!std::filesystem::is_regular_file(packer_initramfs_path, ec) || ec) {
        return std::unexpected("Missing GMS packer initramfs: " + packer_initramfs_path.string());
    }
    if (!std::filesystem::is_regular_file(source_image_path, ec) || ec) {
        return std::unexpected("Missing source GMS image: " + source_image_path.string());
    }

    const auto tmp_overlay = output_overlay_path.parent_path() /
                             (output_overlay_path.filename().string() + ".tmp");
    TempFileGuard tmp_guard{tmp_overlay, false};

    constexpr uint64_t kOverlaySizeBytes = 1024ULL * 1024ULL * 1024ULL; // Sparse 1024 MiB ext4
    if (auto mk = create_sparse_blank_image(tmp_overlay, kOverlaySizeBytes); !mk.has_value()) {
        return std::unexpected(mk.error());
    }

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = kernel_path;
    vcfg.initramfs_path = packer_initramfs_path;
    vcfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet";
    vcfg.vcpu_count = 2u;
    vcfg.initial_ram_bytes = 256ULL << 20;
    vcfg.max_ram_bytes = 256ULL << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 65536u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    if (!vm_res.has_value()) {
        return std::unexpected("GMS packer VM creation failed: " + vm_res.error());
    }
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {source_image_path, true},
        {tmp_overlay, false},
    };
    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    if (!ds_res.has_value()) {
        return std::unexpected("GMS packer DeviceSet failed: " + ds_res.error());
    }
    auto devices = std::move(*ds_res);
    qiv::devices::VmBeforeDeviceSetGuard vm_dev_guard(vm.get(), devices.get());

    devices->start();
    vm->start();

    bool pack_ok = false;
    bool pack_err = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (std::chrono::steady_clock::now() < deadline) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            break;
        }
        {
            std::lock_guard lock(serial_mu);
            if (serial_log.find("QIV_GMS_PACK_OK") != std::string::npos) {
                pack_ok = true;
                break;
            }
            if (serial_log.find("QIV_GMS_PACK_ERR") != std::string::npos) {
                pack_err = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    vm_dev_guard.teardown();
    devices.reset();
    vm.reset();

    if (out_serial_diag != nullptr) {
        std::lock_guard lock(serial_mu);
        *out_serial_diag = serial_log;
    }

    if (cancel_flag.load(std::memory_order_acquire)) {
        return std::unexpected("Cancelled by user");
    }
    if (!pack_ok) {
        std::string tail;
        {
            std::lock_guard lock(serial_mu);
            const size_t keep = std::min<size_t>(serial_log.size(), 500u);
            tail = serial_log.substr(serial_log.size() - keep);
        }
        return std::unexpected(
            std::string(pack_err ? "GMS overlay packer reported an error: " : "GMS overlay packer timed out: ") + tail);
    }

    std::filesystem::remove(output_overlay_path, ec);
    ec.clear();
    std::filesystem::rename(tmp_overlay, output_overlay_path, ec);
    if (ec) {
        return std::unexpected("Failed moving finished GMS overlay into place: " + ec.message());
    }
    tmp_guard.keep = true;
    return {};
}

GmsOverlayInstaller::~GmsOverlayInstaller() {
    cancel();
    wait();
}

void GmsOverlayInstaller::set_progress(
    GmsInstallStage stage,
    uint64_t done,
    uint64_t total,
    std::string status,
    std::string err) {
    std::lock_guard lock(mu_);
    progress_.stage = stage;
    progress_.bytes_done = done;
    progress_.bytes_total = total;
    progress_.status_text = std::move(status);
    progress_.error_text = std::move(err);
}

GmsInstallProgress GmsOverlayInstaller::progress() const {
    std::lock_guard lock(mu_);
    return progress_;
}

void GmsOverlayInstaller::cancel() noexcept {
    cancel_flag_.store(true, std::memory_order_release);
    HINTERNET h = nullptr;
    {
        std::lock_guard lock(active_http_mu_);
        if (active_http_req_ != nullptr) {
            h = static_cast<HINTERNET>(active_http_req_);
            active_http_req_ = nullptr;
        }
    }
    if (h != nullptr) {
        WinHttpCloseHandle(h);
    }
}

void GmsOverlayInstaller::wait() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

std::expected<void, std::string> validate_play_flow_policy(
    PlayFlowPolicy policy,
    bool disclaimer_accepted) {
    if (policy == PlayFlowPolicy::Disabled) {
        return std::unexpected(
            "Experimental Google Play integration is disabled in public production builds "
            "pending licensing review.");
    }
    if (!disclaimer_accepted) {
        return std::unexpected(
            "User must review the applicable Google terms and confirm authorized use before proceeding");
    }
    return {};
}

std::expected<void, std::string> GmsOverlayInstaller::start_sdk_install(const GmsInstallRequest& req) {
    if (auto pol = validate_play_flow_policy(kPlayFlowPolicy, req.disclaimer_accepted); !pol.has_value()) {
        return std::unexpected(pol.error());
    }
    if (req.output_overlay_path.empty()) {
        return std::unexpected("Missing output GMS overlay path");
    }
    std::error_code ec;
    if (req.kernel_path.empty() || !std::filesystem::is_regular_file(req.kernel_path, ec) || ec) {
        return std::unexpected("Missing QivPlayer Linux kernel for Play Store packer: " +
                               req.kernel_path.string());
    }
    if (req.packer_initramfs_path.empty() ||
        !std::filesystem::is_regular_file(req.packer_initramfs_path, ec) || ec) {
        return std::unexpected("Missing GMS packer initramfs (build via tools/wsl-kernel.ps1): " +
                               req.packer_initramfs_path.string());
    }
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return std::unexpected("A Google Play Store installation is already in progress");
    }
    wait();
    cancel_flag_.store(false, std::memory_order_release);
    set_progress(GmsInstallStage::ResolvingManifest, 0ULL, 0ULL, "Fetching official Android 16 SDK manifest...");
    worker_ = std::thread([this, req]() { run_sdk_worker(req); });
    return {};
}

std::expected<void, std::string> GmsOverlayInstaller::start_local_source_install(const GmsInstallRequest& req) {
    if (auto pol = validate_play_flow_policy(kPlayFlowPolicy, req.disclaimer_accepted); !pol.has_value()) {
        return std::unexpected(pol.error());
    }
    std::error_code ec;
    if (req.local_source_path.empty() ||
        std::filesystem::is_symlink(req.local_source_path, ec) || ec ||
        !std::filesystem::is_regular_file(req.local_source_path, ec) || ec) {
        return std::unexpected("Selected local Play Store/GApps source is missing or not a regular file: " +
                               req.local_source_path.string());
    }
    if (req.output_overlay_path.empty()) {
        return std::unexpected("Missing output GMS overlay path");
    }
    if (req.kernel_path.empty() || !std::filesystem::is_regular_file(req.kernel_path, ec) || ec) {
        return std::unexpected("Missing QivPlayer Linux kernel for Play Store packer: " +
                               req.kernel_path.string());
    }
    if (req.packer_initramfs_path.empty() ||
        !std::filesystem::is_regular_file(req.packer_initramfs_path, ec) || ec) {
        return std::unexpected("Missing GMS packer initramfs (build via tools/wsl-kernel.ps1): " +
                               req.packer_initramfs_path.string());
    }
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return std::unexpected("A Google Play Store installation is already in progress");
    }
    wait();
    cancel_flag_.store(false, std::memory_order_release);
    set_progress(GmsInstallStage::ExtractingArchive, 0ULL, 0ULL, "Preparing local Play Store source...");
    worker_ = std::thread([this, req]() { run_local_worker(req); });
    return {};
}

void GmsOverlayInstaller::run_sdk_worker(const GmsInstallRequest& req) noexcept {
    struct RunGuard {
        std::atomic<bool>& flag;
        ~RunGuard() { flag.store(false, std::memory_order_release); }
    } guard{running_};

    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    TempDirGuard work_guard{
        req.output_overlay_path.parent_path() / (".qiv_gms_tmp_" + std::to_string(tick))
    };
    std::error_code ec;
    std::filesystem::create_directories(work_guard.dir, ec);

    std::string manifest_xml;
    auto mf_res = winhttp_get_stream(
        kGooglePlayStoreManifestUrl,
        cancel_flag_,
        &active_http_mu_,
        &active_http_req_,
        [&](const uint8_t* data, size_t len) -> bool {
            if (manifest_xml.size() + len > 8u * 1024u * 1024u) {
                return false;
            }
            manifest_xml.append(reinterpret_cast<const char*>(data), len);
            return true;
        });
    if (!mf_res.has_value()) {
        set_progress(
            cancel_flag_.load() ? GmsInstallStage::Cancelled : GmsInstallStage::Failed,
            0ULL, 0ULL, "Failed fetching SDK manifest", mf_res.error());
        return;
    }

    auto desc_res = parse_sdk_playstore_manifest(manifest_xml, req.api_level, req.abi);
    if (!desc_res.has_value()) {
        set_progress(GmsInstallStage::Failed, 0ULL, 0ULL, "SDK manifest lookup failed", desc_res.error());
        return;
    }
    const auto& desc = *desc_res;

    const auto zip_path = work_guard.dir / "sdk_playstore.zip.part";
    uint64_t downloaded = 0ULL;
    set_progress(
        GmsInstallStage::Downloading, 0ULL, desc.size_bytes,
        "Downloading official Android " + desc.api_level + " Play Store package...");
    {
        std::ofstream ofs(zip_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            set_progress(GmsInstallStage::Failed, 0ULL, desc.size_bytes, "Disk write error",
                         "Cannot create temporary download file");
            return;
        }
        uint64_t content_len = desc.size_bytes;
        auto dl_res = winhttp_get_stream(
            desc.url,
            cancel_flag_,
            &active_http_mu_,
            &active_http_req_,
            [&](const uint8_t* data, size_t len) -> bool {
                ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
                if (!ofs.good()) {
                    return false;
                }
                downloaded += len;
                set_progress(
                    GmsInstallStage::Downloading, downloaded, std::max(content_len, downloaded),
                    "Downloading official Android " + desc.api_level + " Play Store package...");
                return true;
            },
            &content_len);
        ofs.close();
        if (!dl_res.has_value()) {
            set_progress(
                cancel_flag_.load() ? GmsInstallStage::Cancelled : GmsInstallStage::Failed,
                downloaded, content_len, "Download stopped", dl_res.error());
            return;
        }
    }

    set_progress(GmsInstallStage::VerifyingChecksum, downloaded, desc.size_bytes, "Verifying SHA-1 integrity...");
    if (auto v = verify_file_sha1(zip_path, desc.sha1_hex); !v.has_value()) {
        set_progress(GmsInstallStage::Failed, downloaded, desc.size_bytes, "Checksum mismatch", v.error());
        return;
    }

    set_progress(GmsInstallStage::ExtractingArchive, downloaded, desc.size_bytes, "Extracting Android 16 system image...");
    const auto extract_dir = work_guard.dir / "extracted";
    if (auto ex = extract_zip_with_windows_tar(zip_path, extract_dir, cancel_flag_); !ex.has_value()) {
        set_progress(
            cancel_flag_.load() ? GmsInstallStage::Cancelled : GmsInstallStage::Failed,
            downloaded, desc.size_bytes, "Extraction failed", ex.error());
        return;
    }

    const auto sys_img = find_extracted_system_image(extract_dir);
    if (!sys_img.has_value()) {
        set_progress(GmsInstallStage::Failed, downloaded, desc.size_bytes, "Invalid archive",
                     "Downloaded archive did not contain system.img");
        return;
    }

    set_progress(GmsInstallStage::PackingOverlay, downloaded, desc.size_bytes,
                 "Packing minimal read-only Play Store overlay via QivPlayer microVM...");
    if (auto pk = pack_gms_overlay_via_microvm(
            req.kernel_path, req.packer_initramfs_path, *sys_img, req.output_overlay_path, cancel_flag_);
        !pk.has_value()) {
        set_progress(
            cancel_flag_.load() ? GmsInstallStage::Cancelled : GmsInstallStage::Failed,
            downloaded, desc.size_bytes, "Overlay packing failed", pk.error());
        return;
    }

    set_progress(GmsInstallStage::Completed, desc.size_bytes, desc.size_bytes,
                 "Google Play Store overlay installed. Restart device to activate.");
}

void GmsOverlayInstaller::run_local_worker(const GmsInstallRequest& req) noexcept {
    struct RunGuard {
        std::atomic<bool>& flag;
        ~RunGuard() { flag.store(false, std::memory_order_release); }
    } guard{running_};

    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    TempDirGuard work_guard{
        req.output_overlay_path.parent_path() / (".qiv_gms_local_" + std::to_string(tick))
    };

    std::error_code ec;
    std::filesystem::path source_img;
    if (std::filesystem::is_directory(req.local_source_path, ec)) {
        const auto found = find_extracted_system_image(req.local_source_path);
        if (!found.has_value()) {
            set_progress(GmsInstallStage::Failed, 0ULL, 0ULL, "Invalid SDK folder",
                         "No system.img found in " + req.local_source_path.string());
            return;
        }
        source_img = *found;
    } else if (to_lower_ascii(req.local_source_path.extension().string()) == ".zip") {
        set_progress(GmsInstallStage::ExtractingArchive, 0ULL, 0ULL, "Extracting local archive...");
        const auto extract_dir = work_guard.dir / "extracted";
        if (auto ex = extract_zip_with_windows_tar(req.local_source_path, extract_dir, cancel_flag_); !ex.has_value()) {
            set_progress(
                cancel_flag_.load() ? GmsInstallStage::Cancelled : GmsInstallStage::Failed,
                0ULL, 0ULL, "Extraction failed", ex.error());
            return;
        }
        const auto found = find_extracted_system_image(extract_dir);
        if (!found.has_value()) {
            set_progress(GmsInstallStage::Failed, 0ULL, 0ULL, "Unsupported ZIP",
                         "ZIP did not contain Android 16 system.img");
            return;
        }
        source_img = *found;
    } else {
        source_img = req.local_source_path;
    }

    set_progress(GmsInstallStage::PackingOverlay, 0ULL, 0ULL,
                 "Packing minimal read-only Play Store overlay via QivPlayer microVM...");
    if (auto pk = pack_gms_overlay_via_microvm(
            req.kernel_path, req.packer_initramfs_path, source_img, req.output_overlay_path, cancel_flag_);
        !pk.has_value()) {
        set_progress(
            cancel_flag_.load() ? GmsInstallStage::Cancelled : GmsInstallStage::Failed,
            0ULL, 0ULL, "Overlay packing failed", pk.error());
        return;
    }

    set_progress(GmsInstallStage::Completed, 100ULL, 100ULL,
                 "Google Play Store overlay installed. Restart device to activate.");
}

} // namespace qiv::app

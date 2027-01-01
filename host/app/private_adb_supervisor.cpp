// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/private_adb_supervisor.hpp"

#include <WinSock2.h>
#include <Windows.h>
#include <WS2tcpip.h>
#include <bcrypt.h>
#include <iphlpapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwctype>
#include <map>
#include <utility>

namespace qiv::app {

namespace {

constexpr uint16_t kDefaultGuestAdbPort = 5555u;
constexpr uint32_t kShutdownKillTimeoutMs = 2000u;
constexpr uint32_t kPollWaitSliceMs = 15u;
constexpr uint32_t kServerReadyPollMs = 25u;
constexpr uint32_t kServerForceWaitMs = 500u;
constexpr size_t kPipeChunkBytes = 4096u;
constexpr int kEphemeralPortAttempts = 16;
constexpr int kEphemeralServerLaunchRetries = 4;
constexpr int kTcpTableMaxRetries = 4;
constexpr uint32_t kIpv4LoopbackHostOrder = 0x7F000001u;

struct ScopedWinHandle {
    HANDLE h = nullptr;
    ScopedWinHandle() = default;
    explicit ScopedWinHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedWinHandle() { reset(); }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    void reset(HANDLE handle = nullptr) noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
        h = handle;
    }
};

struct ScopedSocket {
    SOCKET s = INVALID_SOCKET;
    explicit ScopedSocket(SOCKET sock) noexcept : s(sock) {}
    ~ScopedSocket() {
        if (s != INVALID_SOCKET) {
            (void)closesocket(s);
        }
    }
    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;
};

struct ScopedWsa {
    bool ok = false;
    ScopedWsa() noexcept {
        WSADATA data{};
        ok = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }
    ~ScopedWsa() {
        if (ok) {
            (void)WSACleanup();
        }
    }
    ScopedWsa(const ScopedWsa&) = delete;
    ScopedWsa& operator=(const ScopedWsa&) = delete;
};

struct ScopedEnvStrings {
    LPWCH ptr = nullptr;
    ScopedEnvStrings() noexcept : ptr(GetEnvironmentStringsW()) {}
    ~ScopedEnvStrings() {
        if (ptr != nullptr) {
            (void)FreeEnvironmentStringsW(ptr);
        }
    }
    ScopedEnvStrings(const ScopedEnvStrings&) = delete;
    ScopedEnvStrings& operator=(const ScopedEnvStrings&) = delete;

    [[nodiscard]] std::wstring_view view() const noexcept {
        if (ptr == nullptr) {
            return {};
        }
        size_t len = 0u;
        for (;;) {
            if (ptr[len] == L'\0' && ptr[len + 1u] == L'\0') {
                return std::wstring_view(ptr, len + 2u);
            }
            ++len;
        }
    }
};

struct ScopedProcAttrList {
    std::vector<std::byte> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;

    ScopedProcAttrList() = default;
    ~ScopedProcAttrList() {
        if (list != nullptr) {
            DeleteProcThreadAttributeList(list);
        }
    }
    ScopedProcAttrList(const ScopedProcAttrList&) = delete;
    ScopedProcAttrList& operator=(const ScopedProcAttrList&) = delete;

    bool init(std::span<HANDLE> inherit_handles) {
        SIZE_T needed = 0u;
        (void)InitializeProcThreadAttributeList(nullptr, 1u, 0u, &needed);
        if (needed == 0u) {
            return false;
        }
        storage.resize(needed);
        auto* attr = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (InitializeProcThreadAttributeList(attr, 1u, 0u, &needed) == FALSE) {
            storage.clear();
            return false;
        }
        list = attr;
        if (!inherit_handles.empty()) {
            const BOOL ok = UpdateProcThreadAttribute(
                list,
                0u,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherit_handles.data(),
                inherit_handles.size() * sizeof(HANDLE),
                nullptr,
                nullptr);
            if (ok == FALSE) {
                return false;
            }
        }
        return true;
    }
};

std::wstring quote_win32_arg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 2u);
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

std::wstring to_lower_key(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

bool equals_ascii_ci(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0u; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

bool should_strip_env_key(std::wstring_view key) noexcept {
    static constexpr std::array<std::wstring_view, 8> kBlockedKeys = {
        L"ANDROID_USER_HOME",
        L"USERPROFILE",
        L"ANDROID_ADB_SERVER_PORT",
        L"ANDROID_ADB_SERVER_ADDRESS",
        L"ADB_LOCAL_TRANSPORT_MAX_PORT",
        L"ADB_VENDOR_KEYS",
        L"ANDROID_SERIAL",
        L"ADB_SERVER_SOCKET",
    };
    for (std::wstring_view blocked : kBlockedKeys) {
        if (equals_ascii_ci(key, blocked)) {
            return true;
        }
    }
    return false;
}

// Strips ANDROID_ADB_SERVER_ADDRESS from an already-isolated env block when launching
// `adb -P <port> nodaemon server`, because Platform-Tools refuses to start a listener when
// an explicit server address (even 127.0.0.1) is specified and binds loopback by default.
std::vector<wchar_t> strip_env_var_from_block(
    std::span<const wchar_t> env_block,
    std::wstring_view remove_key) {
    std::vector<wchar_t> out;
    out.reserve(env_block.size());
    size_t pos = 0u;
    while (pos < env_block.size()) {
        if (env_block[pos] == L'\0') {
            break;
        }
        size_t end = pos;
        while (end < env_block.size() && env_block[end] != L'\0') {
            ++end;
        }
        const std::wstring_view item(env_block.data() + pos, end - pos);
        const size_t eq = item.find(L'=');
        const bool skip = (eq != std::wstring_view::npos && eq > 0u &&
                           equals_ascii_ci(item.substr(0u, eq), remove_key));
        if (!skip) {
            out.insert(out.end(), item.begin(), item.end());
            out.push_back(L'\0');
        }
        pos = (end < env_block.size()) ? (end + 1u) : end;
    }
    if (out.empty()) {
        out.push_back(L'\0');
    }
    out.push_back(L'\0');
    return out;
}

bool is_regular_non_reparse_file(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && !ec;
}

bool path_has_reparse_component_if_exists(const std::filesystem::path& abs_path) noexcept {
    const auto root = abs_path.root_path();
    std::filesystem::path cur = abs_path;
    while (!cur.empty() && cur != root) {
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                return true;
            }
        } else {
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                return true;
            }
        }
        const auto parent = cur.parent_path();
        if (parent == cur) {
            break;
        }
        cur = parent;
    }
    return false;
}

bool contains_disallowed_key_home_char(std::wstring_view path_text) noexcept {
    for (wchar_t ch : path_text) {
        if (ch == L';' || static_cast<unsigned int>(ch) < 0x20u) {
            return true;
        }
    }
    return false;
}

std::vector<wchar_t> build_isolated_adb_env_block_for_key(
    const std::filesystem::path& key_home_dir,
    const std::filesystem::path& vendor_key_path,
    uint16_t server_port,
    std::wstring_view parent_env_block) {
    std::map<std::wstring, std::wstring> sorted_entries;
    std::vector<std::wstring> drive_entries;
    size_t pos = 0u;
    while (pos < parent_env_block.size()) {
        if (parent_env_block[pos] == L'\0') {
            break;
        }
        const size_t end = parent_env_block.find(L'\0', pos);
        const std::wstring_view item = (end == std::wstring_view::npos)
                                           ? parent_env_block.substr(pos)
                                           : parent_env_block.substr(pos, end - pos);
        const size_t eq = item.find(L'=');
        if (eq != std::wstring_view::npos) {
            if (eq == 0u) {
                drive_entries.emplace_back(item);
            } else {
                const std::wstring_view key = item.substr(0u, eq);
                if (!should_strip_env_key(key)) {
                    sorted_entries[to_lower_key(key)] = std::wstring(item);
                }
            }
        }
        if (end == std::wstring_view::npos) {
            break;
        }
        pos = end + 1u;
    }

    const std::wstring home_w = key_home_dir.wstring();
    // Windows Platform-Tools adb.exe (e.g. 37.0.3, AOSP adb_utils.cpp:276-288) unconditionally
    // calls SHGetFolderPathW(NULL, CSIDL_PROFILE, ...) in adb_get_homedir_path(), ignoring
    // ANDROID_USER_HOME, USERPROFILE, HOME, HOMEDRIVE/HOMEPATH, and ANDROID_SDK_HOME.
    // Pin ADB_VENDOR_KEYS strictly to the single owned private key inside key_home_dir so adb.exe
    // actually presents our isolated keypair during A_AUTH (inherited parent ADB_VENDOR_KEYS is
    // stripped above). Note: stock adb.exe still calls load_userkey() on %CSIDL_PROFILE%\.android\adbkey
    // before reading ADB_VENDOR_KEYS, so isolated guests must only authorize their own key_home_dir pubkey.
    sorted_entries[L"adb_local_transport_max_port"] = L"ADB_LOCAL_TRANSPORT_MAX_PORT=5554";
    sorted_entries[L"adb_vendor_keys"] = L"ADB_VENDOR_KEYS=" + vendor_key_path.wstring();
    sorted_entries[L"android_adb_server_address"] = L"ANDROID_ADB_SERVER_ADDRESS=127.0.0.1";
    sorted_entries[L"android_adb_server_port"] = L"ANDROID_ADB_SERVER_PORT=" + std::to_wstring(server_port);
    sorted_entries[L"android_user_home"] = L"ANDROID_USER_HOME=" + home_w;
    sorted_entries[L"userprofile"] = L"USERPROFILE=" + home_w;

    std::vector<wchar_t> block;
    size_t total_chars = 1u;
    for (const auto& entry : drive_entries) {
        total_chars += entry.size() + 1u;
    }
    for (const auto& [k, entry] : sorted_entries) {
        total_chars += entry.size() + 1u;
    }
    block.reserve(std::max<size_t>(2u, total_chars));
    for (const auto& entry : drive_entries) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    for (const auto& [k, entry] : sorted_entries) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    if (block.empty()) {
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::expected<std::filesystem::path, std::string> validate_and_ensure_key_home(
    const std::filesystem::path& raw_key_home) {
    if (raw_key_home.empty()) {
        return std::unexpected("key_home_dir is empty");
    }
    // Reject ';' (Win32 ADB_VENDOR_KEYS path-list delimiter) and ASCII control characters (< 0x20)
    // so key_home_dir cannot inject extra key paths into ADB_VENDOR_KEYS or corrupt env parsing.
    if (contains_disallowed_key_home_char(raw_key_home.wstring())) {
        return std::unexpected("key_home_dir contains disallowed ';' delimiter or control character");
    }
    std::error_code ec;
    std::filesystem::path abs_dir = std::filesystem::absolute(raw_key_home, ec);
    if (ec || abs_dir.empty()) {
        return std::unexpected("failed to resolve absolute key_home_dir");
    }
    if (contains_disallowed_key_home_char(abs_dir.wstring())) {
        return std::unexpected("resolved key_home_dir contains disallowed ';' delimiter or control character");
    }
    if (path_has_reparse_component_if_exists(abs_dir)) {
        return std::unexpected("refusing reparse point on key_home_dir: " + abs_dir.string());
    }
    const DWORD pre_attrs = GetFileAttributesW(abs_dir.c_str());
    if (pre_attrs != INVALID_FILE_ATTRIBUTES) {
        if ((pre_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
            (pre_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            return std::unexpected("key_home_dir is not a regular non-reparse directory");
        }
    } else {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            return std::unexpected("failed to inspect key_home_dir attributes");
        }
        std::filesystem::create_directories(abs_dir, ec);
        if (ec) {
            return std::unexpected("failed to create key_home_dir: " + ec.message());
        }
    }
    if (path_has_reparse_component_if_exists(abs_dir)) {
        return std::unexpected("refusing reparse point on created key_home_dir");
    }
    const DWORD post_attrs = GetFileAttributesW(abs_dir.c_str());
    if (post_attrs == INVALID_FILE_ATTRIBUTES ||
        (post_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
        (post_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return std::unexpected("key_home_dir failed post-creation directory validation");
    }
    return abs_dir;
}

std::expected<uint16_t, std::string> reserve_ephemeral_loopback_port() {
    ScopedWsa wsa;
    if (!wsa.ok) {
        return std::unexpected("WSAStartup failed while reserving private ADB port");
    }
    for (int attempt = 0; attempt < kEphemeralPortAttempts; ++attempt) {
        ScopedSocket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if (sock.s == INVALID_SOCKET) {
            return std::unexpected("socket() failed while reserving private ADB port");
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0u;
        if (bind(sock.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            continue;
        }
        sockaddr_in bound{};
        int bound_len = sizeof(bound);
        if (getsockname(sock.s, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
            continue;
        }
        const uint16_t port = ntohs(bound.sin_port);
        if (port != 0u && port != kDefaultGlobalAdbServerPort && port != kDefaultGuestAdbPort) {
            return port;
        }
    }
    return std::unexpected("unable to reserve an isolated loopback TCP port for private ADB server");
}

std::expected<void, std::string> ensure_path_absent(
    const std::filesystem::path& path,
    std::string_view label) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(
            std::string(label) + " already exists inside key_home_dir; refusing to overwrite or bypass");
    }
    const DWORD err = GetLastError();
    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
        return std::unexpected(
            "failed inspecting " + std::string(label) + " attributes inside key_home_dir");
    }
    return {};
}

bool is_loopback_port_owned_by_pid(uint16_t port, uint32_t expected_pid) noexcept {
    if (port == 0u || expected_pid == 0u) {
        return false;
    }
    DWORD size = 0u;
    std::vector<std::byte> buf;
    for (int attempt = 0; attempt < kTcpTableMaxRetries; ++attempt) {
        const DWORD rc = GetExtendedTcpTable(
            buf.empty() ? nullptr : buf.data(),
            &size,
            FALSE,
            AF_INET,
            TCP_TABLE_OWNER_PID_LISTENER,
            0u);
        if (rc == ERROR_INSUFFICIENT_BUFFER && size > 0u) {
            try {
                buf.resize(size);
            } catch (...) {
                return false;
            }
            continue;
        }
        if (rc != NO_ERROR || buf.size() < sizeof(DWORD)) {
            return false;
        }
        const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
        const size_t avail_rows = (buf.size() - offsetof(MIB_TCPTABLE_OWNER_PID, table)) /
                                  sizeof(MIB_TCPROW_OWNER_PID);
        const size_t count = std::min<size_t>(table->dwNumEntries, avail_rows);
        std::vector<TcpListenerEntry> entries;
        try {
            entries.reserve(count);
            for (size_t i = 0u; i < count; ++i) {
                const auto& row = table->table[i];
                entries.push_back(TcpListenerEntry{
                    .local_addr_host_order = ntohl(row.dwLocalAddr),
                    .local_port = ntohs(static_cast<u_short>(row.dwLocalPort & 0xFFFFu)),
                    .owning_pid = row.dwOwningPid,
                });
            }
        } catch (...) {
            return false;
        }
        return listener_table_confirms_pid(entries, port, expected_pid);
    }
    return false;
}

bool wait_for_loopback_server_ready(uint16_t port, HANDLE server_proc, uint32_t timeout_ms) {
    const uint32_t expected_pid = GetProcessId(server_proc);
    if (expected_pid == 0u) {
        return false;
    }
    ScopedWsa wsa;
    if (!wsa.ok) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    while (std::chrono::steady_clock::now() < deadline) {
        if (WaitForSingleObject(server_proc, 0u) != WAIT_TIMEOUT) {
            return false;
        }
        if (is_loopback_port_owned_by_pid(port, expected_pid)) {
            ScopedSocket sock(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
            if (sock.s != INVALID_SOCKET &&
                connect(sock.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
                is_loopback_port_owned_by_pid(port, expected_pid)) {
                return true;
            }
        }
        if (WaitForSingleObject(server_proc, kServerReadyPollMs) != WAIT_TIMEOUT) {
            return false;
        }
    }
    return false;
}

void drain_pipe_nonblocking(HANDLE pipe_read, std::string& dst, size_t max_bytes) {
    (void)drain_pipe_nonblocking_bounded(
        pipe_read,
        dst,
        max_bytes,
        kMaxPipeDrainIterationsPerPoll,
        kMaxPipeDrainBytesPerPoll);
}

bool create_inheritable_write_pipe(ScopedWinHandle& rd_out, ScopedWinHandle& wr_out) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (CreatePipe(&rd, &wr, &sa, 0u) == FALSE) {
        return false;
    }
    rd_out.reset(rd);
    wr_out.reset(wr);
    if (SetHandleInformation(rd_out.h, HANDLE_FLAG_INHERIT, 0u) == FALSE) {
        rd_out.reset();
        wr_out.reset();
        return false;
    }
    return true;
}

} // namespace

size_t drain_pipe_nonblocking_bounded(
    void* pipe_read_handle,
    std::string& dst,
    size_t max_bytes,
    size_t max_iterations,
    size_t max_poll_bytes) {
    auto pipe_read = static_cast<HANDLE>(pipe_read_handle);
    if (pipe_read == nullptr || pipe_read == INVALID_HANDLE_VALUE ||
        max_iterations == 0u || max_poll_bytes == 0u) {
        return 0u;
    }
    std::array<char, kPipeChunkBytes> buf{};
    size_t drained = 0u;
    for (size_t iter = 0u; iter < max_iterations && drained < max_poll_bytes; ++iter) {
        DWORD avail = 0u;
        if (PeekNamedPipe(pipe_read, nullptr, 0u, nullptr, &avail, nullptr) == FALSE || avail == 0u) {
            break;
        }
        const size_t budget = max_poll_bytes - drained;
        const DWORD to_read = static_cast<DWORD>(std::min<size_t>({
            static_cast<size_t>(avail),
            buf.size(),
            budget,
        }));
        DWORD got = 0u;
        if (ReadFile(pipe_read, buf.data(), to_read, &got, nullptr) == FALSE || got == 0u) {
            break;
        }
        drained += got;
        if (dst.size() < max_bytes) {
            const size_t keep = std::min<size_t>(got, max_bytes - dst.size());
            dst.append(buf.data(), keep);
        }
    }
    return drained;
}

bool listener_table_confirms_pid(
    std::span<const TcpListenerEntry> listeners,
    uint16_t port,
    uint32_t expected_pid) noexcept {
    if (port == 0u || expected_pid == 0u) {
        return false;
    }
    for (const auto& entry : listeners) {
        if (entry.local_addr_host_order == kIpv4LoopbackHostOrder &&
            entry.local_port == port &&
            entry.owning_pid == expected_pid) {
            return true;
        }
    }
    return false;
}

std::expected<std::filesystem::path, std::string>
create_unique_private_adb_temp_dir(
    const std::filesystem::path& parent_dir,
    std::wstring_view prefix) {
    if (parent_dir.empty() || prefix.empty()) {
        return std::unexpected("temp directory parent or prefix is empty");
    }
    uint64_t nonce = 0u;
    const NTSTATUS status = BCryptGenRandom(
        nullptr,
        reinterpret_cast<PUCHAR>(&nonce),
        static_cast<ULONG>(sizeof(nonce)),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(status)) {
        return std::unexpected("BCryptGenRandom failed generating temp directory nonce");
    }
    static constexpr wchar_t kHexDigits[] = L"0123456789abcdef";
    std::wstring hex_nonce(16u, L'0');
    for (int i = 15; i >= 0; --i) {
        hex_nonce[static_cast<size_t>(i)] = kHexDigits[nonce & 0xFu];
        nonce >>= 4u;
    }
    std::filesystem::path cand =
        parent_dir / (std::wstring(prefix) + L"_" + std::to_wstring(GetCurrentProcessId()) +
                      L"_" + hex_nonce);
    std::error_code ec;
    const bool created = std::filesystem::create_directory(cand, ec);
    if (ec || !created) {
        return std::unexpected("failed exclusively creating private ADB temp directory");
    }
    return cand;
}

std::vector<wchar_t> build_isolated_adb_env_block(
    const std::filesystem::path& key_home_dir,
    uint16_t server_port,
    std::wstring_view parent_env_block) {
    return build_isolated_adb_env_block_for_key(
        key_home_dir, key_home_dir / L"adbkey", server_port, parent_env_block);
}

std::expected<std::wstring, std::string> build_private_adb_cmdline(
    const std::filesystem::path& adb_exe,
    uint16_t server_port,
    uint16_t guest_port,
    std::span<const std::wstring_view> args) {
    if (adb_exe.empty()) {
        return std::unexpected("ADB executable path is empty");
    }
    if (server_port == 0u || server_port == kDefaultGlobalAdbServerPort) {
        return std::unexpected("refusing invalid or global ADB server port (must be non-zero and != 5037)");
    }
    std::wstring cmd = quote_win32_arg(adb_exe.wstring());
    cmd += L" -H 127.0.0.1 -P ";
    cmd += std::to_wstring(server_port);
    if (guest_port > 0u) {
        cmd += L" -s 127.0.0.1:";
        cmd += std::to_wstring(guest_port);
    }
    if (cmd.size() > kMaxWin32CmdlineChars) {
        return std::unexpected("ADB command line exceeds 32,700-character limit");
    }
    for (std::wstring_view arg : args) {
        cmd.push_back(L' ');
        cmd += quote_win32_arg(arg);
        if (cmd.size() > kMaxWin32CmdlineChars) {
            return std::unexpected("ADB command line exceeds 32,700-character limit");
        }
    }
    return cmd;
}

PrivateAdbSupervisor::PrivateAdbSupervisor(
    std::filesystem::path adb_exe,
    std::filesystem::path key_home_dir,
    uint16_t server_port,
    uint32_t default_timeout_ms,
    std::vector<wchar_t> env_block,
    void* job_handle) noexcept
    : adb_exe_(std::move(adb_exe)),
      key_home_dir_(std::move(key_home_dir)),
      server_port_(server_port),
      default_timeout_ms_(default_timeout_ms == 0u ? 10000u : default_timeout_ms),
      env_block_(std::move(env_block)),
      job_handle_(job_handle) {}

PrivateAdbSupervisor::~PrivateAdbSupervisor() {
    shutdown();
}

std::expected<std::unique_ptr<PrivateAdbSupervisor>, std::string>
PrivateAdbSupervisor::create(PrivateAdbConfig cfg) {
    if (cfg.server_port == kDefaultGlobalAdbServerPort) {
        return std::unexpected("refusing global ADB server port 5037");
    }
    if (cfg.adb_exe.empty() || !is_regular_non_reparse_file(cfg.adb_exe)) {
        return std::unexpected("adb executable is missing, non-regular, or a reparse point");
    }
    auto home_res = validate_and_ensure_key_home(cfg.key_home_dir);
    if (!home_res.has_value()) {
        return std::unexpected(home_res.error());
    }

    const uint16_t requested_port = cfg.server_port;
    uint16_t port = requested_port;
    if (port == 0u) {
        auto port_res = reserve_ephemeral_loopback_port();
        if (!port_res.has_value()) {
            return std::unexpected(port_res.error());
        }
        port = *port_res;
    }

    ScopedWinHandle job(CreateJobObjectW(nullptr, nullptr));
    if (job.h == nullptr) {
        return std::unexpected("CreateJobObjectW failed for private ADB server");
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &info, sizeof(info)) == FALSE) {
        return std::unexpected("SetInformationJobObject failed for private ADB server");
    }

    ScopedEnvStrings parent_env;
    auto env_block = build_isolated_adb_env_block(*home_res, port, parent_env.view());

    std::unique_ptr<PrivateAdbSupervisor> sup(new PrivateAdbSupervisor(
        std::move(cfg.adb_exe),
        std::move(*home_res),
        port,
        cfg.default_timeout_ms,
        std::move(env_block),
        job.h));
    job.h = nullptr;

    // Refuse reparse .android directory before inspecting or generating keys.
    const std::filesystem::path dot_android = sup->key_home_dir_ / L".android";
    const DWORD dot_attrs = GetFileAttributesW(dot_android.c_str());
    if (dot_attrs != INVALID_FILE_ATTRIBUTES &&
        ((dot_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
         (dot_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)) {
        sup->shutdown();
        return std::unexpected("refusing unsafe .android entry inside key_home_dir");
    }

    std::filesystem::path owned_priv_key = sup->key_home_dir_ / L"adbkey";
    // Ensure an isolated RSA keypair exists inside key_home_dir without touching %USERPROFILE%\.android
    // and without ever overwriting or bypassing an existing adbkey / adbkey.pub entry.
    const std::filesystem::path existing_pub = sup->pubkey_path();
    if (!existing_pub.empty()) {
        const std::filesystem::path expected_priv = existing_pub.parent_path() / L"adbkey";
        if (!is_regular_non_reparse_file(expected_priv)) {
            sup->shutdown();
            return std::unexpected("adbkey.pub exists without a regular non-reparse matching adbkey");
        }
        owned_priv_key = expected_priv;
        if (owned_priv_key != (sup->key_home_dir_ / L"adbkey")) {
            sup->env_block_ = build_isolated_adb_env_block_for_key(
                sup->key_home_dir_, owned_priv_key, port, parent_env.view());
        }
    } else {
        const std::filesystem::path pub_path = sup->key_home_dir_ / L"adbkey.pub";
        const std::filesystem::path fallback_pub_path = dot_android / L"adbkey.pub";
        const std::filesystem::path key_path = sup->key_home_dir_ / L"adbkey";
        const std::filesystem::path fallback_key_path = dot_android / L"adbkey";

        for (const auto& [path_ref, label] : std::array<std::pair<const std::filesystem::path&, std::string_view>, 4>{{
                 {pub_path, "adbkey.pub"},
                 {fallback_pub_path, ".android\\adbkey.pub"},
                 {key_path, "adbkey"},
                 {fallback_key_path, ".android\\adbkey"},
             }}) {
            if (auto absent = ensure_path_absent(path_ref, label); !absent.has_value()) {
                sup->shutdown();
                return std::unexpected(absent.error());
            }
        }
        const std::wstring keygen_cmd =
            quote_win32_arg(sup->adb_exe_.wstring()) + L" keygen " + quote_win32_arg(key_path.wstring());
        if (keygen_cmd.size() > kMaxWin32CmdlineChars) {
            sup->shutdown();
            return std::unexpected("ADB keygen command line exceeds 32,700-character limit");
        }
        auto keygen_res = sup->execute_adb_cmdline(
            keygen_cmd, sup->env_block_, sup->default_timeout_ms_, 8192u, nullptr, false);
        if (!keygen_res.has_value() || keygen_res->timed_out || keygen_res->exit_code != 0) {
            const std::string detail = keygen_res.has_value()
                                           ? (!keygen_res->stderr_text.empty() ? keygen_res->stderr_text
                                                                               : keygen_res->stdout_text)
                                           : keygen_res.error();
            sup->shutdown();
            return std::unexpected("private ADB keygen failed: " + detail);
        }
    }

    // Launch `adb -P <port> nodaemon server` directly inside the owner Job Object.
    // Omit -H and ANDROID_ADB_SERVER_ADDRESS here because Platform-Tools refuses to bind a local
    // listener when an explicit host is specified, and defaults to loopback-only (127.0.0.1).
    const int max_attempts = (requested_port == 0u) ? kEphemeralServerLaunchRetries : 1;
    std::string last_err;
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (attempt > 0) {
            auto next_port = reserve_ephemeral_loopback_port();
            if (!next_port.has_value()) {
                last_err = next_port.error();
                break;
            }
            port = *next_port;
            sup->server_port_ = port;
            sup->env_block_ = build_isolated_adb_env_block_for_key(
                sup->key_home_dir_, owned_priv_key, port, parent_env.view());
        }

        const std::wstring server_cmd =
            quote_win32_arg(sup->adb_exe_.wstring()) + L" -P " + std::to_wstring(port) + L" nodaemon server";
        std::vector<wchar_t> cmd_mut(server_cmd.begin(), server_cmd.end());
        cmd_mut.push_back(L'\0');
        std::vector<wchar_t> server_env =
            strip_env_var_from_block(sup->env_block_, L"ANDROID_ADB_SERVER_ADDRESS");

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = INVALID_HANDLE_VALUE;
        si.hStdError = INVALID_HANDLE_VALUE;
        si.hStdInput = INVALID_HANDLE_VALUE;

        PROCESS_INFORMATION pi{};
        const DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
        if (CreateProcessW(
                sup->adb_exe_.c_str(),
                cmd_mut.data(),
                nullptr,
                nullptr,
                FALSE,
                flags,
                server_env.data(),
                nullptr,
                &si,
                &pi) == FALSE) {
            last_err = "CreateProcessW failed starting private ADB server";
            break;
        }
        ScopedWinHandle proc(pi.hProcess);
        ScopedWinHandle thread(pi.hThread);

        bool assigned = false;
        {
            std::lock_guard lock(sup->job_mu_);
            if (sup->job_handle_ != nullptr) {
                assigned = (AssignProcessToJobObject(static_cast<HANDLE>(sup->job_handle_), proc.h) != FALSE);
                if (assigned) {
                    sup->server_proc_handle_ = proc.h;
                    proc.h = nullptr;
                }
            }
        }
        if (!assigned || ResumeThread(thread.h) == static_cast<DWORD>(-1)) {
            HANDLE cleanup_proc = nullptr;
            {
                std::lock_guard lock(sup->job_mu_);
                cleanup_proc = static_cast<HANDLE>(sup->server_proc_handle_);
                sup->server_proc_handle_ = nullptr;
            }
            if (cleanup_proc != nullptr) {
                (void)TerminateProcess(cleanup_proc, 0u);
                (void)WaitForSingleObject(cleanup_proc, kServerForceWaitMs);
                CloseHandle(cleanup_proc);
            }
            last_err = "failed assigning or resuming private ADB server inside Job Object";
            break;
        }

        HANDLE server_handle = nullptr;
        {
            std::lock_guard lock(sup->job_mu_);
            server_handle = static_cast<HANDLE>(sup->server_proc_handle_);
        }
        if (wait_for_loopback_server_ready(port, server_handle, sup->default_timeout_ms_)) {
            return sup;
        }

        // Terminate our own failed server handle directly (never send kill-server to a foreign listener).
        HANDLE failed_proc = nullptr;
        {
            std::lock_guard lock(sup->job_mu_);
            failed_proc = static_cast<HANDLE>(sup->server_proc_handle_);
            sup->server_proc_handle_ = nullptr;
        }
        if (failed_proc != nullptr) {
            if (WaitForSingleObject(failed_proc, 0u) == WAIT_TIMEOUT) {
                (void)TerminateProcess(failed_proc, 0u);
                (void)WaitForSingleObject(failed_proc, kServerForceWaitMs);
            }
            CloseHandle(failed_proc);
        }
        last_err =
            "private ADB server did not begin listening on 127.0.0.1:" + std::to_string(port) +
            " under expected PID ownership";
    }
    sup->shutdown();
    return std::unexpected(last_err);
}

std::filesystem::path PrivateAdbSupervisor::pubkey_path() const {
    if (key_home_dir_.empty() || path_has_reparse_component_if_exists(key_home_dir_)) {
        return {};
    }
    std::filesystem::path primary = key_home_dir_ / L"adbkey.pub";
    if (!path_has_reparse_component_if_exists(primary) && is_regular_non_reparse_file(primary)) {
        return primary;
    }
    std::filesystem::path fallback = key_home_dir_ / L".android" / L"adbkey.pub";
    if (!path_has_reparse_component_if_exists(fallback) && is_regular_non_reparse_file(fallback)) {
        return fallback;
    }
    return {};
}

std::vector<wchar_t> PrivateAdbSupervisor::child_env_block() const {
    return env_block_;
}

std::expected<PrivateAdbCommandResult, std::string> PrivateAdbSupervisor::run_server_command(
    std::span<const std::wstring_view> args,
    uint32_t timeout_ms,
    size_t max_output_bytes,
    const std::atomic<bool>* cancel) const {
    if (shutting_down_.load(std::memory_order_acquire)) {
        return std::unexpected("private ADB supervisor is shutting down");
    }
    auto cmd_res = build_private_adb_cmdline(adb_exe_, server_port_, 0u, args);
    if (!cmd_res.has_value()) {
        return std::unexpected(cmd_res.error());
    }
    return execute_adb_cmdline(*cmd_res, env_block_, timeout_ms, max_output_bytes, cancel, false);
}

std::expected<PrivateAdbCommandResult, std::string> PrivateAdbSupervisor::run_for_device(
    uint16_t guest_adb_port,
    std::span<const std::wstring_view> args,
    uint32_t timeout_ms,
    size_t max_output_bytes,
    const std::atomic<bool>* cancel) const {
    if (guest_adb_port == 0u) {
        return std::unexpected("guest_adb_port must be non-zero for run_for_device");
    }
    if (shutting_down_.load(std::memory_order_acquire)) {
        return std::unexpected("private ADB supervisor is shutting down");
    }
    auto cmd_res = build_private_adb_cmdline(adb_exe_, server_port_, guest_adb_port, args);
    if (!cmd_res.has_value()) {
        return std::unexpected(cmd_res.error());
    }
    return execute_adb_cmdline(*cmd_res, env_block_, timeout_ms, max_output_bytes, cancel, false);
}

std::expected<PrivateAdbCommandResult, std::string> PrivateAdbSupervisor::execute_adb_cmdline(
    std::wstring_view cmdline,
    std::span<const wchar_t> env_block,
    uint32_t timeout_ms,
    size_t max_output_bytes,
    const std::atomic<bool>* cancel,
    bool allow_during_shutdown) const {
    if (!allow_during_shutdown && shutting_down_.load(std::memory_order_acquire)) {
        return std::unexpected("private ADB supervisor is shutting down");
    }
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        return std::unexpected("cancelled");
    }

    ScopedWinHandle stdout_rd;
    ScopedWinHandle stdout_wr;
    ScopedWinHandle stderr_rd;
    ScopedWinHandle stderr_wr;
    if (!create_inheritable_write_pipe(stdout_rd, stdout_wr) ||
        !create_inheritable_write_pipe(stderr_rd, stderr_wr)) {
        return std::unexpected("CreatePipe failed for private ADB command");
    }

    std::array<HANDLE, 2> inherit_list{stdout_wr.h, stderr_wr.h};
    ScopedProcAttrList attr_list;
    if (!attr_list.init(inherit_list)) {
        return std::unexpected("InitializeProcThreadAttributeList failed for private ADB command");
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = stdout_wr.h;
    si.StartupInfo.hStdError = stderr_wr.h;
    si.StartupInfo.hStdInput = INVALID_HANDLE_VALUE;
    si.lpAttributeList = attr_list.list;

    std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
    cmd_mut.push_back(L'\0');
    std::vector<wchar_t> env_mut(env_block.begin(), env_block.end());

    PROCESS_INFORMATION pi{};
    const DWORD flags =
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED;
    const BOOL ok = CreateProcessW(
        adb_exe_.c_str(),
        cmd_mut.data(),
        nullptr,
        nullptr,
        TRUE,
        flags,
        env_mut.data(),
        nullptr,
        reinterpret_cast<STARTUPINFOW*>(&si),
        &pi);
    stdout_wr.reset();
    stderr_wr.reset();
    if (ok == FALSE) {
        return std::unexpected("CreateProcessW failed for private ADB command");
    }
    ScopedWinHandle proc(pi.hProcess);
    ScopedWinHandle thread(pi.hThread);

    bool assigned = false;
    {
        std::lock_guard lock(job_mu_);
        if (job_handle_ != nullptr &&
            (allow_during_shutdown || !shutting_down_.load(std::memory_order_acquire))) {
            assigned = (AssignProcessToJobObject(static_cast<HANDLE>(job_handle_), proc.h) != FALSE);
        }
    }
    if (!assigned) {
        (void)TerminateProcess(proc.h, 1u);
        return std::unexpected("failed assigning private ADB process to owner Job Object");
    }
    if (ResumeThread(thread.h) == static_cast<DWORD>(-1)) {
        (void)TerminateProcess(proc.h, 1u);
        return std::unexpected("ResumeThread failed for private ADB command");
    }

    const uint32_t eff_timeout_ms = (timeout_ms == 0u) ? default_timeout_ms_ : timeout_ms;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout_ms);
    PrivateAdbCommandResult result{};

    for (;;) {
        drain_pipe_nonblocking(stdout_rd.h, result.stdout_text, max_output_bytes);
        drain_pipe_nonblocking(stderr_rd.h, result.stderr_text, max_output_bytes);

        if ((cancel != nullptr && cancel->load(std::memory_order_acquire)) ||
            (!allow_during_shutdown && shutting_down_.load(std::memory_order_acquire))) {
            (void)TerminateProcess(proc.h, 1u);
            return std::unexpected("cancelled");
        }
        const DWORD wait_rc = WaitForSingleObject(proc.h, kPollWaitSliceMs);
        if (wait_rc == WAIT_OBJECT_0) {
            const size_t exit_cap_bytes = std::max<size_t>(
                kMaxPipeDrainBytesPerPoll, std::min<size_t>(max_output_bytes, 1024u * 1024u));
            const size_t exit_cap_iters = std::max<size_t>(
                kMaxPipeDrainIterationsPerPoll,
                (exit_cap_bytes + kPipeChunkBytes - 1u) / kPipeChunkBytes);
            (void)drain_pipe_nonblocking_bounded(
                stdout_rd.h, result.stdout_text, max_output_bytes, exit_cap_iters, exit_cap_bytes);
            (void)drain_pipe_nonblocking_bounded(
                stderr_rd.h, result.stderr_text, max_output_bytes, exit_cap_iters, exit_cap_bytes);
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            (void)TerminateProcess(proc.h, 1u);
            (void)WaitForSingleObject(proc.h, 250u);
            drain_pipe_nonblocking(stdout_rd.h, result.stdout_text, max_output_bytes);
            drain_pipe_nonblocking(stderr_rd.h, result.stderr_text, max_output_bytes);
            result.timed_out = true;
            result.exit_code = -1;
            return result;
        }
    }

    DWORD exit_code = 1u;
    (void)GetExitCodeProcess(proc.h, &exit_code);
    result.exit_code = static_cast<int>(exit_code);
    return result;
}

void PrivateAdbSupervisor::shutdown() noexcept {
    shutting_down_.store(true, std::memory_order_release);
    if (shut_down_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    bool server_launched = false;
    {
        std::lock_guard lock(job_mu_);
        server_launched = (server_proc_handle_ != nullptr);
    }
    if (server_launched) {
        try {
            static constexpr std::array<std::wstring_view, 1> kKillArgs{L"kill-server"};
            auto cmd_res = build_private_adb_cmdline(adb_exe_, server_port_, 0u, kKillArgs);
            if (cmd_res.has_value()) {
                auto kill_res = execute_adb_cmdline(
                    *cmd_res, env_block_, kShutdownKillTimeoutMs, 4096u, nullptr, true);
                if (!kill_res.has_value()) {
                    // Fall through to hard termination and Job Object close below.
                    kill_res.error().clear();
                }
            }
        } catch (...) {
            // Allocation failure during teardown; force-terminate server handle and close Job Object below.
            std::lock_guard lock(job_mu_);
            if (server_proc_handle_ != nullptr) {
                (void)TerminateProcess(static_cast<HANDLE>(server_proc_handle_), 0u);
            }
        }
    }
    HANDLE server_proc = nullptr;
    HANDLE job = nullptr;
    {
        std::lock_guard lock(job_mu_);
        server_proc = static_cast<HANDLE>(server_proc_handle_);
        server_proc_handle_ = nullptr;
        job = static_cast<HANDLE>(job_handle_);
        job_handle_ = nullptr;
    }
    if (server_proc != nullptr) {
        if (WaitForSingleObject(server_proc, kServerForceWaitMs) != WAIT_OBJECT_0) {
            (void)TerminateProcess(server_proc, 0u);
            (void)WaitForSingleObject(server_proc, kServerForceWaitMs);
        }
        CloseHandle(server_proc);
    }
    if (job != nullptr) {
        CloseHandle(job);
    }
}

} // namespace qiv::app

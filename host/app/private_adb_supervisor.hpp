// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::app {

inline constexpr uint16_t kDefaultGlobalAdbServerPort = 5037u;
inline constexpr size_t kMaxWin32CmdlineChars = 32700u;
inline constexpr size_t kMaxPipeDrainIterationsPerPoll = 16u;
inline constexpr size_t kMaxPipeDrainBytesPerPoll = 65536u;

// Drains at most `max_iterations` chunks and `max_poll_bytes` from an anonymous Win32 pipe
// handle (passed as void* to keep Windows headers out of this header) without blocking,
// retaining up to `max_bytes` total in `dst`. Returns total bytes consumed in this call.
[[nodiscard]] size_t drain_pipe_nonblocking_bounded(
    void* pipe_read_handle,
    std::string& dst,
    size_t max_bytes,
    size_t max_iterations = kMaxPipeDrainIterationsPerPoll,
    size_t max_poll_bytes = kMaxPipeDrainBytesPerPoll);

struct PrivateAdbConfig {
    std::filesystem::path adb_exe;
    std::filesystem::path key_home_dir;     // Isolated ANDROID_USER_HOME + USERPROFILE
    uint16_t server_port = 0u;              // 0 => dynamically reserve free loopback TCP port != 5037
    uint32_t default_timeout_ms = 10000u;
};

struct PrivateAdbCommandResult {
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
    bool timed_out = false;
};

struct TcpListenerEntry {
    uint32_t local_addr_host_order = 0u; // INADDR_LOOPBACK == 0x7F000001u
    uint16_t local_port = 0u;
    uint32_t owning_pid = 0u;
};

// Returns true iff an entry listens strictly on 127.0.0.1:`port` and is owned by `expected_pid`.
// Rejects wildcard (0.0.0.0), non-loopback addresses, mismatched ports, and foreign PIDs.
[[nodiscard]] bool listener_table_confirms_pid(
    std::span<const TcpListenerEntry> listeners,
    uint16_t port,
    uint32_t expected_pid) noexcept;

// Exclusively creates a new directory `<parent_dir>/<prefix>_<pid>_<random64hex>` using
// BCryptGenRandom. Fails closed on collision or error without deleting pre-existing paths.
[[nodiscard]] std::expected<std::filesystem::path, std::string>
create_unique_private_adb_temp_dir(
    const std::filesystem::path& parent_dir,
    std::wstring_view prefix);

// Builds a double-NUL-terminated Unicode environment block isolated to `key_home_dir` and
// loopback `server_port`, stripping inherited ADB_VENDOR_KEYS / ANDROID_SERIAL / ADB_SERVER_SOCKET
// and replacing ANDROID_USER_HOME / USERPROFILE / ADB server overrides case-insensitively.
// Pins ADB_VENDOR_KEYS strictly to `<key_home_dir>\adbkey` because Windows Platform-Tools adb.exe
// unconditionally calls SHGetFolderPathW(CSIDL_PROFILE) for load_userkey() and ignores
// ANDROID_USER_HOME / USERPROFILE (AOSP adb_utils.cpp).
[[nodiscard]] std::vector<wchar_t> build_isolated_adb_env_block(
    const std::filesystem::path& key_home_dir,
    uint16_t server_port,
    std::wstring_view parent_env_block);

// Builds a strictly quoted CreateProcessW command line targeting `-H 127.0.0.1 -P <server_port>`.
// When guest_port > 0, appends `-s 127.0.0.1:<guest_port>`. Rejects empty adb_exe, server_port
// 0 or 5037, and final command lines exceeding 32,700 UTF-16 code units.
[[nodiscard]] std::expected<std::wstring, std::string> build_private_adb_cmdline(
    const std::filesystem::path& adb_exe,
    uint16_t server_port,
    uint16_t guest_port,
    std::span<const std::wstring_view> args);

// Owner-bound private loopback ADB server supervisor confined to an isolated key home directory
// and a Win32 Job Object (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE). Never targets global port 5037.
// Rejects key_home_dir paths containing ';' (Win32 ADB_VENDOR_KEYS delimiter) or control chars (< 0x20).
// Note: stock Windows adb.exe always calls SHGetFolderPathW(CSIDL_PROFILE) for load_userkey() before
// loading the pinned ADB_VENDOR_KEYS=<key_home_dir>\adbkey, so guests must never trust the global key.
class PrivateAdbSupervisor {
public:
    ~PrivateAdbSupervisor();

    PrivateAdbSupervisor(const PrivateAdbSupervisor&) = delete;
    PrivateAdbSupervisor& operator=(const PrivateAdbSupervisor&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<PrivateAdbSupervisor>, std::string>
    create(PrivateAdbConfig cfg);

    [[nodiscard]] uint16_t server_port() const noexcept { return server_port_; }
    [[nodiscard]] const std::filesystem::path& adb_exe() const noexcept { return adb_exe_; }
    [[nodiscard]] const std::filesystem::path& key_home_dir() const noexcept { return key_home_dir_; }

    // Checks key_home_dir/adbkey.pub first, then key_home_dir/.android/adbkey.pub.
    // Returns an empty path if absent or unsafe (non-regular / reparse point).
    [[nodiscard]] std::filesystem::path pubkey_path() const;

    // Returns a double-NUL-terminated isolated Unicode environment block for child ADB processes.
    [[nodiscard]] std::vector<wchar_t> child_env_block() const;

    [[nodiscard]] std::expected<PrivateAdbCommandResult, std::string> run_server_command(
        std::span<const std::wstring_view> args,
        uint32_t timeout_ms = 0u,
        size_t max_output_bytes = 262144u,
        const std::atomic<bool>* cancel = nullptr) const;

    [[nodiscard]] std::expected<PrivateAdbCommandResult, std::string> run_for_device(
        uint16_t guest_adb_port,
        std::span<const std::wstring_view> args,
        uint32_t timeout_ms = 0u,
        size_t max_output_bytes = 262144u,
        const std::atomic<bool>* cancel = nullptr) const;

    void shutdown() noexcept;

private:
    PrivateAdbSupervisor(
        std::filesystem::path adb_exe,
        std::filesystem::path key_home_dir,
        uint16_t server_port,
        uint32_t default_timeout_ms,
        std::vector<wchar_t> env_block,
        void* job_handle) noexcept;

    [[nodiscard]] std::expected<PrivateAdbCommandResult, std::string> execute_adb_cmdline(
        std::wstring_view cmdline,
        std::span<const wchar_t> env_block,
        uint32_t timeout_ms,
        size_t max_output_bytes,
        const std::atomic<bool>* cancel,
        bool allow_during_shutdown) const;

    std::filesystem::path adb_exe_;
    std::filesystem::path key_home_dir_;
    uint16_t server_port_ = 0u;
    uint32_t default_timeout_ms_ = 10000u;
    std::vector<wchar_t> env_block_;

    mutable std::mutex job_mu_;
    void* job_handle_ = nullptr;
    void* server_proc_handle_ = nullptr;

    std::atomic<bool> shutting_down_{false};
    std::atomic<bool> shut_down_{false};
};

} // namespace qiv::app

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace qiv::app {

class PrivateAdbSupervisor;

struct AppTabEntry {
    int32_t task_id = -1;
    std::string package_name;
    std::string title;
    bool active = false;
};

// Strictly validates an Android package name (^[A-Za-z0-9._]+$, len 3..128, no '..' or leading/trailing '.').
[[nodiscard]] bool is_valid_android_package_name(std::string_view pkg) noexcept;

// Returns true for Android system/shell packages that should never appear as user app tabs.
[[nodiscard]] bool is_excluded_system_tab_package(std::string_view pkg) noexcept;

// Maps well-known Android package names to crisp friendly labels with title-cased tail fallback.
[[nodiscard]] std::string friendly_app_tab_label(std::string_view pkg);

// Extracts top resumed package from AOSP 16 `dumpsys activity activities` output (empty if absent).
[[nodiscard]] std::string parse_top_resumed_package(std::string_view dumpsys_output);

// Parses AOSP 16 `dumpsys activity recents` output into sanitized, filtered, deduplicated AppTabEntry items.
[[nodiscard]] std::vector<AppTabEntry> parse_aosp16_recent_tasks(
    std::string_view dumpsys_recents_output,
    std::string_view resumed_pkg = {});

// Locates host adb.exe via QIV_ADB_EXE, ANDROID_HOME/ANDROID_SDK_ROOT, or PATH (empty if unavailable).
[[nodiscard]] std::filesystem::path find_host_adb_executable();

// Zero-idle-CPU event-driven observer & async controller for desktop Full-App Tabs.
// Blocks inside `adb -H 127.0.0.1 -P <private_port> -s 127.0.0.1:<port> shell logcat -b events`
// (0.0% idle CPU) with debounced snapshots and input-triggered fallback if the event stream exits.
class AppTabBridge {
public:
    AppTabBridge();
    ~AppTabBridge();

    AppTabBridge(const AppTabBridge&) = delete;
    AppTabBridge& operator=(const AppTabBridge&) = delete;

    void start(
        uint16_t adb_port,
        std::filesystem::path adb_exe = {},
        const PrivateAdbSupervisor* supervisor = nullptr);
    void stop() noexcept;

    // Notifies fallback refresh path on user pointer/key release (only schedules when logcat stream inactive).
    void notify_user_interaction() noexcept;

    // Triggers an immediate debounced refresh (e.g. after returning to Home).
    void request_refresh() noexcept;

    // Async tab actions executed on the worker thread (never blocks UI thread).
    void request_activate_tab(int32_t task_id, std::string package_name);
    void request_close_tab(int32_t task_id, std::string package_name);

    [[nodiscard]] std::vector<AppTabEntry> snapshot_tabs() const;
    [[nodiscard]] uint64_t revision() const noexcept {
        return revision_.load(std::memory_order_acquire);
    }

private:
    enum class ActionKind : uint8_t {
        Activate = 0,
        Close,
    };

    struct PendingAction {
        ActionKind kind = ActionKind::Activate;
        int32_t task_id = -1;
        std::string package_name;
    };

    void event_loop();
    void action_loop();
    void perform_snapshot_refresh();
    bool run_adb_server_capture(
        std::span<const std::wstring_view> args,
        std::string& out,
        uint32_t timeout_ms);
    bool run_adb_device_capture(
        std::span<const std::wstring_view> args,
        std::string& out,
        uint32_t timeout_ms);
    void schedule_refresh_locked(std::chrono::milliseconds delay);
    void terminate_logcat_child() noexcept;

    mutable std::mutex tabs_mu_;
    std::vector<AppTabEntry> tabs_;
    std::atomic<uint64_t> revision_{0u};

    std::mutex work_mu_;
    std::condition_variable work_cv_;
    std::deque<PendingAction> actions_;
    bool refresh_pending_ = false;
    std::chrono::steady_clock::time_point refresh_due_{};
    std::string hinted_resumed_pkg_;

    std::mutex child_mu_;
    HANDLE logcat_job_ = nullptr;
    HANDLE logcat_proc_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> event_stream_alive_{false};

    uint16_t adb_port_ = 0u;
    std::filesystem::path adb_exe_;
    std::filesystem::path owned_temp_dir_;
    std::unique_ptr<PrivateAdbSupervisor> owned_supervisor_;
    const PrivateAdbSupervisor* active_supervisor_ = nullptr;
    std::wstring serial_;
    std::thread event_thread_;
    std::thread action_thread_;
};

} // namespace qiv::app

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/instance_manager.hpp"

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace qiv::app {

// Computes a deterministic lowercase 16-hex-digit FNV-1a 64-bit hash of the canonical
// instances_root directory path so all Win32 IPC primitives stay scoped per root.
[[nodiscard]] std::string compute_instances_root_hash(const std::filesystem::path& instances_root);

// Strictly user-session-scoped (Local\) Win32 IPC object names.
[[nodiscard]] std::wstring ipc_manager_mutex_name(const std::filesystem::path& instances_root);
[[nodiscard]] std::wstring ipc_manager_hwnd_shm_name(const std::filesystem::path& instances_root);
[[nodiscard]] std::wstring ipc_settings_mutex_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_settings_hwnd_shm_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_location_picker_mutex_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_location_picker_hwnd_shm_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_reload_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_settings_reload_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_restart_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_restarting_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id);
[[nodiscard]] std::wstring ipc_manager_refresh_event_name(const std::filesystem::path& instances_root);

// Registered Win32 window message sent when a duplicate launch focuses an existing window.
[[nodiscard]] UINT ipc_bring_to_front_message() noexcept;

// RAII single-instance window guard backed by a Local\ mutex + 16-byte HWND/PID shared-memory slot.
// Handles live focus handoff, racing dual-launches, and crashed/stale PID recovery cleanly.
class WindowSingletonGuard {
public:
    WindowSingletonGuard() = default;
    ~WindowSingletonGuard();

    WindowSingletonGuard(WindowSingletonGuard&& other) noexcept;
    WindowSingletonGuard& operator=(WindowSingletonGuard&& other) noexcept;
    WindowSingletonGuard(const WindowSingletonGuard&) = delete;
    WindowSingletonGuard& operator=(const WindowSingletonGuard&) = delete;

    // Attempts to acquire single-instance ownership. If another live window already owns
    // the singleton, posts ipc_bring_to_front_message() to it, sets *focused_existing = true,
    // and returns std::nullopt.
    [[nodiscard]] static std::optional<WindowSingletonGuard> try_acquire_or_focus(
        const std::wstring& mutex_name,
        const std::wstring& shm_name,
        bool* focused_existing = nullptr);

    void publish_hwnd(HWND hwnd) noexcept;
    void release() noexcept;

private:
    WindowSingletonGuard(HANDLE mutex, HANDLE shm) noexcept : mutex_(mutex), shm_(shm) {}

    HANDLE mutex_ = nullptr;
    HANDLE shm_ = nullptr;
};

// RAII manual-reset named Win32 event listener for live IPC notifications (Reload/Restart/MgrRefresh).
// Manual-reset guarantees MsgWaitForMultipleObjectsEx wakeups never swallow signals before consume().
class IpcSignalListener {
public:
    IpcSignalListener() = default;
    explicit IpcSignalListener(HANDLE handle) noexcept : handle_(handle) {}
    ~IpcSignalListener();

    IpcSignalListener(IpcSignalListener&& other) noexcept;
    IpcSignalListener& operator=(IpcSignalListener&& other) noexcept;
    IpcSignalListener(const IpcSignalListener&) = delete;
    IpcSignalListener& operator=(const IpcSignalListener&) = delete;

    [[nodiscard]] static IpcSignalListener create(const std::wstring& event_name) noexcept;

    [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] HANDLE native_handle() const noexcept { return handle_; }
    [[nodiscard]] bool consume() noexcept;
    void release() noexcept;

private:
    HANDLE handle_ = nullptr;
};

// Non-blocking pulse of an existing named Win32 event; returns false cleanly if no listener exists.
[[nodiscard]] bool pulse_ipc_event(const std::wstring& event_name) noexcept;

// RAII named kernel presence marker (used across --wait-pid restart handoff so Settings never double-spawns).
class ScopedIpcPresence {
public:
    ScopedIpcPresence() = default;
    explicit ScopedIpcPresence(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedIpcPresence();

    ScopedIpcPresence(ScopedIpcPresence&& other) noexcept;
    ScopedIpcPresence& operator=(ScopedIpcPresence&& other) noexcept;
    ScopedIpcPresence(const ScopedIpcPresence&) = delete;
    ScopedIpcPresence& operator=(const ScopedIpcPresence&) = delete;

    [[nodiscard]] static ScopedIpcPresence create(const std::wstring& event_name) noexcept;
    [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }
    void signal() noexcept;
    void wait(uint32_t timeout_ms) noexcept;
    void release() noexcept;

private:
    HANDLE handle_ = nullptr;
};

// Returns true when any process currently holds a live ScopedIpcPresence handle for event_name.
[[nodiscard]] bool is_ipc_presence_active(const std::wstring& event_name) noexcept;

// Classifies changes between two InstanceConfig snapshots into live-applicable vs boot-only fields.
struct SettingsDiff {
    bool live_changed = false;
    bool boot_only_changed = false;
};

[[nodiscard]] SettingsDiff classify_settings_diff(
    const InstanceConfig& before,
    const InstanceConfig& after) noexcept;

// Returns true if any non-GNSS setting (live or boot-only) differs between two configs.
[[nodiscard]] bool has_non_gnss_settings_diff(
    const InstanceConfig& before,
    const InstanceConfig& after) noexcept;

} // namespace qiv::app

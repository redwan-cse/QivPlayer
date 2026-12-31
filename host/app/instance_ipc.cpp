// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/instance_ipc.hpp"

#include <cstdio>
#include <cwctype>
#include <utility>

namespace qiv::app {

namespace {

constexpr uint32_t kHwndSlotMagic = 0x51495648u; // "QIVH"

struct HwndShmSlot {
    uint64_t hwnd_bits = 0ULL;
    uint32_t pid = 0u;
    uint32_t magic = 0u;
};

static_assert(sizeof(HwndShmSlot) == 16u);

std::wstring ascii_to_wide(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

std::wstring sanitize_ipc_token(std::string_view raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (char c : raw) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '_' || c == '-';
        out.push_back(ok ? static_cast<wchar_t>(static_cast<unsigned char>(c)) : L'_');
    }
    if (out.empty()) {
        out = L"default";
    }
    return out;
}

bool try_focus_from_shm(const std::wstring& shm_name) noexcept {
    HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, shm_name.c_str());
    if (map == nullptr) {
        return false;
    }
    const auto* slot = static_cast<const HwndShmSlot*>(
        MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(HwndShmSlot)));
    HwndShmSlot copy{};
    if (slot != nullptr) {
        copy = *slot;
        UnmapViewOfFile(slot);
    }
    CloseHandle(map);

    if (copy.magic != kHwndSlotMagic || copy.pid == 0u || copy.hwnd_bits == 0ULL) {
        return false;
    }
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(copy.hwnd_bits));
    if (!IsWindow(hwnd)) {
        return false;
    }
    DWORD owner_pid = 0u;
    if (GetWindowThreadProcessId(hwnd, &owner_pid) == 0u || owner_pid != copy.pid) {
        return false;
    }
    (void)AllowSetForegroundWindow(copy.pid);
    return PostMessageW(hwnd, ipc_bring_to_front_message(), 0, 0) != FALSE;
}

} // namespace

std::string compute_instances_root_hash(const std::filesystem::path& instances_root) {
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(instances_root, ec);
    if (ec || norm.empty()) {
        norm = instances_root.lexically_normal();
    }
    std::wstring wide = norm.wstring();
    while (wide.size() > 1u && (wide.back() == L'\\' || wide.back() == L'/')) {
        wide.pop_back();
    }
    uint64_t h = 0xCBF29CE484222325ULL;
    for (wchar_t ch : wide) {
        if (ch == L'/') {
            ch = L'\\';
        }
        const wchar_t lower = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
        h ^= static_cast<uint64_t>(lower & 0xFFu);
        h *= 0x100000001B3ULL;
        h ^= static_cast<uint64_t>((lower >> 8) & 0xFFu);
        h *= 0x100000001B3ULL;
    }
    char hex[17]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(h));
    return std::string(hex);
}

std::wstring ipc_manager_mutex_name(const std::filesystem::path& instances_root) {
    return L"Local\\QivPlayer_Manager_" + ascii_to_wide(compute_instances_root_hash(instances_root));
}

std::wstring ipc_manager_hwnd_shm_name(const std::filesystem::path& instances_root) {
    return L"Local\\QivPlayer_MgrHwnd_" + ascii_to_wide(compute_instances_root_hash(instances_root));
}

std::wstring ipc_settings_mutex_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_Settings_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_settings_hwnd_shm_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_SetHwnd_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_location_picker_mutex_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_LocPicker_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_location_picker_hwnd_shm_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_LocHwnd_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_reload_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_Reload_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_settings_reload_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_SetReload_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_restart_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_Restart_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_restarting_event_name(
    const std::filesystem::path& instances_root,
    std::string_view instance_id) {
    return L"Local\\QivPlayer_Restarting_" +
           ascii_to_wide(compute_instances_root_hash(instances_root)) +
           L"_" + sanitize_ipc_token(instance_id);
}

std::wstring ipc_manager_refresh_event_name(const std::filesystem::path& instances_root) {
    return L"Local\\QivPlayer_MgrRefresh_" + ascii_to_wide(compute_instances_root_hash(instances_root));
}

UINT ipc_bring_to_front_message() noexcept {
    static const UINT msg = RegisterWindowMessageW(L"QivPlayer.BringToFront");
    return msg;
}

WindowSingletonGuard::~WindowSingletonGuard() {
    release();
}

WindowSingletonGuard::WindowSingletonGuard(WindowSingletonGuard&& other) noexcept
    : mutex_(std::exchange(other.mutex_, nullptr)),
      shm_(std::exchange(other.shm_, nullptr)) {}

WindowSingletonGuard& WindowSingletonGuard::operator=(WindowSingletonGuard&& other) noexcept {
    if (this != &other) {
        release();
        mutex_ = std::exchange(other.mutex_, nullptr);
        shm_ = std::exchange(other.shm_, nullptr);
    }
    return *this;
}

std::optional<WindowSingletonGuard> WindowSingletonGuard::try_acquire_or_focus(
    const std::wstring& mutex_name,
    const std::wstring& shm_name,
    bool* focused_existing) {
    if (focused_existing != nullptr) {
        *focused_existing = false;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, mutex_name.c_str());
    if (mutex == nullptr) {
        return std::nullopt;
    }

    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (try_focus_from_shm(shm_name)) {
            CloseHandle(mutex);
            if (focused_existing != nullptr) {
                *focused_existing = true;
            }
            return std::nullopt;
        }
        // Check whether the mutex is currently unowned (WAIT_OBJECT_0) or abandoned by a crashed
        // process (WAIT_ABANDONED); otherwise a live owner is racing startup or tearing down.
        bool acquired = false;
        DWORD wait_rc = WaitForSingleObject(mutex, 0u);
        if (wait_rc == WAIT_OBJECT_0 || wait_rc == WAIT_ABANDONED) {
            acquired = true;
        } else {
            for (int i = 0; i < 10; ++i) {
                Sleep(50u);
                if (try_focus_from_shm(shm_name)) {
                    if (focused_existing != nullptr) {
                        *focused_existing = true;
                    }
                    break;
                }
                wait_rc = WaitForSingleObject(mutex, 0u);
                if (wait_rc == WAIT_OBJECT_0 || wait_rc == WAIT_ABANDONED) {
                    acquired = true;
                    break;
                }
            }
        }
        if (!acquired) {
            CloseHandle(mutex);
            return std::nullopt;
        }
    }

    HANDLE shm = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
        static_cast<DWORD>(sizeof(HwndShmSlot)), shm_name.c_str());
    if (shm != nullptr) {
        if (auto* slot = static_cast<HwndShmSlot*>(
                MapViewOfFile(shm, FILE_MAP_WRITE, 0u, 0u, sizeof(HwndShmSlot)));
            slot != nullptr) {
            *slot = HwndShmSlot{};
            UnmapViewOfFile(slot);
        }
    }
    return WindowSingletonGuard(mutex, shm);
}

void WindowSingletonGuard::publish_hwnd(HWND hwnd) noexcept {
    if (shm_ == nullptr || hwnd == nullptr) {
        return;
    }
    if (auto* slot = static_cast<HwndShmSlot*>(
            MapViewOfFile(shm_, FILE_MAP_WRITE, 0u, 0u, sizeof(HwndShmSlot)));
        slot != nullptr) {
        slot->hwnd_bits = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        slot->pid = static_cast<uint32_t>(GetCurrentProcessId());
        slot->magic = kHwndSlotMagic;
        UnmapViewOfFile(slot);
    }
}

void WindowSingletonGuard::release() noexcept {
    if (shm_ != nullptr) {
        if (auto* slot = static_cast<HwndShmSlot*>(
                MapViewOfFile(shm_, FILE_MAP_WRITE, 0u, 0u, sizeof(HwndShmSlot)));
            slot != nullptr) {
            *slot = HwndShmSlot{};
            UnmapViewOfFile(slot);
        }
        CloseHandle(shm_);
        shm_ = nullptr;
    }
    if (mutex_ != nullptr) {
        ReleaseMutex(mutex_);
        CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

IpcSignalListener::~IpcSignalListener() {
    release();
}

IpcSignalListener::IpcSignalListener(IpcSignalListener&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)) {}

IpcSignalListener& IpcSignalListener::operator=(IpcSignalListener&& other) noexcept {
    if (this != &other) {
        release();
        handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
}

IpcSignalListener IpcSignalListener::create(const std::wstring& event_name) noexcept {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, event_name.c_str());
    return IpcSignalListener(ev);
}

bool IpcSignalListener::consume() noexcept {
    if (handle_ == nullptr || WaitForSingleObject(handle_, 0u) != WAIT_OBJECT_0) {
        return false;
    }
    (void)ResetEvent(handle_);
    return true;
}

void IpcSignalListener::release() noexcept {
    if (handle_ != nullptr) {
        CloseHandle(handle_);
        handle_ = nullptr;
    }
}

bool pulse_ipc_event(const std::wstring& event_name) noexcept {
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name.c_str());
    if (ev == nullptr) {
        return false;
    }
    const BOOL ok = SetEvent(ev);
    CloseHandle(ev);
    return ok != FALSE;
}

ScopedIpcPresence::~ScopedIpcPresence() {
    release();
}

ScopedIpcPresence::ScopedIpcPresence(ScopedIpcPresence&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)) {}

ScopedIpcPresence& ScopedIpcPresence::operator=(ScopedIpcPresence&& other) noexcept {
    if (this != &other) {
        release();
        handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
}

ScopedIpcPresence ScopedIpcPresence::create(const std::wstring& event_name) noexcept {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, event_name.c_str());
    return ScopedIpcPresence(ev);
}

void ScopedIpcPresence::signal() noexcept {
    if (handle_ != nullptr) {
        (void)SetEvent(handle_);
    }
}

void ScopedIpcPresence::wait(uint32_t timeout_ms) noexcept {
    if (handle_ != nullptr) {
        (void)WaitForSingleObject(handle_, static_cast<DWORD>(timeout_ms));
    }
}

void ScopedIpcPresence::release() noexcept {
    if (handle_ != nullptr) {
        CloseHandle(handle_);
        handle_ = nullptr;
    }
}

bool is_ipc_presence_active(const std::wstring& event_name) noexcept {
    HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, event_name.c_str());
    if (ev == nullptr) {
        return false;
    }
    CloseHandle(ev);
    return true;
}

SettingsDiff classify_settings_diff(
    const InstanceConfig& before,
    const InstanceConfig& after) noexcept {
    SettingsDiff diff{};
    diff.live_changed =
        (before.name != after.name) ||
        (before.audio_muted != after.audio_muted) ||
        (before.audio_auto_mute_minimized != after.audio_auto_mute_minimized) ||
        (before.audio_output_device_id != after.audio_output_device_id) ||
        (before.audio_input_device_id != after.audio_input_device_id) ||
        (before.camera_source != after.camera_source) ||
        (before.camera_media_path != after.camera_media_path) ||
        (before.gnss_mode != after.gnss_mode) ||
        (before.gnss_preset_id != after.gnss_preset_id) ||
        (before.gnss_latitude != after.gnss_latitude) ||
        (before.gnss_longitude != after.gnss_longitude) ||
        (before.gnss_altitude_m != after.gnss_altitude_m) ||
        (before.gnss_gpx_path != after.gnss_gpx_path) ||
        (before.gnss_gpx_speed_mps != after.gnss_gpx_speed_mps) ||
        (before.gnss_gpx_loop != after.gnss_gpx_loop) ||
        (before.gnss_use_ip_center != after.gnss_use_ip_center) ||
        (before.smart_memory_reclaim != after.smart_memory_reclaim) ||
        (before.vsync != after.vsync) ||
        (before.refresh_hz != after.refresh_hz) ||
        (before.max_fps != after.max_fps) ||
        (before.show_fps_overlay != after.show_fps_overlay) ||
        (before.idle_fps_reduction_enabled != after.idle_fps_reduction_enabled) ||
        (before.idle_fps_limit != after.idle_fps_limit) ||
        (before.remember_window_geometry != after.remember_window_geometry) ||
        (before.custom_cursor != after.custom_cursor) ||
        (before.show_right_dock != after.show_right_dock) ||
        (before.always_on_top != after.always_on_top);
    diff.boot_only_changed =
        (before.profile != after.profile) ||
        (before.vcpu_count != after.vcpu_count) ||
        (before.ram_mb != after.ram_mb) ||
        (before.storage_gb != after.storage_gb) ||
        (before.audio_disabled != after.audio_disabled) ||
        (before.width != after.width) ||
        (before.height != after.height) ||
        (before.dpi != after.dpi) ||
        (before.auto_dpi != after.auto_dpi) ||
        (before.device_name != after.device_name) ||
        (before.wifi_ssid != after.wifi_ssid) ||
        (before.carrier_name != after.carrier_name) ||
        (before.mcc_mnc != after.mcc_mnc) ||
        (before.imei != after.imei) ||
        (before.phone_number != after.phone_number) ||
        (before.net_mode != after.net_mode) ||
        (before.gfx_backend != after.gfx_backend) ||
        (before.shader_cache_max_mb != after.shader_cache_max_mb) ||
        (before.prefer_discrete_gpu != after.prefer_discrete_gpu) ||
        (before.model_preset_id != after.model_preset_id) ||
        (before.device_brand != after.device_brand) ||
        (before.device_manufacturer != after.device_manufacturer) ||
        (before.device_model != after.device_model) ||
        (before.device_code != after.device_code) ||
        (before.gpu_preset_id != after.gpu_preset_id) ||
        (before.gpu_vendor != after.gpu_vendor) ||
        (before.gpu_renderer != after.gpu_renderer) ||
        (before.identity_overrides_enabled != after.identity_overrides_enabled) ||
        (before.adb_enabled != after.adb_enabled) ||
        (before.gms_enabled != after.gms_enabled);
    return diff;
}

bool has_non_gnss_settings_diff(
    const InstanceConfig& before,
    const InstanceConfig& after) noexcept {
    InstanceConfig normalized_after = after;
    normalized_after.gnss_mode = before.gnss_mode;
    normalized_after.gnss_preset_id = before.gnss_preset_id;
    normalized_after.gnss_latitude = before.gnss_latitude;
    normalized_after.gnss_longitude = before.gnss_longitude;
    normalized_after.gnss_altitude_m = before.gnss_altitude_m;
    normalized_after.gnss_gpx_path = before.gnss_gpx_path;
    normalized_after.gnss_gpx_speed_mps = before.gnss_gpx_speed_mps;
    normalized_after.gnss_gpx_loop = before.gnss_gpx_loop;
    normalized_after.gnss_use_ip_center = before.gnss_use_ip_center;
    const SettingsDiff diff = classify_settings_diff(before, normalized_after);
    return diff.live_changed || diff.boot_only_changed;
}

} // namespace qiv::app

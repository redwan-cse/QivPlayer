// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/cli_mode.hpp"
#include "app/instance_ipc.hpp"
#include "app/instance_manager.hpp"
#include "app/ui_prefs.hpp"

#include <Windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* prefix) {
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(GetTickCount64()));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::atomic<int> g_bring_to_front_count{0};

LRESULT CALLBACK test_ipc_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == qiv::app::ipc_bring_to_front_message()) {
        g_bring_to_front_count.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace

TEST_CASE("Phase 6G IPC: Local session naming, singleton HWND focus handoff, stale PID recovery, events, and ui_prefs", "[phase6g][ipc]") {
    TempDir tmp_a("qiv_6g_ipc_a");
    TempDir tmp_b("qiv_6g_ipc_b");
    const auto root_a = tmp_a.path / "instances";
    const auto root_b = tmp_b.path / "instances";
    std::filesystem::create_directories(root_a);
    std::filesystem::create_directories(root_b);

    // 1. Canonical 16-hex root hash and strict Local\ session namespace.
    const std::string hash_a = qiv::app::compute_instances_root_hash(root_a);
    const std::string hash_b = qiv::app::compute_instances_root_hash(root_b);
    REQUIRE(hash_a.size() == 16u);
    REQUIRE(hash_a != hash_b);

    const std::wstring mgr_mtx = qiv::app::ipc_manager_mutex_name(root_a);
    const std::wstring mgr_shm = qiv::app::ipc_manager_hwnd_shm_name(root_a);
    const std::wstring set_mtx_def = qiv::app::ipc_settings_mutex_name(root_a, "default");
    const std::wstring set_mtx_2 = qiv::app::ipc_settings_mutex_name(root_a, "inst-2");
    const std::wstring reload_ev = qiv::app::ipc_reload_event_name(root_a, "default");
    const std::wstring restart_ev = qiv::app::ipc_restart_event_name(root_a, "default");
    const std::wstring mgr_ref_ev = qiv::app::ipc_manager_refresh_event_name(root_a);

    REQUIRE(mgr_mtx.starts_with(L"Local\\QivPlayer_Manager_"));
    REQUIRE(mgr_shm.starts_with(L"Local\\QivPlayer_MgrHwnd_"));
    REQUIRE(set_mtx_def.starts_with(L"Local\\QivPlayer_Settings_"));
    REQUIRE(set_mtx_def != set_mtx_2);
    REQUIRE(reload_ev.starts_with(L"Local\\QivPlayer_Reload_"));
    REQUIRE(restart_ev.starts_with(L"Local\\QivPlayer_Restart_"));
    REQUIRE(mgr_ref_ev.starts_with(L"Local\\QivPlayer_MgrRefresh_"));
    REQUIRE(qiv::app::ipc_bring_to_front_message() >= 0xC000u);

    // 2. Review Focus #1: Stale/dead PID & bogus HWND left in shared memory without mutex owner
    //    must be overwritten cleanly when a fresh launch acquires the singleton guard.
    {
        struct StaleSlot {
            uint64_t hwnd_bits = 0x1234ULL;
            uint32_t pid = 0xFFFFFFFFu;
            uint32_t magic = 0x51495648u;
        };
        HANDLE stale_map = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(StaleSlot), mgr_shm.c_str());
        REQUIRE(stale_map != nullptr);
        auto* view = static_cast<StaleSlot*>(MapViewOfFile(stale_map, FILE_MAP_WRITE, 0, 0, sizeof(StaleSlot)));
        REQUIRE(view != nullptr);
        *view = StaleSlot{};
        UnmapViewOfFile(view);

        bool focused_existing = true;
        auto guard = qiv::app::WindowSingletonGuard::try_acquire_or_focus(mgr_mtx, mgr_shm, &focused_existing);
        REQUIRE(guard.has_value());
        REQUIRE_FALSE(focused_existing);

        // Register a real message-only HWND, publish it, and verify a second launch focuses it.
        const wchar_t* cls_name = L"QivPlayerPhase6GIpcTestWnd";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = test_ipc_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = cls_name;
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(
            0, cls_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        REQUIRE(hwnd != nullptr);

        g_bring_to_front_count.store(0, std::memory_order_relaxed);
        guard->publish_hwnd(hwnd);

        bool focused_second = false;
        auto dup = qiv::app::WindowSingletonGuard::try_acquire_or_focus(mgr_mtx, mgr_shm, &focused_second);
        REQUIRE_FALSE(dup.has_value());
        REQUIRE(focused_second);

        MSG msg{};
        while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        REQUIRE(g_bring_to_front_count.load(std::memory_order_relaxed) == 1);

        DestroyWindow(hwnd);
        UnregisterClassW(cls_name, GetModuleHandleW(nullptr));
        CloseHandle(stale_map);
    }

    // 3. Named Win32 Reload / Restart / ManagerRefresh events signal and auto-reset cleanly.
    {
        REQUIRE_FALSE(qiv::app::pulse_ipc_event(reload_ev));
        auto listener = qiv::app::IpcSignalListener::create(reload_ev);
        REQUIRE(listener.valid());
        REQUIRE_FALSE(listener.consume());
        REQUIRE(qiv::app::pulse_ipc_event(reload_ev));
        REQUIRE(listener.consume());
        REQUIRE_FALSE(listener.consume());
    }

    // 4. Shared ui_prefs.json atomic persistence & missing/corrupt fallback.
    {
        const auto missing = qiv::app::load_ui_preferences(root_a);
        REQUIRE_FALSE(missing.dark_theme);

        qiv::app::UiPreferences prefs{};
        prefs.dark_theme = true;
        REQUIRE(qiv::app::save_ui_preferences(root_a, prefs));
        const auto reloaded = qiv::app::load_ui_preferences(root_a);
        REQUIRE(reloaded.dark_theme);

        // Corrupt JSON degrades safely to light theme default.
        std::ofstream corrupt(root_a.parent_path() / "ui_prefs.json", std::ios::binary | std::ios::trunc);
        corrupt << "{ broken json";
        corrupt.close();
        REQUIRE_FALSE(qiv::app::load_ui_preferences(root_a).dark_theme);
    }
}

TEST_CASE("Phase 6G CLI: default launch opens Manager while --instance and --settings route cleanly", "[phase6g][cli]") {
    using qiv::app::LaunchMode;
    using qiv::app::LaunchModeInputs;
    using qiv::app::resolve_launch_mode;

    // Bare qivplayer.exe (no arguments) opens the standalone Multi-Device Manager hub.
    REQUIRE(resolve_launch_mode(LaunchModeInputs{}) == LaunchMode::Manager);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.explicit_manager = true}) == LaunchMode::Manager);

    // Explicit --settings opens the independent Device Settings window.
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.explicit_settings = true}) == LaunchMode::Settings);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.explicit_settings = true, .has_instance = true}) == LaunchMode::Settings);

    // Direct instance, staged android-dir, kernel, benchmark, or probe flags boot Emulator mode.
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.has_instance = true}) == LaunchMode::Emulator);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.has_android_dir = true}) == LaunchMode::Emulator);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.has_kernel = true}) == LaunchMode::Emulator);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.benchmark = true}) == LaunchMode::Emulator);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.probe_interop = true}) == LaunchMode::Emulator);

    // CLI management, headless, and dump-metrics route to CliUtility.
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.cli_command = true}) == LaunchMode::CliUtility);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.headless = true}) == LaunchMode::CliUtility);
    REQUIRE(resolve_launch_mode(LaunchModeInputs{.dump_metrics = true}) == LaunchMode::CliUtility);

    // Per-instance live-safe shell preferences persist through instance.json with clean defaults.
    TempDir tmp("qiv_6g_shell_prefs");
    const auto template_ud = tmp.path / "template.img";
    {
        std::ofstream ofs(template_ud, std::ios::binary | std::ios::trunc);
        ofs << "ud";
    }
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("ShellPrefs", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE(created->vsync == true);
    REQUIRE(created->show_right_dock == true);
    REQUIRE(created->always_on_top == false);

    created->vsync = false;
    created->show_right_dock = false;
    created->always_on_top = true;
    REQUIRE(mgr.save_instance(*created).has_value());

    auto reloaded = mgr.load_instance(created->id);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->vsync == false);
    REQUIRE(reloaded->show_right_dock == false);
    REQUIRE(reloaded->always_on_top == true);
}

TEST_CASE("Phase 6G Settings IPC: live-safe vs boot-only diff detection and stopped-instance save safety", "[phase6g][settings]") {
    qiv::app::InstanceConfig base{};
    qiv::app::InstanceConfig next = base;

    // Identical configs produce no live or boot-only changes.
    auto diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE_FALSE(diff.live_changed);
    REQUIRE_FALSE(diff.boot_only_changed);

    // Live-safe fields apply without restarting the emulator.
    next.audio_muted = true;
    diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE(diff.live_changed);
    REQUIRE_FALSE(diff.boot_only_changed);

    next = base;
    next.name = "Renamed Phone";
    next.smart_memory_reclaim = !base.smart_memory_reclaim;
    next.vsync = !base.vsync;
    next.show_right_dock = !base.show_right_dock;
    next.always_on_top = !base.always_on_top;
    diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE(diff.live_changed);
    REQUIRE_FALSE(diff.boot_only_changed);

    // Boot-only hardware/identity/display fields require restart.
    next = base;
    next.ram_mb = 8192u;
    diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE(diff.boot_only_changed);

    next = base;
    next.gpu_preset_id = "adreno_740";
    diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE(diff.boot_only_changed);

    next = base;
    next.width = 1080u;
    next.height = 1920u;
    diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE(diff.boot_only_changed);

    // Review Focus #5: Saving an instance when stopped leaves zero .tmp files and does not fail IPC pulse.
    TempDir tmp("qiv_6g_save_stopped");
    const auto template_ud = tmp.path / "template.img";
    {
        std::ofstream ofs(template_ud, std::ios::binary | std::ios::trunc);
        ofs << "ud";
    }
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto created = mgr.create_instance("StoppedOne", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(created.has_value());
    REQUIRE_FALSE(mgr.is_instance_running(created->id));

    created->audio_muted = true;
    REQUIRE(mgr.save_instance(*created).has_value());
    REQUIRE_FALSE(qiv::app::pulse_ipc_event(
        qiv::app::ipc_restart_event_name(mgr.root(), created->id)));

    size_t tmp_files = 0u;
    for (const auto& entry : std::filesystem::directory_iterator(mgr.instance_dir(created->id))) {
        if (entry.path().extension() == ".tmp") {
            ++tmp_files;
        }
    }
    REQUIRE(tmp_files == 0u);
}

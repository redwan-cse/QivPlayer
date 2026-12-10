// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/app_tab_bridge.hpp"
#include "app/cli_mode.hpp"
#include "app/instance_ipc.hpp"
#include "app/instance_manager.hpp"
#include "app/ui_prefs.hpp"
#include "shell/imgui_overlay.hpp"

#include <Windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "shell/fluent_theme.hpp"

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
    next.camera_source = "screen_region";
    diff = qiv::app::classify_settings_diff(base, next);
    REQUIRE(diff.live_changed);
    REQUIRE_FALSE(diff.boot_only_changed);

    // Changing only camera_source must be live-safe (never forces VM reboot).
    next = base;
    next.camera_source = "virtual";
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

TEST_CASE("Phase 6G AppTabs: AOSP 16 recents parser, package sanitizer, and friendly labels", "[phase6g][tabs]") {
    // 1. Strict package name sanitizer rejects shell metacharacters and traversal (Review Focus #3).
    REQUIRE(qiv::app::is_valid_android_package_name("com.android.gallery3d"));
    REQUIRE(qiv::app::is_valid_android_package_name("org.chromium.chrome"));
    REQUIRE(qiv::app::is_valid_android_package_name("com.android.camera2"));
    REQUIRE(qiv::app::is_valid_android_package_name("com.google.android.youtube"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name(""));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("ab"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("com.foo;rm -rf /"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("com.foo && id"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("com.foo$(id)"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("com.foo bar"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("../etc/passwd"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("com..foo"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name(".com.foo"));
    REQUIRE_FALSE(qiv::app::is_valid_android_package_name("com.foo."));

    // 2. System/shell package exclusion filter.
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.android.launcher3"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.android.systemui"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.android.permissioncontroller"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.google.android.permissioncontroller"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.android.packageinstaller"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.google.android.packageinstaller"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("com.android.provision"));
    REQUIRE(qiv::app::is_excluded_system_tab_package("android"));
    REQUIRE_FALSE(qiv::app::is_excluded_system_tab_package("com.android.gallery3d"));
    REQUIRE_FALSE(qiv::app::is_excluded_system_tab_package("com.android.camera2"));
    REQUIRE_FALSE(qiv::app::is_excluded_system_tab_package("org.chromium.chrome"));
    REQUIRE_FALSE(qiv::app::is_excluded_system_tab_package("com.android.settings"));

    // 3. Curated friendly labels + title-cased tail fallback.
    REQUIRE(qiv::app::friendly_app_tab_label("com.android.gallery3d") == "Gallery");
    REQUIRE(qiv::app::friendly_app_tab_label("com.android.camera2") == "Camera");
    REQUIRE(qiv::app::friendly_app_tab_label("org.chromium.chrome") == "Chromium");
    REQUIRE(qiv::app::friendly_app_tab_label("com.android.chrome") == "Chrome");
    REQUIRE(qiv::app::friendly_app_tab_label("org.mozilla.firefox") == "Firefox");
    REQUIRE(qiv::app::friendly_app_tab_label("com.android.settings") == "Settings");
    REQUIRE(qiv::app::friendly_app_tab_label("com.android.vending") == "Play Store");
    REQUIRE(qiv::app::friendly_app_tab_label("com.facebook.katana") == "Facebook");
    REQUIRE(qiv::app::friendly_app_tab_label("com.example.super_racer") == "Super Racer");

    // 4. AOSP 16 dumpsys activity recents parser handles real AOSP 16 output (custom taskAffinity,
    //    `nonResizable}` suffix, `mActivityComponent=`) and rejects injected lines.
    const std::string sample_recents =
        "ACTIVITY MANAGER RECENT TASKS (dumpsys activity recents)\n"
        "  Recent tasks:\n"
        "  * Recent #0: Task{6f36ce2 #14 type=standard A=10046:com.android.camera.CameraActivity nonResizable}\n"
        "    origActivity=com.android.camera2/com.android.camera.CameraLauncher\n"
        "    mActivityComponent=com.android.camera2/com.android.camera.CameraActivity\n"
        "  * Recent #1: Task{97e424a #13 type=standard A=10047:com.android.gallery3d}\n"
        "    mActivityComponent=com.android.gallery3d/.app.GalleryActivity\n"
        "  * Recent #2: Task{8a41001 #12 type=standard A=10055:com.evil;touch /data/local/tmp/pwn U=0 visible=false sz=1}\n"
        "  * Recent #3: Task{fe08c31 #11 type=standard A=1000:com.android.settings.root}\n"
        "    origActivity=com.android.settings/.Settings\n"
        "    mActivityComponent=com.android.settings/.homepage.SettingsHomepageActivity\n"
        "  * Recent #4: Task{9e2c110 #1 type=home A=10088:com.android.launcher3}\n";

    const auto tabs = qiv::app::parse_aosp16_recent_tasks(sample_recents, "com.android.camera2");
    REQUIRE(tabs.size() == 3u);
    REQUIRE(tabs[0].task_id == 14);
    REQUIRE(tabs[0].package_name == "com.android.camera2");
    REQUIRE(tabs[0].title == "Camera");
    REQUIRE(tabs[0].active);
    REQUIRE(tabs[1].task_id == 13);
    REQUIRE(tabs[1].package_name == "com.android.gallery3d");
    REQUIRE(tabs[1].title == "Gallery");
    REQUIRE_FALSE(tabs[1].active);
    REQUIRE(tabs[2].task_id == 11);
    REQUIRE(tabs[2].package_name == "com.android.settings");
    REQUIRE(tabs[2].title == "Settings");
    REQUIRE_FALSE(tabs[2].active);

    // Returning to launcher clears active flag across all app tabs so Home tab highlights.
    const auto home_tabs = qiv::app::parse_aosp16_recent_tasks(sample_recents, "com.android.launcher3");
    REQUIRE(home_tabs.size() == 3u);
    for (const auto& t : home_tabs) {
        REQUIRE_FALSE(t.active);
    }
}

TEST_CASE("Phase 6G TopBar: responsive MuMu full-app tab strip never clips right actions at 540px..4K", "[phase6g][topbar]") {
    using qiv::shell::compute_app_tab_bar_layout;

    // Zero open apps renders no app tabs or overflow button.
    const auto empty = compute_app_tab_bar_layout(500.0f, 0u, 1.0f);
    REQUIRE(empty.visible_count == 0u);
    REQUIRE(empty.overflow_count == 0u);
    REQUIRE_FALSE(empty.show_overflow_button);

    // Portrait 540px (~180px remaining between Home tab and right action cluster) with 8 open apps (Review Focus #4).
    const auto narrow = compute_app_tab_bar_layout(180.0f, 8u, 1.0f);
    REQUIRE(narrow.visible_count >= 1u);
    REQUIRE(narrow.visible_count <= 2u);
    REQUIRE(narrow.show_overflow_button);
    REQUIRE(narrow.visible_count + narrow.overflow_count == 8u);
    REQUIRE(narrow.total_used_px <= 180.0f + 0.5f);

    // Wide 1920x1080 Landscape (~900px available) with 4 open apps fits all 4 cleanly without overflow.
    const auto wide = compute_app_tab_bar_layout(900.0f, 4u, 1.0f);
    REQUIRE(wide.visible_count == 4u);
    REQUIRE(wide.overflow_count == 0u);
    REQUIRE_FALSE(wide.show_overflow_button);
    REQUIRE(wide.total_used_px <= 900.0f + 0.5f);

    // Extreme narrow window (~40px available) collapses all 5 open apps into the overflow menu button.
    const auto tiny = compute_app_tab_bar_layout(40.0f, 5u, 1.0f);
    REQUIRE(tiny.visible_count == 0u);
    REQUIRE(tiny.overflow_count == 5u);
    REQUIRE(tiny.show_overflow_button);
}

TEST_CASE("Phase 6G Review Fixes: manual-reset IPC, Portrait 540px top bar, singleton recovery, concurrent save, and tab bridge hardening", "[phase6g][review_fixes]") {
    auto read_repo_file = [](const char* rel_path) -> std::string {
        const auto full = std::filesystem::path(QIV_SOURCE_DIR) / rel_path;
        std::ifstream ifs(full, std::ios::binary);
        REQUIRE(ifs.is_open());
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    };

    // Fix 1 (Critical #1): Standalone Settings Display tab must NOT contain duplicate legacy ##DispShell card.
    {
        const std::string overlay_src = read_repo_file("host/shell/imgui_overlay.cpp");
        CHECK(overlay_src.find("##DispShell") == std::string::npos);
    }

    // Fix 2 (Critical #2): IpcSignalListener must survive MsgWaitForMultipleObjectsEx wakeup
    // (manual-reset event cleared explicitly inside consume()) so Manager & Settings never drop IPC signals.
    {
        TempDir tmp("qiv_6g_rev_ipc");
        const std::wstring ev_name = qiv::app::ipc_manager_refresh_event_name(tmp.path / "instances");
        auto listener = qiv::app::IpcSignalListener::create(ev_name);
        REQUIRE(listener.valid());
        REQUIRE(qiv::app::pulse_ipc_event(ev_name));

        HANDLE h = listener.native_handle();
        const DWORD wait_rc = MsgWaitForMultipleObjectsEx(
            1u, &h, 50u, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        CHECK(wait_rc == WAIT_OBJECT_0);
        // After MsgWaitForMultipleObjectsEx woke on the event, consume() MUST still observe it once and clear it.
        CHECK(listener.consume());
        CHECK_FALSE(listener.consume());
    }

    // Fix 3 (Critical #3): Combined 540px Portrait top bar fits Home + >=1 active app tab + overflow + right cluster
    // without overlap in BOTH Segoe icon and ASCII fallback modes across DPI scales [1.0..2.0].
    {
        for (bool has_icons : {true, false}) {
            for (float sc : {1.0f, 1.5f, 2.0f}) {
                const float bar_w = 540.0f * sc;
                const auto tbl = qiv::shell::compute_top_bar_layout(bar_w, has_icons, false, sc);
                const float left_pad = 10.0f * sc;
                const float home_max_w = std::clamp(bar_w * 0.20f, 84.0f * sc, 152.0f * sc);
                const float tabs_start_x = left_pad + home_max_w + 4.0f * sc;
                const float tabs_right_limit = std::max(tabs_start_x, bar_w - tbl.right_cluster_w - 8.0f * sc);
                const float tabs_avail_w = std::max(0.0f, tabs_right_limit - tabs_start_x);
                const auto tabs = qiv::shell::compute_app_tab_bar_layout(tabs_avail_w, 8u, sc);

                INFO("has_icons=" << has_icons << " sc=" << sc
                                  << " right_cluster_w=" << tbl.right_cluster_w
                                  << " tabs_avail_w=" << tabs_avail_w
                                  << " visible=" << tabs.visible_count);
                CHECK(tabs.visible_count >= 1u);
                CHECK(tabs.show_overflow_button);
                CHECK(tabs_start_x + tabs.total_used_px + 8.0f * sc + tbl.right_cluster_w <= bar_w + 0.5f);
            }
        }
    }

    // Fix 4 (Important #4): WindowSingletonGuard must acquire an unowned existing mutex (WAIT_OBJECT_0)
    // and also acquire cleanly when a tearing-down owner releases the mutex during the retry window.
    {
        TempDir tmp("qiv_6g_rev_singleton");
        const auto root = tmp.path / "instances";
        const std::wstring mtx_a = qiv::app::ipc_settings_mutex_name(root, "unowned-case");
        const std::wstring shm_a = qiv::app::ipc_settings_hwnd_shm_name(root, "unowned-case");

        HANDLE unowned = CreateMutexW(nullptr, FALSE, mtx_a.c_str());
        REQUIRE(unowned != nullptr);
        bool focused = true;
        auto guard_a = qiv::app::WindowSingletonGuard::try_acquire_or_focus(mtx_a, shm_a, &focused);
        CHECK(guard_a.has_value());
        CHECK_FALSE(focused);
        guard_a.reset();
        CloseHandle(unowned);

        const std::wstring mtx_b = qiv::app::ipc_settings_mutex_name(root, "teardown-case");
        const std::wstring shm_b = qiv::app::ipc_settings_hwnd_shm_name(root, "teardown-case");
        std::atomic<bool> holder_ready{false};
        std::thread holder([&]() {
            HANDLE m = CreateMutexW(nullptr, TRUE, mtx_b.c_str());
            holder_ready.store(true, std::memory_order_release);
            Sleep(120u);
            if (m != nullptr) {
                ReleaseMutex(m);
                CloseHandle(m);
            }
        });
        while (!holder_ready.load(std::memory_order_acquire)) {
            Sleep(5u);
        }
        bool focused_b = true;
        auto guard_b = qiv::app::WindowSingletonGuard::try_acquire_or_focus(mtx_b, shm_b, &focused_b);
        holder.join();
        CHECK(guard_b.has_value());
        CHECK_FALSE(focused_b);
    }

    // Fix 5 (Important #5): Concurrent InstanceManager::save_instance from multiple threads
    // must use unique temp paths + atomic replace without collisions or lingering .tmp files.
    {
        TempDir tmp("qiv_6g_rev_save_race");
        const auto template_ud = tmp.path / "template.img";
        {
            std::ofstream ofs(template_ud, std::ios::binary | std::ios::trunc);
            ofs << "ud";
        }
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto created = mgr.create_instance("RaceTest", template_ud, qiv::app::AndroidProfile::Desktop);
        REQUIRE(created.has_value());

        std::atomic<int> failures{0};
        auto writer = [&](int worker_id) {
            for (int i = 0; i < 40; ++i) {
                auto cfg = *created;
                cfg.audio_muted = ((i + worker_id) % 2) == 0;
                cfg.name = "Race_" + std::to_string(worker_id) + "_" + std::to_string(i);
                if (!mgr.save_instance(cfg).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };
        std::thread t1(writer, 1);
        std::thread t2(writer, 2);
        t1.join();
        t2.join();

        CHECK(failures.load(std::memory_order_relaxed) == 0);
        auto loaded = mgr.load_instance(created->id);
        CHECK(loaded.has_value());
        size_t tmp_files = 0u;
        for (const auto& entry : std::filesystem::directory_iterator(mgr.instance_dir(created->id))) {
            if (entry.path().extension() == ".tmp") {
                ++tmp_files;
            }
        }
        CHECK(tmp_files == 0u);

        // Separate Settings reload event & restart-handoff presence marker do not collide with Emulator reload event.
        const auto root = tmp.path / "instances";
        const std::wstring emu_reload = qiv::app::ipc_reload_event_name(root, "default");
        const std::wstring set_reload = qiv::app::ipc_settings_reload_event_name(root, "default");
        const std::wstring restarting_ev = qiv::app::ipc_restarting_event_name(root, "default");
        CHECK(set_reload.starts_with(L"Local\\QivPlayer_SetReload_"));
        CHECK(set_reload != emu_reload);
        CHECK(restarting_ev.starts_with(L"Local\\QivPlayer_Restarting_"));
        CHECK_FALSE(qiv::app::is_ipc_presence_active(restarting_ev));
        {
            auto presence = qiv::app::ScopedIpcPresence::create(restarting_ev);
            CHECK(presence.valid());
            CHECK(qiv::app::is_ipc_presence_active(restarting_ev));
        }
        CHECK_FALSE(qiv::app::is_ipc_presence_active(restarting_ev));
    }

    // Fix 6 & 7 (Important #6 & #10): AppTabBridge must not close pipe read handle cross-thread,
    // and perform_snapshot_refresh must tolerate zero grep matches (`|| true`).
    {
        const std::string hpp_src = read_repo_file("host/app/app_tab_bridge.hpp");
        const std::string cpp_src = read_repo_file("host/app/app_tab_bridge.cpp");
        CHECK(hpp_src.find("logcat_stdout_read_") == std::string::npos);
        CHECK(cpp_src.find("grep -m1 -E 'topResumedActivity=|mResumedActivity:' || true") != std::string::npos);
    }
}

TEST_CASE("Multi-Device Manager delete guard enables deleting default or any stopped instance when >=2 instances exist", "[phase6g][shell][instance]") {
    using qiv::shell::HudInstanceCard;
    using qiv::shell::can_delete_instance_card;

    HudInstanceCard def_stopped{};
    def_stopped.id = "default";
    def_stopped.display_name = "QivPlayer";
    def_stopped.running = false;

    HudInstanceCard def_running = def_stopped;
    def_running.running = true;

    HudInstanceCard xiaomi_stopped{};
    xiaomi_stopped.id = "xiaomi-17";
    xiaomi_stopped.display_name = "Xiaomi 17";
    xiaomi_stopped.running = false;

    HudInstanceCard xiaomi_running = xiaomi_stopped;
    xiaomi_running.running = true;

    // Only 1 instance total: deleting is disabled regardless of whether it is default or custom.
    CHECK_FALSE(can_delete_instance_card(def_stopped, 1u));
    CHECK_FALSE(can_delete_instance_card(xiaomi_stopped, 1u));
    CHECK_FALSE(can_delete_instance_card(def_stopped, 0u));

    // 2+ instances total: any powered-off instance (including "default") is deletable.
    CHECK(can_delete_instance_card(def_stopped, 2u));
    CHECK(can_delete_instance_card(xiaomi_stopped, 2u));

    // Running instances are never deletable even when 2+ instances exist.
    CHECK_FALSE(can_delete_instance_card(def_running, 2u));
    CHECK_FALSE(can_delete_instance_card(xiaomi_running, 2u));
}

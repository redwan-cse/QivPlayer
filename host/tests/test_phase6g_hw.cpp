// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/app_tab_bridge.hpp"
#include "app/instance_ipc.hpp"
#include "app/instance_manager.hpp"
#include "app/private_adb_supervisor.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/adb_key_cpio.hpp"
#include "vmm/vm.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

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

struct ProcOut {
    bool launched = false;
    DWORD exit_code = 1u;
    std::string output;
};

ProcOut run_proc(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms) {
    ProcOut res{};
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0u)) {
        return res;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0u);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmd = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return res;
    }
    CloseHandle(wr);
    res.launched = true;

    auto drain_pipe = [&]() {
        DWORD avail = 0u;
        while (PeekNamedPipe(rd, nullptr, 0u, nullptr, &avail, nullptr) && avail > 0u) {
            char buf[4096]{};
            DWORD got = 0u;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf)));
            if (!ReadFile(rd, buf, want, &got, nullptr) || got == 0u) {
                break;
            }
            res.output.append(buf, got);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        drain_pipe();
        const DWORD w = WaitForSingleObject(pi.hProcess, 10u);
        if (w == WAIT_OBJECT_0) {
            drain_pipe();
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(pi.hProcess, 124u);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            drain_pipe();
            break;
        }
    }
    GetExitCodeProcess(pi.hProcess, &res.exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(rd);
    return res;
}

bool env_flag_enabled(const wchar_t* name) {
    wchar_t buf[32]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, 32);
    return n > 0 && (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T');
}

std::filesystem::path locate_qivplayer_exe() {
    wchar_t self_buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, self_buf, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return {};
    }
    const std::filesystem::path tests_dir = std::filesystem::path(self_buf).parent_path();
    const std::filesystem::path candidate = tests_dir.parent_path() / "app" / "qivplayer.exe";
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec)) {
        return candidate;
    }
    return {};
}

std::filesystem::path find_stage_dir() {
    wchar_t buf[512]{};
    const DWORD n = GetEnvironmentVariableW(L"QIV_AOSP_STAGE_DIR", buf, 512);
    if (n > 0 && n < 512) {
        return std::filesystem::path(buf);
    }
    return std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "stage" / "aosp16";
}

std::string trim_str(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t i = 0u;
    while (i < s.size() && (s[i] == '\r' || s[i] == '\n' || s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return s.substr(i);
}

uint64_t filetime_to_u64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

double sample_process_cpu_pct(HANDLE proc, std::chrono::milliseconds window) {
    FILETIME c0{}, e0{}, k0{}, u0{};
    FILETIME c1{}, e1{}, k1{}, u1{};
    if (GetProcessTimes(proc, &c0, &e0, &k0, &u0) == FALSE) {
        return 100.0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(window);
    const auto t1 = std::chrono::steady_clock::now();
    if (GetProcessTimes(proc, &c1, &e1, &k1, &u1) == FALSE) {
        return 100.0;
    }
    const double cpu_s =
        static_cast<double>((filetime_to_u64(k1) - filetime_to_u64(k0)) +
                            (filetime_to_u64(u1) - filetime_to_u64(u0))) * 1e-7;
    const double wall_s = std::chrono::duration<double>(t1 - t0).count();
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double cpus = std::max(1.0, static_cast<double>(si.dwNumberOfProcessors));
    return (wall_s > 0.0) ? ((cpu_s / (wall_s * cpus)) * 100.0) : 100.0;
}

double query_process_private_ws_mb(HANDLE proc) {
    PROCESS_MEMORY_COUNTERS_EX2 pmc2{};
    pmc2.cb = sizeof(pmc2);
    if (GetProcessMemoryInfo(proc, reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc2), sizeof(pmc2)) != FALSE &&
        pmc2.PrivateWorkingSetSize > 0u) {
        return static_cast<double>(pmc2.PrivateWorkingSetSize) / (1024.0 * 1024.0);
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(proc, reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc), sizeof(pmc)) != FALSE) {
        return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
    }
    return 999.0;
}

struct ChildGuiProcess {
    HANDLE process = nullptr;
    DWORD pid = 0u;

    ~ChildGuiProcess() {
        close_gracefully(true);
    }

    bool spawn(const std::filesystem::path& exe, const std::wstring& args) {
        std::wstring cmd = L"\"" + exe.wstring() + L"\"";
        if (!args.empty()) {
            cmd += L" " + args;
        }
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0u, nullptr, nullptr, &si, &pi) == FALSE) {
            return false;
        }
        CloseHandle(pi.hThread);
        process = pi.hProcess;
        pid = pi.dwProcessId;
        return true;
    }

    static BOOL CALLBACK close_pid_windows_cb(HWND hwnd, LPARAM lparam) {
        DWORD wpid = 0u;
        GetWindowThreadProcessId(hwnd, &wpid);
        if (wpid == static_cast<DWORD>(lparam)) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return TRUE;
    }

    DWORD close_gracefully(bool force_fallback = false) {
        if (process == nullptr) {
            return 0u;
        }
        EnumWindows(&close_pid_windows_cb, static_cast<LPARAM>(pid));
        DWORD rc = 1u;
        if (WaitForSingleObject(process, 5000u) != WAIT_OBJECT_0 && force_fallback) {
            (void)TerminateProcess(process, 1u);
            (void)WaitForSingleObject(process, 2000u);
        }
        (void)GetExitCodeProcess(process, &rc);
        CloseHandle(process);
        process = nullptr;
        pid = 0u;
        return rc;
    }
};

bool wait_for_named_mutex(const std::wstring& name, std::chrono::milliseconds timeout) {
    const auto dl = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < dl) {
        HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
        if (m != nullptr) {
            CloseHandle(m);
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

} // namespace

TEST_CASE("Phase 6G Multi-Window Gate: default Manager hub, standalone Settings windows, singletons & idle budgets", "[phase6g][multiwindow][hw]") {
    if (!env_flag_enabled(L"QIV_REQUIRE_PHASE6G_HW")) {
        SKIP("Set QIV_REQUIRE_PHASE6G_HW=1 to run Phase 6G Multi-Window IPC & Idle Gate.");
    }
    const auto exe = locate_qivplayer_exe();
    REQUIRE(!exe.empty());

    TempDir tmp("qiv_phase6g_multiwin");
    const auto root = tmp.path / "instances";
    const auto dummy_ud = tmp.path / "template.img";
    {
        std::ofstream ofs(dummy_ud, std::ios::binary | std::ios::trunc);
        ofs << "dummy_userdata";
    }
    qiv::app::InstanceManager mgr(root);
    auto def_inst = mgr.ensure_default_instance(dummy_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(def_inst.has_value());
    auto second_inst = mgr.create_instance("Second Phone", dummy_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(second_inst.has_value());

    const std::wstring mgr_mtx = qiv::app::ipc_manager_mutex_name(root);
    const std::wstring set_def_mtx = qiv::app::ipc_settings_mutex_name(root, "default");
    const std::wstring set_sec_mtx = qiv::app::ipc_settings_mutex_name(root, second_inst->id);

    // 1. Bare qivplayer.exe (no --manager, no --instance) opens standalone Manager without booting a VM.
    ChildGuiProcess manager_proc;
    REQUIRE(manager_proc.spawn(exe, L"--instances-dir \"" + root.wstring() + L"\""));
    REQUIRE(wait_for_named_mutex(mgr_mtx, std::chrono::seconds(8)));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    // Duplicate --manager launch must focus existing Manager and exit 0 quickly.
    const auto dup_mgr = run_proc(
        exe.wstring(), L"--manager --instances-dir \"" + root.wstring() + L"\"", 6000u);
    REQUIRE(dup_mgr.launched);
    REQUIRE(dup_mgr.exit_code == 0u);

    // 10s idle budget for Manager window (< 0.5% CPU, <= 80 MiB Private WS).
    const double mgr_cpu = sample_process_cpu_pct(manager_proc.process, std::chrono::seconds(10));
    const double mgr_ws_mb = query_process_private_ws_mb(manager_proc.process);
    INFO("manager_idle_cpu_pct=" << mgr_cpu << " manager_private_ws_mb=" << mgr_ws_mb);
    REQUIRE(mgr_cpu < 0.5);
    REQUIRE(mgr_ws_mb <= 80.0);

    // 2. Independent resizable Device Settings window per instance ID + singleton focus.
    ChildGuiProcess settings_def;
    REQUIRE(settings_def.spawn(
        exe, L"--settings --instance default --instances-dir \"" + root.wstring() + L"\""));
    REQUIRE(wait_for_named_mutex(set_def_mtx, std::chrono::seconds(8)));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    // Duplicate --settings --instance default focuses existing Settings window and exits 0.
    const auto dup_set = run_proc(
        exe.wstring(),
        L"--settings --instance default --instances-dir \"" + root.wstring() + L"\"",
        6000u);
    REQUIRE(dup_set.launched);
    REQUIRE(dup_set.exit_code == 0u);

    // Sibling Settings window for a second instance opens independently at the same time!
    ChildGuiProcess settings_sec;
    const std::wstring sec_id_w(second_inst->id.begin(), second_inst->id.end());
    REQUIRE(settings_sec.spawn(
        exe, L"--settings --instance " + sec_id_w + L" --instances-dir \"" + root.wstring() + L"\""));
    REQUIRE(wait_for_named_mutex(set_sec_mtx, std::chrono::seconds(8)));

    // 10s idle budget for Settings window (< 0.5% CPU, <= 80 MiB Private WS).
    const double set_cpu = sample_process_cpu_pct(settings_def.process, std::chrono::seconds(10));
    const double set_ws_mb = query_process_private_ws_mb(settings_def.process);
    INFO("settings_idle_cpu_pct=" << set_cpu << " settings_private_ws_mb=" << set_ws_mb);
    REQUIRE(set_cpu < 0.5);
    REQUIRE(set_ws_mb <= 80.0);

    // Closing Manager leaves sibling Settings windows alive until explicitly closed.
    REQUIRE(manager_proc.close_gracefully(false) == 0u);
    REQUIRE(WaitForSingleObject(settings_def.process, 100u) == WAIT_TIMEOUT);
    REQUIRE(settings_sec.close_gracefully(false) == 0u);
    REQUIRE(settings_def.close_gracefully(false) == 0u);
}

TEST_CASE("Phase 6G Live App Tabs Gate: full-app tabs discover, switch, and close apps at <1% idle CPU", "[phase6g][tabs][hw]") {
    if (!env_flag_enabled(L"QIV_REQUIRE_PHASE6G_HW")) {
        SKIP("Set QIV_REQUIRE_PHASE6G_HW=1 with staged AOSP 16 + adb.exe to run Phase 6G Live App Tabs Gate.");
    }
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const auto adb_path = qiv::app::find_host_adb_executable();
    if (!std::filesystem::is_regular_file(stage_dir / "system.erofs.img") ||
        !std::filesystem::is_regular_file(bzimage) || adb_path.empty()) {
        SKIP("Staged AOSP 16 images, bzImage, or adb.exe not found.");
    }

    TempDir tmp("qiv_phase6g_tabs_hw");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "Qiv6GTabs", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.vcpu_count = 4u;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.dpi = 240u;
    cfg.adb_port = 15597u;

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id));
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6G App Tabs Gate";
    wcfg.width = 640u;
    wcfg.height = 360u;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto win = std::move(*win_res);

    auto sc_res = qiv::shell::D3D11SwapChain::create(win.hwnd(), 640u, 360u, false, true);
    REQUIRE(sc_res.has_value());
    auto sc = std::move(*sc_res);

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc.device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    qiv::app::PrivateAdbConfig adb_cfg{};
    adb_cfg.adb_exe = adb_path;
    adb_cfg.key_home_dir = tmp.path / "adb_home";
    auto adb_sup_res = qiv::app::PrivateAdbSupervisor::create(std::move(adb_cfg));
    INFO((adb_sup_res.has_value() ? std::string("OK") : adb_sup_res.error()));
    REQUIRE(adb_sup_res.has_value());
    auto adb_sup = std::move(*adb_sup_res);
    const auto pubkey_overlay =
        qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(adb_sup->pubkey_path());
    REQUIRE(pubkey_overlay.has_value());
    REQUIRE_FALSE(pubkey_overlay->empty());

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = *pubkey_overlay;
    vcfg.cmdline = plan.cmdline;
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 256u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks.push_back({plan.system_img, true});
    dcfg.blk_disks.push_back({plan.vendor_img, true});
    dcfg.blk_disks.push_back({plan.userdata_img, false});
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.net_cfg.guest_mac = cfg.mac_addr;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    qiv::app::AppTabBridge bridge;

    auto adb_shell = [&](std::wstring_view cmd, uint32_t timeout_ms = 12000u) {
        const std::array<std::wstring_view, 2> args{L"shell", cmd};
        return adb_sup->run_for_device(plan.adb_port, args, timeout_ms);
    };

    auto cleanup = [&]() {
        bridge.stop();
        if (adb_sup) {
            const std::array<std::wstring_view, 2> disc_args{L"disconnect", serial_id};
            (void)adb_sup->run_server_command(disc_args, 4000u);
        }
        if (vm) {
            vm->request_stop();
            vm->join();
        }
        if (devices) {
            devices->stop();
        }
        devices.reset();
        vm.reset();
        angle.reset();
        if (adb_sup) {
            adb_sup->shutdown();
            adb_sup.reset();
        }
    };
    struct ScopeGuard {
        decltype(cleanup)& fn;
        ~ScopeGuard() { fn(); }
    } guard{cleanup};

    devices->start();
    vm->start();

    bool boot_completed = false;
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    const std::string probe = "echo QIV6G_BC=$(getprop sys.boot_completed)\n";
    int boot_ticks = 0;
    while (std::chrono::steady_clock::now() < boot_dl) {
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(probe.data()), probe.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard lock(serial_mu);
            if (serial_log.find("QIV6G_BC=1") != std::string::npos) {
                boot_completed = true;
                break;
            }
        }
        // On `user` builds (`ro.debuggable=0`), `/dev/console` root shell is disabled; fall back to loopback ADB.
        ++boot_ticks;
        if (boot_ticks >= 8 && (boot_ticks % 4) == 0) {
            const std::array<std::wstring_view, 2> disc_args{L"disconnect", serial_id};
            const std::array<std::wstring_view, 2> conn_args{L"connect", serial_id};
            (void)adb_sup->run_server_command(disc_args, 3000u);
            (void)adb_sup->run_server_command(conn_args, 3000u);
            const auto bc = adb_shell(L"getprop sys.boot_completed", 3000u);
            if (bc.has_value() && bc->exit_code == 0 && trim_str(bc->stdout_text) == "1") {
                boot_completed = true;
                break;
            }
        }
    }
    REQUIRE(boot_completed);

    // Wait for isolated private ADB auth + start event-driven AppTabBridge sharing the same supervisor.
    bool adb_ok = false;
    for (int i = 0; i < 20; ++i) {
        const std::array<std::wstring_view, 2> disc_args{L"disconnect", serial_id};
        const std::array<std::wstring_view, 2> conn_args{L"connect", serial_id};
        (void)adb_sup->run_server_command(disc_args, 4000u);
        (void)adb_sup->run_server_command(conn_args, 4000u);
        const auto p = adb_shell(L"getenforce", 5000u);
        if (p.has_value() && p->exit_code == 0 && trim_str(p->stdout_text) == "Enforcing") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    REQUIRE(adb_ok);

    bridge.start(plan.adb_port, adb_path, adb_sup.get());

    // Wake screen, grant Camera runtime permission so Camera2 opens straight to viewfinder (not PermissionsActivity),
    // and launch Gallery2, Camera2, and Settings as 3 full Android app tabs.
    (void)adb_shell(L"wm dismiss-keyguard", 5000u);
    (void)adb_shell(L"pm grant com.android.camera2 android.permission.CAMERA", 5000u);
    (void)adb_shell(L"pm grant com.android.camera2 android.permission.RECORD_AUDIO", 5000u);
    (void)adb_shell(L"am start -W -n com.android.gallery3d/.app.GalleryActivity", 12000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    (void)adb_shell(L"am start -W -n com.android.camera2/com.android.camera.CameraLauncher", 12000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    (void)adb_shell(L"am start -W -n com.android.settings/.Settings", 12000u);

    auto wait_for_tabs = [&](auto predicate, std::chrono::milliseconds timeout) -> std::vector<qiv::app::AppTabEntry> {
        const auto dl = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < dl) {
            auto snap = bridge.snapshot_tabs();
            if (predicate(snap)) {
                return snap;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return bridge.snapshot_tabs();
    };

    auto find_pkg = [](const std::vector<qiv::app::AppTabEntry>& tabs, std::string_view pkg)
        -> std::optional<qiv::app::AppTabEntry> {
        for (const auto& t : tabs) {
            if (t.package_name == pkg) {
                return t;
            }
        }
        return std::nullopt;
    };

    const auto tabs = wait_for_tabs(
        [&](const auto& snap) {
            return find_pkg(snap, "com.android.gallery3d").has_value() &&
                   find_pkg(snap, "com.android.camera2").has_value() &&
                   find_pkg(snap, "com.android.settings").has_value();
        },
        std::chrono::seconds(15));

    const auto gal = find_pkg(tabs, "com.android.gallery3d");
    const auto cam = find_pkg(tabs, "com.android.camera2");
    const auto set = find_pkg(tabs, "com.android.settings");
    REQUIRE(gal.has_value());
    REQUIRE(cam.has_value());
    REQUIRE(set.has_value());
    REQUIRE(gal->title == "Gallery");
    REQUIRE(cam->title == "Camera");
    REQUIRE(set->title == "Settings");
    REQUIRE_FALSE(find_pkg(tabs, "com.android.launcher3").has_value());
    REQUIRE_FALSE(find_pkg(tabs, "com.android.systemui").has_value());

    // 1-click switch back to Gallery full-app tab and verify Android foreground task switches cleanly.
    bridge.request_activate_tab(gal->task_id, gal->package_name);
    bool gallery_resumed = false;
    for (int i = 0; i < 20; ++i) {
        const auto top = adb_shell(
            L"dumpsys activity activities | grep -m1 -E 'topResumedActivity=|mResumedActivity:'",
            5000u);
        if (top.has_value() && qiv::app::parse_top_resumed_package(top->stdout_text) == "com.android.gallery3d") {
            gallery_resumed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    REQUIRE(gallery_resumed);

    // 1-click close Camera tab and verify removal from tab strip.
    bridge.request_close_tab(cam->task_id, cam->package_name);
    const auto after_close = wait_for_tabs(
        [&](const auto& snap) { return !find_pkg(snap, "com.android.camera2").has_value(); },
        std::chrono::seconds(10));
    REQUIRE_FALSE(find_pkg(after_close, "com.android.camera2").has_value());

    // Return to Home, settle, and verify < 1.0% host idle CPU, 0 HLT exits, 0 CPU readbacks.
    (void)adb_shell(L"input keyevent KEYCODE_HOME", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(6));

    const uint64_t hlt_before = vm->aggregate_exit_stats().halt_exits;
    const double idle_cpu = sample_process_cpu_pct(GetCurrentProcess(), std::chrono::seconds(10));
    const uint64_t hlt_after = vm->aggregate_exit_stats().halt_exits;
    const uint64_t readbacks = angle->cpu_readback_count();
    INFO("tabs_idle_cpu_pct=" << idle_cpu << " hlt_delta=" << (hlt_after - hlt_before) << " readbacks=" << readbacks);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(hlt_after == hlt_before);
    REQUIRE(readbacks == 0u);
}

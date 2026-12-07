// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "app/instance_manager.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct ScopedHandle {
    HANDLE h = nullptr;
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedHandle() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
};

struct ProcOut {
    bool launched = false;
    DWORD exit_code = 1u;
    std::string output;
};

std::wstring locate_exe(const wchar_t* name) {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = SearchPathW(nullptr, name, nullptr, MAX_PATH, buf, nullptr);
    return (len > 0u && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring{};
}

ProcOut run_proc(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms = 25000u) {
    ProcOut res{};
    if (exe.empty()) {
        return res;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rr = nullptr, rw = nullptr;
    if (!CreatePipe(&rr, &rw, &sa, 0u)) {
        return res;
    }
    ScopedHandle rpipe(rr);
    ScopedHandle wpipe(rw);
    (void)SetHandleInformation(rpipe.h, HANDLE_FLAG_INHERIT, 0u);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wpipe.h;
    si.hStdError = wpipe.h;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmdline = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
    cmd_mut.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        exe.c_str(), cmd_mut.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
        nullptr, nullptr, &si, &pi);
    CloseHandle(wpipe.h);
    wpipe.h = nullptr;
    if (!ok) {
        return res;
    }
    res.launched = true;
    ScopedHandle ph(pi.hProcess);
    ScopedHandle th(pi.hThread);

    std::string out;
    std::thread reader([&]() {
        char buf[4096]{};
        DWORD n = 0u;
        while (ReadFile(rpipe.h, buf, sizeof(buf), &n, nullptr) && n > 0u) {
            out.append(buf, n);
        }
    });

    if (WaitForSingleObject(ph.h, timeout_ms) == WAIT_TIMEOUT) {
        TerminateProcess(ph.h, 124u);
        (void)WaitForSingleObject(ph.h, 2000u);
    }
    if (reader.joinable()) {
        reader.join();
    }
    (void)GetExitCodeProcess(ph.h, &res.exit_code);
    res.output = std::move(out);
    return res;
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

uint64_t ft_to_u64(const FILETIME& ft) noexcept {
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

double sample_cpu_pct(std::chrono::milliseconds dur) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double ncpus = static_cast<double>(std::max<DWORD>(1u, si.dwNumberOfProcessors));
    FILETIME c0{}, e0{}, k0{}, u0{}, c1{}, e1{}, k1{}, u1{};
    const auto t0 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0);
    std::this_thread::sleep_for(dur);
    const auto t1 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(GetCurrentProcess(), &c1, &e1, &k1, &u1);
    const double cpu_100ns = static_cast<double>(
        (ft_to_u64(k1) - ft_to_u64(k0)) + (ft_to_u64(u1) - ft_to_u64(u0)));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    return (wall_100ns > 0.0) ? ((cpu_100ns / (wall_100ns * ncpus)) * 100.0) : 0.0;
}

std::filesystem::path find_stage_dir() {
    wchar_t buf[1024]{};
    DWORD len = GetEnvironmentVariableW(L"QIV_AOSP_STAGE_DIR", buf, 1024);
    if (len > 0u && len < 1024u) {
        return std::filesystem::path(buf);
    }
    len = GetEnvironmentVariableW(L"QIV_DEPS_DIR", buf, 1024);
    if (len > 0u && len < 1024u) {
        return std::filesystem::path(buf) / "stage" / "aosp16";
    }
    return std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "stage" / "aosp16";
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(tick));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

TEST_CASE("Phase 6A Consumer Android Gate: branding, virt_wifi, virtual SIM, WebView 141, consumer apps, App Cloner, Quickstep & <1% idle CPU", "[phase6a][hw]") {
    wchar_t req_buf[16]{};
    const DWORD req_len = GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE6A_CONSUMER", req_buf, 16);
    const bool strict_gate = (req_len == 1u && req_buf[0] == L'1');

    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");

    if (!std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(stage_dir / "vendor.erofs.img") ||
        !std::filesystem::exists(stage_dir / "userdata.ext4.img") ||
        !std::filesystem::exists(stage_dir / "android-ramdisk.cpio.gz") ||
        !std::filesystem::exists(bzimage) ||
        adb_exe.empty()) {
        if (strict_gate) {
            FAIL("Strict Phase 6A gate requires staged AOSP 16 images, bzImage, and adb.exe.");
        }
        SKIP("Staged AOSP 16 images or adb.exe not available; set QIV_REQUIRE_PHASE6A_CONSUMER=1 to enforce.");
    }

    // 1. Multi-Instance isolation & exclusive lock check (Review Focus #2).
    TempDir tmp("qiv_phase6a_instances");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    const auto template_ud = stage_dir / "userdata.ext4.img";
    const auto template_mtime_before = std::filesystem::last_write_time(template_ud);

    auto inst_a_res = mgr.create_instance("QivConsumerA", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_a_res.has_value());
    auto inst_b_res = mgr.create_instance("QivConsumerB", template_ud, qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_b_res.has_value());

    const auto inst_a = *inst_a_res;
    const auto inst_b = *inst_b_res;
    REQUIRE(inst_a.id != inst_b.id);
    REQUIRE(inst_a.adb_port != inst_b.adb_port);
    REQUIRE(inst_a.wifi_ssid != inst_b.wifi_ssid);
    REQUIRE(inst_a.imei != inst_b.imei);
    REQUIRE(inst_a.mac_addr != inst_b.mac_addr);

    auto lock_a = mgr.acquire_lock(inst_a.id);
    REQUIRE(lock_a.has_value());
    REQUIRE_FALSE(mgr.acquire_lock(inst_a.id).has_value()); // Exclusive lock blocks dual launch!
    REQUIRE(mgr.is_instance_running(inst_a.id));

    // Use a dedicated ephemeral ADB port to avoid collisions with any developer adb session.
    qiv::app::InstanceConfig boot_cfg = inst_a;
    boot_cfg.adb_port = 15566u;
    boot_cfg.device_name = "QivConsumerA";
    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, boot_cfg, mgr.userdata_path(inst_a.id));
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6A Consumer Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.cmdline = plan.cmdline;
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {plan.userdata_img, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.net_cfg.guest_mac = boot_cfg.mac_addr;
    dcfg.asg_session_factory = vk->create_session_factory(angle.get());

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    vk->set_asg_device(devices->asg_device());

    devices->start();
    vm->start();

    struct VmTeardownGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::gfx::VulkanBackend* vk = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        bool active = true;
        ~VmTeardownGuard() {
            if (!active) { return; }
            if (vm != nullptr) { vm->request_stop(); vm->join(); }
            if (vk != nullptr) { vk->set_asg_device(nullptr); }
            if (devices != nullptr) { devices->stop(); }
        }
    } teardown_guard{vm.get(), vk.get(), devices.get(), true};

    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + shell_cmd, timeout_ms);
    };

    // Wait for sys.boot_completed=1 over serial console (before ro.adb.secure=1 key provisioning).
    bool boot_completed = false;
    const auto boot_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (std::chrono::steady_clock::now() < boot_deadline) {
        const char cmd[] = "echo QIV_P6A_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_P6A_BC=1") != std::string::npos) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);
    REQUIRE(presenter.presented_frame_count() > 0u);

    // Provision host adbkey.pub into /data/misc/adb/adb_keys on this fresh instance userdata.ext4.img
    // (required because ro.adb.secure=1 is strictly enforced!).
    {
        wchar_t up_buf[512]{};
        const DWORD ulen = GetEnvironmentVariableW(L"USERPROFILE", up_buf, 512);
        if (ulen > 0u && ulen < 512u) {
            const auto pub_path = std::filesystem::path(up_buf) / ".android" / "adbkey.pub";
            if (std::ifstream in(pub_path); in) {
                std::string pub_line;
                std::getline(in, pub_line);
                pub_line = trim_str(pub_line);
                if (const size_t sp = pub_line.find(' '); sp != std::string::npos) {
                    pub_line.resize(sp);
                }
                const bool safe_b64 = !pub_line.empty() &&
                    std::all_of(pub_line.begin(), pub_line.end(), [](char c) {
                        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                               (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
                    });
                if (safe_b64) {
                    auto send_chunked = [&](std::string_view s) {
                        for (size_t off = 0u; off < s.size(); off += 12u) {
                            const size_t n = std::min<size_t>(12u, s.size() - off);
                            vm->send_serial_input(std::span<const uint8_t>(
                                reinterpret_cast<const uint8_t*>(s.data() + off), n));
                            std::this_thread::sleep_for(std::chrono::milliseconds(3));
                        }
                    };
                    send_chunked("su 0 sh -c 'mkdir -p /data/misc/adb && : > /data/misc/adb/adb_keys'\n");
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    for (size_t off = 0u; off < pub_line.size(); off += 64u) {
                        const std::string piece = pub_line.substr(off, std::min<size_t>(64u, pub_line.size() - off));
                        send_chunked("su 0 sh -c \"printf '%s' '" + piece + "' >> /data/misc/adb/adb_keys\"\n");
                        std::this_thread::sleep_for(std::chrono::milliseconds(40));
                    }
                    send_chunked(
                        "su 0 sh -c \"printf '\\n' >> /data/misc/adb/adb_keys; "
                        "chown system:shell /data/misc/adb/adb_keys; "
                        "chmod 0640 /data/misc/adb/adb_keys; "
                        "restorecon /data/misc/adb/adb_keys 2>/dev/null; "
                        "sync; echo QIV_ADB_KEY_LEN=$(wc -c < /data/misc/adb/adb_keys)\"\n");
                    const auto kdl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                    while (std::chrono::steady_clock::now() < kdl) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(150));
                        std::lock_guard lock(serial_mu);
                        if (serial_log.find("QIV_ADB_KEY_LEN=") != std::string::npos) {
                            break;
                        }
                    }
                }
            }
        }
    }

    bool adb_ok = false;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = adb_shell(L"getprop ro.adb.secure", 5000u);
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb_ok);

    // 2. Verify clean QivPlayer branding (zero x86_64 in visible model).
    const auto model_out = trim_str(adb_shell(L"getprop ro.product.model").output);
    INFO("ro.product.model=" << model_out);
    REQUIRE(model_out == "QivPlayer");
    REQUIRE(model_out.find("x86_64") == std::string::npos);

    // Wait briefly for on property:sys.boot_completed=1 background setup (device_name + Wi-Fi connect).
    std::string dev_name_out;
    bool wifi_connected = false;
    std::string wifi_dump;
    std::string conn_dump;
    const auto wifi_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    while (std::chrono::steady_clock::now() < wifi_deadline) {
        dev_name_out = trim_str(adb_shell(L"settings get global device_name").output);
        wifi_dump = adb_shell(L"dumpsys wifi").output;
        conn_dump = adb_shell(L"dumpsys connectivity").output;
        if (conn_dump.find("WIFI") != std::string::npos &&
            conn_dump.find("CONNECTED") != std::string::npos &&
            wifi_dump.find(boot_cfg.wifi_ssid) != std::string::npos) {
            wifi_connected = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
    INFO("device_name=" << dev_name_out);
    INFO("expected_wifi_ssid=" << boot_cfg.wifi_ssid);
    if (dev_name_out != "QivConsumerA" || !wifi_connected) {
        std::fprintf(stderr, "=== PHASE6A DIAG ===\n");
        std::fprintf(stderr, "ro.boot.qiv_device_name=%s\n",
                     trim_str(adb_shell(L"getprop ro.boot.qiv_device_name").output).c_str());
        std::fprintf(stderr, "ro.boot.qiv_net_mode=%s\n",
                     trim_str(adb_shell(L"getprop ro.boot.qiv_net_mode").output).c_str());
        std::fprintf(stderr, "ip_addr:\n%s\n", adb_shell(L"ip addr").output.c_str());
        std::fprintf(stderr, "ps_net_radio:\n%s\n",
                     adb_shell(L"ps -A | grep -E 'wifi|wpa|radio|phone'").output.c_str());
        std::fprintf(stderr, "gsm_props:\n%s\n",
                     adb_shell(L"getprop | grep -E 'gsm\\.|qiv_|wifi'").output.c_str());
        std::fprintf(stderr, "wifi_status:\n%s\n",
                     adb_shell(L"cmd wifi status").output.c_str());
        std::fprintf(stderr, "logcat_wifi_radio:\n%s\n",
                     adb_shell(L"logcat -d | grep -iE 'wifi|supplicant|qiv-radio|qiv_setup|minradio' | tail -n 50").output.c_str());
        std::fflush(stderr);
    }
    REQUIRE(dev_name_out == "QivConsumerA");

    // 3. Verify Virtual Wi-Fi (wlan0 + custom router SSID + live gateway + SSRF block).
    const auto kssid = trim_str(adb_shell(L"cat /sys/module/virt_wifi/parameters/ssid").output);
    INFO("kernel virt_wifi.ssid=" << kssid);
    REQUIRE(kssid == boot_cfg.wifi_ssid);
    const auto wlan0_addr = adb_shell(L"ip addr show wlan0").output;
    INFO("wlan0=" << wlan0_addr);
    REQUIRE(wlan0_addr.find("10.0.2.15/24") != std::string::npos);
    REQUIRE(wifi_connected);

    const auto gw_ping = adb_shell(L"ping -c 2 -W 2 10.0.2.2");
    INFO("ping 10.0.2.2=" << gw_ping.output);
    REQUIRE(gw_ping.exit_code == 0u);

    // SSRF host link-local block MUST drop packet cleanly over wlan0 -> buried_eth0 -> QivNetDevice.
    (void)adb_shell(L"ping -c 1 -W 1 169.254.169.254");
    REQUIRE(devices->net_device()->dropped_ssrf_packets() >= 1u);

    // 4. Verify Virtual SIM & Carrier (T-Mobile / 310260 / SIM_STATE_READY).
    bool sim_ready = false;
    std::string sim_state;
    std::string sim_num;
    std::string sim_alpha;
    std::string op_alpha;
    const auto sim_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < sim_deadline) {
        sim_state = trim_str(adb_shell(L"getprop gsm.sim.state").output);
        sim_num = trim_str(adb_shell(L"getprop gsm.sim.operator.numeric").output);
        sim_alpha = trim_str(adb_shell(L"getprop gsm.sim.operator.alpha").output);
        op_alpha = trim_str(adb_shell(L"getprop gsm.operator.alpha").output);
        if ((sim_state.find("READY") != std::string::npos ||
             sim_state.find("LOADED") != std::string::npos) &&
            sim_num.find("310260") != std::string::npos &&
            (sim_alpha.find("T-Mobile") != std::string::npos ||
             op_alpha.find("T-Mobile") != std::string::npos)) {
            sim_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
    INFO("gsm.sim.state=" << sim_state << " numeric=" << sim_num
         << " sim_alpha=" << sim_alpha << " op_alpha=" << op_alpha);
    REQUIRE(sim_ready);

    // 5. Verify Chromium 141 WebView, Browser2, Gallery2, Contacts, QivAppCloner & ZERO Google APKs on clean image.
    const auto wv_dump = adb_shell(L"dumpsys webviewupdate").output;
    INFO("webviewupdate=" << wv_dump);
    REQUIRE(wv_dump.find("com.android.webview") != std::string::npos);

    const auto pkgs = adb_shell(L"pm list packages").output;
    REQUIRE(pkgs.find("com.android.webview") != std::string::npos);
    REQUIRE(pkgs.find("org.chromium.webview_shell") != std::string::npos);
    REQUIRE(pkgs.find("com.android.gallery3d") != std::string::npos);
    REQUIRE(pkgs.find("com.android.contacts") != std::string::npos);
    REQUIRE(pkgs.find("com.qivplayer.appcloner") != std::string::npos);
    // Clean AOSP base image MUST contain zero proprietary Google binaries!
    REQUIRE(pkgs.find("com.android.vending") == std::string::npos);
    REQUIRE(pkgs.find("com.google.android.gms") == std::string::npos);

    // 6. Verify Android 16 Native App Cloner (USER_TYPE_PROFILE_CLONE) clones QivTestApk cleanly.
    const auto cloner_launch = adb_shell(
        L"am start -W -n com.qivplayer.appcloner/.MainActivity --es clone_package com.qivplayer.testapk");
    INFO("QivAppCloner launch=" << cloner_launch.output);
    REQUIRE(cloner_launch.exit_code == 0u);

    bool clone_verified = false;
    const auto clone_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < clone_deadline) {
        const auto users_out = adb_shell(L"pm list users").output;
        if (users_out.find("QivClone") != std::string::npos) {
            // Extract clone user id (format: "UserInfo{10:QivClone:...}")
            const auto pos = users_out.find("UserInfo{");
            size_t search_from = pos;
            while (search_from != std::string::npos) {
                const auto brace = users_out.find('{', search_from);
                const auto colon = users_out.find(':', brace);
                const auto line_end = users_out.find('\n', brace);
                if (brace != std::string::npos && colon != std::string::npos &&
                    users_out.substr(brace, (line_end == std::string::npos ? users_out.size() : line_end) - brace)
                        .find("QivClone") != std::string::npos) {
                    const std::string uid_str = users_out.substr(brace + 1u, colon - brace - 1u);
                    const auto clone_pkgs = adb_shell(
                        L"pm list packages --user " + std::wstring(uid_str.begin(), uid_str.end())).output;
                    if (clone_pkgs.find("com.qivplayer.testapk") != std::string::npos) {
                        clone_verified = true;
                        break;
                    }
                }
                search_from = users_out.find("UserInfo{", colon == std::string::npos ? std::string::npos : colon);
            }
            if (clone_verified) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
    if (!clone_verified) {
        std::fprintf(stderr, "=== CLONE DIAG ===\nusers:\n%s\nlogcat:\n%s\n",
                     adb_shell(L"pm list users").output.c_str(),
                     adb_shell(L"logcat -d -s QivAppCloner UserManagerService PackageManager | tail -n 40").output.c_str());
        std::fflush(stderr);
    }
    REQUIRE(clone_verified);

    // 7. Launch Browser2 -> Home -> Recents -> verify zero Quickstep / BadParcelableException crash!
    (void)adb_shell(L"logcat -c");
    const auto browser_launch = adb_shell(
        L"am start -W -a android.intent.action.VIEW -d https://example.com org.chromium.webview_shell");
    INFO("Browser2 launch=" << browser_launch.output);
    REQUIRE(browser_launch.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    (void)adb_shell(L"input keyevent 3");   // KEYCODE_HOME
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    (void)adb_shell(L"input keyevent 187"); // KEYCODE_APP_SWITCH (Recents)
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    (void)adb_shell(L"input keyevent 3");   // Return Home for idle settle
    const auto crash_log = adb_shell(L"logcat -d -b crash").output;
    INFO("crash_log=" << crash_log);
    REQUIRE(crash_log.find("com.android.launcher3") == std::string::npos);
    REQUIRE(crash_log.find("BadParcelableException") == std::string::npos);

    // 8. Verify 0 presentation CPU readbacks, settled idle CPU < 1.0%, 0 HLT exits, stop < 1000 ms,
    // and immutable template userdata.ext4.img!
    const uint64_t readbacks = angle->cpu_readback_count() + vk->cpu_readback_count();
    REQUIRE(readbacks == 0u);

    // Allow post-boot / Browser2 / clone profile background dex/gc tasks to settle before idle check.
    double best_idle_cpu = 100.0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        const double pct = sample_cpu_pct(std::chrono::milliseconds(2000));
        best_idle_cpu = std::min(best_idle_cpu, pct);
        if (best_idle_cpu < 1.0) {
            break;
        }
    }
    std::printf("[Phase 6A Gate] model=%s wifi_ssid=%s sim=%s/%s idle_cpu=%.3f%% readbacks=%llu\n",
                model_out.c_str(), kssid.c_str(), sim_alpha.c_str(), sim_num.c_str(),
                best_idle_cpu, static_cast<unsigned long long>(readbacks));
    REQUIRE(best_idle_cpu < 1.0);

    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_t0).count();
    vk->set_asg_device(nullptr);
    devices->stop();
    teardown_guard.active = false;

    const auto exit_stats = vm->aggregate_exit_stats();
    REQUIRE(exit_stats.halt_exits == 0u);
    REQUIRE(stop_ms < 1000.0);

    lock_a->release();
    REQUIRE(std::filesystem::last_write_time(template_ud) == template_mtime_before);
}

TEST_CASE("Phase 6A Local Optional Play Store Overlay Gate: qiv_blk3 read-only overlayfs mounts com.android.vending and com.google.android.gms cleanly", "[phase6a][gms][hw]") {
    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path gms_overlay = stage_dir / "gms_overlay.ext4.img";
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");

    if (!std::filesystem::exists(gms_overlay) ||
        !std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(bzimage) ||
        adb_exe.empty()) {
        SKIP("Optional local gms_overlay.ext4.img not present (run 1-click Play Store installer locally to enable).");
    }

    TempDir tmp("qiv_phase6a_gms");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance("QivPlayStoreTest", stage_dir / "userdata.ext4.img",
                                        qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.adb_port = 15568u;
    cfg.gms_enabled = true;

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id), gms_overlay);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;
    REQUIRE(plan.gms_overlay_img == gms_overlay);
    REQUIRE(plan.cmdline.find("androidboot.qiv_gms_overlay=1") != std::string::npos);

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6A GMS Overlay Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);
    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.cmdline = plan.cmdline;
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {plan.userdata_img, false},
        {plan.gms_overlay_img, true}, // /dev/block/qiv_blk3 (read-only GMS overlay)
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.net_cfg.guest_mac = cfg.mac_addr;
    dcfg.asg_session_factory = vk->create_session_factory(angle.get());

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    vk->set_asg_device(devices->asg_device());
    devices->start();
    vm->start();

    struct VmTeardownGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::gfx::VulkanBackend* vk = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        ~VmTeardownGuard() {
            if (vm != nullptr) { vm->request_stop(); vm->join(); }
            if (vk != nullptr) { vk->set_asg_device(nullptr); }
            if (devices != nullptr) { devices->stop(); }
        }
    } guard{vm.get(), vk.get(), devices.get()};

    bool boot_completed = false;
    const auto boot_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (std::chrono::steady_clock::now() < boot_deadline) {
        const char cmd[] = "echo QIV_GMS_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_GMS_BC=1") != std::string::npos) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);

    // Provision host adbkey.pub on fresh userdata.ext4.img.
    {
        wchar_t up_buf[512]{};
        const DWORD ulen = GetEnvironmentVariableW(L"USERPROFILE", up_buf, 512);
        if (ulen > 0u && ulen < 512u) {
            const auto pub_path = std::filesystem::path(up_buf) / ".android" / "adbkey.pub";
            if (std::ifstream in(pub_path); in) {
                std::string pub_line;
                std::getline(in, pub_line);
                pub_line = trim_str(pub_line);
                if (const size_t sp = pub_line.find(' '); sp != std::string::npos) {
                    pub_line.resize(sp);
                }
                auto send_chunked = [&](std::string_view s) {
                    for (size_t off = 0u; off < s.size(); off += 12u) {
                        const size_t n = std::min<size_t>(12u, s.size() - off);
                        vm->send_serial_input(std::span<const uint8_t>(
                            reinterpret_cast<const uint8_t*>(s.data() + off), n));
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                    }
                };
                send_chunked("su 0 sh -c 'mkdir -p /data/misc/adb && : > /data/misc/adb/adb_keys'\n");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                for (size_t off = 0u; off < pub_line.size(); off += 64u) {
                    const std::string piece = pub_line.substr(off, std::min<size_t>(64u, pub_line.size() - off));
                    send_chunked("su 0 sh -c \"printf '%s' '" + piece + "' >> /data/misc/adb/adb_keys\"\n");
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                }
                send_chunked(
                    "su 0 sh -c \"printf '\\n' >> /data/misc/adb/adb_keys; "
                    "chown system:shell /data/misc/adb/adb_keys; chmod 0640 /data/misc/adb/adb_keys; "
                    "restorecon /data/misc/adb/adb_keys 2>/dev/null; sync; echo QIV_GMS_ADB_OK\"\n");
                const auto kdl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                while (std::chrono::steady_clock::now() < kdl) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(150));
                    std::lock_guard lock(serial_mu);
                    if (serial_log.find("QIV_GMS_ADB_OK") != std::string::npos) {
                        break;
                    }
                }
            }
        }
    }

    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + shell_cmd, timeout_ms);
    };

    bool adb_ok = false;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = adb_shell(L"getprop ro.adb.secure", 5000u);
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb_ok);

    const auto mounts = adb_shell(L"grep -E 'qiv_gms|overlay' /proc/mounts").output;
    INFO("gms_mounts=" << mounts);
    REQUIRE(mounts.find("/mnt/qiv_gms") != std::string::npos);
    REQUIRE(mounts.find("/system/product") != std::string::npos);

    const auto pkgs = adb_shell(L"pm list packages").output;
    const auto paths = adb_shell(L"pm path com.android.vending; pm path com.google.android.gms; pm path com.google.android.gsf").output;
    INFO("gms_paths=" << paths);
    REQUIRE(pkgs.find("com.android.vending") != std::string::npos);
    REQUIRE(pkgs.find("com.google.android.gms") != std::string::npos);
    REQUIRE(pkgs.find("com.google.android.gsf") != std::string::npos);
    // Clean AOSP product apps MUST still remain visible through the merged overlayfs!
    REQUIRE(pkgs.find("com.android.webview") != std::string::npos);
    REQUIRE(pkgs.find("org.chromium.webview_shell") != std::string::npos);

    // Launch Google Play Store and verify zero crash loop!
    (void)adb_shell(L"logcat -c");
    const auto launch = adb_shell(L"monkey -p com.android.vending -c android.intent.category.LAUNCHER 1");
    INFO("play_store_launch=" << launch.output);
    REQUIRE(launch.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(4000));
    const auto ps_vending = adb_shell(L"pidof com.android.vending").output;
    const auto crash_log = adb_shell(L"logcat -d -b crash").output;
    INFO("pidof com.android.vending=" << trim_str(ps_vending));
    INFO("gms_crash_log=" << crash_log);
    REQUIRE_FALSE(trim_str(ps_vending).empty());
    REQUIRE(crash_log.find("com.android.vending") == std::string::npos);

    std::printf("[Phase 6A GMS Gate] overlayfs=/system/product vending_pid=%s paths=[%s]\n",
                trim_str(ps_vending).c_str(), trim_str(paths).c_str());
}

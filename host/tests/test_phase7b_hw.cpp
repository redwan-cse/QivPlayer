// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "app/apk_bundle.hpp"
#include "app/device_presets.hpp"
#include "app/display_runtime.hpp"
#include "app/image_manifest.hpp"
#include "app/instance_manager.hpp"
#include "app/private_adb_supervisor.hpp"
#include "devices/device_set.hpp"
#include "devices/media_camera_capture.hpp"
#include "devices/qiv_asg.hpp"
#include "devices/qiv_video.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/video_codec_backend.hpp"
#include "gpu_worker/gpu_worker_supervisor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/adb_key_cpio.hpp"
#include "vmm/vm.hpp"
#include "camera_media_test_helpers.hpp"
#include "phase7b_gate_parsers.hpp"

#include <qiv/gfx/vk_wire_codec.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <TlHelp32.h>
#include <qiv/abi/qiv_adb_abi.h>
#include <qiv/abi/qiv_asg_abi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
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

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(tick));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct ProcOut {
    bool launched = false;
    DWORD exit_code = 1u;
    std::string output;
};

std::wstring locate_exe(const wchar_t* name) {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = SearchPathW(nullptr, name, nullptr, MAX_PATH, buf, nullptr);
    if (len > 0u && len < MAX_PATH) {
        return std::wstring(buf, len);
    }
    const std::filesystem::path fallback =
        std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "platform-tools" / name;
    if (std::filesystem::exists(fallback)) {
        return fallback.wstring();
    }
    return {};
}

ProcOut run_proc(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms = 25000u) {
    ProcOut res{};
    if (exe.empty()) {
        return res;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rr = nullptr;
    HANDLE rw = nullptr;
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

    const std::wstring cmdline = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
    cmd_mut.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        exe.c_str(), cmd_mut.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
        nullptr, nullptr, &si, &pi);
    CloseHandle(wpipe.h);
    wpipe.h = nullptr;
    if (ok == FALSE) {
        return res;
    }
    res.launched = true;
    ScopedHandle ph(pi.hProcess);
    ScopedHandle th(pi.hThread);

    std::string out;
    auto drain_pipe = [&]() {
        DWORD avail = 0u;
        while (PeekNamedPipe(rpipe.h, nullptr, 0u, nullptr, &avail, nullptr) != FALSE && avail > 0u) {
            char buf[4096]{};
            DWORD got = 0u;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf)));
            if (ReadFile(rpipe.h, buf, want, &got, nullptr) == FALSE || got == 0u) {
                break;
            }
            out.append(buf, got);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        drain_pipe();
        const DWORD wait_rc = WaitForSingleObject(ph.h, 10u);
        if (wait_rc == WAIT_OBJECT_0) {
            drain_pipe();
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(ph.h, 124u);
            (void)WaitForSingleObject(ph.h, 2000u);
            drain_pipe();
            break;
        }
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

size_t count_nonempty_lines(std::string_view s) noexcept {
    size_t count = 0u;
    size_t pos = 0u;
    while (pos < s.size()) {
        const size_t nl = s.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? s.size() : nl;
        std::string_view line = s.substr(pos, end - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1u);
        }
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1u);
        }
        if (!line.empty()) {
            ++count;
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1u;
    }
    return count;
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
    FILETIME c0{};
    FILETIME e0{};
    FILETIME k0{};
    FILETIME u0{};
    FILETIME c1{};
    FILETIME e1{};
    FILETIME k1{};
    FILETIME u1{};
    const auto t0 = std::chrono::steady_clock::now();
    if (GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0) == FALSE) {
        return 100.0;
    }
    std::this_thread::sleep_for(dur);
    const auto t1 = std::chrono::steady_clock::now();
    if (GetProcessTimes(GetCurrentProcess(), &c1, &e1, &k1, &u1) == FALSE) {
        return 100.0;
    }
    const double cpu_100ns = static_cast<double>(
        (ft_to_u64(k1) - ft_to_u64(k0)) + (ft_to_u64(u1) - ft_to_u64(u0)));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    return (wall_100ns > 0.0) ? ((cpu_100ns / (wall_100ns * ncpus)) * 100.0) : 100.0;
}

double measure_settled_idle_cpu_pct() {
    double best = 100.0;
    for (int i = 0; i < 10; ++i) {
        const double pct = sample_cpu_pct(std::chrono::milliseconds(2000));
        best = std::min(best, pct);
        if (best < 1.0) {
            break;
        }
    }
    return best;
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

std::filesystem::path find_bzimage_path(const std::filesystem::path& stage_dir) {
    wchar_t buf[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"QIV_BZIMAGE_PATH", buf, 1024);
    if (len > 0u && len < 1024u) {
        return std::filesystem::path(buf);
    }
    const auto staged = stage_dir / "bzImage";
    std::error_code ec;
    if (std::filesystem::is_regular_file(staged, ec) && !ec) {
        return staged;
    }
    return std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
}

bool is_strict_7b_gate() noexcept {
    wchar_t buf[16]{};
    return GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE7B_HW", buf, 16) > 0u;
}

struct WsaTestScope {
    bool ok = false;
    WsaTestScope() {
        WSADATA wsa{};
        ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    ~WsaTestScope() {
        if (ok) {
            WSACleanup();
        }
    }
};

uint16_t pick_free_private_adb_port(uint16_t preferred_start) {
    WsaTestScope wsa;
    if (!wsa.ok) {
        return 0u;
    }
    for (uint32_t offset = 0u; offset < 64u; ++offset) {
        const uint16_t port = static_cast<uint16_t>(preferred_start + offset);
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) {
            continue;
        }
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons(port);
        const bool ok = (bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
        closesocket(s);
        if (ok) {
            return port;
        }
    }
    return 0u;
}

struct PrivateAdbServerGuard {
    std::wstring adb_exe;
    uint16_t server_port = 0u;
    std::wstring serial;
    ~PrivateAdbServerGuard() {
        if (!adb_exe.empty() && server_port != 0u) {
            const std::wstring prefix = L"-P " + std::to_wstring(server_port) + L" ";
            if (!serial.empty()) {
                (void)run_proc(adb_exe, prefix + L"disconnect " + serial, 4000u);
            }
            (void)run_proc(adb_exe, prefix + L"kill-server", 5000u);
        }
    }
};

// Ensures VM vCPUs always stop and join BEFORE devices are torn down (FOLLOW-UPS.md #18).
struct VmTeardownGuard {
    qiv::vmm::Vm* vm = nullptr;
    qiv::devices::DeviceSet* devices = nullptr;
    bool active = true;
    ~VmTeardownGuard() {
        if (!active) {
            return;
        }
        if (vm != nullptr) {
            vm->request_stop();
            vm->join();
        }
        if (devices != nullptr) {
            devices->stop();
        }
    }
};

bool connect_private_adb_shell(
    const std::wstring& adb_exe,
    uint16_t server_port,
    const std::wstring& serial_id,
    std::string& out_diag,
    const QivAdbControlPage* ctrl = nullptr) {
    const std::wstring pfx = L"-P " + std::to_wstring(server_port) + L" ";
    (void)run_proc(adb_exe, pfx + L"start-server", 15000u);
    for (int attempt = 0; attempt < 12; ++attempt) {
        const auto d = run_proc(adb_exe, pfx + L"disconnect " + serial_id, 4000u);
        const auto c = run_proc(adb_exe, pfx + L"connect " + serial_id, 6000u);
        const auto echo = run_proc(adb_exe, pfx + L"-s " + serial_id + L" shell echo QIV_7B_OK", 5000u);
        out_diag = "att=" + std::to_string(attempt) +
                   " disc_rc=" + std::to_string(d.exit_code) +
                   " conn_rc=" + std::to_string(c.exit_code) + " conn=[" + trim_str(c.output) + "]" +
                   " echo_rc=" + std::to_string(echo.exit_code) + " echo=[" + trim_str(echo.output) + "]";
        if (ctrl != nullptr) {
            out_diag += " hc=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->host_connected).load()) +
                        " gr=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->guest_ready).load());
        }
        if (echo.exit_code == 0u && echo.output.find("QIV_7B_OK") != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

bool wait_for_boot_completed_serial_or_adb(
    qiv::vmm::Vm& vm,
    std::mutex& serial_mu,
    std::string& serial_log,
    std::string_view marker,
    const std::wstring& adb_exe,
    const std::wstring& serial_id,
    std::chrono::seconds timeout,
    uint16_t adb_server_port) {
    const std::string probe = "echo " + std::string(marker) + "=$(getprop sys.boot_completed)\n";
    const std::string needle = std::string(marker) + "=1";
    const std::wstring adb_pfx = L"-P " + std::to_wstring(adb_server_port) + L" ";
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int tick = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        vm.send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(probe.data()), probe.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard lock(serial_mu);
            if (serial_log.find(needle) != std::string::npos) {
                return true;
            }
        }
        if ((tick % 6) == 5 && !adb_exe.empty()) {
            (void)run_proc(adb_exe, adb_pfx + L"connect " + serial_id, 4000u);
            const auto prop = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" shell getprop sys.boot_completed", 4000u);
            if (prop.exit_code == 0u && trim_str(prop.output) == "1") {
                return true;
            }
        }
        ++tick;
    }
    return false;
}

} // namespace

TEST_CASE(
    "Phase 7B.0: Guest IPv6 probe receives immediate ICMPv6 Destination Unreachable with zero host sockets",
    "[phase7b][hw][ipv6]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    constexpr uint16_t kAdbPort = 15721u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25421u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.0 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Isolated disposable userdata in %TEMP%; never mutate live stage or user instances.
    TempDir tmp("qiv_phase7b_ipv6_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7B.0 IPv6 Hardware Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
    vcfg.cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 512u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {temp_userdata, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = kAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    devices->start();
    vm->start();

    PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
    VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};

    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_7B0_BC", adb_exe, serial_id,
        std::chrono::seconds(120), kPrivateAdbServerPort);
    REQUIRE(boot_completed);

    std::string adb_diag;
    const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
    const bool adb_ok = connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl);
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ok);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };

    // Wait for wlan0 IPv4 10.0.2.15 + default route 10.0.2.2.
    bool net_ready = false;
    for (int i = 0; i < 40; ++i) {
        const auto addr_out = adb_shell(L"ip addr show wlan0", 5000u).output;
        if (addr_out.find("10.0.2.15") != std::string::npos) {
            const auto route_out = adb_shell(L"ip route get 1.1.1.1", 5000u).output;
            if (route_out.find("10.0.2.2") != std::string::npos) {
                net_ready = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    REQUIRE(net_ready);
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");

    const std::string build_type = trim_str(adb_shell(L"getprop ro.build.type", 5000u).output);
    if (build_type == "user") {
        SKIP("not run: needs root on user image");
    }

    // Elevate to adb root to configure a temporary IPv6 test route + static gateway neighbor entry.
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

    // Configure temporary ULA source address, static gateway L2 neighbor (since host suppresses NDP per RFC 4443),
    // temporary default IPv6 route in table main, and a high-priority (prio 50) policy rule above netd's tables
    // for the single test destination 2001:4860:4860::8888/128.
    const auto setup_v6 = adb_shell(
        L"\"sysctl -w net.ipv6.conf.wlan0.disable_ipv6=0 >/dev/null 2>&1 || true; "
        L"ip -6 addr replace fd00:10:2::15/64 dev wlan0 nodad && "
        L"ip -6 neigh replace fe80::5054:ff:fe12:3402 lladdr 52:54:00:12:34:02 nud permanent dev wlan0 && "
        L"ip -6 route replace default via fe80::5054:ff:fe12:3402 dev wlan0 && "
        L"ip -6 rule add prio 50 to 2001:4860:4860::8888/128 lookup main && "
        L"echo QIV_V6_SETUP_OK\"",
        10000u);
    INFO("setup_v6=" << setup_v6.output);
    REQUIRE(setup_v6.output.find("QIV_V6_SETUP_OK") != std::string::npos);

    const uint64_t rejected_before = devices->net_device()->rejected_ipv6_packets();
    const auto ping_t0 = std::chrono::steady_clock::now();
    const auto ping_res = adb_shell(
        L"\"if command -v ping6 >/dev/null 2>&1; then P6=ping6; else P6='ping -6'; fi; "
        L"$P6 -c 1 -W 3 2001:4860:4860::8888 2>&1; echo PING6_RC=$?\"",
        10000u);
    const double ping_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - ping_t0)
                               .count();
    const uint64_t rejected_after = devices->net_device()->rejected_ipv6_packets();

    // Remove temporary IPv6 test rule/route/neighbor/address cleanly regardless of ping outcome.
    (void)adb_shell(
        L"\"ip -6 rule del prio 50 to 2001:4860:4860::8888/128 2>/dev/null || true; "
        L"ip -6 route del default via fe80::5054:ff:fe12:3402 dev wlan0 2>/dev/null || true; "
        L"ip -6 neigh del fe80::5054:ff:fe12:3402 dev wlan0 2>/dev/null || true; "
        L"ip -6 addr del fd00:10:2::15/64 dev wlan0 2>/dev/null || true\"",
        10000u);

    INFO("ping_ms=" << ping_ms
         << " rejected_before=" << rejected_before
         << " rejected_after=" << rejected_after
         << " ping_out=" << ping_res.output);
    REQUIRE(ping_ms < 1500.0);
    REQUIRE(rejected_after >= rejected_before + 1u);
    REQUIRE(ping_res.output.find("PING6_RC=0") == std::string::npos);
    const bool has_unreach =
        (ping_res.output.find("unreachable") != std::string::npos) ||
        (ping_res.output.find("Unreachable") != std::string::npos) ||
        (ping_res.output.find("No route") != std::string::npos);
    REQUIRE(has_unreach);

    // IPv4 gateway reachability remains completely intact.
    const auto v4_ping = adb_shell(L"\"ping -c 1 -W 2 10.0.2.2 2>&1; echo PING4_RC=$?\"", 10000u);
    INFO("v4_ping=" << v4_ping.output);
    REQUIRE(v4_ping.output.find("PING4_RC=0") != std::string::npos);

    // Core invariants: SELinux Enforcing, 0 QivPlayer AVCs, idle CPU < 1.0%, 0 HLT, 0 readbacks.
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    const std::string avcs = trim_str(adb_shell(
        L"\"dmesg | grep 'avc: denied' | "
        L"grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true\"",
        10000u).output);
    INFO("ipv6_hw_avcs=" << avcs);
    REQUIRE(count_nonempty_lines(avcs) == 0u);

    (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
    const double idle_cpu_pct = measure_settled_idle_cpu_pct();
    INFO("ipv6_hw_idle_cpu_pct=" << idle_cpu_pct);
    REQUIRE(idle_cpu_pct < 1.0);
    REQUIRE_FALSE(devices->net_device()->is_failed());
    REQUIRE_FALSE(devices->adb_bridge()->is_failed());
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);

    std::printf(
        "[Phase 7B.0 IPv6 Gate] ping6_ms=%.1f rejected_delta=%llu v4_ping=ok "
        "idle_cpu=%.3f%% avcs=0 readbacks=0 hlt=0 stop_ms=%.1f\n",
        ping_ms,
        static_cast<unsigned long long>(rejected_after - rejected_before),
        idle_cpu_pct,
        stop_ms);
}

TEST_CASE(
    "Phase 7B.1: Digitalis ARM64 loads 4KB and 16KB .so libs with private qiv_pcache and valid WebView",
    "[phase7b][hw][pagesize]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto pagesize_apk = stage_dir / "qiv_pagesize_arm64.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs debug QivPageSizeArm64Apk on userdebug image");
    }

    constexpr uint16_t kAdbPort = 15723u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25423u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty() || !std::filesystem::exists(pagesize_apk)) {
        if (!strict_gate) {
            SKIP("Staged Phase 7B.1 AOSP 16 image, qiv_pagesize_arm64.apk, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.1 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    TempDir tmp("qiv_phase7b_pagesize_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7B.1 Page-Size Hardware Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
    vcfg.cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 512u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {temp_userdata, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = kAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
    VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
    devices->start();
    vm->start();

    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_7B1_BC", adb_exe, serial_id,
        std::chrono::seconds(120), kPrivateAdbServerPort);
    REQUIRE(boot_completed);

    std::string adb_diag;
    const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
    const bool adb_ok = connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl);
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ok);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    if (trim_str(adb_shell(L"getprop ro.build.type", 5000u).output) == "user") {
        SKIP("not run: needs debug QivPageSizeArm64Apk on userdebug image");
    }

    // 1. Verify 4 KB guest kernel page size and Digitalis ARM64 native bridge registration.
    const std::string page_sz = trim_str(adb_shell(L"getconf PAGE_SIZE", 5000u).output);
    INFO("guest_page_size=" << page_sz);
    REQUIRE(page_sz == "4096");
    REQUIRE(trim_str(adb_shell(L"getprop ro.dalvik.vm.native.bridge", 5000u).output) == "libberberis_arm64.so");
    REQUIRE(adb_shell(L"getprop ro.product.cpu.abilist", 5000u).output.find("arm64-v8a") != std::string::npos);

    // Verify QivPageSizeArm64Apk is NOT preinstalled as a .so-less /system/app stub (Final Review Important #4).
    const auto pre_pkg = adb_shell(L"pm path com.qivplayer.pagesize.arm64", 5000u);
    INFO("pre_install_pm_path=" << pre_pkg.output);
    REQUIRE(pre_pkg.output.find("/system/app/QivPageSizeArm64Apk") == std::string::npos);

    // 2. Install strictly arm64-v8a-only QivPageSizeArm64Apk and confirm primaryCpuAbi=arm64-v8a.
    const auto inst = run_proc(
        adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + pagesize_apk.wstring() + L"\"", 30000u);
    INFO("install_pagesize_apk=" << inst.output);
    REQUIRE(inst.exit_code == 0u);
    REQUIRE(inst.output.find("Success") != std::string::npos);

    const auto pkg_dump = adb_shell(L"dumpsys package com.qivplayer.pagesize.arm64", 10000u);
    INFO("pkg_dump_abi=" << pkg_dump.output.substr(0u, std::min<size_t>(pkg_dump.output.size(), 800u)));
    REQUIRE(pkg_dump.output.find("primaryCpuAbi=arm64-v8a") != std::string::npos);

    (void)adb_shell(L"run-as com.qivplayer.pagesize.arm64 sh -c 'rm -rf berberis_pcache'", 5000u);

    auto extract_marker_line = [](std::string_view log_text) -> std::string {
        const size_t pos = log_text.find("QIV_PAGESIZE_OK ");
        if (pos == std::string_view::npos) {
            return {};
        }
        const size_t nl = log_text.find('\n', pos);
        return trim_str(std::string(
            log_text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos)));
    };

    // 3. Cold launch: 4 KB + 16 KB .so load, NEON/FP execution, 0 hot-path logd spam, 0700 pcache files.
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
    const auto cold_start = adb_shell(
        L"am start -W -n com.qivplayer.pagesize.arm64/.PageSizeActivity", 20000u);
    INFO("cold_start=" << cold_start.output);
    REQUIRE(cold_start.exit_code == 0u);

    std::string cold_log;
    std::string cold_marker;
    for (int i = 0; i < 30; ++i) {
        cold_log = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivPageSizeArm64:V berberis:V DEBUG:E libc:F",
            5000u).output;
        cold_marker = extract_marker_line(cold_log);
        if (!cold_marker.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("cold_log=" << cold_log);
    REQUIRE_FALSE(cold_marker.empty());
    REQUIRE(cold_marker.find("page_size=4096 palign_4k=4096 palign_16k=16384") != std::string::npos);
    REQUIRE(cold_log.find("QIV_PAGESIZE_FAIL") == std::string::npos);
    REQUIRE(cold_log.find("berberis: trans#") == std::string::npos);
    REQUIRE(cold_log.find("berberis: interp #") == std::string::npos);
    REQUIRE(cold_log.find("berberis: dispatch#") == std::string::npos);

    // Wait briefly for Gear-2 early-milestone flush and verify 0700 app-private berberis_pcache files.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto pcache_check = adb_shell(
        L"run-as com.qivplayer.pagesize.arm64 sh -c "
        L"'MODE=$(stat -c %a berberis_pcache 2>/dev/null || echo NONE); "
        L"CNT=$(ls -1 berberis_pcache/*.pcache 2>/dev/null | wc -l); "
        L"echo PCACHE_MODE=$MODE PCACHE_CNT=$CNT; ls -la berberis_pcache 2>&1'",
        5000u);
    INFO("pcache_check=" << pcache_check.output);
    const bool mode_700 =
        (pcache_check.output.find("PCACHE_MODE=700") != std::string::npos) ||
        (pcache_check.output.find("PCACHE_MODE=0700") != std::string::npos);
    REQUIRE(mode_700);
    size_t pcache_count = 0u;
    if (const size_t cp = pcache_check.output.find("PCACHE_CNT="); cp != std::string::npos) {
        pcache_count = static_cast<size_t>(std::strtoull(pcache_check.output.c_str() + cp + 11u, nullptr, 10));
    }
    // All 3 embedded arm64-v8a libs (libqiv_ps_runner.so, libqiv_ps_4k.so, libqiv_ps_16k.so) must register.
    REQUIRE(pcache_count >= 3u);

    // 4. Warm relaunch: Gear-2 promotion hit, bit-identical NEON/FP checksums, 0 Corrupt / crashes.
    (void)adb_shell(L"am force-stop com.qivplayer.pagesize.arm64", 5000u);
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
    const auto warm_start = adb_shell(
        L"am start -W -n com.qivplayer.pagesize.arm64/.PageSizeActivity", 20000u);
    INFO("warm_start=" << warm_start.output);
    REQUIRE(warm_start.exit_code == 0u);

    std::string warm_log;
    std::string warm_marker;
    for (int i = 0; i < 30; ++i) {
        warm_log = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivPageSizeArm64:V berberis:V DEBUG:E libc:F",
            5000u).output;
        warm_marker = extract_marker_line(warm_log);
        if (!warm_marker.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("warm_log=" << warm_log);
    REQUIRE_FALSE(warm_marker.empty());
    REQUIRE(warm_marker == cold_marker);
    REQUIRE(qiv::phase7b::has_pcache_hit_for_lib(warm_log, "libqiv_ps_4k.so"));
    REQUIRE(qiv::phase7b::has_pcache_hit_for_lib(warm_log, "libqiv_ps_16k.so"));
    REQUIRE(warm_log.find("QIV_PCACHE_WARM_PROMOTED") != std::string::npos);
    REQUIRE(warm_log.find("QIV_PCACHE_CORRUPT") == std::string::npos);
    REQUIRE(warm_log.find("QIV_PAGESIZE_FAIL") == std::string::npos);
    REQUIRE(warm_log.find("Fatal signal") == std::string::npos);
    (void)adb_shell(L"am force-stop com.qivplayer.pagesize.arm64", 5000u);

    // 5. WebView provider check (Review Focus #4): clean GMS-free fallback com.android.webview active.
    const auto wv_dump = adb_shell(L"dumpsys webviewupdate", 10000u);
    INFO("webview_dump=" << wv_dump.output);
    REQUIRE(wv_dump.exit_code == 0u);
    REQUIRE(qiv::phase7b::has_active_webview_package(wv_dump.output, "com.android.webview"));
    REQUIRE(wv_dump.output.find("Current WebView package is null") == std::string::npos);

    // 6. Core runtime invariants: SELinux Enforcing, 0 QivPlayer AVCs, idle CPU < 1.0%, 0 HLT, 0 readbacks.
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    // Elevate to adb root strictly for reading kernel dmesg AVCs (after all unprivileged run-as checks).
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
    const auto dmesg_probe = adb_shell(L"\"dmesg >/dev/null && echo DMESG_OK\"", 5000u);
    INFO("dmesg_probe=" << dmesg_probe.output);
    REQUIRE(dmesg_probe.output.find("DMESG_OK") != std::string::npos);
    const std::string avcs = trim_str(adb_shell(
        L"\"dmesg | grep 'avc: denied' | "
        L"grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true\"",
        10000u).output);
    INFO("pagesize_hw_avcs=" << avcs);
    REQUIRE(count_nonempty_lines(avcs) == 0u);

    (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
    const double idle_cpu_pct = measure_settled_idle_cpu_pct();
    INFO("pagesize_hw_idle_cpu_pct=" << idle_cpu_pct);
    REQUIRE(idle_cpu_pct < 1.0);
    REQUIRE_FALSE(devices->net_device()->is_failed());
    REQUIRE_FALSE(devices->adb_bridge()->is_failed());
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);

    std::printf(
        "[Phase 7B.1 PageSize Gate] %s pcache_files=%zu webview=com.android.webview "
        "idle_cpu=%.3f%% avcs=0 readbacks=0 hlt=0 stop_ms=%.1f\n",
        warm_marker.c_str(),
        pcache_count,
        idle_cpu_pct,
        stop_ms);
}

TEST_CASE(
    "Phase 7B.2: Virtual GNSS HAL delivers Tokyo fix, hot-switches to London, enforces SELinux, and stays zero-idle when stopped",
    "[phase7b][hw][gnss]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto gnss_apk = stage_dir / "qiv_gnss_test.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs debug QivGnssTestApk on userdebug image");
    }

    constexpr uint16_t kAdbPort = 15725u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25425u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty() || !std::filesystem::exists(gnss_apk)) {
        if (!strict_gate) {
            SKIP("Staged Phase 7B.2 AOSP 16 image, qiv_gnss_test.apk, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.2 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    TempDir tmp("qiv_phase7b_gnss_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7B.2 Virtual GNSS Hardware Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
    vcfg.cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 512u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {temp_userdata, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = kAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.enable_gnss = true;
    dcfg.gnss_cfg.mode = "fixed";
    dcfg.gnss_cfg.preset_id = "tokyo";
    dcfg.gnss_cfg.latitude_deg = 35.6762;
    dcfg.gnss_cfg.longitude_deg = 139.6503;
    dcfg.gnss_cfg.altitude_m = 40.0;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    REQUIRE(devices->gnss_device() != nullptr);

    PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
    VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
    devices->start();
    vm->start();

    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_7B2_BC", adb_exe, serial_id,
        std::chrono::seconds(120), kPrivateAdbServerPort);
    REQUIRE(boot_completed);

    std::string adb_diag;
    const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
    const bool adb_ok = connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl);
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ok);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    if (trim_str(adb_shell(L"getprop ro.build.type", 5000u).output) == "user") {
        SKIP("not run: needs debug QivGnssTestApk on userdebug image");
    }

    // 1. Verify /dev/qiv_gnss permissions (0660 gps:gps) and SELinux label (qiv_gnss_device).
    const auto dev_stat = adb_shell(L"\"stat -c '%a %U %G' /dev/qiv_gnss && ls -Z /dev/qiv_gnss\"", 5000u);
    INFO("dev_qiv_gnss_stat=" << dev_stat.output);
    REQUIRE(dev_stat.exit_code == 0u);
    REQUIRE(dev_stat.output.find("660 gps gps") != std::string::npos);
    REQUIRE(dev_stat.output.find("u:object_r:qiv_gnss_device:s0") != std::string::npos);

    // 2. Verify AIDL V7 IGnss/default service, honest location.gps feature, and no preinstalled test APK.
    const auto svc_chk = adb_shell(L"service check android.hardware.gnss.IGnss/default", 5000u);
    INFO("gnss_service_check=" << svc_chk.output);
    REQUIRE(svc_chk.output.find("found") != std::string::npos);
    REQUIRE(svc_chk.output.find("not found") == std::string::npos);

    const auto features = adb_shell(L"pm list features", 10000u);
    REQUIRE(features.output.find("feature:android.hardware.location.gps") != std::string::npos);

    const auto pre_pkg = adb_shell(L"pm path com.qivplayer.gnss.test", 5000u);
    INFO("pre_install_gnss_pkg=" << pre_pkg.output);
    REQUIRE(pre_pkg.output.find("/system/app/QivGnssTestApk") == std::string::npos);

    // 3. Pre-session zero-idle contract: 0 fixes published, not streaming, settled host idle CPU < 1.0%.
    REQUIRE_FALSE(devices->gnss_device()->is_streaming());
    REQUIRE(devices->gnss_device()->fixes_published() == 0ULL);
    const double pre_idle_cpu_pct = measure_settled_idle_cpu_pct();
    INFO("pre_session_idle_cpu_pct=" << pre_idle_cpu_pct);
    REQUIRE(pre_idle_cpu_pct < 1.0);

    // 4. Install staged qiv_gnss_test.apk, grant fine location, and verify Tokyo fix + /dev/qiv_gnss denial.
    (void)adb_shell(L"settings put secure location_mode 3", 5000u);
    const auto inst = run_proc(
        adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + gnss_apk.wstring() + L"\"", 30000u);
    INFO("install_gnss_apk=" << inst.output);
    REQUIRE(inst.exit_code == 0u);
    REQUIRE(inst.output.find("Success") != std::string::npos);

    REQUIRE(adb_shell(L"pm grant com.qivplayer.gnss.test android.permission.ACCESS_FINE_LOCATION", 5000u).exit_code == 0u);
    REQUIRE(adb_shell(L"pm grant com.qivplayer.gnss.test android.permission.ACCESS_COARSE_LOCATION", 5000u).exit_code == 0u);

    struct ParsedFix {
        bool found = false;
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        int dev_open_denied = 0;
        std::string line;
    };
    auto find_matching_fix = [](std::string_view log_text, double want_lat, double want_lon) -> ParsedFix {
        auto extract_double = [](std::string_view line, std::string_view key, double& out) -> bool {
            const size_t p = line.find(key);
            if (p == std::string_view::npos) {
                return false;
            }
            const char* start = line.data() + p + key.size();
            char* end = nullptr;
            out = std::strtod(start, &end);
            return end != start && std::isfinite(out);
        };
        ParsedFix best{};
        size_t pos = 0u;
        while ((pos = log_text.find("QIV_GNSS_FIX ", pos)) != std::string_view::npos) {
            const size_t nl = log_text.find('\n', pos);
            const std::string line = trim_str(std::string(
                log_text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos)));
            double lat = 0.0;
            double lon = 0.0;
            double alt = 0.0;
            double denied = 0.0;
            if (extract_double(line, "lat=", lat) &&
                extract_double(line, "lon=", lon) &&
                extract_double(line, "alt=", alt) &&
                extract_double(line, "dev_open_denied=", denied)) {
                if (std::abs(lat - want_lat) < 0.001 && std::abs(lon - want_lon) < 0.001) {
                    best.found = true;
                    best.lat = lat;
                    best.lon = lon;
                    best.alt = alt;
                    best.dev_open_denied = static_cast<int>(denied);
                    best.line = line;
                }
            }
            pos = (nl == std::string_view::npos) ? log_text.size() : (nl + 1u);
        }
        return best;
    };

    (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    for (int i = 0; i < 15; ++i) {
        const std::string kg = adb_shell(
            L"\"dumpsys window policy | grep -E 'isKeyguardLocked|showing=' || true\"", 5000u).output;
        if (kg.find("isKeyguardLocked=true") == std::string::npos &&
            kg.find("showing=true") == std::string::npos) {
            break;
        }
        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 5000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_act = adb_shell(
        L"am start -W -n com.qivplayer.gnss.test/.GnssTestActivity", 20000u);
    INFO("start_gnss_activity=" << start_act.output);
    REQUIRE(start_act.exit_code == 0u);

    std::string tokyo_log;
    ParsedFix tokyo_fix{};
    for (int i = 0; i < 40; ++i) {
        tokyo_log = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivGnssTest:V QivGnss:V GnssHal_GnssInterface:V",
            5000u).output;
        tokyo_fix = find_matching_fix(tokyo_log, 35.6762, 139.6503);
        if (tokyo_fix.found) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("tokyo_log=" << tokyo_log);
    REQUIRE(tokyo_fix.found);
    REQUIRE(tokyo_fix.dev_open_denied == 1);
    REQUIRE(tokyo_log.find("QIV_GNSS_SECURITY_FAIL") == std::string::npos);
    REQUIRE(tokyo_log.find("QIV_GNSS_FAIL") == std::string::npos);
    REQUIRE(devices->gnss_device()->is_streaming());
    REQUIRE(devices->gnss_device()->fixes_published() >= 1ULL);

    // 5. Live hot-switch to London (51.5074, -0.1278, 11.0) without restarting the VM or activity.
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
    REQUIRE(devices->gnss_device()->set_fixed_location(51.5074, -0.1278, 11.0));
    std::string london_log;
    ParsedFix london_fix{};
    for (int i = 0; i < 30; ++i) {
        london_log = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivGnssTest:V QivGnss:V",
            5000u).output;
        london_fix = find_matching_fix(london_log, 51.5074, -0.1278);
        if (london_fix.found) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("london_log=" << london_log);
    REQUIRE(london_fix.found);
    REQUIRE(london_fix.dev_open_denied == 1);

    // 6. Real HAL SIGKILL recovery (Review Focus #3): kill -9 android.hardware.gnss-service.qiv
    //    while actively streaming to prove kernel qiv_gnss_release() stops host fix publication,
    //    then confirm init respawns vendor.qiv-gnss cleanly and am force-stop returns to zero-idle.
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
    REQUIRE(devices->gnss_device()->is_streaming());

    const std::string hal_pid_before =
        trim_str(adb_shell(L"pidof android.hardware.gnss-service.qiv", 5000u).output);
    INFO("gnss_hal_pid_before=" << hal_pid_before);
    REQUIRE_FALSE(hal_pid_before.empty());

    std::atomic<bool> watch_done{false};
    std::atomic<bool> saw_stop_on_sigkill{false};
    std::thread sigkill_watcher([&]() {
        while (!watch_done.load(std::memory_order_acquire)) {
            if (!devices->gnss_device()->is_streaming()) {
                saw_stop_on_sigkill.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    const std::wstring wpid_before(hal_pid_before.begin(), hal_pid_before.end());
    (void)adb_shell(L"kill -9 " + wpid_before, 5000u);
    for (int i = 0; i < 40 && !saw_stop_on_sigkill.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    watch_done.store(true, std::memory_order_release);
    sigkill_watcher.join();
    REQUIRE(saw_stop_on_sigkill.load(std::memory_order_acquire));

    // Confirm init respawns android.hardware.gnss-service.qiv cleanly with a new PID.
    std::string hal_pid_after;
    for (int i = 0; i < 40; ++i) {
        hal_pid_after = trim_str(adb_shell(L"pidof android.hardware.gnss-service.qiv", 5000u).output);
        if (!hal_pid_after.empty() && hal_pid_after != hal_pid_before) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    INFO("gnss_hal_pid_after=" << hal_pid_after);
    REQUIRE_FALSE(hal_pid_after.empty());
    REQUIRE(hal_pid_after != hal_pid_before);
    const auto svc_after = adb_shell(L"service check android.hardware.gnss.IGnss/default", 5000u);
    REQUIRE(svc_after.output.find("found") != std::string::npos);
    REQUIRE(svc_after.output.find("not found") == std::string::npos);

    // Stop test activity and verify sustained zero-idle return.
    (void)adb_shell(L"am force-stop com.qivplayer.gnss.test", 5000u);
    bool stopped_streaming = false;
    for (int i = 0; i < 30; ++i) {
        if (!devices->gnss_device()->is_streaming()) {
            stopped_streaming = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    REQUIRE(stopped_streaming);
    const uint64_t fixes_after_stop = devices->gnss_device()->fixes_published();
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    REQUIRE(devices->gnss_device()->fixes_published() == fixes_after_stop);

    // 7. Core runtime invariants: SELinux Enforcing, 0 AVCs, settled idle CPU < 1.0%, 0 HLT, 0 readbacks.
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    const auto dmesg_probe = adb_shell(L"\"dmesg >/dev/null && echo DMESG_OK\"", 5000u);
    INFO("dmesg_probe=" << dmesg_probe.output);
    REQUIRE(dmesg_probe.output.find("DMESG_OK") != std::string::npos);
    const std::string avcs = trim_str(adb_shell(
        L"\"dmesg | grep 'avc: denied' | "
        L"grep -E 'qiv_|vendor_qiv_|hal_gnss|gnss|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true\"",
        10000u).output);
    INFO("gnss_hw_avcs=" << avcs);
    REQUIRE(count_nonempty_lines(avcs) == 0u);

    (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
    const double post_idle_cpu_pct = measure_settled_idle_cpu_pct();
    INFO("post_session_idle_cpu_pct=" << post_idle_cpu_pct);
    REQUIRE(post_idle_cpu_pct < 1.0);
    REQUIRE_FALSE(devices->gnss_device()->is_failed());
    REQUIRE_FALSE(devices->net_device()->is_failed());
    REQUIRE_FALSE(devices->adb_bridge()->is_failed());
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);

    std::printf(
        "[Phase 7B.2 GNSS Gate] tokyo=(%.4f,%.4f) london=(%.4f,%.4f) dev_open_denied=1 "
        "fixes=%llu pre_idle=%.3f%% post_idle=%.3f%% avcs=0 readbacks=0 hlt=0 stop_ms=%.1f\n",
        tokyo_fix.lat, tokyo_fix.lon, london_fix.lat, london_fix.lon,
        static_cast<unsigned long long>(fixes_after_stop),
        pre_idle_cpu_pct, post_idle_cpu_pct, stop_ms);
}

TEST_CASE(
    "Phase 7B.3: Realistic non-charging battery HAL and on-demand MEMS-noise sensors at <1% idle CPU",
    "[phase7b][hw][hal_realism]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto probe_apk = stage_dir / "qiv_hal_probe.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    constexpr uint16_t kAdbPort = 15724u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25424u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty() || !std::filesystem::exists(probe_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images, qiv_hal_probe.apk, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.3 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    TempDir tmp("qiv_phase7b_hal_realism_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7B.3 HAL Realism Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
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
    dcfg.blk_disks.push_back({plan.system_img, true});
    dcfg.blk_disks.push_back({plan.vendor_img, true});
    dcfg.blk_disks.push_back({temp_userdata, false});
    dcfg.enable_adb = true;
    dcfg.adb_port = kAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.enable_camera = true;
    dcfg.enable_gnss = true;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    PrivateAdbServerGuard adb_guard{adb_exe, kPrivateAdbServerPort, serial_id};
    VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
    devices->start();
    vm->start();

    const bool bc_ok = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_7B3_HR_BC",
        adb_exe, serial_id, std::chrono::seconds(120), kPrivateAdbServerPort);
    if (!bc_ok) {
        std::lock_guard lock(serial_mu);
        INFO("hal_realism_serial_tail=" << serial_log.substr(
            serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
    }
    REQUIRE(bc_ok);

    const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
    std::string adb_diag;
    REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 15000u) -> ProcOut {
        return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };

    // 1. Verify android.hardware.health-service.qiv is running and boots NON-CHARGING at 90%+ level.
    const auto health_svc = adb_shell(L"service check android.hardware.health.IHealth/default", 5000u);
    INFO("health_svc=" << health_svc.output);
    REQUIRE(health_svc.output.find("found") != std::string::npos);
    REQUIRE(health_svc.output.find("not found") == std::string::npos);

    const std::string health_pid = trim_str(adb_shell(L"pidof android.hardware.health-service.qiv", 5000u).output);
    INFO("health_pid=" << health_pid);
    REQUIRE_FALSE(health_pid.empty());

    const std::string batt_dump = adb_shell(L"dumpsys battery", 8000u).output;
    INFO("dumpsys_battery=\n" << batt_dump);
    REQUIRE(batt_dump.find("AC powered: false") != std::string::npos);
    REQUIRE(batt_dump.find("USB powered: false") != std::string::npos);
    REQUIRE(batt_dump.find("Wireless powered: false") != std::string::npos);
    REQUIRE(batt_dump.find("status: 3") != std::string::npos); // BATTERY_STATUS_DISCHARGING
    REQUIRE(batt_dump.find("health: 2") != std::string::npos); // BATTERY_HEALTH_GOOD
    REQUIRE(batt_dump.find("present: true") != std::string::npos);
    REQUIRE(batt_dump.find("technology: Li-ion") != std::string::npos);

    auto parse_kv_int = [](std::string_view text, std::string_view key, int64_t& out) -> bool {
        const size_t p = text.find(key);
        if (p == std::string_view::npos) {
            return false;
        }
        const char* s = text.data() + p + key.size();
        char* end = nullptr;
        out = std::strtoll(s, &end, 10);
        return end != s;
    };
    int64_t batt_level = -1, batt_voltage = -1, batt_temp = -1, batt_charge_uah = -1;
    REQUIRE(parse_kv_int(batt_dump, "\n  level: ", batt_level));
    REQUIRE(parse_kv_int(batt_dump, "\n  voltage: ", batt_voltage));
    REQUIRE(parse_kv_int(batt_dump, "\n  temperature: ", batt_temp));
    REQUIRE(parse_kv_int(batt_dump, "\n  Charge counter: ", batt_charge_uah));
    REQUIRE(batt_level >= 90);
    REQUIRE(batt_level <= 99);
    REQUIRE(batt_voltage >= 3800);
    REQUIRE(batt_voltage <= 4450);
    REQUIRE(batt_temp >= 270);
    REQUIRE(batt_temp <= 380);
    REQUIRE(batt_charge_uah > 4000000);

    // 2. Verify QivPlayer sensors + fused Gravity/LinearAccel/RotationVector + <1% idle CPU when unsubscribed.
    const std::string sensor_dump = adb_shell(L"dumpsys sensorservice", 10000u).output;
    INFO("dumpsys_sensorservice_head=" << sensor_dump.substr(0, std::min<size_t>(sensor_dump.size(), 1500u)));
    REQUIRE(sensor_dump.find("QivPlayer") != std::string::npos);
    REQUIRE(sensor_dump.find("Accel Sensor") != std::string::npos);
    REQUIRE(sensor_dump.find("Gyro Sensor") != std::string::npos);
    REQUIRE(sensor_dump.find("Magnetic Field Sensor") != std::string::npos);
    REQUIRE(sensor_dump.find("Proximity Sensor") != std::string::npos);
    REQUIRE(sensor_dump.find("Gravity") != std::string::npos);
    REQUIRE(sensor_dump.find("Linear Acceleration") != std::string::npos);
    REQUIRE(sensor_dump.find("Rotation Vector") != std::string::npos);

    const double pre_idle_cpu = measure_settled_idle_cpu_pct();
    INFO("pre_sensor_idle_cpu_pct=" << pre_idle_cpu);
    REQUIRE(pre_idle_cpu < 1.0);

    // 3. Install dev-only qiv_hal_probe.apk (confirm not preinstalled in /system/app) and sample live MEMS noise.
    const auto pre_pkg = adb_shell(L"pm path com.qivplayer.halprobe", 5000u);
    REQUIRE(pre_pkg.output.find("/system/app/QivHalProbeApk") == std::string::npos);
    const auto inst = run_proc(
        adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + probe_apk.wstring() + L"\"", 30000u);
    INFO("install_hal_probe=" << inst.output);
    REQUIRE(inst.exit_code == 0u);
    REQUIRE(inst.output.find("Success") != std::string::npos);

    (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    for (int i = 0; i < 15; ++i) {
        const std::string kg = adb_shell(
            L"\"dumpsys window policy | grep -E 'isKeyguardLocked|showing=' || true\"", 5000u).output;
        if (kg.find("isKeyguardLocked=true") == std::string::npos &&
            kg.find("showing=true") == std::string::npos) {
            break;
        }
        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 5000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
    REQUIRE(adb_shell(
        L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode sensors", 20000u).exit_code == 0u);

    std::string probe_log;
    size_t sensor_pos = std::string::npos;
    for (int i = 0; i < 30; ++i) {
        probe_log = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
        sensor_pos = probe_log.find("QIV_HAL_PROBE_SENSORS ");
        if (sensor_pos != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    INFO("probe_log=" << probe_log);
    REQUIRE(sensor_pos != std::string::npos);
    const size_t nl = probe_log.find('\n', sensor_pos);
    const std::string line = probe_log.substr(sensor_pos, nl == std::string::npos ? std::string::npos : nl - sensor_pos);

    auto extract_dbl = [](std::string_view l, std::string_view k, double& out) -> bool {
        const size_t p = l.find(k);
        if (p == std::string_view::npos) return false;
        char* end = nullptr;
        out = std::strtod(l.data() + p + k.size(), &end);
        return end != (l.data() + p + k.size()) && std::isfinite(out);
    };
    double accel_n = 0, accel_mag = 0, accel_std = 0, gyro_n = 0, gyro_std = 0, mag_n = 0, mag_mag = 0, prox = -1, fused = 0;
    REQUIRE(extract_dbl(line, "accel_n=", accel_n));
    REQUIRE(extract_dbl(line, "accel_mag=", accel_mag));
    REQUIRE(extract_dbl(line, "accel_std=", accel_std));
    REQUIRE(extract_dbl(line, "gyro_n=", gyro_n));
    REQUIRE(extract_dbl(line, "gyro_std=", gyro_std));
    REQUIRE(extract_dbl(line, "mag_n=", mag_n));
    REQUIRE(extract_dbl(line, "mag_mag=", mag_mag));
    REQUIRE(extract_dbl(line, "prox=", prox));
    REQUIRE(extract_dbl(line, "fused=", fused));

    REQUIRE(accel_n >= 20.0);
    REQUIRE(accel_mag >= 9.70);
    REQUIRE(accel_mag <= 9.92);
    REQUIRE(accel_std > 1e-4);
    REQUIRE(gyro_n >= 20.0);
    REQUIRE(gyro_std > 1e-5);
    REQUIRE(mag_n >= 20.0);
    REQUIRE(mag_mag >= 25.0);
    REQUIRE(mag_mag <= 65.0);
    REQUIRE(prox == 5.0);
    REQUIRE(fused >= 3.0);

    (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
    const std::string avcs = trim_str(adb_shell(
        L"\"dmesg | grep 'avc: denied' | "
        L"grep -E 'qiv_|vendor_qiv_|hal_health|hal_sensors|hal_audio|hal_gnss|berberis' || true\"",
        10000u).output);
    INFO("hal_realism_avcs=" << avcs);
    REQUIRE(count_nonempty_lines(avcs) == 0u);

    (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" disconnect " + serial_id, 4000u);
    const double post_idle_cpu = measure_settled_idle_cpu_pct();
    INFO("post_sensor_idle_cpu_pct=" << post_idle_cpu);
    REQUIRE(post_idle_cpu < 1.0);
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();

    std::printf(
        "[Phase 7B.3 HAL Realism Gate] batt=%lld%% discharging %lldmV %llddC "
        "accel_std=%.5f gyro_std=%.5f mag=%.1fuT prox=%.1f fused=%.0f pre_idle=%.3f%% post_idle=%.3f%% avcs=0\n",
        static_cast<long long>(batt_level), static_cast<long long>(batt_voltage), static_cast<long long>(batt_temp),
        accel_std, gyro_std, mag_mag, prox, fused, pre_idle_cpu, post_idle_cpu);
}

#if defined(QIV_ENABLE_TEST_HOOKS) && QIV_ENABLE_TEST_HOOKS
TEST_CASE(
    "Phase 7B.3: Bidirectional WASAPI capture, AAudio FAST low-latency, SIGKILL mic teardown, and Disable system sound",
    "[phase7b][hw][audio_capture]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto probe_apk = stage_dir / "qiv_hal_probe.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    constexpr uint16_t kAdbPort = 15725u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25425u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty() || !std::filesystem::exists(probe_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images, qiv_hal_probe.apk, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.3 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    TempDir tmp("qiv_phase7b_audio_capture_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    // --- Part A: Full bidirectional /dev/qiv_audio capture + FAST playback + SIGKILL recovery ---
    {
        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.3 Audio Capture Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, temp_angle_cache);
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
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
        dcfg.blk_disks.push_back({plan.system_img, true});
        dcfg.blk_disks.push_back({plan.vendor_img, true});
        dcfg.blk_disks.push_back({temp_userdata, false});
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.audio_enable_capture = true;
        dcfg.enable_net = true;
        dcfg.enable_camera = true;
        dcfg.enable_gnss = true;
        dcfg.asg_session_factory = angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->audio_device() != nullptr);
        devices->audio_device()->set_test_capture_tone_hz(440u);

        PrivateAdbServerGuard adb_guard{adb_exe, kPrivateAdbServerPort, serial_id};
        VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
        devices->start();
        vm->start();

        const bool bc_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B3_AUD_BC",
            adb_exe, serial_id, std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!bc_ok) {
            std::lock_guard lock(serial_mu);
            INFO("audio_capture_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(bc_ok);

        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        std::string adb_diag;
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 15000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        // 1. Honest features & zero-idle capture before any app records.
        const std::string features = adb_shell(L"pm list features", 10000u).output;
        REQUIRE(features.find("feature:android.hardware.microphone") != std::string::npos);
        REQUIRE(features.find("feature:android.hardware.audio.low_latency") != std::string::npos);
        REQUIRE(features.find("feature:android.hardware.bluetooth") == std::string::npos);

        const std::string stat_out = trim_str(adb_shell(L"stat -c '%a %U %G' /dev/qiv_audio", 5000u).output);
        INFO("dev_qiv_audio_stat=" << stat_out);
        REQUIRE(stat_out == "660 audioserver audio");
        REQUIRE_FALSE(devices->audio_device()->is_capture_active());
        REQUIRE(devices->audio_device()->frames_captured() == 0ULL);

        // 2. Install qiv_hal_probe.apk, grant RECORD_AUDIO, verify FAST AAudio + AudioRecord capture + raw EACCES.
        const auto inst = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + probe_apk.wstring() + L"\"", 30000u);
        INFO("install_hal_probe=" << inst.output);
        REQUIRE(inst.exit_code == 0u);
        REQUIRE(inst.output.find("Success") != std::string::npos);
        REQUIRE(adb_shell(L"pm grant com.qivplayer.halprobe android.permission.RECORD_AUDIO", 5000u).exit_code == 0u);

        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode audio", 20000u).exit_code == 0u);

        std::string audio_log;
        for (int i = 0; i < 40; ++i) {
            audio_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
            if (audio_log.find("QIV_HAL_PROBE_DONE") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        INFO("audio_probe_log=\n" << audio_log);
        REQUIRE(audio_log.find("QIV_HAL_PROBE_RAW_AUDIO fd=-1 errno=13") != std::string::npos);

        auto extract_dbl = [](std::string_view l, std::string_view k, double& out) -> bool {
            const size_t p = l.find(k);
            if (p == std::string_view::npos) return false;
            char* end = nullptr;
            out = std::strtod(l.data() + p + k.size(), &end);
            return end != (l.data() + p + k.size()) && std::isfinite(out);
        };
        const size_t fast_pos = audio_log.find("QIV_HAL_PROBE_AUDIO_FAST ");
        REQUIRE(fast_pos != std::string::npos);
        const std::string fast_line = audio_log.substr(fast_pos, audio_log.find('\n', fast_pos) - fast_pos);
        double fast_perf = 0, fast_burst = 0, fast_written = 0;
        REQUIRE(extract_dbl(fast_line, "perf=", fast_perf));
        REQUIRE(extract_dbl(fast_line, "burst=", fast_burst));
        REQUIRE(extract_dbl(fast_line, "frames_written=", fast_written));
        REQUIRE(static_cast<int>(fast_perf) == 12); // AAUDIO_PERFORMANCE_MODE_LOW_LATENCY
        REQUIRE(fast_burst > 0.0);
        REQUIRE(fast_burst <= 960.0); // <= 20 ms @ 48 kHz (10 ms nominal = 480 frames)
        REQUIRE(fast_written > 0.0);
        REQUIRE(devices->audio_device()->frames_played() > 0ULL);

        const std::string af_dump = adb_shell(L"dumpsys media.audio_flinger", 8000u).output;
        REQUIRE(af_dump.find("FastMixer") != std::string::npos);

        const size_t cap_pos = audio_log.find("QIV_HAL_PROBE_MIC_CAPTURE ");
        REQUIRE(cap_pos != std::string::npos);
        const std::string cap_line = audio_log.substr(cap_pos, audio_log.find('\n', cap_pos) - cap_pos);
        double cap_frames = 0, cap_rms = 0, cap_peak = 0, cap_zc = 0;
        REQUIRE(extract_dbl(cap_line, "frames=", cap_frames));
        REQUIRE(extract_dbl(cap_line, "rms=", cap_rms));
        REQUIRE(extract_dbl(cap_line, "peak=", cap_peak));
        REQUIRE(extract_dbl(cap_line, "zc_hz=", cap_zc));
        REQUIRE(cap_frames >= 4800.0);
        REQUIRE(cap_rms > 0.05);
        REQUIRE(cap_peak > 4000.0);
        REQUIRE(cap_zc >= 360.0);
        REQUIRE(cap_zc <= 520.0);
        REQUIRE(devices->audio_device()->frames_captured() >= 4800ULL);

        // Confirm host capture returned to idle after AudioRecord released.
        const auto idle_dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        while (devices->audio_device()->is_capture_active() && std::chrono::steady_clock::now() < idle_dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        REQUIRE_FALSE(devices->audio_device()->is_capture_active());

        // 3. SIGKILL recovery: kill -9 android.hardware.audio.service-aidl.example mid-capture ->
        //    kernel qiv_audio_release() MUST stop host capture within <= 250 ms.
        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        const std::string hal_pid_before =
            trim_str(adb_shell(L"pidof android.hardware.audio.service-aidl.example", 5000u).output);
        INFO("audio_hal_pid_before=" << hal_pid_before);
        REQUIRE_FALSE(hal_pid_before.empty());

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        (void)adb_shell(
            L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode mic_hold", 20000u);
        const auto cap_on_dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!devices->audio_device()->is_capture_active() && std::chrono::steady_clock::now() < cap_on_dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        REQUIRE(devices->audio_device()->is_capture_active());

        const std::wstring wpid(hal_pid_before.begin(), hal_pid_before.end());
        (void)adb_shell(L"kill -9 " + wpid, 5000u);
        const auto stop_t0 = std::chrono::steady_clock::now();
        while (devices->audio_device()->is_capture_active() &&
               (std::chrono::steady_clock::now() - stop_t0) < std::chrono::milliseconds(500)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const double sigkill_stop_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
        INFO("sigkill_capture_stop_ms=" << sigkill_stop_ms);
        REQUIRE_FALSE(devices->audio_device()->is_capture_active());
        REQUIRE(sigkill_stop_ms <= 250.0);

        (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);
        std::string hal_pid_after;
        for (int i = 0; i < 40; ++i) {
            hal_pid_after = trim_str(adb_shell(L"pidof android.hardware.audio.service-aidl.example", 5000u).output);
            if (!hal_pid_after.empty() && hal_pid_after != hal_pid_before) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        INFO("audio_hal_pid_after=" << hal_pid_after);
        REQUIRE_FALSE(hal_pid_after.empty());
        REQUIRE(hal_pid_after != hal_pid_before);

        // Exclude ONLY the deliberate negative raw open test on qiv_audio_device from untrusted_app.
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -vE 'scontext=u:r:untrusted_app.*tcontext=u:object_r:qiv_audio_device' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_audio|audioserver|hal_health|hal_sensors' || true\"",
            10000u).output);
        INFO("audio_capture_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" disconnect " + serial_id, 4000u);
        const double idle_cpu = measure_settled_idle_cpu_pct();
        INFO("audio_capture_post_idle_cpu_pct=" << idle_cpu);
        REQUIRE(idle_cpu < 1.0);
        REQUIRE(angle->cpu_readback_count() == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        devices->stop();

        std::printf(
            "[Phase 7B.3 Audio Capture Gate] fast_perf=%.0f burst=%.0f cap_frames=%.0f rms=%.3f zc_hz=%.1f "
            "sigkill_stop_ms=%.1f idle=%.3f%% avcs=0\n",
            fast_perf, fast_burst, cap_frames, cap_rms, cap_zc, sigkill_stop_ms, idle_cpu);
    }

    // --- Part B: Disable system sound (enable_audio = false) clean boot verification (Review Focus #4) ---
    {
        const auto temp_userdata_noaud = tmp.path / "userdata_noaud.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                plan.userdata_img, temp_userdata_noaud,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.3 Disable Sound Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, temp_angle_cache);
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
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
        dcfg.blk_disks.push_back({plan.system_img, true});
        dcfg.blk_disks.push_back({plan.vendor_img, true});
        dcfg.blk_disks.push_back({temp_userdata_noaud, false});
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = false; // Disable system sound!
        dcfg.enable_net = true;
        dcfg.asg_session_factory = angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->audio_device() == nullptr);

        PrivateAdbServerGuard adb_guard{adb_exe, kPrivateAdbServerPort, serial_id};
        VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
        devices->start();
        vm->start();

        const bool bc_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B3_NOAUD_BC",
            adb_exe, serial_id, std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!bc_ok) {
            std::lock_guard lock(serial_mu);
            INFO("noaud_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(bc_ok);

        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        std::string adb_diag;
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const auto dev_chk = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" shell \"test ! -e /dev/qiv_audio && echo NO_QIV_AUDIO\"", 5000u);
        REQUIRE(dev_chk.output.find("NO_QIV_AUDIO") != std::string::npos);
        REQUIRE(trim_str(run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell getenforce", 5000u).output) == "Enforcing");
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string noaud_avcs = trim_str(run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id +
            L" shell \"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_audio|audioserver|hal_health|hal_sensors' || true\"",
            10000u).output);
        INFO("noaud_avcs=" << noaud_avcs);
        REQUIRE(count_nonempty_lines(noaud_avcs) == 0u);

        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        devices->stop();
    }
}

TEST_CASE(
    "Phase 7B.4: Multi-mode HWC3 60-144 Hz, live rotation without reboot, host VBlank sync, AIDL thermal/power HALs, CPUID topology and S3.6 SoC metadata",
    "[phase7b][hw][display_hz]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto probe_apk = stage_dir / "qiv_hal_probe.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root and dev QivHalProbeApk on user image");
    }

    if (adb_exe.empty() || !std::filesystem::exists(probe_apk) ||
        !std::filesystem::exists(bzimage) || !std::filesystem::exists(stage_dir / "system.erofs.img")) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images, qiv_hal_probe.apk, bzImage, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.4 staged artifacts under " + stage_dir.string());
    }

    TempDir tmp("qiv_phase7b4_display_hz_hw");
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";

    auto parse_kv_double = [](std::string_view text, std::string_view key, double& out) -> bool {
        const size_t p = text.find(key);
        if (p == std::string_view::npos) {
            return false;
        }
        const char* s = text.data() + p + key.size();
        char* end = nullptr;
        out = std::strtod(s, &end);
        return end != s && std::isfinite(out);
    };
    auto parse_kv_u64 = [](std::string_view text, std::string_view key, uint64_t& out) -> bool {
        const size_t p = text.find(key);
        if (p == std::string_view::npos) {
            return false;
        }
        const char* s = text.data() + p + key.size();
        char* end = nullptr;
        out = std::strtoull(s, &end, 10);
        return end != s;
    };

    // --- Part A: Neutral Desktop 1920x1080@60 (4 vCPUs, S3.6 neutral) ---
    {
        constexpr uint16_t kAdbPort = 15726u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25426u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_neutral.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        qiv::app::InstanceConfig cfg{};
        cfg.id = "p7b4_neutral";
        cfg.name = "Phase 7B.4 Neutral";
        cfg.profile = qiv::app::AndroidProfile::Desktop;
        cfg.vcpu_count = 4u;
        cfg.ram_mb = 4096u;
        cfg.width = 1920u;
        cfg.height = 1080u;
        cfg.dpi = 320u;
        cfg.refresh_hz = 60u;
        cfg.max_fps = 60u;
        cfg.adb_port = kAdbPort;
        cfg.identity_overrides_enabled = false;
        qiv::app::apply_baseline_identity(cfg);

        auto plan_res = qiv::app::build_android_launch_plan(stage_dir, bzimage, cfg, temp_userdata);
        INFO("neutral_plan_err=" << (plan_res.has_value() ? std::string() : plan_res.error()));
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.4 Display/Thermal/Power Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, temp_angle_cache);
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.enable_camera = true;
        dcfg.enable_gnss = true;
        dcfg.asg_session_factory = angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);

        PrivateAdbServerGuard adb_guard{adb_exe, kPrivateAdbServerPort, serial_id};
        VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
        devices->start();
        vm->start();

        // Publish initial host DXGI/DWM VBlank telemetry (valid, vsync, 60 Hz, count >= 1).
        uint64_t synthetic_vblank_count = 1ULL;
        auto publish_host_vblank = [&](uint32_t target_hz, bool idle_cap) {
            const auto vbt = sc_res->query_vblank_timing(target_hz);
            QivAsgVblankTelemetry telem{};
            telem.flags = QIV_ASG_VBLANK_FLAG_VALID | QIV_ASG_VBLANK_FLAG_VSYNC;
            if (idle_cap) {
                telem.flags |= QIV_ASG_VBLANK_FLAG_IDLE_CAP;
            }
            const uint64_t period = (vbt.period_ns > 0ULL) ? vbt.period_ns : 16'666'667ULL;
            const uint64_t epoch_base = (vbt.qpc_ns / period) * period;
            telem.host_vblank_ns = epoch_base + (vbt.phase_ns % period);
            telem.host_period_ns = period;
            telem.host_vblank_count = synthetic_vblank_count++;
            telem.target_refresh_hz = target_hz;
            telem.host_qpc_now_ns = vbt.qpc_ns;
            devices->asg_device()->publish_vblank_telemetry(telem);
        };
        publish_host_vblank(60u, false);

        const bool bc_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B4_BC",
            adb_exe, serial_id, std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!bc_ok) {
            std::lock_guard lock(serial_mu);
            INFO("p7b4_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(bc_ok);

        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        std::string adb_diag;
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        auto run_adb_arg_vec = [&](const std::vector<std::wstring>& args, DWORD timeout_ms = 15000u) -> ProcOut {
            std::wstring joined = adb_pfx + L"-s " + serial_id;
            for (const auto& tok : args) {
                joined.push_back(L' ');
                joined += tok;
            }
            return run_proc(adb_exe, joined, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");

        // 6a. Neutral S3.6 check: ro.build.fingerprint authentic QivPlayer, SoC metadata neutral.
        const std::string neutral_fp = trim_str(adb_shell(L"getprop ro.build.fingerprint", 5000u).output);
        const std::string neutral_plat = trim_str(adb_shell(L"getprop ro.board.platform", 5000u).output);
        const std::string neutral_soc = trim_str(adb_shell(L"getprop ro.soc.model", 5000u).output);
        INFO("neutral_fp=" << neutral_fp << " plat=" << neutral_plat << " soc=" << neutral_soc);
        REQUIRE(neutral_fp.find("qivplayer") != std::string::npos);
        REQUIRE(neutral_plat != "kalama");
        REQUIRE(neutral_soc != "SM8550");

        // 5. CPUID L1/L2/L3 cache & topology sysfs verification across all 4 vCPUs.
        const std::string cache_sizes = trim_str(adb_shell(
            L"\"for i in 0 1 2 3; do cat /sys/devices/system/cpu/cpu0/cache/index$i/size; done\"",
            8000u).output);
        INFO("cpuid_cache_sizes=\n" << cache_sizes);
        REQUIRE(count_nonempty_lines(cache_sizes) == 4u);

        const std::string core_ids_raw = trim_str(adb_shell(
            L"\"for c in 0 1 2 3; do cat /sys/devices/system/cpu/cpu$c/topology/core_id; done\"",
            8000u).output);
        INFO("cpuid_core_ids=\n" << core_ids_raw);
        std::set<std::string> distinct_cores;
        {
            std::istringstream iss(core_ids_raw);
            std::string tok;
            while (iss >> tok) {
                distinct_cores.insert(tok);
            }
        }
        REQUIRE(distinct_cores.size() == 4u);

        // 4a. Zero-idle AIDL Thermal & ADPF Power HAL service checks (0 power-service.example).
        const auto thermal_svc = adb_shell(L"service check android.hardware.thermal.IThermal/default", 5000u);
        const auto power_svc = adb_shell(L"service check android.hardware.power.IPower/default", 5000u);
        INFO("thermal_svc=" << thermal_svc.output << " power_svc=" << power_svc.output);
        REQUIRE(thermal_svc.output.find("found") != std::string::npos);
        REQUIRE(thermal_svc.output.find("not found") == std::string::npos);
        REQUIRE(power_svc.output.find("found") != std::string::npos);
        REQUIRE(power_svc.output.find("not found") == std::string::npos);

        const std::string thermal_pid = trim_str(adb_shell(L"pidof android.hardware.thermal-service.qiv", 5000u).output);
        const std::string power_pid = trim_str(adb_shell(L"pidof android.hardware.power-service.qiv", 5000u).output);
        const std::string example_power_pid =
            trim_str(adb_shell(L"pidof android.hardware.power-service.example", 5000u).output);
        INFO("thermal_pid=" << thermal_pid << " power_pid=" << power_pid << " example_pid=" << example_power_pid);
        REQUIRE_FALSE(thermal_pid.empty());
        REQUIRE_FALSE(power_pid.empty());
        REQUIRE(example_power_pid.empty());

        const std::string thermal_dump = adb_shell(L"dumpsys thermalservice", 10000u).output;
        INFO("dumpsys_thermalservice=\n" << thermal_dump.substr(0, std::min<size_t>(thermal_dump.size(), 2500u)));
        REQUIRE(thermal_dump.find("ThermalHAL AIDL 3") != std::string::npos);
        REQUIRE(thermal_dump.find("qiv-skin") != std::string::npos);
        REQUIRE(thermal_dump.find("qiv-cpu") != std::string::npos);
        REQUIRE(thermal_dump.find("qiv-gpu") != std::string::npos);
        REQUIRE(thermal_dump.find("mStatus=0") != std::string::npos);

        // 1 & 4b. Install dev-only qiv_hal_probe.apk (confirm absent from /system/app),
        //         launch display_hold to verify supported modes (60/90/120/144 + rotated),
        //         finite non-NaN thermal headroom, ADPF hint session 16 cycles, and VBlank ioctl.
        const auto pre_pkg = adb_shell(L"pm path com.qivplayer.halprobe", 5000u);
        REQUIRE(pre_pkg.output.find("/system/app/QivHalProbeApk") == std::string::npos);
        const auto inst = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + probe_apk.wstring() + L"\"", 30000u);
        INFO("install_hal_probe=" << inst.output);
        REQUIRE(inst.exit_code == 0u);
        REQUIRE(inst.output.find("Success") != std::string::npos);

        // Advance host VBlank telemetry right before launching probe.
        publish_host_vblank(60u, false);
        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode display_hold",
            20000u).exit_code == 0u);

        std::string probe_log;
        for (int i = 0; i < 40; ++i) {
            probe_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
            if (probe_log.find("QIV_HAL_PROBE_HOLD_READY") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        INFO("probe_log=\n" << probe_log);
        REQUIRE(probe_log.find("QIV_HAL_PROBE_DISPLAY ") != std::string::npos);
        REQUIRE(probe_log.find("1920x1080@60") != std::string::npos);
        REQUIRE(probe_log.find("1920x1080@90") != std::string::npos);
        REQUIRE(probe_log.find("1920x1080@120") != std::string::npos);
        REQUIRE(probe_log.find("1920x1080@144") != std::string::npos);
        REQUIRE(probe_log.find("1920x1080@165") != std::string::npos);
        REQUIRE(probe_log.find("1920x1080@240") != std::string::npos);
        REQUIRE(probe_log.find("1080x1920@60") != std::string::npos);
        REQUIRE(probe_log.find("1080x1920@120") != std::string::npos);
        REQUIRE(probe_log.find("1080x1920@165") != std::string::npos);
        REQUIRE(probe_log.find("1080x1920@240") != std::string::npos);

        const size_t therm_pos = probe_log.find("QIV_HAL_PROBE_THERMAL ");
        REQUIRE(therm_pos != std::string::npos);
        const std::string_view therm_line = std::string_view(probe_log).substr(therm_pos);
        REQUIRE(therm_line.find("headroom=NaN") == std::string_view::npos);
        double headroom = -1.0;
        uint64_t thermal_status = 99ULL;
        REQUIRE(parse_kv_double(therm_line, "headroom=", headroom));
        REQUIRE(parse_kv_u64(therm_line, "status=", thermal_status));
        REQUIRE(headroom >= 0.0);
        REQUIRE(headroom < 1.0);
        REQUIRE(thermal_status == 0ULL);

        const size_t adpf_pos = probe_log.find("QIV_HAL_PROBE_ADPF ");
        REQUIRE(adpf_pos != std::string::npos);
        const std::string_view adpf_line = std::string_view(probe_log).substr(adpf_pos);
        uint64_t adpf_pref = 0ULL;
        uint64_t adpf_ok = 0ULL;
        uint64_t adpf_cycles = 0ULL;
        REQUIRE(parse_kv_u64(adpf_line, "preferred_ns=", adpf_pref));
        REQUIRE(parse_kv_u64(adpf_line, "session_ok=", adpf_ok));
        REQUIRE(parse_kv_u64(adpf_line, "cycles=", adpf_cycles));
        REQUIRE(adpf_pref > 0ULL);
        REQUIRE(adpf_ok == 1ULL);
        REQUIRE(adpf_cycles == 16ULL);

        const size_t vb1_pos = probe_log.find("QIV_HAL_PROBE_VBLANK ");
        REQUIRE(vb1_pos != std::string::npos);
        const std::string_view vb1_line = std::string_view(probe_log).substr(vb1_pos);
        uint64_t vb1_flags = 0ULL;
        uint64_t vb1_count = 0ULL;
        uint64_t vb1_period = 0ULL;
        uint64_t vb1_target = 0ULL;
        REQUIRE(vb1_line.find("rc=0 ") != std::string_view::npos);
        REQUIRE(parse_kv_u64(vb1_line, "flags=", vb1_flags));
        REQUIRE(parse_kv_u64(vb1_line, "count=", vb1_count));
        REQUIRE(parse_kv_u64(vb1_line, "period_ns=", vb1_period));
        REQUIRE(parse_kv_u64(vb1_line, "target_hz=", vb1_target));
        REQUIRE((vb1_flags & QIV_ASG_VBLANK_FLAG_VALID) != 0ULL);
        REQUIRE(vb1_count > 0ULL);
        REQUIRE(vb1_period >= 4'166'667ULL);
        REQUIRE(vb1_period <= 100'000'000ULL);
        REQUIRE(vb1_target == 60ULL);

        const std::string boot_id_before =
            trim_str(adb_shell(L"cat /proc/sys/kernel/random/boot_id", 5000u).output);
        const std::string probe_pid_before =
            trim_str(adb_shell(L"pidof com.qivplayer.halprobe", 5000u).output);
        INFO("boot_id_before=" << boot_id_before << " probe_pid_before=" << probe_pid_before);
        REQUIRE_FALSE(boot_id_before.empty());
        REQUIRE_FALSE(probe_pid_before.empty());

        // 1b. Seamless live refresh rate switch: 60 Hz -> 120 Hz -> 60 Hz without reboot.
        // On Android 16 internal displays, DisplayModeDirector combines userPreferredMode (size)
        // with Settings.System peak_refresh_rate / min_refresh_rate (priority 3 & 9/10 > default 0).
        auto wait_active_display_hz = [&](std::string_view want_fps_token, std::string& out_active_line) -> bool {
            for (int i = 0; i < 30; ++i) {
                const std::string dump = adb_shell(L"dumpsys display", 10000u).output;
                const size_t active_pos = dump.find("mActiveSfDisplayMode=");
                if (active_pos != std::string::npos) {
                    const size_t nl = dump.find('\n', active_pos);
                    out_active_line = trim_str(dump.substr(
                        active_pos, nl == std::string::npos ? std::string::npos : nl - active_pos));
                    if (out_active_line.find(want_fps_token) != std::string::npos) {
                        return true;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            return false;
        };

        REQUIRE(adb_shell(L"settings put system peak_refresh_rate 120", 8000u).exit_code == 0u);
        REQUIRE(adb_shell(L"settings put system min_refresh_rate 120", 8000u).exit_code == 0u);
        REQUIRE(adb_shell(
            L"cmd display set-user-preferred-display-mode 1920 1080 120 0 false", 10000u).exit_code == 0u);
        std::string active_120_line;
        const bool switched_120 = wait_active_display_hz("120.", active_120_line);
        INFO("active_120_line=" << active_120_line);
        REQUIRE(switched_120);

        REQUIRE(adb_shell(L"settings put system peak_refresh_rate 165", 8000u).exit_code == 0u);
        REQUIRE(adb_shell(L"settings put system min_refresh_rate 165", 8000u).exit_code == 0u);
        REQUIRE(adb_shell(
            L"cmd display set-user-preferred-display-mode 1920 1080 0 0 false", 10000u).exit_code == 0u);
        std::string active_165_line;
        const bool switched_165 = wait_active_display_hz("165.", active_165_line);
        INFO("active_165_line=" << active_165_line);
        REQUIRE(switched_165);

        REQUIRE(adb_shell(L"settings put system min_refresh_rate 60", 8000u).exit_code == 0u);
        REQUIRE(adb_shell(L"settings put system peak_refresh_rate 60", 8000u).exit_code == 0u);
        REQUIRE(adb_shell(
            L"cmd display set-user-preferred-display-mode 1920 1080 60 0 false", 10000u).exit_code == 0u);
        std::string active_60_line;
        const bool switched_60 = wait_active_display_hz("60.", active_60_line);
        INFO("active_60_line=" << active_60_line);
        REQUIRE(switched_60);

        // 2. Seamless runtime Portrait<->Landscape rotation WITHOUT VM reboot:
        //    1920x1080 -> 1080x1920 -> 1920x1080 with identical boot_id and surviving QivHalProbeApk PID.
        auto wait_presented_dims = [&](uint32_t want_w, uint32_t want_h, qiv::gfx::PublishedFrame& out_f) -> bool {
            for (int i = 0; i < 60; ++i) {
                out_f = presenter.latest();
                if (out_f.width == want_w && out_f.height == want_h) {
                    return true;
                }
                if ((i % 10) == 5) {
                    (void)adb_shell(L"input keyevent 224", 4000u);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            return false;
        };

        qiv::gfx::PublishedFrame f_land0{};
        REQUIRE(wait_presented_dims(1920u, 1080u, f_land0));

        // Deferred Minor #7: live rotate at 120 Hz (1920x1080 -> 1080x1920@120 -> 1920x1080@60)
        // confirming portrait 120 Hz mode activates and persists without reboot.
        for (const auto& cmd_args : qiv::app::build_live_rotate_adb_commands(1080u, 1920u, 120u, 420u)) {
            const auto r = run_adb_arg_vec(cmd_args, 10000u);
            INFO("rotate_cmd_out=" << r.output);
            REQUIRE(r.exit_code == 0u);
        }
        qiv::gfx::PublishedFrame f_port{};
        const bool got_port = wait_presented_dims(1080u, 1920u, f_port);
        std::string post_rot_diag;
        if (!got_port) {
            post_rot_diag = adb_shell(
                L"\"dumpsys display | grep -E 'mActiveSfDisplayMode|mUserPreferredMode|mDesiredDisplayModeSpecs|DisplayDeviceInfo' | head -n 16\"",
                8000u).output;
        }
        INFO("rotated_frame=" << f_port.width << "x" << f_port.height << "\npost_rot_diag=" << post_rot_diag);
        REQUIRE(got_port);
        std::string active_port_120_line;
        const bool port_at_120 = wait_active_display_hz("120.", active_port_120_line);
        INFO("active_port_120_line=" << active_port_120_line);
        REQUIRE(port_at_120);

        const std::string boot_id_port =
            trim_str(adb_shell(L"cat /proc/sys/kernel/random/boot_id", 5000u).output);
        const std::string probe_pid_port =
            trim_str(adb_shell(L"pidof com.qivplayer.halprobe", 5000u).output);
        REQUIRE(boot_id_port == boot_id_before);
        REQUIRE(probe_pid_port == probe_pid_before);

        for (const auto& cmd_args : qiv::app::build_live_rotate_adb_commands(1920u, 1080u, 60u, 320u)) {
            REQUIRE(run_adb_arg_vec(cmd_args, 10000u).exit_code == 0u);
        }
        qiv::gfx::PublishedFrame f_land1{};
        const bool got_land1 = wait_presented_dims(1920u, 1080u, f_land1);
        INFO("restored_frame=" << f_land1.width << "x" << f_land1.height);
        REQUIRE(got_land1);
        std::string active_land_60_line;
        const bool land_at_60 = wait_active_display_hz("60.", active_land_60_line);
        INFO("active_land_60_line=" << active_land_60_line);
        REQUIRE(land_at_60);
        REQUIRE(trim_str(adb_shell(L"cat /proc/sys/kernel/random/boot_id", 5000u).output) == boot_id_before);
        REQUIRE(trim_str(adb_shell(L"pidof com.qivplayer.halprobe", 5000u).output) == probe_pid_before);

        // 3. Dynamic host VBlank IDLE_CAP (target_refresh_hz = 15) guest ioctl verification.
        (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);
        publish_host_vblank(15u, true);
        const auto host_snap = devices->asg_device()->read_vblank_telemetry_snapshot();
        REQUIRE(host_snap.target_refresh_hz == 15u);
        REQUIRE((host_snap.flags & QIV_ASG_VBLANK_FLAG_IDLE_CAP) != 0u);
        REQUIRE(host_snap.host_vblank_count > vb1_count);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode vblank_only",
            20000u).exit_code == 0u);
        std::string vb2_log;
        for (int i = 0; i < 30; ++i) {
            vb2_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
            if (vb2_log.find("QIV_HAL_PROBE_VBLANK ") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        INFO("vb2_log=\n" << vb2_log);
        const size_t vb2_pos = vb2_log.find("QIV_HAL_PROBE_VBLANK ");
        REQUIRE(vb2_pos != std::string::npos);
        const std::string_view vb2_line = std::string_view(vb2_log).substr(vb2_pos);
        uint64_t vb2_flags = 0ULL;
        uint64_t vb2_count = 0ULL;
        uint64_t vb2_target = 0ULL;
        REQUIRE(vb2_line.find("rc=0 ") != std::string_view::npos);
        REQUIRE(parse_kv_u64(vb2_line, "flags=", vb2_flags));
        REQUIRE(parse_kv_u64(vb2_line, "count=", vb2_count));
        REQUIRE(parse_kv_u64(vb2_line, "target_hz=", vb2_target));
        REQUIRE((vb2_flags & QIV_ASG_VBLANK_FLAG_VALID) != 0ULL);
        REQUIRE((vb2_flags & QIV_ASG_VBLANK_FLAG_IDLE_CAP) != 0ULL);
        REQUIRE(vb2_target == 15ULL);
        REQUIRE(vb2_count > vb1_count);

        // 7. Invariants: SELinux Enforcing, 0 QivPlayer AVCs, < 1.0% idle CPU, 0 HLT, 0 readbacks, stop < 1000 ms.
        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_thermal|hal_power|hal_graphics_composer|surfaceflinger|thermalservice' || true\"",
            10000u).output);
        INFO("p7b4_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" disconnect " + serial_id, 4000u);
        const double idle_cpu = measure_settled_idle_cpu_pct();
        INFO("p7b4_idle_cpu_pct=" << idle_cpu);
        REQUIRE(idle_cpu < 1.0);
        REQUIRE(angle->cpu_readback_count() == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        const auto stop_t0 = std::chrono::steady_clock::now();
        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        devices->stop();
        const double stop_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
        INFO("p7b4_stop_ms=" << stop_ms);
        REQUIRE(stop_ms < 1000.0);

        std::printf(
            "[Phase 7B.4 Display/Thermal/Power Gate] modes=60/90/120/144+rot live_rot=1920x1080->1080x1920->1920x1080 "
            "pid_survived=%s headroom=%.3f adpf_cycles=%llu vblank_idle_hz=%llu cores=%zu "
            "idle=%.3f%% stop_ms=%.1f avcs=0 readbacks=0 hlt=0\n",
            probe_pid_before.c_str(), headroom, static_cast<unsigned long long>(adpf_cycles),
            static_cast<unsigned long long>(vb2_target), distinct_cores.size(), idle_cpu, stop_ms);
    }

    // --- Part B: Opted-In S3.6 adreno_740 SoC Metadata Boot ---
    {
        constexpr uint16_t kAdbPort = 15727u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25427u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_adreno740.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        qiv::app::InstanceConfig cfg{};
        cfg.id = "p7b4_adreno740";
        cfg.name = "Phase 7B.4 Adreno 740 Opt-In";
        cfg.profile = qiv::app::AndroidProfile::Low;
        cfg.vcpu_count = 2u;
        cfg.ram_mb = 2048u;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.dpi = 320u;
        cfg.refresh_hz = 60u;
        cfg.max_fps = 60u;
        cfg.adb_port = kAdbPort;
        qiv::app::apply_baseline_identity(cfg);
        cfg.identity_overrides_enabled = true;
        const auto* gpu_p = qiv::app::find_gpu_model_preset("adreno_740");
        REQUIRE(gpu_p != nullptr);
        cfg.gpu_preset_id = gpu_p->id;
        cfg.gpu_vendor = gpu_p->vendor;
        cfg.gpu_renderer = gpu_p->renderer;
        qiv::app::normalize_instance_identity(cfg);

        auto plan_res = qiv::app::build_android_launch_plan(stage_dir, bzimage, cfg, temp_userdata);
        INFO("adreno740_plan_err=" << (plan_res.has_value() ? std::string() : plan_res.error()));
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;
        REQUIRE(plan.cmdline.find("androidboot.qiv_board_platform=kalama") != std::string::npos);
        REQUIRE(plan.cmdline.find("androidboot.qiv_soc_manufacturer=Qualcomm") != std::string::npos);
        REQUIRE(plan.cmdline.find("androidboot.qiv_soc_model=SM8550") != std::string::npos);

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.4 SoC Opt-In Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, temp_angle_cache);
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_session_factory = angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);

        PrivateAdbServerGuard adb_guard{adb_exe, kPrivateAdbServerPort, serial_id};
        VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
        devices->start();
        vm->start();

        const bool bc_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B4_SOC_BC",
            adb_exe, serial_id, std::chrono::seconds(120), kPrivateAdbServerPort);
        REQUIRE(bc_ok);

        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        std::string adb_diag;
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 15000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const std::string plat = trim_str(adb_shell(L"getprop ro.board.platform", 5000u).output);
        const std::string mfr = trim_str(adb_shell(L"getprop ro.soc.manufacturer", 5000u).output);
        const std::string model = trim_str(adb_shell(L"getprop ro.soc.model", 5000u).output);
        const std::string fp = trim_str(adb_shell(L"getprop ro.build.fingerprint", 5000u).output);
        INFO("optin plat=" << plat << " mfr=" << mfr << " model=" << model << " fp=" << fp);
        REQUIRE(plat == "kalama");
        REQUIRE(mfr == "Qualcomm");
        REQUIRE(model == "SM8550");
        REQUIRE(fp.find("qivplayer") != std::string::npos);

        REQUIRE(angle->cpu_readback_count() == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        devices->stop();

        std::printf(
            "[Phase 7B.4 S3.6 Opt-In SoC Gate] platform=%s soc_mfr=%s soc_model=%s fp_authentic=1\n",
            plat.c_str(), mfr.c_str(), model.c_str());
    }
}

TEST_CASE(
    "Phase 7B.5: Paravirtual Hardware Codec2 (1080p60 decode, 1080p30 encode, zero readback, SIGKILL leak-free, SW fallback)",
    "[phase7b][hw][hwvideo]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto video_apk = stage_dir / "qiv_video_test.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs debug QivVideoTestApk on userdebug image");
    }

    if (!std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(stage_dir / "vendor.erofs.img") ||
        !std::filesystem::exists(stage_dir / "userdata.ext4.img") ||
        !std::filesystem::exists(bzimage) ||
        !std::filesystem::exists(video_apk) ||
        adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged Phase 7B.5 AOSP 16 images, qiv_video_test.apk, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.5 staged artifacts under " + stage_dir.string());
    }

    TempDir tmp("qiv_phase7b_hwvideo");
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";

    // --- Part A: Hardware Codec2 via /dev/qiv_video + MfD3D11VideoBackend ---
    {
        constexpr uint16_t kAdbPort = 15728u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25428u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_hw.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.5 Hardware Codec2 Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, temp_angle_cache);
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        LUID adapter_luid{};
        REQUIRE(angle->get_adapter_luid(adapter_luid));
        auto video_be_res = qiv::gfx::MfD3D11VideoBackend::create(
            angle.get(), adapter_luid);
        if (!video_be_res.has_value()) {
            if (!strict_gate) {
                SKIP("Host D3D11/Media Foundation hardware video backend unavailable: " + video_be_res.error());
            }
            FAIL("Host MfD3D11VideoBackend::create failed: " + video_be_res.error());
        }
        auto video_backend = std::move(*video_be_res);
        const uint32_t host_mask = video_backend->supported_codecs_mask();
        INFO("host_video_codecs_mask=0x" << std::hex << host_mask);
        REQUIRE((host_mask & QIV_VIDEO_CODEC_AVC_DEC) != 0u);
        REQUIRE((host_mask & QIV_VIDEO_CODEC_AVC_ENC) != 0u);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.enable_video = true;
        dcfg.video_backend = video_backend.get();
        dcfg.asg_session_factory = angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->video_device() != nullptr);
        REQUIRE(devices->video_device()->supported_codecs_mask() == host_mask);

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
        devices->start();
        vm->start();

        const bool boot_completed = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B5_HW_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!boot_completed) {
            std::lock_guard lock(serial_mu);
            const size_t tail = serial_log.size() > 2048u ? (serial_log.size() - 2048u) : 0u;
            INFO("serial_tail=" << serial_log.substr(tail));
        }
        REQUIRE(boot_completed);

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        if (trim_str(adb_shell(L"getprop ro.build.type", 5000u).output) == "user") {
            SKIP("not run: needs debug QivVideoTestApk on userdebug image");
        }

        // 1. Verify /dev/qiv_video permissions (0660 mediacodec:mediacodec) & SELinux label,
        //    AIDL IComponentStore/default live, and QivVideoTestApk absent from /system/app.
        const auto dev_stat = adb_shell(
            L"\"stat -c '%a %U %G' /dev/qiv_video && ls -Z /dev/qiv_video\"", 5000u);
        INFO("dev_qiv_video_stat=" << dev_stat.output);
        REQUIRE(dev_stat.exit_code == 0u);
        REQUIRE(dev_stat.output.find("660 mediacodec mediacodec") != std::string::npos);
        REQUIRE(dev_stat.output.find("u:object_r:qiv_video_device:s0") != std::string::npos);

        const auto svc_chk = adb_shell(
            L"service check android.hardware.media.c2.IComponentStore/default", 5000u);
        INFO("c2_service_check=" << svc_chk.output);
        REQUIRE(svc_chk.output.find("found") != std::string::npos);
        REQUIRE(svc_chk.output.find("not found") == std::string::npos);

        const auto pre_pkg = adb_shell(L"pm path com.qivplayer.videotest", 5000u);
        REQUIRE(pre_pkg.output.find("/system/app/QivVideoTestApk") == std::string::npos);

        // Install staged QivVideoTestApk.
        const auto inst = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + video_apk.wstring() + L"\"", 30000u);
        INFO("install_video_apk=" << inst.output);
        REQUIRE(inst.exit_code == 0u);
        REQUIRE(inst.output.find("Success") != std::string::npos);

        auto wait_for_video_log = [&](std::string_view needle, int max_polls) -> std::string {
            std::string log_out;
            for (int i = 0; i < max_polls; ++i) {
                log_out = run_proc(
                    adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QIV_VIDEO_TEST:V QivC2Store:V QivC2Decoder:V QivC2Encoder:V",
                    5000u).output;
                if (log_out.find(needle) != std::string::npos ||
                    log_out.find("QIV_VIDEO_TEST: FAIL") != std::string::npos) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            return log_out;
        };

        // 2. Mode=list: verify c2.qiv.* codecs registered ahead of c2.android.* matching host_mask.
        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.videotest/.MainActivity --es mode list", 15000u).exit_code == 0u);
        const std::string list_log = wait_for_video_log("CODECS ", 30);
        INFO("video_list_log=" << list_log);
        REQUIRE(list_log.find("QIV_VIDEO_TEST: FAIL") == std::string::npos);
        REQUIRE(list_log.find("default_avc_dec=c2.qiv.avc.decoder") != std::string::npos);
        REQUIRE(list_log.find("default_avc_enc=c2.qiv.avc.encoder") != std::string::npos);
        if ((host_mask & QIV_VIDEO_CODEC_HEVC_DEC) != 0u) {
            REQUIRE(list_log.find("default_hevc_dec=c2.qiv.hevc.decoder") != std::string::npos);
        }
        if ((host_mask & QIV_VIDEO_CODEC_VP9_DEC) != 0u) {
            REQUIRE(list_log.find("default_vp9_dec=c2.qiv.vp9.decoder") != std::string::npos);
        }
        if ((host_mask & QIV_VIDEO_CODEC_AV1_DEC) != 0u) {
            REQUIRE(list_log.find("default_av1_dec=c2.qiv.av1.decoder") != std::string::npos);
        }
        if ((host_mask & QIV_VIDEO_CODEC_HEVC_ENC) != 0u) {
            REQUIRE(list_log.find("default_hevc_enc=c2.qiv.hevc.encoder") != std::string::npos);
        }
        REQUIRE(list_log.find("c2.qiv.avc.decoder(hw=true,vendor=true") != std::string::npos);

        // 3. Mode=encode_decode: 1080p30 H.264 HW encode + 1080p60 H.264/HEVC/VP9 HW decode, 0 readbacks!
        (void)adb_shell(L"am force-stop com.qivplayer.videotest", 5000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        const auto ed_start = adb_shell(
            L"am start -W -n com.qivplayer.videotest/.MainActivity "
            L"--es mode encode_decode --es codec all --ei width 1920 --ei height 1080 --ei frames 60",
            20000u);
        INFO("ed_start_out=" << ed_start.output);
        REQUIRE(ed_start.exit_code == 0u);
        const std::string ed_log = wait_for_video_log("ENCODE_DECODE_PASS", 25);
        std::string ed_diag;
        if (ed_log.find("ENCODE_DECODE_PASS") == std::string::npos) {
            ed_diag = "host_live_sessions=" + std::to_string(devices->video_device()->live_sessions()) +
                      " host_rejected=" + std::to_string(devices->video_device()->rejected_requests()) + "\n";
            ed_diag += "=== FILTERED LOGCAT ===\n" +
                       adb_shell(
                           L"\"logcat -d | grep -iE 'videotest|QIV_VIDEO|QivC2|CCodec|MediaCodec|InputSurface|Codec2|DEBUG|Fatal|AndroidRuntime|c2\\.qiv|crash' | head -n 120 || true\"",
                           10000u).output;
            ed_diag += "\n=== PS ===\n" +
                       adb_shell(L"\"ps -A | grep -E 'videotest|c2-service|mediaserver|mediaswcodec' || true\"", 5000u).output;
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 5000u);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            (void)connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl);
            ed_diag += "\n=== DMESG ===\n" + adb_shell(
                L"\"dmesg | grep -E 'qiv_video|avc: denied|seccomp|c2-service|segfault|trap' | tail -n 60\"",
                5000u).output;
        }
        INFO("video_encode_decode_log=" << ed_log);
        INFO("video_encode_decode_diag=" << ed_diag);
        REQUIRE(ed_log.find("QIV_VIDEO_TEST: FAIL") == std::string::npos);
        REQUIRE(ed_log.find("ENCODE_DECODE_PASS") != std::string::npos);
        REQUIRE(ed_log.find("ENCODE_OK codec=c2.qiv.avc.encoder size=1920x1080") != std::string::npos);
        REQUIRE(ed_log.find("DECODE_SURFACE_OK codec=c2.qiv.avc.decoder size=1920x1080") != std::string::npos);
        // Review Fix #10: verify measured 1080p throughput (>= 30 fps encode, >= 60 fps decode) & non-black pixels.
        auto extract_fps_after = [&](std::string_view marker) -> double {
            const size_t pos = ed_log.find(marker);
            if (pos == std::string::npos) {
                return 0.0;
            }
            const size_t fps_pos = ed_log.find("fps=", pos);
            if (fps_pos == std::string::npos) {
                return 0.0;
            }
            return std::strtod(ed_log.c_str() + fps_pos + 4u, nullptr);
        };
        const double avc_enc_fps = extract_fps_after("ENCODE_OK codec=c2.qiv.avc.encoder size=1920x1080");
        const double avc_dec_fps = extract_fps_after("DECODE_SURFACE_OK codec=c2.qiv.avc.decoder size=1920x1080");
        INFO("measured avc_enc_fps=" << avc_enc_fps << " avc_dec_fps=" << avc_dec_fps);
        CHECK(avc_enc_fps >= 30.0);
        CHECK(avc_dec_fps >= 60.0);
        REQUIRE(ed_log.find("nonzero_px=0") == std::string::npos);
        if ((host_mask & QIV_VIDEO_CODEC_HEVC_DEC) != 0u) {
            REQUIRE(ed_log.find("DECODE_SURFACE_OK codec=c2.qiv.hevc.decoder") != std::string::npos);
        }
        if ((host_mask & QIV_VIDEO_CODEC_VP9_DEC) != 0u) {
            REQUIRE(ed_log.find("DECODE_SURFACE_OK codec=c2.qiv.vp9.decoder") != std::string::npos);
        }
        REQUIRE(angle->cpu_readback_count() == 0ULL);

        // 4. SIGKILL leak-freedom test: kill -9 app AND kill -9 android.hardware.media.c2-service.qiv!
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto launch_hold_and_wait = [&]() -> std::string {
            (void)adb_shell(L"am force-stop com.qivplayer.videotest", 5000u);
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
            REQUIRE(adb_shell(
                L"am start -W -n com.qivplayer.videotest/.MainActivity "
                L"--es mode stress_hold --ei width 1280 --ei height 720",
                15000u).exit_code == 0u);
            const std::string hold_log = wait_for_video_log("HOLDING pid=", 60);
            INFO("hold_log=" << hold_log);
            REQUIRE(hold_log.find("HOLDING pid=") != std::string::npos);
            return trim_str(adb_shell(L"pidof com.qivplayer.videotest", 5000u).output);
        };

        // 4a. kill -9 app process -> sessions must release to 0 cleanly.
        const std::string app_pid = launch_hold_and_wait();
        REQUIRE_FALSE(app_pid.empty());
        REQUIRE(devices->video_device()->live_sessions() >= 1u);
        const std::wstring wapp_pid(app_pid.begin(), app_pid.end());
        (void)adb_shell(L"kill -9 " + wapp_pid, 5000u);
        bool app_reclaimed = false;
        for (int i = 0; i < 40; ++i) {
            if (devices->video_device()->live_sessions() == 0u &&
                devices->video_device()->live_surfaces() == 0u) {
                app_reclaimed = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        INFO("after app kill -9: sessions=" << devices->video_device()->live_sessions()
             << " surfaces=" << devices->video_device()->live_surfaces());
        REQUIRE(app_reclaimed);

        // 4b. kill -9 android.hardware.media.c2-service.qiv -> kernel qiv_video_release() must drop
        //     live_sessions == 0 and live_surfaces == 0 within <= 500 ms!
        (void)launch_hold_and_wait();
        REQUIRE(devices->video_device()->live_sessions() >= 1u);
        const std::string hal_pid_before = trim_str(
            adb_shell(L"pidof android.hardware.media.c2-service.qiv", 5000u).output);
        REQUIRE_FALSE(hal_pid_before.empty());
        const std::wstring whal_pid(hal_pid_before.begin(), hal_pid_before.end());
        const auto kill_t0 = std::chrono::steady_clock::now();
        (void)adb_shell(L"kill -9 " + whal_pid, 5000u);
        bool hal_reclaimed = false;
        double reclaim_ms = 0.0;
        for (int i = 0; i < 200; ++i) {
            if (devices->video_device()->live_sessions() == 0u &&
                devices->video_device()->live_surfaces() == 0u) {
                reclaim_ms = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - kill_t0)
                                 .count();
                hal_reclaimed = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        INFO("after mediacodec kill -9: reclaimed=" << hal_reclaimed
             << " reclaim_ms=" << reclaim_ms
             << " sessions=" << devices->video_device()->live_sessions()
             << " surfaces=" << devices->video_device()->live_surfaces());
        REQUIRE(hal_reclaimed);
        REQUIRE(reclaim_ms <= 500.0);

        // Confirm init respawns android.hardware.media.c2-service.qiv cleanly and a fresh decode succeeds!
        std::string hal_pid_after;
        for (int i = 0; i < 40; ++i) {
            hal_pid_after = trim_str(
                adb_shell(L"pidof android.hardware.media.c2-service.qiv", 5000u).output);
            if (!hal_pid_after.empty() && hal_pid_after != hal_pid_before) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        REQUIRE_FALSE(hal_pid_after.empty());
        REQUIRE(hal_pid_after != hal_pid_before);

        (void)adb_shell(L"am force-stop com.qivplayer.videotest", 5000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.videotest/.MainActivity "
            L"--es mode encode_decode --es codec avc --ei width 1280 --ei height 720 --ei frames 15",
            20000u).exit_code == 0u);
        const std::string rec_log = wait_for_video_log("ENCODE_DECODE_PASS", 60);
        INFO("recovery_log=" << rec_log);
        REQUIRE(rec_log.find("ENCODE_DECODE_PASS") != std::string::npos);
        (void)adb_shell(L"am force-stop com.qivplayer.videotest", 5000u);

        // 5. Core runtime invariants: SELinux Enforcing, 0 AVCs, 0 seccomp kills, <1% idle CPU, 0 HLT.
        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|mediacodec|mediaswcodec|mediaserver|hal_graphics' || true\"",
            10000u).output);
        INFO("hwvideo_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);
        const std::string seccomp_kills = trim_str(adb_shell(
            L"\"dmesg | grep -i 'seccomp' | grep -i 'c2-service' || true\"", 5000u).output);
        INFO("hwvideo_seccomp=" << seccomp_kills);
        REQUIRE(seccomp_kills.empty());

        (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
        const double idle_cpu = measure_settled_idle_cpu_pct();
        INFO("hwvideo_idle_cpu_pct=" << idle_cpu);
        REQUIRE(idle_cpu < 1.0);
        REQUIRE(angle->cpu_readback_count() == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        const auto stop_t0 = std::chrono::steady_clock::now();
        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        devices->stop();
        const double stop_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - stop_t0)
                                   .count();
        REQUIRE(stop_ms < 1000.0);
        REQUIRE(devices->video_device()->live_sessions() == 0u);
        REQUIRE(devices->video_device()->live_surfaces() == 0u);

        std::printf(
            "[Phase 7B.5 HW Video Gate] mask=0x%x 1080p_enc_dec=PASS sigkill_reclaim_ms=%.1f "
            "idle_cpu=%.3f%% avcs=0 readbacks=0 hlt=0 stop_ms=%.1f\n",
            host_mask, reclaim_ms, idle_cpu, stop_ms);
    }

    // --- Part B: Software Fallback (enable_video = true, video_backend = nullptr -> mask == 0,
    //     matching main.cpp --gfx-backend software -> QivC2Store lists 0 codecs -> c2.android.* fallback) ---
    {
        constexpr uint16_t kAdbPort = 15729u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25429u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_sw.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.5 SW Video Fallback Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        auto angle_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &presenter, {}, temp_angle_cache);
        REQUIRE(angle_res.has_value());
        auto angle = std::move(*angle_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.enable_video = true;
        dcfg.video_backend = nullptr;
        dcfg.asg_session_factory = angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->video_device() != nullptr);
        REQUIRE(devices->video_device()->supported_codecs_mask() == 0u);

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        VmTeardownGuard teardown_guard{vm.get(), devices.get(), true};
        devices->start();
        vm->start();

        const bool boot_completed = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B5_SW_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort);
        REQUIRE(boot_completed);

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const auto inst = run_proc(
            adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + video_apk.wstring() + L"\"", 30000u);
        REQUIRE(inst.exit_code == 0u);
        REQUIRE(inst.output.find("Success") != std::string::npos);

        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.videotest/.MainActivity --es mode sw_fallback",
            15000u).exit_code == 0u);

        std::string sw_log;
        for (int i = 0; i < 60; ++i) {
            sw_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QIV_VIDEO_TEST:V QivC2Store:V",
                5000u).output;
            if (sw_log.find("SW_FALLBACK_PASS") != std::string::npos ||
                sw_log.find("QIV_VIDEO_TEST: FAIL") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        INFO("sw_fallback_log=" << sw_log);
        REQUIRE(sw_log.find("QIV_VIDEO_TEST: FAIL") == std::string::npos);
        REQUIRE(sw_log.find("SW_FALLBACK_PASS") != std::string::npos);
        REQUIRE(sw_log.find("dec=c2.android.avc.decoder") != std::string::npos);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | grep -E 'qiv_|mediacodec|mediaswcodec' || true\"",
            10000u).output);
        INFO("sw_fallback_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        devices->stop();

        std::printf("[Phase 7B.5 SW Video Fallback Gate] c2.android.avc.decoder=PASS avcs=0 hlt=0\n");
    }
}

TEST_CASE(
    "Phase 7B.6A: Sandboxed qiv_gpu_worker.exe, Vulkan 1.3 sku_vk13, real sync_file fences, AIDL IMemtrack, TRIM, live crash recovery, and ZSTD ZRAM",
    "[phase7b][hw][gpu_proc]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto vk3d_apk = stage_dir / "qiv_vk3d_x86_64.apk";
    const auto probe_apk = stage_dir / "qiv_hal_probe.apk";
    const auto video_apk = stage_dir / "qiv_video_test.apk";
    const auto deqp_apk = stage_dir.parent_path() / "deqp" / "com.drawelements.deqp.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    if (adb_exe.empty() || !std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(bzimage) || !std::filesystem::exists(vk3d_apk) ||
        !std::filesystem::exists(probe_apk) || !std::filesystem::exists(video_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 Phase 7B.6A candidate artifacts or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.6A staged artifacts under " + stage_dir.string());
    }

    TempDir tmp("qiv_phase7b6a_gpu_proc_hw");
    const auto temp_shader_cache = tmp.path / "worker_shader_cache";

    auto get_compressed_bytes = [](const std::filesystem::path& p) -> uint64_t {
        DWORD hi = 0u;
        const DWORD lo = GetCompressedFileSizeW(p.c_str(), &hi);
        REQUIRE((lo != INVALID_FILE_SIZE || GetLastError() == NO_ERROR));
        return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
    };

    // --- Part A: Full sandboxed qiv_gpu_worker.exe + Vulkan 1.3 + IMemtrack + sync_file + TRIM + HW video + crash recovery ---
    std::string lz4_zram_algo;
    std::string lz4_zram_mm_stat;
    {
        constexpr uint16_t kAdbPort = 15730u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25430u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_7b6a.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.6A GPU Worker + Vulkan 1.3 Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = true;
        gcfg.enable_sandbox = true;

        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        INFO((sup_res.has_value() ? std::string("OK") : sup_res.error()));
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);

        // 1. Verify Low-IL sandbox + Vulkan 1.3 capability inside qiv_gpu_worker.exe.
        REQUIRE(supervisor->worker_integrity_rid() == SECURITY_MANDATORY_LOW_RID);
        REQUIRE(supervisor->vulkan_active());
        REQUIRE(supervisor->guest_vk_api_version() >= qiv::gfx::kVkApiVersion1_3);

        auto video_res = qiv::gfx::MfD3D11VideoBackend::create(supervisor.get(), sc_res->adapter_info().luid);
        INFO((video_res.has_value() ? std::string("OK") : video_res.error()));
        REQUIRE(video_res.has_value());
        auto video_backend = std::move(*video_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(
            vcfg.cmdline, supervisor->vulkan_active(), supervisor->guest_vk_api_version());
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.enable_video = true;
        dcfg.video_backend = video_backend.get();
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->asg_device() != nullptr);
        supervisor->attach_asg_device(devices->asg_device());

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        struct WorkerCleanupGuard {
            qiv::vmm::Vm* vm = nullptr;
            qiv::devices::DeviceSet* devices = nullptr;
            qiv::gpu_worker::GpuWorkerSupervisor* sup = nullptr;
            bool active = true;
            ~WorkerCleanupGuard() {
                if (!active) {
                    return;
                }
                if (vm != nullptr) {
                    vm->request_stop();
                    vm->join();
                }
                if (sup != nullptr) {
                    sup->attach_asg_device(nullptr);
                }
                if (devices != nullptr) {
                    devices->stop();
                }
                if (sup != nullptr) {
                    sup->shutdown();
                }
            }
        } cleanup_guard{vm.get(), devices.get(), supervisor.get(), true};

        devices->start();
        vm->start();

        const bool boot_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B6A_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!boot_ok) {
            std::lock_guard lock(serial_mu);
            INFO("gpu_proc_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(boot_ok);

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        // 2. Honest Vulkan 1.3 SKU feature + AIDL IMemtrack service online + SELinux Enforcing.
        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const std::string features = adb_shell(L"pm list features", 10000u).output;
        INFO("vk_features_check=" << features);
        REQUIRE(features.find("feature:android.hardware.vulkan.version=4206592") != std::string::npos);

        const auto mt_svc = adb_shell(L"service check android.hardware.memtrack.IMemtrack/default", 5000u);
        INFO("memtrack_svc=" << mt_svc.output);
        REQUIRE(mt_svc.output.find("found") != std::string::npos);
        REQUIRE(mt_svc.output.find("not found") == std::string::npos);
        const std::string mt_pid = trim_str(adb_shell(L"pidof android.hardware.memtrack-service.qiv", 5000u).output);
        INFO("memtrack_pid=" << mt_pid);
        REQUIRE_FALSE(mt_pid.empty());

        // 3. Install test APKs (QivHalProbeApk, QivVk3DTestApk, QivVideoTestApk) and verify untrusted_app memtrack EACCES.
        for (const auto& apk : {probe_apk, vk3d_apk, video_apk}) {
            const auto inst = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + apk.wstring() + L"\"", 30000u);
            INFO("install " << apk.filename().string() << ": " << inst.output);
            REQUIRE(inst.exit_code == 0u);
            REQUIRE(inst.output.find("Success") != std::string::npos);
        }

        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode memtrack_denied",
            15000u).exit_code == 0u);
        std::string mt_probe_log;
        for (int i = 0; i < 30; ++i) {
            mt_probe_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
            if (mt_probe_log.find("QIV_HAL_PROBE_MEMTRACK_DENIED") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        INFO("memtrack_denied_log=" << mt_probe_log);
        REQUIRE(mt_probe_log.find("QIV_HAL_PROBE_MEMTRACK_DENIED open_errno=0 ioctl_rc=-1 ioctl_errno=13") !=
                std::string::npos);
        (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);

        // 4. dEQP-VK.info.device_mandatory_features PASS on Vulkan 1.3 (if staged).
        bool deqp_mf_passed = false;
        if (std::filesystem::exists(deqp_apk)) {
            const auto deqp_inst = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + deqp_apk.wstring() + L"\"", 45000u);
            INFO("deqp_install=" << deqp_inst.output);
            REQUIRE(deqp_inst.exit_code == 0u);
            (void)adb_shell(L"appops set com.drawelements.deqp MANAGE_EXTERNAL_STORAGE allow", 5000u);
            (void)adb_shell(L"rm -f /sdcard/Download/deqp-7b6a-mf.qpa", 5000u);
            (void)adb_shell(
                L"am start -W -n com.drawelements.deqp/android.app.NativeActivity "
                L"-e cmdLine \"'deqp --deqp-case=dEQP-VK.info.device_mandatory_features --deqp-log-filename=/sdcard/Download/deqp-7b6a-mf.qpa'\"",
                20000u);
            std::string qpa;
            for (int i = 0; i < 60; ++i) {
                qpa = adb_shell(L"cat /sdcard/Download/deqp-7b6a-mf.qpa 2>/dev/null || true", 5000u).output;
                if (qpa.find("#endTestCaseResult") != std::string::npos ||
                    qpa.find("#endSession") != std::string::npos) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            INFO("deqp_mf_qpa=" << qpa.substr(0, std::min<size_t>(qpa.size(), 2000u)));
            REQUIRE(qpa.find("CasePath=\"dEQP-VK.info.device_mandatory_features\"") != std::string::npos);
            REQUIRE(qpa.find("#endTestCaseResult") != std::string::npos);
            REQUIRE(qpa.find("<Result StatusCode=\"Pass\">") != std::string::npos);
            deqp_mf_passed = true;
            (void)adb_shell(L"am force-stop com.drawelements.deqp", 5000u);
        }

        // 5. Per-UID VkDevice isolation + live Vulkan rendering + IMemtrack reporting (active > 0 -> force-stop == 0).
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 20000u).exit_code == 0u);
        std::string vk3d_log;
        for (int i = 0; i < 60; ++i) {
            vk3d_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivVk3DTest:V", 5000u).output;
            if (vk3d_log.find("QIV_VK3D_READY") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        INFO("vk3d_log=" << vk3d_log);
        REQUIRE(vk3d_log.find("QIV_VK3D_READY") != std::string::npos);
        REQUIRE(vk3d_log.find("QIV_VK3D_COMPUTE_OK") != std::string::npos);
        REQUIRE(vk3d_log.find("QIV_VK3D_CAPS api=1.3") != std::string::npos);

        // Query UID of com.qivplayer.vk3dtest and verify per-UID VkDevice + non-zero IMemtrack GPU bytes.
        const std::string vk3d_uid_str = trim_str(adb_shell(
            L"\"dumpsys package com.qivplayer.vk3dtest | grep -m1 'appId=' | sed 's/.*appId=//;s/[^0-9].*//'\"",
            5000u).output);
        const uint32_t vk3d_uid = vk3d_uid_str.empty() ? 0u : static_cast<uint32_t>(std::strtoul(vk3d_uid_str.c_str(), nullptr, 10));
        INFO("vk3d_uid=" << vk3d_uid);
        REQUIRE(vk3d_uid >= 10000u);
        uint64_t active_gl_b = 0ULL;
        uint64_t active_gfx_b = 0ULL;
        REQUIRE(supervisor->on_query_memtrack(vk3d_uid, active_gl_b, active_gfx_b));
        const auto tel_vk_active = supervisor->telemetry_snapshot();
        INFO("vk3d active memtrack gl=" << active_gl_b << " gfx=" << active_gfx_b
             << " vk_uid_devices=" << tel_vk_active.vk_active_uid_devices);
        REQUIRE(tel_vk_active.vk_active_uid_devices >= 1u);
        REQUIRE((active_gl_b + active_gfx_b) > 0ULL);

        const std::string meminfo_vk3d = adb_shell(L"dumpsys meminfo com.qivplayer.vk3dtest", 8000u).output;
        INFO("dumpsys_meminfo_vk3d_head=" << meminfo_vk3d.substr(0, std::min<size_t>(meminfo_vk3d.size(), 1500u)));
        REQUIRE(meminfo_vk3d.find("com.qivplayer.vk3dtest") != std::string::npos);

        // Force-stop com.qivplayer.vk3dtest and verify its tracked GPU bytes drop back to 0.
        (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 5000u);
        uint64_t post_stop_gl = 1ULL;
        uint64_t post_stop_gfx = 1ULL;
        for (int i = 0; i < 30; ++i) {
            if (supervisor->on_query_memtrack(vk3d_uid, post_stop_gl, post_stop_gfx) &&
                post_stop_gl == 0ULL && post_stop_gfx == 0ULL) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        INFO("vk3d post-stop memtrack gl=" << post_stop_gl << " gfx=" << post_stop_gfx);
        REQUIRE(post_stop_gl == 0ULL);
        REQUIRE(post_stop_gfx == 0ULL);

        // 6. Real sync_file fences: 0 "Invalid present fence" lines in SurfaceFlinger logcat!
        const std::string sf_bad_fences = trim_str(adb_shell(
            L"\"logcat -d -s SurfaceFlinger | grep -i 'Invalid present fence' || true\"", 8000u).output);
        INFO("sf_invalid_present_fences=" << sf_bad_fences);
        REQUIRE(sf_bad_fences.empty());

        // 7. Cross-process Phase 7B.5 HW Video regression via IVideoColorBufferImporter -> qiv_gpu_worker.exe!
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.videotest/.MainActivity "
            L"--es mode encode_decode --es codec avc --ei width 1280 --ei height 720 --ei frames 15",
            20000u).exit_code == 0u);
        std::string vid_log;
        for (int i = 0; i < 40; ++i) {
            vid_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QIV_VIDEO_TEST:V", 5000u).output;
            if (vid_log.find("ENCODE_DECODE_PASS") != std::string::npos ||
                vid_log.find("QIV_VIDEO_TEST: FAIL") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        INFO("gpu_proc_video_log=" << vid_log);
        REQUIRE(vid_log.find("QIV_VIDEO_TEST: FAIL") == std::string::npos);
        REQUIRE(vid_log.find("ENCODE_DECODE_PASS") != std::string::npos);
        (void)adb_shell(L"am force-stop com.qivplayer.videotest", 5000u);

        // 8. Root for TRIM + dmesg AVC + ZRAM LZ4 benchmark checks.
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        // Capture LZ4 ZRAM stats before TRIM.
        lz4_zram_algo = trim_str(adb_shell(L"cat /sys/block/zram0/comp_algorithm", 5000u).output);
        lz4_zram_mm_stat = trim_str(adb_shell(L"cat /sys/block/zram0/mm_stat", 5000u).output);
        INFO("lz4_zram_algo=" << lz4_zram_algo << " mm_stat=" << lz4_zram_mm_stat);
        REQUIRE(lz4_zram_algo.find("[lz4]") != std::string::npos);

        // qiv_blk TRIM shrink: write 64 MiB non-zero file, sync, delete, fstrim /data, verify >= 32 MiB NTFS reclaim.
        REQUIRE(adb_shell(
            L"\"dd if=/dev/urandom of=/data/local/tmp/trim_probe.bin bs=1048576 count=64 2>/dev/null && sync\"",
            30000u).exit_code == 0u);
        const uint64_t userdata_before_trim = get_compressed_bytes(temp_userdata);
        REQUIRE(adb_shell(
            L"\"rm -f /data/local/tmp/trim_probe.bin && sync && sm fstrim\"",
            30000u).exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const uint64_t userdata_after_trim = get_compressed_bytes(temp_userdata);
        INFO("userdata_before_trim=" << userdata_before_trim << " userdata_after_trim=" << userdata_after_trim);
        REQUIRE(userdata_after_trim + (32ULL << 20) <= userdata_before_trim);

        // 9. Live GPU worker crash recovery without VM reboot!
        const std::string boot_id_before = trim_str(adb_shell(L"cat /proc/sys/kernel/random/boot_id", 5000u).output);
        REQUIRE_FALSE(boot_id_before.empty());
        const uint64_t frames_post_crash_base = presenter.presented_frame_count();
        const DWORD pid_before_crash = supervisor->worker_pid();
        REQUIRE(pid_before_crash != 0u);
        REQUIRE(supervisor->terminate_worker_for_test());
        bool worker_restarted = false;
        for (int i = 0; i < 60; ++i) {
            if (supervisor->restart_count() == 1u &&
                supervisor->worker_pid() != 0u &&
                supervisor->worker_pid() != pid_before_crash) {
                worker_restarted = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        INFO("restart_count=" << supervisor->restart_count()
             << " pid_before=" << pid_before_crash
             << " pid_after=" << supervisor->worker_pid());
        REQUIRE(worker_restarted);
        REQUIRE(supervisor->worker_integrity_rid() == SECURITY_MANDATORY_LOW_RID);

        // Verify the Linux VM did NOT reboot (identical kernel boot_id), SELinux stayed Enforcing,
        // and restarted composer3 + SurfaceFlinger present fresh frames through the new GPU worker!
        const std::string boot_id_after = trim_str(adb_shell(L"cat /proc/sys/kernel/random/boot_id", 5000u).output);
        INFO("boot_id_before=" << boot_id_before << " boot_id_after=" << boot_id_after);
        REQUIRE(boot_id_after == boot_id_before);
        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");

        // Wait for Android framework (SurfaceFlinger + ActivityManager) to finish rebinding after
        // composer3 triggers `onrestart restart surfaceflinger`, then launch Settings and verify fresh frames.
        bool activity_ready = false;
        for (int i = 0; i < 90; ++i) {
            const auto am_chk = adb_shell(L"service check activity", 5000u);
            if (am_chk.output.find("found") != std::string::npos &&
                am_chk.output.find("not found") == std::string::npos) {
                const auto start_rc = adb_shell(L"am start -W -n com.android.settings/.Settings", 15000u);
                if (start_rc.exit_code == 0u &&
                    start_rc.output.find("Status: ok") != std::string::npos) {
                    activity_ready = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        INFO("activity_ready_after_restart=" << activity_ready);
        REQUIRE(activity_ready);
        (void)adb_shell(L"input keyevent 224; input tap 640 360", 8000u);
        bool presented_after_restart = false;
        for (int i = 0; i < 80; ++i) {
            if (presenter.presented_frame_count() > frames_post_crash_base) {
                presented_after_restart = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        INFO("frames_base=" << frames_post_crash_base << " frames_now=" << presenter.presented_frame_count());
        REQUIRE(presented_after_restart);

        // 10. SELinux 0 AVCs, <1% idle CPU, 0 HLT, 0 presentation CPU readbacks.
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_memtrack|memtrack|mediacodec|hal_graphics|surfaceflinger' || true\"",
            10000u).output);
        INFO("gpu_proc_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);

        (void)adb_shell(L"am force-stop com.android.settings", 5000u);
        (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
        const double idle_cpu = measure_settled_idle_cpu_pct();
        INFO("gpu_proc_idle_cpu_pct=" << idle_cpu);
        REQUIRE(idle_cpu < 1.0);

        const auto tel_final = supervisor->telemetry_snapshot();
        REQUIRE(tel_final.cpu_readbacks == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        const auto stop_t0 = std::chrono::steady_clock::now();
        cleanup_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();
        const double stop_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - stop_t0)
                                   .count();
        REQUIRE(stop_ms < 1500.0);

        std::printf(
            "[Phase 7B.6A GPU Proc Gate] low_il=0x%lx vk_api=1.3 deqp_mf=%s memtrack=PASS "
            "trim_reclaimed_mb=%.1f restarts=%u post_restart_frames=+%llu idle_cpu=%.3f%% "
            "avcs=0 readbacks=0 hlt=0 stop_ms=%.1f\n",
            static_cast<unsigned long>(SECURITY_MANDATORY_LOW_RID),
            deqp_mf_passed ? "PASS" : "SKIPPED",
            static_cast<double>(userdata_before_trim - userdata_after_trim) / (1024.0 * 1024.0),
            supervisor->restart_count(),
            static_cast<unsigned long long>(presenter.presented_frame_count() - frames_post_crash_base),
            idle_cpu,
            stop_ms);
    }

    // --- Part B: Opt-in ZSTD ZRAM verification (androidboot.qiv_zram_algo=zstd) ---
    {
        constexpr uint16_t kAdbPort = 15731u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25431u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_zstd.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.6A ZSTD ZRAM Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = false;
        gcfg.enable_sandbox = true;
        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline + " androidboot.qiv_zram_algo=zstd";
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        supervisor->attach_asg_device(devices->asg_device());

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        struct ZstdCleanupGuard {
            qiv::vmm::Vm* vm = nullptr;
            qiv::devices::DeviceSet* devices = nullptr;
            qiv::gpu_worker::GpuWorkerSupervisor* sup = nullptr;
            bool active = true;
            ~ZstdCleanupGuard() {
                if (!active) {
                    return;
                }
                if (vm != nullptr) {
                    vm->request_stop();
                    vm->join();
                }
                if (sup != nullptr) {
                    sup->attach_asg_device(nullptr);
                }
                if (devices != nullptr) {
                    devices->stop();
                }
                if (sup != nullptr) {
                    sup->shutdown();
                }
            }
        } teardown_guard{vm.get(), devices.get(), supervisor.get(), true};
        devices->start();
        vm->start();

        REQUIRE(wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B6A_ZSTD_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort));

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 15000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };
        const std::string zstd_algo = trim_str(adb_shell(L"cat /sys/block/zram0/comp_algorithm", 5000u).output);
        const std::string zstd_mm = trim_str(adb_shell(L"cat /sys/block/zram0/mm_stat", 5000u).output);
        const std::string zram_swaps = trim_str(adb_shell(L"cat /proc/swaps", 5000u).output);
        INFO("zstd_zram_algo=" << zstd_algo << " mm_stat=" << zstd_mm << " swaps=" << zram_swaps);
        REQUIRE(zstd_algo.find("[zstd]") != std::string::npos);
        REQUIRE(zram_swaps.find("/dev/block/zram0") != std::string::npos);

        teardown_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();

        std::printf(
            "[Phase 7B.6A ZRAM Benchmark] lz4=(%s | %s) zstd=(%s | %s)\n",
            lz4_zram_algo.c_str(), lz4_zram_mm_stat.c_str(),
            zstd_algo.c_str(), zstd_mm.c_str());
    }
}

TEST_CASE(
    "Phase 7B.6B: ANGLE Vulkan ES 3.2 + MSAA (x86_64 & arm64-v8a), dEQP-GLES31/32, D3D11 ES 3.0 fallback, and live SkiaVK HWUI evaluation",
    "[phase7b][hw][gles32]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto gles32_x86_apk = stage_dir / "qiv_gles32_x86_64.apk";
    const auto gles32_arm64_apk = stage_dir / "qiv_gles32_arm64.apk";
    const auto deqp_apk = stage_dir.parent_path() / "deqp" / "com.drawelements.deqp.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    if (adb_exe.empty() || !std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(bzimage) || !std::filesystem::exists(gles32_x86_apk) ||
        !std::filesystem::exists(gles32_arm64_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 Phase 7B.6B candidate artifacts or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.6B staged artifacts under " + stage_dir.string());
    }

    TempDir tmp("qiv_phase7b6b_gles32_hw");
    const auto temp_shader_cache = tmp.path / "worker_shader_cache";

    struct WorkerVmCleanupGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        qiv::gpu_worker::GpuWorkerSupervisor* sup = nullptr;
        bool active = true;
        ~WorkerVmCleanupGuard() {
            if (!active) {
                return;
            }
            if (vm != nullptr) {
                vm->request_stop();
                vm->join();
            }
            if (sup != nullptr) {
                sup->attach_asg_device(nullptr);
            }
            if (devices != nullptr) {
                devices->stop();
            }
            if (sup != nullptr) {
                sup->shutdown();
            }
        }
    };

    // --- Part A: ANGLE Vulkan ES 3.2 + Vulkan 1.3 (sku_vk13) + QivGles32TestApk (x86_64 & arm64-v8a) + dEQP-GLES31/32 ---
    {
        constexpr uint16_t kAdbPort = 15740u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25440u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_7b6b_vk.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.6B ANGLE Vulkan ES 3.2 Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = true;
        gcfg.angle_sub_backend = qiv::gfx::AngleSubBackend::Vulkan;
        gcfg.enable_sandbox = true;

        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        INFO((sup_res.has_value() ? std::string("OK") : sup_res.error()));
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);

        REQUIRE(supervisor->worker_integrity_rid() == SECURITY_MANDATORY_LOW_RID);
        REQUIRE(supervisor->angle_vulkan_active());
        REQUIRE(supervisor->guest_gles_version() == 0x30002u);
        REQUIRE(supervisor->parallel_shader_compile_active());
        REQUIRE(supervisor->vulkan_active());
        REQUIRE(supervisor->guest_vk_api_version() >= qiv::gfx::kVkApiVersion1_3);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(
            vcfg.cmdline, supervisor->vulkan_active(), supervisor->guest_vk_api_version());
        qiv::app::append_gles_version_cmdline(vcfg.cmdline, supervisor->guest_gles_version());
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->asg_device() != nullptr);
        supervisor->attach_asg_device(devices->asg_device());

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        WorkerVmCleanupGuard cleanup_guard{vm.get(), devices.get(), supervisor.get(), true};

        devices->start();
        vm->start();

        const bool boot_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B6B_VK_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!boot_ok) {
            std::lock_guard lock(serial_mu);
            INFO("gles32_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(boot_ok);

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const std::string gles_prop = trim_str(adb_shell(L"getprop ro.opengles.version", 5000u).output);
        INFO("ro.opengles.version=" << gles_prop);
        REQUIRE(gles_prop == "196610");

        const std::string features = adb_shell(L"pm list features", 10000u).output;
        REQUIRE(features.find("feature:android.hardware.vulkan.version=4206592") != std::string::npos);

        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);

        auto run_gles32_apk = [&](const std::filesystem::path& apk, const char* expected_abi) {
            (void)adb_shell(L"am force-stop com.qivplayer.gles32test", 5000u);
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" uninstall com.qivplayer.gles32test", 15000u);
            const auto inst = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + apk.wstring() + L"\"", 30000u);
            INFO("install " << apk.filename().string() << ": " << inst.output);
            REQUIRE(inst.exit_code == 0u);
            REQUIRE(inst.output.find("Success") != std::string::npos);

            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
            REQUIRE(adb_shell(
                L"am start -W -n com.qivplayer.gles32test/.MainActivity", 20000u).exit_code == 0u);

            std::string log_out;
            for (int i = 0; i < 60; ++i) {
                log_out = run_proc(
                    adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivGles32Test:V", 5000u).output;
                if (log_out.find("QIV_GLES32_PASS") != std::string::npos ||
                    log_out.find("QIV_GLES32_FAIL") != std::string::npos) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            INFO("gles32_" << expected_abi << "_log=" << log_out);
            REQUIRE(log_out.find("QIV_GLES32_FAIL") == std::string::npos);
            REQUIRE(log_out.find("QIV_GLES32_PASS major=3 minor=2 msaa2_cfg=1 msaa4_samples=4 "
                                 "compute_ok=1 indirect_ok=1 geom_ok=1 texbuf_ok=1 copy_ok=1 basevtx_ok=1") !=
                    std::string::npos);
            REQUIRE(log_out.find(std::string("abi=") + expected_abi) != std::string::npos);
            (void)adb_shell(L"am force-stop com.qivplayer.gles32test", 5000u);
        };

        run_gles32_apk(gles32_x86_apk, "x86_64");
        run_gles32_apk(gles32_arm64_apk, "arm64-v8a");

        // dEQP-GLES31 / ES 3.2 subsets (info, compute.basic, geometry_shading.basic, draw_base_vertex).
        struct DeqpGroupReport {
            const char* name = "";
            const char* pattern = "";
            int pass = 0;
            int not_supported = 0;
            int fail = 0;
            int total = 0;
            std::string first_fail;
        };
        std::vector<DeqpGroupReport> deqp_reports;
        if (std::filesystem::exists(deqp_apk)) {
            const auto deqp_inst = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + deqp_apk.wstring() + L"\"", 45000u);
            INFO("deqp_install=" << deqp_inst.output);
            REQUIRE(deqp_inst.exit_code == 0u);
            (void)adb_shell(L"appops set com.drawelements.deqp MANAGE_EXTERNAL_STORAGE allow", 5000u);

            const std::array<std::pair<const char*, const char*>, 4> groups = {{
                {"gles31_info", "dEQP-GLES31.info.*"},
                {"gles31_compute", "dEQP-GLES31.functional.compute.basic.*"},
                {"gles32_geom", "dEQP-GLES31.functional.geometry_shading.basic.*"},
                {"gles32_basevtx", "dEQP-GLES31.functional.draw_base_vertex.draw_elements_base_vertex.*"},
            }};

            for (const auto& [gname, gpat] : groups) {
                const std::string remote_qpa = std::string("/sdcard/Download/deqp-7b6b-") + gname + ".qpa";
                const std::wstring w_remote(remote_qpa.begin(), remote_qpa.end());
                const std::wstring w_pat(gpat, gpat + std::strlen(gpat));
                (void)adb_shell(L"am force-stop com.drawelements.deqp", 5000u);
                (void)adb_shell(L"rm -f " + w_remote, 5000u);
                (void)adb_shell(
                    L"am start -W -n com.drawelements.deqp/android.app.NativeActivity "
                    L"-e cmdLine \"'deqp --deqp-case=" + w_pat + L" --deqp-log-filename=" + w_remote + L"'\"",
                    25000u);
                std::string qpa_tail;
                bool ended = false;
                bool saw_pid = false;
                for (int i = 0; i < 240; ++i) {
                    const auto chk = adb_shell(L"\"grep -q '#endSession' " + w_remote + L" 2>/dev/null && echo DONE || true\"", 5000u);
                    if (chk.output.find("DONE") != std::string::npos) {
                        ended = true;
                        break;
                    }
                    const std::string pids = trim_str(adb_shell(
                        L"\"pidof com.drawelements.deqp:testercore com.drawelements.deqp || true\"", 5000u).output);
                    if (!pids.empty()) {
                        saw_pid = true;
                    } else if (saw_pid) {
                        // dEQP logs "Done, killing process" and exits without always appending #endSession.
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        const auto has_res = adb_shell(
                            L"\"grep -q '#endTestCaseResult' " + w_remote + L" 2>/dev/null && echo HAS_RES || true\"",
                            5000u);
                        if (has_res.output.find("HAS_RES") != std::string::npos) {
                            ended = true;
                        }
                        break;
                    } else if (i >= 10) {
                        // Process may have started and finished before first pidof poll.
                        const auto has_res = adb_shell(
                            L"\"grep -q '#endTestCaseResult' " + w_remote + L" 2>/dev/null && echo HAS_RES || true\"",
                            5000u);
                        if (has_res.output.find("HAS_RES") != std::string::npos) {
                            ended = true;
                            break;
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                }
                if (!ended) {
                    qpa_tail = adb_shell(L"\"tail -n 60 " + w_remote + L" 2>/dev/null || echo NO_QPA\"", 5000u).output;
                    const std::string dlog = adb_shell(
                        L"\"logcat -d | grep -iE 'deqp|qiv|egl|gles|FATAL|SIGSEGV|SIGABRT' | tail -n 60 || true\"",
                        8000u).output;
                    std::printf("[dEQP DIAG %s] QPA:\n%s\nLOGCAT:\n%s\n",
                                gname, qpa_tail.c_str(), dlog.c_str());
                }
                INFO("deqp_group=" << gname << " ended=" << ended << " saw_pid=" << saw_pid);
                REQUIRE(ended);

                const auto local_qpa = tmp.path / (std::string("deqp-") + gname + ".qpa");
                const auto pull_res = run_proc(
                    adb_exe, adb_pfx + L"-s " + serial_id + L" pull " + w_remote + L" \"" + local_qpa.wstring() + L"\"",
                    20000u);
                REQUIRE(pull_res.exit_code == 0u);

                std::ifstream qin(local_qpa);
                REQUIRE(qin.good());
                DeqpGroupReport rep{gname, gpat, 0, 0, 0, 0, {}};
                std::string line;
                std::string cur_case;
                std::string cur_status;
                while (std::getline(qin, line)) {
                    if (line.rfind("#beginTestCaseResult ", 0) == 0) {
                        cur_case = line.substr(21);
                        cur_status.clear();
                    } else if (const auto pos = line.find("StatusCode=\""); pos != std::string::npos) {
                        const auto endq = line.find('"', pos + 12);
                        if (endq != std::string::npos) {
                            cur_status = line.substr(pos + 12, endq - (pos + 12));
                        }
                    } else if (line.rfind("#endTestCaseResult", 0) == 0) {
                        ++rep.total;
                        if (cur_status == "Pass") {
                            ++rep.pass;
                        } else if (cur_status == "NotSupported") {
                            ++rep.not_supported;
                        } else {
                            ++rep.fail;
                            if (rep.first_fail.empty()) {
                                rep.first_fail = cur_case + " [" + (cur_status.empty() ? "Incomplete" : cur_status) + "]";
                            }
                        }
                    }
                }
                INFO("deqp " << gname << ": total=" << rep.total << " pass=" << rep.pass
                     << " ns=" << rep.not_supported << " fail=" << rep.fail
                     << " first_fail=" << rep.first_fail);
                REQUIRE(rep.total > 0);
                REQUIRE(rep.fail == 0);
                REQUIRE(rep.pass > 0);
                deqp_reports.push_back(rep);
                (void)adb_shell(L"am force-stop com.drawelements.deqp", 5000u);
            }
        }

        // Verify 0 SurfaceFlinger invalid present fences, 0 QivPlayer AVCs, <1% idle CPU, 0 readbacks, 0 HLT.
        const std::string sf_bad_fences = trim_str(adb_shell(
            L"\"logcat -d -s SurfaceFlinger | grep -i 'Invalid present fence' || true\"", 8000u).output);
        INFO("sf_invalid_present_fences=" << sf_bad_fences);
        REQUIRE(sf_bad_fences.empty());

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_memtrack|memtrack|mediacodec|hal_graphics|surfaceflinger' || true\"",
            10000u).output);
        INFO("gles32_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);

        (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
        const double idle_cpu = measure_settled_idle_cpu_pct();
        INFO("gles32_idle_cpu_pct=" << idle_cpu);
        REQUIRE(idle_cpu < 1.0);

        const auto tel_final = supervisor->telemetry_snapshot();
        REQUIRE(tel_final.cpu_readbacks == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        const auto stop_t0 = std::chrono::steady_clock::now();
        cleanup_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();
        const double stop_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - stop_t0)
                                   .count();
        REQUIRE(stop_ms < 1500.0);

        std::string deqp_summary;
        for (const auto& r : deqp_reports) {
            if (!deqp_summary.empty()) deqp_summary += " ";
            deqp_summary += std::string(r.name) + "=" + std::to_string(r.pass) + "/" + std::to_string(r.total);
        }
        std::printf(
            "[Phase 7B.6B ANGLE Vulkan ES 3.2 Gate] ro.opengles.version=196610 x86_64=PASS arm64=PASS "
            "deqp=[%s] idle_cpu=%.3f%% avcs=0 readbacks=0 hlt=0 stop_ms=%.1f\n",
            deqp_summary.c_str(), idle_cpu, stop_ms);
    }

    // --- Part B: ANGLE D3D11 Fallback (ro.opengles.version == 196608, clean boot + Launcher3 render) ---
    {
        constexpr uint16_t kAdbPort = 15741u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25441u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_7b6b_d3d11.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.6B ANGLE D3D11 Fallback Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = false;
        gcfg.angle_sub_backend = qiv::gfx::AngleSubBackend::D3D11;
        gcfg.enable_sandbox = true;

        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);
        REQUIRE_FALSE(supervisor->angle_vulkan_active());
        REQUIRE(supervisor->guest_gles_version() == 0x30000u);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
        qiv::app::append_gles_version_cmdline(vcfg.cmdline, supervisor->guest_gles_version());
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        supervisor->attach_asg_device(devices->asg_device());

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        WorkerVmCleanupGuard cleanup_guard{vm.get(), devices.get(), supervisor.get(), true};
        devices->start();
        vm->start();

        REQUIRE(wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B6B_D3D11_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort));

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 15000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        REQUIRE(trim_str(adb_shell(L"getprop ro.opengles.version", 5000u).output) == "196608");
        REQUIRE(presenter.presented_frame_count() > 0ULL);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_graphics|surfaceflinger' || true\"",
            10000u).output);
        INFO("d3d11_fallback_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);
        REQUIRE(supervisor->telemetry_snapshot().cpu_readbacks == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        cleanup_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();

        std::printf(
            "[Phase 7B.6B ANGLE D3D11 Fallback Gate] ro.opengles.version=196608 frames=%llu avcs=0 readbacks=0 hlt=0\n",
            static_cast<unsigned long long>(presenter.presented_frame_count()));
    }

    // --- Part C: Live SkiaVK HWUI Evaluation (androidboot.qiv_hwui_renderer=skiavk) ---
    {
        constexpr uint16_t kAdbPort = 15742u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25442u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_7b6b_skiavk.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.6B SkiaVK HWUI Eval";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = true;
        gcfg.angle_sub_backend = qiv::gfx::AngleSubBackend::Vulkan;
        gcfg.enable_sandbox = true;

        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline + " androidboot.qiv_hwui_renderer=skiavk";
        qiv::app::append_gfx_sku_cmdline(
            vcfg.cmdline, supervisor->vulkan_active(), supervisor->guest_vk_api_version());
        qiv::app::append_gles_version_cmdline(vcfg.cmdline, supervisor->guest_gles_version());
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        supervisor->attach_asg_device(devices->asg_device());

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        WorkerVmCleanupGuard cleanup_guard{vm.get(), devices.get(), supervisor.get(), true};
        devices->start();
        vm->start();

        const bool boot_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B6B_SKIAVK_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort);
        REQUIRE(boot_ok);

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 15000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const std::string hwui_prop = trim_str(adb_shell(L"getprop debug.hwui.renderer", 5000u).output);
        INFO("debug.hwui.renderer=" << hwui_prop);
        REQUIRE(hwui_prop == "skiavk");

        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        const auto settings_rc = adb_shell(L"am start -W -n com.android.settings/.Settings", 20000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const std::string gfxinfo = adb_shell(L"dumpsys gfxinfo com.android.settings", 10000u).output;
        const std::string hwui_errs = trim_str(adb_shell(
            L"\"logcat -d | grep -iE 'hwui|skiavk|VulkanManager|vulkan\\.qiv|FATAL EXCEPTION|SIGSEGV|SIGABRT' | tail -n 30 || true\"",
            10000u).output);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_graphics|surfaceflinger' || true\"",
            10000u).output);
        INFO("skiavk_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);
        REQUIRE(supervisor->restart_count() == 0u);
        REQUIRE(supervisor->telemetry_snapshot().cpu_readbacks == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        std::string pipeline_line = "unknown";
        {
            std::istringstream iss(gfxinfo);
            std::string ln;
            while (std::getline(iss, ln)) {
                if (ln.find("Pipeline=") != std::string::npos ||
                    ln.find("Total frames rendered:") != std::string::npos ||
                    ln.find("Janky frames:") != std::string::npos) {
                    if (pipeline_line == "unknown") {
                        pipeline_line = trim_str(ln);
                    } else {
                        pipeline_line += " | " + trim_str(ln);
                    }
                }
            }
        }

        cleanup_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();

        std::printf(
            "[Phase 7B.6B SkiaVK Eval] prop=%s settings_rc=%lu frames=%llu gfxinfo=(%s) "
            "worker_restarts=%u avcs=0 readbacks=0 hlt=0\n[Phase 7B.6B SkiaVK LogTail]\n%s\n",
            hwui_prop.c_str(),
            static_cast<unsigned long>(settings_rc.exit_code),
            static_cast<unsigned long long>(presenter.presented_frame_count()),
            pipeline_line.c_str(),
            supervisor->restart_count(),
            hwui_errs.c_str());
    }
}

TEST_CASE(
    "Phase 7B.7: 100% AIDL HALs, upright orientation lock, 120Hz VSync phase, ETC1, Camera2 AF/QR/MP4, VOICE_COMMUNICATION AEC/NS, .xapk bundle & adb_enabled=false isolation",
    "[phase7b][hw][compat_7b7]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto probe_apk = stage_dir / "qiv_hal_probe.apk";
    const auto gles32_x86_apk = stage_dir / "qiv_gles32_x86_64.apk";
    const auto gles32_arm64_apk = stage_dir / "qiv_gles32_arm64.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    if (adb_exe.empty() || !std::filesystem::exists(probe_apk) ||
        !std::filesystem::exists(gles32_x86_apk) || !std::filesystem::exists(gles32_arm64_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 Phase 7B.7 images, test APKs, or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.7 staged artifacts under " + stage_dir.string());
    }

    TempDir tmp("qiv_phase7b7_compat_hw");
    const auto temp_shader_cache = tmp.path / "shader_cache";

    struct CompatVmCleanupGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        qiv::gpu_worker::GpuWorkerSupervisor* supervisor = nullptr;
        bool active = false;
        ~CompatVmCleanupGuard() {
            if (!active) {
                return;
            }
            if (vm != nullptr) {
                vm->request_stop();
                vm->join();
            }
            if (supervisor != nullptr) {
                supervisor->attach_asg_device(nullptr);
            }
            if (devices != nullptr) {
                devices->stop();
            }
            if (supervisor != nullptr) {
                supervisor->shutdown();
            }
        }
    };

    auto extract_dbl = [](std::string_view l, std::string_view k, double& out) -> bool {
        const size_t p = l.find(k);
        if (p == std::string_view::npos) {
            return false;
        }
        char* end = nullptr;
        out = std::strtod(l.data() + p + k.size(), &end);
        return end != (l.data() + p + k.size()) && std::isfinite(out);
    };

    auto crc32_ieee = [](std::span<const uint8_t> data) noexcept -> uint32_t {
        uint32_t crc = 0xFFFFFFFFu;
        for (uint8_t b : data) {
            crc ^= static_cast<uint32_t>(b);
            for (int bit = 0; bit < 8; ++bit) {
                const uint32_t mask = -(crc & 1u);
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
        return ~crc;
    };

    auto write_stored_xapk = [&](const std::filesystem::path& out_xapk,
                                 const std::filesystem::path& real_apk) -> bool {
        std::ifstream ifs(real_apk, std::ios::binary);
        if (!ifs.is_open()) {
            return false;
        }
        const std::vector<uint8_t> apk_bytes(
            (std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (apk_bytes.empty()) {
            return false;
        }
        const std::string manifest_str = R"({"package_name":"com.qivplayer.halprobe"})";
        const std::vector<uint8_t> manifest_bytes(manifest_str.begin(), manifest_str.end());

        struct EntryRef {
            std::string name;
            const std::vector<uint8_t>* bytes;
        };
        const std::array<EntryRef, 2> entries = {{
            {"base.apk", &apk_bytes},
            {"manifest.json", &manifest_bytes},
        }};

        std::vector<uint8_t> zip;
        auto push16 = [&](uint16_t v) {
            zip.push_back(static_cast<uint8_t>(v & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        };
        auto push32 = [&](uint32_t v) {
            zip.push_back(static_cast<uint8_t>(v & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
            zip.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        };

        std::array<uint32_t, 2> local_offs{};
        std::array<uint32_t, 2> crcs{};
        for (size_t i = 0u; i < entries.size(); ++i) {
            local_offs[i] = static_cast<uint32_t>(zip.size());
            crcs[i] = crc32_ieee(*entries[i].bytes);
            const uint32_t sz = static_cast<uint32_t>(entries[i].bytes->size());
            push32(0x04034B50u);
            push16(20u);
            push16(0u);
            push16(0u);
            push16(0u);
            push16(0u);
            push32(crcs[i]);
            push32(sz);
            push32(sz);
            push16(static_cast<uint16_t>(entries[i].name.size()));
            push16(0u);
            zip.insert(zip.end(), entries[i].name.begin(), entries[i].name.end());
            zip.insert(zip.end(), entries[i].bytes->begin(), entries[i].bytes->end());
        }
        const uint32_t cd_off = static_cast<uint32_t>(zip.size());
        for (size_t i = 0u; i < entries.size(); ++i) {
            const uint32_t sz = static_cast<uint32_t>(entries[i].bytes->size());
            push32(0x02014B50u);
            push16(0x031Eu);
            push16(20u);
            push16(0u);
            push16(0u);
            push16(0u);
            push16(0u);
            push32(crcs[i]);
            push32(sz);
            push32(sz);
            push16(static_cast<uint16_t>(entries[i].name.size()));
            push16(0u);
            push16(0u);
            push16(0u);
            push16(0u);
            push32(0u);
            push32(local_offs[i]);
            zip.insert(zip.end(), entries[i].name.begin(), entries[i].name.end());
        }
        const uint32_t cd_sz = static_cast<uint32_t>(zip.size()) - cd_off;
        push32(0x06054B50u);
        push16(0u);
        push16(0u);
        push16(static_cast<uint16_t>(entries.size()));
        push16(static_cast<uint16_t>(entries.size()));
        push32(cd_sz);
        push32(cd_off);
        push16(0u);

        std::ofstream ofs(out_xapk, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size()));
        return ofs.good();
    };

    // --- Part A: Default D2 Vulkan 1.3 + ANGLE Vulkan ES 3.2 (196610) full Phase 7B.7 gate ---
    {
        constexpr uint16_t kAdbPort = 15747u;
        const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25447u);
        REQUIRE(kPrivateAdbServerPort != 0u);
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
        const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

        const auto temp_userdata = tmp.path / "userdata_7b7_parta.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        qiv::app::InstanceConfig inst_cfg{};
        inst_cfg.profile = qiv::app::AndroidProfile::Low;
        inst_cfg.vcpu_count = 2u;
        inst_cfg.ram_mb = 2048u;
        inst_cfg.width = 1280u;
        inst_cfg.height = 720u;
        inst_cfg.dpi = 320u;
        inst_cfg.refresh_hz = 120u;
        inst_cfg.adb_port = kAdbPort;
        inst_cfg.adb_enabled = true;
        inst_cfg.identity_overrides_enabled = true;
        inst_cfg.gpu_preset_id = "adreno_740";
        qiv::app::normalize_instance_identity(inst_cfg);

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, inst_cfg, temp_userdata);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.7 Compat Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = true;
        gcfg.angle_sub_backend = qiv::gfx::AngleSubBackend::Vulkan;
        gcfg.enable_sandbox = true;

        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);
        REQUIRE(supervisor->vulkan_active());
        REQUIRE(supervisor->angle_vulkan_active());
        REQUIRE(supervisor->guest_gles_version() == 0x30002u);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(
            vcfg.cmdline, supervisor->vulkan_active(), supervisor->guest_vk_api_version());
        qiv::app::append_gles_version_cmdline(vcfg.cmdline, supervisor->guest_gles_version());
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = true;
        dcfg.adb_port = kAdbPort;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.audio_enable_capture = true;
        dcfg.enable_net = true;
        dcfg.enable_camera = true;
        dcfg.camera_initial_source = "virtual";
        dcfg.enable_gnss = true;
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->camera_device() != nullptr);
        REQUIRE(devices->audio_device() != nullptr);
        devices->audio_device()->set_test_capture_tone_hz(440u);
        supervisor->attach_asg_device(devices->asg_device());

        PrivateAdbServerGuard priv_adb{adb_exe, kPrivateAdbServerPort, serial_id};
        CompatVmCleanupGuard cleanup_guard{vm.get(), devices.get(), supervisor.get(), true};
        devices->start();
        vm->start();

        const bool boot_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B7_COMPAT_BC", adb_exe, serial_id,
            std::chrono::seconds(120), kPrivateAdbServerPort);
        if (!boot_ok) {
            std::lock_guard lock(serial_mu);
            INFO("compat_7b7_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(boot_ok);

        std::string adb_diag;
        const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        // 1. 100% AIDL HAL inventory (Camera AIDL V3 active, 0 HIDL entries in vendor VINTF).
        const std::string cam_svc = adb_shell(
            L"\"service list | grep -i 'android.hardware.camera.provider.ICameraProvider/internal/0' || true\"",
            10000u).output;
        INFO("cam_aidl_svc=" << cam_svc);
        REQUIRE(cam_svc.find("ICameraProvider/internal/0") != std::string::npos);

        const std::string hidl_hits = trim_str(adb_shell(
            L"\"grep -r 'format=\\\"hidl\\\"' /vendor/etc/vintf/manifest* 2>/dev/null || true\"",
            10000u).output);
        INFO("vendor_hidl_hits=" << hidl_hits);
        REQUIRE(hidl_hits.empty());

        // 2. Upright orientation lock & 120-240 Hz VSync phase tuning (Review Focus #2).
        const std::string fixed_rot = trim_str(adb_shell(L"cmd window fixed-to-user-rotation", 8000u).output);
        const std::string ign_ori = trim_str(adb_shell(L"cmd window get-ignore-orientation-request", 8000u).output);
        const std::string sf_phase = trim_str(adb_shell(L"getprop ro.surface_flinger.vsync_sf_event_phase_offset_ns", 5000u).output);
        const std::string app_phase = trim_str(adb_shell(L"getprop ro.surface_flinger.vsync_event_phase_offset_ns", 5000u).output);
        INFO("fixed_rot=" << fixed_rot << " ign_ori=" << ign_ori << " sf_phase=" << sf_phase << " app_phase=" << app_phase);
        REQUIRE(fixed_rot.find("enabled") != std::string::npos);
        REQUIRE(ign_ori.find("true") != std::string::npos);
        REQUIRE(sf_phase == "1000000");
        REQUIRE(app_phase == "1000000");

        // Live Rotate preserves upright lock.
        for (const auto& cmd_args : qiv::app::build_live_rotate_adb_commands(720u, 1280u, 120u, 320u)) {
            std::wstring joined;
            for (const auto& tok : cmd_args) {
                if (!joined.empty()) joined.push_back(L' ');
                joined += tok;
            }
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" " + joined, 10000u);
        }
        const std::string fixed_rot_post = trim_str(adb_shell(L"cmd window fixed-to-user-rotation", 8000u).output);
        const std::string ign_ori_post = trim_str(adb_shell(L"cmd window get-ignore-orientation-request", 8000u).output);
        REQUIRE(fixed_rot_post.find("enabled") != std::string::npos);
        REQUIRE(ign_ori_post.find("true") != std::string::npos);
        for (const auto& cmd_args : qiv::app::build_live_rotate_adb_commands(1280u, 720u, 120u, 320u)) {
            std::wstring joined;
            for (const auto& tok : cmd_args) {
                if (!joined.empty()) joined.push_back(L' ');
                joined += tok;
            }
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" " + joined, 10000u);
        }

        // 3. Honest features, ETC1 extension, WebView & Adreno 740 / 64-bit ES 3.2 verification.
        const std::string features = adb_shell(L"pm list features", 10000u).output;
        REQUIRE(features.find("feature:android.hardware.camera.autofocus") != std::string::npos);
        REQUIRE(features.find("feature:android.hardware.camera.front") != std::string::npos);
        REQUIRE(features.find("feature:android.hardware.bluetooth") == std::string::npos);

        const std::string sf_dump = adb_shell(L"dumpsys SurfaceFlinger", 10000u).output;
        REQUIRE(sf_dump.find("GL_OES_compressed_ETC1_RGB8_texture") != std::string::npos);
        REQUIRE(trim_str(adb_shell(L"getprop ro.opengles.version", 5000u).output) == "196610");

        const std::string webview_dump = adb_shell(L"dumpsys webviewupdate", 10000u).output;
        INFO("webviewupdate=" << webview_dump);
        REQUIRE(webview_dump.find("Current WebView package") != std::string::npos);
        REQUIRE(webview_dump.find("Current WebView package is null") == std::string::npos);

        (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);

        // 4. Split-APK (.xapk) staging + adb install-multiple -r round-trip (Review Focus #4).
        const auto bundle_xapk = tmp.path / "halprobe_bundle.xapk";
        REQUIRE(write_stored_xapk(bundle_xapk, probe_apk));
        std::filesystem::path staged_dir_copy;
        {
            auto staged = qiv::app::stage_apk_bundle_for_install(bundle_xapk, nullptr);
            REQUIRE(staged.has_value());
            staged_dir_copy = staged->staging_dir;
            REQUIRE(staged->apk_paths.size() == 1u);
            const auto inst_multi = run_proc(
                adb_exe,
                adb_pfx + L"-s " + serial_id + L" install-multiple -r \"" + staged->apk_paths[0].wstring() + L"\"",
                30000u);
            INFO("install_multiple_xapk=" << inst_multi.output);
            REQUIRE(inst_multi.exit_code == 0u);
            REQUIRE(inst_multi.output.find("Success") != std::string::npos);
        }
        REQUIRE_FALSE(std::filesystem::exists(staged_dir_copy));

        REQUIRE(adb_shell(L"pm grant com.qivplayer.halprobe android.permission.CAMERA", 5000u).exit_code == 0u);
        REQUIRE(adb_shell(L"pm grant com.qivplayer.halprobe android.permission.RECORD_AUDIO", 5000u).exit_code == 0u);

        // 5a. Camera2 Back/Front + AF + asymmetric high-contrast QR PNG injection (Review Focus #1 & #2).
        const auto qr_png = tmp.path / "qr_pattern.png";
        const auto qr_u8 = qr_png.u8string();
        const std::string qr_path_utf8(reinterpret_cast<const char*>(qr_u8.data()), qr_u8.size());
        {
            constexpr uint32_t kQrSz = 512u;
            std::vector<uint8_t> bgra(static_cast<size_t>(kQrSz) * kQrSz * 4u, 255u);
            for (uint32_t y = 0u; y < kQrSz; ++y) {
                for (uint32_t x = 0u; x < kQrSz; ++x) {
                    // Asymmetric 3-corner QR finder layout (TL, TR, BL dark blocks; BR stays light + timing).
                    const bool tl_finder = (x < 160u && y < 160u);
                    const bool tr_finder = (x >= kQrSz - 160u && y < 160u);
                    const bool bl_finder = (x < 160u && y >= kQrSz - 160u);
                    const bool center_code =
                        (x >= 192u && x < 352u && y >= 192u && y < 352u &&
                         ((((x / 32u) + (y / 32u)) % 2u) == 0u));
                    const bool dark = tl_finder || tr_finder || bl_finder || center_code;
                    const uint8_t v = dark ? 16u : 244u;
                    const size_t idx = (static_cast<size_t>(y) * kQrSz + x) * 4u;
                    bgra[idx + 0u] = v;
                    bgra[idx + 1u] = v;
                    bgra[idx + 2u] = v;
                    bgra[idx + 3u] = 255u;
                }
            }
            REQUIRE(qiv::tests::write_bgra32_png_for_test(qr_path_utf8, bgra, kQrSz, kQrSz));
        }
        devices->camera_device()->set_source("image_file", qr_path_utf8);

        auto run_camera_probe = [&]() -> std::string {
            (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
            REQUIRE(adb_shell(
                L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode camera", 20000u).exit_code == 0u);
            std::string log_out;
            for (int i = 0; i < 60; ++i) {
                log_out = run_proc(
                    adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
                if (log_out.find("QIV_HAL_PROBE_DONE mode=camera") != std::string::npos) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
            return log_out;
        };

        const std::string qr_cam_log = run_camera_probe();
        INFO("qr_cam_log=\n" << qr_cam_log);
        const size_t back_p = qr_cam_log.find("QIV_HAL_PROBE_CAMERA_BACK ");
        const size_t front_p = qr_cam_log.find("QIV_HAL_PROBE_CAMERA_FRONT ");
        REQUIRE(back_p != std::string::npos);
        REQUIRE(front_p != std::string::npos);
        const std::string back_ln = qr_cam_log.substr(back_p, qr_cam_log.find('\n', back_p) - back_p);
        const std::string front_ln = qr_cam_log.substr(front_p, qr_cam_log.find('\n', front_p) - front_p);

        double b_ok = 0, b_af = 0, b_mf = 0, b_std = 0, f_ok = 0, f_std = 0;
        REQUIRE(extract_dbl(back_ln, "ok=", b_ok));
        REQUIRE(extract_dbl(back_ln, "af_locked=", b_af));
        REQUIRE(extract_dbl(back_ln, "min_focus=", b_mf));
        REQUIRE(extract_dbl(back_ln, "luma_std=", b_std));
        REQUIRE(extract_dbl(front_ln, "ok=", f_ok));
        REQUIRE(extract_dbl(front_ln, "luma_std=", f_std));
        REQUIRE(b_ok == 1.0);
        REQUIRE(b_af == 1.0);
        REQUIRE(b_mf > 0.0);
        REQUIRE(b_std > 20.0);
        REQUIRE(f_ok == 1.0);
        REQUIRE(f_std > 20.0);

        // Verify <=250 ms camera capture release on stop.
        const auto cam_stop_t0 = std::chrono::steady_clock::now();
        while (devices->camera_device()->is_capture_active() &&
               std::chrono::steady_clock::now() - cam_stop_t0 < std::chrono::milliseconds(1000)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const double cam_release_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cam_stop_t0).count();
        INFO("cam_release_ms=" << cam_release_ms);
        REQUIRE_FALSE(devices->camera_device()->is_capture_active());
        REQUIRE(cam_release_ms <= 250.0);

        // 5b. Synthetic H.264 MP4 looping virtual camera injection.
        const auto test_mp4 = tmp.path / "loop_video.mp4";
        const auto mp4_u8 = test_mp4.u8string();
        const std::string mp4_path_utf8(reinterpret_cast<const char*>(mp4_u8.data()), mp4_u8.size());
        REQUIRE(qiv::tests::write_test_h264_mp4_for_test(mp4_path_utf8, 320u, 240u, 12u));
        const uint64_t frames_before_mp4 = devices->camera_device()->frames_published();
        devices->camera_device()->set_source("video_file", mp4_path_utf8);

        const std::string mp4_cam_log = run_camera_probe();
        INFO("mp4_cam_log=\n" << mp4_cam_log);
        REQUIRE(mp4_cam_log.find("QIV_HAL_PROBE_CAMERA_BACK ok=1") != std::string::npos);
        REQUIRE(mp4_cam_log.find("QIV_HAL_PROBE_CAMERA_FRONT ok=1") != std::string::npos);
        REQUIRE(devices->camera_device()->frames_published() > frames_before_mp4);
        devices->camera_device()->set_source("virtual");

        // 6. Voice call AudioEffect (VOICE_COMMUNICATION + AEC + NS, Review Focus #5).
        (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
        REQUIRE(adb_shell(
            L"am start -W -n com.qivplayer.halprobe/.MainActivity --es mode voice_comm", 20000u).exit_code == 0u);
        std::string vc_log;
        for (int i = 0; i < 40; ++i) {
            vc_log = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivHalProbe:V", 5000u).output;
            if (vc_log.find("QIV_HAL_PROBE_DONE mode=voice_comm") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        INFO("voice_comm_log=\n" << vc_log);
        const size_t vc_p = vc_log.find("QIV_HAL_PROBE_VOICE_COMM ");
        REQUIRE(vc_p != std::string::npos);
        const std::string vc_ln = vc_log.substr(vc_p, vc_log.find('\n', vc_p) - vc_p);
        double aec_av = 0, aec_on = 0, ns_av = 0, ns_on = 0, vc_samples = 0, vc_rms = 0;
        REQUIRE(extract_dbl(vc_ln, "aec_avail=", aec_av));
        REQUIRE(extract_dbl(vc_ln, "aec_on=", aec_on));
        REQUIRE(extract_dbl(vc_ln, "ns_avail=", ns_av));
        REQUIRE(extract_dbl(vc_ln, "ns_on=", ns_on));
        REQUIRE(extract_dbl(vc_ln, "samples=", vc_samples));
        REQUIRE(extract_dbl(vc_ln, "rms=", vc_rms));
        REQUIRE(aec_av == 1.0);
        REQUIRE(aec_on == 1.0);
        REQUIRE(ns_av == 1.0);
        REQUIRE(ns_on == 1.0);
        REQUIRE(vc_samples >= 9600.0);
        REQUIRE(vc_rms > 0.05);

        const auto mic_stop_t0 = std::chrono::steady_clock::now();
        while (devices->audio_device()->is_capture_active() &&
               std::chrono::steady_clock::now() - mic_stop_t0 < std::chrono::milliseconds(1000)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const double mic_release_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mic_stop_t0).count();
        INFO("mic_release_ms=" << mic_release_ms);
        REQUIRE_FALSE(devices->audio_device()->is_capture_active());
        REQUIRE(mic_release_ms <= 250.0);

        // 7. 64-bit ES 3.2 verification across x86_64 and arm64-v8a under Adreno 740 preset.
        auto run_gles32_check = [&](const std::filesystem::path& apk, const char* abi) {
            (void)adb_shell(L"am force-stop com.qivplayer.gles32test", 5000u);
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" uninstall com.qivplayer.gles32test", 15000u);
            const auto inst = run_proc(
                adb_exe, adb_pfx + L"-s " + serial_id + L" install -r \"" + apk.wstring() + L"\"", 30000u);
            REQUIRE(inst.exit_code == 0u);
            (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -c", 5000u);
            REQUIRE(adb_shell(L"am start -W -n com.qivplayer.gles32test/.MainActivity", 20000u).exit_code == 0u);
            std::string glog;
            for (int i = 0; i < 60; ++i) {
                glog = run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" logcat -d -s QivGles32Test:V", 5000u).output;
                if (glog.find("QIV_GLES32_PASS") != std::string::npos ||
                    glog.find("QIV_GLES32_FAIL") != std::string::npos) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            INFO("compat7b7_gles32_" << abi << "=" << glog);
            REQUIRE(glog.find("QIV_GLES32_PASS major=3 minor=2") != std::string::npos);
            REQUIRE(glog.find(std::string("abi=") + abi) != std::string::npos);
            (void)adb_shell(L"am force-stop com.qivplayer.gles32test", 5000u);
        };
        run_gles32_check(gles32_x86_apk, "x86_64");
        run_gles32_check(gles32_arm64_apk, "arm64-v8a");

        // 8. SELinux Enforcing, 0 AVCs, <1% idle CPU, 0 readbacks, 0 HLT, <1000ms stop.
        (void)adb_shell(L"am force-stop com.qivplayer.halprobe", 5000u);
        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl));
        const std::string avcs = trim_str(adb_shell(
            L"\"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|hal_camera|hal_audio|hal_graphics|surfaceflinger|berberis' || true\"",
            10000u).output);
        INFO("compat7b7_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);

        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" disconnect " + serial_id, 4000u);
        const double idle_cpu = measure_settled_idle_cpu_pct();
        INFO("compat7b7_idle_cpu=" << idle_cpu);
        REQUIRE(idle_cpu < 1.0);
        REQUIRE(supervisor->telemetry_snapshot().cpu_readbacks == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        const auto stop_t0 = std::chrono::steady_clock::now();
        cleanup_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();
        const double stop_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
        INFO("part_a_stop_ms=" << stop_ms);
        REQUIRE(stop_ms < 1000.0);

        std::printf(
            "[Phase 7B.7 Compat Gate Part A] aidl=100%% upright=locked vsync_sf=1ms etc1=1 "
            "cam_af=1 qr_std=%.1f mp4_ok=1 vc_aec=1 vc_ns=1 xapk=ok idle=%.3f%% stop=%.1fms\n",
            b_std, idle_cpu, stop_ms);
    }

    // --- Part B: adb_enabled = false boot isolation (0 host TCP sockets, Adreno 840 opt-in preset) ---
    {
        constexpr uint16_t kReservedAdbPort = 15748u;
        const auto temp_userdata = tmp.path / "userdata_7b7_noadb.ext4.img";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                stage_dir / "userdata.ext4.img", temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        qiv::app::InstanceConfig cfg{};
        cfg.profile = qiv::app::AndroidProfile::Low;
        cfg.vcpu_count = 2u;
        cfg.ram_mb = 2048u;
        cfg.adb_port = kReservedAdbPort;
        cfg.adb_enabled = false;
        cfg.identity_overrides_enabled = true;
        cfg.gpu_preset_id = "adreno_840";
        qiv::app::normalize_instance_identity(cfg);

        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, cfg, temp_userdata);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;
        REQUIRE(plan.adb_port == 0u);

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7B.7 No-ADB Isolation Gate";
        wcfg.width = 1280;
        wcfg.height = 720;
        wcfg.visible = false;
        auto win_res = qiv::shell::Win32Window::create(wcfg);
        REQUIRE(win_res.has_value());
        auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
        REQUIRE(sc_res.has_value());

        qiv::gfx::FramePresenter presenter;
        qiv::gpu_worker::GpuWorkerConfig gcfg{};
        gcfg.ui_d3d_device = sc_res->device();
        gcfg.adapter_luid = sc_res->adapter_info().luid;
        gcfg.presenter = &presenter;
        gcfg.shader_cache_dir = temp_shader_cache;
        gcfg.enable_vulkan = true;
        gcfg.angle_sub_backend = qiv::gfx::AngleSubBackend::Vulkan;
        gcfg.enable_sandbox = true;

        auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
        REQUIRE(sup_res.has_value());
        auto supervisor = std::move(*sup_res);

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(
            vcfg.cmdline, supervisor->vulkan_active(), supervisor->guest_vk_api_version());
        qiv::app::append_gles_version_cmdline(vcfg.cmdline, supervisor->guest_gles_version());
        vcfg.vcpu_count = plan.vcpu_count;
        vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
        vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
        vcfg.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial_mu);
            if (serial_log.size() < 512u * 1024u) {
                serial_log.push_back(static_cast<char>(ch));
            }
        };

        auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(vm_res.has_value());
        auto vm = std::move(*vm_res);

        qiv::devices::DeviceSetConfig dcfg{};
        dcfg.blk_disks = {
            {plan.system_img, true},
            {plan.vendor_img, true},
            {temp_userdata, false},
        };
        dcfg.enable_adb = (plan.adb_port != 0u);
        dcfg.adb_port = plan.adb_port;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_external_worker = supervisor.get();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        REQUIRE(devices->adb_bridge() == nullptr);
        REQUIRE(devices->adb_bound_port() == 0u);
        supervisor->attach_asg_device(devices->asg_device());

        CompatVmCleanupGuard cleanup_guard{vm.get(), devices.get(), supervisor.get(), true};
        devices->start();
        vm->start();

        // Confirm TCP connect to reserved loopback port is strictly refused (RAII Winsock + socket guards).
        {
            struct ScopedWsa {
                bool active = false;
                ~ScopedWsa() {
                    if (active) {
                        WSACleanup();
                    }
                }
            } wsa_guard;
            WSADATA wsa{};
            REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
            wsa_guard.active = true;

            struct ScopedSocket {
                SOCKET s = INVALID_SOCKET;
                ~ScopedSocket() {
                    if (s != INVALID_SOCKET) {
                        closesocket(s);
                    }
                }
            } sock_guard{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
            REQUIRE(sock_guard.s != INVALID_SOCKET);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(kReservedAdbPort);
            REQUIRE(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
            const int conn_rc = connect(sock_guard.s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
            REQUIRE(conn_rc == SOCKET_ERROR);
        }

        const bool noadb_ok = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_7B7_NOADB_BC", L"", L"",
            std::chrono::seconds(120), 0u);
        if (!noadb_ok) {
            std::lock_guard lock(serial_mu);
            INFO("noadb_serial_tail=" << serial_log.substr(
                serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
        }
        REQUIRE(noadb_ok);
        REQUIRE(presenter.presented_frame_count() > 0ULL);
        REQUIRE(supervisor->telemetry_snapshot().cpu_readbacks == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        const auto stop_t0 = std::chrono::steady_clock::now();
        cleanup_guard.active = false;
        vm->request_stop();
        vm->join();
        supervisor->attach_asg_device(nullptr);
        devices->stop();
        supervisor->shutdown();
        const double stop_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
        INFO("part_b_stop_ms=" << stop_ms);
        REQUIRE(stop_ms < 1000.0);

        std::printf(
            "[Phase 7B.7 Compat Gate Part B (adb_enabled=false)] adb_bridge=null tcp_refused=1 "
            "serial_bc=1 gpu=Adreno840 frames=%llu readbacks=0 hlt=0 stop=%.1fms\n",
            static_cast<unsigned long long>(presenter.presented_frame_count()),
            stop_ms);
    }
}

TEST_CASE(
    "Phase 7B.9 Shipping User Exit Gate: owner-signed user/release-keys, adb root refused, zero su/QivRoot/test APKs, hardened kernel, 100% AIDL HALs & upright VK1.3/GLES3.2",
    "[phase7b][hw][shipping_user]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_7b_gate();

    const auto stage_flavour = qiv::app::read_stage_image_flavour(stage_dir);
    if (!stage_flavour.has_value() || *stage_flavour != "shipping") {
        SKIP("not run: requires shipping user image");
    }

    if (adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("adb.exe not present");
        }
        FAIL("Missing adb.exe for Phase 7B.9 shipping_user gate");
    }

    // 1. Fail-closed manifest provenance verification (must be clean, owner-release-keys, shipping kernel).
    const auto manifest_res = qiv::app::verify_stage_image_manifest(stage_dir);
    INFO("manifest_err=" << (manifest_res.has_value() ? "" : manifest_res.error()));
    REQUIRE(manifest_res.has_value());
    const auto owner_ship_ok = qiv::app::validate_owner_signed_shipping_manifest(*manifest_res);
    INFO("shipping_manifest_err=" << (owner_ship_ok.has_value() ? "" : owner_ship_ok.error()));
    REQUIRE(owner_ship_ok.has_value());

    auto snapshot_adb_pids = []() -> std::set<DWORD> {
        std::set<DWORD> out;
        ScopedHandle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0u));
        if (snap.h == nullptr || snap.h == INVALID_HANDLE_VALUE) {
            return out;
        }
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap.h, &pe) == TRUE) {
            do {
                if (_wcsicmp(pe.szExeFile, L"adb.exe") == 0) {
                    out.insert(pe.th32ProcessID);
                }
            } while (Process32NextW(snap.h, &pe) == TRUE);
        }
        return out;
    };

    const std::set<DWORD> baseline_adb_pids = snapshot_adb_pids();

    TempDir tmp("qiv_phase7b9_shipping_hw");
    const auto temp_shader_cache = tmp.path / "shader_cache";
    const auto temp_userdata = tmp.path / "userdata_shipping.ext4.img";
    {
        std::filesystem::path ud_src = stage_dir / "userdata.ext4.img";
        std::error_code ec;
        const auto clean_ud = stage_dir / "userdata.clean.ext4.img";
        if (std::filesystem::is_regular_file(clean_ud, ec) && !ec) {
            ud_src = clean_ud;
        }
        REQUIRE(std::filesystem::copy_file(
            ud_src, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
        REQUIRE_FALSE(ec);
    }

    // Spawn owner-bound PrivateAdbSupervisor with isolated key home and dynamic server port != 5037.
    const auto adb_home = tmp.path / "adb_home";
    std::filesystem::create_directories(adb_home);
    auto adb_sup_res = qiv::app::PrivateAdbSupervisor::create(qiv::app::PrivateAdbConfig{
        .adb_exe = std::filesystem::path(adb_exe),
        .key_home_dir = adb_home,
        .server_port = 0u,
        .default_timeout_ms = 15000u,
    });
    REQUIRE(adb_sup_res.has_value());
    auto adb_sup = std::move(*adb_sup_res);

    struct SupervisorGuard {
        qiv::app::PrivateAdbSupervisor* sup = nullptr;
        ~SupervisorGuard() {
            if (sup != nullptr) {
                sup->shutdown();
            }
        }
        void dismiss() noexcept { sup = nullptr; }
    } adb_sup_guard{adb_sup.get()};

    REQUIRE(adb_sup->server_port() != 0u);
    REQUIRE(adb_sup->server_port() != qiv::app::kDefaultGlobalAdbServerPort);
    const auto pubkey_overlay =
        qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(adb_sup->pubkey_path());
    REQUIRE(pubkey_overlay.has_value());
    REQUIRE_FALSE(pubkey_overlay->empty());

    constexpr uint16_t kAdbPort = 15795u;
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);

    qiv::app::InstanceConfig inst_cfg{};
    inst_cfg.profile = qiv::app::AndroidProfile::Desktop;
    inst_cfg.vcpu_count = 4u;
    inst_cfg.ram_mb = 4096u;
    inst_cfg.width = 1280u;
    inst_cfg.height = 720u;
    inst_cfg.dpi = 320u;
    inst_cfg.refresh_hz = 120u;
    inst_cfg.adb_port = kAdbPort;
    inst_cfg.adb_enabled = true;
    qiv::app::normalize_instance_identity(inst_cfg);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, inst_cfg, temp_userdata);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7B.9 Shipping User Exit Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    qiv::gpu_worker::GpuWorkerConfig gcfg{};
    gcfg.ui_d3d_device = sc_res->device();
    gcfg.adapter_luid = sc_res->adapter_info().luid;
    gcfg.presenter = &presenter;
    gcfg.shader_cache_dir = temp_shader_cache;
    gcfg.enable_vulkan = true;
    gcfg.angle_sub_backend = qiv::gfx::AngleSubBackend::Vulkan;
    gcfg.enable_sandbox = true;

    auto gpu_sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
    REQUIRE(gpu_sup_res.has_value());
    auto gpu_sup = std::move(*gpu_sup_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = *pubkey_overlay;
    vcfg.cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(
        vcfg.cmdline, gpu_sup->vulkan_active(), gpu_sup->guest_vk_api_version());
    qiv::app::append_gles_version_cmdline(vcfg.cmdline, gpu_sup->guest_gles_version());
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 512u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {temp_userdata, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = kAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.audio_enable_capture = true;
    dcfg.enable_net = true;
    dcfg.enable_camera = true;
    dcfg.camera_initial_source = "virtual";
    dcfg.enable_gnss = true;
    dcfg.asg_external_worker = gpu_sup.get();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    gpu_sup->attach_asg_device(devices->asg_device());

    struct ShippingVmCleanupGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        qiv::gpu_worker::GpuWorkerSupervisor* gpu_sup = nullptr;
        bool active = false;
        ~ShippingVmCleanupGuard() {
            if (!active) {
                return;
            }
            if (vm != nullptr) {
                vm->request_stop();
                vm->join();
            }
            if (gpu_sup != nullptr) {
                gpu_sup->attach_asg_device(nullptr);
            }
            if (devices != nullptr) {
                devices->stop();
            }
            if (gpu_sup != nullptr) {
                gpu_sup->shutdown();
            }
        }
    } cleanup_guard{vm.get(), devices.get(), gpu_sup.get(), true};

    devices->start();
    vm->start();

    // Connect PrivateAdbSupervisor and wait for sys.boot_completed=1 (strictly unprivileged).
    auto adb_shell = [&](std::wstring_view cmd, uint32_t timeout_ms = 15000u) {
        const std::array<std::wstring_view, 2> args{L"shell", cmd};
        return adb_sup->run_for_device(kAdbPort, args, timeout_ms);
    };

    bool boot_completed = false;
    const auto boot_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (std::chrono::steady_clock::now() < boot_deadline) {
        const std::array<std::wstring_view, 2> conn_args{L"connect", serial_id};
        (void)adb_sup->run_server_command(conn_args, 5000u);
        const auto bc = adb_shell(L"getprop sys.boot_completed", 5000u);
        if (bc.has_value() && bc->exit_code == 0 && trim_str(bc->stdout_text) == "1") {
            boot_completed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!boot_completed) {
        std::lock_guard lock(serial_mu);
        INFO("shipping_serial_tail=" << serial_log.substr(
            serial_log.size() > 4000u ? serial_log.size() - 4000u : 0u));
    }
    REQUIRE(boot_completed);

    // 2. Issue #10 shipping security properties & adb root refusal (unprivileged uid=2000).
    const auto id_before = adb_shell(L"id");
    REQUIRE(id_before.has_value());
    REQUIRE(id_before->exit_code == 0);
    REQUIRE(id_before->stdout_text.find("uid=2000(shell)") != std::string::npos);

    const auto getprop = [&](std::wstring_view prop) -> std::string {
        const auto res = adb_shell(std::wstring(L"getprop ") + std::wstring(prop), 8000u);
        REQUIRE(res.has_value());
        REQUIRE(res->exit_code == 0);
        return trim_str(res->stdout_text);
    };

    const std::string build_type = getprop(L"ro.build.type");
    const std::string build_tags = getprop(L"ro.build.tags");
    const std::string debuggable = getprop(L"ro.debuggable");
    const std::string ro_secure = getprop(L"ro.secure");
    const std::string adb_secure = getprop(L"ro.adb.secure");
    const std::string display_id = getprop(L"ro.build.display.id");
    const std::string fingerprint = getprop(L"ro.build.fingerprint");
    INFO("type=" << build_type << " tags=" << build_tags << " debuggable=" << debuggable
                 << " secure=" << ro_secure << " adb_secure=" << adb_secure
                 << " display_id=" << display_id << " fp=" << fingerprint);
    REQUIRE(build_type == "user");
    REQUIRE(build_tags == "release-keys");
    REQUIRE(debuggable == "0");
    REQUIRE(ro_secure == "1");
    REQUIRE(adb_secure == "1");
    REQUIRE(fingerprint.starts_with("QivPlayer/qivplayer_x86_64/qivplayer:"));
    REQUIRE(fingerprint.ends_with(":user/release-keys"));
    REQUIRE(display_id.find("userdebug") == std::string::npos);
    REQUIRE(display_id.find("test-keys") == std::string::npos);

    const std::array<std::wstring_view, 1> root_args{L"root"};
    const auto root_res = adb_sup->run_for_device(kAdbPort, root_args, 10000u);
    REQUIRE(root_res.has_value());
    const std::string root_combined = root_res->stdout_text + " " + root_res->stderr_text;
    INFO("adb_root_resp rc=" << root_res->exit_code << " out=[" << root_combined << "]");
    REQUIRE((root_res->exit_code != 0 ||
             root_combined.find("production builds") != std::string::npos ||
             root_combined.find("cannot run as root") != std::string::npos));
    const auto id_after = adb_shell(L"id");
    REQUIRE(id_after.has_value());
    REQUIRE(id_after->exit_code == 0);
    REQUIRE(id_after->stdout_text.find("uid=2000(shell)") != std::string::npos);
    REQUIRE(id_after->stdout_text.find("uid=0(") == std::string::npos);

    // 3. Zero su, magisk, QivRoot, or debug/test APKs; consumer prebuilts present.
    const auto su_path_check = adb_shell(
        L"sh -c 'if [ -e /system/bin/su ] || [ -e /system/xbin/su ]; then echo PRESENT; else echo ABSENT; fi'");
    REQUIRE(su_path_check.has_value());
    REQUIRE(trim_str(su_path_check->stdout_text) == "ABSENT");
    const auto which_su = adb_shell(L"which su");
    REQUIRE(which_su.has_value());
    REQUIRE(which_su->exit_code != 0);
    const auto which_magisk = adb_shell(L"which magisk");
    REQUIRE(which_magisk.has_value());
    REQUIRE(which_magisk->exit_code != 0);

    const auto pkgs_res = adb_shell(L"pm list packages", 25000u);
    REQUIRE(pkgs_res.has_value());
    REQUIRE(pkgs_res->exit_code == 0);
    std::string pkgs_lower = pkgs_res->stdout_text;
    std::transform(pkgs_lower.begin(), pkgs_lower.end(), pkgs_lower.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    static constexpr std::array<std::string_view, 12> kForbiddenPackages = {
        "qivtest", "qivvk", "qivhalprobe", "qivpagesize", "qivgnss", "qivvideo",
        "qivarm64game", "qivgles32", "qivvk3d", "com.qivplayer.qivroot",
        "com.topjohnwu.magisk", "com.qivplayer.rootprobe",
    };
    for (const auto bad_pkg : kForbiddenPackages) {
        INFO("forbidden_pkg=" << bad_pkg);
        REQUIRE(pkgs_lower.find(bad_pkg) == std::string::npos);
    }
    REQUIRE(pkgs_lower.find("package:android") != std::string::npos);
    REQUIRE(pkgs_lower.find("package:com.android.webview") != std::string::npos);
    REQUIRE(pkgs_lower.find("package:org.chromium.chrome") != std::string::npos);
    REQUIRE(pkgs_lower.find("package:com.qivplayer.appcloner") != std::string::npos);

    // 4. SELinux Enforcing + shipping kernel hardening verified live via /proc/config.gz (Review Focus #3).
    const auto enforce_res = adb_shell(L"getenforce");
    REQUIRE(enforce_res.has_value());
    REQUIRE(trim_str(enforce_res->stdout_text) == "Enforcing");
    const auto enforce_file = adb_shell(L"cat /sys/fs/selinux/enforce");
    REQUIRE(enforce_file.has_value());
    REQUIRE(trim_str(enforce_file->stdout_text) == "1");

    const auto kcfg_res = adb_shell(L"zcat /proc/config.gz", 15000u);
    REQUIRE(kcfg_res.has_value());
    REQUIRE(kcfg_res->exit_code == 0);
    std::string kcfg;
    kcfg.reserve(kcfg_res->stdout_text.size() + 2u);
    kcfg.push_back('\n');
    for (const char ch : kcfg_res->stdout_text) {
        if (ch != '\r') {
            kcfg.push_back(ch);
        }
    }
    kcfg.push_back('\n');
    INFO("kcfg_bytes=" << kcfg.size());
    REQUIRE(kcfg.size() > 1024u);
    REQUIRE(kcfg.find("\nCONFIG_SECURITY_SELINUX=y\n") != std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_RANDOMIZE_BASE=y\n") != std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_QIV_CAMERA=y\n") != std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_QIV_GNSS=y\n") != std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_QIV_VIDEO=y\n") != std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_CRYPTO_ZSTD=y\n") != std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_DEBUG_FS=y\n") == std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_DEBUG_FS=m\n") == std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_USER_NS=y\n") == std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_USER_NS=m\n") == std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_SECURITY_SELINUX_DEVELOP=y\n") == std::string::npos);
    REQUIRE(kcfg.find("\nCONFIG_SECURITY_SELINUX_DEVELOP=m\n") == std::string::npos);

    {
        std::lock_guard lock(serial_mu);
        REQUIRE(serial_log.find("permissive=1") == std::string::npos);
        const auto qiv_avcs = qiv::phase7b::find_qiv_avc_denials_in_serial_log(serial_log);
        INFO("shipping_serial_qiv_avc_count=" << qiv_avcs.size());
        if (!qiv_avcs.empty()) {
            INFO("first_shipping_serial_qiv_avc=" << qiv_avcs.front());
        }
        REQUIRE(qiv_avcs.empty());
    }

    // 5. 100% AIDL vendor HAL inventory (0 HIDL VINTF manifest entries, all QivPlayer AIDL services live).
    const auto vintf_res = adb_shell(
        L"sh -c 'find /vendor/etc/vintf/manifest* -type f -name \"*.xml\" -exec cat {} + 2>/dev/null || true'",
        10000u);
    REQUIRE(vintf_res.has_value());
    REQUIRE(vintf_res->exit_code == 0);
    INFO("shipping_vendor_vintf_bytes=" << vintf_res->stdout_text.size());
    REQUIRE_FALSE(trim_str(vintf_res->stdout_text).empty());
    REQUIRE_FALSE(qiv::phase7b::contains_hidl_vintf_entry(vintf_res->stdout_text));

    const auto svc_res = adb_shell(L"service list", 20000u);
    REQUIRE(svc_res.has_value());
    REQUIRE(svc_res->exit_code == 0);
    const std::string& svc_list = svc_res->stdout_text;
    static constexpr std::array<std::string_view, 15> kRequiredAidlServices = {
        "android.hardware.graphics.allocator.IAllocator",
        "android.hardware.graphics.composer3.IComposer",
        "android.hardware.camera.provider.ICameraProvider/internal/0",
        "android.hardware.gnss.IGnss/default",
        "android.hardware.health.IHealth/default",
        "android.hardware.sensors.ISensors/default",
        "android.hardware.thermal.IThermal/default",
        "android.hardware.power.IPower/default",
        "android.hardware.memtrack.IMemtrack/default",
        "android.hardware.media.c2.IComponentStore/default",
        "android.hardware.wifi.supplicant.ISupplicant/default",
        "android.hardware.radio.data.IRadioData/slot1",
        "android.hardware.security.keymint.IKeyMintDevice",
        "android.hardware.gatekeeper.IGatekeeper",
        "android.hardware.drm.IDrmFactory",
    };
    for (const auto svc : kRequiredAidlServices) {
        INFO("required_aidl_svc=" << svc);
        REQUIRE(svc_list.find(svc) != std::string::npos);
    }

    // 6. Phase 7B upright orientation lock, 120Hz VSync phase, WebView, ETC1, and Vulkan 1.3 / GLES 3.2.
    std::string fixed_rot;
    std::string ign_ori;
    for (int i = 0; i < 16; ++i) {
        const auto fr = adb_shell(L"cmd window fixed-to-user-rotation", 8000u);
        const auto io = adb_shell(L"cmd window get-ignore-orientation-request", 8000u);
        fixed_rot = fr.has_value() ? trim_str(fr->stdout_text) : "";
        ign_ori = io.has_value() ? trim_str(io->stdout_text) : "";
        if (fixed_rot.find("enabled") != std::string::npos &&
            ign_ori.find("true") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("fixed_rot=" << fixed_rot << " ign_ori=" << ign_ori);
    REQUIRE(fixed_rot.find("enabled") != std::string::npos);
    REQUIRE(ign_ori.find("true") != std::string::npos);
    REQUIRE(getprop(L"ro.surface_flinger.vsync_sf_event_phase_offset_ns") == "1000000");
    REQUIRE(getprop(L"ro.surface_flinger.vsync_event_phase_offset_ns") == "1000000");

    const auto wv_res = adb_shell(L"dumpsys webviewupdate", 10000u);
    REQUIRE(wv_res.has_value());
    REQUIRE(wv_res->stdout_text.find("Current WebView package") != std::string::npos);
    REQUIRE(wv_res->stdout_text.find("Current WebView package is null") == std::string::npos);

    const auto sf_res = adb_shell(L"dumpsys SurfaceFlinger", 15000u);
    REQUIRE(sf_res.has_value());
    REQUIRE(sf_res->stdout_text.find("GL_OES_compressed_ETC1_RGB8_texture") != std::string::npos);

    const std::string gles_ver = getprop(L"ro.opengles.version");
    const std::string gpu_sku = getprop(L"ro.boot.product.vendor.sku");
    if (gpu_sup->vulkan_active() && gpu_sup->angle_vulkan_active()) {
        REQUIRE(gles_ver == "196610");
        REQUIRE(gpu_sku == "vk13");
    }

    // 7. Disconnect ADB, measure settled idle CPU, readbacks, HLT exits, teardown & zero orphan adb.exe.
    const std::array<std::wstring_view, 2> disc_args{L"disconnect", serial_id};
    (void)adb_sup->run_server_command(disc_args, 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const double idle_cpu = measure_settled_idle_cpu_pct();
    INFO("shipping_idle_cpu_pct=" << idle_cpu);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(presenter.presented_frame_count() > 0ULL);
    REQUIRE(gpu_sup->telemetry_snapshot().cpu_readbacks == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    const auto stop_t0 = std::chrono::steady_clock::now();
    cleanup_guard.active = false;
    vm->request_stop();
    vm->join();
    gpu_sup->attach_asg_device(nullptr);
    devices->stop();
    gpu_sup->shutdown();
    const double stop_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
    INFO("shipping_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);

    adb_sup_guard.dismiss();
    adb_sup->shutdown();

    bool orphan_free = false;
    for (int i = 0; i < 10; ++i) {
        const auto after_pids = snapshot_adb_pids();
        bool any_new = false;
        for (DWORD pid : after_pids) {
            if (!baseline_adb_pids.contains(pid)) {
                any_new = true;
                break;
            }
        }
        if (!any_new) {
            orphan_free = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    REQUIRE(orphan_free);

    std::printf(
        "[Phase 7B.9 Shipping User Gate] type=%s tags=%s debuggable=%s certs=%zu aidl=15/15 "
        "hidl=0 sku=%s gles=%s idle_cpu=%.3f%% hlt=0 readbacks=0 stop=%.1fms orphan_adb=0\n",
        build_type.c_str(),
        build_tags.c_str(),
        debuggable.c_str(),
        manifest_res->signing_cert_sha256.size(),
        gpu_sku.c_str(),
        gles_ver.c_str(),
        idle_cpu,
        stop_ms);
}
#endif

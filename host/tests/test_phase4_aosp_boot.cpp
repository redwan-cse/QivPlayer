// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"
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

struct ScopedWinHandle {
    HANDLE h = nullptr;
    ScopedWinHandle() = default;
    explicit ScopedWinHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedWinHandle() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
};

struct ProcessResult {
    bool launched = false;
    DWORD exit_code = 1u;
    std::string output;
};

std::wstring locate_executable(const wchar_t* exe_name) {
    wchar_t path_buf[MAX_PATH]{};
    const DWORD len = SearchPathW(nullptr, exe_name, nullptr, MAX_PATH, path_buf, nullptr);
    if (len > 0u && len < MAX_PATH) {
        return std::wstring(path_buf, len);
    }
    return {};
}

ProcessResult run_process_capture(
    const std::wstring& exe_path,
    const std::wstring& args,
    DWORD timeout_ms = 20000u) {
    ProcessResult res{};
    if (exe_path.empty()) {
        return res;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &sa, 0u)) {
        return res;
    }
    ScopedWinHandle read_pipe(raw_read);
    ScopedWinHandle write_pipe(raw_write);
    (void)SetHandleInformation(read_pipe.h, HANDLE_FLAG_INHERIT, 0u);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write_pipe.h;
    si.hStdError = write_pipe.h;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmdline = L"\"" + exe_path + L"\"";
    if (!args.empty()) {
        cmdline += L" ";
        cmdline += args;
    }
    std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
    cmd_mut.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        exe_path.c_str(),
        cmd_mut.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    // Close parent's write end so ReadFile hits EOF when child finishes.
    CloseHandle(write_pipe.h);
    write_pipe.h = nullptr;
    if (!ok) {
        return res;
    }
    res.launched = true;
    ScopedWinHandle proc_h(pi.hProcess);
    ScopedWinHandle thread_h(pi.hThread);

    std::string out;
    auto drain_pipe = [&]() {
        DWORD avail = 0u;
        while (PeekNamedPipe(read_pipe.h, nullptr, 0u, nullptr, &avail, nullptr) && avail > 0u) {
            char buf[4096]{};
            DWORD got = 0u;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf)));
            if (!ReadFile(read_pipe.h, buf, want, &got, nullptr) || got == 0u) {
                break;
            }
            out.append(buf, got);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        drain_pipe();
        const DWORD wait_rc = WaitForSingleObject(proc_h.h, 10u);
        if (wait_rc == WAIT_OBJECT_0) {
            drain_pipe();
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(proc_h.h, 124u);
            (void)WaitForSingleObject(proc_h.h, 2000u);
            drain_pipe();
            break;
        }
    }
    (void)GetExitCodeProcess(proc_h.h, &res.exit_code);
    res.output = std::move(out);
    return res;
}

std::string trim_ascii(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t start = 0u;
    while (start < s.size() && (s[start] == '\r' || s[start] == '\n' || s[start] == ' ' || s[start] == '\t')) {
        ++start;
    }
    return s.substr(start);
}

uint64_t filetime_to_u64(const FILETIME& ft) noexcept {
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

double sample_host_process_cpu_pct(std::chrono::milliseconds duration) {
    SYSTEM_INFO sys_info{};
    GetSystemInfo(&sys_info);
    const double ncpus = static_cast<double>(std::max<DWORD>(1u, sys_info.dwNumberOfProcessors));

    FILETIME c0{}, e0{}, k0{}, u0{};
    FILETIME c1{}, e1{}, k1{}, u1{};
    const auto t0 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0);
    std::this_thread::sleep_for(duration);
    const auto t1 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(GetCurrentProcess(), &c1, &e1, &k1, &u1);

    const double cpu_100ns = static_cast<double>(
        (filetime_to_u64(k1) - filetime_to_u64(k0)) +
        (filetime_to_u64(u1) - filetime_to_u64(u0)));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    if (wall_100ns <= 0.0) {
        return 0.0;
    }
    return (cpu_100ns / (wall_100ns * ncpus)) * 100.0;
}

std::filesystem::path find_aosp_stage_dir() {
    wchar_t env_buf[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"QIV_AOSP_STAGE_DIR", env_buf, 1024);
    if (len > 0 && len < 1024) {
        return std::filesystem::path(env_buf);
    }
    return std::filesystem::path(L"J:\\DevDrive\\qiv-deps\\stage\\aosp16");
}

std::filesystem::path find_guest_bzimage() {
    return std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
}

std::vector<uint8_t> snapshot_d3d11_rgba(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km) {
    if (device == nullptr || context == nullptr || tex == nullptr) {
        return {};
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC sd = desc;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
        return {};
    }
    if (km != nullptr && km->AcquireSync(0, 1000) != S_OK) {
        return {};
    }
    context->CopyResource(staging.Get(), tex);
    if (km != nullptr) {
        (void)km->ReleaseSync(0);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return {};
    }
    std::vector<uint8_t> pixels(static_cast<size_t>(desc.Width) * desc.Height * 4u);
    for (uint32_t y = 0; y < desc.Height; ++y) {
        std::memcpy(
            pixels.data() + static_cast<size_t>(y) * desc.Width * 4u,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(desc.Width) * 4u);
    }
    context->Unmap(staging.Get(), 0);
    return pixels;
}

size_t count_non_black_pixels(const std::vector<uint8_t>& rgba) {
    size_t count = 0;
    for (size_t i = 0; i + 3u < rgba.size(); i += 4u) {
        if (rgba[i] > 8u || rgba[i + 1u] > 8u || rgba[i + 2u] > 8u) {
            ++count;
        }
    }
    return count;
}

// Magenta (R>200, G<40, B>200) is invariant under RGBA vs BGRA channel order.
size_t count_magenta_pixels(const std::vector<uint8_t>& px) {
    size_t count = 0;
    for (size_t i = 0; i + 3u < px.size(); i += 4u) {
        if (px[i] > 200u && px[i + 1u] < 40u && px[i + 2u] > 200u) {
            ++count;
        }
    }
    return count;
}

size_t count_diff_pixels(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    const size_t n = std::min(a.size(), b.size());
    size_t diff = 0;
    for (size_t i = 0; i + 3u < n; i += 4u) {
        const int d0 = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        const int d1 = std::abs(static_cast<int>(a[i + 1u]) - static_cast<int>(b[i + 1u]));
        const int d2 = std::abs(static_cast<int>(a[i + 2u]) - static_cast<int>(b[i + 2u]));
        if (d0 + d1 + d2 > 48) {
            ++diff;
        }
    }
    return diff;
}

} // namespace

TEST_CASE("Android launch profile parser and staging directory planner validate inputs cleanly", "[phase4][profile]") {
    using qiv::app::AndroidProfile;
    using qiv::app::build_android_launch_plan;
    using qiv::app::parse_android_profile;

    REQUIRE(parse_android_profile("low") == AndroidProfile::Low);
    REQUIRE(parse_android_profile("desktop") == AndroidProfile::Desktop);
    REQUIRE_FALSE(parse_android_profile("ultra").has_value());
    REQUIRE_FALSE(parse_android_profile("").has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "qiv_phase4_profile_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // Missing staged images -> clean diagnostic error.
    auto missing = build_android_launch_plan(tmp_dir, tmp_dir / "bzImage", AndroidProfile::Low, 5555u);
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().find("Missing") != std::string::npos);

    // Populate stub files and verify Low & Desktop profiles.
    for (const char* name : {
             "bzImage", "android-ramdisk.cpio.gz",
             "system.erofs.img", "vendor.erofs.img", "userdata.ext4.img"}) {
        std::ofstream f(tmp_dir / name, std::ios::binary);
        f << "stub";
    }

    auto low_plan = build_android_launch_plan(tmp_dir, tmp_dir / "bzImage", AndroidProfile::Low, 5555u);
    REQUIRE(low_plan.has_value());
    REQUIRE(low_plan->vcpu_count == 2u);
    REQUIRE(low_plan->initial_ram_mb == 1024u);
    REQUIRE(low_plan->max_ram_mb == 2048u);
    REQUIRE(low_plan->min_committed_slabs == 8u);
    REQUIRE(low_plan->adb_port == 5555u);
    REQUIRE(low_plan->cmdline.find("androidboot.qiv_low_ram=1") != std::string::npos);
    REQUIRE(low_plan->cmdline.find("kernelcore=384M") != std::string::npos);

    auto desktop_plan = build_android_launch_plan(tmp_dir, tmp_dir / "bzImage", AndroidProfile::Desktop, 5555u);
    REQUIRE(desktop_plan.has_value());
    REQUIRE(desktop_plan->vcpu_count == 4u);
    REQUIRE(desktop_plan->initial_ram_mb == 2048u);
    REQUIRE(desktop_plan->max_ram_mb == 4096u);
    REQUIRE(desktop_plan->min_committed_slabs == 12u);
    REQUIRE(desktop_plan->cmdline.find("androidboot.qiv_low_ram=0") != std::string::npos);
    REQUIRE(desktop_plan->cmdline.find("kernelcore=512M") != std::string::npos);

    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("Phase 4 Gate: Stripped AOSP 16 boots to Launcher UI via ANGLE zero-copy, passes loopback ADB & balloon reclaim", "[phase4][aosp][hw]") {
    const auto stage_dir = find_aosp_stage_dir();
    const auto bzimage = find_guest_bzimage();
    wchar_t req_buf[16]{};
    const bool strict_gate = (GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE4_AOSP", req_buf, 16) > 0u);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, 5555u);
    if (!plan_res.has_value()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images not present yet (" + plan_res.error() +
                 "); run tools/setup_phase4_aosp_env.ps1 + sync_aosp16.sh + build_aosp16.sh");
        }
        FAIL(plan_res.error());
    }
    const auto& plan = *plan_res;

    // Never mutate the staged template userdata.ext4.img in-place during tests.
    struct TempUserdataCopy {
        std::filesystem::path path;
        ~TempUserdataCopy() {
            if (!path.empty()) {
                std::error_code ec;
                std::filesystem::remove(path, ec);
            }
        }
    } temp_userdata{};
    {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        temp_userdata.path = std::filesystem::temp_directory_path() /
                             ("qiv_phase4_userdata_" + std::to_string(tick) + ".ext4.img");
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata.path,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 4 AOSP 16 Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());
    auto comp_res = qiv::shell::D3D11Compositor::create(sc_res->device());
    REQUIRE(comp_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    // Phase 4 boots without qiv_net; skip Phase 6A Wi-Fi connect retries during idle CPU measurement.
    vcfg.cmdline = plan.cmdline + " androidboot.qiv_net_mode=eth";
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        serial_log.push_back(static_cast<char>(ch));
    };

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {temp_userdata.path, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.asg_session_factory = angle->create_session_factory();

    // Pre-pass: factory-initialize virgin temp userdata.ext4.img once and provision host adbkey.pub
    // so the timed cold boot below measures steady-state cold boot (<15s) without mutating stage userdata.
    {
        qiv::gfx::FramePresenter init_presenter;
        auto init_angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &init_presenter);
        REQUIRE(init_angle_res.has_value());
        auto init_angle = std::move(*init_angle_res);
        qiv::devices::DeviceSetConfig init_dcfg = dcfg;
        init_dcfg.asg_session_factory = init_angle->create_session_factory();

        auto init_vm_res = qiv::vmm::Vm::create_and_load(vcfg);
        REQUIRE(init_vm_res.has_value());
        auto init_vm = std::move(*init_vm_res);
        auto init_ds_res = qiv::devices::DeviceSet::create(*init_vm, init_dcfg);
        REQUIRE(init_ds_res.has_value());
        auto init_devices = std::move(*init_ds_res);
        init_devices->start();
        init_vm->start();

        bool init_bc = false;
        const auto init_dl = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        while (std::chrono::steady_clock::now() < init_dl) {
            const char cmd[] = "echo QIV_P4_INIT_BC=$(getprop sys.boot_completed)\n";
            init_vm->send_serial_input(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::lock_guard lock(serial_mu);
            if (serial_log.find("QIV_P4_INIT_BC=1") != std::string::npos) {
                init_bc = true;
                break;
            }
        }
        REQUIRE(init_bc);

        wchar_t up_buf[512]{};
        const DWORD ulen = GetEnvironmentVariableW(L"USERPROFILE", up_buf, 512);
        if (ulen > 0u && ulen < 512u) {
            const auto pub_path = std::filesystem::path(up_buf) / ".android" / "adbkey.pub";
            if (std::ifstream in(pub_path); in) {
                std::string pub_line;
                std::getline(in, pub_line);
                pub_line = trim_ascii(pub_line);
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
                            init_vm->send_serial_input(std::span<const uint8_t>(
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
                        "sync; echo QIV_P4_ADB_KEY_OK\"\n");
                    const auto kdl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
                    while (std::chrono::steady_clock::now() < kdl) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(150));
                        std::lock_guard lock(serial_mu);
                        if (serial_log.find("QIV_P4_ADB_KEY_OK") != std::string::npos) {
                            break;
                        }
                    }
                }
            }
        }

        init_vm->request_stop();
        init_vm->join();
        init_devices->stop();
        {
            std::lock_guard lock(serial_mu);
            serial_log.clear();
        }
    }

    const auto boot_start = std::chrono::steady_clock::now();
    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    INFO((vm_res.has_value() ? std::string("OK") : vm_res.error()));
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    INFO((ds_res.has_value() ? std::string("OK") : ds_res.error()));
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    devices->start();
    vm->start();

    // Gate 1: Cold boot to non-blank zero-copy frame + sys.boot_completed=1 + 0 HLT exits.
    bool got_non_black_frame = false;
    double first_frame_sec = 0.0;
    const auto frame_dl = boot_start + std::chrono::seconds(35);
    while (std::chrono::steady_clock::now() < frame_dl) {
        auto f = presenter.latest();
        if (f.texture != nullptr && f.width > 0u && f.height > 0u) {
            const auto px = snapshot_d3d11_rgba(
                sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
            if (count_non_black_pixels(px) > 1000u) {
                got_non_black_frame = true;
                first_frame_sec = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - boot_start)
                                      .count();
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    INFO("first_frame_sec=" << first_frame_sec << " presented=" << presenter.presented_frame_count());
    REQUIRE(got_non_black_frame);
    REQUIRE(angle->cpu_readback_count() == 0u);
    REQUIRE(devices->balloon_device() != nullptr);

    bool boot_completed = false;
    double boot_completed_sec = 0.0;
    const auto bc_dl = boot_start + std::chrono::seconds(40);
    while (std::chrono::steady_clock::now() < bc_dl) {
        const char cmd[] = "echo QIV_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_BC=1") != std::string::npos) {
            boot_completed = true;
            boot_completed_sec = std::chrono::duration<double>(
                                     std::chrono::steady_clock::now() - boot_start)
                                     .count();
            break;
        }
    }
    if (!boot_completed) {
        std::lock_guard lock(serial_mu);
        const auto log_path = std::filesystem::temp_directory_path() / "qiv_phase4_serial.log";
        if (std::ofstream out(log_path, std::ios::binary | std::ios::trunc); out) {
            out.write(serial_log.data(), static_cast<std::streamsize>(serial_log.size()));
        }
    }
    const auto exit_stats = vm->aggregate_exit_stats();
    INFO("boot_completed_sec=" << boot_completed_sec << " halt_exits=" << exit_stats.halt_exits);
    REQUIRE(boot_completed);
    REQUIRE(boot_completed_sec < 15.0);
    REQUIRE(exit_stats.halt_exits == 0u);

    // Gate 3a: Verify ADB port 5555 is bound STRICTLY to 127.0.0.1 (never 0.0.0.0 or [::]).
    const std::wstring netstat_exe = locate_executable(L"netstat.exe");
    REQUIRE_FALSE(netstat_exe.empty());
    const auto ns = run_process_capture(netstat_exe, L"-ano");
    REQUIRE(ns.launched);
    REQUIRE(ns.output.find("127.0.0.1:5555") != std::string::npos);
    REQUIRE(ns.output.find("0.0.0.0:5555") == std::string::npos);
    REQUIRE(ns.output.find("[::]:5555") == std::string::npos);

    // Gate 3b: Loopback ADB connect, ro.adb.secure == 1, logcat, and streamed APK install.
    const std::wstring adb_exe = locate_executable(L"adb.exe");
    REQUIRE_FALSE(adb_exe.empty());
    bool adb_connected = false;
    for (int attempt = 0; attempt < 15; ++attempt) {
        (void)run_process_capture(adb_exe, L"disconnect 127.0.0.1:5555", 5000u);
        (void)run_process_capture(adb_exe, L"connect 127.0.0.1:5555", 5000u);
        const auto sec_probe = run_process_capture(
            adb_exe, L"-s 127.0.0.1:5555 shell getprop ro.adb.secure", 5000u);
        if (sec_probe.launched && sec_probe.exit_code == 0u && trim_ascii(sec_probe.output) == "1") {
            adb_connected = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb_connected);

    const auto enforce_res = run_process_capture(
        adb_exe, L"-s 127.0.0.1:5555 shell getenforce", 5000u);
    INFO("getenforce=" << enforce_res.output);
    REQUIRE(enforce_res.launched);
    REQUIRE(enforce_res.exit_code == 0u);
    REQUIRE(trim_ascii(enforce_res.output) == "Enforcing");

    const auto logcat_res = run_process_capture(adb_exe, L"-s 127.0.0.1:5555 logcat -d -t 20", 10000u);
    REQUIRE(logcat_res.launched);
    REQUIRE(logcat_res.exit_code == 0u);
    REQUIRE(logcat_res.output.size() > 32u);

    // Dismiss lockscreen if present and verify Launcher3 is active.
    (void)run_process_capture(adb_exe, L"-s 127.0.0.1:5555 shell wm dismiss-keyguard", 5000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Capture Launcher UI pixels via zero-copy FramePresenter.
    std::vector<uint8_t> launcher_px;
    {
        auto f = presenter.latest();
        REQUIRE(f.texture != nullptr);
        launcher_px = snapshot_d3d11_rgba(
            sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
        REQUIRE(count_non_black_pixels(launcher_px) > 1000u);
    }

    // Gate 2: Guest MemTotal/MemAvailable/ZRAM stats + settled idle host CPU < 1.0%.
    const auto stats = devices->balloon_device()->query_guest_stats();
    REQUIRE(stats.has_value());
    REQUIRE(stats->guest_mem_total_kb > 0ULL);
    double idle_cpu_pct = 100.0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        const double pct = sample_host_process_cpu_pct(std::chrono::seconds(2));
        idle_cpu_pct = std::min(idle_cpu_pct, pct);
        if (idle_cpu_pct < 1.0) {
            break;
        }
    }
    INFO("guest_mem_total_kb=" << stats->guest_mem_total_kb
         << " guest_mem_avail_kb=" << stats->guest_mem_avail_kb
         << " guest_zram_used_kb=" << stats->guest_zram_used_kb
         << " idle_cpu_pct=" << idle_cpu_pct);
    REQUIRE(idle_cpu_pct < 1.0);

    // Gate 4: Streamed adb install + launch QivTestApk + verify cyan/magenta pixel diff vs Launcher.
    const std::filesystem::path apk_path = stage_dir / "qiv_test_apk.apk";
    REQUIRE(std::filesystem::exists(apk_path));
    const auto install_res = run_process_capture(
        adb_exe, L"-s 127.0.0.1:5555 install -r \"" + apk_path.wstring() + L"\"", 20000u);
    INFO("adb_install_out=" << install_res.output);
    REQUIRE(install_res.launched);
    REQUIRE(install_res.exit_code == 0u);
    REQUIRE(install_res.output.find("Success") != std::string::npos);

    (void)run_process_capture(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.testapk", 5000u);
    const auto start_render = run_process_capture(
        adb_exe,
        L"-s 127.0.0.1:5555 shell am start -W -n com.qivplayer.testapk/android.app.NativeActivity",
        15000u);
    INFO("am_start_render=" << start_render.output);
    REQUIRE(start_render.launched);
    REQUIRE(start_render.exit_code == 0u);

    bool saw_apk_frame = false;
    size_t diff_pixels = 0u;
    size_t magenta_pixels = 0u;
    const auto apk_dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < apk_dl) {
        auto f = presenter.latest();
        if (f.texture != nullptr) {
            const auto apk_px = snapshot_d3d11_rgba(
                sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
            diff_pixels = count_diff_pixels(launcher_px, apk_px);
            magenta_pixels = count_magenta_pixels(apk_px);
            if (diff_pixels > 50000u && magenta_pixels > 50000u) {
                saw_apk_frame = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    INFO("diff_pixels=" << diff_pixels << " magenta_pixels=" << magenta_pixels);
    REQUIRE(saw_apk_frame);
    REQUIRE(angle->cpu_readback_count() == 0u);

    // Run 128 MiB allocation workload, exit app, and reclaim >= 64 MiB Windows commit via qiv_balloon.
    (void)run_process_capture(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.testapk", 5000u);
    (void)run_process_capture(adb_exe, L"-s 127.0.0.1:5555 logcat -c", 5000u);
    const auto start_alloc = run_process_capture(
        adb_exe,
        L"-s 127.0.0.1:5555 shell am start -W -n com.qivplayer.testapk/android.app.NativeActivity --ei alloc_mb 128",
        15000u);
    REQUIRE(start_alloc.launched);
    REQUIRE(start_alloc.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto apk_log = run_process_capture(
        adb_exe, L"-s 127.0.0.1:5555 logcat -d -s QivTestApk:V", 5000u);
    INFO("apk_alloc_log=" << apk_log.output);
    REQUIRE(apk_log.output.find("QIV_TEST_APK_ALLOC_DONE mb=128") != std::string::npos);
    (void)run_process_capture(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.testapk", 5000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    const auto pre_mem = qiv::shell::query_process_memory();
    const auto reclaimed = devices->balloon_device()->request_reclaim_slabs(2u);
    REQUIRE(reclaimed.has_value());
    const auto post_mem = qiv::shell::query_process_memory();
    INFO("pre_commit_mb=" << (static_cast<double>(pre_mem.commit_charge_bytes) / (1024.0 * 1024.0))
         << " post_commit_mb=" << (static_cast<double>(post_mem.commit_charge_bytes) / (1024.0 * 1024.0))
         << " reclaimed_slabs=" << *reclaimed);
    REQUIRE(*reclaimed >= 1u);
    REQUIRE(pre_mem.commit_charge_bytes >= post_mem.commit_charge_bytes + (64ULL << 20));
    REQUIRE(angle->cpu_readback_count() == 0u);

    // Gate 5: Clean VM stop in < 1000 ms with 0 leaked ASG contexts.
    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    if (devices->asg_device() != nullptr) {
        REQUIRE(devices->asg_device()->active_context_count() == 0u);
    }
}

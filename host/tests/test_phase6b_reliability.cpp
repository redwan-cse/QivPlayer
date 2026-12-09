// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/instance_manager.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <WS2tcpip.h>
#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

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
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return res;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring cmdline = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> cmdbuf(cmdline.begin(), cmdline.end());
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

std::wstring locate_exe(const wchar_t* name) {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = SearchPathW(nullptr, name, nullptr, MAX_PATH, buf, nullptr);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(buf, n);
    }
    const std::filesystem::path fallback =
        std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "platform-tools" / name;
    if (std::filesystem::exists(fallback)) {
        return fallback.wstring();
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

bool env_flag_enabled(const wchar_t* name) {
    wchar_t buf[32]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, 32);
    return n > 0 && (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T');
}

std::string trim_str(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == '\r' || s[i] == '\n' || s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return s.substr(i);
}

uint64_t filetime_u64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

double sample_cpu_pct(std::chrono::milliseconds window) {
    FILETIME c0{}, e0{}, k0{}, u0{}, c1{}, e1{}, k1{}, u1{};
    const HANDLE self = GetCurrentProcess();
    (void)GetProcessTimes(self, &c0, &e0, &k0, &u0);
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(window);
    const auto t1 = std::chrono::steady_clock::now();
    (void)GetProcessTimes(self, &c1, &e1, &k1, &u1);
    const uint64_t proc_100ns = (filetime_u64(k1) - filetime_u64(k0)) +
                                (filetime_u64(u1) - filetime_u64(u0));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double cpus = static_cast<double>(si.dwNumberOfProcessors > 0 ? si.dwNumberOfProcessors : 1u);
    return (wall_100ns > 0.0) ? (100.0 * static_cast<double>(proc_100ns) / (wall_100ns * cpus)) : 0.0;
}

void provision_adb_key_via_serial(
    qiv::vmm::Vm& vm,
    std::mutex& serial_mu,
    const std::string& serial_log,
    const char* marker) {
    wchar_t up_buf[512]{};
    const DWORD ulen = GetEnvironmentVariableW(L"USERPROFILE", up_buf, 512);
    if (ulen == 0u || ulen >= 512u) {
        return;
    }
    const auto pub_path = std::filesystem::path(up_buf) / ".android" / "adbkey.pub";
    std::ifstream in(pub_path);
    if (!in) {
        return;
    }
    std::string pub_line;
    std::getline(in, pub_line);
    pub_line = trim_str(pub_line);
    if (const size_t sp = pub_line.find(' '); sp != std::string::npos) {
        pub_line.resize(sp);
    }
    const bool safe_b64 = !pub_line.empty() && std::all_of(
        pub_line.begin(), pub_line.end(), [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
        });
    if (!safe_b64) {
        return;
    }
    auto send_chunked = [&](std::string_view s) {
        for (size_t off = 0u; off < s.size(); off += 12u) {
            const size_t n = std::min<size_t>(12u, s.size() - off);
            vm.send_serial_input(std::span<const uint8_t>(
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
        std::string("su 0 sh -c \"printf '\\n' >> /data/misc/adb/adb_keys; "
                    "chown system:shell /data/misc/adb/adb_keys; chmod 0640 /data/misc/adb/adb_keys; "
                    "restorecon /data/misc/adb/adb_keys 2>/dev/null; sync; echo ") +
        marker + "\"\n");
    const auto kdl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < kdl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        std::lock_guard lock(serial_mu);
        if (serial_log.find(marker) != std::string::npos) {
            break;
        }
    }
}

template <typename FrameT>
size_t count_distinct_sampled_colors(
    ID3D11Device* dev,
    ID3D11DeviceContext* ctx,
    const FrameT& frame) {
    if (dev == nullptr || ctx == nullptr || frame.srv == nullptr || frame.width == 0u || frame.height == 0u) {
        return 0u;
    }
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    frame.srv->GetResource(&res);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
    if (!res || FAILED(res.As(&src_tex))) {
        return 0u;
    }
    D3D11_TEXTURE2D_DESC desc{};
    src_tex->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC sdesc = desc;
    sdesc.Usage = D3D11_USAGE_STAGING;
    sdesc.BindFlags = 0u;
    sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sdesc.MiscFlags = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sdesc, nullptr, &staging))) {
        return 0u;
    }
    if (frame.keyed_mutex != nullptr) {
        if (frame.keyed_mutex->AcquireSync(0u, 1000u) != S_OK) {
            return 0u;
        }
    }
    ctx->CopyResource(staging.Get(), src_tex.Get());
    if (frame.keyed_mutex != nullptr) {
        (void)frame.keyed_mutex->ReleaseSync(0u);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
        return 0u;
    }
    std::set<uint32_t> colors;
    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    const uint32_t step_x = std::max<uint32_t>(1u, desc.Width / 32u);
    const uint32_t step_y = std::max<uint32_t>(1u, desc.Height / 32u);
    for (uint32_t y = 0u; y < desc.Height; y += step_y) {
        const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(y) * mapped.RowPitch);
        for (uint32_t x = 0u; x < desc.Width; x += step_x) {
            // Quantize to 6 bits/channel so subtle UI gradients count cleanly without noise.
            const uint32_t px = row[x] & 0x00FCFCFCu;
            colors.insert(px);
        }
    }
    ctx->Unmap(staging.Get(), 0u);
    return colors.size();
}

struct BandColorStats {
    double non_black_ratio = 0.0;
    double red_dominant_ratio = 0.0;
    uint64_t bright_neutral_pixels = 0u;
    size_t distinct_colors = 0u;
};

template <typename FrameT>
BandColorStats measure_band_color_stats(
    ID3D11Device* dev,
    ID3D11DeviceContext* ctx,
    const FrameT& frame,
    double y0_frac,
    double y1_frac) {
    BandColorStats stats{};
    if (dev == nullptr || ctx == nullptr || frame.srv == nullptr || frame.width == 0u || frame.height == 0u) {
        return stats;
    }
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    frame.srv->GetResource(&res);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
    if (!res || FAILED(res.As(&src_tex))) {
        return stats;
    }
    D3D11_TEXTURE2D_DESC desc{};
    src_tex->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC sdesc = desc;
    sdesc.Usage = D3D11_USAGE_STAGING;
    sdesc.BindFlags = 0u;
    sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sdesc.MiscFlags = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sdesc, nullptr, &staging))) {
        return stats;
    }
    if (frame.keyed_mutex != nullptr) {
        if (frame.keyed_mutex->AcquireSync(0u, 1000u) != S_OK) {
            return stats;
        }
    }
    ctx->CopyResource(staging.Get(), src_tex.Get());
    if (frame.keyed_mutex != nullptr) {
        (void)frame.keyed_mutex->ReleaseSync(0u);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped))) {
        return stats;
    }
    const bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    const uint32_t y_start = static_cast<uint32_t>(std::clamp(y0_frac, 0.0, 1.0) * desc.Height);
    const uint32_t y_end = static_cast<uint32_t>(std::clamp(y1_frac, 0.0, 1.0) * desc.Height);
    const uint32_t step_x = std::max<uint32_t>(1u, desc.Width / 96u);
    const uint32_t step_y = std::max<uint32_t>(1u, desc.Height / 96u);
    uint64_t total = 0u;
    uint64_t non_black = 0u;
    uint64_t red_dominant = 0u;
    std::set<uint32_t> colors;
    for (uint32_t y = y_start; y < y_end; y += step_y) {
        const uint8_t* row = base + static_cast<size_t>(y) * mapped.RowPitch;
        for (uint32_t x = 0u; x < desc.Width; x += step_x) {
            const uint8_t* px = row + static_cast<size_t>(x) * 4u;
            const uint8_t r = is_bgra ? px[2] : px[0];
            const uint8_t g = px[1];
            const uint8_t b = is_bgra ? px[0] : px[2];
            ++total;
            if (r > 16u || g > 16u || b > 16u) {
                ++non_black;
            }
            if (r >= 140u && static_cast<int>(r) > static_cast<int>(g) + 80 &&
                static_cast<int>(r) > static_cast<int>(b) + 80) {
                ++red_dominant;
            }
            if (r > 200u && g > 200u && b > 200u) {
                ++stats.bright_neutral_pixels;
            }
            const uint32_t q = ((static_cast<uint32_t>(r) & 0xFCu) << 16u) |
                               ((static_cast<uint32_t>(g) & 0xFCu) << 8u) |
                               (static_cast<uint32_t>(b) & 0xFCu);
            colors.insert(q);
        }
    }
    ctx->Unmap(staging.Get(), 0u);
    if (total > 0u) {
        stats.non_black_ratio = static_cast<double>(non_black) / static_cast<double>(total);
        stats.red_dominant_ratio = static_cast<double>(red_dominant) / static_cast<double>(total);
    }
    stats.distinct_colors = colors.size();
    return stats;
}

} // namespace

TEST_CASE("Phase 6B Reliability Gate: 1920x1080@280dpi HWC3, Chromium, Fossify Gallery, 4 MiB Wi-Fi TCP, SSRF, and <1% idle CPU", "[phase6b][hw]") {
    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool required = env_flag_enabled(L"QIV_REQUIRE_PHASE6B_RELIABILITY");

    if (!required ||
        !std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(stage_dir / "vendor.erofs.img") ||
        !std::filesystem::exists(stage_dir / "userdata.ext4.img") ||
        !std::filesystem::exists(bzimage) ||
        adb_exe.empty()) {
        SKIP("Set QIV_REQUIRE_PHASE6B_RELIABILITY=1 with staged AOSP 16 + adb.exe to run Phase 6B Reliability Gate.");
    }

    TempDir tmp("qiv_phase6b_rel");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "QivPhase6B", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    REQUIRE(cfg.width == 1920u);
    REQUIRE(cfg.height == 1080u);
    REQUIRE(cfg.dpi == 280u);
    REQUIRE(cfg.refresh_hz == 60u);
    cfg.adb_port = 15570u;

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id));
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6B Reliability Gate";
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
    dcfg.net_cfg.guest_mac = cfg.mac_addr;
    dcfg.asg_session_factory = vk->create_session_factory(angle.get());

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    vk->set_asg_device(devices->asg_device());
    devices->start();
    vm->start();

    struct VmGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::gfx::VulkanBackend* vk = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        bool active = true;
        ~VmGuard() {
            if (!active) {
                return;
            }
            if (vm != nullptr) { vm->request_stop(); vm->join(); }
            if (vk != nullptr) { vk->set_asg_device(nullptr); }
            if (devices != nullptr) { devices->stop(); }
        }
    } guard{vm.get(), vk.get(), devices.get(), true};

    bool boot_completed = false;
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (std::chrono::steady_clock::now() < boot_dl) {
        const char cmd[] = "echo QIV_6B_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_6B_BC=1") != std::string::npos) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);

    provision_adb_key_via_serial(*vm, serial_mu, serial_log, "QIV_6B_ADB_OK");

    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 25000u) -> ProcOut {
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

    // 0. Verify SELinux Enforcing mode and zero blocking QivPlayer AVCs.
    const auto enforce_mode = trim_str(adb_shell(L"getenforce", 5000u).output);
    INFO("getenforce=" << enforce_mode);
    REQUIRE(enforce_mode == "Enforcing");

    // 1. Dynamic HWC3 1920x1080 @ 280 dpi verification + Launcher3QuickStep running.
    const auto wm_size = trim_str(adb_shell(L"wm size").output);
    const auto wm_density = trim_str(adb_shell(L"wm density").output);
    const auto launcher_pid = trim_str(adb_shell(L"pidof com.android.launcher3", 5000u).output);
    INFO("wm_size=" << wm_size << " wm_density=" << wm_density << " launcher_pid=" << launcher_pid);
    REQUIRE(wm_size.find("Physical size: 1920x1080") != std::string::npos);
    REQUIRE(wm_density.find("Physical density: 280") != std::string::npos);
    REQUIRE_FALSE(launcher_pid.empty());

    // 2. Verify Chromium (Cromite) & Fossify Gallery installed, placeholder Browser2/Gallery2 gone, zero Google APKs.
    const auto pkgs = adb_shell(L"pm list packages").output;
    REQUIRE(pkgs.find("org.cromite.cromite") != std::string::npos);
    REQUIRE(pkgs.find("org.fossify.gallery") != std::string::npos);
    REQUIRE(pkgs.find("com.android.webview") != std::string::npos);
    REQUIRE(pkgs.find("org.chromium.webview_shell") == std::string::npos);
    REQUIRE(pkgs.find("com.android.gallery3d") == std::string::npos);
    REQUIRE(pkgs.find("com.android.vending") == std::string::npos);
    REQUIRE(pkgs.find("com.google.android.gms") == std::string::npos);

    // 3. Wait for virtual Wi-Fi wlan0 IPv4 lease + netd default route, verify SSRF drop
    //    (link-local + RFC 1918), and run a 4 MiB HTTP/TCP transfer over Wi-Fi without ICMP echo.
    bool wlan_up = false;
    const auto wifi_dl = std::chrono::steady_clock::now() + std::chrono::seconds(35);
    while (std::chrono::steady_clock::now() < wifi_dl) {
        const auto addr_out = adb_shell(L"ip addr show wlan0").output;
        if (addr_out.find("10.0.2.15/24") != std::string::npos) {
            const auto route_out = adb_shell(L"ip route get 1.1.1.1").output;
            if (route_out.find("10.0.2.2") != std::string::npos) {
                wlan_up = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("wlan_up=" << wlan_up);
    REQUIRE(wlan_up);

    // Verify SSRF drops for both cloud metadata link-local (169.254.169.254) and RFC 1918 LAN (192.168.1.1).
    const uint64_t ssrf_before = devices->net_device()->dropped_ssrf_packets();
    (void)adb_shell(L"ping -c 1 -W 1 169.254.169.254");
    const uint64_t ssrf_after_ll = devices->net_device()->dropped_ssrf_packets();
    REQUIRE(ssrf_after_ll > ssrf_before);
    (void)adb_shell(L"ping -c 1 -W 1 192.168.1.1");
    const uint64_t ssrf_after_lan = devices->net_device()->dropped_ssrf_packets();
    REQUIRE(ssrf_after_lan > ssrf_after_ll);

    // Resolve speed.cloudflare.com IPv4 via host DNS (no ICMP echo requirement).
    std::string cf_ipv4;
    {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* res = nullptr;
            if (getaddrinfo("speed.cloudflare.com", "80", &hints, &res) == 0 && res != nullptr) {
                for (const addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
                    if (cur->ai_family == AF_INET && cur->ai_addr != nullptr) {
                        const auto* sin = reinterpret_cast<const sockaddr_in*>(cur->ai_addr);
                        const uint32_t ipv4_host = ntohl(sin->sin_addr.s_addr);
                        if (auto safe_ip = qiv::devices::format_allowed_egress_ipv4(ipv4_host);
                            safe_ip.has_value()) {
                            cf_ipv4 = std::move(*safe_ip);
                            break;
                        }
                    }
                }
                freeaddrinfo(res);
            }
            WSACleanup();
        }
    }
    INFO("cf_ipv4=" << cf_ipv4);
    REQUIRE_FALSE(cf_ipv4.empty());

    const std::wstring w_ip(cf_ipv4.begin(), cf_ipv4.end());
    const auto dl_res = adb_shell(
        L"(echo R0VUIC9fX2Rvd24/Ynl0ZXM9NDE5NDMwNCBIVFRQLzEuMQ0KSG9zdDogc3BlZWQuY2xvdWRmbGFyZS5jb20NCkNvbm5lY3Rpb246IGNsb3NlDQoNCg== | base64 -d; sleep 3) | nc " +
            w_ip + L" 80 > /data/local/tmp/dl4m.bin 2>/data/local/tmp/dl4m.err; "
                   L"echo BYTES=$(wc -c < /data/local/tmp/dl4m.bin); "
                   L"head -n 1 /data/local/tmp/dl4m.bin; "
                   L"head -n 32 /data/local/tmp/dl4m.bin | grep -i content-length; "
                   L"rm -f /data/local/tmp/dl4m.bin /data/local/tmp/dl4m.err",
        40000u);
    uint64_t dl_bytes = 0u;
    if (const auto pos = dl_res.output.find("BYTES="); pos != std::string::npos) {
        dl_bytes = std::strtoull(dl_res.output.c_str() + pos + 6u, nullptr, 10);
    }
    INFO("android_4mib_wifi_dl_bytes=" << dl_bytes << " raw=" << dl_res.output);
    REQUIRE(dl_res.output.find("HTTP/1.1 200") != std::string::npos);
    REQUIRE(dl_res.output.find("4194304") != std::string::npos);
    REQUIRE(dl_bytes >= 4194304ULL);
    REQUIRE(dl_bytes < 4220000ULL);

    // Verify Bluetooth feature is suppressed (prevents com.android.bluetooth crash-loop / RescueParty)
    // and qiv_kbd.kl exposes full URL punctuation (including KEY_DOT = 52 -> PERIOD).
    const auto features = adb_shell(L"pm list features").output;
    INFO("pm_features=" << features);
    REQUIRE(features.find("android.hardware.bluetooth") == std::string::npos);
    const auto kbd_kl = adb_shell(L"su 0 cat /vendor/usr/keylayout/qiv_kbd.kl").output;
    REQUIRE(kbd_kl.find("key 52") != std::string::npos);
    REQUIRE(kbd_kl.find("PERIOD") != std::string::npos);

    // 4. Cold-launch Fossify Gallery and Chromium and verify crash-free live processes
    //    plus real non-black GPU web content rendering in Chromium.
    (void)adb_shell(L"logcat -c");
    REQUIRE(adb_shell(L"monkey -p org.fossify.gallery -c android.intent.category.LAUNCHER 1").exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
    const auto gal_pid = trim_str(adb_shell(L"pidof org.fossify.gallery").output);
    INFO("fossify_gallery_pid=" << gal_pid);
    REQUIRE_FALSE(gal_pid.empty());

    (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard");
    // Pre-mark Cromite FRE complete so ChromeTabbedActivity loads https://example.com directly
    // with zero command-line overrides (identical to interactive user launch).
    (void)adb_shell(
        L"su 0 sh -c 'u=$(stat -c %u:%g /data/data/org.cromite.cromite); "
        L"mkdir -p /data/data/org.cromite.cromite/shared_prefs; "
        L"echo PG1hcD48Ym9vbGVhbiBuYW1lPSJmaXJzdF9ydW5fZmxvdyIgdmFsdWU9InRydWUiLz48L21hcD4K | base64 -d > /data/data/org.cromite.cromite/shared_prefs/org.cromite.cromite_preferences.xml; "
        L"chown -R $u /data/data/org.cromite.cromite/shared_prefs; chmod 660 /data/data/org.cromite.cromite/shared_prefs/org.cromite.cromite_preferences.xml; "
        L"chcon -R $(stat -c %C /data/data/org.cromite.cromite) /data/data/org.cromite.cromite/shared_prefs'");
    // 1) Render a known high-contrast crimson HTML page (#cc2222 bg + white text) via flag-free
    //    GLES 3.0 + EGL_KHR_gl_texture_2D_image so neither a black screen nor a blank-white broken
    //    tile viewport can pass.
    (void)adb_shell(L"logcat -c");
    REQUIRE(adb_shell(L"am start -W -a android.intent.action.VIEW -d 'data:text/html,%3Cbody%20style%3D%22background%3A%23cc2222%3Bcolor%3A%23ffffff%3Bfont-size%3A72px%22%3EHELLO%20QIV%3C%2Fbody%3E' -n org.cromite.cromite/org.chromium.chrome.browser.ChromeTabbedActivity").exit_code == 0u);
    BandColorStats data_stats{};
    const auto data_dl = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (std::chrono::steady_clock::now() < data_dl) {
        data_stats = measure_band_color_stats(
            sc_res->device(), sc_res->context(), presenter.latest(), 0.22, 0.90);
        if (data_stats.red_dominant_ratio >= 0.50 && data_stats.bright_neutral_pixels > 0u) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("data_page non_black=" << data_stats.non_black_ratio
         << " red_dominant=" << data_stats.red_dominant_ratio
         << " bright_neutral=" << data_stats.bright_neutral_pixels
         << " distinct_colors=" << data_stats.distinct_colors);
    REQUIRE(data_stats.non_black_ratio >= 0.80);
    REQUIRE(data_stats.red_dominant_ratio >= 0.50);
    REQUIRE(data_stats.bright_neutral_pixels > 0u);

    // 2) Navigate to live HTTPS https://example.com over virtual Wi-Fi and verify real text/UI
    //    renders (non-black, non-crimson, and multi-color rasterized content rather than a blank canvas).
    REQUIRE(adb_shell(L"am start -W -a android.intent.action.VIEW -d https://example.com -n org.cromite.cromite/org.chromium.chrome.browser.ChromeTabbedActivity").exit_code == 0u);
    BandColorStats web_stats{};
    const auto web_dl = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < web_dl) {
        web_stats = measure_band_color_stats(
            sc_res->device(), sc_res->context(), presenter.latest(), 0.25, 0.90);
        if (web_stats.non_black_ratio >= 0.40 &&
            web_stats.red_dominant_ratio < 0.05 &&
            web_stats.distinct_colors >= 3u) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    const auto chr_pid = trim_str(adb_shell(L"pidof org.cromite.cromite").output);
    const auto chr_err_log = adb_shell(L"logcat -d -s chromium:E libEGL:E QivEGL:W", 15000u).output;
    INFO("cromite_pid=" << chr_pid
         << " web_non_black=" << web_stats.non_black_ratio
         << " web_red=" << web_stats.red_dominant_ratio
         << " web_distinct=" << web_stats.distinct_colors
         << "\nchr_err_log=" << chr_err_log);
    REQUIRE_FALSE(chr_pid.empty());
    REQUIRE(chr_err_log.find("GrContext creation failed") == std::string::npos);
    REQUIRE(chr_err_log.find("eglCreateImage failed") == std::string::npos);
    REQUIRE(chr_err_log.find("SharedImageManager::ProduceSkia") == std::string::npos);
    REQUIRE(chr_err_log.find("EGL_BAD_ACCESS") == std::string::npos);
    REQUIRE(chr_err_log.find("called unimplemented OpenGL ES API") == std::string::npos);
    REQUIRE(web_stats.non_black_ratio >= 0.40);
    REQUIRE(web_stats.red_dominant_ratio < 0.05);
    REQUIRE(web_stats.distinct_colors >= 3u);

    // 4.5. Verify Android AudioFlinger + AIDL Audio HAL (/dev/qiv_audio) end-to-end audio playback
    //      from Cromite WebAudio (click gesture) -> AudioTrack -> AudioFlinger -> Host QivAudioDevice.
    REQUIRE(features.find("android.hardware.audio.output") != std::string::npos);

    const uint64_t audio_frames_before = devices->audio_device()->frames_played();
    (void)adb_shell(L"cmd media_session volume --stream 3 --set 12");
    (void)adb_shell(
        L"am start -W -a android.intent.action.VIEW "
        L"-d 'data:text/html;base64,PGJvZHkgc3R5bGU9ImJhY2tncm91bmQ6IzEwYjk4MTtoZWlnaHQ6MTAwdmgiIG9uY2xpY2s9InZhciBjPW5ldyBBdWRpb0NvbnRleHQoKTt2YXIgbz1jLmNyZWF0ZU9zY2lsbGF0b3IoKTtvLmNvbm5lY3QoYy5kZXN0aW5hdGlvbik7by5zdGFydCgpO3NldFRpbWVvdXQoZnVuY3Rpb24oKXtvLnN0b3AoKTtjLmNsb3NlKCk7fSw4MDApO2RvY3VtZW50LmJvZHkuc3R5bGUuYmFja2dyb3VuZD0nI2VmNDQ0NCc7Ij48L2JvZHk+' "
        L"-n org.cromite.cromite/org.chromium.chrome.browser.ChromeTabbedActivity");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    (void)adb_shell(L"input tap 960 540");
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));

    const uint64_t audio_frames_after = devices->audio_device()->frames_played();
    const uint64_t audio_frames_delta =
        (audio_frames_after >= audio_frames_before) ? (audio_frames_after - audio_frames_before) : 0u;
    const auto audio_dev_ls = adb_shell(L"ls -lZ /dev/qiv_audio", 5000u).output;
    const auto audio_avc = adb_shell(L"su 0 dmesg | grep -E 'qiv_audio|avc.*audio'", 5000u).output;
    const auto audio_hal_log = adb_shell(
        L"logcat -d -s AHAL_Main:D AHAL_ModulePrimary:D AHAL_StreamPrimary:D AHAL_StreamAlsa:D AudioFlinger:I AudioTrack:I AAudio:I",
        10000u).output;
    const auto af_dump = adb_shell(L"dumpsys media.audio_flinger", 10000u).output;
    const auto audio_page_stats = measure_band_color_stats(
        sc_res->device(), sc_res->context(), presenter.latest(), 0.25, 0.90);
    INFO("audio_frames_before=" << audio_frames_before
         << " audio_frames_after=" << audio_frames_after
         << " audio_frames_delta=" << audio_frames_delta
         << " audio_page_red=" << audio_page_stats.red_dominant_ratio
         << "\naudio_dev_ls=" << audio_dev_ls
         << "\naudio_avc=" << audio_avc
         << "\naudio_hal_log=" << audio_hal_log
         << "\naf_dump_head=" << af_dump.substr(0, 2500));
    REQUIRE(audio_hal_log.find("openProxyForAttachedDevice") == std::string::npos);
    REQUIRE(audio_hal_log.find("cannot open device") == std::string::npos);
    REQUIRE(af_dump.find("48000") != std::string::npos);
    REQUIRE(audio_frames_delta >= 4800u);

    const auto crash_log = adb_shell(L"logcat -d -b crash").output;
    const auto qiv_avc_log = adb_shell(
        L"su 0 dmesg | grep -E 'avc:.*denied.*(qiv_asg|qiv_adb|qiv_audio|qiv_setup_wifi|qiv_boot_setup|mapper\\.qiv|berberis)'", 5000u).output;
    INFO("crash_log=" << crash_log << "\nqiv_avc_log=" << qiv_avc_log);
    REQUIRE(crash_log.find("com.android.bluetooth") == std::string::npos);
    REQUIRE(crash_log.find("com.android.launcher3") == std::string::npos);
    REQUIRE(crash_log.find("org.fossify.gallery") == std::string::npos);
    REQUIRE(crash_log.find("org.cromite.cromite") == std::string::npos);
    REQUIRE(trim_str(qiv_avc_log).empty());

    // 5. Return Home, wait briefly for AudioFlinger standby, verify 0 presentation readbacks, <1.0% idle CPU, 0 HLT exits, stop <1000 ms.
    (void)adb_shell(L"input keyevent 3");
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    const uint64_t readbacks = angle->cpu_readback_count() + vk->cpu_readback_count();
    REQUIRE(readbacks == 0u);

    double best_idle_cpu = 100.0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        const double pct = sample_cpu_pct(std::chrono::milliseconds(2000));
        best_idle_cpu = std::min(best_idle_cpu, pct);
        if (best_idle_cpu < 1.0) {
            break;
        }
    }
    std::printf("[Phase 6B Gate] size=1920x1080@280dpi dl_bytes=%llu gal_pid=%s chr_pid=%s audio_frames=%llu idle_cpu=%.3f%% readbacks=%llu\n",
                static_cast<unsigned long long>(dl_bytes),
                gal_pid.c_str(), chr_pid.c_str(),
                static_cast<unsigned long long>(audio_frames_delta),
                best_idle_cpu,
                static_cast<unsigned long long>(readbacks));
    std::fflush(stdout);
    REQUIRE(best_idle_cpu < 1.0);

    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_t0).count();
    vk->set_asg_device(nullptr);
    devices->stop();
    guard.active = false;

    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(stop_ms < 1000.0);
}

TEST_CASE("Phase 6B Local Play Store & Sign-In Gate: 1920x1080@280dpi overlayfs, non-blank Play Store & Sign-In, base apps intact", "[phase6b][gms][hw]") {
    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path gms_overlay = stage_dir / "gms_overlay.ext4.img";
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");

    if (!std::filesystem::exists(gms_overlay) ||
        !std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(bzimage) ||
        adb_exe.empty()) {
        SKIP("Optional local gms_overlay.ext4.img not present.");
    }

    TempDir tmp("qiv_phase6b_gms");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "QivPhase6BGms", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.adb_port = 15572u;
    cfg.gms_enabled = true;

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id), gms_overlay);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6B GMS Gate";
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
        {plan.gms_overlay_img, true},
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

    struct VmGuard {
        qiv::vmm::Vm* vm = nullptr;
        qiv::gfx::VulkanBackend* vk = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        ~VmGuard() {
            if (vm != nullptr) { vm->request_stop(); vm->join(); }
            if (vk != nullptr) { vk->set_asg_device(nullptr); }
            if (devices != nullptr) { devices->stop(); }
        }
    } guard{vm.get(), vk.get(), devices.get()};

    bool boot_completed = false;
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (std::chrono::steady_clock::now() < boot_dl) {
        const char cmd[] = "echo QIV_6BG_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_6BG_BC=1") != std::string::npos) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);

    provision_adb_key_via_serial(*vm, serial_mu, serial_log, "QIV_6BG_ADB_OK");

    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 25000u) -> ProcOut {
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

    const auto gms_enforce = trim_str(adb_shell(L"getenforce", 5000u).output);
    INFO("gms_getenforce=" << gms_enforce);
    REQUIRE(gms_enforce == "Enforcing");

    // 1. Dynamic 1920x1080 @ 280 dpi + base apps intact alongside Play Store overlay.
    REQUIRE(adb_shell(L"wm size").output.find("Physical size: 1920x1080") != std::string::npos);
    REQUIRE(adb_shell(L"wm density").output.find("Physical density: 280") != std::string::npos);

    const auto pkgs = adb_shell(L"pm list packages").output;
    REQUIRE(pkgs.find("com.android.vending") != std::string::npos);
    REQUIRE(pkgs.find("com.google.android.gms") != std::string::npos);
    REQUIRE(pkgs.find("com.google.android.gsf") != std::string::npos);
    REQUIRE(pkgs.find("com.android.webview") != std::string::npos);
    REQUIRE(pkgs.find("org.cromite.cromite") != std::string::npos);
    REQUIRE(pkgs.find("org.fossify.gallery") != std::string::npos);

    // 2. Launch Google Play Store and verify zero crash + non-blank 1920x1080 rendered frame.
    (void)adb_shell(L"logcat -c");
    REQUIRE(adb_shell(L"monkey -p com.android.vending -c android.intent.category.LAUNCHER 1").exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(6000));
    const auto vending_pid = trim_str(adb_shell(L"pidof com.android.vending").output);
    REQUIRE_FALSE(vending_pid.empty());
    const auto play_frame = presenter.latest();
    REQUIRE(play_frame.width == 1920u);
    REQUIRE(play_frame.height == 1080u);
    const size_t play_colors = count_distinct_sampled_colors(sc_res->device(), sc_res->context(), play_frame);
    INFO("play_store_distinct_colors=" << play_colors);
    REQUIRE(play_colors >= 4u);

    // 3. Open Google Add Account / Sign-In screen and verify zero crash + non-blank rendered content.
    (void)adb_shell(L"am start -a android.settings.ADD_ACCOUNT_SETTINGS");
    std::this_thread::sleep_for(std::chrono::milliseconds(5000));
    const auto signin_frame = presenter.latest();
    const size_t signin_colors = count_distinct_sampled_colors(sc_res->device(), sc_res->context(), signin_frame);
    const auto crash_log = adb_shell(L"logcat -d -b crash").output;
    INFO("signin_distinct_colors=" << signin_colors);
    INFO("gms_crash_log=" << crash_log);
    REQUIRE(signin_colors >= 4u);
    REQUIRE(crash_log.find("com.android.vending") == std::string::npos);
    REQUIRE(crash_log.find("com.google.android.gms") == std::string::npos);
    REQUIRE(angle->cpu_readback_count() + vk->cpu_readback_count() == 0u);

    std::printf("[Phase 6B GMS Gate] 1920x1080@280dpi vending_pid=%s play_colors=%zu signin_colors=%zu\n",
                vending_pid.c_str(), play_colors, signin_colors);
    std::fflush(stdout);

    // 4. Phase 6D Restart Persistence: switch resolution to 1080x1920@360dpi (Portrait) & reboot
    //    the SAME userdata.ext4.img, verifying Play Store launcher activity persists cleanly.
    vm->request_stop();
    vm->join();
    vk->set_asg_device(nullptr);
    devices->stop();
    vm.reset();
    devices.reset();
    guard.vm = nullptr;
    guard.vk = nullptr;
    guard.devices = nullptr;

    cfg.width = 1080u;
    cfg.height = 1920u;
    cfg.dpi = qiv::app::compute_recommended_dpi(cfg.width, cfg.height);
    cfg.refresh_hz = 60u;
    REQUIRE(cfg.dpi == 360u);
    auto plan2_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id), gms_overlay);
    REQUIRE(plan2_res.has_value());
    const auto& plan2 = *plan2_res;

    {
        std::lock_guard lock(serial_mu);
        serial_log.clear();
    }
    qiv::vmm::VmConfig vcfg2 = vcfg;
    vcfg2.cmdline = plan2.cmdline;
    auto vm2_res = qiv::vmm::Vm::create_and_load(vcfg2);
    REQUIRE(vm2_res.has_value());
    auto vm2 = std::move(*vm2_res);

    auto ds2_res = qiv::devices::DeviceSet::create(*vm2, dcfg);
    INFO("ds2_error=" << (ds2_res.has_value() ? std::string{} : ds2_res.error()));
    REQUIRE(ds2_res.has_value());
    auto devices2 = std::move(*ds2_res);
    vk->set_asg_device(devices2->asg_device());
    devices2->start();
    vm2->start();
    guard.vm = vm2.get();
    guard.vk = vk.get();
    guard.devices = devices2.get();

    bool boot2_ok = false;
    const auto boot2_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (std::chrono::steady_clock::now() < boot2_dl) {
        const char cmd[] = "echo QIV_6BG2_BC=$(getprop sys.boot_completed)\n";
        vm2->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_6BG2_BC=1") != std::string::npos) {
            boot2_ok = true;
            break;
        }
    }
    REQUIRE(boot2_ok);

    bool adb2_ok = false;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = adb_shell(L"getprop ro.adb.secure", 5000u);
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb2_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb2_ok);

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(adb_shell(L"wm size").output.find("Physical size: 1080x1920") != std::string::npos);
    REQUIRE(adb_shell(L"wm density").output.find("Physical density: 360") != std::string::npos);
    const auto resolved_vending = adb_shell(
        L"cmd package resolve-activity --brief -a android.intent.action.MAIN "
        L"-c android.intent.category.LAUNCHER com.android.vending",
        10000u).output;
    INFO("boot2_resolved_vending=" << resolved_vending);
    REQUIRE(resolved_vending.find("com.android.vending/") != std::string::npos);
    REQUIRE(angle->cpu_readback_count() + vk->cpu_readback_count() == 0u);
}

TEST_CASE("Phase 6D Multi-Resolution Matrix: 540p, 720p, 1080p@120Hz, 1080x1920 Portrait, and 1440p@120Hz under SELinux Enforcing", "[phase6d][multires][hw]") {
    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");

    if (!std::filesystem::exists(stage_dir / "system.erofs.img") ||
        !std::filesystem::exists(stage_dir / "vendor.erofs.img") ||
        !std::filesystem::exists(stage_dir / "userdata.ext4.img") ||
        !std::filesystem::exists(bzimage) ||
        adb_exe.empty()) {
        SKIP("Staged AOSP 16 images + adb.exe required for Phase 6D multi-resolution matrix.");
    }

    struct ResCase {
        const char* label;
        uint32_t width;
        uint32_t height;
        uint32_t expected_dpi;
        uint32_t refresh_hz;
        uint16_t adb_port;
    };
    const std::array<ResCase, 5> cases{{
        {"540p_landscape",   960u,  540u, 180u,  60u, 15575u},
        {"720p_landscape",  1280u,  720u, 240u,  60u, 15576u},
        {"1080p_120hz",     1920u, 1080u, 280u, 120u, 15577u},
        {"1080p_portrait",  1080u, 1920u, 360u,  60u, 15578u},
        {"1440p_120hz",     2560u, 1440u, 360u, 120u, 15579u},
    }};

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6D Multi-Res Gate";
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

    for (const auto& rc : cases) {
        DYNAMIC_SECTION(rc.label) {
            REQUIRE(qiv::app::compute_recommended_dpi(rc.width, rc.height) == rc.expected_dpi);

            TempDir tmp((std::string("qiv_6d_") + rc.label).c_str());
            qiv::app::InstanceManager mgr(tmp.path / "instances");
            auto inst_res = mgr.create_instance(
                rc.label, stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
            REQUIRE(inst_res.has_value());
            qiv::app::InstanceConfig cfg = *inst_res;
            cfg.width = rc.width;
            cfg.height = rc.height;
            cfg.dpi = rc.expected_dpi;
            cfg.refresh_hz = rc.refresh_hz;
            cfg.adb_port = rc.adb_port;

            auto plan_res = qiv::app::build_android_launch_plan(
                stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id));
            REQUIRE(plan_res.has_value());
            const auto& plan = *plan_res;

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
            dcfg.net_cfg.guest_mac = cfg.mac_addr;
            dcfg.asg_session_factory = vk->create_session_factory(angle.get());

            auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
            REQUIRE(ds_res.has_value());
            auto devices = std::move(*ds_res);
            vk->set_asg_device(devices->asg_device());
            devices->start();
            vm->start();

            struct ScopedStop {
                qiv::vmm::Vm* vm = nullptr;
                qiv::gfx::VulkanBackend* vk = nullptr;
                qiv::devices::DeviceSet* devices = nullptr;
                ~ScopedStop() {
                    if (vm != nullptr) { vm->request_stop(); vm->join(); }
                    if (vk != nullptr) { vk->set_asg_device(nullptr); }
                    if (devices != nullptr) { devices->stop(); }
                }
            } guard{vm.get(), vk.get(), devices.get()};

            bool boot_ok = false;
            const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
            while (std::chrono::steady_clock::now() < boot_dl) {
                const char cmd[] = "echo QIV_MR_BC=$(getprop sys.boot_completed)\n";
                vm->send_serial_input(
                    std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                std::lock_guard lock(serial_mu);
                if (serial_log.find("QIV_MR_BC=1") != std::string::npos) {
                    boot_ok = true;
                    break;
                }
            }
            REQUIRE(boot_ok);

            provision_adb_key_via_serial(*vm, serial_mu, serial_log, "QIV_MR_ADB_OK");
            const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
            auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 15000u) -> ProcOut {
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

            REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");

            const std::string expected_size =
                "Physical size: " + std::to_string(rc.width) + "x" + std::to_string(rc.height);
            const std::string expected_dens =
                "Physical density: " + std::to_string(rc.expected_dpi);
            const auto wm_size = trim_str(adb_shell(L"wm size").output);
            const auto wm_density = trim_str(adb_shell(L"wm density").output);
            INFO(rc.label << " wm_size=" << wm_size << " wm_density=" << wm_density);
            REQUIRE(wm_size.find(expected_size) != std::string::npos);
            REQUIRE(wm_density.find(expected_dens) != std::string::npos);

            // Wait for Launcher3QuickStep to be alive and presenting a non-blank frame at exact WxH.
            std::string launcher_pid;
            size_t colors = 0u;
            uint32_t frame_w = 0u;
            uint32_t frame_h = 0u;
            const auto ui_dl = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (std::chrono::steady_clock::now() < ui_dl) {
                launcher_pid = trim_str(adb_shell(L"pidof com.android.launcher3", 5000u).output);
                const auto frame = presenter.latest();
                frame_w = frame.width;
                frame_h = frame.height;
                if (!launcher_pid.empty() && frame_w == rc.width && frame_h == rc.height) {
                    colors = count_distinct_sampled_colors(sc_res->device(), sc_res->context(), frame);
                    if (colors >= 4u) {
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            const auto win_dump = adb_shell(L"dumpsys window displays", 10000u).output;
            const auto crash_log = adb_shell(L"logcat -d -b crash", 5000u).output;
            INFO(rc.label << " launcher_pid=" << launcher_pid
                 << " frame=" << frame_w << "x" << frame_h
                 << " colors=" << colors
                 << " crash=" << crash_log);
            REQUIRE_FALSE(launcher_pid.empty());
            REQUIRE(frame_w == rc.width);
            REQUIRE(frame_h == rc.height);
            REQUIRE(colors >= 4u);
            REQUIRE(win_dump.find("com.android.launcher3") != std::string::npos);
            REQUIRE(crash_log.find("com.android.launcher3") == std::string::npos);

            // Verify paravirtual touch device delivers a centered tap & InputReader maps full WxH viewport.
            REQUIRE(devices->touch_device() != nullptr);
            REQUIRE(devices->touch_device()->is_guest_ready());
            const uint64_t proc_before = devices->touch_device()->guest_events_processed();
            std::array<QivTouchSlot, QIV_TOUCH_MAX_SLOTS> slots{};
            for (auto& s : slots) {
                s.tracking_id = -1;
            }
            slots[0].tracking_id = 1;
            slots[0].x = static_cast<uint16_t>(QIV_TOUCH_ABS_MAX / 2u);
            slots[0].y = static_cast<uint16_t>(QIV_TOUCH_ABS_MAX / 2u);
            slots[0].pressure = 255u;
            REQUIRE(devices->touch_device()->push_touch_frame(1u, slots, 1000u));
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            slots[0].tracking_id = -1;
            slots[0].pressure = 0u;
            REQUIRE(devices->touch_device()->push_touch_frame(1u, slots, 41000u));
            bool touch_acked = false;
            const auto touch_dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < touch_dl) {
                if (devices->touch_device()->guest_events_processed() >= proc_before + 2u) {
                    touch_acked = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            const auto input_dump = adb_shell(L"dumpsys input", 10000u).output;
            const std::string vp_dims =
                std::to_string(rc.width) + "x" + std::to_string(rc.height);
            INFO(rc.label << " touch_acked=" << touch_acked);
            REQUIRE(touch_acked);
            REQUIRE(input_dump.find(vp_dims) != std::string::npos);
            REQUIRE(angle->cpu_readback_count() + vk->cpu_readback_count() == 0u);

            std::printf("[Phase 6D MultiRes] %s %ux%u@%udpi@%uHz enforcing=OK launcher_pid=%s colors=%zu touch=OK\n",
                        rc.label, rc.width, rc.height, rc.expected_dpi, rc.refresh_hz,
                        launcher_pid.c_str(), colors);
            std::fflush(stdout);
        }
    }
}

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/device_presets.hpp"
#include "app/instance_manager.hpp"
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
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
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
    size_t i = 0u;
    while (i < s.size() && (s[i] == '\r' || s[i] == '\n' || s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return s.substr(i);
}

uint64_t filetime_u64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32u) | static_cast<uint64_t>(ft.dwLowDateTime);
}

double sample_self_cpu_pct(std::chrono::milliseconds window) {
    FILETIME c0{}, e0{}, k0{}, u0{}, c1{}, e1{}, k1{}, u1{};
    const HANDLE self = GetCurrentProcess();
    if (GetProcessTimes(self, &c0, &e0, &k0, &u0) == FALSE) {
        return 100.0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(window);
    const auto t1 = std::chrono::steady_clock::now();
    if (GetProcessTimes(self, &c1, &e1, &k1, &u1) == FALSE) {
        return 100.0;
    }
    const uint64_t proc_100ns = (filetime_u64(k1) - filetime_u64(k0)) +
                                (filetime_u64(u1) - filetime_u64(u0));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double cpus = static_cast<double>(std::max<DWORD>(1u, si.dwNumberOfProcessors));
    if (wall_100ns <= 0.0) {
        return 100.0;
    }
    return (static_cast<double>(proc_100ns) / (wall_100ns * cpus)) * 100.0;
}

double measure_settled_idle_cpu_pct() {
    double best = 100.0;
    for (int i = 0; i < 10; ++i) {
        const double pct = sample_self_cpu_pct(std::chrono::milliseconds(2000));
        best = std::min(best, pct);
        if (best < 1.0) {
            break;
        }
    }
    return best;
}

bool ensure_adb_root(const std::wstring& adb_exe, const std::wstring& serial_id) {
    (void)run_proc(adb_exe, L"-s " + serial_id + L" root", 8000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    for (int i = 0; i < 20; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto id_p = run_proc(adb_exe, L"-s " + serial_id + L" shell id", 5000u);
        if (id_p.launched && id_p.exit_code == 0u && id_p.output.find("uid=0(root)") != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    return false;
}

struct LiveAndroidSession {
    std::optional<qiv::shell::Win32Window> win;
    std::optional<qiv::shell::D3D11SwapChain> sc;
    qiv::gfx::FramePresenter presenter;
    std::unique_ptr<qiv::gfx::AngleBackend> angle;
    std::unique_ptr<qiv::gfx::VulkanBackend> vk;
    std::mutex serial_mu;
    std::string serial_log;
    std::unique_ptr<qiv::vmm::Vm> vm;
    std::unique_ptr<qiv::devices::DeviceSet> devices;
    std::wstring adb_exe;
    std::wstring serial_id;
    bool stopped = false;

    ~LiveAndroidSession() { stop(); }

    void stop() {
        if (stopped) {
            return;
        }
        stopped = true;
        if (!adb_exe.empty() && !serial_id.empty()) {
            (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
        }
        if (vm) {
            vm->request_stop();
            vm->join();
        }
        if (vk) {
            vk->set_asg_device(nullptr);
            vk->shutdown();
        }
        if (devices) {
            devices->stop();
        }
        devices.reset();
        vm.reset();
        vk.reset();
        angle.reset();
        sc.reset();
        win.reset();
    }

    ProcOut adb_shell(const std::wstring& shell_cmd, DWORD timeout_ms = 25000u) const {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + shell_cmd, timeout_ms);
    }
};

std::unique_ptr<LiveAndroidSession> boot_live_android(
    const std::filesystem::path& stage_dir,
    const std::filesystem::path& bzimage,
    const std::wstring& adb_exe,
    const qiv::app::InstanceConfig& cfg,
    const std::filesystem::path& userdata_img,
    const char* tag_marker,
    bool enable_camera = true) {
    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }
    auto plan_res = qiv::app::build_android_launch_plan(stage_dir, bzimage, cfg, userdata_img);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    auto s = std::make_unique<LiveAndroidSession>();
    s->adb_exe = adb_exe;
    s->serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6H Verification";
    wcfg.width = 640u;
    wcfg.height = 360u;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    s->win.emplace(std::move(*win_res));

    auto sc_res = qiv::shell::D3D11SwapChain::create(
        s->win->hwnd(), 640u, 360u, false, cfg.prefer_discrete_gpu);
    REQUIRE(sc_res.has_value());
    s->sc.emplace(std::move(*sc_res));

    auto angle_res = qiv::gfx::AngleBackend::create(s->sc->device(), &s->presenter);
    REQUIRE(angle_res.has_value());
    s->angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        s->sc->device(), s->sc->adapter_info().luid, &s->presenter, nullptr);
    if (vk_res.has_value()) {
        s->vk = std::move(*vk_res);
    }

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
    vcfg.cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, s->vk != nullptr, s->vk ? s->vk->api_version() : 0u);
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;
    vcfg.serial_tx_cb = [ptr = s.get()](uint8_t ch) {
        std::lock_guard lock(ptr->serial_mu);
        if (ptr->serial_log.size() < 512u * 1024u) {
            ptr->serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    s->vm = std::move(*vm_res);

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
    dcfg.enable_camera = enable_camera;
    dcfg.camera_initial_source = cfg.camera_source;
    dcfg.enable_net = true;
    dcfg.net_cfg.guest_mac = cfg.mac_addr;
    dcfg.asg_session_factory = s->vk
                                   ? s->vk->create_session_factory(s->angle.get())
                                   : s->angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*s->vm, dcfg);
    REQUIRE(ds_res.has_value());
    s->devices = std::move(*ds_res);
    if (s->vk && s->devices->asg_device() != nullptr) {
        s->vk->set_asg_device(s->devices->asg_device());
    }

    s->devices->start();
    s->vm->start();

    bool boot_completed = false;
    (void)run_proc(adb_exe, L"start-server", 10000u);
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    const std::string probe_token = std::string(tag_marker) + "_BC=1";
    const std::string probe_cmd = "echo " + std::string(tag_marker) + "_BC=$(getprop sys.boot_completed)\n";
    int boot_ticks = 0;
    while (std::chrono::steady_clock::now() < boot_dl) {
        s->vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(probe_cmd.data()), probe_cmd.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard lock(s->serial_mu);
            if (s->serial_log.find(probe_token) != std::string::npos) {
                boot_completed = true;
                break;
            }
        }
        ++boot_ticks;
        if (boot_ticks >= 8 && (boot_ticks % 4) == 0) {
            (void)run_proc(adb_exe, L"disconnect " + s->serial_id, 3000u);
            (void)run_proc(adb_exe, L"connect " + s->serial_id, 3000u);
            const auto bc = s->adb_shell(L"getprop sys.boot_completed", 3000u);
            if (bc.launched && bc.exit_code == 0u && trim_str(bc.output) == "1") {
                boot_completed = true;
                break;
            }
        }
    }
    REQUIRE(boot_completed);

    bool adb_ok = false;
    std::string last_adb_out;
    for (int i = 0; i < 20; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + s->serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + s->serial_id, 5000u);
        const auto p = s->adb_shell(L"getprop ro.adb.secure", 5000u);
        last_adb_out = trim_str(p.output);
        if (p.launched && p.exit_code == 0u && last_adb_out == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("last_adb_out=" << last_adb_out);
    REQUIRE(adb_ok);
    if (trim_str(s->adb_shell(L"getprop ro.build.type", 5000u).output) == "user") {
        s->stop();
        SKIP("not run: needs root on user image");
    }
    REQUIRE(ensure_adb_root(adb_exe, s->serial_id));
    return s;
}

bool require_phase6h_gate_env(
    std::filesystem::path& out_stage,
    std::filesystem::path& out_bzimage,
    std::wstring& out_adb) {
    out_stage = find_stage_dir();
    out_bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    out_adb = locate_exe(L"adb.exe");
    return env_flag_enabled(L"QIV_REQUIRE_PHASE6H_HW") &&
           std::filesystem::exists(out_stage / "system.erofs.img") &&
           std::filesystem::exists(out_stage / "vendor.erofs.img") &&
           std::filesystem::exists(out_stage / "userdata.ext4.img") &&
           std::filesystem::exists(out_bzimage) &&
           !out_adb.empty();
}

size_t count_settings_text_ink_pixels(const std::filesystem::path& raw_screencap_path) {
    std::ifstream ifs(raw_screencap_path, std::ios::binary);
    if (!ifs.is_open()) {
        return 0u;
    }
    uint32_t hdr[4]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (!ifs.good()) {
        return 0u;
    }
    const uint32_t w = hdr[0];
    const uint32_t h = hdr[1];
    if (w == 0u || h == 0u || w > 8192u || h > 8192u) {
        return 0u;
    }
    const size_t pixel_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    std::vector<uint8_t> rgba(pixel_bytes);
    ifs.read(reinterpret_cast<char*>(rgba.data()), static_cast<std::streamsize>(pixel_bytes));
    if (static_cast<size_t>(ifs.gcount()) < pixel_bytes) {
        return 0u;
    }

    const uint32_t x0 = (w * 10u) / 100u;
    const uint32_t x1 = (w * 35u) / 100u;
    const uint32_t y0 = (h * 15u) / 100u;
    const uint32_t y1 = (h * 95u) / 100u;
    size_t dark_ink = 0u;
    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = row_off + static_cast<size_t>(x) * 4u;
            const uint32_t r = rgba[off + 0u];
            const uint32_t g = rgba[off + 1u];
            const uint32_t b = rgba[off + 2u];
            const uint32_t luma = (r * 299u + g * 587u + b * 114u) / 1000u;
            if (luma < 140u) {
                ++dark_ink;
            }
        }
    }
    return dark_ink;
}

struct ChromiumViewportInk {
    size_t dark_ink = 0u;
    size_t white_bg = 0u;
};

ChromiumViewportInk count_chromium_webpage_ink(const std::filesystem::path& raw_path) {
    ChromiumViewportInk out{};
    std::ifstream ifs(raw_path, std::ios::binary);
    if (!ifs.is_open()) {
        return out;
    }
    uint32_t hdr[4]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (!ifs) {
        return out;
    }
    const uint32_t w = hdr[0];
    const uint32_t h = hdr[1];
    if (w < 64u || h < 64u || w > 4096u || h > 4096u) {
        return out;
    }
    const size_t pixel_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    std::vector<uint8_t> rgba(pixel_bytes);
    ifs.read(reinterpret_cast<char*>(rgba.data()), static_cast<std::streamsize>(pixel_bytes));
    if (static_cast<size_t>(ifs.gcount()) < pixel_bytes) {
        return out;
    }
    // Strictly inside webpage content viewport (below toolbar, above bottom navigation bar).
    const uint32_t x0 = (w * 4u) / 100u;
    const uint32_t x1 = (w * 96u) / 100u;
    const uint32_t y0 = (h * 26u) / 100u;
    const uint32_t y1 = (h * 82u) / 100u;
    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = row_off + static_cast<size_t>(x) * 4u;
            const uint32_t luma =
                (rgba[off + 0u] * 299u + rgba[off + 1u] * 587u + rgba[off + 2u] * 114u) / 1000u;
            if (luma < 100u) {
                ++out.dark_ink;
            } else if (luma > 235u) {
                ++out.white_bg;
            }
        }
    }
    return out;
}

struct MeanRgb {
    bool ok = false;
    uint32_t width = 0u;
    uint32_t height = 0u;
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    uint32_t stripe_transitions = 0u;
};

MeanRgb decode_jpeg_center_mean_rgb(const std::filesystem::path& jpg_path) {
    MeanRgb out{};
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_init = SUCCEEDED(com_hr);

    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr) && factory) {
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        hr = factory->CreateDecoderFromFilename(
            jpg_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
        if (SUCCEEDED(hr) && decoder) {
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            hr = decoder->GetFrame(0u, &frame);
            if (SUCCEEDED(hr) && frame) {
                UINT w = 0u;
                UINT h = 0u;
                if (SUCCEEDED(frame->GetSize(&w, &h)) && w >= 16u && h >= 16u) {
                    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
                    if (SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
                        SUCCEEDED(conv->Initialize(
                            frame.Get(), GUID_WICPixelFormat32bppBGRA,
                            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        const UINT stride = w * 4u;
                        std::vector<uint8_t> bgra(static_cast<size_t>(stride) * h, 0u);
                        if (SUCCEEDED(conv->CopyPixels(
                                nullptr, stride, static_cast<UINT>(bgra.size()), bgra.data()))) {
                            const UINT x0 = w / 4u;
                            const UINT x1 = (w * 3u) / 4u;
                            const UINT y0 = h / 4u;
                            const UINT y1 = (h * 3u) / 4u;
                            double sum_r = 0.0;
                            double sum_g = 0.0;
                            double sum_b = 0.0;
                            size_t count = 0u;
                            for (UINT y = y0; y < y1; ++y) {
                                const size_t row = static_cast<size_t>(y) * stride;
                                for (UINT x = x0; x < x1; ++x) {
                                    const size_t px = row + static_cast<size_t>(x) * 4u;
                                    sum_b += bgra[px + 0u];
                                    sum_g += bgra[px + 1u];
                                    sum_r += bgra[px + 2u];
                                    ++count;
                                }
                            }
                            if (count > 0u) {
                                out.ok = true;
                                out.width = w;
                                out.height = h;
                                out.r = sum_r / static_cast<double>(count);
                                out.g = sum_g / static_cast<double>(count);
                                out.b = sum_b / static_cast<double>(count);
                                // Count crisp high/low luma transitions along the center horizontal
                                // scanline (detects EmulatedScene 20x20 mosaic downscaling regressions).
                                const UINT mid_y = h / 2u;
                                const size_t mid_row = static_cast<size_t>(mid_y) * stride;
                                int state = 0; // +1 = bright band, -1 = dark band
                                for (UINT x = w / 10u; x < (w * 9u) / 10u; ++x) {
                                    const size_t px = mid_row + static_cast<size_t>(x) * 4u;
                                    const uint32_t luma = (bgra[px + 2u] * 299u +
                                                           bgra[px + 1u] * 587u +
                                                           bgra[px + 0u] * 114u) / 1000u;
                                    if (luma >= 150u && state != 1) {
                                        if (state == -1) {
                                            ++out.stripe_transitions;
                                        }
                                        state = 1;
                                    } else if (luma <= 95u && state != -1) {
                                        if (state == 1) {
                                            ++out.stripe_transitions;
                                        }
                                        state = -1;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (com_init) {
        CoUninitialize();
    }
    return out;
}

std::optional<std::pair<int, int>> find_ui_bounds_center(
    const std::string& xml,
    const std::string& needle) {
    const size_t pos = xml.find(needle);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    const size_t bpos = xml.find("bounds=\"[", pos);
    if (bpos == std::string::npos || bpos > pos + 512u) {
        return std::nullopt;
    }
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (sscanf_s(xml.c_str() + bpos, "bounds=\"[%d,%d][%d,%d]\"", &x0, &y0, &x1, &y1) == 4 &&
        x1 > x0 && y1 > y0) {
        return std::make_pair((x0 + x1) / 2, (y0 + y1) / 2);
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("Phase 6H GPU Matrix Gate: baseline, Custom Adreno 530/540/640 and tiers Adreno 710/740/840 pass GLES, Vulkan, Skia, Gallery2, Chromium, QivTestApk, and idle invariants", "[phase6h][gpu][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6h_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6H_HW=1 with staged AOSP 16 + adb.exe to run Phase 6H GPU Matrix Gate.");
    }

    struct GpuMatrixCase {
        const char* label;        // logs and file names
        const char* catalog_id;   // nullptr for the baseline and for Custom rows
        const char* vendor;       // "" for the baseline
        const char* renderer;     // "" for the baseline
        bool pixel_xl_recipe;     // Custom device identity of decision D20
        uint16_t adb_port;
        const char* marker;
        uint32_t expected_vk_vendor_id;
        uint32_t expected_vk_device_id;
    };
    const std::array<GpuMatrixCase, 7> targets = {{
        {"baseline",          nullptr,      "",         "",                false, 15601u, "QIV6H_GDEF", 0u,      0u},
        {"custom_adreno_530", nullptr,      "Qualcomm", "Adreno (TM) 530", true,  15610u, "QIV6H_G530", 0x5143u, 0x05030002u},
        {"custom_adreno_540", nullptr,      "Qualcomm", "Adreno (TM) 540", false, 15602u, "QIV6H_G540", 0x5143u, 0x05040001u},
        {"custom_adreno_640", nullptr,      "Qualcomm", "Adreno (TM) 640", false, 15603u, "QIV6H_G640", 0x5143u, 0x06040001u},
        {"adreno_710",        "adreno_710", "Qualcomm", "Adreno (TM) 710", false, 15609u, "QIV6H_G710", 0x5143u, 0x07010000u},
        {"adreno_740",        "adreno_740", "Qualcomm", "Adreno (TM) 740", false, 15604u, "QIV6H_G740", 0x5143u, 0x07040001u},
        {"adreno_840",        "adreno_840", "Qualcomm", "Adreno (TM) 840", false, 15605u, "QIV6H_G840", 0x5143u, 0x08040001u},
    }};

    for (const auto& tc : targets) {
        TempDir tmp("qiv_phase6h_gpu");
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto inst_res = mgr.create_instance(
            std::string("Qiv6H_") + tc.label, stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
        REQUIRE(inst_res.has_value());
        qiv::app::InstanceConfig cfg = *inst_res;
        // A fresh instance carries the default identity (Phase 6I, D17 and D24).
        REQUIRE(cfg.model_preset_id == qiv::app::kDefaultModelPresetId);
        REQUIRE(cfg.gpu_preset_id == qiv::app::kDefaultGpuPresetId);
        cfg.ram_mb = 4096u;
        cfg.vcpu_count = 4u;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.dpi = 240u;
        cfg.adb_port = tc.adb_port;

        const bool is_baseline = (tc.renderer[0] == '\0');
        if (is_baseline) {
            // The engineering baseline: no identity arguments at all.
            qiv::app::apply_baseline_identity(cfg);
        } else if (tc.catalog_id != nullptr) {
            const auto* preset = qiv::app::find_gpu_model_preset(tc.catalog_id);
            REQUIRE(preset != nullptr);
            REQUIRE(std::string_view(preset->vendor) == tc.vendor);
            REQUIRE(std::string_view(preset->renderer) == tc.renderer);
            cfg.gpu_preset_id = preset->id;
            cfg.gpu_vendor = preset->vendor;
            cfg.gpu_renderer = preset->renderer;
        } else {
            REQUIRE(qiv::app::is_valid_custom_gpu_identity(tc.vendor, tc.renderer));
            cfg.gpu_preset_id = std::string(qiv::app::kCustomPresetId);
            cfg.gpu_vendor = tc.vendor;
            cfg.gpu_renderer = tc.renderer;
        }
        if (tc.pixel_xl_recipe) {
            cfg.model_preset_id = std::string(qiv::app::kCustomPresetId);
            cfg.device_brand = "google";
            cfg.device_manufacturer = "Google";
            cfg.device_model = "Pixel XL";
            cfg.device_code = "marlin";
        }
        cfg.identity_overrides_enabled = !is_baseline;

        auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), tc.marker);
        REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        if (tc.pixel_xl_recipe) {
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.brand", 5000u).output) == "google");
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.manufacturer", 5000u).output) == "Google");
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.model", 5000u).output) == "Pixel XL");
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.device", 5000u).output) == "marlin");
        }

        // 1. GL_VENDOR, GL_RENDERER, and clean GL_VERSION in SurfaceFlinger.
        const std::string sf_dump = sess->adb_shell(L"dumpsys SurfaceFlinger", 10000u).output;
        const size_t gles_pos = sf_dump.find("GLES:");
        REQUIRE(gles_pos != std::string::npos);
        const size_t gles_eol = sf_dump.find('\n', gles_pos);
        const std::string gles_line = sf_dump.substr(
            gles_pos, (gles_eol == std::string::npos) ? std::string::npos : (gles_eol - gles_pos));
        INFO("gpu_id=" << tc.label << " gles_line=" << gles_line);
        REQUIRE(gles_line.find("OpenGL ES 3.") != std::string::npos);
        if (tc.expected_vk_vendor_id != 0u) {
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.vendor.qiv_gpu_vendor", 5000u).output) == tc.vendor);
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.vendor.qiv_gpu_renderer", 5000u).output) == tc.renderer);
            REQUIRE(gles_line.find(tc.vendor) != std::string::npos);
            REQUIRE(gles_line.find(tc.renderer) != std::string::npos);
            // Review Focus #2: Adreno GL_VERSION must be clean (never leak ANGLE wrapper string).
            REQUIRE(gles_line.find("ANGLE") == std::string::npos);
        }

        // 2. Vulkan vendorID / deviceID / deviceName via cmd gpu vkjson + QivVkTestApk.
        (void)sess->adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, L"-s " + sess->serial_id + L" logcat -c", 5000u);
        const auto vk_start = sess->adb_shell(
            L"am start -W -n com.qivplayer.vktestapk/android.app.NativeActivity", 15000u);
        REQUIRE(vk_start.exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const auto vk_log = run_proc(adb_exe, L"-s " + sess->serial_id + L" logcat -d -s QivVkTestApk:V", 8000u);
        INFO("vk_log(" << tc.label << ")=" << vk_log.output);
        if (tc.expected_vk_vendor_id != 0u) {
            REQUIRE(vk_log.output.find("QIV_VK_TEST_ICD_OK device=" + std::string(tc.renderer)) != std::string::npos);
            const std::string vkjson = sess->adb_shell(L"cmd gpu vkjson", 12000u).output;
            INFO("vkjson(" << tc.label << ") size=" << vkjson.size());
            REQUIRE(vkjson.find("vendorID") != std::string::npos);
            REQUIRE(vkjson.find(std::to_string(tc.expected_vk_vendor_id)) != std::string::npos);
            REQUIRE(vkjson.find(std::to_string(tc.expected_vk_device_id)) != std::string::npos);
            REQUIRE(vkjson.find(tc.renderer) != std::string::npos);
        } else {
            REQUIRE(vk_log.output.find("QIV_VK_TEST_ICD_OK") != std::string::npos);
        }
        (void)sess->adb_shell(L"am force-stop com.qivplayer.vktestapk", 5000u);

        // 3. Skia text rendering in Settings (>= 1500 dark ink pixels).
        REQUIRE(sess->adb_shell(L"am start -W -n com.android.settings/.Settings", 15000u).exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(3));
        REQUIRE(sess->adb_shell(L"screencap /data/local/tmp/qiv_6h_settings.raw", 12000u).exit_code == 0u);
        const auto local_raw = tmp.path / (std::string("settings_") + tc.label + ".raw");
        REQUIRE(run_proc(
            adb_exe,
            L"-s " + sess->serial_id + L" pull /data/local/tmp/qiv_6h_settings.raw \"" + local_raw.wstring() + L"\"",
            12000u).exit_code == 0u);
        const size_t ink_pixels = count_settings_text_ink_pixels(local_raw);
        INFO("gpu_id=" << tc.label << " settings_text_ink_pixels=" << ink_pixels);
        REQUIRE(ink_pixels >= 1500u);
        (void)sess->adb_shell(L"am force-stop com.android.settings", 5000u);

        // 4. Gallery2, Chromium, and QivTestApk render & stay alive with zero crashes.
        REQUIRE(sess->adb_shell(
            L"am start -W -a android.intent.action.MAIN -c android.intent.category.LAUNCHER "
            L"-n com.android.gallery3d/.app.GalleryActivity", 15000u).exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        REQUIRE_FALSE(trim_str(sess->adb_shell(L"pidof com.android.gallery3d", 5000u).output).empty());
        (void)sess->adb_shell(L"am force-stop com.android.gallery3d", 5000u);

        (void)sess->adb_shell(L"pm grant org.chromium.chrome android.permission.POST_NOTIFICATIONS", 5000u);
        (void)sess->adb_shell(
            L"sh -c 'u=$(stat -c %u:%g /data/data/org.chromium.chrome); "
            L"mkdir -p /data/data/org.chromium.chrome/shared_prefs; "
            L"echo PG1hcD48Ym9vbGVhbiBuYW1lPSJmaXJzdF9ydW5fZmxvdyIgdmFsdWU9InRydWUiLz48L21hcD4K | base64 -d > "
            L"/data/data/org.chromium.chrome/shared_prefs/org.chromium.chrome_preferences.xml; "
            L"chown -R $u /data/data/org.chromium.chrome/shared_prefs; "
            L"chmod 660 /data/data/org.chromium.chrome/shared_prefs/org.chromium.chrome_preferences.xml; "
            L"chcon -R $(stat -c %C /data/data/org.chromium.chrome) /data/data/org.chromium.chrome/shared_prefs'",
            10000u);
        REQUIRE(sess->adb_shell(
            L"am start -W -a android.intent.action.VIEW "
            L"-d 'data:text/html,%3Cbody%20style%3D%22background%3A%23ffffff%3Bcolor%3A%23000000%3Bfont-size%3A72px%3Bmargin%3A32px%22%3E%3Ch1%3EHELLO%20QIV%20WORLD%3C%2Fh1%3E%3C%2Fbody%3E' "
            L"-n org.chromium.chrome/org.chromium.chrome.browser.ChromeTabbedActivity", 20000u).exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(5));
        REQUIRE_FALSE(trim_str(sess->adb_shell(L"pidof org.chromium.chrome", 5000u).output).empty());
        REQUIRE(sess->adb_shell(L"screencap /data/local/tmp/qiv_6h_chromium.raw", 12000u).exit_code == 0u);
        const auto chr_raw = tmp.path / (std::string("chromium_") + tc.label + ".raw");
        REQUIRE(run_proc(
            adb_exe,
            L"-s " + sess->serial_id + L" pull /data/local/tmp/qiv_6h_chromium.raw \"" + chr_raw.wstring() + L"\"",
            12000u).exit_code == 0u);
        const ChromiumViewportInk chr_ink = count_chromium_webpage_ink(chr_raw);
        INFO("gpu_id=" << tc.label << " chromium_text_ink=" << chr_ink.dark_ink
             << " chromium_white_bg=" << chr_ink.white_bg);
        REQUIRE(chr_ink.white_bg >= 50000u);
        REQUIRE(chr_ink.dark_ink >= 1500u);
        (void)sess->adb_shell(L"am force-stop org.chromium.chrome", 5000u);

        REQUIRE(sess->adb_shell(
            L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity", 15000u).exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        REQUIRE_FALSE(trim_str(sess->adb_shell(L"pidof com.qivplayer.testapk", 5000u).output).empty());
        (void)sess->adb_shell(L"am force-stop com.qivplayer.testapk", 5000u);

        // 5. Return to Launcher, settle idle, and verify <1.0% CPU, 0 HLT, 0 CPU readbacks, 0 AVCs.
        (void)sess->adb_shell(L"input keyevent 3", 5000u);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const uint64_t hlt_before = sess->vm->aggregate_exit_stats().halt_exits;
        const double idle_cpu = measure_settled_idle_cpu_pct();
        const uint64_t hlt_after = sess->vm->aggregate_exit_stats().halt_exits;
        const uint64_t readbacks = sess->angle->cpu_readback_count();
        const std::string avcs = trim_str(sess->adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
        std::printf("[Phase 6H GPU %s] ink=%zu idle_cpu=%.3f%% hlt_delta=%llu readbacks=%llu avcs=%zu\n",
                    tc.label, ink_pixels, idle_cpu,
                    static_cast<unsigned long long>(hlt_after - hlt_before),
                    static_cast<unsigned long long>(readbacks), avcs.size());
        std::fflush(stdout);
        INFO("gpu_id=" << tc.label << " idle_cpu=" << idle_cpu << " avcs=" << avcs);
        REQUIRE(sess->presenter.presented_frame_count() > 0u);
        REQUIRE(idle_cpu < 1.0);
        REQUIRE(hlt_after == hlt_before);
        REQUIRE(readbacks == 0u);
        REQUIRE(avcs.empty());
        sess->stop();
    }
}

TEST_CASE("Phase 6H Handheld Compatibility Gate: 4 GB non-Go features + Sensors + 2 GB dynamic low_ram + gpuservice stability", "[phase6h][compat][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6h_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6H_HW=1 with staged AOSP 16 + adb.exe to run Phase 6H Compat Gate.");
    }

    // 1. Standard 4 GB Handheld Instance: non-Go, normal RAM, 512m Dalvik heap, full handheld features & Sensors HAL.
    {
        TempDir tmp("qiv_phase6h_compat_4g");
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto inst_res = mgr.create_instance(
            "Qiv6H_Compat4G", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
        REQUIRE(inst_res.has_value());
        qiv::app::InstanceConfig cfg = *inst_res;
        cfg.ram_mb = 4096u;
        cfg.vcpu_count = 4u;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.dpi = 240u;
        cfg.adb_port = 15606u;

        auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6H_C4G");
        REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.config.low_ram", 5000u).output) == "false");
        REQUIRE(trim_str(sess->adb_shell(L"getprop dalvik.vm.heapsize", 5000u).output) == "512m");
        // Production Android 16 (bp4a) release invariants required for Google Play Store app compatibility.
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.build.version.release", 5000u).output) == "16");
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.build.version.codename", 5000u).output) == "REL");
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.build.version.preview_sdk", 5000u).output) == "0");
        const std::string fp = trim_str(sess->adb_shell(L"getprop ro.build.fingerprint", 5000u).output);
        INFO("fingerprint=" << fp);
        REQUIRE(fp.find(":16/") != std::string::npos);
        REQUIRE(fp.find("Baklava") == std::string::npos);

        const std::string features = sess->adb_shell(L"pm list features", 10000u).output;
        INFO("features_len=" << features.size());
        REQUIRE(features.find("feature:android.hardware.ram.normal") != std::string::npos);
        REQUIRE(features.find("feature:android.hardware.ram.low") == std::string::npos);
        REQUIRE(features.find("feature:android.software.preview_sdk") == std::string::npos);
        // S3.2 + Phase 7B.2: location.gps is now backed by android.hardware.gnss-service.qiv + /dev/qiv_gnss;
        // camera.concurrent and other unbacked features stay forbidden.
        static constexpr const char* kRequiredFeatures[] = {
            "feature:android.hardware.location.gps",
            "feature:android.hardware.touchscreen.multitouch.jazzhand",
            "feature:android.hardware.sensor.accelerometer",
            "feature:android.hardware.sensor.compass",
            "feature:android.hardware.sensor.gyroscope",
            "feature:android.hardware.sensor.light",
            "feature:android.hardware.sensor.proximity",
            "feature:android.hardware.camera.any",
            "feature:android.hardware.camera.front",
            "feature:android.hardware.audio.low_latency",
            "feature:android.hardware.microphone",
            "feature:android.software.webview",
            "feature:android.software.picture_in_picture",
        };
        for (const char* feat : kRequiredFeatures) {
            INFO("required_feature=" << feat);
            REQUIRE(features.find(feat) != std::string::npos);
        }
        static constexpr const char* kForbiddenFeatures[] = {
            "feature:android.hardware.camera.autofocus",
            "feature:android.hardware.camera.flash",
            "feature:android.hardware.camera.concurrent",
            "feature:android.hardware.camera.capability.manual_sensor",
        };
        for (const char* feat : kForbiddenFeatures) {
            INFO("forbidden_feature=" << feat);
            REQUIRE(features.find(feat) == std::string::npos);
        }
        if (sess->vk != nullptr) {
            REQUIRE(features.find("feature:android.hardware.vulkan.compute") != std::string::npos);
        } else {
            REQUIRE(features.find("feature:android.hardware.vulkan.compute") == std::string::npos);
        }
        REQUIRE(features.find("feature:android.software.vulkan.deqp.level") == std::string::npos);
        REQUIRE(features.find("feature:android.software.opengles.deqp.level") == std::string::npos);

        const std::string sensors = sess->adb_shell(L"dumpsys sensorservice", 10000u).output;
        INFO("sensors_head=" << sensors.substr(0u, std::min<size_t>(sensors.size(), 900u)));
        REQUIRE(sensors.find("android.sensor.accelerometer") != std::string::npos);
        REQUIRE(sensors.find("android.sensor.gyroscope") != std::string::npos);

        // Verify gpuservice is alive with zero BPF abort tombstones.
        const std::string gpu_pid = trim_str(sess->adb_shell(L"pidof gpuservice", 5000u).output);
        INFO("gpuservice_pid=" << gpu_pid);
        REQUIRE_FALSE(gpu_pid.empty());
        const std::string gpu_tombstones = trim_str(sess->adb_shell(
            L"sh -c 'grep -l gpuservice /data/tombstones/* 2>/dev/null || true'", 5000u).output);
        REQUIRE(gpu_tombstones.empty());

        const uint64_t hlt_before = sess->vm->aggregate_exit_stats().halt_exits;
        const double idle_cpu = measure_settled_idle_cpu_pct();
        const uint64_t hlt_after = sess->vm->aggregate_exit_stats().halt_exits;
        const std::string avcs = trim_str(sess->adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
        std::printf("[Phase 6H Compat 4GB] idle_cpu=%.3f%% hlt_delta=%llu gpuservice_pid=%s avcs=%zu\n",
                    idle_cpu, static_cast<unsigned long long>(hlt_after - hlt_before),
                    gpu_pid.c_str(), avcs.size());
        std::fflush(stdout);
        INFO("compat_4g_avcs=" << avcs);
        REQUIRE(idle_cpu < 1.0);
        REQUIRE(hlt_after == hlt_before);
        REQUIRE(avcs.empty());
        sess->stop();
    }

    // 2. 2 GB Instance (Review Focus #1): single-write dynamic low_ram flips cleanly to true.
    {
        TempDir tmp("qiv_phase6h_compat_2g");
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto inst_res = mgr.create_instance(
            "Qiv6H_Compat2G", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Low);
        REQUIRE(inst_res.has_value());
        qiv::app::InstanceConfig cfg = *inst_res;
        cfg.ram_mb = 2048u;
        cfg.vcpu_count = 2u;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.dpi = 240u;
        cfg.adb_port = 15607u;

        auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6H_C2G");
        REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.config.low_ram", 5000u).output) == "true");
        const std::string avcs = trim_str(sess->adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
        INFO("compat_2g_avcs=" << avcs);
        REQUIRE(avcs.empty());
        sess->stop();
    }
}

TEST_CASE("Phase 6H Paravirtual Camera Gate: live cyan NV12 frame reaches Camera2 JPEG and releases <=250ms on stop", "[phase6h][camera][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6h_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6H_HW=1 with staged AOSP 16 + adb.exe to run Phase 6H Camera Gate.");
    }

    TempDir tmp("qiv_phase6h_camera");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "Qiv6H_Camera", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.vcpu_count = 4u;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.dpi = 240u;
    cfg.adb_port = 15608u;
    cfg.camera_source = "auto_webcam";

    auto sess = boot_live_android(
        stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6H_CAM", /*enable_camera=*/true);
    REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(sess->devices->camera_device() != nullptr);

    // 1. Verify /dev/qiv_camera permissions (0660) & SELinux label (qiv_camera_device) and idle zero-capture state.
    const std::string dev_stat = trim_str(sess->adb_shell(L"ls -lZ /dev/qiv_camera", 5000u).output);
    INFO("dev_qiv_camera=" << dev_stat);
    REQUIRE(dev_stat.find("crw-rw----") != std::string::npos);
    REQUIRE(dev_stat.find("qiv_camera_device") != std::string::npos);
    REQUIRE(sess->devices->camera_device()->is_guest_ready());
    REQUIRE_FALSE(sess->devices->camera_device()->is_capture_active());

    // 2. Inject deterministic high-frequency cyan vertical-stripe NV12 (32 alternating bright/dark
    //    cyan stripes across 640x480: bright Y=215, dark Y=45, U=166, V=16). Preserves bright-cyan
    //    mean RGB AND proves EmulatedSensor::ProcessYUV420 delivers full native resolution (no 20x20 mosaic).
    constexpr uint32_t kTestW = 640u;
    constexpr uint32_t kTestH = 480u;
    std::vector<uint8_t> cyan_nv12(kTestW * kTestH * 3u / 2u, 0u);
    for (uint32_t y = 0u; y < kTestH; ++y) {
        uint8_t* row = cyan_nv12.data() + static_cast<size_t>(y) * kTestW;
        for (uint32_t x = 0u; x < kTestW; ++x) {
            const bool bright_stripe = ((x / 10u) % 2u) == 0u;
            row[x] = bright_stripe ? 215u : 45u;
        }
    }
    uint8_t* uv = cyan_nv12.data() + kTestW * kTestH;
    for (size_t i = 0u; i < (kTestW * kTestH) / 2u; i += 2u) {
        uv[i] = 166u;
        uv[i + 1u] = 16u;
    }
    sess->devices->camera_device()->set_synthetic_test_frame(cyan_nv12, kTestW, kTestH);

    // 3. Grant Camera2 runtime permissions, suppress first-run location dialog, and launch Camera2.
    (void)sess->adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    (void)sess->adb_shell(L"rm -f /sdcard/DCIM/Camera/*.jpg /sdcard/Pictures/*.jpg", 5000u);
    static constexpr const wchar_t* kCameraPerms[] = {
        L"android.permission.CAMERA",
        L"android.permission.RECORD_AUDIO",
        L"android.permission.ACCESS_FINE_LOCATION",
        L"android.permission.ACCESS_COARSE_LOCATION",
        L"android.permission.READ_MEDIA_IMAGES",
        L"android.permission.READ_MEDIA_VIDEO",
        L"android.permission.WRITE_EXTERNAL_STORAGE",
    };
    for (const wchar_t* perm : kCameraPerms) {
        (void)sess->adb_shell(std::wstring(L"pm grant com.android.camera2 ") + perm, 5000u);
    }
    // Pre-seed Camera2 prefs so first-run "Remember photo locations?" prompt does not block viewfinder.
    (void)sess->adb_shell(
        L"sh -c 'u=$(stat -c %u:%g /data/data/com.android.camera2); "
        L"mkdir -p /data/data/com.android.camera2/shared_prefs; "
        L"printf \"<?xml version=\\\"1.0\\\" encoding=\\\"utf-8\\\" standalone=\\\"yes\\\" ?>\\n"
        L"<map><string name=\\\"pref_camera_recordlocation_key\\\">0</string>"
        L"<boolean name=\\\"pref_camera_first_use_hint_shown_key\\\" value=\\\"false\\\" /></map>\\n\" "
        L"> /data/data/com.android.camera2/shared_prefs/com.android.camera2_preferences.xml; "
        L"chown -R $u /data/data/com.android.camera2/shared_prefs; "
        L"chmod 660 /data/data/com.android.camera2/shared_prefs/com.android.camera2_preferences.xml; "
        L"chcon -R $(stat -c %C /data/data/com.android.camera2) /data/data/com.android.camera2/shared_prefs'",
        10000u);

    REQUIRE(sess->adb_shell(
        L"am start -W -n com.android.camera2/com.android.camera.CameraActivity", 15000u).exit_code == 0u);

    // Wait for guest EmulatedSensor -> /dev/qiv_camera -> host QivCameraDevice active streaming.
    bool streaming = false;
    for (int i = 0; i < 60; ++i) {
        if (sess->devices->camera_device()->is_capture_active() &&
            sess->devices->camera_device()->frames_published() >= 3ULL) {
            streaming = true;
            break;
        }
        // Dismiss any first-run confirm button if Camera2 presented one.
        if (i == 15 || i == 30) {
            const std::string ui_xml = sess->adb_shell(
                L"sh -c 'uiautomator dump /data/local/tmp/cam_ui.xml >/dev/null 2>&1 && cat /data/local/tmp/cam_ui.xml'",
                10000u).output;
            if (auto pt = find_ui_bounds_center(ui_xml, "confirm_button"); pt.has_value()) {
                (void)sess->adb_shell(
                    L"input tap " + std::to_wstring(pt->first) + L" " + std::to_wstring(pt->second), 5000u);
            } else if (auto pt2 = find_ui_bounds_center(ui_xml, "NEXT"); pt2.has_value()) {
                (void)sess->adb_shell(
                    L"input tap " + std::to_wstring(pt2->first) + L" " + std::to_wstring(pt2->second), 5000u);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("frames_published=" << sess->devices->camera_device()->frames_published());
    REQUIRE(streaming);

    // 4. Capture a JPEG photo via shutter_button / KEYCODE_CAMERA (dismissing any first-run dialog first).
    std::this_thread::sleep_for(std::chrono::seconds(1));
    std::string last_ui_xml;
    auto try_dismiss_or_shoot = [&]() {
        last_ui_xml = sess->adb_shell(
            L"sh -c 'uiautomator dump /data/local/tmp/cam_ui.xml >/dev/null 2>&1 && cat /data/local/tmp/cam_ui.xml'",
            10000u).output;
        bool dismissed = false;
        for (const char* btn : {"confirm_button", "text=\"NEXT\"", "text=\"Next\"", "text=\"ALLOW\"", "text=\"Allow\""}) {
            if (auto pt = find_ui_bounds_center(last_ui_xml, btn); pt.has_value()) {
                (void)sess->adb_shell(
                    L"input tap " + std::to_wstring(pt->first) + L" " + std::to_wstring(pt->second), 5000u);
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                dismissed = true;
                break;
            }
        }
        if (dismissed) {
            last_ui_xml = sess->adb_shell(
                L"sh -c 'uiautomator dump /data/local/tmp/cam_ui.xml >/dev/null 2>&1 && cat /data/local/tmp/cam_ui.xml'",
                10000u).output;
        }
        if (auto pt = find_ui_bounds_center(last_ui_xml, "shutter_button"); pt.has_value()) {
            (void)sess->adb_shell(
                L"input tap " + std::to_wstring(pt->first) + L" " + std::to_wstring(pt->second), 5000u);
        } else {
            (void)sess->adb_shell(L"input keyevent 27", 5000u);
        }
    };
    try_dismiss_or_shoot();

    std::string remote_jpg;
    for (int attempt = 0; attempt < 30; ++attempt) {
        remote_jpg = trim_str(sess->adb_shell(
            L"sh -c 'ls -1t /sdcard/DCIM/Camera/*.jpg /sdcard/DCIM/Camera/*.jpeg /sdcard/Pictures/*.jpg /sdcard/Pictures/*.jpeg 2>/dev/null | head -n 1'",
            5000u).output);
        if (!remote_jpg.empty()) {
            break;
        }
        if (attempt == 6 || attempt == 14 || attempt == 22) {
            try_dismiss_or_shoot();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("remote_jpg=" << remote_jpg << " ui_xml_len=" << last_ui_xml.size());
    REQUIRE_FALSE(remote_jpg.empty());

    // Wait briefly so MediaStore / Camera2 finishes flushing JPEG EOF bytes.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto local_jpg = tmp.path / "qiv_6h_captured.jpg";
    const std::wstring remote_jpg_w(remote_jpg.begin(), remote_jpg.end());
    REQUIRE(run_proc(
        adb_exe,
        L"-s " + sess->serial_id + L" pull \"" + remote_jpg_w + L"\" \"" + local_jpg.wstring() + L"\"",
        12000u).exit_code == 0u);

    const MeanRgb rgb = decode_jpeg_center_mean_rgb(local_jpg);
    INFO("jpg_w=" << rgb.width << " jpg_h=" << rgb.height
         << " mean_r=" << rgb.r << " mean_g=" << rgb.g << " mean_b=" << rgb.b
         << " stripe_transitions=" << rgb.stripe_transitions);
    REQUIRE(rgb.ok);
    REQUIRE(rgb.r < 90.0);
    REQUIRE(rgb.g > 150.0);
    REQUIRE(rgb.b > 150.0);
    // High-frequency spatial resolution check: 32 alternating 10px stripes across the middle 80%
    // yields ~50 transitions at full resolution vs < 12 if downsampled by EmulatedScene 20x20.
    REQUIRE(rgb.stripe_transitions >= 24u);

    // 5. Force-stop Camera2 and assert prompt Android teardown + strict <=250 ms host release on STOP (Review Focus #5).
    auto* cam_dev = sess->devices->camera_device();
    auto* cam_ctrl = cam_dev->control_page_for_test();
    REQUIRE(cam_ctrl != nullptr);
    (void)sess->adb_shell(L"am force-stop com.android.camera2", 8000u);
    const auto t_after_stop = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> t_guest_stopped;
    while (cam_dev->is_capture_active() || !t_guest_stopped.has_value()) {
        if (!t_guest_stopped.has_value() &&
            std::atomic_ref<uint32_t>(cam_ctrl->stream_state).load(std::memory_order_acquire) ==
                QIV_CAMERA_STATE_STOPPED) {
            t_guest_stopped = std::chrono::steady_clock::now();
        }
        if (t_guest_stopped.has_value() && !cam_dev->is_capture_active()) {
            break;
        }
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_after_stop).count();
        if (elapsed_ms > 2000.0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto t_host_released = std::chrono::steady_clock::now();
    const double total_release_ms =
        std::chrono::duration<double, std::milli>(t_host_released - t_after_stop).count();
    const double host_release_ms = t_guest_stopped.has_value()
                                       ? std::chrono::duration<double, std::milli>(t_host_released - *t_guest_stopped).count()
                                       : total_release_ms;
    INFO("total_release_ms=" << total_release_ms << " host_release_ms=" << host_release_ms);
    REQUIRE(t_guest_stopped.has_value());
    REQUIRE_FALSE(cam_dev->is_capture_active());
    REQUIRE(total_release_ms <= 1000.0);
    REQUIRE(host_release_ms <= 250.0);

    cam_dev->clear_synthetic_test_frame();

    // 6. Idle invariants: <1.0% CPU, 0 HLT, 0 CPU readbacks, 0 camera/HAL AVCs.
    (void)sess->adb_shell(L"input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const uint64_t hlt_before = sess->vm->aggregate_exit_stats().halt_exits;
    const double idle_cpu = measure_settled_idle_cpu_pct();
    const uint64_t hlt_after = sess->vm->aggregate_exit_stats().halt_exits;
    const uint64_t readbacks = sess->angle->cpu_readback_count();
    const std::string avcs = trim_str(sess->adb_shell(
        L"dmesg | grep 'avc: denied' | grep -E 'qiv_camera|hal_camera|qiv_|vendor_qiv_|hal_sensors|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
        10000u).output);
    std::printf("[Phase 6H Camera] jpg=%ux%u rgb=(%.1f,%.1f,%.1f) total_stop=%.1fms host_stop=%.1fms idle_cpu=%.3f%% hlt_delta=%llu avcs=%zu\n",
                rgb.width, rgb.height, rgb.r, rgb.g, rgb.b, total_release_ms, host_release_ms, idle_cpu,
                static_cast<unsigned long long>(hlt_after - hlt_before), avcs.size());
    std::fflush(stdout);
    INFO("camera_avcs=" << avcs);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(hlt_after == hlt_before);
    REQUIRE(readbacks == 0u);
    REQUIRE(avcs.empty());

    sess->stop();
}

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

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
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

    ~LiveAndroidSession() {
        stop();
    }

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
    bool require_root = true) {
    if (require_root && qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }
    auto plan_res = qiv::app::build_android_launch_plan(stage_dir, bzimage, cfg, userdata_img);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    auto s = std::make_unique<LiveAndroidSession>();
    s->adb_exe = adb_exe;
    s->serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6F Verification";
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

    (void)run_proc(adb_exe, L"start-server", 10000u);
    bool boot_completed = false;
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
        // On `user` images `ro.debuggable=0` disables the serial console service; fall back to ADB.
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

    // Automatic host-owner CPIO ADB authentication under ro.adb.secure=1 (zero serial key injection).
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
    if (require_root) {
        const std::string build_type = trim_str(s->adb_shell(L"getprop ro.build.type", 5000u).output);
        if (build_type == "user") {
            s->stop();
            SKIP("not run: needs root on user image");
        }
        REQUIRE(ensure_adb_root(adb_exe, s->serial_id));
    }
    return s;
}

bool require_phase6f_gate_env(
    std::filesystem::path& out_stage,
    std::filesystem::path& out_bzimage,
    std::wstring& out_adb) {
    out_stage = find_stage_dir();
    out_bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    out_adb = locate_exe(L"adb.exe");
    return env_flag_enabled(L"QIV_REQUIRE_PHASE6F_HW") &&
           std::filesystem::exists(out_stage / "system.erofs.img") &&
           std::filesystem::exists(out_stage / "vendor.erofs.img") &&
           std::filesystem::exists(out_stage / "userdata.ext4.img") &&
           std::filesystem::exists(out_bzimage) &&
           !out_adb.empty();
}

// Counts dark text ink pixels inside the Settings text label column [10%..35%] x [15%..95%].
// Icons sit strictly to the left (x < 9% at 1280x720 @ 240 dpi); when Skia blank-text occurs,
// the entire label column is solid white/off-white (0 dark ink pixels).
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
            // Android Settings light theme uses white/off-white (~240..255) cards with dark text (<140).
            if (luma < 140u) {
                ++dark_ink;
            }
        }
    }
    return dark_ink;
}

std::vector<uint8_t> decode_base64_ascii(std::string_view b64) {
    static constexpr int8_t kLut[128] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    };
    std::vector<uint8_t> out;
    out.reserve((b64.size() * 3u) / 4u);
    uint32_t val = 0u;
    int valb = -8;
    for (char ch : b64) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (uch >= 128u || kLut[uch] < 0) {
            if (ch == '=') {
                break;
            }
            continue;
        }
        val = (val << 6u) | static_cast<uint32_t>(kLut[uch]);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> static_cast<uint32_t>(valb)) & 0xFFu));
            valb -= 8;
        }
    }
    return out;
}

constexpr std::string_view kSampleAvcAacMp4B64 =
    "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"
    "QVZDIGNvZGVjIC0gQ29weWxlZnQgMjAwMy0yMDI1IC0gaHR0cDovL3d3dy52aWRlb2xhbi5vcmcveDI2"
    "NC5odG1sIC0gb3B0aW9uczogY2FiYWM9MCByZWY9MyBkZWJsb2NrPTE6MDowIGFuYWx5c2U9MHgxOjB4"
    "MTExIG1lPWhleCBzdWJtZT03IHBzeT0xIHBzeV9yZD0xLjAwOjAuMDAgbWl4ZWRfcmVmPTEgbWVfcmFu"
    "Z2U9MTYgY2hyb21hX21lPTEgdHJlbGxpcz0xIDh4OGRjdD0wIGNxbT0wIGRlYWR6b25lPTIxLDExIGZh"
    "c3RfcHNraXA9MSBjaHJvbWFfcXBfb2Zmc2V0PS0yIHRocmVhZHM9MiBsb29rYWhlYWRfdGhyZWFkcz0x"
    "IHNsaWNlZF90aHJlYWRzPTAgbnI9MCBkZWNpbWF0ZT0xIGludGVybGFjZWQ9MCBibHVyYXlfY29tcGF0"
    "PTAgY29uc3RyYWluZWRfaW50cmE9MCBiZnJhbWVzPTAgd2VpZ2h0cD0wIGtleWludD0yNTAga2V5aW50"
    "X21pbj00IHNjZW5lY3V0PTQwIGludHJhX3JlZnJlc2g9MCByY19sb29rYWhlYWQ9NDAgcmM9YWJyIG1i"
    "dHJlZT0xIGJpdHJhdGU9MTAgcmF0ZXRvbD0xLjAgcWNvbXA9MC42MCBxcG1pbj0wIHFwbWF4PTY5IHFw"
    "c3RlcD00IGlwX3JhdGlvPTEuNDAgYXE9MToxLjAwAIAAAAAfZYiEDvEYoAAocxwABNajgACDbJycnXXX"
    "XXXXXXXXXgE4jNrI2iVslbJVz/PXXH/1r9+uNf8eP588a/v7/z540G/1tHRGMQugTLCFn5A3FlHEa/kN"
    "fy+QH0ohNhLv8IVYYIKiZPFzzxfSdXGL6c7HLxDUUUUG4AE664rvHPf7P39vi3E00vVXdh3P7503Zsxs"
    "/uQyfBhn9wMnwYZ/eEfHwB7+5D4+DJ9/cuABBCuJoqVn5//s/x/6/+93rVkzXPVd/Q10UIwIqKKKKKKK"
    "GLbI2jYSzEgzrm/NT4cBBiuKAnVXz//fv/9f11Na1Tjc78u/I+U85zqKeeeeeeedQnnOooG+mAe6qfle"
    "Ac8WDgEGK4oCdWfb/+5+f/X/3u74hfXrv4zv4Hy+USzmNFFFFFFly8YkEIipVesSl6lUyCjgAQIriYK1"
    "V9v/77/1/8tXfCV1m9+3OdBLzzqWzPaXtLyXmtKb6UWJZhsFnsIxauABCCuRoqK+f/6vf/r/73d6kTJV"
    "37/QCQkJjtUoJCQkJmCQkJmeqKXScY2XJE3JcmjDgAD8K4nihmft//U7/9f/Wa1cvW6v5+t50F9PQg5F"
    "+ujo6DUUBXTgn9LRLIkoCzUdUp8BCCuRgrK9//77/5/7y9XJWqd+Z7/gAwMDQWNrJEiRK8DZ72DTRvhB"
    "AgUVKpl4IcABBCuKAnVn5//t/p/6/+93rVy6bzzW+B8oolyGNFFFFFEECJUMJIVKYCnIvZsKJduAAQYr"
    "icKVV8//37//8+b4mpdXTx7X8/Q+jzyUsueeeeeS888l20pEk0SQTXCUeAAAAAZBmjgd4RgBBCuJoqZX"
    "5//tft/6/+81fEukzOKrQ+lFCHSKiiiiiiihuMcKyYlmJBZqOhLgAQIriaKmV8//35/6/9b1rg4rK31f"
    "v7Ceed88JTzzzz9U86r0Xpe9FaXDSyYkwcuAAQgrkcKSvt//T8f+v/vNauSonr2vnQBgYGwsWsGNmwY2"
    "bNsg0quaqtGJE5ilnqKKU4AA9iuRYsd1+3/9Xv/5/971d6xxVePbO/IjFgcNq1gYGBgdHwOuOCpjjVWW"
    "YVqVXCjgAQgrkaKlPf/+/X/z/5XepaVrN8OfICQkJjtYUEhISEhITTKza2yMpOhtuSDoua40cAEAK4nC"
    "luv0//u/b/1/9Zq+J12l/P1XfsNdFCDkVFFFBl0GX6zrRRl0fjEsL4mMhFu4AQgriYK1Pn//lP/z/xer"
    "0uVV+POvn6Hy5pznUaeeeeeee6hSi5dAovdJMpBDgAEEK4oiZt+f/7P8f+v/vd64tJtvqs4aGZ/+/DNj"
    "gAPlFEtBjRRRRRcYovlxiB0EUxS5UMT2CEtXAQQrhuyvn//lP/v/zc0u9XWfP3fP6j4a9cpYY69evXOZ"
    "Oas9c7lkSS5JcklDgAFMK5JiRI/17/241rovjc0arQAAAxbaoAAAAAMOPDw8PD1vBAAABgw72h4f/gPn"
    "/T+gS/xwAUIriu73vm/j4ypfttfG7txgd9/f39ybd9/f39/cE/8fHx8ZgM/v7++gAZPj4+ABn9/f3Ic=";

} // namespace

TEST_CASE("Phase 6F GPU & Skia Text Gate: Custom Adreno 540/640 and tiers Adreno 710/740/840 render text cleanly", "[phase6f][gpu_text][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6f_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6F_HW=1 with staged AOSP 16 + adb.exe to run Phase 6F GPU/Text Gate.");
    }

    struct GpuTextMatrixCase {
        const char* label;
        const char* catalog_id;
        const char* vendor;
        const char* renderer;
        uint16_t adb_port;
        const char* marker;
    };
    const std::array<GpuTextMatrixCase, 5> targets = {{
        {"custom_adreno_540", nullptr,      "Qualcomm", "Adreno (TM) 540", 15591u, "QIV6F_G540"},
        {"custom_adreno_640", nullptr,      "Qualcomm", "Adreno (TM) 640", 15592u, "QIV6F_G640"},
        {"adreno_710",        "adreno_710", "Qualcomm", "Adreno (TM) 710", 15598u, "QIV6F_G710"},
        {"adreno_740",        "adreno_740", "Qualcomm", "Adreno (TM) 740", 15593u, "QIV6F_G740"},
        {"adreno_840",        "adreno_840", "Qualcomm", "Adreno (TM) 840", 15594u, "QIV6F_G840"},
    }};

    for (const auto& tc : targets) {
        TempDir tmp("qiv_phase6f_gpu");
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto inst_res = mgr.create_instance(
            std::string("Qiv6F_") + tc.label, stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
        REQUIRE(inst_res.has_value());
        qiv::app::InstanceConfig cfg = *inst_res;
        cfg.ram_mb = 4096u;
        cfg.vcpu_count = 4u;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.dpi = 240u;
        cfg.adb_port = tc.adb_port;

        if (tc.catalog_id != nullptr) {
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
        cfg.identity_overrides_enabled = true;

        auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), tc.marker);
        REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");

        // 1. Verify GLES vendor/renderer parity in SurfaceFlinger and vendor GPU properties.
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.vendor.qiv_gpu_vendor", 5000u).output) == tc.vendor);
        REQUIRE(trim_str(sess->adb_shell(L"getprop ro.vendor.qiv_gpu_renderer", 5000u).output) == tc.renderer);
        const std::string sf_dump = sess->adb_shell(L"dumpsys SurfaceFlinger", 10000u).output;
        INFO("gpu_id=" << tc.label << " expected_renderer=" << tc.renderer);
        REQUIRE(sf_dump.find(tc.vendor) != std::string::npos);
        REQUIRE(sf_dump.find(tc.renderer) != std::string::npos);

        // 2. Verify Vulkan deviceName parity via QivVkTestApk.
        (void)sess->adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        (void)run_proc(adb_exe, L"-s " + sess->serial_id + L" logcat -c", 5000u);
        const auto vk_start = sess->adb_shell(
            L"am start -W -n com.qivplayer.vktestapk/android.app.NativeActivity", 15000u);
        REQUIRE(vk_start.exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const auto vk_log = run_proc(adb_exe, L"-s " + sess->serial_id + L" logcat -d -s QivVkTestApk:V", 8000u);
        INFO("vk_log(" << tc.label << ")=" << vk_log.output);
        REQUIRE(vk_log.output.find("QIV_VK_TEST_ICD_OK device=" + std::string(tc.renderer)) != std::string::npos);
        (void)sess->adb_shell(L"am force-stop com.qivplayer.vktestapk", 5000u);

        // 3. Launch Settings and verify non-blank Skia text pixels in the text label band (IboShadowCache fix).
        const auto settings_start = sess->adb_shell(
            L"am start -W -n com.android.settings/.Settings", 15000u);
        REQUIRE(settings_start.exit_code == 0u);
        std::this_thread::sleep_for(std::chrono::seconds(3));
        const auto cap_rc = sess->adb_shell(L"screencap /data/local/tmp/qiv_6f_settings.raw", 12000u);
        REQUIRE(cap_rc.exit_code == 0u);
        const auto local_raw = tmp.path / (std::string("settings_") + tc.label + ".raw");
        const auto pull_rc = run_proc(
            adb_exe, L"-s " + sess->serial_id + L" pull /data/local/tmp/qiv_6f_settings.raw \"" + local_raw.wstring() + L"\"",
            12000u);
        REQUIRE(pull_rc.exit_code == 0u);
        const size_t ink_pixels = count_settings_text_ink_pixels(local_raw);
        INFO("gpu_id=" << tc.label << " settings_text_ink_pixels=" << ink_pixels);
        REQUIRE(ink_pixels >= 1500u);

        REQUIRE(sess->presenter.presented_frame_count() > 0u);
        REQUIRE(sess->angle->cpu_readback_count() == 0u);

        const std::string avcs = sess->adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_asg|vendor_qiv_gpu_prop|mediaswcodec' || true", 10000u).output;
        INFO("gpu_avcs(" << tc.label << ")=" << avcs);
        REQUIRE(trim_str(avcs).empty());
        sess->stop();
    }
}

TEST_CASE("Phase 6F Identity & ADB Security Gate: Galaxy S23 Ultra device_name, release-keys, no su, and CPIO ADB", "[phase6f][identity][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6f_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6F_HW=1 with staged AOSP 16 + adb.exe to run Phase 6F Identity Gate.");
    }

    TempDir tmp("qiv_phase6f_identity");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "Galaxy S23 Ultra", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.vcpu_count = 4u;
    cfg.adb_port = 15595u;

    const auto* s23 = qiv::app::find_device_model_preset("samsung_s23_ultra");
    REQUIRE(s23 != nullptr);
    cfg.name = s23->marketing_name;
    cfg.device_name = s23->marketing_name;
    cfg.model_preset_id = s23->id;
    cfg.device_brand = s23->brand;
    cfg.device_manufacturer = s23->manufacturer;
    cfg.device_model = s23->model;
    cfg.device_code = s23->device_code;
    cfg.identity_overrides_enabled = true;

    auto sess = boot_live_android(
        stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6F_ID", /*require_root=*/false);

    REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.model", 5000u).output) == "SM-S918B");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.brand", 5000u).output) == "samsung");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.device", 5000u).output) == "dm3q");

    // Wait briefly for qiv-boot-setup oneshot to finish writing Settings.Global.device_name.
    std::string dev_name;
    for (int i = 0; i < 15; ++i) {
        dev_name = trim_str(sess->adb_shell(L"settings get global device_name", 5000u).output);
        if (dev_name == "Galaxy S23 Ultra") {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    INFO("settings_global_device_name=" << dev_name);
    REQUIRE(dev_name == "Galaxy S23 Ultra");
    REQUIRE(trim_str(sess->adb_shell(L"getprop net.hostname", 5000u).output) == "Galaxy-S23-Ultra");

    // S3.5a (Rule A): assert truthful build type/tags/fingerprint for whichever flavour is booted + zero su binaries.
    const std::string build_type = trim_str(sess->adb_shell(L"getprop ro.build.type", 5000u).output);
    const std::string build_tags = trim_str(sess->adb_shell(L"getprop ro.build.tags", 5000u).output);
    const std::string dlkm_tags = trim_str(sess->adb_shell(L"getprop ro.vendor_dlkm.build.tags", 5000u).output);
    const std::string display_id = trim_str(sess->adb_shell(L"getprop ro.build.display.id", 5000u).output);
    const std::string fp = trim_str(sess->adb_shell(L"getprop ro.build.fingerprint", 5000u).output);
    INFO("build_type=" << build_type << " build_tags=" << build_tags << " display_id=" << display_id
         << " ro.build.fingerprint=" << fp);

    REQUIRE((build_type == "user" || build_type == "userdebug"));
    REQUIRE((build_tags == "release-keys" || build_tags == "test-keys"));
    if (!dlkm_tags.empty()) {
        REQUIRE(dlkm_tags == build_tags);
    }
    REQUIRE(fp.starts_with("QivPlayer/qivplayer_x86_64/qivplayer:"));
    REQUIRE(fp.ends_with(":" + build_type + "/" + build_tags));

    if (build_type == "user") {
        REQUIRE(display_id.find("userdebug") == std::string::npos);
        const std::string qiv_test_pkgs = trim_str(
            sess->adb_shell(L"pm list packages | grep -i qivtest || true", 8000u).output);
        INFO("user_qivtest_pkgs=" << qiv_test_pkgs);
        REQUIRE(qiv_test_pkgs.empty());
    }
    if (build_tags == "release-keys") {
        REQUIRE(display_id.find("test-keys") == std::string::npos);
    }

    const std::string su_check = trim_str(sess->adb_shell(
        L"sh -c 'if [ -e /system/xbin/su ] || [ -e /system/bin/su ]; then echo PRESENT; else echo ABSENT; fi'",
        5000u).output);
    REQUIRE(su_check == "ABSENT");

    sess->stop();
}

TEST_CASE("Phase 6F Storage Gate: 64 GB decimal sparse grow reports 64 GB (not 128 GB) with nodelalloc", "[phase6f][storage][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6f_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6F_HW=1 with staged AOSP 16 + adb.exe to run Phase 6F Storage Gate.");
    }

    TempDir tmp("qiv_phase6f_storage");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "Qiv6FStorage", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.vcpu_count = 4u;
    cfg.adb_port = 15596u;
    const auto ud_path = mgr.userdata_path(cfg.id);

    // Boot 1 (2 GiB baseline): drop sentinel file on /data.
    {
        auto sess1 = boot_live_android(stage_dir, bzimage, adb_exe, cfg, ud_path, "QIV6F_ST1");
        const auto wr = sess1->adb_shell(
            L"sh -c 'printf QIV_PHASE6F_STORAGE_SENTINEL > /data/local/tmp/qiv_6f_sentinel.txt && sync'",
            10000u);
        REQUIRE(wr.exit_code == 0u);
        sess1->stop();
    }

    // Grow clone to 64 GB decimal tier (~55.998 GB, 4 MiB aligned).
    const auto grow_res = qiv::app::ensure_userdata_sparse_size(ud_path, 64u);
    REQUIRE(grow_res.has_value());
    REQUIRE(grow_res->is_sparse);
    REQUIRE(grow_res->logical_bytes == qiv::app::compute_userdata_logical_bytes(64u));
    REQUIRE(grow_res->allocated_bytes < 2684354560ULL); // < 2.5 GiB

    // Boot 2 (64 GB grown): verify resize2fs expanded /data into (50e9, 64e9], nodelalloc mounted, sentinel intact.
    {
        auto sess2 = boot_live_android(stage_dir, bzimage, adb_exe, cfg, ud_path, "QIV6F_ST2");
        REQUIRE(trim_str(sess2->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        REQUIRE(trim_str(sess2->adb_shell(L"cat /data/local/tmp/qiv_6f_sentinel.txt", 8000u).output) ==
                "QIV_PHASE6F_STORAGE_SENTINEL");

        const std::string mount_data = sess2->adb_shell(L"mount | grep ' /data '", 8000u).output;
        INFO("mount_data=" << mount_data);
        REQUIRE(mount_data.find("nodelalloc") != std::string::npos);

        const std::string df_out = sess2->adb_shell(L"df -k /data", 8000u).output;
        INFO("df_k_data=" << df_out);
        uint64_t total_kib = 0ULL;
        std::istringstream iss(df_out);
        std::string line;
        while (std::getline(iss, line)) {
            if (line.find("/dev/block/qiv_blk2") != std::string::npos ||
                line.find("/data") != std::string::npos) {
                std::istringstream ls(line);
                std::string fs;
                ls >> fs >> total_kib;
                if (total_kib > 0ULL) {
                    break;
                }
            }
        }
        const uint64_t total_bytes = total_kib * 1024ULL;
        INFO("total_kib=" << total_kib << " total_bytes=" << total_bytes);
        REQUIRE(total_bytes > 50'000'000'000ULL);
        REQUIRE(total_bytes <= 64'000'000'000ULL);

        const std::string fsck_avcs = sess2->adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_resize_data|fsck' || true", 10000u).output;
        REQUIRE(trim_str(fsck_avcs).empty());
        sess2->stop();
    }

    const auto post_stats = qiv::app::query_userdata_storage_stats(ud_path);
    REQUIRE(post_stats.has_value());
    INFO("post_allocated_bytes=" << post_stats->allocated_bytes);
    REQUIRE(post_stats->allocated_bytes < 2684354560ULL);
}

TEST_CASE("Phase 6F Media Gate: AIDL Codec2, Clearkey DRM, live H.264/AAC decode & zero mediaswcodec AVCs", "[phase6f][media][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6f_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6F_HW=1 with staged AOSP 16 + adb.exe to run Phase 6F Media Gate.");
    }

    TempDir tmp("qiv_phase6f_media");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "Qiv6FMedia", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.vcpu_count = 4u;
    cfg.adb_port = 15597u;

    auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6F_MED");

    REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(sess->adb_shell(L"getprop media.c2.hal.selection", 5000u).output) == "aidl");
    REQUIRE(trim_str(sess->adb_shell(L"getprop debug.c2.use_dmabufheaps", 5000u).output) == "1");
    REQUIRE(trim_str(sess->adb_shell(L"getprop init.svc.media.swcodec", 5000u).output) == "running");

    const std::string drm_check = trim_str(
        sess->adb_shell(L"service check android.hardware.drm.IDrmFactory/clearkey", 8000u).output);
    INFO("drm_check=" << drm_check);
    REQUIRE(drm_check.find("found") != std::string::npos);

    const std::string media_dump = sess->adb_shell(L"dumpsys media.player", 15000u).output;
    REQUIRE(media_dump.find("c2.android.avc.decoder") != std::string::npos);
    REQUIRE(media_dump.find("c2.android.vp9.decoder") != std::string::npos);
    REQUIRE(media_dump.find("c2.android.av1.decoder") != std::string::npos);
    REQUIRE(media_dump.find("c2.android.aac.decoder") != std::string::npos);
    REQUIRE(media_dump.find("c2.android.opus.decoder") != std::string::npos);

    // Live AIDL Codec2 H.264 + AAC decode exercise under SELinux Enforcing:
    // Push a self-contained 64x64 H.264 Baseline + 44.1 kHz AAC MP4 and play it via the system video player
    // (CCodec -> c2.android.avc.decoder & c2.android.aac.decoder in mediaswcodec).
    const std::vector<uint8_t> mp4_bytes = decode_base64_ascii(kSampleAvcAacMp4B64);
    REQUIRE(mp4_bytes.size() == 3419u);
    const auto local_mp4 = tmp.path / "qiv_6f_sample.mp4";
    {
        std::ofstream ofs(local_mp4, std::ios::binary | std::ios::trunc);
        REQUIRE(ofs.is_open());
        ofs.write(reinterpret_cast<const char*>(mp4_bytes.data()),
                  static_cast<std::streamsize>(mp4_bytes.size()));
    }
    (void)sess->adb_shell(L"mkdir -p /sdcard/Movies", 5000u);
    const auto push_rc = run_proc(
        adb_exe,
        L"-s " + sess->serial_id + L" push \"" + local_mp4.wstring() + L"\" /sdcard/Movies/qiv_6f_sample.mp4",
        10000u);
    INFO("push_mp4=" << push_rc.output);
    REQUIRE(push_rc.exit_code == 0u);

    (void)sess->adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    static constexpr const wchar_t* kGalleryPerms[] = {
        L"android.permission.READ_MEDIA_VIDEO",
        L"android.permission.READ_MEDIA_IMAGES",
        L"android.permission.READ_EXTERNAL_STORAGE",
        L"android.permission.WRITE_EXTERNAL_STORAGE",
    };
    for (const wchar_t* perm : kGalleryPerms) {
        (void)sess->adb_shell(std::wstring(L"pm grant com.android.gallery3d ") + perm, 5000u);
    }
    (void)run_proc(adb_exe, L"-s " + sess->serial_id + L" logcat -c", 5000u);
    const std::wstring play_cmd =
        L"am start -W -n com.android.gallery3d/.app.MovieActivity "
        L"-a android.intent.action.VIEW -d file:///sdcard/Movies/qiv_6f_sample.mp4 -t video/mp4";
    const auto play_rc = sess->adb_shell(play_cmd, 15000u);
    INFO("play_rc=" << play_rc.output);
    REQUIRE(play_rc.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    (void)sess->adb_shell(L"input keyevent 126", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(4));

    const auto ccodec_log = run_proc(
        adb_exe, L"-s " + sess->serial_id + L" logcat -d -s CCodec:I CCodec:D MediaPlayerNative:E MediaCodec:I MediaCodec:E ExoPlayerImpl:I AndroidRuntime:E", 8000u);
    INFO("ccodec_log=" << ccodec_log.output);
    REQUIRE(ccodec_log.output.find("Created component [c2.android.avc.decoder]") != std::string::npos);
    REQUIRE(ccodec_log.output.find("Created component [c2.android.aac.decoder]") != std::string::npos);

    const std::string media_avcs = sess->adb_shell(
        L"dmesg | grep 'avc: denied' | grep -E 'mediaswcodec|drm|qiv-gralloc-allocator|hal_graphics_allocator_default' || true",
        10000u).output;
    INFO("media_avcs=" << media_avcs);
    REQUIRE(trim_str(media_avcs).empty());
    REQUIRE(sess->presenter.presented_frame_count() > 0u);
    REQUIRE(sess->angle->cpu_readback_count() == 0u);

    sess->stop();
}

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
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

std::string log_tail(const std::string& s, size_t max_len = 1200u) {
    return (s.size() > max_len) ? s.substr(s.size() - max_len) : s;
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

struct CapturedFrame {
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::vector<uint8_t> rgba;
};

CapturedFrame read_texture_rgba(
    ID3D11Device* dev,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km) {
    CapturedFrame out{};
    if (dev == nullptr || ctx == nullptr || tex == nullptr) {
        return out;
    }
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.Width == 0u || d.Height == 0u) {
        return out;
    }
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) {
        return out;
    }
    if (km != nullptr && km->AcquireSync(0u, 1000u) != S_OK) {
        return out;
    }
    ctx->CopyResource(stg.Get(), tex);
    if (km != nullptr) {
        (void)km->ReleaseSync(0u);
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &m))) {
        return out;
    }
    out.width = d.Width;
    out.height = d.Height;
    out.rgba.resize(static_cast<size_t>(d.Width) * static_cast<size_t>(d.Height) * 4u);
    for (uint32_t y = 0u; y < d.Height; ++y) {
        std::memcpy(
            out.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(d.Width) * 4u,
            static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
            static_cast<size_t>(d.Width) * 4u);
    }
    ctx->Unmap(stg.Get(), 0u);
    return out;
}

size_t count_diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    const size_t n = std::min(a.size(), b.size());
    size_t diff = 0u;
    for (size_t i = 0u; i + 3u < n; i += 4u) {
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) +
                      std::abs(static_cast<int>(a[i + 1u]) - static_cast<int>(b[i + 1u])) +
                      std::abs(static_cast<int>(a[i + 2u]) - static_cast<int>(b[i + 2u]));
        if (d > 48) {
            ++diff;
        }
    }
    return diff;
}

size_t count_non_black(const std::vector<uint8_t>& px) {
    size_t c = 0u;
    for (size_t i = 0u; i + 3u < px.size(); i += 4u) {
        if (px[i] > 8u || px[i + 1u] > 8u || px[i + 2u] > 8u) {
            ++c;
        }
    }
    return c;
}

struct SplitColorStats {
    double left_cyan_ratio = 0.0;
    double right_magenta_ratio = 0.0;
    double left_avg_r = 0.0;
    double left_avg_g = 0.0;
    double left_avg_b = 0.0;
    double right_avg_r = 0.0;
    double right_avg_g = 0.0;
    double right_avg_b = 0.0;
};

SplitColorStats inspect_cyan_magenta_split(const CapturedFrame& f) {
    SplitColorStats st{};
    if (f.width < 16u || f.height < 16u ||
        f.rgba.size() < static_cast<size_t>(f.width) * static_cast<size_t>(f.height) * 4u) {
        return st;
    }
    const uint32_t y0 = (f.height * 20u) / 100u;
    const uint32_t y1 = (f.height * 80u) / 100u;
    const uint32_t lx0 = (f.width * 15u) / 100u;
    const uint32_t lx1 = (f.width * 40u) / 100u;
    const uint32_t rx0 = (f.width * 60u) / 100u;
    const uint32_t rx1 = (f.width * 85u) / 100u;

    size_t l_total = 0u;
    size_t l_cyan = 0u;
    uint64_t lr = 0ULL;
    uint64_t lg = 0ULL;
    uint64_t lb = 0ULL;

    size_t r_total = 0u;
    size_t r_magenta = 0u;
    uint64_t rr = 0ULL;
    uint64_t rg = 0ULL;
    uint64_t rb = 0ULL;

    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(f.width) * 4u;
        for (uint32_t x = lx0; x < lx1; ++x) {
            const size_t off = row + static_cast<size_t>(x) * 4u;
            const uint8_t r = f.rgba[off + 0u];
            const uint8_t g = f.rgba[off + 1u];
            const uint8_t b = f.rgba[off + 2u];
            lr += r;
            lg += g;
            lb += b;
            ++l_total;
            if (r < 64u && g > 190u && b > 190u) {
                ++l_cyan;
            }
        }
        for (uint32_t x = rx0; x < rx1; ++x) {
            const size_t off = row + static_cast<size_t>(x) * 4u;
            const uint8_t r = f.rgba[off + 0u];
            const uint8_t g = f.rgba[off + 1u];
            const uint8_t b = f.rgba[off + 2u];
            rr += r;
            rg += g;
            rb += b;
            ++r_total;
            if (r > 190u && g < 64u && b > 190u) {
                ++r_magenta;
            }
        }
    }

    if (l_total > 0u) {
        st.left_cyan_ratio = static_cast<double>(l_cyan) / static_cast<double>(l_total);
        st.left_avg_r = static_cast<double>(lr) / static_cast<double>(l_total);
        st.left_avg_g = static_cast<double>(lg) / static_cast<double>(l_total);
        st.left_avg_b = static_cast<double>(lb) / static_cast<double>(l_total);
    }
    if (r_total > 0u) {
        st.right_magenta_ratio = static_cast<double>(r_magenta) / static_cast<double>(r_total);
        st.right_avg_r = static_cast<double>(rr) / static_cast<double>(r_total);
        st.right_avg_g = static_cast<double>(rg) / static_cast<double>(r_total);
        st.right_avg_b = static_cast<double>(rb) / static_cast<double>(r_total);
    }
    return st;
}

bool connect_adb_and_root(
    const std::wstring& adb_exe,
    const std::wstring& serial_id,
    std::string& out_diag,
    bool* out_is_user_build = nullptr) {
    if (out_is_user_build != nullptr) {
        *out_is_user_build = false;
    }
    (void)run_proc(adb_exe, L"start-server", 10000u);
    bool adb_ok = false;
    for (int i = 0; i < 20; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        const auto c = run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = run_proc(adb_exe, L"-s " + serial_id + L" shell getprop ro.adb.secure", 5000u);
        out_diag = "connect=[" + trim_str(c.output) + "] probe_rc=" + std::to_string(p.exit_code) +
                   " probe=[" + trim_str(p.output) + "]";
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!adb_ok) {
        return false;
    }
    const auto bt = run_proc(adb_exe, L"-s " + serial_id + L" shell getprop ro.build.type", 5000u);
    if (bt.launched && bt.exit_code == 0u && trim_str(bt.output) == "user") {
        if (out_is_user_build != nullptr) {
            *out_is_user_build = true;
        }
        out_diag += " user_build_no_root";
        return false;
    }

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
    out_diag += " root_failed";
    return false;
}

bool wait_for_vk_sessions_zero(const qiv::gfx::VulkanBackend& vk, std::chrono::milliseconds timeout) {
    const auto dl = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < dl) {
        if (vk.vk_active_sessions_count() == 0u) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return vk.vk_active_sessions_count() == 0u;
}

struct VmTeardownGuard {
    qiv::vmm::Vm* vm = nullptr;
    qiv::gfx::VulkanBackend* vk = nullptr;
    qiv::devices::DeviceSet* devices = nullptr;
    std::wstring adb_exe;
    std::wstring serial_id;
    bool active = true;

    ~VmTeardownGuard() {
        if (!active) {
            return;
        }
        if (!adb_exe.empty() && !serial_id.empty()) {
            (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
        }
        if (vm != nullptr) {
            vm->request_stop();
            vm->join();
        }
        if (vk != nullptr) {
            vk->set_asg_device(nullptr);
        }
        if (devices != nullptr) {
            devices->stop();
        }
        if (vk != nullptr) {
            vk->shutdown();
        }
    }
};

} // namespace

TEST_CASE(
    "Phase 7A Gate: Full Vulkan 1.3 Paravirt (x86_64 + ARM64 Digitalis), ASTC Transcode, Hot-PC Gear-2 pcache & ANGLE Fallback",
    "[phase7a][hw]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const auto vk3d_x86_apk = stage_dir / "qiv_vk3d_x86_64.apk";
    const auto vk3d_arm64_apk = stage_dir / "qiv_vk3d_arm64.apk";
    const std::wstring adb_exe = locate_exe(L"adb.exe");

    wchar_t req_buf[16]{};
    const bool strict_gate = (GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE7A_HW", req_buf, 16) > 0u);

    constexpr uint16_t kVkAdbPort = 15701u;
    constexpr uint16_t kAngleAdbPort = 15702u;
    const std::wstring vk_serial = L"127.0.0.1:" + std::to_wstring(kVkAdbPort);
    const std::wstring angle_serial = L"127.0.0.1:" + std::to_wstring(kAngleAdbPort);

    if (qiv::app::read_stage_image_flavour(stage_dir) == "shipping") {
        SKIP("not run: needs root on user image");
    }

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kVkAdbPort);
    if (!plan_res.has_value() || !std::filesystem::exists(vk3d_x86_apk) ||
        !std::filesystem::exists(vk3d_arm64_apk) || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged Phase 7A AOSP 16 images/APKs or adb.exe not present; run build_aosp16.sh");
        }
        FAIL("Missing required Phase 7A staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Never mutate staged userdata.ext4.img or %LOCALAPPDATA%\QivPlayer\instances\*.
    TempDir tmp("qiv_phase7a_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    const auto temp_vk_cache = tmp.path / "vk_pipeline_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7A Hardware Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    // -------------------------------------------------------------------------
    // Part A: Explicit Opt-In Vulkan Dual-Path Boot (--gfx-backend vulkan; Decision D2)
    // -------------------------------------------------------------------------
    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, temp_vk_cache);
    INFO("vk_create_err=" << (vk_res.has_value() ? std::string("OK") : vk_res.error()));
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    REQUIRE(qiv::gfx::resolve_gfx_backend(qiv::gfx::GfxBackendChoice::Auto, true) ==
            qiv::gfx::GfxBackendChoice::Vulkan);
    REQUIRE(qiv::gfx::resolve_gfx_backend(qiv::gfx::GfxBackendChoice::Vulkan, true) ==
            qiv::gfx::GfxBackendChoice::Vulkan);
    REQUIRE(qiv::gfx::resolve_gfx_backend(qiv::gfx::GfxBackendChoice::Vulkan, false) ==
            qiv::gfx::GfxBackendChoice::Angle);
    const bool host_native_astc =
        (vk->host_caps().ext_bits & qiv::gfx::kVkExtNativeASTC_LDR) != 0ULL;

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
    vcfg.cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, true, vk->api_version());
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
    dcfg.adb_port = kVkAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.asg_session_factory = vk->create_session_factory(angle.get());

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    vk->set_asg_device(devices->asg_device());

    devices->start();
    vm->start();

    VmTeardownGuard teardown_guard{vm.get(), vk.get(), devices.get(), adb_exe, vk_serial, true};

    // 1. Wait for sys.boot_completed=1 + loopback ADB root.
    (void)run_proc(adb_exe, L"start-server", 10000u);
    const auto boot_start = std::chrono::steady_clock::now();
    bool boot_completed = false;
    int boot_ticks = 0;
    while (std::chrono::steady_clock::now() < boot_start + std::chrono::seconds(120)) {
        const char cmd[] = "echo QIV_P7A_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard lock(serial_mu);
            if (serial_log.find("QIV_P7A_BC=1") != std::string::npos) {
                boot_completed = true;
                break;
            }
        }
        ++boot_ticks;
        if (boot_ticks >= 8 && (boot_ticks % 4) == 0) {
            (void)run_proc(adb_exe, L"disconnect " + vk_serial, 3000u);
            (void)run_proc(adb_exe, L"connect " + vk_serial, 3000u);
            const auto bc = run_proc(
                adb_exe, L"-s " + vk_serial + L" shell getprop sys.boot_completed", 3000u);
            if (bc.launched && bc.exit_code == 0u && trim_str(bc.output) == "1") {
                boot_completed = true;
                break;
            }
        }
    }
    REQUIRE(boot_completed);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);

    std::string adb_diag;
    bool is_user_build = false;
    const bool adb_ready = connect_adb_and_root(adb_exe, vk_serial, adb_diag, &is_user_build);
    if (is_user_build) {
        SKIP("not run: needs root on user image");
    }
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ready);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + vk_serial + L" shell " + cmd, timeout_ms);
    };

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(adb_shell(L"cat /proc/cmdline", 5000u).output.find("androidboot.selinux=enforcing") !=
            std::string::npos);
    REQUIRE(trim_str(adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");
    REQUIRE(trim_str(adb_shell(L"getprop ro.hardware.vulkan", 5000u).output) == "qiv");
    REQUIRE(trim_str(adb_shell(L"getprop ro.boot.product.vendor.sku", 5000u).output) ==
            std::string(qiv::gfx::gfx_sku_for(true, vk->api_version())));
    REQUIRE(trim_str(adb_shell(L"getprop ro.dalvik.vm.native.bridge", 5000u).output) ==
            "libberberis_arm64.so");
    REQUIRE(adb_shell(L"getprop ro.product.cpu.abilist", 5000u).output.find("arm64-v8a") !=
            std::string::npos);
    {
        const std::string vk_features = adb_shell(L"pm list features", 10000u).output;
        INFO("vk_boot_features_len=" << vk_features.size());
        REQUIRE(vk_features.find("feature:android.hardware.vulkan.version=") != std::string::npos);
        // PackageManagerShellCommand omits "=0" for version="0" features (level-0.xml / compute-0.xml).
        REQUIRE(vk_features.find("feature:android.hardware.vulkan.level") != std::string::npos);
        REQUIRE(vk_features.find("feature:android.hardware.vulkan.compute") != std::string::npos);
        REQUIRE(vk_features.find("feature:android.software.vulkan.deqp.level") == std::string::npos);
        REQUIRE(vk_features.find("feature:android.software.opengles.deqp.level") == std::string::npos);
    }

    (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    CapturedFrame launcher_frame{};
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                launcher_frame = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                if (count_non_black(launcher_frame.rgba) > 1000u) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        REQUIRE(count_non_black(launcher_frame.rgba) > 1000u);
    }

    // -------------------------------------------------------------------------
    // 2. Native x86_64 Pure-Vulkan 1.3 3D + Compute + ASTC Transcode + SIGKILL Cleanup
    // -------------------------------------------------------------------------
    (void)run_proc(adb_exe, L"-s " + vk_serial + L" uninstall com.qivplayer.vk3dtest", 10000u);
    const auto inst_x86 = run_proc(
        adb_exe, L"-s " + vk_serial + L" install -r \"" + vk3d_x86_apk.wstring() + L"\"", 25000u);
    INFO("install_vk3d_x86=" << inst_x86.output);
    REQUIRE(inst_x86.exit_code == 0u);
    REQUIRE(inst_x86.output.find("Success") != std::string::npos);

    (void)run_proc(adb_exe, L"-s " + vk_serial + L" logcat -c", 5000u);
    const auto start_x86 = adb_shell(
        L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 20000u);
    INFO("start_vk3d_x86=" << start_x86.output);
    REQUIRE(start_x86.exit_code == 0u);

    std::string x86_log;
    bool x86_ready = false;
    for (int i = 0; i < 40; ++i) {
        x86_log = run_proc(
            adb_exe, L"-s " + vk_serial + L" logcat -d -s QivVk3DTest:V vulkan:V", 8000u).output;
        if (x86_log.find("QIV_VK3D_READY arch=x86_64") != std::string::npos) {
            x86_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("vk3d_x86_log=" << log_tail(x86_log, 2000u));
    REQUIRE(x86_ready);
    REQUIRE(x86_log.find("QIV_VK3D_CAPS") != std::string::npos);
    REQUIRE(x86_log.find("QIV_VK3D_COMPUTE_OK") != std::string::npos);
    REQUIRE(x86_log.find("QIV_VK3D_HOTLOOP_OK") != std::string::npos);

    CapturedFrame x86_frame{};
    SplitColorStats x86_colors{};
    size_t x86_diff = 0u;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                x86_frame = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                x86_diff = count_diff(launcher_frame.rgba, x86_frame.rgba);
                x86_colors = inspect_cyan_magenta_split(x86_frame);
                if (x86_diff > 50000u &&
                    x86_colors.left_cyan_ratio > 0.70 &&
                    x86_colors.right_magenta_ratio > 0.70) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    }
    INFO("x86_frame=" << x86_frame.width << "x" << x86_frame.height
         << " diff=" << x86_diff
         << " left_cyan=" << x86_colors.left_cyan_ratio
         << " (" << x86_colors.left_avg_r << "," << x86_colors.left_avg_g << "," << x86_colors.left_avg_b << ")"
         << " right_magenta=" << x86_colors.right_magenta_ratio
         << " (" << x86_colors.right_avg_r << "," << x86_colors.right_avg_g << "," << x86_colors.right_avg_b << ")");
    REQUIRE(count_non_black(x86_frame.rgba) > 50000u);
    REQUIRE(x86_diff > 50000u);
    REQUIRE(x86_colors.left_cyan_ratio > 0.70);
    REQUIRE(x86_colors.right_magenta_ratio > 0.70);

    const uint64_t x86_submissions = vk->vk_submissions_count();
    const uint64_t x86_transcoded = vk->transcoded_texture_count();
    INFO("x86_submissions=" << x86_submissions
         << " x86_transcoded=" << x86_transcoded
         << " host_native_astc=" << (host_native_astc ? 1 : 0));
    REQUIRE(x86_submissions > 0ULL);
    if (!host_native_astc) {
        REQUIRE(x86_transcoded > 0ULL);
    }
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);

    // Review Focus #3: Force-stop (SIGKILL path) must tear down ASG Vulkan session cleanly.
    (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
    REQUIRE(wait_for_vk_sessions_zero(*vk, std::chrono::seconds(8)));

    // -------------------------------------------------------------------------
    // 3. ARM64-v8a Digitalis Cold Launch: Pure-Vulkan 1.3 + Logd Silence + pcache v2 Populated
    // -------------------------------------------------------------------------
    (void)run_proc(adb_exe, L"-s " + vk_serial + L" uninstall com.qivplayer.vk3dtest", 10000u);
    const auto inst_arm = run_proc(
        adb_exe, L"-s " + vk_serial + L" install -r \"" + vk3d_arm64_apk.wstring() + L"\"", 25000u);
    INFO("install_vk3d_arm64=" << inst_arm.output);
    REQUIRE(inst_arm.exit_code == 0u);
    REQUIRE(inst_arm.output.find("Success") != std::string::npos);
    (void)adb_shell(L"run-as com.qivplayer.vk3dtest sh -c 'rm -rf berberis_pcache'", 5000u);

    (void)run_proc(adb_exe, L"-s " + vk_serial + L" logcat -c", 5000u);
    const auto start_arm_cold = adb_shell(
        L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 25000u);
    INFO("start_vk3d_arm64_cold=" << start_arm_cold.output);
    REQUIRE(start_arm_cold.exit_code == 0u);

    std::string arm_cold_log;
    bool arm_cold_ready = false;
    for (int i = 0; i < 60; ++i) {
        arm_cold_log = run_proc(
            adb_exe, L"-s " + vk_serial + L" logcat -d -s QivVk3DTest:V berberis:V vulkan:V", 8000u).output;
        if (arm_cold_log.find("QIV_VK3D_READY arch=arm64-v8a") != std::string::npos) {
            arm_cold_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("arm_cold_log=" << log_tail(arm_cold_log, 2500u));
    REQUIRE(arm_cold_ready);
    REQUIRE(arm_cold_log.find("QIV_VK3D_CAPS") != std::string::npos);
    REQUIRE(arm_cold_log.find("QIV_VK3D_COMPUTE_OK") != std::string::npos);
    REQUIRE(arm_cold_log.find("QIV_VK3D_HOTLOOP_OK") != std::string::npos);
    REQUIRE(arm_cold_log.find("QIV_PCACHE_POPULATED") != std::string::npos);
    // Digitalis hot-path logd must stay silent under default configuration.
    REQUIRE(arm_cold_log.find("berberis: dispatch#") == std::string::npos);
    REQUIRE(arm_cold_log.find("berberis: trans#") == std::string::npos);
    REQUIRE(arm_cold_log.find("berberis: interp #") == std::string::npos);

    CapturedFrame arm_frame{};
    SplitColorStats arm_colors{};
    size_t arm_diff = 0u;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                arm_frame = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                arm_diff = count_diff(launcher_frame.rgba, arm_frame.rgba);
                arm_colors = inspect_cyan_magenta_split(arm_frame);
                if (arm_diff > 50000u &&
                    arm_colors.left_cyan_ratio > 0.70 &&
                    arm_colors.right_magenta_ratio > 0.70) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
    }
    INFO("arm_frame=" << arm_frame.width << "x" << arm_frame.height
         << " diff=" << arm_diff
         << " left_cyan=" << arm_colors.left_cyan_ratio
         << " right_magenta=" << arm_colors.right_magenta_ratio);
    REQUIRE(arm_diff > 50000u);
    REQUIRE(arm_colors.left_cyan_ratio > 0.70);
    REQUIRE(arm_colors.right_magenta_ratio > 0.70);

    // Verify zygote64 (PPid=1) stays free of berberis background threads.
    const auto zyg_out = adb_shell(
        L"sh -c 'for p in $(pidof zygote64); do grep -q ^PPid:[[:space:]]*1$ /proc/$p/status 2>/dev/null && break; done; grep ^Threads: /proc/$p/status; cat /proc/$p/task/*/comm'",
        8000u);
    INFO("zygote64_threads=" << zyg_out.output);
    REQUIRE(zyg_out.output.find("Threads:") != std::string::npos);
    REQUIRE(zyg_out.output.find("berberis") == std::string::npos);

    // -------------------------------------------------------------------------
    // 4. Warm Relaunch (QIV_PCACHE_HIT + QIV_PCACHE_WARM_PROMOTED) & Corrupt Recovery
    // -------------------------------------------------------------------------
    (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
    REQUIRE(wait_for_vk_sessions_zero(*vk, std::chrono::seconds(8)));

    (void)run_proc(adb_exe, L"-s " + vk_serial + L" logcat -c", 5000u);
    const auto start_arm_warm = adb_shell(
        L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 25000u);
    REQUIRE(start_arm_warm.exit_code == 0u);

    std::string arm_warm_log;
    bool arm_warm_ready = false;
    for (int i = 0; i < 60; ++i) {
        arm_warm_log = run_proc(
            adb_exe, L"-s " + vk_serial + L" logcat -d -s QivVk3DTest:V berberis:V", 8000u).output;
        if (arm_warm_log.find("QIV_VK3D_READY arch=arm64-v8a") != std::string::npos &&
            arm_warm_log.find("QIV_PCACHE_WARM_PROMOTED") != std::string::npos) {
            arm_warm_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("arm_warm_log=" << log_tail(arm_warm_log, 2500u));
    REQUIRE(arm_warm_ready);
    REQUIRE(arm_warm_log.find("QIV_PCACHE_HIT") != std::string::npos);
    REQUIRE(arm_warm_log.find("QIV_PCACHE_WARM_PROMOTED") != std::string::npos);
    REQUIRE(arm_warm_log.find("berberis: dispatch#") == std::string::npos);
    REQUIRE(arm_warm_log.find("berberis: trans#") == std::string::npos);

    // S3.4: Corrupt app-private .pcache in-place via run-as (works on user & userdebug) -> recover cleanly.
    (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
    REQUIRE(wait_for_vk_sessions_zero(*vk, std::chrono::seconds(8)));

    const auto corrupt_out = adb_shell(
        L"run-as com.qivplayer.vk3dtest sh -c 'n=0; for f in berberis_pcache/*.pcache; do [ -f \"$f\" ] && printf CORRUPT_GARBAGE > \"$f\" && n=$((n+1)); done; echo CORRUPTED=$n'",
        8000u);
    INFO("corrupt_pcache=" << corrupt_out.output);
    REQUIRE(corrupt_out.output.find("CORRUPTED=") != std::string::npos);
    REQUIRE(corrupt_out.output.find("CORRUPTED=0") == std::string::npos);

    (void)run_proc(adb_exe, L"-s " + vk_serial + L" logcat -c", 5000u);
    const auto start_arm_corrupt = adb_shell(
        L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 25000u);
    REQUIRE(start_arm_corrupt.exit_code == 0u);

    std::string arm_corrupt_log;
    bool arm_corrupt_ready = false;
    for (int i = 0; i < 60; ++i) {
        arm_corrupt_log = run_proc(
            adb_exe, L"-s " + vk_serial + L" logcat -d -s QivVk3DTest:V berberis:V", 8000u).output;
        if (arm_corrupt_log.find("QIV_VK3D_READY arch=arm64-v8a") != std::string::npos) {
            arm_corrupt_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    INFO("arm_corrupt_log=" << log_tail(arm_corrupt_log, 2500u));
    REQUIRE(arm_corrupt_ready);
    REQUIRE(arm_corrupt_log.find("QIV_PCACHE_CORRUPT_RECOVERED") != std::string::npos);
    REQUIRE(arm_corrupt_log.find("QIV_PCACHE_FOREIGN_OWNER") == std::string::npos);

    (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
    REQUIRE(wait_for_vk_sessions_zero(*vk, std::chrono::seconds(8)));

    // -------------------------------------------------------------------------
    // 5. SELinux Enforcing, 0 QivPlayer AVCs, Idle CPU < 1.0%, 0 HLT, Clean Stop & 0 Leaked Handles
    // -------------------------------------------------------------------------
    (void)adb_shell(L"input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(2));

    const std::string avcs = trim_str(adb_shell(
        L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
        10000u).output);
    INFO("qiv_avcs=" << avcs);
    REQUIRE(avcs.empty());

    const double idle_cpu = measure_settled_idle_cpu_pct();
    const uint64_t total_hlt = vm->aggregate_exit_stats().halt_exits;
    const uint64_t final_submissions = vk->vk_submissions_count();
    const uint64_t final_transcoded = vk->transcoded_texture_count();
    const uint64_t vk_readbacks = vk->cpu_readback_count();
    const uint64_t angle_readbacks = angle->cpu_readback_count();

    INFO("idle_cpu_pct=" << idle_cpu << " hlt=" << total_hlt
         << " submissions=" << final_submissions << " transcoded=" << final_transcoded);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(total_hlt == 0u);
    REQUIRE(vk_readbacks == 0ULL);
    REQUIRE(angle_readbacks == 0ULL);

    (void)run_proc(adb_exe, L"disconnect " + vk_serial, 4000u);
    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    vk->set_asg_device(nullptr);
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("vk_boot_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    vk->shutdown();
    const uint32_t leaked_handles = vk->live_vk_handle_count();
    REQUIRE(leaked_handles == 0u);

    std::printf(
        "[Phase 7A Vulkan Gate] gpu=%s submissions=%llu transcoded=%llu x86_diff=%zu arm_diff=%zu "
        "idle_cpu=%.3f%% hlt=%llu readbacks=%llu/%llu stop_ms=%.1f leaked_vk=%u avcs=0\n",
        vk->device_name().c_str(),
        static_cast<unsigned long long>(final_submissions),
        static_cast<unsigned long long>(final_transcoded),
        x86_diff,
        arm_diff,
        idle_cpu,
        static_cast<unsigned long long>(total_hlt),
        static_cast<unsigned long long>(vk_readbacks),
        static_cast<unsigned long long>(angle_readbacks),
        stop_ms,
        leaked_handles);

    // Release primary VM, devices, and graphics backends completely before ANGLE-only check.
    devices.reset();
    vm.reset();
    vk.reset();
    angle.reset();

    // -------------------------------------------------------------------------
    // Part B (Review Focus #2): Secondary ANGLE-only Boot (--gfx-backend angle, no VulkanBackend)
    // Assert clean 0-physical-device graceful degradation without host crash or emugen misrouting.
    // -------------------------------------------------------------------------
    {
        qiv::gfx::FramePresenter angle_presenter;
        auto angle2_res = qiv::gfx::AngleBackend::create(
            sc_res->device(), &angle_presenter, {}, temp_angle_cache);
        REQUIRE(angle2_res.has_value());
        auto angle2 = std::move(*angle2_res);

        std::mutex serial2_mu;
        std::string serial2_log;
        qiv::vmm::VmConfig vcfg2 = vcfg;
        qiv::app::append_gfx_sku_cmdline(vcfg2.cmdline, false, 0u);
        vcfg2.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial2_mu);
            if (serial2_log.size() < 512u * 1024u) {
                serial2_log.push_back(static_cast<char>(ch));
            }
        };
        auto vm2_res = qiv::vmm::Vm::create_and_load(vcfg2);
        REQUIRE(vm2_res.has_value());
        auto vm2 = std::move(*vm2_res);

        qiv::devices::DeviceSetConfig dcfg2 = dcfg;
        dcfg2.adb_port = kAngleAdbPort;
        dcfg2.asg_session_factory = angle2->create_session_factory();
        auto ds2_res = qiv::devices::DeviceSet::create(*vm2, dcfg2);
        REQUIRE(ds2_res.has_value());
        auto devices2 = std::move(*ds2_res);

        devices2->start();
        vm2->start();
        VmTeardownGuard teardown2{vm2.get(), nullptr, devices2.get(), adb_exe, angle_serial, true};

        const auto boot2_start = std::chrono::steady_clock::now();
        bool boot2_ok = false;
        while (std::chrono::steady_clock::now() < boot2_start + std::chrono::seconds(90)) {
            const char cmd[] = "echo QIV_P7A_ANGLE_BC=$(getprop sys.boot_completed)\n";
            vm2->send_serial_input(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::lock_guard lock(serial2_mu);
            if (serial2_log.find("QIV_P7A_ANGLE_BC=1") != std::string::npos) {
                boot2_ok = true;
                break;
            }
        }
        REQUIRE(boot2_ok);

        std::string adb2_diag;
        const bool adb2_ok = connect_adb_and_root(adb_exe, angle_serial, adb2_diag);
        INFO("adb2_diag=" << adb2_diag);
        REQUIRE(adb2_ok);

        auto adb2_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, L"-s " + angle_serial + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb2_shell(L"getprop ro.boot.product.vendor.sku", 5000u).output) == "angle");
        {
            const std::string angle_features = adb2_shell(L"pm list features", 10000u).output;
            INFO("angle_boot_features_len=" << angle_features.size());
            REQUIRE(angle_features.find("feature:android.hardware.vulkan.version") == std::string::npos);
            REQUIRE(angle_features.find("feature:android.hardware.vulkan.level") == std::string::npos);
            REQUIRE(angle_features.find("feature:android.hardware.vulkan.compute") == std::string::npos);
            REQUIRE(angle_features.find("feature:android.software.vulkan.deqp.level") == std::string::npos);
            REQUIRE(angle_features.find("feature:android.software.opengles.deqp.level") == std::string::npos);
        }

        (void)adb2_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        bool angle_frame_ok = false;
        const auto fdl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < fdl) {
            auto f = angle_presenter.latest();
            if (f.texture != nullptr) {
                const auto cap = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                if (count_non_black(cap.rgba) > 1000u) {
                    angle_frame_ok = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        REQUIRE(angle_frame_ok);

        // Install x86_64 Vulkan 3D test APK and verify clean 0-GPU graceful degradation.
        (void)run_proc(adb_exe, L"-s " + angle_serial + L" uninstall com.qivplayer.vk3dtest", 10000u);
        const auto inst2 = run_proc(
            adb_exe, L"-s " + angle_serial + L" install -r \"" + vk3d_x86_apk.wstring() + L"\"", 25000u);
        INFO("angle_install_vk3d=" << inst2.output);
        REQUIRE(inst2.exit_code == 0u);

        (void)run_proc(adb_exe, L"-s " + angle_serial + L" logcat -c", 5000u);
        const auto start2 = adb2_shell(
            L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 20000u);
        REQUIRE(start2.exit_code == 0u);

        std::string angle_vk_log;
        bool zero_gpu_seen = false;
        for (int i = 0; i < 30; ++i) {
            angle_vk_log = run_proc(
                adb_exe, L"-s " + angle_serial + L" logcat -d -s QivVk3DTest:V vulkan:V AndroidRuntime:E",
                8000u).output;
            if (angle_vk_log.find("vkEnumeratePhysicalDevices failed: 0 count=0") != std::string::npos ||
                angle_vk_log.find("count=0") != std::string::npos) {
                zero_gpu_seen = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        INFO("angle_only_vk_probe_log=" << log_tail(angle_vk_log, 2000u));
        REQUIRE(zero_gpu_seen);
        REQUIRE(angle_vk_log.find("QIV_VK3D_READY") == std::string::npos);
        REQUIRE(angle_vk_log.find("FATAL EXCEPTION") == std::string::npos);

        // Return to Launcher and confirm ANGLE/emugen host pipeline stayed 100% healthy.
        (void)adb2_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
        (void)adb2_shell(L"input keyevent 3", 5000u);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        {
            auto f = angle_presenter.latest();
            REQUIRE(f.texture != nullptr);
            const auto cap = read_texture_rgba(
                sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
            REQUIRE(count_non_black(cap.rgba) > 1000u);
        }

        REQUIRE(vm2->aggregate_exit_stats().halt_exits == 0u);
        REQUIRE(angle2->cpu_readback_count() == 0ULL);

        (void)run_proc(adb_exe, L"disconnect " + angle_serial, 4000u);
        const auto stop2_t0 = std::chrono::steady_clock::now();
        teardown2.active = false;
        vm2->request_stop();
        vm2->join();
        devices2->stop();
        const double stop2_ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - stop2_t0)
                                    .count();
        INFO("angle_fallback_stop_ms=" << stop2_ms);
        REQUIRE(stop2_ms < 1000.0);
        REQUIRE(devices2->asg_device()->active_context_count() == 0u);

        std::printf(
            "[Phase 7A ANGLE Fallback Gate] zero_gpu_degrade=1 hlt=0 readbacks=0 stop_ms=%.1f\n",
            stop2_ms);
    }
}

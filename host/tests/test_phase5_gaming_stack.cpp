// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "input/input_mapper.hpp"
#include "input/keymap_profile.hpp"
#include "input/raw_input_bridge.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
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
    auto drain_pipe = [&]() {
        DWORD avail = 0u;
        while (PeekNamedPipe(rpipe.h, nullptr, 0u, nullptr, &avail, nullptr) && avail > 0u) {
            char buf[4096]{};
            DWORD got = 0u;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf)));
            if (!ReadFile(rpipe.h, buf, want, &got, nullptr) || got == 0u) {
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

std::vector<uint8_t> read_texture_rgba(
    ID3D11Device* dev,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* tex,
    IDXGIKeyedMutex* km) {
    if (dev == nullptr || ctx == nullptr || tex == nullptr) {
        return {};
    }
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &stg))) {
        return {};
    }
    if (km != nullptr && km->AcquireSync(0u, 1000u) != S_OK) {
        return {};
    }
    ctx->CopyResource(stg.Get(), tex);
    if (km != nullptr) {
        (void)km->ReleaseSync(0u);
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &m))) {
        return {};
    }
    std::vector<uint8_t> px(static_cast<size_t>(d.Width) * d.Height * 4u);
    for (uint32_t y = 0u; y < d.Height; ++y) {
        std::memcpy(
            px.data() + static_cast<size_t>(y) * d.Width * 4u,
            static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
            static_cast<size_t>(d.Width) * 4u);
    }
    ctx->Unmap(stg.Get(), 0u);
    return px;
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

} // namespace

TEST_CASE("Phase 5 Gate: Full Gaming Stack (Digitalis ARM64 + pcache, Vulkan 1.3 + ASTC->BC7, WASD/360 Touch, Audio, NAT SSRF, Balloon)", "[phase5][hw]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const auto arm64_apk = stage_dir / "qiv_arm64_game_apk.apk";
    const auto vk_apk = stage_dir / "qiv_vk_test_apk.apk";

    wchar_t req_buf[16]{};
    const bool strict_gate = (GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE5_GAMING", req_buf, 16) > 0u);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, 5555u);
    if (!plan_res.has_value() || !std::filesystem::exists(arm64_apk) || !std::filesystem::exists(vk_apk)) {
        if (!strict_gate) {
            SKIP("Staged Phase 5 AOSP 16 + Digitalis images/APKs not present; run sync_digitalis.sh + build_aosp16.sh");
        }
        FAIL("Missing required Phase 5 staged artifacts under " + stage_dir.string());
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
                             ("qiv_phase5_userdata_" + std::to_string(tick) + ".ext4.img");
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata.path,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 5 Gaming Stack Gate";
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
    vcfg.cmdline = plan.cmdline + " androidboot.qiv_net_mode=eth";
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
        {temp_userdata.path, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.enable_net = true;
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
            if (!active) {
                return;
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
        }
    } teardown_guard{vm.get(), vk.get(), devices.get(), true};

    // 1. Wait for boot_completed=1 + non-black zero-copy frame.
    const auto boot_start = std::chrono::steady_clock::now();
    bool boot_completed = false;
    while (std::chrono::steady_clock::now() < boot_start + std::chrono::seconds(45)) {
        const char cmd[] = "echo QIV_P5_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_P5_BC=1") != std::string::npos) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vk->cpu_readback_count() == 0ULL);

    // 2. Loopback ADB connect (127.0.0.1:5555, ro.adb.secure=1) + verify Digitalis ARM64 + Vulkan 1.3 props.
    // On a fresh userdata.ext4.img with ro.adb.secure=1, provision host adbkey.pub into /data/misc/adb/adb_keys
    // in small chunks so the 16-byte 16550 UART RX FIFO never overflows, then restart adbd to reload keys.
    {
        wchar_t up_buf[512]{};
        const DWORD ulen = GetEnvironmentVariableW(L"USERPROFILE", up_buf, 512);
        if (ulen > 0u && ulen < 512u) {
            const auto pub_path = std::filesystem::path(up_buf) / ".android" / "adbkey.pub";
            if (std::ifstream in(pub_path); in) {
                std::string pub_line;
                std::getline(in, pub_line);
                pub_line = trim_str(pub_line);
                // Keep only the base64 key token (strip optional user@host comment) to avoid shell metacharacters.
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

    const std::wstring adb_exe = locate_exe(L"adb.exe");
    REQUIRE_FALSE(adb_exe.empty());
    bool adb_ok = false;
    std::string last_adb_diag;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect 127.0.0.1:5555", 5000u);
        const auto c = run_proc(adb_exe, L"connect 127.0.0.1:5555", 5000u);
        const auto p = run_proc(adb_exe, L"-s 127.0.0.1:5555 shell getprop ro.adb.secure", 5000u);
        last_adb_diag = "connect=[" + trim_str(c.output) + "] probe_rc=" + std::to_string(p.exit_code) +
                        " probe=[" + trim_str(p.output) + "]";
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!adb_ok) {
        std::lock_guard lock(serial_mu);
        const size_t tail = serial_log.size() > 800u ? serial_log.size() - 800u : 0u;
        last_adb_diag += " serial_tail=[" + serial_log.substr(tail) + "]";
    }
    INFO("adb_diag=" << last_adb_diag);
    REQUIRE(adb_ok);

    const auto abilist = run_proc(adb_exe, L"-s 127.0.0.1:5555 shell getprop ro.product.cpu.abilist", 5000u);
    INFO("ro.product.cpu.abilist=" << abilist.output);
    REQUIRE(abilist.output.find("arm64-v8a") != std::string::npos);

    const auto nb_prop = run_proc(adb_exe, L"-s 127.0.0.1:5555 shell getprop ro.dalvik.vm.native.bridge", 5000u);
    INFO("ro.dalvik.vm.native.bridge=" << nb_prop.output);
    REQUIRE(trim_str(nb_prop.output) == "libberberis_arm64.so");

    const auto vk_prop = run_proc(adb_exe, L"-s 127.0.0.1:5555 shell getprop ro.hardware.vulkan", 5000u);
    INFO("ro.hardware.vulkan=" << vk_prop.output);
    REQUIRE(trim_str(vk_prop.output) == "qiv");

    // Verify Zygote stayed free of background berberis translation threads (single-threaded LoadNativeBridge).
    // Filter by PPid=1 so a transient mid-fork child still named zygote64 never breaks /proc/$p lookup.
    const auto zyg_out = run_proc(
        adb_exe,
        L"-s 127.0.0.1:5555 shell su 0 sh -c 'for p in $(pidof zygote64); do grep -q ^PPid:[[:space:]]*1$ /proc/$p/status 2>/dev/null && break; done; grep ^Threads: /proc/$p/status; cat /proc/$p/task/*/comm'",
        5000u);
    INFO("zygote64_threads=" << zyg_out.output);
    REQUIRE(zyg_out.output.find("Threads:") != std::string::npos);
    REQUIRE(zyg_out.output.find("berberis") == std::string::npos);

    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell wm dismiss-keyguard", 5000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Capture Launcher pixels.
    std::vector<uint8_t> launcher_px;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                launcher_px = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                if (count_non_black(launcher_px) > 1000u) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        REQUIRE(count_non_black(launcher_px) > 1000u);
    }

    // 3. Verify Vulkan 1.3 ICD (vulkan.qiv.so) via QivVkTestApk.
    const auto inst_vk = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 install -r \"" + vk_apk.wstring() + L"\"", 25000u);
    INFO("install_vk=" << inst_vk.output);
    REQUIRE(inst_vk.exit_code == 0u);
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -c", 5000u);
    const auto start_vk = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 shell am start -W -n com.qivplayer.vktestapk/android.app.NativeActivity", 15000u);
    REQUIRE(start_vk.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto vk_log = run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -d -s QivVkTestApk:V vulkan:V", 5000u);
    INFO("vk_log=" << vk_log.output);
    REQUIRE(vk_log.output.find("QIV_VK_TEST_ICD_OK") != std::string::npos);
    REQUIRE(vk_log.output.find("QIV_VK_TEST_READY vk_icd=1") != std::string::npos);
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.vktestapk", 5000u);

    // 4. Install & cold-launch strictly arm64-v8a-only QivArm64GameApk + verify NEON, ASTC->BC7, Audio, and Touch/WASD/360.
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell su 0 rm -f /data/misc/berberis/*.pcache", 5000u);
    const auto inst_arm = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 install -r \"" + arm64_apk.wstring() + L"\"", 25000u);
    INFO("install_arm64=" << inst_arm.output);
    REQUIRE(inst_arm.exit_code == 0u);
    REQUIRE(inst_arm.output.find("Success") != std::string::npos);

    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -c", 5000u);
    const auto start_arm = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 shell am start -W -n com.qivplayer.arm64game/android.app.NativeActivity", 20000u);
    INFO("start_arm64=" << start_arm.output);
    REQUIRE(start_arm.exit_code == 0u);

    bool arm_ready = false;
    std::string arm_log_out;
    for (int i = 0; i < 20; ++i) {
        const auto lg = run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -d -s QivArm64Game:V berberis:V", 5000u);
        arm_log_out = lg.output;
        if (arm_log_out.find("QIV_ARM64_GAME_READY arch=arm64-v8a neon_tbl_sum=120") != std::string::npos) {
            arm_ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    const auto log_tail = [](const std::string& s, size_t max_len = 600u) -> std::string {
        return (s.size() > max_len) ? s.substr(s.size() - max_len) : s;
    };
    INFO("arm64_cold_log_tail=" << log_tail(arm_log_out));
    REQUIRE(arm_ready);
    REQUIRE(arm_log_out.find("QIV_ARM64_AUDIO_BYTES=9600") != std::string::npos);
    REQUIRE(angle->transcoded_texture_count() > 0ULL);
    REQUIRE(angle->transcoded_vram_saved_bytes() > 0ULL);

    // Capture ARM64 frame before input and assert distinct from Launcher.
    std::vector<uint8_t> pre_input_px;
    {
        auto f = presenter.latest();
        REQUIRE(f.texture != nullptr);
        pre_input_px = read_texture_rgba(
            sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
        REQUIRE(count_diff(launcher_px, pre_input_px) > 50000u);
    }

    // Allow WindowManager/InputDispatcher focus to settle on QivArm64GameApk, then inject live
    // WASD (Slot 0) + 360-degree camera drag (Slot 1 crossing edge margin) + Slot 2 tap.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    REQUIRE(devices->touch_device() != nullptr);
    qiv::input::QivTouchInputSink touch_sink(devices->touch_device());
    qiv::input::InputMapper mapper(touch_sink, qiv::input::default_fps_profile());
    mapper.set_viewport(1280u, 720u, 1280u, 720u);
    std::string input_log_out;
    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint64_t base_us = 1000ULL + static_cast<uint64_t>(attempt) * 100000ULL;
        mapper.set_mode(qiv::input::InputMode::AimLocked, base_us);
        mapper.on_key('W', 0x11u, false, true, base_us + 1000ULL);
        for (int step = 0; step < 12; ++step) {
            mapper.on_raw_mouse_delta(120, -25, base_us + 2000ULL + static_cast<uint64_t>(step) * 2000ULL);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        mapper.on_key(' ', 0x39u, false, true, base_us + 30000ULL);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        mapper.release_all(base_us + 40000ULL);
        REQUIRE(mapper.active_touch_count() == 0u);

        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto input_log = run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -d -s QivArm64Game:V", 5000u);
        input_log_out = input_log.output;
        if (input_log_out.find("QIV_ARM64_INPUT") != std::string::npos) {
            break;
        }
    }
    INFO("arm64_input_log=" << input_log_out);
    REQUIRE(input_log_out.find("QIV_ARM64_INPUT") != std::string::npos);

    // Frame pixels must visually change after touch input (emerald -> gold).
    {
        auto f = presenter.latest();
        REQUIRE(f.texture != nullptr);
        const auto post_input_px = read_texture_rgba(
            sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
        REQUIRE(count_diff(pre_input_px, post_input_px) > 20000u);
    }

    // 5. Verify Android EthernetService provisioned eth0 (10.0.2.15/24 via DHCP), ConnectivityService
    //    tracks ETHERNET CONNECTED, and host loopback/link-local SSRF filter drops blocked packets.
    bool eth_dhcp_ok = false;
    std::string eth_ip_out;
    for (int i = 0; i < 15; ++i) {
        const auto ip_out = run_proc(adb_exe, L"-s 127.0.0.1:5555 shell ip addr show eth0", 5000u);
        eth_ip_out = ip_out.output;
        if (eth_ip_out.find("10.0.2.15/24") != std::string::npos) {
            eth_dhcp_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    INFO("eth0_ip=" << eth_ip_out);
    REQUIRE(eth_dhcp_ok);
    const auto conn_out = run_proc(adb_exe, L"-s 127.0.0.1:5555 shell dumpsys connectivity", 5000u);
    INFO("connectivity_summary=" << log_tail(conn_out.output, 1200u));
    REQUIRE(conn_out.output.find("ETHERNET") != std::string::npos);
    REQUIRE(conn_out.output.find("Ethernet CONNECTED") != std::string::npos);

    // Attempt outbound packet to link-local metadata 169.254.169.254 via eth0 gateway -> must be blocked by SSRF filter!
    (void)run_proc(
        adb_exe,
        L"-s 127.0.0.1:5555 shell su 0 sh -c \"ping -I eth0 -c 1 -W 1 10.0.2.2; ip route replace 169.254.169.254/32 via 10.0.2.2 dev eth0 2>/dev/null; ping -I eth0 -c 1 -W 1 169.254.169.254\"",
        8000u);
    REQUIRE(devices->net_device() != nullptr);
    REQUIRE(devices->net_device()->dropped_ssrf_packets() > 0ULL);

    // 5b. Regression check: Home + Recents (TaskSnapshot Binder handoff) must NOT crash Quickstep!
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -c", 5000u);
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell input keyevent 187", 5000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    const auto recents_log = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 logcat -d -s AndroidRuntime:E GraphicBuffer:E GraphicBufferMapper:W", 5000u);
    INFO("recents_log=" << recents_log.output);
    REQUIRE(recents_log.output.find("BadParcelableException") == std::string::npos);
    REQUIRE(recents_log.output.find("importBuffer") == std::string::npos);
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    // 6. Relaunch ARM64 APK and assert persistent berberis.pcache HIT, then corrupt & verify recovery!
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.arm64game", 5000u);
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -c", 5000u);
    const auto warm_start = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 shell am start -W -n com.qivplayer.arm64game/android.app.NativeActivity", 20000u);
    REQUIRE(warm_start.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto warm_log = run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -d -s berberis:I QivArm64Game:I", 5000u);
    INFO("warm_pcache_log_tail=" << log_tail(warm_log.output));
    REQUIRE(warm_log.output.find("QIV_PCACHE_HIT") != std::string::npos);

    // Corrupt .pcache files intentionally and relaunch -> must recover cleanly without crash!
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.arm64game", 5000u);
    const auto corrupt_out = run_proc(
        adb_exe,
        L"-s 127.0.0.1:5555 shell su 0 sh -c 'n=0; for f in /data/misc/berberis/*.pcache; do [ -f \"$f\" ] && printf CORRUPT_GARBAGE > \"$f\" && n=$((n+1)); done; echo CORRUPTED=$n'",
        5000u);
    INFO("corrupt_pcache=" << corrupt_out.output);
    REQUIRE(corrupt_out.output.find("CORRUPTED=0") == std::string::npos);
    REQUIRE(corrupt_out.output.find("CORRUPTED=") != std::string::npos);
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -c", 5000u);
    const auto recover_start = run_proc(
        adb_exe, L"-s 127.0.0.1:5555 shell am start -W -n com.qivplayer.arm64game/android.app.NativeActivity", 20000u);
    REQUIRE(recover_start.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto recover_log = run_proc(adb_exe, L"-s 127.0.0.1:5555 logcat -d -s berberis:I QivArm64Game:I", 5000u);
    INFO("corrupt_recover_log_tail=" << log_tail(recover_log.output));
    REQUIRE(recover_log.output.find("QIV_PCACHE_CORRUPT_RECOVERED") != std::string::npos);
    REQUIRE(recover_log.output.find("QIV_ARM64_GAME_READY") != std::string::npos);

    // 7. Exit ARM64 APK, trigger balloon slab reclaim >= 64 MiB, verify idle CPU < 1.0%, 0 HLT exits, clean stop < 1000 ms.
    (void)run_proc(adb_exe, L"-s 127.0.0.1:5555 shell am force-stop com.qivplayer.arm64game", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(3));

    const auto pre_mem = qiv::shell::query_process_memory();
    const auto reclaimed = devices->balloon_device()->request_reclaim_slabs(2u);
    REQUIRE(reclaimed.has_value());
    const auto post_mem = qiv::shell::query_process_memory();
    INFO("reclaimed=" << *reclaimed
         << " pre_commit_mb=" << (static_cast<double>(pre_mem.commit_charge_bytes) / (1024.0 * 1024.0))
         << " post_commit_mb=" << (static_cast<double>(post_mem.commit_charge_bytes) / (1024.0 * 1024.0)));
    REQUIRE(*reclaimed >= 1u);
    REQUIRE(pre_mem.commit_charge_bytes >= post_mem.commit_charge_bytes + (64ULL << 20));

    std::this_thread::sleep_for(std::chrono::seconds(5));
    const double idle_cpu = sample_cpu_pct(std::chrono::seconds(3));
    INFO("idle_cpu_pct=" << idle_cpu);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vk->cpu_readback_count() == 0ULL);

    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    vk->set_asg_device(nullptr);
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    vk->shutdown();
    REQUIRE(vk->live_vk_handle_count() == 0u);

    // Release first VM, devices, and graphics backends completely before booting ANGLE fallback VM.
    devices.reset();
    vm.reset();
    vk.reset();
    angle.reset();

    // 8. Second quick boot under universal ANGLE D3D11 fallback (--gfx-backend angle).
    {
        qiv::gfx::FramePresenter angle_presenter;
        auto angle2_res = qiv::gfx::AngleBackend::create(sc_res->device(), &angle_presenter);
        REQUIRE(angle2_res.has_value());
        auto angle2 = std::move(*angle2_res);

        std::mutex serial2_mu;
        std::string serial2_log;
        qiv::vmm::VmConfig vcfg2 = vcfg;
        vcfg2.serial_tx_cb = [&](uint8_t ch) {
            std::lock_guard lock(serial2_mu);
            serial2_log.push_back(static_cast<char>(ch));
        };
        auto vm2_res = qiv::vmm::Vm::create_and_load(vcfg2);
        INFO("vm2_err=" << (vm2_res.has_value() ? std::string("OK") : vm2_res.error()));
        REQUIRE(vm2_res.has_value());
        auto vm2 = std::move(*vm2_res);

        qiv::devices::DeviceSetConfig dcfg2 = dcfg;
        dcfg2.adb_port = 5557u;
        dcfg2.asg_session_factory = angle2->create_session_factory();
        auto ds2_res = qiv::devices::DeviceSet::create(*vm2, dcfg2);
        INFO("ds2_err=" << (ds2_res.has_value() ? std::string("OK") : ds2_res.error()));
        REQUIRE(ds2_res.has_value());
        auto devices2 = std::move(*ds2_res);

        devices2->start();
        vm2->start();
        VmTeardownGuard teardown2{vm2.get(), nullptr, devices2.get(), true};

        const auto boot2_start = std::chrono::steady_clock::now();
        bool boot2_ok = false;
        while (std::chrono::steady_clock::now() < boot2_start + std::chrono::seconds(45)) {
            const char cmd[] = "echo QIV_P5_ANGLE_BC=$(getprop sys.boot_completed)\n";
            vm2->send_serial_input(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::lock_guard lock(serial2_mu);
            if (serial2_log.find("QIV_P5_ANGLE_BC=1") != std::string::npos) {
                boot2_ok = true;
                break;
            }
        }
        REQUIRE(boot2_ok);

        bool angle_frame_ok = false;
        const auto fdl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < fdl) {
            auto f = angle_presenter.latest();
            if (f.texture != nullptr) {
                const auto px = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                if (count_non_black(px) > 1000u) {
                    angle_frame_ok = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        REQUIRE(angle_frame_ok);
        REQUIRE(vm2->aggregate_exit_stats().halt_exits == 0u);
        REQUIRE(angle2->cpu_readback_count() == 0ULL);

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
    }
}

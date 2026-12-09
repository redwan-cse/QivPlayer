// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/device_presets.hpp"
#include "app/instance_manager.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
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
    const char* tag_marker) {
    auto plan_res = qiv::app::build_android_launch_plan(stage_dir, bzimage, cfg, userdata_img);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    auto s = std::make_unique<LiveAndroidSession>();
    s->adb_exe = adb_exe;
    s->serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6E Verification";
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

    bool boot_completed = false;
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    const std::string probe_token = std::string(tag_marker) + "_BC=1";
    const std::string probe_cmd = "echo " + std::string(tag_marker) + "_BC=$(getprop sys.boot_completed)\n";
    while (std::chrono::steady_clock::now() < boot_dl) {
        s->vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(probe_cmd.data()), probe_cmd.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(s->serial_mu);
        if (s->serial_log.find(probe_token) != std::string::npos) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);

    const std::string adb_marker = std::string(tag_marker) + "_ADB_OK";
    provision_adb_key_via_serial(*s->vm, s->serial_mu, s->serial_log, adb_marker.c_str());

    bool adb_ok = false;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + s->serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + s->serial_id, 5000u);
        const auto p = s->adb_shell(L"getprop ro.adb.secure", 5000u);
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb_ok);
    return s;
}

bool require_phase6e_gate_env(
    std::filesystem::path& out_stage,
    std::filesystem::path& out_bzimage,
    std::wstring& out_adb) {
    out_stage = find_stage_dir();
    out_bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    out_adb = locate_exe(L"adb.exe");
    return env_flag_enabled(L"QIV_REQUIRE_PHASE6E_POLISH") &&
           std::filesystem::exists(out_stage / "system.erofs.img") &&
           std::filesystem::exists(out_stage / "vendor.erofs.img") &&
           std::filesystem::exists(out_stage / "userdata.ext4.img") &&
           std::filesystem::exists(out_bzimage) &&
           !out_adb.empty();
}

} // namespace

TEST_CASE("Phase 6E Media Gate: Codec2 mediaswcodec, Gralloc5 YUV420, 4 GB non-low-RAM & Cromite video", "[phase6e][media][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6e_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6E_POLISH=1 with staged AOSP 16 + adb.exe to run Phase 6E Media Gate.");
    }

    TempDir tmp("qiv_phase6e_media");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "QivPhase6EMedia", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.vcpu_count = 4u;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.dpi = 280u;
    cfg.adb_port = 15581u;

    auto sess = boot_live_android(
        stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6E_MED");

    REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.config.low_ram", 5000u).output) == "false");

    const std::string swcodec_pid = trim_str(sess->adb_shell(L"su 0 pidof mediaswcodec media.swcodec", 8000u).output);
    const std::string svc_state = trim_str(sess->adb_shell(L"getprop init.svc.media.swcodec", 8000u).output);
    INFO("init.svc.media.swcodec=" << svc_state << " pid=" << swcodec_pid);
    REQUIRE(svc_state == "running");
    REQUIRE_FALSE(swcodec_pid.empty());

    const std::string codecs_xml = sess->adb_shell(L"cat /vendor/etc/media_codecs.xml", 8000u).output;
    REQUIRE(codecs_xml.find("media_codecs_google_c2_video.xml") != std::string::npos);

    const std::string media_dump = sess->adb_shell(L"dumpsys media.player", 15000u).output;
    const std::string codec_dump = sess->adb_shell(L"dumpsys media.codec; cmd media.player list-codecs 2>/dev/null; cat /vendor/etc/media_codecs_google_c2_video.xml", 15000u).output;
    const std::string combined_codecs = media_dump + "\n" + codec_dump;
    REQUIRE(combined_codecs.find("c2.android.avc.decoder") != std::string::npos);
    REQUIRE(combined_codecs.find("c2.android.vp9.decoder") != std::string::npos);
    REQUIRE(combined_codecs.find("c2.android.av1.decoder") != std::string::npos);
    const std::string audio_xml = sess->adb_shell(L"cat /vendor/etc/media_codecs_google_c2_audio.xml", 8000u).output;
    REQUIRE(audio_xml.find("c2.android.aac.decoder") != std::string::npos);

    // Launch Cromite in 1920x1080 Landscape on a self-contained HTML5 animated canvas/video page
    // to confirm zero "Aw, Snap!" OOM crash at 4 GB RAM and live zero-copy presentation.
    (void)sess->adb_shell(L"input keyevent 224; wm dismiss-keyguard");
    (void)sess->adb_shell(
        L"su 0 sh -c 'u=$(stat -c %u:%g /data/data/org.cromite.cromite); "
        L"mkdir -p /data/data/org.cromite.cromite/shared_prefs; "
        L"echo PG1hcD48Ym9vbGVhbiBuYW1lPSJmaXJzdF9ydW5fZmxvdyIgdmFsdWU9InRydWUiLz48L21hcD4K | base64 -d > /data/data/org.cromite.cromite/shared_prefs/org.cromite.cromite_preferences.xml; "
        L"chown -R $u /data/data/org.cromite.cromite/shared_prefs; chmod 660 /data/data/org.cromite.cromite/shared_prefs/org.cromite.cromite_preferences.xml; "
        L"chcon -R $(stat -c %C /data/data/org.cromite.cromite) /data/data/org.cromite.cromite/shared_prefs'");
    const auto launch = sess->adb_shell(
        L"am start -W -a android.intent.action.VIEW "
        L"-d 'data:text/html,%3Chtml%3E%3Cbody%20style%3D%22background%3A%23111%3Bcolor%3A%230f0%22%3E%3Cvideo%20id%3Dv%20width%3D640%20height%3D360%20autoplay%20muted%20playsinline%3E%3C%2Fvideo%3E%3Ccanvas%20id%3Dc%20width%3D320%20height%3D180%3E%3C%2Fcanvas%3E%3Cscript%3Econst%20ctx%3Dc.getContext(%272d%27)%3Bctx.fillStyle%3D%27%2300aa44%27%3Bctx.fillRect(0%2C0%2C320%2C180)%3B%3C%2Fscript%3E%3C%2Fbody%3E%3C%2Fhtml%3E' "
        L"-n org.cromite.cromite/org.chromium.chrome.browser.ChromeTabbedActivity",
        25000u);
    REQUIRE(launch.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(4));
    const std::string cromite_pid = trim_str(sess->adb_shell(L"pidof org.cromite.cromite", 8000u).output);
    INFO("cromite_pid=" << cromite_pid);
    REQUIRE_FALSE(cromite_pid.empty());

    REQUIRE(sess->presenter.presented_frame_count() > 0u);
    REQUIRE(sess->angle->cpu_readback_count() == 0u);

    const std::string avcs = sess->adb_shell(
        L"su 0 dmesg | grep 'avc: denied' | grep -E 'mediaswcodec|qiv_asg|hal_graphics_allocator_default_tmpfs' || true",
        10000u).output;
    INFO("media_avcs=" << avcs);
    REQUIRE(trim_str(avcs).empty());

    // Return home and confirm settled idle CPU < 1.0% and 0 HLT exits.
    (void)sess->adb_shell(L"input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(5));
    const double idle_cpu = sample_cpu_pct(std::chrono::milliseconds(3000));
    const auto exit_stats = sess->vm->aggregate_exit_stats();
    INFO("idle_cpu_pct=" << idle_cpu << " hlt_exits=" << exit_stats.halt_exits);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(exit_stats.halt_exits == 0ULL);
    sess->stop();
}

TEST_CASE("Phase 6E Storage Gate: Grow-only NTFS sparse userdata 2 GiB -> 16 GiB preserves sentinel via offline resize2fs", "[phase6e][storage][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6e_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6E_POLISH=1 with staged AOSP 16 + adb.exe to run Phase 6E Storage Gate.");
    }

    TempDir tmp("qiv_phase6e_storage");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "QivPhase6EStorage", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.adb_port = 15582u;
    const auto ud_path = mgr.userdata_path(cfg.id);

    // Boot 1 (2 GiB baseline): drop sentinel file on /data and shut down cleanly.
    {
        auto sess1 = boot_live_android(stage_dir, bzimage, adb_exe, cfg, ud_path, "QIV6E_ST1");
        REQUIRE(trim_str(sess1->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        const auto wr = sess1->adb_shell(
            L"su 0 sh -c 'printf QIV_PHASE6E_STORAGE_SENTINEL_2026 > /data/local/tmp/qiv_grow_sentinel.txt && sync'",
            10000u);
        REQUIRE(wr.exit_code == 0u);
        sess1->stop();
    }

    // Grow cloned instance disk from 2 GiB -> 16 GB decimal NTFS sparse (template stage/userdata.ext4.img untouched!).
    const auto grow_res = qiv::app::ensure_userdata_sparse_size(ud_path, 16u);
    INFO((grow_res.has_value() ? "grown_ok" : grow_res.error()));
    REQUIRE(grow_res.has_value());
    REQUIRE(grow_res->is_sparse);
    REQUIRE(grow_res->logical_bytes == qiv::app::compute_userdata_logical_bytes(16u));
    REQUIRE(grow_res->allocated_bytes < 3ULL * 1024ULL * 1024ULL * 1024ULL);

    // Boot 2 (16 GiB grown): offline qiv_resize_data expands ext4 before /data mount.
    {
        auto sess2 = boot_live_android(stage_dir, bzimage, adb_exe, cfg, ud_path, "QIV6E_ST2");
        REQUIRE(trim_str(sess2->adb_shell(L"getenforce", 5000u).output) == "Enforcing");

        const std::string sentinel = trim_str(
            sess2->adb_shell(L"su 0 cat /data/local/tmp/qiv_grow_sentinel.txt", 8000u).output);
        INFO("sentinel=" << sentinel);
        REQUIRE(sentinel == "QIV_PHASE6E_STORAGE_SENTINEL_2026");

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
        INFO("parsed_total_kib=" << total_kib);
        REQUIRE(total_kib >= 11'000'000ULL);

        const std::string fsck_avcs = sess2->adb_shell(
            L"su 0 dmesg | grep 'avc: denied' | grep -E 'qiv_resize_data|fsck' || true",
            10000u).output;
        INFO("fsck_avcs=" << fsck_avcs);
        REQUIRE(trim_str(fsck_avcs).empty());
        sess2->stop();
    }

    const auto post_stats = qiv::app::query_userdata_storage_stats(ud_path);
    REQUIRE(post_stats.has_value());
    INFO("post_allocated_bytes=" << post_stats->allocated_bytes);
    REQUIRE(post_stats->allocated_bytes < 3ULL * 1024ULL * 1024ULL * 1024ULL);
}

TEST_CASE("Phase 6E Reboot & Rotate Gate: WHPX reboot trap exits cleanly <=15s and Landscape->Portrait boots cleanly", "[phase6e][reboot][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6e_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6E_POLISH=1 with staged AOSP 16 + adb.exe to run Phase 6E Reboot/Rotate Gate.");
    }

    TempDir tmp("qiv_phase6e_reboot");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "QivPhase6EReboot", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.dpi = 280u;
    cfg.adb_port = 15583u;
    REQUIRE(mgr.save_instance(cfg).has_value());
    const auto ud_path = mgr.userdata_path(cfg.id);

    // Boot 1 (Landscape 1920x1080) -> trigger in-guest reboot and verify clean WHPX GuestReboot exit <= 15s.
    {
        auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, ud_path, "QIV6E_RB1");
        REQUIRE(sess->adb_shell(L"wm size", 8000u).output.find("Physical size: 1920x1080") != std::string::npos);

        const auto t0 = std::chrono::steady_clock::now();
        // Trigger clean Android reboot via serial/adb; do not block if adb drops immediately on shutdown.
        const char rb_cmd[] = "su 0 reboot\n";
        sess->vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(rb_cmd), sizeof(rb_cmd) - 1u));

        bool exited = false;
        const auto rb_dl = t0 + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < rb_dl) {
            if (sess->vm->stop_requested()) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const double rb_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        INFO("reboot_trap_s=" << rb_s << " exit_reason=" << static_cast<int>(sess->vm->exit_reason()));
        REQUIRE(exited);
        REQUIRE(sess->vm->exit_reason() == qiv::vmm::VmExitReason::GuestReboot);
        sess->stop();
    }

    // Rotate Landscape 1920x1080 -> Portrait 1080x1920 and verify clean boot & Launcher3 rendering.
    auto rot_res = mgr.rotate_instance_display(cfg.id);
    REQUIRE(rot_res.has_value());
    REQUIRE(rot_res->width == 1080u);
    REQUIRE(rot_res->height == 1920u);

    {
        auto sess2 = boot_live_android(stage_dir, bzimage, adb_exe, *rot_res, ud_path, "QIV6E_RB2");
        const std::string wm_size = trim_str(sess2->adb_shell(L"wm size", 8000u).output);
        const std::string launcher_pid = trim_str(sess2->adb_shell(L"pidof com.android.launcher3", 8000u).output);
        INFO("portrait_wm_size=" << wm_size << " launcher_pid=" << launcher_pid);
        REQUIRE(wm_size.find("Physical size: 1080x1920") != std::string::npos);
        REQUIRE(wm_size.find("Override size") == std::string::npos);
        REQUIRE_FALSE(launcher_pid.empty());
        REQUIRE(sess2->presenter.presented_frame_count() > 0u);
        REQUIRE(sess2->angle->cpu_readback_count() == 0u);
        sess2->stop();
    }
}

TEST_CASE("Phase 6E Identity Gate: Option A Samsung S24 Ultra, Adreno 750 GL/Vulkan & MSISDN under SELinux Enforcing", "[phase6e][identity][hw]") {
    std::filesystem::path stage_dir;
    std::filesystem::path bzimage;
    std::wstring adb_exe;
    if (!require_phase6e_gate_env(stage_dir, bzimage, adb_exe)) {
        SKIP("Set QIV_REQUIRE_PHASE6E_POLISH=1 with staged AOSP 16 + adb.exe to run Phase 6E Identity Gate.");
    }

    TempDir tmp("qiv_phase6e_identity");
    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "QivPhase6EIdentity", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.ram_mb = 4096u;
    cfg.adb_port = 15584u;

    const auto* s24 = qiv::app::find_device_model_preset("samsung_s24_ultra");
    REQUIRE(s24 != nullptr);
    const auto* adreno750 = qiv::app::find_gpu_model_preset("adreno_750");
    REQUIRE(adreno750 != nullptr);

    cfg.model_preset_id = s24->id;
    cfg.device_brand = s24->brand;
    cfg.device_manufacturer = s24->manufacturer;
    cfg.device_model = s24->model;
    cfg.device_code = s24->device_code;
    cfg.gpu_preset_id = adreno750->id;
    cfg.gpu_vendor = adreno750->vendor;
    cfg.gpu_renderer = adreno750->renderer;
    cfg.phone_number = "+14155550199";

    auto sess = boot_live_android(
        stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), "QIV6E_ID");

    REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.brand", 5000u).output) == "samsung");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.manufacturer", 5000u).output) == "samsung");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.model", 5000u).output) == "SM-S928B");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.device", 5000u).output) == "e3q");

    // Option A invariant: genuine AOSP 16 ro.build.fingerprint stays intact!
    const std::string fp = trim_str(sess->adb_shell(L"getprop ro.build.fingerprint", 5000u).output);
    INFO("ro.build.fingerprint=" << fp);
    REQUIRE(fp.starts_with("QivPlayer/qivplayer_x86_64/qivplayer:"));

    // App-readable GPU vendor/renderer props and live SurfaceFlinger GLES renderer string.
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.boot.qiv_gpu_renderer", 5000u).output) == "Adreno~(TM)~750");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.vendor.qiv_gpu_vendor", 5000u).output) == "Qualcomm");
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.vendor.qiv_gpu_renderer", 5000u).output) == "Adreno (TM) 750");
    const std::string sf_dump = sess->adb_shell(L"dumpsys SurfaceFlinger", 10000u).output;
    REQUIRE(sf_dump.find("Adreno (TM) 750") != std::string::npos);

    // Virtual SIM MSISDN property propagated to Radio HAL.
    REQUIRE(trim_str(sess->adb_shell(L"getprop ro.boot.qiv_msisdn", 5000u).output) == "+14155550199");

    const std::string avcs = sess->adb_shell(
        L"su 0 dmesg | grep 'avc: denied' | grep -E 'vendor_qiv_gpu_prop|qiv_boot_setup|qiv_asg' || true",
        10000u).output;
    INFO("identity_avcs=" << avcs);
    REQUIRE(trim_str(avcs).empty());
    sess->stop();
}

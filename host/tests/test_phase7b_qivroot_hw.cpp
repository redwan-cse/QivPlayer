// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <TlHelp32.h>

#include "app/android_profile.hpp"
#include "app/image_manifest.hpp"
#include "app/private_adb_supervisor.hpp"
#include "app/root_catalog.hpp"
#include "app/root_status_contract.hpp"
#include "app/root_workspace.hpp"
#include "devices/device_set.hpp"
#include "devices/qiv_blk.hpp"
#include "gfx/angle_backend.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"
#include "vmm/adb_key_cpio.hpp"
#include "vmm/boot_memory.hpp"
#include "vmm/linux_boot_loader.hpp"
#include "vmm/vm.hpp"

#include <qiv/abi/qiv_adb_abi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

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

struct SupervisorShutdownGuard {
    qiv::app::PrivateAdbSupervisor* sup = nullptr;
    ~SupervisorShutdownGuard() {
        if (sup != nullptr) {
            sup->shutdown();
        }
    }
    void dismiss() noexcept { sup = nullptr; }
};

class InMemoryVerifiedLoader final : public qiv::vmm::VerifiedLoader {
public:
    InMemoryVerifiedLoader(
        std::vector<std::byte> bzimage,
        std::vector<std::byte> initramfs,
        std::string cmdline,
        uint32_t vcpu_count,
        uint64_t committed_ram_bytes)
        : bzimage_(std::move(bzimage)),
          initramfs_(std::move(initramfs)),
          cmdline_(std::move(cmdline)),
          vcpu_count_(vcpu_count),
          committed_ram_bytes_(committed_ram_bytes) {}

    [[nodiscard]] std::expected<qiv::vmm::LinuxBootResult, std::string> load(
        qiv::vmm::BootMemory mem) override {
        invoked_ = true;
        return qiv::vmm::load_linux_64bit_from_bytes(
            mem, bzimage_, initramfs_, cmdline_, vcpu_count_, committed_ram_bytes_);
    }

    [[nodiscard]] bool invoked() const noexcept { return invoked_; }

private:
    std::vector<std::byte> bzimage_;
    std::vector<std::byte> initramfs_;
    std::string cmdline_;
    uint32_t vcpu_count_ = 2u;
    uint64_t committed_ram_bytes_ = 0u;
    bool invoked_ = false;
};

std::filesystem::path locate_adb_exe() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, buf, nullptr);
    if (len > 0u && len < MAX_PATH) {
        return std::filesystem::path(std::wstring(buf, len));
    }
    std::filesystem::path fallback =
        std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "platform-tools" / "adb.exe";
    std::error_code ec;
    if (std::filesystem::is_regular_file(fallback, ec) && !ec) {
        return fallback;
    }
    return {};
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
    std::filesystem::path staged = stage_dir / "bzImage";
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

std::expected<std::vector<std::byte>, std::string> read_file_bytes(
    const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return std::unexpected("failed to open file: " + path.string());
    }
    const std::streamsize sz = ifs.tellg();
    if (sz < 0) {
        return std::unexpected("failed to measure file: " + path.string());
    }
    std::vector<std::byte> out(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) {
        return std::unexpected("failed to read file: " + path.string());
    }
    return out;
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

qiv::devices::DiskHandle open_overlapped_disk(
    const std::filesystem::path& path,
    bool read_only) {
    const DWORD access = read_only ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    const DWORD share = read_only ? FILE_SHARE_READ : 0u;
    HANDLE h = CreateFileW(
        path.c_str(),
        access,
        share,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        nullptr);
    return qiv::devices::DiskHandle(h);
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

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool is_qiv_avc_line(std::string_view line) noexcept {
    if (line.find("avc: denied") == std::string_view::npos) {
        return false;
    }
    static constexpr std::array<std::string_view, 9> kNeedles = {
        "qiv_",
        "vendor_qiv_",
        "berberis",
        "hal_sensors",
        "hal_camera",
        "mediaswcodec",
        "gpuservice",
        "isolated_app",
        "webview_zygote",
    };
    for (std::string_view needle : kNeedles) {
        if (line.find(needle) != std::string_view::npos) {
            return true;
        }
    }
    const size_t hal_pos = line.find("hal_");
    return hal_pos != std::string_view::npos &&
           line.find("_qiv", hal_pos + 4u) != std::string_view::npos;
}

struct DmesgAudit {
    size_t permissive_count = 0u;
    size_t qiv_avc_count = 0u;
    std::string permissive_lines;
    std::string qiv_avc_lines;
};

DmesgAudit audit_dmesg(std::string_view text) {
    DmesgAudit audit{};
    size_t pos = 0u;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? text.size() : nl;
        std::string_view line = text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        if (line.find("permissive=1") != std::string_view::npos) {
            ++audit.permissive_count;
            audit.permissive_lines.append(line);
            audit.permissive_lines.push_back('\n');
        }
        if (is_qiv_avc_line(line)) {
            ++audit.qiv_avc_count;
            audit.qiv_avc_lines.append(line);
            audit.qiv_avc_lines.push_back('\n');
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1u;
    }
    return audit;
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
    for (int i = 0; i < 8; ++i) {
        const double pct = sample_cpu_pct(std::chrono::milliseconds(4000));
        best = std::min(best, pct);
        if (best < 1.0) {
            break;
        }
    }
    return best;
}

std::set<DWORD> snapshot_adb_pids() {
    std::set<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0u);
    if (snap == INVALID_HANDLE_VALUE) {
        return pids;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe) != FALSE) {
        do {
            if (_wcsicmp(pe.szExeFile, L"adb.exe") == 0) {
                pids.insert(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe) != FALSE);
    }
    CloseHandle(snap);
    return pids;
}

std::vector<DWORD> find_new_adb_pids(const std::set<DWORD>& baseline) {
    std::vector<DWORD> leaked;
    for (DWORD pid : snapshot_adb_pids()) {
        if (!baseline.contains(pid)) {
            leaked.push_back(pid);
        }
    }
    return leaked;
}

bool connect_supervisor_shell(
    const qiv::app::PrivateAdbSupervisor& sup,
    uint16_t guest_port,
    const std::wstring& serial_id,
    std::string& out_diag,
    const QivAdbControlPage* ctrl = nullptr) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::array<std::wstring_view, 2> disc_args{L"disconnect", serial_id};
        const std::array<std::wstring_view, 2> conn_args{L"connect", serial_id};
        const std::array<std::wstring_view, 2> echo_args{L"shell", L"echo QIV_7B8_OK"};
        const auto d = sup.run_server_command(disc_args, 4000u);
        const auto c = sup.run_server_command(conn_args, 6000u);
        const auto e = sup.run_for_device(guest_port, echo_args, 5000u);
        out_diag = "att=" + std::to_string(attempt) +
                   " disc_rc=" + (d.has_value() ? std::to_string(d->exit_code) : ("ERR:" + d.error())) +
                   " conn_rc=" + (c.has_value() ? std::to_string(c->exit_code) : ("ERR:" + c.error())) +
                   " conn=[" + (c.has_value() ? trim_str(c->stdout_text + " " + c->stderr_text) : "") + "]" +
                   " echo_rc=" + (e.has_value() ? std::to_string(e->exit_code) : ("ERR:" + e.error())) +
                   " echo=[" + (e.has_value() ? trim_str(e->stdout_text + " " + e->stderr_text) : "") + "]";
        if (ctrl != nullptr) {
            out_diag += " hc=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->host_connected).load()) +
                        " gr=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->guest_ready).load());
        }
        if (e.has_value() && e->exit_code == 0 &&
            e->stdout_text.find("QIV_7B8_OK") != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

bool wait_for_boot_completed(
    qiv::vmm::Vm& vm,
    std::mutex& serial_mu,
    std::string& serial_log,
    const qiv::app::PrivateAdbSupervisor& sup_a,
    uint16_t guest_port,
    const std::wstring& serial_id,
    std::chrono::seconds timeout) {
    static constexpr std::string_view kMarker = "QIV_7B8_BC";
    const std::string probe = "echo " + std::string(kMarker) + "=$(getprop sys.boot_completed)\n";
    const std::string needle = std::string(kMarker) + "=1";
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
        if ((tick % 6) == 5) {
            const std::array<std::wstring_view, 2> conn_args{L"connect", serial_id};
            const auto conn_res = sup_a.run_server_command(conn_args, 4000u);
            if (conn_res.has_value()) {
                const std::array<std::wstring_view, 2> prop_args{L"shell", L"getprop sys.boot_completed"};
                const auto prop = sup_a.run_for_device(guest_port, prop_args, 4000u);
                if (prop.has_value() && prop->exit_code == 0 && trim_str(prop->stdout_text) == "1") {
                    return true;
                }
            }
        }
        ++tick;
    }
    return false;
}

} // namespace

TEST_CASE(
    "Phase 7B.8A Stock Control: verified handoff, private ADB isolation, SELinux enforcing, zero root",
    "[phase7b][hw][qivroot_stock]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = find_bzimage_path(stage_dir);
    const auto adb_exe = locate_adb_exe();
    const bool strict_gate = is_strict_7b_gate();

    constexpr uint16_t kAdbPort = 15790u;
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images or adb.exe not present");
        }
        FAIL("Missing required Phase 7B.8A staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Preflight: verify IMAGE_MANIFEST.json ABI, single qualified G0/G1 root tuple, and clean workspace contract.
    const auto manifest_res = qiv::app::verify_stage_image_manifest(stage_dir);
    REQUIRE(manifest_res.has_value());
    const auto approved_catalog = qiv::app::builtin_approved_root_catalog();
    REQUIRE(approved_catalog.size() == 1u);
    REQUIRE(approved_catalog[0].tuple_id == "qivplayer-aosp16-7b8-x86_64-magisk31.1-qivroot0.1.1");

    TempDir tmp("qiv_phase7b8_stock_hw");
    {
        qiv::app::RootWorkspaceStore ws(tmp.path / "developer_root");
        const auto insp = ws.inspect("11111111-1111-4111-8111-111111111111");
        REQUIRE(insp.has_value());
        REQUIRE(insp->selected_mode == qiv::app::RootMode::Stock);
        REQUIRE_FALSE(insp->has_developer_dir);
        const qiv::app::RootStatusSnapshot default_snap{};
        REQUIRE(default_snap.selected_mode == qiv::app::RootMode::Stock);
        REQUIRE(default_snap.phase == qiv::app::RootPhase::Off);
    }

    // Prefer clean exported unbooted userdata image from candidate stage; never mutate live userdata in place.
    std::filesystem::path userdata_src = plan.userdata_img;
    {
        std::error_code ec;
        const auto candidate_clean =
            stage_dir.parent_path() / "aosp16-7b8-stock" / "userdata.clean.ext4.img";
        const auto local_clean = stage_dir / "userdata.clean.ext4.img";
        if (std::filesystem::is_regular_file(candidate_clean, ec) && !ec) {
            userdata_src = candidate_clean;
        } else if (std::filesystem::is_regular_file(local_clean, ec) && !ec) {
            userdata_src = local_clean;
        }
    }
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            userdata_src, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
        REQUIRE_FALSE(ec);
    }

    const std::set<DWORD> baseline_adb_pids = snapshot_adb_pids();

    // Spawn owner-bound PrivateAdbSupervisor A with isolated key home and dynamic port != 5037.
    const auto adb_home_a = tmp.path / "adb_home_a";
    std::filesystem::create_directories(adb_home_a);
    auto sup_a_res = qiv::app::PrivateAdbSupervisor::create(qiv::app::PrivateAdbConfig{
        .adb_exe = adb_exe,
        .key_home_dir = adb_home_a,
        .server_port = 0u,
        .default_timeout_ms = 12000u,
    });
    REQUIRE(sup_a_res.has_value());
    auto sup_a = std::move(*sup_a_res);
    SupervisorShutdownGuard sup_a_guard{sup_a.get()};
    REQUIRE(sup_a->server_port() != 0u);
    REQUIRE(sup_a->server_port() != qiv::app::kDefaultGlobalAdbServerPort);
    const auto pubkey_a = sup_a->pubkey_path();
    REQUIRE_FALSE(pubkey_a.empty());

    // Load bzImage + android-ramdisk + ONLY Supervisor A's pubkey overlay strictly in memory.
    auto bz_bytes_res = read_file_bytes(plan.kernel_path);
    REQUIRE(bz_bytes_res.has_value());
    auto rd_bytes_res = read_file_bytes(plan.ramdisk_path);
    REQUIRE(rd_bytes_res.has_value());
    auto adb_overlay_res = qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(pubkey_a);
    REQUIRE(adb_overlay_res.has_value());
    REQUIRE_FALSE(adb_overlay_res->empty());
    auto combined_initramfs = qiv::vmm::concat_initramfs_cpio(*rd_bytes_res, *adb_overlay_res);

    std::string cmdline = plan.cmdline;
    qiv::app::append_gfx_sku_cmdline(cmdline, false, 0u);
    const uint64_t initial_ram_bytes = static_cast<uint64_t>(plan.initial_ram_mb) << 20;
    const uint64_t max_ram_bytes = static_cast<uint64_t>(plan.max_ram_mb) << 20;

    InMemoryVerifiedLoader verified_loader(
        std::move(*bz_bytes_res),
        std::move(combined_initramfs),
        cmdline,
        plan.vcpu_count,
        initial_ram_bytes);

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7B.8A Stock Control Hardware Gate";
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

    // Pathless verified boot handoff through VmConfig::verified_loader.
    qiv::vmm::VmConfig vcfg{};
    vcfg.cmdline = cmdline;
    vcfg.vcpu_count = plan.vcpu_count;
    vcfg.initial_ram_bytes = initial_ram_bytes;
    vcfg.max_ram_bytes = max_ram_bytes;
    vcfg.verified_loader = &verified_loader;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 512u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    REQUIRE(verified_loader.invoked());
    auto vm = std::move(*vm_res);

    // Open overlapped DiskHandles and adopt all 3 disks without path re-open.
    auto sys_handle = open_overlapped_disk(plan.system_img, true);
    auto ven_handle = open_overlapped_disk(plan.vendor_img, true);
    auto usr_handle = open_overlapped_disk(temp_userdata, false);
    REQUIRE(sys_handle.valid());
    REQUIRE(ven_handle.valid());
    REQUIRE(usr_handle.valid());

    auto sys_blk = qiv::devices::QivBlkDevice::adopt(std::move(sys_handle), true);
    auto ven_blk = qiv::devices::QivBlkDevice::adopt(std::move(ven_handle), true);
    auto usr_blk = qiv::devices::QivBlkDevice::adopt(std::move(usr_handle), false);
    REQUIRE(sys_blk.has_value());
    REQUIRE(ven_blk.has_value());
    REQUIRE(usr_blk.has_value());

    std::vector<std::unique_ptr<qiv::devices::QivBlkDevice>> verified_disks;
    verified_disks.push_back(std::move(*sys_blk));
    verified_disks.push_back(std::move(*ven_blk));
    verified_disks.push_back(std::move(*usr_blk));

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.enable_adb = true;
    dcfg.adb_port = kAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::attach_verified(*vm, dcfg, std::move(verified_disks));
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);

    qiv::devices::VmBeforeDeviceSetGuard teardown_guard(vm.get(), devices.get());
    devices->start();
    vm->start();

    const bool boot_completed = wait_for_boot_completed(
        *vm, serial_mu, serial_log, *sup_a, kAdbPort, serial_id, std::chrono::seconds(120));
    REQUIRE(boot_completed);

    std::string adb_diag;
    const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
    const bool adb_a_ok = connect_supervisor_shell(*sup_a, kAdbPort, serial_id, adb_diag, adb_ctrl);
    INFO("adb_a_diag=" << adb_diag);
    REQUIRE(adb_a_ok);

    auto adb_shell_a = [&](std::wstring_view cmd, uint32_t timeout_ms = 15000u) {
        const std::array<std::wstring_view, 2> args{L"shell", cmd};
        return sup_a->run_for_device(kAdbPort, args, timeout_ms);
    };

    // Unprivileged Stock Control assertions via Supervisor A.
    const auto id_a = adb_shell_a(L"id");
    REQUIRE(id_a.has_value());
    INFO("id_a=" << id_a->stdout_text << " err=" << id_a->stderr_text);
    REQUIRE(id_a->exit_code == 0);
    REQUIRE(id_a->stdout_text.find("uid=2000(shell)") != std::string::npos);

    const auto enforce_res = adb_shell_a(L"getenforce");
    REQUIRE(enforce_res.has_value());
    REQUIRE(enforce_res->exit_code == 0);
    const std::string enforce_str = trim_str(enforce_res->stdout_text);
    REQUIRE(enforce_str == "Enforcing");

    const auto selinux_file_res = adb_shell_a(L"cat /sys/fs/selinux/enforce");
    REQUIRE(selinux_file_res.has_value());
    REQUIRE(selinux_file_res->exit_code == 0);
    REQUIRE(trim_str(selinux_file_res->stdout_text) == "1");

    const auto adb_secure_res = adb_shell_a(L"getprop ro.adb.secure");
    REQUIRE(adb_secure_res.has_value());
    REQUIRE(adb_secure_res->exit_code == 0);
    const std::string adb_secure_str = trim_str(adb_secure_res->stdout_text);
    REQUIRE(adb_secure_str == "1");

    const auto pkg_res = adb_shell_a(L"pm list packages", 25000u);
    REQUIRE(pkg_res.has_value());
    REQUIRE(pkg_res->exit_code == 0);
    const std::string pkgs_lower = to_lower_ascii(pkg_res->stdout_text);
    REQUIRE(pkgs_lower.find("package:android") != std::string::npos);
    REQUIRE(pkgs_lower.find("com.qivplayer.qivroot") == std::string::npos);
    REQUIRE(pkgs_lower.find("com.topjohnwu.magisk") == std::string::npos);

    const auto su_res = adb_shell_a(L"which su");
    REQUIRE(su_res.has_value());
    INFO("which_su rc=" << su_res->exit_code << " out=[" << su_res->stdout_text << "]");
    REQUIRE(su_res->exit_code != 0);
    REQUIRE(trim_str(su_res->stdout_text).empty());

    const auto magisk_res = adb_shell_a(L"which magisk");
    REQUIRE(magisk_res.has_value());
    INFO("which_magisk rc=" << magisk_res->exit_code << " out=[" << magisk_res->stdout_text << "]");
    REQUIRE(magisk_res->exit_code != 0);
    REQUIRE(trim_str(magisk_res->stdout_text).empty());

    // Review Focus #3: Negative Fallback-Key Control using distinct PrivateAdbSupervisor B.
    const std::array<std::wstring_view, 2> disc_a_args{L"disconnect", serial_id};
    const auto disc_a_res = sup_a->run_server_command(disc_a_args, 5000u);
    REQUIRE(disc_a_res.has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    std::string neg_result_summary;
    {
        const auto adb_home_b = tmp.path / "adb_home_b";
        std::filesystem::create_directories(adb_home_b);
        auto sup_b_res = qiv::app::PrivateAdbSupervisor::create(qiv::app::PrivateAdbConfig{
            .adb_exe = adb_exe,
            .key_home_dir = adb_home_b,
            .server_port = 0u,
            .default_timeout_ms = 12000u,
        });
        REQUIRE(sup_b_res.has_value());
        auto sup_b = std::move(*sup_b_res);
        SupervisorShutdownGuard sup_b_guard{sup_b.get()};

        REQUIRE(sup_b->server_port() != 0u);
        REQUIRE(sup_b->server_port() != qiv::app::kDefaultGlobalAdbServerPort);
        REQUIRE(sup_b->server_port() != sup_a->server_port());
        const auto pubkey_b = sup_b->pubkey_path();
        REQUIRE_FALSE(pubkey_b.empty());
        REQUIRE(pubkey_b != pubkey_a);
        const std::string pub_a_text = read_text_file(pubkey_a);
        const std::string pub_b_text = read_text_file(pubkey_b);
        REQUIRE_FALSE(pub_a_text.empty());
        REQUIRE_FALSE(pub_b_text.empty());
        REQUIRE(pub_a_text != pub_b_text);

        std::string conn_b_combined;
        std::string devices_b_combined;
        bool saw_auth_handshake = false;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const std::array<std::wstring_view, 2> conn_b_args{L"connect", serial_id};
            const auto cb = sup_b->run_server_command(conn_b_args, 6000u);
            const std::array<std::wstring_view, 1> dev_b_args{L"devices"};
            const auto db = sup_b->run_server_command(dev_b_args, 4000u);
            conn_b_combined = cb.has_value() ? trim_str(cb->stdout_text + " " + cb->stderr_text) : "";
            devices_b_combined = db.has_value() ? trim_str(db->stdout_text + " " + db->stderr_text) : "";
            const std::string conn_lower = to_lower_ascii(conn_b_combined);
            const std::string dev_lower = to_lower_ascii(devices_b_combined);
            if (conn_lower.find("failed to authenticate") != std::string::npos ||
                dev_lower.find("unauthorized") != std::string::npos) {
                saw_auth_handshake = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        const std::array<std::wstring_view, 2> id_b_args{L"shell", L"id"};
        const auto id_b = sup_b->run_for_device(kAdbPort, id_b_args, 6000u);
        REQUIRE(id_b.has_value());
        const std::string id_b_combined = trim_str(id_b->stdout_text + " " + id_b->stderr_text);
        const std::string id_b_lower = to_lower_ascii(id_b_combined);
        INFO("conn_b=[" << conn_b_combined << "] devices_b=[" << devices_b_combined
                        << "] id_b_rc=" << id_b->exit_code << " id_b=[" << id_b_combined << "]");
        REQUIRE(saw_auth_handshake);
        const bool rejected =
            (id_b->exit_code != 0) || (id_b_lower.find("unauthorized") != std::string::npos);
        REQUIRE(rejected);
        REQUIRE(id_b_lower.find("uid=2000") == std::string::npos);
        REQUIRE(id_b_lower.find("uid=0") == std::string::npos);
        neg_result_summary = "rejected(rc=" + std::to_string(id_b->exit_code) + ")";

        const std::array<std::wstring_view, 2> disc_b_args{L"disconnect", serial_id};
        const auto disc_b_res = sup_b->run_server_command(disc_b_args, 4000u);
        INFO("disc_b_ok=" << disc_b_res.has_value());
        sup_b_guard.dismiss();
        sup_b->shutdown();
    }

    // Reconnect Supervisor A to inspect kernel dmesg for permissive domains and QivPlayer AVCs.
    REQUIRE(connect_supervisor_shell(*sup_a, kAdbPort, serial_id, adb_diag, adb_ctrl));
    const auto build_type_res = adb_shell_a(L"getprop ro.build.type");
    REQUIRE(build_type_res.has_value());
    REQUIRE(build_type_res->exit_code == 0);
    const std::string build_type = trim_str(build_type_res->stdout_text);

    size_t permissive_lines = 0u;
    size_t qiv_avc_lines = 0u;
    size_t dmesg_bytes = 0u;
    if (build_type != "user") {
        const std::array<std::wstring_view, 1> root_args{L"root"};
        const auto root_res = sup_a->run_for_device(kAdbPort, root_args, 10000u);
        REQUIRE(root_res.has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        REQUIRE(connect_supervisor_shell(*sup_a, kAdbPort, serial_id, adb_diag, adb_ctrl));

        static constexpr size_t kMaxDmesgBytes = 4u * 1024u * 1024u;
        const std::array<std::wstring_view, 2> dmesg_args{L"shell", L"dmesg"};
        const auto dmesg_res = sup_a->run_for_device(kAdbPort, dmesg_args, 15000u, kMaxDmesgBytes);
        REQUIRE(dmesg_res.has_value());
        INFO("dmesg_rc=" << dmesg_res->exit_code << " timed_out=" << dmesg_res->timed_out
                         << " bytes=" << dmesg_res->stdout_text.size()
                         << " err=" << dmesg_res->stderr_text);
        REQUIRE_FALSE(dmesg_res->timed_out);
        REQUIRE(dmesg_res->exit_code == 0);
        REQUIRE_FALSE(dmesg_res->stdout_text.empty());
        REQUIRE(dmesg_res->stdout_text.size() < kMaxDmesgBytes);
        dmesg_bytes = dmesg_res->stdout_text.size();

        const DmesgAudit audit = audit_dmesg(dmesg_res->stdout_text);
        permissive_lines = audit.permissive_count;
        qiv_avc_lines = audit.qiv_avc_count;
        INFO("permissive_avcs=" << audit.permissive_lines);
        REQUIRE(permissive_lines == 0u);
        INFO("qiv_avcs=" << audit.qiv_avc_lines);
        REQUIRE(qiv_avc_lines == 0u);
    }

    {
        std::lock_guard lock(serial_mu);
        REQUIRE(serial_log.find("permissive=1") == std::string::npos);
    }

    // Disconnect ADB before measuring settled idle CPU over a 4 s quiet window.
    const auto disc_a_idle_res = sup_a->run_server_command(disc_a_args, 4000u);
    REQUIRE(disc_a_idle_res.has_value());
    const double idle_cpu_pct = measure_settled_idle_cpu_pct();
    INFO("idle_cpu_pct=" << idle_cpu_pct);
    REQUIRE(idle_cpu_pct < 1.0);
    REQUIRE_FALSE(devices->net_device()->is_failed());
    REQUIRE_FALSE(devices->adb_bridge()->is_failed());
    const uint64_t cpu_readbacks = angle->cpu_readback_count();
    const uint64_t halt_exits = vm->aggregate_exit_stats().halt_exits;
    REQUIRE(cpu_readbacks == 0ULL);
    REQUIRE(halt_exits == 0u);

    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.dismiss();
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);

    sup_a_guard.dismiss();
    sup_a->shutdown();

    // Wait briefly for OS process table cleanup and verify zero leaked adb.exe processes.
    std::vector<DWORD> leaked_adb;
    for (int i = 0; i < 10; ++i) {
        leaked_adb = find_new_adb_pids(baseline_adb_pids);
        if (leaked_adb.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    INFO("leaked_adb_count=" << leaked_adb.size());
    REQUIRE(leaked_adb.empty());

    std::printf(
        "[Phase 7B.8A Stock Control] userdata=%s getenforce=%s ro.adb.secure=%s "
        "dmesg_bytes=%zu permissive=%zu qiv_avcs=%zu neg_sup_b=%s idle_cpu=%.3f%% hlt=%llu "
        "cpu_readbacks=%llu stop_ms=%.1f orphan_adb=0\n",
        userdata_src.filename().string().c_str(),
        enforce_str.c_str(),
        adb_secure_str.c_str(),
        dmesg_bytes,
        permissive_lines,
        qiv_avc_lines,
        neg_result_summary.c_str(),
        idle_cpu_pct,
        static_cast<unsigned long long>(halt_exits),
        static_cast<unsigned long long>(cpu_readbacks),
        stop_ms);
}

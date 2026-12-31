// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/android_profile.hpp"
#include "devices/device_set.hpp"
#include "devices/qiv_asg.hpp"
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
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <qiv/abi/qiv_adb_abi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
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

std::string log_tail(const std::string& s, size_t max_len = 2000u) {
    return (s.size() > max_len) ? s.substr(s.size() - max_len) : s;
}

std::optional<int64_t> parse_kv_int(std::string_view line, std::string_view key) {
    const std::string needle = std::string(key) + "=";
    const size_t pos = line.find(needle);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    const size_t start = pos + needle.size();
    if (start >= line.size()) {
        return std::nullopt;
    }
    char* end_ptr = nullptr;
    const std::string tail(line.substr(start));
    const long long val = std::strtoll(tail.c_str(), &end_ptr, 10);
    if (end_ptr == tail.c_str()) {
        return std::nullopt;
    }
    return static_cast<int64_t>(val);
}

std::string find_last_line_containing(const std::string& log, std::string_view marker) {
    const size_t pos = log.rfind(marker);
    if (pos == std::string::npos) {
        return {};
    }
    size_t line_start = log.rfind('\n', pos);
    line_start = (line_start == std::string::npos) ? 0u : (line_start + 1u);
    size_t line_end = log.find('\n', pos);
    if (line_end == std::string::npos) {
        line_end = log.size();
    }
    return trim_str(log.substr(line_start, line_end - line_start));
}

bool has_exact_line(std::string_view text, std::string_view target) {
    size_t pos = 0u;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? text.size() : nl;
        std::string_view line = text.substr(pos, end - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1u);
        }
        if (line == target) {
            return true;
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1u;
    }
    return false;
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

std::filesystem::path find_test_apk_path(
    const std::filesystem::path& stage_dir,
    std::string_view apk_name) {
    const auto primary = stage_dir / apk_name;
    if (std::filesystem::exists(primary)) {
        return primary;
    }
    wchar_t buf[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"QIV_TEST_APKS_DIR", buf, 1024);
    if (len > 0u && len < 1024u) {
        const auto fallback = std::filesystem::path(buf) / apk_name;
        if (std::filesystem::exists(fallback)) {
            return fallback;
        }
    }
    return primary;
}

bool has_prev_image_files(const std::filesystem::path& dir) {
    return std::filesystem::exists(dir / "bzImage") &&
           std::filesystem::exists(dir / "system.erofs.img") &&
           std::filesystem::exists(dir / "vendor.erofs.img") &&
           std::filesystem::exists(dir / "android-ramdisk.cpio.gz");
}

std::optional<std::filesystem::path> find_prev_asg_v1_stage_dir() {
    wchar_t buf[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"QIV_PREV_AOSP_STAGE_DIR", buf, 1024);
    if (len > 0u && len < 1024u) {
        const std::filesystem::path p(buf);
        if (has_prev_image_files(p)) {
            return p;
        }
    }
    const std::filesystem::path stage_root =
        std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "stage";
    for (const char* name : {"pre-w1-6i-f24d2d8", "pre-w1-cb568c0"}) {
        const auto cand = stage_root / name;
        if (has_prev_image_files(cand)) {
            return cand;
        }
    }
    return std::nullopt;
}

bool is_strict_w1_gate() noexcept {
    wchar_t buf[16]{};
    return GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE7A5_HW", buf, 16) > 0u ||
           GetEnvironmentVariableW(L"QIV_REQUIRE_PHASE7A_HW", buf, 16) > 0u;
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
    size_t r_total = 0u;
    size_t r_magenta = 0u;

    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(f.width) * 4u;
        for (uint32_t x = lx0; x < lx1; ++x) {
            const size_t off = row + static_cast<size_t>(x) * 4u;
            ++l_total;
            if (f.rgba[off + 0u] < 64u && f.rgba[off + 1u] > 190u && f.rgba[off + 2u] > 190u) {
                ++l_cyan;
            }
        }
        for (uint32_t x = rx0; x < rx1; ++x) {
            const size_t off = row + static_cast<size_t>(x) * 4u;
            ++r_total;
            if (f.rgba[off + 0u] > 190u && f.rgba[off + 1u] < 64u && f.rgba[off + 2u] > 190u) {
                ++r_magenta;
            }
        }
    }
    if (l_total > 0u) {
        st.left_cyan_ratio = static_cast<double>(l_cyan) / static_cast<double>(l_total);
    }
    if (r_total > 0u) {
        st.right_magenta_ratio = static_cast<double>(r_magenta) / static_cast<double>(r_total);
    }
    return st;
}

// Compares interior client pixels [10%..90%] x [20%..80%] so status-bar clock ticks never skew diff.
size_t count_interior_diff(const CapturedFrame& a, const CapturedFrame& b) {
    if (a.width == 0u || a.height == 0u || a.width != b.width || a.height != b.height ||
        a.rgba.size() != b.rgba.size()) {
        return SIZE_MAX;
    }
    const uint32_t y0 = (a.height * 20u) / 100u;
    const uint32_t y1 = (a.height * 80u) / 100u;
    const uint32_t x0 = (a.width * 10u) / 100u;
    const uint32_t x1 = (a.width * 90u) / 100u;
    size_t diff = 0u;
    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row = static_cast<size_t>(y) * static_cast<size_t>(a.width) * 4u;
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t off = row + static_cast<size_t>(x) * 4u;
            const int d = std::abs(static_cast<int>(a.rgba[off + 0u]) - static_cast<int>(b.rgba[off + 0u])) +
                          std::abs(static_cast<int>(a.rgba[off + 1u]) - static_cast<int>(b.rgba[off + 1u])) +
                          std::abs(static_cast<int>(a.rgba[off + 2u]) - static_cast<int>(b.rgba[off + 2u]));
            if (d > 16) {
                ++diff;
            }
        }
    }
    return diff;
}

bool connect_adb_shell(
    const std::wstring& adb_exe,
    const std::wstring& serial_id,
    std::string& out_diag) {
    (void)run_proc(adb_exe, L"start-server", 10000u);
    for (int i = 0; i < 20; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        const auto c = run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = run_proc(adb_exe, L"-s " + serial_id + L" shell getprop ro.adb.secure", 5000u);
        out_diag = "connect=[" + trim_str(c.output) + "] probe_rc=" + std::to_string(p.exit_code) +
                   " probe=[" + trim_str(p.output) + "]";
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

bool wait_for_boot_completed_serial_or_adb(
    qiv::vmm::Vm& vm,
    std::mutex& serial_mu,
    const std::string& serial_log,
    const char* marker,
    const std::wstring& adb_exe,
    const std::wstring& serial_id,
    std::chrono::seconds timeout,
    uint16_t adb_server_port = 0u) {
    const std::wstring pfx =
        (adb_server_port != 0u) ? (L"-P " + std::to_wstring(adb_server_port) + L" ") : std::wstring();
    (void)run_proc(adb_exe, pfx + L"start-server", 10000u);
    const auto dl = std::chrono::steady_clock::now() + timeout;
    const std::string token = std::string(marker) + "=1";
    const std::string cmd = "echo " + std::string(marker) + "=$(getprop sys.boot_completed)\n";
    int ticks = 0;
    while (std::chrono::steady_clock::now() < dl) {
        vm.send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd.data()), cmd.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard lock(serial_mu);
            if (serial_log.find(token) != std::string::npos) {
                return true;
            }
        }
        ++ticks;
        // On `user` builds `ro.debuggable=0` disables serial `console`; fall back to ADB.
        if (ticks >= 8 && (ticks % 4) == 0) {
            (void)run_proc(adb_exe, pfx + L"disconnect " + serial_id, 3000u);
            (void)run_proc(adb_exe, pfx + L"connect " + serial_id, 3000u);
            const auto bc = run_proc(
                adb_exe, pfx + L"-s " + serial_id + L" shell getprop sys.boot_completed", 3000u);
            if (bc.launched && bc.exit_code == 0u && trim_str(bc.output) == "1") {
                return true;
            }
        }
    }
    return false;
}

bool connect_adb_and_root(
    const std::wstring& adb_exe,
    const std::wstring& serial_id,
    std::string& out_diag,
    bool* out_is_user_build = nullptr) {
    if (out_is_user_build != nullptr) {
        *out_is_user_build = false;
    }
    if (!connect_adb_shell(adb_exe, serial_id, out_diag)) {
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

size_t count_nonempty_lines(const std::string& text) {
    size_t count = 0u;
    size_t pos = 0u;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            nl = text.size();
        }
        if (!trim_str(text.substr(pos, nl - pos)).empty()) {
            ++count;
        }
        pos = nl + 1u;
    }
    return count;
}

bool wait_for_uid_contexts_zero(
    const qiv::devices::QivAsgDevice& asg,
    uint32_t uid,
    std::chrono::milliseconds timeout) {
    const auto dl = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < dl) {
        if (asg.uid_context_count(uid) == 0u) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return asg.uid_context_count(uid) == 0u;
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
    "Phase 7A.5 W1 Gate Tests 1 & 2: Two-UID ColorBuffer isolation and per-UID ASG context quota",
    "[phase7a5][hw][ownership]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    constexpr uint16_t kAdbPort = 15711u;
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images or adb.exe not present; rebuild image via build_aosp16.sh");
        }
        FAIL("Missing required W1 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Never mutate staged userdata.ext4.img or %LOCALAPPDATA%\QivPlayer\instances\*.
    TempDir tmp("qiv_phase7a5_w1_hw");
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
    wcfg.title = L"QivPlayer Phase 7A.5 W1 Hardware Gate";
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

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, temp_vk_cache);
    INFO("vk_create_err=" << (vk_res.has_value() ? std::string("OK") : vk_res.error()));
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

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
    dcfg.adb_port = kAdbPort;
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

    VmTeardownGuard teardown_guard{vm.get(), vk.get(), devices.get(), adb_exe, serial_id, true};

    // Wait for Android sys.boot_completed=1 + loopback ADB root.
    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_W1_BC", adb_exe, serial_id, std::chrono::seconds(120));
    REQUIRE(boot_completed);
    REQUIRE(devices->asg_device()->is_guest_ready());
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);

    std::string adb_diag;
    bool is_user_build = false;
    const bool adb_ready = connect_adb_and_root(adb_exe, serial_id, adb_diag, &is_user_build);
    if (is_user_build) {
        SKIP("not run: needs root on user image");
    }
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ready);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };
    auto query_qiv_avcs = [&]() -> std::string {
        return trim_str(adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
    };

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");
    REQUIRE(trim_str(adb_shell(L"getprop ro.boot.product.vendor.sku", 5000u).output) ==
            std::string(qiv::gfx::gfx_sku_for(true, vk->api_version())));
    REQUIRE(adb_shell(L"pm path com.qivplayer.testapk", 8000u).output.find("package:") != std::string::npos);
    REQUIRE(adb_shell(L"pm path com.qivplayer.vktestapk", 8000u).output.find("package:") != std::string::npos);

    (void)adb_shell(
        L"settings put global window_animation_scale 0; "
        L"settings put global transition_animation_scale 0; "
        L"settings put global animator_duration_scale 0; "
        L"input keyevent 224; wm dismiss-keyguard",
        10000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    // Confirm launcher is presenting before starting negative ownership tests.
    {
        bool launcher_ok = false;
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                const auto cap = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                if (count_non_black(cap.rgba) > 1000u) {
                    launcher_ok = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        REQUIRE(launcher_ok);
    }

    // Baseline denials must all be zero on a clean boot before running W1 negative tests.
    const std::string avcs_before_t1 = query_qiv_avcs();
    INFO("avcs_before_t1=" << avcs_before_t1);
    REQUIRE(count_nonempty_lines(avcs_before_t1) == 0u);
    REQUIRE(angle->color_buffer_auth_denials_count() == 0ULL);
    REQUIRE(angle->color_buffer_unheld_denials_count() == 0ULL);
    REQUIRE(angle->session_token_kill_count() == 0ULL);
    REQUIRE(vk->protocol_violation_count() == 0ULL);
    REQUIRE(devices->asg_device()->quota_denial_count() == 0ULL);

    // =========================================================================
    // Test 1 (#8, #22): Cross-UID ColorBuffer Isolation
    // App A (com.qivplayer.testapk) draws cyan/magenta and holds its ColorBuffer.
    // App B (com.qivplayer.vktestapk, distinct app UID) is told App A's ColorBuffer ID
    // and attempts legacy open, new open (zero token), read, update, post, strike-3 open,
    // and Vulkan bind (zero token). All fail, host denials match exact count, A's frame unchanged.
    // =========================================================================
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);

    const auto start_a = adb_shell(
        L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity --es probe_mode draw_hold",
        20000u);
    INFO("start_app_a=" << start_a.output);
    REQUIRE(start_a.exit_code == 0u);

    std::string app_a_log;
    std::string owner_line;
    for (int i = 0; i < 40; ++i) {
        app_a_log = run_proc(adb_exe, L"-s " + serial_id + L" logcat -d -s QivTestApk:V", 8000u).output;
        owner_line = find_last_line_containing(app_a_log, "QIV_TEST_APK_OWNER");
        if (!owner_line.empty() && app_a_log.find("QIV_TEST_APK_READY") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("app_a_log=" << log_tail(app_a_log));
    REQUIRE_FALSE(owner_line.empty());
    const auto uid_a_opt = parse_kv_int(owner_line, "uid");
    REQUIRE(uid_a_opt.has_value());
    REQUIRE(*uid_a_opt >= 10000);
    const uint32_t uid_a = static_cast<uint32_t>(*uid_a_opt);

    CapturedFrame before_frame{};
    SplitColorStats before_colors{};
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                before_frame = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                before_colors = inspect_cyan_magenta_split(before_frame);
                if (before_colors.left_cyan_ratio > 0.70 && before_colors.right_magenta_ratio > 0.70) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        // Let any initial window transition settle and recapture steady-state frame.
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        auto f = presenter.latest();
        if (f.texture != nullptr) {
            before_frame = read_texture_rgba(
                sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
            before_colors = inspect_cyan_magenta_split(before_frame);
        }
    }
    INFO("before_frame=" << before_frame.width << "x" << before_frame.height
         << " left_cyan=" << before_colors.left_cyan_ratio
         << " right_magenta=" << before_colors.right_magenta_ratio);
    REQUIRE(before_colors.left_cyan_ratio > 0.70);
    REQUIRE(before_colors.right_magenta_ratio > 0.70);

    // Discover App A's live ColorBuffer IDs on the host (public IDs only, never tokens).
    const std::vector<uint32_t> app_a_cbs = angle->color_buffer_ids_for_uid(uid_a);
    INFO("uid_a=" << uid_a << " cb_count=" << app_a_cbs.size());
    REQUIRE_FALSE(app_a_cbs.empty());
    uint32_t target_cb = 0u;
    uint64_t best_area = 0ULL;
    for (uint32_t cb_id : app_a_cbs) {
        uint32_t cw = 0u;
        uint32_t ch = 0u;
        if (angle->get_color_buffer_dimensions(cb_id, cw, ch)) {
            const uint64_t area = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
            if (area > best_area) {
                best_area = area;
                target_cb = cb_id;
            }
        }
    }
    INFO("target_cb=" << target_cb << " best_area=" << best_area);
    REQUIRE(target_cb != 0u);
    REQUIRE(best_area >= 640ULL * 480ULL);

    const uint64_t cb_auth_before = angle->color_buffer_auth_denials_count();
    const uint64_t cb_unheld_before = angle->color_buffer_unheld_denials_count();
    const uint64_t kill_before = angle->session_token_kill_count();
    const uint64_t vk_viol_before = vk->protocol_violation_count();

    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_b_t1 = adb_shell(
        L"am start -n com.qivplayer.vktestapk/android.app.NativeActivity "
        L"--es probe_mode cross_uid_cb --ei target_cb " + std::to_wstring(target_cb),
        20000u);
    INFO("start_app_b_t1=" << start_b_t1.output);
    REQUIRE(start_b_t1.exit_code == 0u);

    std::string probe_b_log;
    std::string probe_b_line;
    for (int i = 0; i < 60; ++i) {
        probe_b_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
        probe_b_line = find_last_line_containing(probe_b_log, "QIV_PROBE_CROSS_UID");
        if (!probe_b_line.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("probe_b_log=" << log_tail(probe_b_log));
    REQUIRE_FALSE(probe_b_line.empty());

    const auto uid_b_opt = parse_kv_int(probe_b_line, "uid");
    const auto t_cb_opt = parse_kv_int(probe_b_line, "target_cb");
    const auto tok_opt = parse_kv_int(probe_b_line, "transport_ok");
    const auto old_open_opt = parse_kv_int(probe_b_line, "old_open");
    const auto zero_open_opt = parse_kv_int(probe_b_line, "zero_open");
    const auto read_opt = parse_kv_int(probe_b_line, "read");
    const auto read_nz_opt = parse_kv_int(probe_b_line, "read_nz");
    const auto update_opt = parse_kv_int(probe_b_line, "update");
    const auto post_opt = parse_kv_int(probe_b_line, "post");
    const auto strike3_open_opt = parse_kv_int(probe_b_line, "strike3_open");
    const auto strike3_killed_opt = parse_kv_int(probe_b_line, "strike3_killed");
    const auto vk_hs_opt = parse_kv_int(probe_b_line, "vk_hs");
    const auto vk_bind_opt = parse_kv_int(probe_b_line, "vk_bind");
    const auto vk_poisoned_opt = parse_kv_int(probe_b_line, "vk_poisoned");

    REQUIRE(uid_b_opt.has_value());
    REQUIRE(*uid_b_opt >= 10000);
    const uint32_t uid_b = static_cast<uint32_t>(*uid_b_opt);
    REQUIRE(uid_b != uid_a);
    REQUIRE(t_cb_opt == static_cast<int64_t>(target_cb));
    REQUIRE(tok_opt == 1);
    REQUIRE(old_open_opt == -13);
    REQUIRE(zero_open_opt == -13);
    REQUIRE(read_opt.has_value());
    REQUIRE(*read_opt < 0);
    REQUIRE(read_nz_opt == 0);
    REQUIRE(update_opt.has_value());
    REQUIRE(*update_opt < 0);
    REQUIRE(post_opt.has_value());
    REQUIRE(*post_opt < 0);
    REQUIRE(strike3_open_opt == -13);
    REQUIRE(strike3_killed_opt == 1);
    REQUIRE(vk_hs_opt == 0);
    REQUIRE(vk_bind_opt == -1000072003); // VK_ERROR_INVALID_EXTERNAL_HANDLE
    REQUIRE(vk_poisoned_opt == 1);

    // Allow App B finish() to settle, then verify exact host denial deltas and unchanged App A frame.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    const uint64_t cb_auth_delta = angle->color_buffer_auth_denials_count() - cb_auth_before;
    const uint64_t cb_unheld_delta = angle->color_buffer_unheld_denials_count() - cb_unheld_before;
    const uint64_t kill_delta = angle->session_token_kill_count() - kill_before;
    const uint64_t vk_viol_delta = vk->protocol_violation_count() - vk_viol_before;
    INFO("t1_denials auth=" << cb_auth_delta << " unheld=" << cb_unheld_delta
         << " kill=" << kill_delta << " vk_viol=" << vk_viol_delta);
    // Exact denials caused by Test 1:
    //   auth = 4 (rcOpenColorBuffer + rcOpenColorBufferQiv(zero) + strike3(forged) + vkBind(zero))
    //   unheld = 3 (rcReadColorBuffer + rcUpdateColorBuffer + rcPostColorBuffer)
    //   session_token_kill = 1 (strike 3)
    //   vk_protocol_violation = 1 (vkBind zero token)
    REQUIRE(cb_auth_delta == 4ULL);
    REQUIRE(cb_unheld_delta == 3ULL);
    REQUIRE(kill_delta == 1ULL);
    REQUIRE(vk_viol_delta == 1ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vk->cpu_readback_count() == 0ULL);

    const std::string avcs_after_t1 = query_qiv_avcs();
    INFO("avcs_after_t1=" << avcs_after_t1);
    REQUIRE(count_nonempty_lines(avcs_after_t1) == 0u);

    CapturedFrame after_frame{};
    SplitColorStats after_colors{};
    size_t interior_diff = SIZE_MAX;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                after_frame = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                after_colors = inspect_cyan_magenta_split(after_frame);
                interior_diff = count_interior_diff(before_frame, after_frame);
                if (interior_diff == 0u) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    REQUIRE(after_frame.width > 0u);
    const size_t sample_off =
        (static_cast<size_t>(after_frame.height / 2u) * static_cast<size_t>(after_frame.width) +
         static_cast<size_t>(after_frame.width / 4u)) * 4u;
    INFO("after_frame=" << after_frame.width << "x" << after_frame.height
         << " left_cyan=" << after_colors.left_cyan_ratio
         << " right_magenta=" << after_colors.right_magenta_ratio
         << " interior_diff=" << interior_diff
         << " before_px=(" << static_cast<unsigned>(before_frame.rgba[sample_off]) << ","
         << static_cast<unsigned>(before_frame.rgba[sample_off + 1u]) << ","
         << static_cast<unsigned>(before_frame.rgba[sample_off + 2u]) << ")"
         << " after_px=(" << static_cast<unsigned>(after_frame.rgba[sample_off]) << ","
         << static_cast<unsigned>(after_frame.rgba[sample_off + 1u]) << ","
         << static_cast<unsigned>(after_frame.rgba[sample_off + 2u]) << ")");
    REQUIRE(after_frame.width == before_frame.width);
    REQUIRE(after_frame.height == before_frame.height);
    REQUIRE(after_colors.left_cyan_ratio > 0.70);
    REQUIRE(after_colors.right_magenta_ratio > 0.70);
    REQUIRE(interior_diff == 0u);

    // Cleanly stop both apps before Test 2.
    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_a, std::chrono::seconds(8)));
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_b, std::chrono::seconds(8)));

    // =========================================================================
    // Test 2 (#13): Per-UID ASG Context Quota + Compositor & Second-App Liveness
    // App B (uid_b) loops CREATE_CTX until refused at its 16-slot quota (EMFILE)
    // and keeps looping retries while holding its 16 slots.
    // While App B is saturated:
    //   - App A (uid_a != uid_b) launches cleanly, creates its own ASG context, and renders.
    //   - SurfaceFlinger compositor's presented frame counter rises by >= 10 frames.
    //   - Host quota denial count matches App B's exact EMFILE refusal count; 0 AVCs.
    // =========================================================================
    const uint64_t quota_before = devices->asg_device()->quota_denial_count();
    REQUIRE(quota_before == 0ULL);

    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_b_t2 = adb_shell(
        L"am start -n com.qivplayer.vktestapk/android.app.NativeActivity "
        L"--es probe_mode asg_quota_flood --ei hold_ms 9000",
        20000u);
    INFO("start_app_b_t2=" << start_b_t2.output);
    REQUIRE(start_b_t2.exit_code == 0u);

    std::string flood_log;
    std::string sat_line;
    for (int i = 0; i < 60; ++i) {
        flood_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
        sat_line = find_last_line_containing(flood_log, "QIV_PROBE_QUOTA_SATURATED");
        if (!sat_line.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    INFO("flood_sat_log=" << log_tail(flood_log));
    REQUIRE_FALSE(sat_line.empty());

    const auto sat_uid_opt = parse_kv_int(sat_line, "uid");
    const auto sat_created_opt = parse_kv_int(sat_line, "created");
    const auto sat_errno_opt = parse_kv_int(sat_line, "refused_errno");
    REQUIRE(sat_uid_opt == static_cast<int64_t>(uid_b));
    REQUIRE(sat_created_opt.has_value());
    REQUIRE(*sat_created_opt >= 12);
    REQUIRE(*sat_created_opt <= 16);
    REQUIRE(sat_errno_opt == 24); // EMFILE
    REQUIRE(devices->asg_device()->uid_context_count(uid_b) == 16u);

    // While App B is saturated at 16 slots, launch App A (uid_a) and verify both
    // App A context creation AND compositor frame counter progression.
    REQUIRE(devices->asg_device()->uid_context_count(uid_a) == 0u);
    const uint64_t frames_before_t2 = presenter.presented_frame_count();

    const auto start_a_t2 = adb_shell(
        L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity --es probe_mode draw_loop",
        20000u);
    INFO("start_app_a_t2=" << start_a_t2.output);
    REQUIRE(start_a_t2.exit_code == 0u);

    uint32_t uid_a_ctx_during_flood = 0u;
    uint32_t uid_b_ctx_after_frames = 0u;
    uint64_t frames_after_t2 = frames_before_t2;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (std::chrono::steady_clock::now() < dl) {
            uid_a_ctx_during_flood = std::max(
                uid_a_ctx_during_flood, devices->asg_device()->uid_context_count(uid_a));
            frames_after_t2 = presenter.presented_frame_count();
            if (uid_a_ctx_during_flood >= 1u && frames_after_t2 >= frames_before_t2 + 10ULL) {
                uid_b_ctx_after_frames = devices->asg_device()->uid_context_count(uid_b);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    INFO("t2_concurrent uid_a_ctx=" << uid_a_ctx_during_flood
         << " uid_b_ctx=" << uid_b_ctx_after_frames
         << " frames_delta=" << (frames_after_t2 - frames_before_t2));
    REQUIRE(uid_a_ctx_during_flood >= 1u);
    REQUIRE(frames_after_t2 >= frames_before_t2 + 10ULL);
    REQUIRE(uid_b_ctx_after_frames == 16u);

    // Wait for App B's quota flood loop to finish cleanly and log exact refusal count.
    std::string done_line;
    for (int i = 0; i < 80; ++i) {
        flood_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
        done_line = find_last_line_containing(flood_log, "QIV_PROBE_QUOTA_DONE");
        if (!done_line.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("flood_done_log=" << log_tail(flood_log));
    REQUIRE_FALSE(done_line.empty());

    const auto total_refusals_opt = parse_kv_int(done_line, "total_refusals");
    const auto unexpected_ok_opt = parse_kv_int(done_line, "unexpected_ok");
    REQUIRE(total_refusals_opt.has_value());
    REQUIRE(*total_refusals_opt >= 2);
    REQUIRE(unexpected_ok_opt == 0);

    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_b, std::chrono::seconds(8)));
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_a, std::chrono::seconds(8)));

    const uint64_t quota_delta = devices->asg_device()->quota_denial_count() - quota_before;
    INFO("t2_quota_denials host=" << quota_delta << " guest_emfile=" << *total_refusals_opt);
    REQUIRE(quota_delta == static_cast<uint64_t>(*total_refusals_opt));

    // Verify no unexpected auth/unheld/kill/protocol denials happened during Test 2.
    REQUIRE(angle->color_buffer_auth_denials_count() == cb_auth_before + 4ULL);
    REQUIRE(angle->color_buffer_unheld_denials_count() == cb_unheld_before + 3ULL);
    REQUIRE(angle->session_token_kill_count() == kill_before + 1ULL);
    REQUIRE(vk->protocol_violation_count() == vk_viol_before + 1ULL);

    // =========================================================================
    // Project Invariants: 0 QivPlayer AVCs, idle CPU < 1.0%, 0 HLT, 0 readbacks, clean stop.
    // =========================================================================
    (void)adb_shell(L"input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(2));

    const std::string avcs_final = query_qiv_avcs();
    INFO("avcs_final=" << avcs_final);
    REQUIRE(count_nonempty_lines(avcs_final) == 0u);

    const double idle_cpu = measure_settled_idle_cpu_pct();
    const uint64_t total_hlt = vm->aggregate_exit_stats().halt_exits;
    const uint64_t vk_readbacks = vk->cpu_readback_count();
    const uint64_t angle_readbacks = angle->cpu_readback_count();

    INFO("idle_cpu_pct=" << idle_cpu << " hlt=" << total_hlt
         << " readbacks=" << vk_readbacks << "/" << angle_readbacks);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(total_hlt == 0u);
    REQUIRE(vk_readbacks == 0ULL);
    REQUIRE(angle_readbacks == 0ULL);

    (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    vk->set_asg_device(nullptr);
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("w1_gate_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    vk->shutdown();
    const uint32_t leaked_handles = vk->live_vk_handle_count();
    REQUIRE(leaked_handles == 0u);

    std::printf(
        "[Phase 7A.5 W1 Ownership & Quota Gate] uid_a=%u uid_b=%u target_cb=%u "
        "t1_denials=%llu/%llu/%llu/%llu interior_diff=%zu "
        "t2_quota_denials=%llu frames_delta=%llu idle_cpu=%.3f%% hlt=%llu readbacks=%llu/%llu "
        "stop_ms=%.1f leaked_vk=%u avcs=0\n",
        uid_a,
        uid_b,
        target_cb,
        static_cast<unsigned long long>(cb_auth_delta),
        static_cast<unsigned long long>(cb_unheld_delta),
        static_cast<unsigned long long>(kill_delta),
        static_cast<unsigned long long>(vk_viol_delta),
        interior_diff,
        static_cast<unsigned long long>(quota_delta),
        static_cast<unsigned long long>(frames_after_t2 - frames_before_t2),
        idle_cpu,
        static_cast<unsigned long long>(total_hlt),
        static_cast<unsigned long long>(vk_readbacks),
        static_cast<unsigned long long>(angle_readbacks),
        stop_ms,
        leaked_handles);
}

TEST_CASE(
    "Phase 7A.5 W1 Gate Test 3: Previous ASG v1 image fails closed with ABI mismatch diagnostic",
    "[phase7a5][hw][ownership]") {
    const auto prev_dir_opt = find_prev_asg_v1_stage_dir();
    const auto stage_dir = find_stage_dir();
    const auto userdata_src = stage_dir / "userdata.ext4.img";
    if (!prev_dir_opt.has_value() || !std::filesystem::exists(userdata_src)) {
        SKIP("No previous ASG v1 image backup found (Test 3 marked not run per S1.8)");
    }
    const auto& prev_dir = *prev_dir_opt;

    TempDir tmp("qiv_phase7a5_w1_abi_mismatch");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            userdata_src, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    constexpr uint16_t kPrevAdbPort = 15712u;
    // S5.4 host preflight: the legacy pre-W1 ASG v1 directory has no matching IMAGE_MANIFEST.json
    // and must be refused by build_android_launch_plan before any VM is created.
    const auto prev_preflight = qiv::app::build_android_launch_plan(
        prev_dir, prev_dir / "bzImage", qiv::app::AndroidProfile::Low, kPrevAdbPort);
    REQUIRE_FALSE(prev_preflight.has_value());

    // Continue with direct Vm launch to also verify the runtime /dev/qiv_asg ABI v1->v2 fail-closed check.
    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, prev_dir / "bzImage", qiv::app::AndroidProfile::Low, kPrevAdbPort);
    REQUIRE(plan_res.has_value());

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7A.5 W1 ABI Mismatch Gate";
    wcfg.width = 640;
    wcfg.height = 480;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 640, 480, false);
    REQUIRE(sc_res.has_value());

    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;

    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = prev_dir / "bzImage";
    vcfg.initramfs_path = prev_dir / "android-ramdisk.cpio.gz";
    vcfg.cmdline = plan_res->cmdline;
    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, false, 0u);
    vcfg.vcpu_count = plan_res->vcpu_count;
    vcfg.initial_ram_bytes = static_cast<uint64_t>(plan_res->initial_ram_mb) << 20;
    vcfg.max_ram_bytes = static_cast<uint64_t>(plan_res->max_ram_mb) << 20;
    vcfg.serial_tx_cb = [&](uint8_t ch) {
        std::lock_guard lock(serial_mu);
        if (serial_log.size() < 256u * 1024u) {
            serial_log.push_back(static_cast<char>(ch));
        }
    };

    auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {prev_dir / "system.erofs.img", true},
        {prev_dir / "vendor.erofs.img", true},
        {temp_userdata, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = kPrevAdbPort;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan_res->min_committed_slabs;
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

    VmTeardownGuard teardown_guard{vm.get(), nullptr, devices.get(), {}, {}, true};

    const auto boot_t0 = std::chrono::steady_clock::now();
    std::optional<std::string> abi_err;
    bool peer_ready = false;
    while (std::chrono::steady_clock::now() < boot_t0 + std::chrono::seconds(25)) {
        const double elapsed_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - boot_t0).count();
        peer_ready =
            (devices->balloon_device() != nullptr && devices->balloon_device()->is_guest_ready()) ||
            (devices->touch_device() != nullptr && devices->touch_device()->is_guest_ready()) ||
            (devices->audio_device() != nullptr && devices->audio_device()->is_guest_ready()) ||
            (devices->net_device() != nullptr && devices->net_device()->is_guest_ready());
        abi_err = qiv::devices::check_asg_guest_abi_ready(
            devices->asg_device()->is_guest_ready(), peer_ready, elapsed_s);
        if (abi_err.has_value()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::string serial_snapshot;
    {
        std::lock_guard lock(serial_mu);
        serial_snapshot = serial_log;
    }
    INFO("prev_dir=" << prev_dir.string()
         << " peer_ready=" << (peer_ready ? 1 : 0)
         << " asg_ready=" << (devices->asg_device()->is_guest_ready() ? 1 : 0)
         << " abi_err=" << (abi_err.has_value() ? *abi_err : std::string("<none>"))
         << " serial_tail=" << log_tail(serial_snapshot, 1000u));

    REQUIRE(abi_err.has_value());
    REQUIRE(abi_err->find("Guest image ABI mismatch") != std::string::npos);
    REQUIRE(abi_err->find("QIV_ASG_VERSION=" + std::to_string(QIV_ASG_VERSION)) != std::string::npos);
    REQUIRE_FALSE(devices->asg_device()->is_guest_ready());
    REQUIRE(peer_ready);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    REQUIRE(presenter.presented_frame_count() == 0ULL);
    REQUIRE(serial_snapshot.find("qiv_asg: registered /dev/qiv_asg") == std::string::npos);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("abi_mismatch_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);

    std::printf(
        "[Phase 7A.5 W1 ABI Mismatch Gate] prev=%s peer_ready=%d asg_ready=0 msg=\"%s\" stop_ms=%.1f\n",
        prev_dir.filename().string().c_str(),
        peer_ready ? 1 : 0,
        abi_err->c_str(),
        stop_ms);
}

TEST_CASE(
    "Phase 7A.5 W2 Gate Tests 1-4 (Vulkan enabled): Version/SKU, timeline stall guard, 2s copy stall, and 60s hostile lifetimes",
    "[phase7a5][hw][vulkan]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    constexpr uint16_t kAdbPort = 15714u;
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);

    const auto vk3d_x86_apk = stage_dir / "qiv_vk3d_x86_64.apk";
    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty() || !std::filesystem::exists(vk3d_x86_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images, qiv_vk3d_x86_64.apk, or adb.exe not present; rebuild image via build_aosp16.sh");
        }
        FAIL("Missing required W2 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Never mutate staged userdata.ext4.img or %LOCALAPPDATA%\QivPlayer\instances\*.
    TempDir tmp("qiv_phase7a5_w2_vk_hw");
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
    wcfg.title = L"QivPlayer Phase 7A.5 W2 Vulkan Hardware Gate";
    wcfg.width = 1280;
    wcfg.height = 720;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280, 720, false);
    REQUIRE(sc_res.has_value());

    struct StallHookState {
        std::atomic<bool> armed{false};
        std::atomic<bool> abort_sleep{false};
        std::atomic<bool> entered{false};
        std::atomic<bool> finished{false};
        std::atomic<uint32_t> stalled_cb_id{0u};
        std::atomic<uint64_t> stall_hits{0ULL};
        std::atomic<int64_t> stall_elapsed_ms{0};
        std::atomic<uint64_t> frames_at_enter{0ULL};
        std::atomic<uint64_t> frames_at_exit{0ULL};
    };
    StallHookState stall_state{};

    qiv::gfx::FramePresenter presenter;
    qiv::gfx::AngleVkCopyTestHooks copy_hooks{};
    copy_hooks.before_copy = [&stall_state, &presenter](uint32_t cb_id, uint64_t /*ticket*/) {
        // Runs on VulkanSyncThread: touch atomics only (never Catch2 macros off the test thread).
        if (!stall_state.armed.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        stall_state.stalled_cb_id.store(cb_id, std::memory_order_release);
        stall_state.frames_at_enter.store(
            presenter.presented_frame_count(), std::memory_order_release);
        stall_state.entered.store(true, std::memory_order_release);
        const auto s0 = std::chrono::steady_clock::now();
        constexpr auto kStallTarget = std::chrono::milliseconds(2200);
        while (!stall_state.abort_sleep.load(std::memory_order_acquire) &&
               (std::chrono::steady_clock::now() - s0) < kStallTarget) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const int64_t elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - s0)
                                    .count();
        stall_state.stall_elapsed_ms.store(elapsed, std::memory_order_release);
        stall_state.frames_at_exit.store(
            presenter.presented_frame_count(), std::memory_order_release);
        stall_state.stall_hits.fetch_add(1ULL, std::memory_order_acq_rel);
        stall_state.finished.store(true, std::memory_order_release);
    };

    auto angle_res = qiv::gfx::AngleBackend::create(
        sc_res->device(), &presenter, {}, temp_angle_cache,
        qiv::gfx::ShaderDiskCache::kDefaultMaxBytes, std::move(copy_hooks));
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, temp_vk_cache);
    INFO("vk_create_err=" << (vk_res.has_value() ? std::string("OK") : vk_res.error()));
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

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
    dcfg.adb_port = kAdbPort;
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

    VmTeardownGuard teardown_guard{vm.get(), vk.get(), devices.get(), adb_exe, serial_id, true};
    struct StallAbortGuard {
        StallHookState* st = nullptr;
        ~StallAbortGuard() {
            if (st != nullptr) {
                st->armed.store(false, std::memory_order_release);
                st->abort_sleep.store(true, std::memory_order_release);
            }
        }
    } stall_abort_guard{&stall_state};

    // Wait for Android sys.boot_completed=1 + loopback ADB root.
    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_W2_BC", adb_exe, serial_id, std::chrono::seconds(120));
    REQUIRE(boot_completed);
    REQUIRE(devices->asg_device()->is_guest_ready());
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(vk->cpu_readback_count() == 0ULL);
    REQUIRE(angle->cpu_readback_count() == 0ULL);

    std::string adb_diag;
    bool is_user_build = false;
    const bool adb_ready = connect_adb_and_root(adb_exe, serial_id, adb_diag, &is_user_build);
    if (is_user_build) {
        SKIP("not run: needs root on user image");
    }
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ready);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };
    auto query_qiv_avcs = [&]() -> std::string {
        return trim_str(adb_shell(
            L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
    };

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");
    REQUIRE(adb_shell(L"pm path com.qivplayer.testapk", 8000u).output.find("package:") != std::string::npos);
    REQUIRE(adb_shell(L"pm path com.qivplayer.vktestapk", 8000u).output.find("package:") != std::string::npos);
    {
        const auto inst_vk3d = run_proc(
            adb_exe, L"-s " + serial_id + L" install -r \"" + vk3d_x86_apk.wstring() + L"\"", 25000u);
        INFO("install_vk3d_x86=" << inst_vk3d.output);
        REQUIRE(inst_vk3d.exit_code == 0u);
        REQUIRE(inst_vk3d.output.find("Success") != std::string::npos);
    }
    REQUIRE(adb_shell(L"pm path com.qivplayer.vk3dtest", 8000u).output.find("package:") != std::string::npos);

    (void)adb_shell(
        L"settings put global window_animation_scale 0; "
        L"settings put global transition_animation_scale 0; "
        L"settings put global animator_duration_scale 0; "
        L"input keyevent 224; wm dismiss-keyguard",
        10000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    // Confirm launcher presents non-black pixels before starting W2 tests.
    {
        bool launcher_ok = false;
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < dl) {
            auto f = presenter.latest();
            if (f.texture != nullptr) {
                const auto cap = read_texture_rgba(
                    sc_res->device(), sc_res->context(), f.texture.Get(), f.keyed_mutex.Get());
                if (count_non_black(cap.rgba) > 1000u) {
                    launcher_ok = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        REQUIRE(launcher_ok);
    }

    const std::string avcs_baseline = query_qiv_avcs();
    INFO("avcs_baseline=" << avcs_baseline);
    REQUIRE(count_nonempty_lines(avcs_baseline) == 0u);
    REQUIRE(vk->protocol_violation_count() == 0ULL);
    REQUIRE(vk->validation_error_count() == 0ULL);

    // =========================================================================
    // Test 3a (#9): Honest Vulkan version, matching SKU cmdline & pm list features
    // =========================================================================
    const uint32_t expected_api = vk->api_version();
    REQUIRE(expected_api >= ((1u << 22) | (1u << 12))); // >= Vulkan 1.1
    REQUIRE(expected_api <= ((1u << 22) | (3u << 12))); // <= Vulkan 1.3 (per-UID VkDevicePool)
    const std::string expected_sku(qiv::gfx::gfx_sku_for(true, expected_api));
    REQUIRE((expected_sku == "vk13" || expected_sku == "vk12" || expected_sku == "vk11"));

    const std::string proc_cmdline = trim_str(adb_shell(L"cat /proc/cmdline", 8000u).output);
    const std::string sku_prop = trim_str(adb_shell(L"getprop ro.boot.product.vendor.sku", 5000u).output);
    const std::string pm_features = adb_shell(L"pm list features", 10000u).output;
    INFO("expected_api=" << expected_api << " expected_sku=" << expected_sku
         << " sku_prop=" << sku_prop << " cmdline=" << proc_cmdline);
    REQUIRE(proc_cmdline.find("androidboot.product.vendor.sku=" + expected_sku) != std::string::npos);
    REQUIRE(sku_prop == expected_sku);
    // PackageManagerShellCommand prints "=N" only when fi.version > 0; exact-line match
    // on level/compute proves both are declared at version 0 (not level=1).
    REQUIRE(has_exact_line(
        pm_features, "feature:android.hardware.vulkan.version=" + std::to_string(expected_api)));
    REQUIRE(has_exact_line(pm_features, "feature:android.hardware.vulkan.level"));
    REQUIRE(has_exact_line(pm_features, "feature:android.hardware.vulkan.compute"));

    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_vk_ver = adb_shell(
        L"am start -W -n com.qivplayer.vktestapk/android.app.NativeActivity", 20000u);
    INFO("start_vk_ver=" << start_vk_ver.output);
    REQUIRE(start_vk_ver.exit_code == 0u);

    std::string vk_ver_log;
    std::string vk_icd_line;
    for (int i = 0; i < 40; ++i) {
        vk_ver_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
        vk_icd_line = find_last_line_containing(vk_ver_log, "QIV_VK_TEST_ICD_OK");
        if (!vk_icd_line.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("vk_ver_log=" << log_tail(vk_ver_log));
    REQUIRE_FALSE(vk_icd_line.empty());
    const auto apk_api_raw = parse_kv_int(vk_icd_line, "api_raw");
    const auto apk_etc2 = parse_kv_int(vk_icd_line, "etc2");
    const auto apk_astc = parse_kv_int(vk_icd_line, "astc");
    const uint32_t exp_major = (expected_api >> 22) & 0x7Fu;
    const uint32_t exp_minor = (expected_api >> 12) & 0x3FFu;
    const std::string exp_api_str = "api=" + std::to_string(exp_major) + "." + std::to_string(exp_minor);
    REQUIRE(apk_api_raw == static_cast<int64_t>(expected_api));
    REQUIRE(vk_icd_line.find(exp_api_str) != std::string::npos);
    REQUIRE(vk_icd_line.find("device=QivPlayer Virtual Vulkan GPU") != std::string::npos);
    REQUIRE(apk_etc2 == 1);
    REQUIRE(apk_astc == 1);
    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    // =========================================================================
    // Test 4 (#6): Shared-queue timeline stall guard (distinct UIDs)
    // App A measures baseline Vulkan submit rate; App B parks an unsignaled
    // timeline wait (value 99) and never signals; App A re-measures while App B
    // stays parked and confirms submit rate is unchanged and max latency < 250 ms.
    // =========================================================================
    auto run_app_a_submit_rate = [&](std::string& out_line) -> bool {
        (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
        (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
        const auto start_a = adb_shell(
            L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity "
            L"--es probe_mode vk_submit_rate --ei submit_count 60",
            25000u);
        if (start_a.exit_code != 0u) {
            out_line = "am_start_failed:" + start_a.output;
            return false;
        }
        for (int i = 0; i < 40; ++i) {
            const std::string lg = run_proc(
                adb_exe, L"-s " + serial_id + L" logcat -d -s QivTestApk:V", 8000u).output;
            out_line = find_last_line_containing(lg, "QIV_TEST_VK_SUBMIT_RATE");
            if (!out_line.empty()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return false;
    };

    std::string base_rate_line;
    REQUIRE(run_app_a_submit_rate(base_rate_line));
    INFO("base_rate_line=" << base_rate_line);
    const auto uid_a_opt = parse_kv_int(base_rate_line, "uid");
    const auto base_submits_opt = parse_kv_int(base_rate_line, "submits");
    const auto base_rate_opt = parse_kv_int(base_rate_line, "rate_hz");
    const auto base_max_opt = parse_kv_int(base_rate_line, "max_ms");
    const auto base_err_opt = parse_kv_int(base_rate_line, "errors");
    REQUIRE(uid_a_opt.has_value());
    REQUIRE(*uid_a_opt >= 10000);
    const uint32_t uid_a = static_cast<uint32_t>(*uid_a_opt);
    REQUIRE(base_submits_opt == 60);
    REQUIRE(base_err_opt == 0);
    REQUIRE(base_rate_opt.has_value());
    REQUIRE(*base_rate_opt >= 20);
    REQUIRE(base_max_opt.has_value());
    REQUIRE(*base_max_opt < 250);

    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_a, std::chrono::seconds(8)));

    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_b_park = adb_shell(
        L"am start -n com.qivplayer.vktestapk/android.app.NativeActivity "
        L"--es probe_mode vk_timeline_park --ei hold_ms 30000",
        20000u);
    INFO("start_b_park=" << start_b_park.output);
    REQUIRE(start_b_park.exit_code == 0u);

    std::string park_log;
    std::string park_line;
    for (int i = 0; i < 40; ++i) {
        park_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
        park_line = find_last_line_containing(park_log, "QIV_VK_TIMELINE_PARKED");
        if (!park_line.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("park_log=" << log_tail(park_log));
    REQUIRE_FALSE(park_line.empty());
    const auto uid_b_opt = parse_kv_int(park_line, "uid");
    const auto park_rc_opt = parse_kv_int(park_line, "submit_rc");
    const auto park_val_opt = parse_kv_int(park_line, "wait_val");
    REQUIRE(uid_b_opt.has_value());
    REQUIRE(*uid_b_opt >= 10000);
    const uint32_t uid_b = static_cast<uint32_t>(*uid_b_opt);
    REQUIRE(uid_b != uid_a);
    REQUIRE(park_rc_opt == 0);
    REQUIRE(park_val_opt == 99);
    REQUIRE(devices->asg_device()->uid_context_count(uid_b) >= 1u);

    std::string parked_rate_line;
    REQUIRE(run_app_a_submit_rate(parked_rate_line));
    const uint32_t uid_b_ctx_after_rate = devices->asg_device()->uid_context_count(uid_b);
    INFO("parked_rate_line=" << parked_rate_line << " uid_b_ctx=" << uid_b_ctx_after_rate);
    const auto parked_submits_opt = parse_kv_int(parked_rate_line, "submits");
    const auto parked_rate_opt = parse_kv_int(parked_rate_line, "rate_hz");
    const auto parked_max_opt = parse_kv_int(parked_rate_line, "max_ms");
    const auto parked_err_opt = parse_kv_int(parked_rate_line, "errors");
    REQUIRE(uid_b_ctx_after_rate >= 1u);
    REQUIRE(parked_submits_opt == 60);
    REQUIRE(parked_err_opt == 0);
    REQUIRE(parked_max_opt.has_value());
    REQUIRE(*parked_max_opt < 250);
    REQUIRE(parked_rate_opt.has_value());
    REQUIRE(*parked_rate_opt >= std::max<int64_t>(1, *base_rate_opt / 2));

    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_b, std::chrono::seconds(8)));
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_a, std::chrono::seconds(8)));
    REQUIRE(vk->protocol_violation_count() == 0ULL);
    REQUIRE(vk->validation_error_count() == 0ULL);

    // =========================================================================
    // Test 2 (#14): 2-second Vulkan copy stall through S2.7 config hook
    // Client 1 (QivVk3DTestApk) renders Vulkan swapchain frames underneath;
    // Client 2 (QivTestApk/.TranslucentNativeActivity) alpha-composites on top.
    // Stall Client 1's Vulkan->ColorBuffer copy for 2,200 ms (> 2,000 ms release
    // timeout) and prove compositor frames keep rising steadily and Client 2's
    // frame interval stays inside budget while the stalled ticket settles Failed.
    // =========================================================================
    (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);

    const auto start_vk3d = adb_shell(
        L"am start -W -n com.qivplayer.vk3dtest/android.app.NativeActivity", 25000u);
    INFO("start_vk3d=" << start_vk3d.output);
    REQUIRE(start_vk3d.exit_code == 0u);

    std::string vk3d_log;
    for (int i = 0; i < 80; ++i) {
        vk3d_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVk3DTest:V", 8000u).output;
        if (vk3d_log.find("QIV_VK3D_READY") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("vk3d_log=" << log_tail(vk3d_log));
    REQUIRE(vk3d_log.find("QIV_VK3D_READY") != std::string::npos);

    const auto start_trans = adb_shell(
        L"am start -W -n com.qivplayer.testapk/.TranslucentNativeActivity "
        L"--es probe_mode draw_loop_translucent",
        25000u);
    INFO("start_trans=" << start_trans.output);
    REQUIRE(start_trans.exit_code == 0u);

    int64_t pre_stall_frames = 0;
    {
        std::string trans_log;
        std::string stats_line;
        for (int i = 0; i < 60; ++i) {
            trans_log = run_proc(
                adb_exe, L"-s " + serial_id + L" logcat -d -s QivTestApk:V", 8000u).output;
            stats_line = find_last_line_containing(trans_log, "QIV_TEST_APK_LOOP_STATS");
            if (!stats_line.empty()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        INFO("pre_stall_trans_log=" << log_tail(trans_log));
        REQUIRE_FALSE(stats_line.empty());
        const auto f_opt = parse_kv_int(stats_line, "frames");
        REQUIRE(f_opt.has_value());
        pre_stall_frames = *f_opt;
    }

    // Arm the one-shot 2,200 ms copy stall hook and sample presenter frames throughout the stall.
    stall_state.armed.store(true, std::memory_order_release);
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (!stall_state.entered.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    REQUIRE(stall_state.entered.load(std::memory_order_acquire));

    std::vector<uint64_t> stall_frame_samples;
    stall_frame_samples.push_back(presenter.presented_frame_count());
    bool saw_pending_during_stall = false;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (!stall_state.finished.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < dl) {
            const uint32_t cur_cb = stall_state.stalled_cb_id.load(std::memory_order_acquire);
            if (cur_cb != 0u &&
                angle->color_buffer_vk_copy_state(cur_cb) == qiv::gfx::VkCopyState::Pending) {
                saw_pending_during_stall = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            stall_frame_samples.push_back(presenter.presented_frame_count());
        }
    }
    REQUIRE(stall_state.finished.load(std::memory_order_acquire));
    REQUIRE(stall_state.stall_hits.load(std::memory_order_acquire) == 1ULL);
    const int64_t stall_ms = stall_state.stall_elapsed_ms.load(std::memory_order_acquire);
    const uint32_t stalled_cb = stall_state.stalled_cb_id.load(std::memory_order_acquire);
    const uint64_t frames_during_stall =
        stall_state.frames_at_exit.load(std::memory_order_acquire) -
        stall_state.frames_at_enter.load(std::memory_order_acquire);
    size_t frozen_500ms_windows = 0u;
    for (size_t i = 2u; i < stall_frame_samples.size(); ++i) {
        if (stall_frame_samples[i] <= stall_frame_samples[i - 2u]) {
            ++frozen_500ms_windows;
        }
    }
    const auto stalled_cb_state = angle->color_buffer_vk_copy_state(stalled_cb);
    INFO("stall_ms=" << stall_ms << " stalled_cb=" << stalled_cb
         << " frames_during_stall=" << frames_during_stall
         << " samples=" << stall_frame_samples.size()
         << " frozen_500ms_windows=" << frozen_500ms_windows
         << " saw_pending=" << (saw_pending_during_stall ? 1 : 0)
         << " cb_state=" << static_cast<unsigned>(stalled_cb_state));
    REQUIRE(stall_ms >= 2000);
    REQUIRE(stalled_cb != 0u);
    REQUIRE(saw_pending_during_stall);
    REQUIRE(frames_during_stall >= 30ULL);
    REQUIRE(frozen_500ms_windows == 0u);
    REQUIRE(stalled_cb_state != qiv::gfx::VkCopyState::Pending);

    // Allow the final 15-frame window from Client 2 during the stall to flush to logcat.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const std::string post_stall_log = run_proc(
        adb_exe, L"-s " + serial_id + L" logcat -d -s QivTestApk:V", 8000u).output;
    size_t post_stall_windows = 0u;
    int64_t worst_stall_max_ms = 0;
    int64_t worst_stall_avg_ms = 0;
    int64_t post_stall_last_frame = pre_stall_frames;
    {
        size_t pos = 0u;
        while (pos < post_stall_log.size()) {
            size_t nl = post_stall_log.find('\n', pos);
            if (nl == std::string::npos) {
                nl = post_stall_log.size();
            }
            const std::string_view line(post_stall_log.data() + pos, nl - pos);
            pos = nl + 1u;
            if (line.find("QIV_TEST_APK_LOOP_STATS") == std::string_view::npos) {
                continue;
            }
            const auto f_opt = parse_kv_int(line, "frames");
            const auto max_opt = parse_kv_int(line, "max_ms");
            const auto avg_opt = parse_kv_int(line, "avg_ms");
            if (f_opt.has_value() && *f_opt > pre_stall_frames &&
                max_opt.has_value() && avg_opt.has_value()) {
                ++post_stall_windows;
                post_stall_last_frame = std::max(post_stall_last_frame, *f_opt);
                worst_stall_max_ms = std::max(worst_stall_max_ms, *max_opt);
                worst_stall_avg_ms = std::max(worst_stall_avg_ms, *avg_opt);
            }
        }
    }
    INFO("post_stall_windows=" << post_stall_windows
         << " frames_adv=" << (post_stall_last_frame - pre_stall_frames)
         << " worst_max_ms=" << worst_stall_max_ms
         << " worst_avg_ms=" << worst_stall_avg_ms
         << " log_tail=" << log_tail(post_stall_log));
    REQUIRE(post_stall_windows >= 2u);
    REQUIRE(post_stall_last_frame >= pre_stall_frames + 30);
    REQUIRE(worst_stall_max_ms < 200);
    REQUIRE(worst_stall_avg_ms <= 50);

    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.vk3dtest", 8000u);
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_a, std::chrono::seconds(8)));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // =========================================================================
    // Test 1 (#6): 60-second hostile Vulkan submit-and-destroy loop
    // App B submits batches of 4 buffer fill+copy CBs and immediately destroys
    // buffers, memory, fences, and command buffers without waiting for 60 s.
    // Meanwhile App A keeps presenting frames continuously in the foreground.
    // =========================================================================
    const uint64_t vk_viol_before_t1 = vk->protocol_violation_count();
    const uint64_t vk_submits_before_t1 = vk->vk_submissions_count();
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);

    const auto start_b_hostile = adb_shell(
        L"am start -n com.qivplayer.vktestapk/android.app.NativeActivity "
        L"--es probe_mode vk_hostile_lifetimes --ei duration_ms 60000",
        20000u);
    INFO("start_b_hostile=" << start_b_hostile.output);
    REQUIRE(start_b_hostile.exit_code == 0u);

    {
        std::string h_log;
        for (int i = 0; i < 60; ++i) {
            h_log = run_proc(
                adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
            if (h_log.find("QIV_VK_HOSTILE_STARTED") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        INFO("hostile_start_log=" << log_tail(h_log));
        REQUIRE(h_log.find("QIV_VK_HOSTILE_STARTED") != std::string::npos);
    }

    const auto start_a_hostile = adb_shell(
        L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity --es probe_mode draw_loop",
        25000u);
    INFO("start_a_hostile=" << start_a_hostile.output);
    REQUIRE(start_a_hostile.exit_code == 0u);

    {
        std::string a_log;
        for (int i = 0; i < 40; ++i) {
            a_log = run_proc(
                adb_exe, L"-s " + serial_id + L" logcat -d -s QivTestApk:V", 8000u).output;
            if (a_log.find("QIV_TEST_APK_READY") != std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        INFO("a_hostile_log=" << log_tail(a_log));
        REQUIRE(a_log.find("QIV_TEST_APK_READY") != std::string::npos);
    }

    const uint64_t t1_frames_start = presenter.presented_frame_count();
    std::string hostile_log;
    std::string hostile_done_line;
    {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(95);
        while (std::chrono::steady_clock::now() < dl) {
            hostile_log = run_proc(
                adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
            hostile_done_line = find_last_line_containing(hostile_log, "QIV_VK_HOSTILE_DONE");
            if (!hostile_done_line.empty()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    const uint64_t t1_frames_delta = presenter.presented_frame_count() - t1_frames_start;
    INFO("hostile_done_line=" << hostile_done_line
         << " t1_frames_delta=" << t1_frames_delta
         << " hostile_log_tail=" << log_tail(hostile_log));
    REQUIRE_FALSE(hostile_done_line.empty());

    const auto hostile_iters_opt = parse_kv_int(hostile_done_line, "iters");
    const auto hostile_elapsed_opt = parse_kv_int(hostile_done_line, "elapsed_ms");
    const auto hostile_errors_opt = parse_kv_int(hostile_done_line, "errors");
    REQUIRE(hostile_iters_opt.has_value());
    REQUIRE(*hostile_iters_opt >= 100);
    REQUIRE(hostile_elapsed_opt.has_value());
    REQUIRE(*hostile_elapsed_opt >= 59000);
    REQUIRE(hostile_errors_opt == 0);
    REQUIRE(t1_frames_delta >= 200ULL);
    REQUIRE(vk->vk_submissions_count() >=
            vk_submits_before_t1 + static_cast<uint64_t>(*hostile_iters_opt));
    REQUIRE(vk->protocol_violation_count() == vk_viol_before_t1);
    REQUIRE(vk->validation_error_count() == 0ULL);

    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_b, std::chrono::seconds(8)));
    REQUIRE(wait_for_uid_contexts_zero(*devices->asg_device(), uid_a, std::chrono::seconds(8)));

    // =========================================================================
    // Project Invariants: 0 QivPlayer AVCs, idle CPU < 1.0%, 0 HLT, 0 readbacks,
    // clean stop < 1000 ms, 0 leaked Vulkan handles.
    // =========================================================================
    (void)adb_shell(L"input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(2));

    const std::string avcs_final = query_qiv_avcs();
    INFO("avcs_final=" << avcs_final);
    REQUIRE(count_nonempty_lines(avcs_final) == 0u);

    const double idle_cpu = measure_settled_idle_cpu_pct();
    const uint64_t total_hlt = vm->aggregate_exit_stats().halt_exits;
    const uint64_t vk_readbacks = vk->cpu_readback_count();
    const uint64_t angle_readbacks = angle->cpu_readback_count();

    INFO("idle_cpu_pct=" << idle_cpu << " hlt=" << total_hlt
         << " readbacks=" << vk_readbacks << "/" << angle_readbacks);
    REQUIRE(idle_cpu < 1.0);
    REQUIRE(total_hlt == 0u);
    REQUIRE(vk_readbacks == 0ULL);
    REQUIRE(angle_readbacks == 0ULL);

    (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    vk->set_asg_device(nullptr);
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("w2_vk_gate_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);
    vk->shutdown();
    const uint32_t leaked_handles = vk->live_vk_handle_count();
    REQUIRE(leaked_handles == 0u);

    std::printf(
        "[Phase 7A.5 W2 Vulkan Gate] api=%u (%s) t4_rate=%lld->%lldHz(max=%lldms) "
        "t2_stall=%lldms(frames=%llu,max=%lldms,avg=%lldms) "
        "t1_hostile=%llditers/%lldms(frames=%llu) idle_cpu=%.3f%% hlt=%llu "
        "readbacks=%llu/%llu stop_ms=%.1f leaked_vk=%u avcs=0\n",
        expected_api,
        expected_sku.c_str(),
        static_cast<long long>(*base_rate_opt),
        static_cast<long long>(*parked_rate_opt),
        static_cast<long long>(*parked_max_opt),
        static_cast<long long>(stall_ms),
        static_cast<unsigned long long>(frames_during_stall),
        static_cast<long long>(worst_stall_max_ms),
        static_cast<long long>(worst_stall_avg_ms),
        static_cast<long long>(*hostile_iters_opt),
        static_cast<long long>(*hostile_elapsed_opt),
        static_cast<unsigned long long>(t1_frames_delta),
        idle_cpu,
        static_cast<unsigned long long>(total_hlt),
        static_cast<unsigned long long>(vk_readbacks),
        static_cast<unsigned long long>(angle_readbacks),
        stop_ms,
        leaked_handles);
}

TEST_CASE(
    "Phase 7A.5 W2 Gate Test 3b (Vulkan off): ANGLE SKU exposes zero Vulkan features and zero ICD devices",
    "[phase7a5][hw][vulkan]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    constexpr uint16_t kAdbPort = 15715u;
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images or adb.exe not present; rebuild image via build_aosp16.sh");
        }
        FAIL("Missing required W2 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    TempDir tmp("qiv_phase7a5_w2_angle_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7A.5 W2 ANGLE-Only Hardware Gate";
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

    VmTeardownGuard teardown_guard{vm.get(), nullptr, devices.get(), adb_exe, serial_id, true};

    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_W2A_BC", adb_exe, serial_id, std::chrono::seconds(120));
    REQUIRE(boot_completed);
    REQUIRE(devices->asg_device()->is_guest_ready());
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);
    REQUIRE(angle->cpu_readback_count() == 0ULL);

    std::string adb_diag;
    bool is_user_build = false;
    const bool adb_ready = connect_adb_and_root(adb_exe, serial_id, adb_diag, &is_user_build);
    if (is_user_build) {
        SKIP("not run: needs root on user image");
    }
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_ready);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");

    const std::string proc_cmdline = trim_str(adb_shell(L"cat /proc/cmdline", 8000u).output);
    const std::string sku_prop = trim_str(adb_shell(L"getprop ro.boot.product.vendor.sku", 5000u).output);
    const std::string vk_features = trim_str(
        adb_shell(L"pm list features | grep -i vulkan || true", 10000u).output);
    INFO("cmdline=" << proc_cmdline << " sku_prop=" << sku_prop << " vk_features=" << vk_features);
    REQUIRE(proc_cmdline.find("androidboot.product.vendor.sku=angle") != std::string::npos);
    REQUIRE(sku_prop == "angle");
    REQUIRE(count_nonempty_lines(vk_features) == 0u);

    // Confirm the Vulkan ICD reports 0 physical devices when host Vulkan is disabled (S2.8).
    (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_vk = adb_shell(
        L"am start -W -n com.qivplayer.vktestapk/android.app.NativeActivity", 20000u);
    INFO("start_vk_angle=" << start_vk.output);
    REQUIRE(start_vk.exit_code == 0u);

    std::string vk_log;
    for (int i = 0; i < 40; ++i) {
        vk_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivVkTestApk:V", 8000u).output;
        if (vk_log.find("QIV_VK_TEST_READY") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("vk_log_angle=" << log_tail(vk_log));
    REQUIRE(vk_log.find("QIV_VK_TEST_READY vk_icd=0") != std::string::npos);
    REQUIRE(vk_log.find("QIV_VK_TEST_ICD_OK") == std::string::npos);
    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 8000u);

    const std::string avcs = trim_str(adb_shell(
        L"dmesg | grep 'avc: denied' | grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
        10000u).output);
    INFO("avcs_angle=" << avcs);
    REQUIRE(count_nonempty_lines(avcs) == 0u);
    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("w2_angle_gate_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);

    std::printf(
        "[Phase 7A.5 W2 ANGLE-Only Gate] sku=angle vk_features=0 vk_icd=0 readbacks=0 hlt=0 "
        "stop_ms=%.1f avcs=0\n",
        stop_ms);
}

TEST_CASE(
    "Phase 7A.5 W3 S3.1: /dev/qiv_audio denies raw app open with EACCES while AAudio reaches host",
    "[phase7a5][hw][audio]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const auto arm64_apk = find_test_apk_path(stage_dir, "qiv_arm64_game_apk.apk");
    const auto test_apk = find_test_apk_path(stage_dir, "qiv_test_apk.apk");
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    constexpr uint16_t kAdbPort = 15716u;
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty() || !std::filesystem::exists(arm64_apk)) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images, qiv_arm64_game_apk.apk, or adb.exe not present");
        }
        FAIL("Missing required W3 S3.1 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    TempDir tmp("qiv_phase7a5_w3_audio_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7A.5 W3 Audio Lockdown Gate";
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

    VmTeardownGuard teardown_guard{vm.get(), nullptr, devices.get(), adb_exe, serial_id, true};

    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_W3A_BC", adb_exe, serial_id, std::chrono::seconds(120));
    REQUIRE(boot_completed);
    REQUIRE(devices->audio_device() != nullptr);
    REQUIRE(devices->audio_device()->is_guest_ready());

    std::string adb_diag;
    const bool adb_shell_ok = connect_adb_shell(adb_exe, serial_id, adb_diag);
    INFO("adb_diag=" << adb_diag);
    REQUIRE(adb_shell_ok);

    auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + cmd, timeout_ms);
    };

    const std::string build_type = trim_str(adb_shell(L"getprop ro.build.type", 5000u).output);
    const bool have_root = (build_type != "user") && connect_adb_and_root(adb_exe, serial_id, adb_diag);
    if (build_type != "user") {
        INFO("adb_root_diag=" << adb_diag);
        REQUIRE(have_root);
    }

    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(trim_str(adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");

    size_t audio_avcs_before = 0u;
    if (have_root) {
        const std::string dev_stat = trim_str(
            adb_shell(L"stat -c '%a %U %G' /dev/qiv_audio", 5000u).output);
        INFO("dev_qiv_audio_stat=" << dev_stat);
        REQUIRE(dev_stat == "660 audioserver audio");

        const std::string pre_audio_avcs = trim_str(
            adb_shell(L"dmesg | grep 'avc: denied' | grep 'qiv_audio_device' || true", 10000u).output);
        audio_avcs_before = count_nonempty_lines(pre_audio_avcs);
        REQUIRE(audio_avcs_before == 0u);
    }

    // Ensure QivTestApk is installed (it is omitted from `user` images via PRODUCT_PACKAGES_DEBUG).
    const std::string test_pkg_path = trim_str(adb_shell(L"pm path com.qivplayer.testapk", 8000u).output);
    if (test_pkg_path.find("package:") == std::string::npos) {
        REQUIRE(std::filesystem::exists(test_apk));
        const auto inst_test = run_proc(
            adb_exe, L"-s " + serial_id + L" install -r \"" + test_apk.wstring() + L"\"", 25000u);
        INFO("install_qiv_test_apk=" << inst_test.output);
        REQUIRE(inst_test.exit_code == 0u);
        REQUIRE(inst_test.output.find("Success") != std::string::npos);
    }

    // 1. Negative test: app open("/dev/qiv_audio", O_WRONLY) must fail with EACCES (13).
    (void)adb_shell(L"input keyevent 224; wm dismiss-keyguard", 8000u);
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_probe = adb_shell(
        L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity "
        L"--es probe_mode audio_raw_denied",
        20000u);
    INFO("start_audio_raw_probe=" << start_probe.output);
    REQUIRE(start_probe.exit_code == 0u);

    std::string probe_log;
    for (int i = 0; i < 40; ++i) {
        probe_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivTestApk:V", 8000u).output;
        if (probe_log.find("QIV_PROBE_AUDIO_RAW ") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    const std::string probe_line = find_last_line_containing(probe_log, "QIV_PROBE_AUDIO_RAW ");
    INFO("audio_raw_probe_line=" << probe_line);
    REQUIRE_FALSE(probe_line.empty());
    const auto fd_opt = parse_kv_int(probe_line, "fd");
    const auto errno_opt = parse_kv_int(probe_line, "errno");
    REQUIRE(fd_opt.has_value());
    REQUIRE(errno_opt.has_value());
    REQUIRE(*fd_opt == -1);
    REQUIRE(*errno_opt == 13); // EACCES
    (void)adb_shell(L"am force-stop com.qivplayer.testapk", 8000u);

    size_t audio_avc_delta = 0u;
    if (have_root) {
        const std::string post_audio_avcs = trim_str(
            adb_shell(L"dmesg | grep 'avc: denied' | grep 'qiv_audio_device' || true", 10000u).output);
        const size_t audio_avcs_after = count_nonempty_lines(post_audio_avcs);
        audio_avc_delta = (audio_avcs_after >= audio_avcs_before)
                              ? (audio_avcs_after - audio_avcs_before)
                              : 0u;
        INFO("post_audio_avcs=" << post_audio_avcs << " delta=" << audio_avc_delta);
        // DAC 0660 runs before SELinux in the Linux VFS, so delta is 0 (DAC only) or 1 (intentional AVC).
        REQUIRE(audio_avc_delta <= 1u);
    }

    // 2. Positive test: arm64 app audio routed via AAudio/AudioFlinger still reaches host QivAudioDevice.
    const auto inst_arm = run_proc(
        adb_exe, L"-s " + serial_id + L" install -r \"" + arm64_apk.wstring() + L"\"", 25000u);
    INFO("install_arm64=" << inst_arm.output);
    REQUIRE(inst_arm.exit_code == 0u);
    REQUIRE(inst_arm.output.find("Success") != std::string::npos);

    const uint64_t frames_before = devices->audio_device()->frames_played();
    (void)run_proc(adb_exe, L"-s " + serial_id + L" logcat -c", 5000u);
    const auto start_arm = adb_shell(
        L"am start -W -n com.qivplayer.arm64game/android.app.NativeActivity", 20000u);
    INFO("start_arm64=" << start_arm.output);
    REQUIRE(start_arm.exit_code == 0u);

    std::string arm_log;
    for (int i = 0; i < 40; ++i) {
        arm_log = run_proc(
            adb_exe, L"-s " + serial_id + L" logcat -d -s QivArm64Game:V", 8000u).output;
        if (arm_log.find("QIV_ARM64_AUDIO_BYTES=") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    INFO("arm64_audio_log=" << log_tail(arm_log));
    REQUIRE(arm_log.find("QIV_ARM64_AUDIO_BYTES=9600") != std::string::npos);

    uint64_t frames_after = frames_before;
    for (int i = 0; i < 30; ++i) {
        frames_after = devices->audio_device()->frames_played();
        if (frames_after > frames_before) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    INFO("frames_before=" << frames_before << " frames_after=" << frames_after);
    REQUIRE(frames_after > frames_before);
    (void)adb_shell(L"am force-stop com.qivplayer.arm64game", 8000u);

    if (have_root) {
        const std::string other_avcs = trim_str(adb_shell(
            L"dmesg | grep 'avc: denied' | grep -v 'qiv_audio_device' | "
            L"grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
        INFO("other_avcs=" << other_avcs);
        REQUIRE(count_nonempty_lines(other_avcs) == 0u);
    }

    REQUIRE(angle->cpu_readback_count() == 0ULL);
    REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

    (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
    const auto stop_t0 = std::chrono::steady_clock::now();
    teardown_guard.active = false;
    vm->request_stop();
    vm->join();
    devices->stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - stop_t0)
                               .count();
    INFO("w3_audio_gate_stop_ms=" << stop_ms);
    REQUIRE(stop_ms < 1000.0);
    REQUIRE(devices->asg_device()->active_context_count() == 0u);

    std::printf(
        "[Phase 7A.5 W3 S3.1 Audio Gate] build_type=%s raw_fd=%lld raw_errno=%lld "
        "audio_avc_delta=%zu frames_delta=%llu readbacks=0 hlt=0 stop_ms=%.1f\n",
        build_type.c_str(),
        static_cast<long long>(*fd_opt),
        static_cast<long long>(*errno_opt),
        audio_avc_delta,
        static_cast<unsigned long long>(frames_after - frames_before),
        stop_ms);
}

TEST_CASE(
    "Phase 7A.5 W3 S3.2: pm list features matches golden list per SKU with zero unbacked features",
    "[phase7a5][hw][features]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    auto load_golden_lines = [](const std::string& sku) -> std::vector<std::string> {
        const auto p = std::filesystem::path(QIV_SOURCE_DIR) / "guest" / "tests" / "golden" /
                       ("features_" + sku + ".txt");
        std::ifstream ifs(p, std::ios::binary);
        REQUIRE(ifs.good());
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(ifs, line)) {
            line = trim_str(std::move(line));
            if (!line.empty()) {
                lines.push_back(std::move(line));
            }
        }
        return lines;
    };

    auto parse_sorted_lines = [](const std::string& raw) -> std::vector<std::string> {
        std::vector<std::string> lines;
        size_t pos = 0u;
        while (pos < raw.size()) {
            size_t nl = raw.find('\n', pos);
            if (nl == std::string::npos) {
                nl = raw.size();
            }
            std::string line = trim_str(raw.substr(pos, nl - pos));
            if (!line.empty()) {
                lines.push_back(std::move(line));
            }
            pos = nl + 1u;
        }
        std::sort(lines.begin(), lines.end());
        return lines;
    };

    auto run_sku_feature_check = [&](bool enable_vk, uint16_t adb_port, const char* tag) {
        const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(adb_port);
        auto plan_res = qiv::app::build_android_launch_plan(
            stage_dir, bzimage, qiv::app::AndroidProfile::Low, adb_port);
        if (!plan_res.has_value() || adb_exe.empty()) {
            if (!strict_gate) {
                SKIP("Staged AOSP 16 images or adb.exe not present");
            }
            FAIL("Missing required W3 S3.2 staged artifacts under " + stage_dir.string());
        }
        const auto& plan = *plan_res;

        const std::string tmp_prefix = std::string("qiv_phase7a5_w3_feat_") + tag;
        TempDir tmp(tmp_prefix.c_str());
        const auto temp_userdata = tmp.path / "userdata.ext4.img";
        const auto temp_angle_cache = tmp.path / "angle_shader_cache";
        {
            std::error_code ec;
            REQUIRE(std::filesystem::copy_file(
                plan.userdata_img, temp_userdata,
                std::filesystem::copy_options::overwrite_existing, ec));
        }

        qiv::shell::WindowConfig wcfg{};
        wcfg.title = L"QivPlayer Phase 7A.5 W3 Feature Golden Gate";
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

        std::unique_ptr<qiv::gfx::VulkanBackend> vk;
        uint32_t backed_vk_api = 0u;
        if (enable_vk) {
            const auto temp_vk_cache = tmp.path / "vk_shader_cache";
            auto vk_res = qiv::gfx::VulkanBackend::create(
                sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, temp_vk_cache);
            REQUIRE(vk_res.has_value());
            vk = std::move(*vk_res);
            backed_vk_api = vk->api_version();
            REQUIRE(backed_vk_api >= qiv::gfx::kVkApiVersion1_1);
        }
        const std::string expected_sku(qiv::gfx::gfx_sku_for(enable_vk, backed_vk_api));

        std::mutex serial_mu;
        std::string serial_log;

        qiv::vmm::VmConfig vcfg{};
        vcfg.bzimage_path = plan.kernel_path;
        vcfg.initramfs_path = plan.ramdisk_path;
        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
        vcfg.cmdline = plan.cmdline;
        qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, enable_vk, backed_vk_api);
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
        dcfg.adb_port = adb_port;
        dcfg.enable_balloon = true;
        dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
        dcfg.enable_touch = true;
        dcfg.enable_audio = true;
        dcfg.audio_enable_wasapi = false;
        dcfg.enable_net = true;
        dcfg.asg_session_factory = (vk != nullptr)
                                       ? vk->create_session_factory(angle.get())
                                       : angle->create_session_factory();

        auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
        REQUIRE(ds_res.has_value());
        auto devices = std::move(*ds_res);
        if (vk != nullptr) {
            vk->set_asg_device(devices->asg_device());
        }

        devices->start();
        vm->start();

        VmTeardownGuard teardown_guard{vm.get(), vk.get(), devices.get(), adb_exe, serial_id, true};

        const bool boot_completed = wait_for_boot_completed_serial_or_adb(
            *vm, serial_mu, serial_log, "QIV_W3F_BC", adb_exe, serial_id, std::chrono::seconds(120));
        REQUIRE(boot_completed);

        std::string adb_diag;
        const bool adb_ok = connect_adb_shell(adb_exe, serial_id, adb_diag);
        INFO("adb_diag=" << adb_diag);
        REQUIRE(adb_ok);

        auto adb_shell = [&](const std::wstring& cmd, DWORD timeout_ms = 20000u) -> ProcOut {
            return run_proc(adb_exe, L"-s " + serial_id + L" shell " + cmd, timeout_ms);
        };

        REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        REQUIRE(trim_str(adb_shell(L"getprop ro.adb.secure", 5000u).output) == "1");
        REQUIRE(trim_str(adb_shell(L"getprop ro.boot.product.vendor.sku", 5000u).output) == expected_sku);

        // S3.4: shared world-writable /data/misc/berberis must not exist on W3 images.
        const auto shared_pcache_dir = adb_shell(L"ls -ld /data/misc/berberis 2>&1; echo RC=$?", 5000u);
        INFO("shared_berberis_dir=" << shared_pcache_dir.output);
        REQUIRE(shared_pcache_dir.output.find("RC=0") == std::string::npos);

        const std::string raw_features = adb_shell(L"pm list features", 15000u).output;
        const auto actual = parse_sorted_lines(raw_features);
        const auto golden = load_golden_lines(expected_sku);

        // Explicitly forbid unbacked features removed in S3.2:
        // - Phase 7B.2 backed location.gps with android.hardware.gnss-service.qiv + /dev/qiv_gnss ([phase7b][hw][gnss]).
        // - Phase 7B.3 backed audio.low_latency (PRIMARY|FAST 10 ms + FastMixer) and microphone
        //   (bidirectional /dev/qiv_audio WASAPI capture), verified by [phase7b][hw][audio_capture].
        // - Phase 7B.7 backed camera.autofocus with EmulatedRequestState::ProcessAF() + AIDL V3 ICameraProvider ([phase7b][hw][compat_7b7]).
        REQUIRE(raw_features.find("feature:android.hardware.location.gps") != std::string::npos);
        REQUIRE(raw_features.find("feature:android.hardware.audio.low_latency") != std::string::npos);
        REQUIRE(raw_features.find("feature:android.hardware.microphone") != std::string::npos);
        REQUIRE(raw_features.find("feature:android.hardware.camera.autofocus") != std::string::npos);
        static constexpr const char* kForbidden[] = {
            "feature:android.hardware.camera.flash",
            "feature:android.hardware.camera.concurrent",
            "feature:android.hardware.camera.capability.manual_sensor",
            "feature:android.hardware.bluetooth",
            "feature:android.hardware.bluetooth_le",
        };
        for (const char* bad : kForbidden) {
            INFO("sku=" << expected_sku << " forbidden=" << bad);
            REQUIRE(raw_features.find(bad) == std::string::npos);
        }

        INFO("sku=" << expected_sku << " actual_count=" << actual.size()
                    << " golden_count=" << golden.size());
        if (actual != golden) {
            std::string diff_msg;
            for (const auto& a : actual) {
                if (std::find(golden.begin(), golden.end(), a) == golden.end()) {
                    diff_msg += " +" + a + "\n";
                }
            }
            for (const auto& g : golden) {
                if (std::find(actual.begin(), actual.end(), g) == actual.end()) {
                    diff_msg += " -" + g + "\n";
                }
            }
            INFO("feature_diff=\n" << diff_msg);
        }
        REQUIRE(actual == golden);

        REQUIRE(angle->cpu_readback_count() == 0ULL);
        REQUIRE(vm->aggregate_exit_stats().halt_exits == 0u);

        (void)run_proc(adb_exe, L"disconnect " + serial_id, 4000u);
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
        if (vk != nullptr) {
            vk->shutdown();
            REQUIRE(vk->live_vk_handle_count() == 0u);
        }

        std::printf(
            "[Phase 7A.5 W3 S3.2 Features Gate] sku=%s features=%zu exact_golden=1 "
            "readbacks=0 hlt=0 stop_ms=%.1f\n",
            expected_sku.c_str(),
            actual.size(),
            stop_ms);
    };

    run_sku_feature_check(false, 15717u, "angle");
    run_sku_feature_check(true, 15718u, "vk");
}

namespace {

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
    WsaTestScope(const WsaTestScope&) = delete;
    WsaTestScope& operator=(const WsaTestScope&) = delete;
};

struct ScopedSocket {
    SOCKET s = INVALID_SOCKET;
    explicit ScopedSocket(SOCKET sock = INVALID_SOCKET) noexcept : s(sock) {}
    ~ScopedSocket() {
        if (s != INVALID_SOCKET) {
            closesocket(s);
        }
    }
    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;
};

// Probes 127.0.0.1 ports outside Windows's 49152-65535 dynamic WinNAT/Hyper-V exclusion range
// so private adb daemons do not collide with excludedportrange blocks.
uint16_t pick_free_private_adb_port(uint16_t start_port) {
    WsaTestScope wsa;
    if (!wsa.ok) {
        return 0u;
    }
    for (uint16_t offset = 0u; offset < 128u; ++offset) {
        const uint16_t candidate = static_cast<uint16_t>(start_port + offset);
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) {
            continue;
        }
        ScopedSocket guard(s);
        const BOOL exclusive = TRUE;
        (void)setsockopt(
            s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons(candidate);
        if (bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0 && listen(s, 1) == 0) {
            return candidate;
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

bool connect_private_adb_shell(
    const std::wstring& adb_exe,
    uint16_t server_port,
    const std::wstring& serial_id,
    std::string& out_diag,
    const QivAdbControlPage* ctrl = nullptr) {
    const std::wstring pfx = L"-P " + std::to_wstring(server_port) + L" ";
    (void)run_proc(adb_exe, pfx + L"start-server", 15000u);
    for (int attempt = 0; attempt < 10; ++attempt) {
        const auto d = run_proc(adb_exe, pfx + L"disconnect " + serial_id, 4000u);
        const auto c = run_proc(adb_exe, pfx + L"connect " + serial_id, 6000u);
        const auto devs = run_proc(adb_exe, pfx + L"devices -l", 4000u);
        const auto echo = run_proc(adb_exe, pfx + L"-s " + serial_id + L" shell echo QIV_W4_OK", 5000u);
        out_diag = "att=" + std::to_string(attempt) +
                   " disc_rc=" + std::to_string(d.exit_code) + " disc=[" + trim_str(d.output) + "]" +
                   " conn_rc=" + std::to_string(c.exit_code) + " conn=[" + trim_str(c.output) + "]" +
                   " devs=[" + trim_str(devs.output) + "]" +
                   " echo_rc=" + std::to_string(echo.exit_code) + " echo=[" + trim_str(echo.output) + "]";
        if (ctrl != nullptr) {
            out_diag += " hc=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->host_connected).load()) +
                        " hs=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->host_session_id).load()) +
                        " gr=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->guest_ready).load()) +
                        " ga=" + std::to_string(std::atomic_ref<const uint32_t>(ctrl->guest_session_ack).load());
        }
        if (echo.exit_code == 0u && echo.output.find("QIV_W4_OK") != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return false;
}

std::string format_ipv4_host_order(uint32_t ip) {
    char buf[32]{};
    std::snprintf(
        buf, sizeof(buf), "%u.%u.%u.%u",
        (ip >> 24) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 8) & 0xFFu, ip & 0xFFu);
    return std::string(buf);
}

bool send_all_raw(SOCKET sock, const void* data, size_t len) {
    const auto* p = static_cast<const char*>(data);
    size_t sent = 0u;
    while (sent < len) {
        const int n = send(sock, p + sent, static_cast<int>(len - sent), 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

TEST_CASE(
    "Phase 7A.5 W4 S4.8: Host LAN listener blocked, public address & DNS reachable, idle CPU clean",
    "[phase7a5][hw][net]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    constexpr uint16_t kAdbPort = 15719u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25419u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images or adb.exe not present");
        }
        FAIL("Missing required W4 S4.8 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Never mutate staged userdata.ext4.img or %LOCALAPPDATA%\QivPlayer\instances\*.
    TempDir tmp("qiv_phase7a5_w4_net_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7A.5 W4 Network Hardware Gate";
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
    VmTeardownGuard teardown_guard{vm.get(), nullptr, devices.get(), {}, {}, true};

    const bool boot_completed = wait_for_boot_completed_serial_or_adb(
        *vm, serial_mu, serial_log, "QIV_W4N_BC", adb_exe, serial_id,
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

    // Wait for wlan0 IPv4 + default route.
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

    // 1. Bind a real TCP listener on the Windows host's own non-loopback LAN IPv4 address
    //    and verify guest egress to it is blocked by HostAddressSet + CIDR egress policy (#18).
    WsaTestScope wsa;
    REQUIRE(wsa.ok);
    const auto host_ips = devices->net_device()->host_addresses().snapshot();
    uint32_t bound_lan_ip = 0u;
    uint16_t bound_lan_port = 0u;
    ScopedSocket lan_listener;
    for (const uint32_t ip : host_ips) {
        const uint8_t first = static_cast<uint8_t>((ip >> 24) & 0xFFu);
        const uint16_t first16 = static_cast<uint16_t>((ip >> 16) & 0xFFFFu);
        if (ip == 0u || first == 127u || first16 == 0xA9FEu) {
            continue;
        }
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) {
            continue;
        }
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(ip);
        sa.sin_port = 0u;
        if (bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0 && listen(s, 4) == 0) {
            sockaddr_in actual{};
            int len = sizeof(actual);
            if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
                u_long nb = 1u;
                (void)ioctlsocket(s, FIONBIO, &nb);
                bound_lan_ip = ip;
                bound_lan_port = ntohs(actual.sin_port);
                lan_listener.s = s;
                break;
            }
        }
        closesocket(s);
    }
    INFO("host_ip_count=" << host_ips.size() << " bound_lan_ip=" << format_ipv4_host_order(bound_lan_ip));
    REQUIRE(lan_listener.s != INVALID_SOCKET);
    REQUIRE(bound_lan_ip != 0u);
    REQUIRE(bound_lan_port != 0u);

    const std::string lan_ip_str = format_ipv4_host_order(bound_lan_ip);
    const std::wstring lan_ip_w(lan_ip_str.begin(), lan_ip_str.end());
    const uint64_t ssrf_before = devices->net_device()->dropped_ssrf_packets();
    const auto lan_probe = adb_shell(
        L"nc -w 2 " + lan_ip_w + L" " + std::to_wstring(bound_lan_port) + L" </dev/null 2>&1; echo NC_RC=$?",
        10000u);
    INFO("lan_probe=" << lan_probe.output);
    REQUIRE(lan_probe.output.find("NC_RC=0") == std::string::npos);

    SOCKET accepted = accept(lan_listener.s, nullptr, nullptr);
    const bool listener_saw_conn = (accepted != INVALID_SOCKET);
    if (accepted != INVALID_SOCKET) {
        closesocket(accepted);
    }
    REQUIRE_FALSE(listener_saw_conn);
    const uint64_t ssrf_after = devices->net_device()->dropped_ssrf_packets();
    INFO("ssrf_before=" << ssrf_before << " ssrf_after=" << ssrf_after);
    REQUIRE(ssrf_after > ssrf_before);

    // 2. Public test IPv4 address (1.1.1.1:80) is reachable from the guest.
    const auto pub_ip_res = adb_shell(
        L"(echo R0VUIC8gSFRUUC8xLjENCkhvc3Q6IDEuMS4xLjENClVzZXItQWdlbnQ6IFFpdlBsYXllclRlc3QvMS4wDQpDb25uZWN0aW9uOiBjbG9zZQ0KDQo= | base64 -d; sleep 8) | "
        L"nc 1.1.1.1 80 > /data/local/tmp/w4_ip.out 2>/data/local/tmp/w4_ip.err; "
        L"head -n 5 /data/local/tmp/w4_ip.out; cat /data/local/tmp/w4_ip.err; "
        L"rm -f /data/local/tmp/w4_ip.out /data/local/tmp/w4_ip.err",
        25000u);
    INFO("public_ip_http=" << pub_ip_res.output);
    REQUIRE(pub_ip_res.output.find("HTTP/1.") != std::string::npos);

    // 3. DNS resolution through host default-route resolver / fallback (D11) + reply matching (S4.3).
    const auto dns_http_res = adb_shell(
        L"(echo R0VUIC9fX2Rvd24/Ynl0ZXM9NjQgSFRUUC8xLjENCkhvc3Q6IHNwZWVkLmNsb3VkZmxhcmUuY29tDQpVc2VyLUFnZW50OiBRaXZQbGF5ZXJUZXN0LzEuMA0KQ29ubmVjdGlvbjogY2xvc2UNCg0K | base64 -d; sleep 8) | "
        L"nc speed.cloudflare.com 80 > /data/local/tmp/w4_dns.out 2>/data/local/tmp/w4_dns.err; "
        L"head -n 5 /data/local/tmp/w4_dns.out; cat /data/local/tmp/w4_dns.err; "
        L"rm -f /data/local/tmp/w4_dns.out /data/local/tmp/w4_dns.err",
        25000u);
    INFO("dns_cf_http=" << dns_http_res.output);
    REQUIRE(dns_http_res.output.find("HTTP/1.1 200") != std::string::npos);

    // 4. SELinux Enforcing + 0 QivPlayer AVCs (on root/dev builds) + idle CPU < 1.0%.
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    if (trim_str(adb_shell(L"getprop ro.build.type", 5000u).output) != "user") {
        (void)run_proc(adb_exe, adb_pfx + L"-s " + serial_id + L" root", 10000u);
        (void)connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag);
        const std::string avcs = trim_str(adb_shell(
            L"dmesg | grep 'avc: denied' | "
            L"grep -E 'qiv_|vendor_qiv_|berberis|hal_sensors|hal_camera|mediaswcodec|gpuservice|isolated_app|webview_zygote' || true",
            10000u).output);
        INFO("w4_net_avcs=" << avcs);
        REQUIRE(count_nonempty_lines(avcs) == 0u);
    }

    (void)run_proc(adb_exe, adb_pfx + L"disconnect " + serial_id, 4000u);
    const double idle_cpu_pct = measure_settled_idle_cpu_pct();
    INFO("w4_net_idle_cpu_pct=" << idle_cpu_pct);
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
        "[Phase 7A.5 W4 S4.8 Net Gate] host_lan=%s:%u blocked=1 ssrf_delta=%llu "
        "public_http=ok dns_http=200 idle_cpu=%.3f%% readbacks=0 hlt=0 stop_ms=%.1f\n",
        lan_ip_str.c_str(),
        static_cast<unsigned>(bound_lan_port),
        static_cast<unsigned long long>(ssrf_after - ssrf_before),
        idle_cpu_pct,
        stop_ms);
}

TEST_CASE(
    "Phase 7A.5 W4 S4.8: Unauthenticated ADB stream command is dropped and private adb connects cleanly",
    "[phase7a5][hw][adb]") {
    const auto stage_dir = find_stage_dir();
    const auto bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    const bool strict_gate = is_strict_w1_gate();

    constexpr uint16_t kAdbPort = 15720u;
    const uint16_t kPrivateAdbServerPort = pick_free_private_adb_port(25420u);
    REQUIRE(kPrivateAdbServerPort != 0u);
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(kAdbPort);
    const std::wstring adb_pfx = L"-P " + std::to_wstring(kPrivateAdbServerPort) + L" ";

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, qiv::app::AndroidProfile::Low, kAdbPort);
    if (!plan_res.has_value() || adb_exe.empty()) {
        if (!strict_gate) {
            SKIP("Staged AOSP 16 images or adb.exe not present");
        }
        FAIL("Missing required W4 S4.8 staged artifacts under " + stage_dir.string());
    }
    const auto& plan = *plan_res;

    // Never mutate staged userdata.ext4.img or %LOCALAPPDATA%\QivPlayer\instances\*.
    TempDir tmp("qiv_phase7a5_w4_adb_hw");
    const auto temp_userdata = tmp.path / "userdata.ext4.img";
    const auto temp_angle_cache = tmp.path / "angle_shader_cache";
    {
        std::error_code ec;
        REQUIRE(std::filesystem::copy_file(
            plan.userdata_img, temp_userdata,
            std::filesystem::copy_options::overwrite_existing, ec));
    }

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 7A.5 W4 ADB Hardware Gate";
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
    VmTeardownGuard teardown_guard{vm.get(), nullptr, devices.get(), {}, {}, true};

    // Wait for boot via serial only so the ADB slot stays uncontested before our raw socket attack.
    // On `user` builds (where serial console is disabled), wait for first presented frame + settle.
    bool boot_completed = false;
    const auto bc_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    int ticks = 0;
    while (std::chrono::steady_clock::now() < bc_deadline) {
        static constexpr char kProbe[] = "echo QIV_W4A_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(kProbe), sizeof(kProbe) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard lock(serial_mu);
            if (serial_log.find("QIV_W4A_BC=1") != std::string::npos) {
                boot_completed = true;
                break;
            }
        }
        ++ticks;
        if (ticks >= 40 && presenter.presented_frame_count() >= 5ULL) {
            boot_completed = true;
            break;
        }
    }
    REQUIRE(boot_completed);

    WsaTestScope wsa;
    REQUIRE(wsa.ok);

    auto connect_raw_adb = [&]() -> SOCKET {
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) {
            return INVALID_SOCKET;
        }
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons(kAdbPort);
        if (connect(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
            closesocket(s);
            return INVALID_SOCKET;
        }
        const DWORD tv = 2000u;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        return s;
    };

    // 1. Raw socket sends a stream command (OPEN) before guest CNXN handshake -> dropped immediately!
    {
        ScopedSocket atk(connect_raw_adb());
        REQUIRE(atk.s != INVALID_SOCKET);
        const std::vector<uint8_t> svc = {'s', 'h', 'e', 'l', 'l', ':', 'i', 'd', '\0'};
        uint32_t csum = 0u;
        for (uint8_t b : svc) {
            csum += b;
        }
        QivAdbMessageHeader open_hdr{};
        open_hdr.command = QIV_ADB_CMD_OPEN;
        open_hdr.arg0 = 1u;
        open_hdr.arg1 = 0u;
        open_hdr.data_length = static_cast<uint32_t>(svc.size());
        open_hdr.data_check = csum;
        open_hdr.magic = QIV_ADB_CMD_OPEN ^ 0xFFFFFFFFu;
        REQUIRE(send_all_raw(atk.s, &open_hdr, sizeof(open_hdr)));
        (void)send_all_raw(atk.s, svc.data(), svc.size());

        char eof_ch = 0;
        const int rc = recv(atk.s, &eof_ch, 1, 0);
        const int err = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
        INFO("unauth_open_rc=" << rc << " err=" << err);
        REQUIRE((rc == 0 || err == WSAECONNRESET || err == WSAECONNABORTED));
    }

    // 2. Unauthenticated squatter holds slot > 5 s grace -> displaced cleanly by private adb server!
    ScopedSocket squatter(connect_raw_adb());
    REQUIRE(squatter.s != INVALID_SOCKET);
    std::this_thread::sleep_for(std::chrono::milliseconds(5200));

    std::string adb_diag;
    const auto* adb_ctrl = reinterpret_cast<const QivAdbControlPage*>(devices->adb_bridge()->aux_host_ptr());
    const bool adb_ok = connect_private_adb_shell(adb_exe, kPrivateAdbServerPort, serial_id, adb_diag, adb_ctrl);
    INFO("private_adb_diag=" << adb_diag);
    REQUIRE(adb_ok);

    char sq_ch = 0;
    const int sq_rc = recv(squatter.s, &sq_ch, 1, 0);
    const int sq_err = (sq_rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    INFO("squatter_rc=" << sq_rc << " err=" << sq_err);
    REQUIRE((sq_rc == 0 || sq_err == WSAECONNRESET || sq_err == WSAECONNABORTED));

    const auto ok_cmd = run_proc(
        adb_exe, adb_pfx + L"-s " + serial_id + L" shell echo QIV_W4_ADB_VERIFIED", 8000u);
    INFO("private_adb_echo=" << ok_cmd.output);
    REQUIRE(ok_cmd.exit_code == 0u);
    REQUIRE(ok_cmd.output.find("QIV_W4_ADB_VERIFIED") != std::string::npos);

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
        "[Phase 7A.5 W4 S4.8 ADB Gate] unauth_open_dropped=1 squatter_displaced=1 "
        "private_adb=ok readbacks=0 hlt=0 stop_ms=%.1f\n",
        stop_ms);
}

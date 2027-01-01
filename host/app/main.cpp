// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/android_profile.hpp"
#include "app/apk_bundle.hpp"
#include "app/app_tab_bridge.hpp"
#include "app/boot_worker.hpp"
#include "app/cli_mode.hpp"
#include "app/device_presets.hpp"
#include "app/display_runtime.hpp"
#include "app/gms_installer.hpp"
#include "app/headless_runner.hpp"
#include "app/instance_ipc.hpp"
#include "app/instance_manager.hpp"
#include "app/map_geo_client.hpp"
#include "app/private_adb_supervisor.hpp"
#include "app/root_catalog.hpp"
#include "app/root_controller.hpp"
#include "app/root_workspace.hpp"
#include "app/ui_prefs.hpp"
#include "devices/device_set.hpp"
#include "devices/webcam_capture.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/interop_probe.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/video_codec_backend.hpp"
#include "gfx/vulkan_backend.hpp"
#include "gpu_worker/gpu_worker_supervisor.hpp"
#include "input/keymap_profile.hpp"
#include "input/raw_input_bridge.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/fluent_theme.hpp"
#include "shell/imgui_overlay.hpp"
#include "shell/map_picker.hpp"
#include "shell/screenshot.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"
#include "vmm/adb_key_cpio.hpp"
#include "vmm/boot_memory.hpp"
#include "vmm/linux_boot_loader.hpp"
#include "vmm/vm.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::optional<uint32_t> parse_u32_exact(std::string_view sv, uint32_t min_val, uint32_t max_val) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    uint32_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::nullopt;
    }
    if (val < min_val || val > max_val) {
        return std::nullopt;
    }
    return val;
}

double bytes_to_mib(uint64_t bytes) noexcept {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

// Creates a short-lived local D3D11 device bound to the swapchain's DXGI adapter LUID
// so off-thread interop probing never touches the UI thread's immediate ID3D11DeviceContext.
Microsoft::WRL::ComPtr<ID3D11Device> create_isolated_probe_d3d11_device(LUID adapter_luid) noexcept {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter1> matched;
    for (UINT i = 0u;; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> cand;
        if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (cand && SUCCEEDED(cand->GetDesc1(&desc)) &&
            desc.AdapterLuid.LowPart == adapter_luid.LowPart &&
            desc.AdapterLuid.HighPart == adapter_luid.HighPart) {
            matched = std::move(cand);
            break;
        }
    }
    if (!matched) {
        return nullptr;
    }
    constexpr D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    const HRESULT hr = D3D11CreateDevice(
        matched.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        kLevels,
        static_cast<UINT>(std::size(kLevels)),
        D3D11_SDK_VERSION,
        &dev,
        nullptr,
        nullptr);
    return SUCCEEDED(hr) ? dev : nullptr;
}

std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::wstring quote_win32_arg(const std::wstring& arg) {
    std::wstring out;
    out.push_back(L'"');
    size_t backslashes = 0u;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2u + 1u, L'\\');
            out.push_back(L'"');
            backslashes = 0u;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0u;
            out.push_back(ch);
        }
    }
    out.append(backslashes * 2u, L'\\');
    out.push_back(L'"');
    return out;
}

std::filesystem::path default_instances_root() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        return std::filesystem::path(buf) / "QivPlayer" / "instances";
    }
    return std::filesystem::current_path() / "build" / "instances";
}

std::filesystem::path resolve_gms_overlay_path(
    const std::filesystem::path& explicit_path,
    const std::filesystem::path& instances_root,
    const std::filesystem::path& android_dir = {}) {
    if (!explicit_path.empty()) {
        return explicit_path;
    }
    std::filesystem::path primary =
        (instances_root.filename() == "instances")
            ? (instances_root.parent_path() / "gms" / "gms_overlay.ext4.img")
            : (instances_root / "gms_overlay.ext4.img");
    std::error_code ec;
    if (std::filesystem::is_regular_file(primary, ec) && !ec) {
        return primary;
    }
    if (!android_dir.empty()) {
        std::filesystem::path staged = android_dir / "gms_overlay.ext4.img";
        if (std::filesystem::is_regular_file(staged, ec) && !ec) {
            return staged;
        }
    }
    return primary;
}

std::filesystem::path default_android_dir_guess() {
    wchar_t env_buf[MAX_PATH]{};
    if (const DWORD n = GetEnvironmentVariableW(L"QIV_AOSP_STAGE_DIR", env_buf, MAX_PATH);
        n > 0u && n < MAX_PATH) {
        return std::filesystem::path(env_buf);
    }
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    const std::filesystem::path candidates[] = {
        cwd.parent_path() / "qiv-deps" / "stage" / "aosp16",
        cwd / "build" / "guest" / "aosp16",
    };
    for (const auto& c : candidates) {
        if (std::filesystem::is_directory(c, ec)) {
            return c;
        }
    }
    return candidates[0];
}

std::filesystem::path current_exe_path() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        return std::filesystem::path(buf);
    }
    return {};
}

std::filesystem::path resolve_gms_packer_initramfs_path(const std::filesystem::path& kernel_path) {
    std::error_code ec;
    if (!kernel_path.empty()) {
        auto beside_kernel = kernel_path.parent_path() / "gms_packer_initramfs.cpio.gz";
        if (std::filesystem::is_regular_file(beside_kernel, ec) && !ec) {
            return beside_kernel;
        }
    }
    const auto exe = current_exe_path();
    if (!exe.empty()) {
        auto beside_exe = exe.parent_path() / "gms_packer_initramfs.cpio.gz";
        if (std::filesystem::is_regular_file(beside_exe, ec) && !ec) {
            return beside_exe;
        }
        auto cur = exe.parent_path();
        for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
            auto cand = cur / "build" / "guest" / "gms_packer_initramfs.cpio.gz";
            if (std::filesystem::is_regular_file(cand, ec) && !ec) {
                return cand;
            }
            const auto parent = cur.parent_path();
            if (parent == cur) {
                break;
            }
            cur = parent;
        }
    }
    return std::filesystem::path("build") / "guest" / "gms_packer_initramfs.cpio.gz";
}

bool copy_utf8_to_clipboard(HWND owner, std::string_view text) noexcept {
    const std::wstring wide = utf8_to_wide(text);
    const size_t byte_count = (wide.size() + 1u) * sizeof(wchar_t);
    if (OpenClipboard(owner) == FALSE) {
        return false;
    }
    if (EmptyClipboard() == FALSE) {
        (void)CloseClipboard();
        return false;
    }
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, byte_count);
    if (mem == nullptr) {
        (void)CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(mem);
    if (dst == nullptr) {
        (void)GlobalFree(mem);
        (void)CloseClipboard();
        return false;
    }
    std::memcpy(dst, wide.c_str(), byte_count);
    (void)GlobalUnlock(mem);
    if (SetClipboardData(CF_UNICODETEXT, mem) == nullptr) {
        (void)GlobalFree(mem);
        (void)CloseClipboard();
        return false;
    }
    (void)CloseClipboard();
    return true;
}

bool is_regular_non_reparse_file(const std::filesystem::path& p) noexcept {
    if (p.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0u;
}

uint64_t measure_dir_bytes_bounded(const std::filesystem::path& dir, size_t max_entries = 2048u) noexcept {
    if (dir.empty()) {
        return 0u;
    }
    const DWORD root_attrs = GetFileAttributesW(dir.c_str());
    if (root_attrs == INVALID_FILE_ATTRIBUTES ||
        (root_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
        (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return 0u;
    }
    uint64_t total = 0u;
    size_t seen = 0u;
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        dir, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end && seen < max_entries) {
        ++seen;
        const auto& ep = it->path();
        const DWORD attrs = GetFileAttributesW(ep.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            it.increment(ec);
            continue;
        }
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                it.disable_recursion_pending();
            }
            it.increment(ec);
            continue;
        }
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(ep.c_str(), GetFileExInfoStandard, &fad) != FALSE) {
                total += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                         static_cast<uint64_t>(fad.nFileSizeLow);
            }
        }
        it.increment(ec);
    }
    return total;
}

std::filesystem::path find_derive_dev_ramdisk_script() {
    std::error_code ec;
    const auto exe = current_exe_path();
    if (!exe.empty()) {
        std::filesystem::path cur = exe.parent_path();
        for (int i = 0; i < 5 && !cur.empty(); ++i) {
            const auto cand = cur / "tools" / "derive_dev_ramdisk.py";
            if (is_regular_non_reparse_file(cand)) {
                return cand;
            }
            cur = cur.parent_path();
        }
    }
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty()) {
        const auto cand = cwd / "tools" / "derive_dev_ramdisk.py";
        if (is_regular_non_reparse_file(cand)) {
            return cand;
        }
    }
    return {};
}

std::expected<std::filesystem::path, std::string> derive_dev_ramdisk_via_tool_or_staged(
    const std::filesystem::path& pristine_ramdisk,
    const std::filesystem::path& verified_magisk_apk,
    const std::filesystem::path& out_ramdisk,
    const qiv::app::RootTupleEntry&,
    const std::atomic<bool>& cancel) {
    if (cancel.load(std::memory_order_acquire)) {
        return std::unexpected("cancelled");
    }
    std::filesystem::path staged_derived = pristine_ramdisk.parent_path() / "derived-dev-ramdisk.cpio.gz";
    if (is_regular_non_reparse_file(staged_derived)) {
        return staged_derived;
    }
    const auto script = find_derive_dev_ramdisk_script();
    if (script.empty()) {
        return std::unexpected("developer ramdisk derivation tool not found");
    }
    wchar_t py_path[MAX_PATH]{};
    const DWORD found = SearchPathW(nullptr, L"python.exe", nullptr, MAX_PATH, py_path, nullptr);
    if (found == 0u || found >= MAX_PATH) {
        return std::unexpected("python.exe not found on PATH");
    }
    const auto out_manifest = out_ramdisk.parent_path() / "derived-manifest.json";
    std::wstring cmd = quote_win32_arg(py_path) +
                       L" " + quote_win32_arg(script.wstring()) +
                       L" --pristine-ramdisk " + quote_win32_arg(pristine_ramdisk.wstring()) +
                       L" --magisk-apk " + quote_win32_arg(verified_magisk_apk.wstring()) +
                       L" --out-ramdisk " + quote_win32_arg(out_ramdisk.wstring()) +
                       L" --out-manifest " + quote_win32_arg(out_manifest.wstring()) +
                       L" --preinit-device qiv_blk2";
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            py_path,
            cmd_buf.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi) == FALSE) {
        return std::unexpected("failed starting ramdisk derivation helper");
    }
    CloseHandle(pi.hThread);
    DWORD exit_code = 1u;
    bool cancelled = false;
    for (;;) {
        if (cancel.load(std::memory_order_acquire)) {
            cancelled = true;
            // Strictly terminates the local derive_dev_ramdisk.py helper child we just spawned; never a VM session.
            (void)TerminateProcess(pi.hProcess, 1u);
            (void)WaitForSingleObject(pi.hProcess, 2000u);
            break;
        }
        const DWORD wait_res = WaitForSingleObject(pi.hProcess, 100u);
        if (wait_res == WAIT_OBJECT_0) {
            (void)GetExitCodeProcess(pi.hProcess, &exit_code);
            break;
        }
        if (wait_res != WAIT_TIMEOUT) {
            break;
        }
    }
    CloseHandle(pi.hProcess);
    if (cancelled) {
        return std::unexpected("cancelled");
    }
    if (exit_code != 0u || !is_regular_non_reparse_file(out_ramdisk)) {
        return std::unexpected("ramdisk derivation helper exited with error");
    }
    return out_ramdisk;
}

bool spawn_qivplayer_helper_window(
    const std::filesystem::path& android_dir,
    const std::filesystem::path& instances_dir,
    const std::filesystem::path& kernel_path,
    const std::filesystem::path& gms_overlay_override,
    std::wstring_view mode_args) {
    const auto exe = current_exe_path();
    if (exe.empty()) {
        return false;
    }
    std::wstring cmd = quote_win32_arg(exe.wstring());
    if (!mode_args.empty()) {
        cmd += L" ";
        cmd += mode_args;
    }
    if (!android_dir.empty()) {
        cmd += L" --android-dir " + quote_win32_arg(android_dir.wstring());
    }
    if (!instances_dir.empty()) {
        cmd += L" --instances-dir " + quote_win32_arg(instances_dir.wstring());
    }
    if (!kernel_path.empty()) {
        cmd += L" --kernel " + quote_win32_arg(kernel_path.wstring());
    }
    if (!gms_overlay_override.empty()) {
        cmd += L" --gms-overlay " + quote_win32_arg(gms_overlay_override.wstring());
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    if (CreateProcessW(
            exe.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE, 0u, nullptr, nullptr, &si, &pi) == FALSE) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool paths_equal_weakly_canonical(
    const std::filesystem::path& a,
    const std::filesystem::path& b) noexcept {
    if (a.empty() || b.empty()) {
        return false;
    }
    std::error_code ec1;
    std::error_code ec2;
    const auto ca = std::filesystem::weakly_canonical(a, ec1);
    const auto cb = std::filesystem::weakly_canonical(b, ec2);
    if (ec1 || ec2) {
        return false;
    }
    return ca == cb;
}

bool spawn_qivplayer_instance_process(
    const std::filesystem::path& android_dir,
    const std::filesystem::path& instances_dir,
    const std::filesystem::path& kernel_path,
    const std::string& instance_id,
    const std::filesystem::path& gms_overlay_override,
    uint32_t wait_pid = 0u,
    bool uncapped = false,
    const std::filesystem::path& keymap_path = {},
    uint32_t reboot_count = 0u,
    bool force_stock_offline = false,
    std::string_view activate_root_pending_boot_id = {},
    HANDLE* out_process_handle = nullptr) {
    if (out_process_handle != nullptr) {
        *out_process_handle = nullptr;
    }
    const auto exe = current_exe_path();
    if (exe.empty()) {
        return false;
    }
    const auto default_android = default_android_dir_guess();
    const auto default_kernel = std::filesystem::path("build") / "guest" / "bzImage";
    std::wstring cmd = quote_win32_arg(exe.wstring());
    if (!android_dir.empty() && !paths_equal_weakly_canonical(android_dir, default_android)) {
        cmd += L" --android-dir " + quote_win32_arg(android_dir.wstring());
    }
    if (!instances_dir.empty()) {
        cmd += L" --instances-dir " + quote_win32_arg(instances_dir.wstring());
    }
    if (!kernel_path.empty() && !paths_equal_weakly_canonical(kernel_path, default_kernel)) {
        cmd += L" --kernel " + quote_win32_arg(kernel_path.wstring());
    }
    if (!gms_overlay_override.empty()) {
        cmd += L" --gms-overlay " + quote_win32_arg(gms_overlay_override.wstring());
    }
    if (wait_pid != 0u) {
        cmd += L" --wait-pid " + std::to_wstring(wait_pid);
    }
    if (reboot_count != 0u) {
        cmd += L" --reboot-count " + std::to_wstring(reboot_count);
    }
    if (uncapped) {
        cmd += L" --uncapped";
    }
    if (!keymap_path.empty()) {
        cmd += L" --keymap " + quote_win32_arg(keymap_path.wstring());
    }
    if (force_stock_offline) {
        cmd += L" --force-stock-offline";
    }
    if (!activate_root_pending_boot_id.empty()) {
        cmd += L" --activate-root-pending " +
               quote_win32_arg(utf8_to_wide(activate_root_pending_boot_id));
    }
    cmd += L" --instance " + quote_win32_arg(utf8_to_wide(instance_id));

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    if (CreateProcessW(
            exe.c_str(),
            cmd_buf.data(),
            nullptr,
            nullptr,
            FALSE,
            0u,
            nullptr,
            nullptr,
            &si,
            &pi) == FALSE) {
        return false;
    }
    CloseHandle(pi.hThread);
    if (out_process_handle != nullptr) {
        *out_process_handle = pi.hProcess;
    } else {
        CloseHandle(pi.hProcess);
    }
    return true;
}

std::expected<void, std::string> run_adb_command_sync(
    const qiv::app::PrivateAdbSupervisor* supervisor,
    uint16_t guest_port,
    const std::vector<std::wstring>& args,
    const std::atomic<bool>* cancel_flag = nullptr) {
    if (supervisor == nullptr) {
        return std::unexpected("Private ADB supervisor is not active (adb.exe unavailable)");
    }
    std::vector<std::wstring_view> views;
    views.reserve(args.size());
    size_t approx_chars = 0u;
    for (const auto& a : args) {
        if (a.size() >= qiv::app::kMaxWin32CmdlineChars ||
            approx_chars >= qiv::app::kMaxWin32CmdlineChars - a.size()) {
            return std::unexpected("ADB command line exceeds Windows 32,767-character limit");
        }
        approx_chars += a.size() + 1u;
        views.push_back(a);
    }
    constexpr uint32_t kAdbToolTimeoutMs = 120000u;
    auto res = (guest_port == 0u)
                   ? supervisor->run_server_command(views, kAdbToolTimeoutMs, 262144u, cancel_flag)
                   : supervisor->run_for_device(guest_port, views, kAdbToolTimeoutMs, 262144u, cancel_flag);
    if (!res.has_value()) {
        return std::unexpected(res.error());
    }
    if (res->timed_out) {
        return std::unexpected("adb command timed out");
    }
    if (res->exit_code != 0) {
        return std::unexpected("adb command failed (exit=" + std::to_string(res->exit_code) + ")");
    }
    return {};
}

// Single-slot background worker for ADB APK install and Disk Cleanup (fstrim) so UI stays responsive.
class BackgroundToolRunner {
public:
    ~BackgroundToolRunner() {
        cancel();
        join();
    }

    bool start_task(
        std::string running_label,
        std::function<std::string(const std::atomic<bool>&)> task) {
        if (busy_.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        cancel_flag_.store(false, std::memory_order_release);
        set_toast(std::move(running_label));
        worker_ = std::thread([this, fn = std::move(task)]() {
            std::string result = fn(cancel_flag_);
            set_toast(std::move(result));
            busy_.store(false, std::memory_order_release);
        });
        return true;
    }

    std::optional<std::string> consume_toast() {
        std::lock_guard lock(mu_);
        if (!has_toast_) {
            return std::nullopt;
        }
        has_toast_ = false;
        return std::move(toast_);
    }

    void cancel() noexcept {
        cancel_flag_.store(true, std::memory_order_release);
    }

    void join() {
        if (worker_.joinable()) {
            worker_.join();
        }
    }

private:
    void set_toast(std::string msg) {
        std::lock_guard lock(mu_);
        toast_ = std::move(msg);
        has_toast_ = true;
    }

    std::atomic<bool> busy_{false};
    std::atomic<bool> cancel_flag_{false};
    std::mutex mu_;
    std::string toast_;
    bool has_toast_ = false;
    std::thread worker_;
};

qiv::devices::QivGnssConfig build_gnss_device_config(const qiv::app::InstanceConfig& cfg) {
    qiv::app::InstanceConfig clean = cfg;
    qiv::app::sanitize_gnss_config(clean);
    qiv::devices::QivGnssConfig out{};
    out.mode = clean.gnss_mode;
    out.preset_id = clean.gnss_preset_id;
    out.latitude_deg = clean.gnss_latitude;
    out.longitude_deg = clean.gnss_longitude;
    out.altitude_m = clean.gnss_altitude_m;
    out.gpx_path = clean.gnss_gpx_path;
    out.gpx_speed_mps = clean.gnss_gpx_speed_mps;
    out.gpx_loop = clean.gnss_gpx_loop;
    return out;
}

std::vector<qiv::shell::HudInstanceCard> build_instance_cards(
    const qiv::app::InstanceManager& mgr,
    std::string_view active_instance_id) {
    const auto list = mgr.list_instances();
    std::vector<qiv::shell::HudInstanceCard> out;
    out.reserve(list.size());
    uint32_t idx = 0u;
    for (const auto& cfg : list) {
        qiv::shell::HudInstanceCard card{};
        card.id = cfg.id;
        card.index = idx++;
        card.display_name = cfg.name;
        card.profile_name = (cfg.profile == qiv::app::AndroidProfile::Low) ? "low" : "desktop";
        card.vcpus = cfg.vcpu_count;
        card.ram_mb = cfg.ram_mb;
        card.storage_gb = cfg.storage_gb;
        card.min_storage_gb = 2u;
        card.storage_allocated_bytes = 0ULL;
        card.shader_cache_max_mb = cfg.shader_cache_max_mb;
        card.prefer_discrete_gpu = cfg.prefer_discrete_gpu;
        card.smart_memory_opt = cfg.smart_memory_reclaim;
        card.width = cfg.width;
        card.height = cfg.height;
        card.dpi = cfg.dpi;
        card.auto_dpi = cfg.auto_dpi;
        card.refresh_hz = cfg.refresh_hz;
        card.max_fps = cfg.max_fps;
        card.show_fps_overlay = cfg.show_fps_overlay;
        card.idle_fps_reduction_enabled = cfg.idle_fps_reduction_enabled;
        card.idle_fps_limit = cfg.idle_fps_limit;
        card.remember_window_geometry = cfg.remember_window_geometry;
        card.custom_cursor = cfg.custom_cursor;
        card.adb_port = cfg.adb_port;
        card.adb_enabled = cfg.adb_enabled;
        card.net_mode = qiv::app::net_mode_to_string(cfg.net_mode);
        card.gfx_backend = cfg.gfx_backend.empty() ? "auto" : cfg.gfx_backend;
        card.wifi_ssid = cfg.wifi_ssid;
        card.carrier_name = cfg.carrier_name;
        card.carrier_mcc_mnc = cfg.mcc_mnc;
        card.imei = cfg.imei;
        card.phone_number = cfg.phone_number;
        card.model_preset_id = cfg.model_preset_id;
        card.device_brand = cfg.device_brand;
        card.device_manufacturer = cfg.device_manufacturer;
        card.device_model = cfg.device_model;
        card.device_code = cfg.device_code;
        card.gpu_preset_id = cfg.gpu_preset_id;
        card.gpu_vendor = cfg.gpu_vendor;
        card.gpu_renderer = cfg.gpu_renderer;
        card.identity_overrides_enabled = cfg.identity_overrides_enabled;
        card.mac_address = qiv::app::format_mac_address(cfg.mac_addr);
        card.thumbnail_path = mgr.thumbnail_path(cfg.id);
        card.audio_enabled = !cfg.audio_muted;
        card.audio_auto_mute_minimized = cfg.audio_auto_mute_minimized;
        card.audio_disabled = cfg.audio_disabled;
        card.audio_output_device_id = qiv::app::sanitize_audio_endpoint_id(cfg.audio_output_device_id);
        card.audio_input_device_id = qiv::app::sanitize_audio_endpoint_id(cfg.audio_input_device_id);
        card.camera_source = qiv::app::sanitize_camera_source(cfg.camera_source);
        card.camera_media_path = qiv::app::sanitize_camera_media_path(cfg.camera_media_path);
        card.gnss_mode = cfg.gnss_mode;
        card.gnss_preset_id = cfg.gnss_preset_id;
        card.gnss_latitude = cfg.gnss_latitude;
        card.gnss_longitude = cfg.gnss_longitude;
        card.gnss_altitude_m = cfg.gnss_altitude_m;
        card.gnss_gpx_path = cfg.gnss_gpx_path;
        card.gnss_gpx_speed_mps = cfg.gnss_gpx_speed_mps;
        card.gnss_gpx_loop = cfg.gnss_gpx_loop;
        card.gnss_use_ip_center = cfg.gnss_use_ip_center;
        card.vsync = cfg.vsync;
        card.show_right_dock = cfg.show_right_dock;
        card.always_on_top = cfg.always_on_top;
        card.gms_enabled = cfg.gms_enabled;
        card.gms_ever_booted = cfg.gms_ever_booted;
        card.active_in_window = (!active_instance_id.empty() && cfg.id == active_instance_id);
        card.running = card.active_in_window || mgr.is_instance_running(cfg.id);
        const auto ud = mgr.userdata_path(cfg.id);
        if (const auto st = qiv::app::query_userdata_storage_stats(ud);
            st.has_value() && st->logical_bytes > 0ULL) {
            card.disk_usage_bytes = st->logical_bytes;
            card.storage_allocated_bytes = st->allocated_bytes;
            card.min_storage_gb = qiv::app::min_storage_tier_gb_for_logical_bytes(st->logical_bytes);
        }
        out.push_back(std::move(card));
    }
    return out;
}

struct CliOptions {
    bool show_help = false;
    bool probe_interop = false;
    bool dump_metrics = false;
    bool uncapped = false;
    bool enable_d3d_debug = false;
    bool in_process_gpu = false;
    bool headless = false;
    bool autostart_triangle = false;
    bool manager_mode = false;
    bool settings_mode = false;
    bool location_picker_mode = false;
    bool list_instances = false;
    std::string create_instance_name;
    std::string clone_src_id;
    std::string clone_dst_name;
    std::string delete_instance_id;
    bool install_gms = false;
    bool accept_gms_disclaimer = false;
    std::filesystem::path gms_source_path;
    std::filesystem::path gms_overlay_path;
    std::filesystem::path instances_dir;
    std::string instance_id;
    std::filesystem::path userdata_img_override;
    std::optional<qiv::app::NetMode> net_mode_override;
    uint32_t benchmark_frames = 0;
    uint32_t wait_pid = 0u;
    uint32_t reboot_count = 0u;
    std::filesystem::path android_dir;
    std::filesystem::path keymap_path;
    qiv::gfx::GfxBackendChoice gfx_backend = qiv::gfx::GfxBackendChoice::Auto;
    bool gfx_backend_explicit = false;
    qiv::gfx::AngleSubBackend angle_sub_backend = qiv::gfx::AngleSubBackend::Auto;
    qiv::app::AndroidProfile android_profile = qiv::app::AndroidProfile::Desktop;
    bool android_profile_explicit = false;
    bool adb_port_explicit = false;
    bool no_adb = false;
    bool ram_mb_explicit = false;
    bool vcpus_explicit = false;
    bool cmdline_explicit = false;
    bool android_dir_explicit = false;
    bool force_stock_offline = false;
    std::string activate_root_pending_boot_id;
    qiv::app::HeadlessOptions headless_opts{};
};

void print_usage() {
    std::printf(
        "QivPlayer (WHPX Android-on-Windows Emulator)\n"
        "Usage: qivplayer.exe [options]\n"
        "  --manager               Launch Multi-Device Manager GUI (default when no instance/kernel flags given)\n"
        "  --settings              Launch independent Device Settings window (use with --instance <id>)\n"
        "  --location-picker       Launch interactive Virtual Location map picker window (use with --instance <id>)\n"
        "  --android-dir <dir>     Boot staged AOSP 16 images (system/vendor/userdata/ramdisk)\n"
        "  --instance <id>         Launch specific managed instance (default: 'default')\n"
        "  --instances-dir <dir>   Override managed instances root directory\n"
        "  --list-instances        List managed instances and exit\n"
        "  --create-instance <n>   Create a new managed instance named <n> and exit\n"
        "  --clone-instance <s> <n> Clone instance <s> to <n> and exit\n"
        "  --delete-instance <id>  Delete instance <id> and exit\n"
        "  --net-mode <m>          Network transport: 'wifi' (default) or 'ethernet'\n"
        "  --userdata-img <path>   Override userdata.ext4.img directly (bypasses managed instance)\n"
        "  --gms-overlay <path>    Attach read-only gms_overlay.ext4.img on /dev/block/qiv_blk3\n"
        "  --install-gms           Build read-only Google Play Store overlay (requires --accept-gms-disclaimer)\n"
        "  --accept-gms-disclaimer Explicitly accept Google Terms of Service / SDK liability disclaimer\n"
        "  --gms-source <path>     Optional local GApps / SDK ZIP for --install-gms\n"
        "  --android-profile <p>   Android profile: 'desktop' (default) or 'low'\n"
        "  --gfx-backend <mode>    Host GPU backend: 'auto' (default: Vulkan 1.3 + ANGLE ES 3.2 on verified GPUs, D3D11 fallback), 'angle' (D3D11 ES 3.0), 'vulkan', or 'software'\n"
        "  --angle-backend <mode>  ANGLE GLES sub-backend: 'auto' (default), 'd3d11' (ES 3.0), or 'vulkan' (ES 3.2)\n"
        "  --keymap <path.json>    Load custom JSON keymap profile for AIM_LOCKED mode\n"
        "  --headless              Boot guest kernel headlessly on COM1 serial console\n"
        "  --kernel <path>         Path to x86_64 Linux bzImage (windowed ANGLE or --headless)\n"
        "  --initramfs <path>      Path to gzip initramfs\n"
        "  --autostart-triangle    Auto-start guest Phase 3 spinning ES 3.0 triangle on boot\n"
        "  --vcpus <N>             Number of vCPUs\n"
        "  --ram-mb <MB>           Initial guest RAM in MiB (multiple of 64)\n"
        "  --cmdline <string>      Override Linux kernel command line\n"
        "  --blk <path>[:ro]       Attach paravirtualized block disk (repeatable; append :ro)\n"
        "  --adb-port <port>       Loopback 127.0.0.1 ADB port (default: 5555; 0 disables ADB)\n"
        "  --no-adb                Disable host loopback ADB bridge for this session (0 sockets)\n"
        "  --force-stock-offline   Boot Stock bypassing .developer/ metadata (recovery; never recreates missing Stock)\n"
        "  --activate-root-pending <uuid> Internal managed launch flag to verify and commit a Published developer candidate\n"
        "  --timeout-ms <ms>       Auto-stop headless VM after <ms> milliseconds\n"
        "  --benchmark-frames <N>  Render N frames, print telemetry & verify gates\n"
        "  --uncapped              Disable VSync (enable DXGI tearing if supported)\n"
        "  --probe-interop         Run headless DXGI<->Vulkan interop probe and exit\n"
        "  --dump-metrics          Print hardware profile and process memory metrics and exit\n"
        "  --d3d-debug             Request D3D11 debug layer if available\n"
        "  --help                  Show this message\n");
}

bool parse_args(int argc, char** argv, CliOptions& out) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            out.show_help = true;
        } else if (arg == "--headless") {
            out.headless = true;
        } else if (arg == "--manager") {
            out.manager_mode = true;
        } else if (arg == "--settings") {
            out.settings_mode = true;
        } else if (arg == "--location-picker") {
            out.location_picker_mode = true;
        } else if (arg == "--list-instances") {
            out.list_instances = true;
        } else if (arg == "--create-instance") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --create-instance\n");
                return false;
            }
            out.create_instance_name = argv[++i];
        } else if (arg == "--clone-instance") {
            if (i + 2 >= argc) {
                std::fprintf(stderr, "Missing arguments for --clone-instance <src_id> <new_name>\n");
                return false;
            }
            out.clone_src_id = argv[++i];
            out.clone_dst_name = argv[++i];
        } else if (arg == "--delete-instance") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --delete-instance\n");
                return false;
            }
            out.delete_instance_id = argv[++i];
        } else if (arg == "--install-gms") {
            out.install_gms = true;
        } else if (arg == "--accept-gms-disclaimer") {
            out.accept_gms_disclaimer = true;
        } else if (arg == "--gms-source") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --gms-source\n");
                return false;
            }
            out.gms_source_path = argv[++i];
        } else if (arg == "--gms-overlay") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --gms-overlay\n");
                return false;
            }
            out.gms_overlay_path = argv[++i];
        } else if (arg == "--instances-dir") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --instances-dir\n");
                return false;
            }
            out.instances_dir = argv[++i];
        } else if (arg == "--instance") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --instance\n");
                return false;
            }
            out.instance_id = argv[++i];
        } else if (arg == "--userdata-img") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --userdata-img\n");
                return false;
            }
            out.userdata_img_override = argv[++i];
        } else if (arg == "--net-mode") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --net-mode\n");
                return false;
            }
            const auto mode = qiv::app::parse_net_mode(argv[++i]);
            if (!mode.has_value()) {
                std::fprintf(stderr, "Invalid --net-mode (expected 'wifi' or 'ethernet'): %s\n", argv[i]);
                return false;
            }
            out.net_mode_override = *mode;
        } else if (arg == "--autostart-triangle") {
            out.autostart_triangle = true;
        } else if (arg == "--kernel") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --kernel\n");
                return false;
            }
            out.headless_opts.kernel_path = argv[++i];
        } else if (arg == "--initramfs") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --initramfs\n");
                return false;
            }
            out.headless_opts.initramfs_path = argv[++i];
        } else if (arg == "--android-dir") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --android-dir\n");
                return false;
            }
            out.android_dir = argv[++i];
            out.android_dir_explicit = true;
        } else if (arg == "--keymap") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --keymap\n");
                return false;
            }
            out.keymap_path = argv[++i];
        } else if (arg == "--wait-pid") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --wait-pid\n");
                return false;
            }
            const auto pid_val = parse_u32_exact(argv[++i], 1u, 0xFFFFFFFFu);
            if (!pid_val.has_value()) {
                std::fprintf(stderr, "Invalid --wait-pid: %s\n", argv[i]);
                return false;
            }
            out.wait_pid = *pid_val;
        } else if (arg == "--reboot-count") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --reboot-count\n");
                return false;
            }
            const auto rc_val = parse_u32_exact(argv[++i], 0u, 100u);
            if (!rc_val.has_value()) {
                std::fprintf(stderr, "Invalid --reboot-count: %s\n", argv[i]);
                return false;
            }
            out.reboot_count = *rc_val;
        } else if (arg == "--gfx-backend") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --gfx-backend\n");
                return false;
            }
            const auto choice = qiv::gfx::parse_gfx_backend_choice(argv[++i]);
            if (!choice.has_value()) {
                std::fprintf(stderr, "Invalid --gfx-backend (expected 'auto', 'vulkan', 'angle', or 'software'): %s\n", argv[i]);
                return false;
            }
            out.gfx_backend = *choice;
            out.gfx_backend_explicit = true;
        } else if (arg == "--angle-backend") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --angle-backend\n");
                return false;
            }
            const auto sub = qiv::gfx::parse_angle_sub_backend(argv[++i]);
            if (!sub.has_value()) {
                std::fprintf(stderr, "Invalid --angle-backend (expected 'auto', 'd3d11', or 'vulkan'): %s\n", argv[i]);
                return false;
            }
            out.angle_sub_backend = *sub;
        } else if (arg == "--android-profile") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --android-profile\n");
                return false;
            }
            const auto prof = qiv::app::parse_android_profile(argv[++i]);
            if (!prof.has_value()) {
                std::fprintf(stderr, "Invalid --android-profile (expected 'low' or 'desktop'): %s\n", argv[i]);
                return false;
            }
            out.android_profile = *prof;
            out.android_profile_explicit = true;
        } else if (arg == "--cmdline") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --cmdline\n");
                return false;
            }
            out.headless_opts.cmdline = argv[++i];
            out.cmdline_explicit = true;
        } else if (arg == "--blk") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --blk\n");
                return false;
            }
            std::string_view spec = argv[++i];
            bool ro = false;
            if (spec.size() > 3u &&
                (spec.ends_with(":ro") || spec.ends_with(":RO"))) {
                ro = true;
                spec.remove_suffix(3u);
            }
            if (spec.empty()) {
                std::fprintf(stderr, "Empty disk path for --blk\n");
                return false;
            }
            out.headless_opts.blk_disks.push_back({std::filesystem::path(spec), ro});
        } else if (arg == "--adb-port") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --adb-port\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 0u, 65535u);
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --adb-port value (expected 0..65535): %s\n", argv[i]);
                return false;
            }
            out.headless_opts.adb_port = static_cast<uint16_t>(*val);
            out.adb_port_explicit = true;
        } else if (arg == "--no-adb") {
            out.no_adb = true;
        } else if (arg == "--vcpus") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --vcpus\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 1u, 64u);
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --vcpus value (expected 1..64): %s\n", argv[i]);
                return false;
            }
            out.headless_opts.vcpu_count = *val;
            out.vcpus_explicit = true;
        } else if (arg == "--ram-mb") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --ram-mb\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 64u, 65536u);
            if (!val.has_value() || (*val % 64u) != 0u) {
                std::fprintf(stderr, "Invalid --ram-mb value (expected multiple of 64 in 64..65536): %s\n", argv[i]);
                return false;
            }
            out.headless_opts.ram_mb = *val;
            out.ram_mb_explicit = true;
        } else if (arg == "--timeout-ms") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --timeout-ms\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 0u, std::numeric_limits<uint32_t>::max());
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --timeout-ms value: %s\n", argv[i]);
                return false;
            }
            out.headless_opts.timeout_ms = *val;
        } else if (arg == "--probe-interop") {
            out.probe_interop = true;
        } else if (arg == "--dump-metrics") {
            out.dump_metrics = true;
        } else if (arg == "--uncapped") {
            out.uncapped = true;
        } else if (arg == "--d3d-debug") {
            out.enable_d3d_debug = true;
#if !QIV_IS_PUBLIC_RELEASE_BUILD
        } else if (arg == "--in-process-gpu") {
            out.in_process_gpu = true;
#endif
        } else if (arg == "--force-stock-offline") {
            out.force_stock_offline = true;
        } else if (arg == "--activate-root-pending") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --activate-root-pending\n");
                return false;
            }
            const std::string_view boot_uuid = argv[++i];
            if (!qiv::app::is_valid_root_contract_uuid(boot_uuid)) {
                std::fprintf(stderr, "Invalid UUID for --activate-root-pending\n");
                return false;
            }
            out.activate_root_pending_boot_id = std::string(boot_uuid);
        } else if (arg == "--benchmark-frames") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --benchmark-frames\n");
                return false;
            }
            const auto val = parse_u32_exact(argv[++i], 1u, 1000000u);
            if (!val.has_value()) {
                std::fprintf(stderr, "Invalid --benchmark-frames count (expected 1..1000000): %s\n", argv[i]);
                return false;
            }
            out.benchmark_frames = *val;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return false;
        }
    }
    if (out.force_stock_offline && !out.activate_root_pending_boot_id.empty()) {
        std::fprintf(stderr, "--force-stock-offline and --activate-root-pending are mutually exclusive\n");
        return false;
    }
    if (out.force_stock_offline || !out.activate_root_pending_boot_id.empty()) {
        if (out.headless ||
            !out.userdata_img_override.empty() ||
            !out.headless_opts.kernel_path.empty() ||
            !out.headless_opts.initramfs_path.empty() ||
            out.cmdline_explicit ||
            !out.headless_opts.blk_disks.empty() ||
            !out.gms_overlay_path.empty() ||
            out.android_dir_explicit) {
            std::fprintf(stderr, "Managed root flags cannot be combined with --headless or raw CLI overrides\n");
            return false;
        }
    }
    return true;
}

qiv::shell::HudInteropSummary to_hud_interop(const qiv::gfx::InteropProbeResult& res) {
    qiv::shell::HudInteropSummary s{};
    s.probed = true;
    s.ok = res.vulkan_available && res.luid_matched && res.nt_handle_import_ok &&
           res.layout_transition_ok && res.keyed_mutex_roundtrip_ok;
    s.device_name = res.vk_device_name;
    s.api_version = res.vk_api_version;
    s.diagnostic = res.diagnostic;
    return s;
}

// Offloads blocking qiv_balloon telemetry & slab reclaim RPCs off the Win32 UI thread so
// early boot or compaction stalls never freeze window message pumping.
class BalloonHudWorker {
public:
    struct Snapshot {
        uint32_t total_slabs = 0;
        uint32_t committed_slabs = 0;
        uint32_t ballooned_slabs = 0;
        uint64_t guest_mem_total_kb = 0;
        uint64_t guest_mem_available_kb = 0;
        uint64_t guest_zram_used_kb = 0;
    };

    BalloonHudWorker(qiv::devices::QivBalloonDevice* balloon, qiv::vmm::Vm* vm)
        : balloon_(balloon), vm_(vm) {
        worker_ = std::thread([this]() { run(); });
    }

    ~BalloonHudWorker() { stop(); }

    BalloonHudWorker(const BalloonHudWorker&) = delete;
    BalloonHudWorker& operator=(const BalloonHudWorker&) = delete;

    void stop() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void trigger_manual_reclaim() {
        {
            std::lock_guard lock(mu_);
            manual_reclaim_requested_ = true;
        }
        cv_.notify_one();
    }

    void set_auto_reclaim(bool enabled) {
        std::lock_guard lock(mu_);
        if (auto_reclaim_ != enabled) {
            auto_reclaim_ = enabled;
            auto_backoff_sec_ = 0u;
            next_auto_attempt_ = std::chrono::steady_clock::time_point{};
        }
    }

    void set_aggressive_reclaim(bool aggressive) {
        std::lock_guard lock(mu_);
        aggressive_reclaim_ = aggressive;
    }

    [[nodiscard]] Snapshot snapshot() const {
        std::lock_guard lock(mu_);
        return snap_;
    }

private:
    void run() {
        using Clock = std::chrono::steady_clock;
        while (true) {
            bool do_manual = false;
            bool auto_on = false;
            {
                std::unique_lock lock(mu_);
                cv_.wait_for(lock, std::chrono::seconds(1), [this]() {
                    return stop_ || manual_reclaim_requested_;
                });
                if (stop_) {
                    return;
                }
                do_manual = manual_reclaim_requested_;
                manual_reclaim_requested_ = false;
                auto_on = auto_reclaim_;
            }

            if (balloon_ == nullptr || !balloon_->is_guest_ready()) {
                continue;
            }

            if (do_manual) {
                if (const auto res = balloon_->request_reclaim_slabs(1u, 3000u); !res.has_value()) {
                    std::fprintf(stderr, "[QivBalloon] Manual reclaim failed: %s\n", res.error().c_str());
                } else {
                    std::lock_guard lock(mu_);
                    auto_backoff_sec_ = 0u;
                    next_auto_attempt_ = Clock::time_point{};
                }
            }

            Snapshot next{};
            next.ballooned_slabs = balloon_->ballooned_slab_count();
            if (vm_ != nullptr) {
                next.total_slabs = static_cast<uint32_t>(vm_->slabs().slab_count());
                next.committed_slabs = static_cast<uint32_t>(vm_->slabs().committed_slab_count());
            }
            if (const auto stats = balloon_->query_guest_stats(1000u); stats.has_value()) {
                next.guest_mem_total_kb = stats->guest_mem_total_kb;
                next.guest_mem_available_kb = stats->guest_mem_avail_kb;
                next.guest_zram_used_kb = stats->guest_zram_used_kb;

                const auto now = Clock::now();
                bool try_auto = false;
                bool aggressive = false;
                {
                    std::lock_guard lock(mu_);
                    aggressive = aggressive_reclaim_;
                    const uint64_t avail_floor_kb = aggressive ? (192ULL * 1024ULL) : (256ULL * 1024ULL);
                    const bool pinned_active = (vm_ != nullptr && vm_->slabs().slabs_pinned());
                    if (auto_on && !pinned_active && stats->guest_mem_avail_kb > avail_floor_kb &&
                        now >= next_auto_attempt_) {
                        try_auto = true;
                    }
                }
                if (try_auto) {
                    const auto res = balloon_->request_reclaim_slabs(1u, 2000u);
                    std::lock_guard lock(mu_);
                    const uint32_t max_backoff = aggressive ? 10u : 30u;
                    if (res.has_value() && *res > 0u) {
                        auto_backoff_sec_ = 0u;
                        next_auto_attempt_ = now + std::chrono::seconds(aggressive ? 1 : 2);
                    } else {
                        if (auto_backoff_sec_ < 5u) {
                            auto_backoff_sec_ = 5u;
                        } else if (auto_backoff_sec_ < 15u) {
                            auto_backoff_sec_ = std::min(15u, max_backoff);
                        } else {
                            auto_backoff_sec_ = max_backoff;
                        }
                        next_auto_attempt_ = now + std::chrono::seconds(auto_backoff_sec_);
                    }
                }
            }

            {
                std::lock_guard lock(mu_);
                snap_ = next;
            }
        }
    }

    qiv::devices::QivBalloonDevice* balloon_ = nullptr;
    qiv::vmm::Vm* vm_ = nullptr;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool manual_reclaim_requested_ = false;
    bool auto_reclaim_ = false;
    bool aggressive_reclaim_ = false;
    uint32_t auto_backoff_sec_ = 0u;
    std::chrono::steady_clock::time_point next_auto_attempt_{};
    Snapshot snap_{};
    std::thread worker_;
};

int run_cli_instance_management(const CliOptions& opts) {
    const auto instances_root = opts.instances_dir.empty()
                                    ? default_instances_root()
                                    : opts.instances_dir;
    const auto android_dir = opts.android_dir.empty()
                                 ? default_android_dir_guess()
                                 : opts.android_dir;
    qiv::app::InstanceManager mgr(instances_root);

    if (opts.list_instances) {
        const auto list = mgr.list_instances();
        for (const auto& c : list) {
            std::printf("%s\t%s\tvcpus=%u\tram_mb=%u\tadb=%u\tnet=%s\tssid=%s\tgms=%s\trunning=%s\n",
                        c.id.c_str(),
                        c.name.c_str(),
                        c.vcpu_count,
                        c.ram_mb,
                        c.adb_port,
                        qiv::app::net_mode_to_string(c.net_mode),
                        c.wifi_ssid.c_str(),
                        c.gms_enabled ? "true" : "false",
                        mgr.is_instance_running(c.id) ? "true" : "false");
        }
        return 0;
    }

    if (!opts.create_instance_name.empty()) {
        auto res = mgr.create_instance(
            opts.create_instance_name, android_dir / "userdata.ext4.img", opts.android_profile);
        if (!res.has_value()) {
            std::fprintf(stderr, "Failed to create instance: %s\n", res.error().c_str());
            return 1;
        }
        std::printf("Created instance id=%s name=%s adb_port=%u ssid=%s\n",
                    res->id.c_str(), res->name.c_str(), res->adb_port, res->wifi_ssid.c_str());
        return 0;
    }

    if (!opts.clone_src_id.empty()) {
        auto res = mgr.clone_instance(opts.clone_src_id, opts.clone_dst_name);
        if (!res.has_value()) {
            std::fprintf(stderr, "Failed to clone instance: %s\n", res.error().c_str());
            return 1;
        }
        std::printf("Cloned instance id=%s name=%s adb_port=%u ssid=%s\n",
                    res->id.c_str(), res->name.c_str(), res->adb_port, res->wifi_ssid.c_str());
        return 0;
    }

    if (!opts.delete_instance_id.empty()) {
        auto res = mgr.delete_instance(opts.delete_instance_id);
        if (!res.has_value()) {
            std::fprintf(stderr, "Failed to delete instance: %s\n", res.error().c_str());
            return 1;
        }
        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
        (void)qiv::app::pulse_ipc_event(
            qiv::app::ipc_settings_reload_event_name(instances_root, opts.delete_instance_id));
        std::printf("Deleted instance id=%s\n", opts.delete_instance_id.c_str());
        return 0;
    }

    if (opts.install_gms) {
        if constexpr (!qiv::app::kExperimentalPlayFlowEnabled) {
            std::fprintf(
                stderr,
                "Error: --install-gms is disabled in public production builds pending licensing review.\n");
            return 2;
        } else {
            if (!opts.accept_gms_disclaimer) {
                std::fprintf(stderr,
                             "Error: --install-gms requires explicit --accept-gms-disclaimer consent.\n");
                return 2;
            }
            const auto kpath = opts.headless_opts.kernel_path.empty()
                                   ? (std::filesystem::path("build") / "guest" / "bzImage")
                                   : opts.headless_opts.kernel_path;
            const auto packer_initramfs = resolve_gms_packer_initramfs_path(kpath);
            const auto out_overlay = resolve_gms_overlay_path(opts.gms_overlay_path, instances_root);

            qiv::app::GmsInstallRequest req{};
            req.disclaimer_accepted = true;
            req.kernel_path = kpath;
            req.packer_initramfs_path = packer_initramfs;
            req.output_overlay_path = out_overlay;
            req.local_source_path = opts.gms_source_path;

            qiv::app::GmsOverlayInstaller installer;
            auto start_res = opts.gms_source_path.empty()
                                 ? installer.start_sdk_install(req)
                                 : installer.start_local_source_install(req);
            if (!start_res.has_value()) {
                std::fprintf(stderr, "Failed starting Play Store installer: %s\n",
                             start_res.error().c_str());
                return 1;
            }
            std::string last_status;
            while (installer.is_running()) {
                const auto p = installer.progress();
                if (p.status_text != last_status && !p.status_text.empty()) {
                    std::printf("[GMS] %s\n", p.status_text.c_str());
                    std::fflush(stdout);
                    last_status = p.status_text;
                }
                Sleep(250);
            }
            installer.wait();
            const auto final_p = installer.progress();
            if (final_p.stage != qiv::app::GmsInstallStage::Completed) {
                std::fprintf(stderr, "Play Store overlay install failed: %s\n",
                             final_p.error_text.c_str());
                return 1;
            }
            std::printf("[GMS] Ready: %s\n", out_overlay.string().c_str());
            return 0;
        }
    }

    return 0;
}

} // namespace

int main(int argc, char** argv) {
    // Harden DLL search order immediately: remove CWD and PATH from default Win32 DLL loading (S4.7 / #15).
    (void)::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);

    CliOptions opts{};
    if (!parse_args(argc, argv, opts)) {
        print_usage();
        return 2;
    }
    if (opts.show_help) {
        print_usage();
        return 0;
    }
    if constexpr (!qiv::app::kExperimentalPlayFlowEnabled) {
        if (!opts.gms_overlay_path.empty()) {
            std::fprintf(
                stderr,
                "Error: --gms-overlay is disabled in public production builds pending licensing review.\n");
            return 2;
        }
    }

    // When relaunched by a parent instance (Rotate / Restart / Guest Reboot), publish a
    // Local\ restart-handoff presence marker BEFORE waiting on the parent PID so Settings
    // never sees a false "Stopped" gap and never double-spawns during the transition.
    qiv::app::ScopedIpcPresence child_restart_handoff;
    if (opts.wait_pid != 0u && opts.wait_pid != static_cast<uint32_t>(GetCurrentProcessId())) {
        const std::filesystem::path early_instances_root =
            opts.instances_dir.empty() ? default_instances_root() : opts.instances_dir;
        const std::string handoff_id =
            opts.instance_id.empty()
                ? qiv::app::InstanceManager(early_instances_root).resolve_preferred_instance_id()
                : opts.instance_id;
        child_restart_handoff = qiv::app::ScopedIpcPresence::create(
            qiv::app::ipc_restarting_event_name(early_instances_root, handoff_id));
        child_restart_handoff.signal();

        HANDLE h_parent = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(opts.wait_pid));
        if (h_parent != nullptr) {
            (void)WaitForSingleObject(h_parent, 8000u);
            CloseHandle(h_parent);
        }
    }

    if (opts.list_instances || !opts.create_instance_name.empty() ||
        !opts.clone_src_id.empty() || !opts.delete_instance_id.empty() ||
        opts.install_gms) {
        return run_cli_instance_management(opts);
    }

    if (opts.headless) {
        if (!opts.android_dir.empty()) {
            std::fprintf(stderr, "Error: --android-dir is not supported with --headless; omit --headless for AOSP UI mode.\n");
            return 2;
        }
        return qiv::app::run_headless(opts.headless_opts);
    }

    const auto hardware = qiv::shell::detect_host_hardware();

    if (opts.dump_metrics) {
        const auto mem = qiv::shell::query_process_memory();
        std::printf(
            "tier=%s\nhost_ram_gib=%.2f\nlogical_cpus=%u\nrecommended_vcpus=%u\n"
            "initial_ram_mb=%u\nmax_ram_mb=%u\nlow_ram_guest=%s\npin_slabs=%s\n"
            "private_ws_mb=%.2f\ntotal_ws_mb=%.2f\ncommit_mb=%.2f\n",
            qiv::shell::hardware_tier_name(hardware.tier),
            static_cast<double>(hardware.host_ram_bytes) / (1024.0 * 1024.0 * 1024.0),
            hardware.logical_cpus,
            hardware.recommended_vcpus,
            hardware.initial_ram_mb,
            hardware.max_ram_mb,
            hardware.low_ram_guest ? "true" : "false",
            hardware.pin_slabs ? "true" : "false",
            bytes_to_mib(mem.private_working_set_bytes),
            bytes_to_mib(mem.total_working_set_bytes),
            bytes_to_mib(mem.commit_charge_bytes));
        return 0;
    }

    const bool benchmark_mode = (opts.benchmark_frames > 0);
    const qiv::app::LaunchMode launch_mode = qiv::app::resolve_launch_mode(qiv::app::LaunchModeInputs{
        .explicit_manager = opts.manager_mode,
        .explicit_settings = opts.settings_mode,
        .explicit_location_picker = opts.location_picker_mode,
        .has_instance = !opts.instance_id.empty(),
        .has_android_dir = !opts.android_dir.empty(),
        .has_kernel = !opts.headless_opts.kernel_path.empty(),
        .headless = opts.headless,
        .benchmark = benchmark_mode,
        .probe_interop = opts.probe_interop,
        .dump_metrics = opts.dump_metrics,
        .cli_command = false,
    });
    opts.manager_mode = (launch_mode == qiv::app::LaunchMode::Manager);
    opts.settings_mode = (launch_mode == qiv::app::LaunchMode::Settings);
    opts.location_picker_mode = (launch_mode == qiv::app::LaunchMode::LocationPicker);
    const bool utility_window_mode =
        opts.manager_mode || opts.settings_mode || opts.location_picker_mode;
    const std::filesystem::path instances_root = opts.instances_dir.empty()
                                                     ? default_instances_root()
                                                     : opts.instances_dir;
    const std::string settings_target_id =
        opts.instance_id.empty()
            ? qiv::app::InstanceManager(instances_root).resolve_preferred_instance_id()
            : opts.instance_id;

    // Auto-resolve staged AOSP 16 images when running `qivplayer.exe --instance <id>` directly
    // without --android-dir, while leaving Manager, Settings, --benchmark-frames, and --probe-interop clean.
    if (!utility_window_mode && !benchmark_mode && !opts.probe_interop &&
        opts.android_dir.empty() && opts.headless_opts.kernel_path.empty()) {
        const auto guessed_dir = default_android_dir_guess();
        const auto guessed_kernel = std::filesystem::path("build") / "guest" / "bzImage";
        std::error_code ec;
        if (std::filesystem::is_regular_file(guessed_dir / "system.erofs.img", ec) &&
            std::filesystem::is_regular_file(guessed_kernel, ec)) {
            opts.android_dir = guessed_dir;
        }
    }
    const bool show_fluent_top_bar = !utility_window_mode && (!benchmark_mode || !opts.android_dir.empty());

    // Single-instance window guards for standalone Manager and per-instance Settings windows.
    std::optional<qiv::app::WindowSingletonGuard> singleton_guard;
    if (opts.manager_mode) {
        bool focused_existing = false;
        singleton_guard = qiv::app::WindowSingletonGuard::try_acquire_or_focus(
            qiv::app::ipc_manager_mutex_name(instances_root),
            qiv::app::ipc_manager_hwnd_shm_name(instances_root),
            &focused_existing);
        if (!singleton_guard.has_value()) {
            return 0;
        }
    } else if (opts.settings_mode) {
        bool focused_existing = false;
        singleton_guard = qiv::app::WindowSingletonGuard::try_acquire_or_focus(
            qiv::app::ipc_settings_mutex_name(instances_root, settings_target_id),
            qiv::app::ipc_settings_hwnd_shm_name(instances_root, settings_target_id),
            &focused_existing);
        if (!singleton_guard.has_value()) {
            return 0;
        }
    } else if (opts.location_picker_mode) {
        bool focused_existing = false;
        singleton_guard = qiv::app::WindowSingletonGuard::try_acquire_or_focus(
            qiv::app::ipc_location_picker_mutex_name(instances_root, settings_target_id),
            qiv::app::ipc_location_picker_hwnd_shm_name(instances_root, settings_target_id),
            &focused_existing);
        if (!singleton_guard.has_value()) {
            return 0;
        }
    }

    // Enable Per-Monitor V2 DPI awareness BEFORE querying SPI_GETWORKAREA so work-area
    // dimensions are physical pixels matching Win32Window::create() on >100% display scaling.
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    qiv::shell::WindowConfig win_cfg{};
    std::optional<qiv::app::WindowRect> restored_win_rect;
    if (opts.manager_mode) {
        win_cfg.title = L"QivPlayer — Multi-Device Manager";
        win_cfg.width = 980;
        win_cfg.height = 640;
        win_cfg.min_track_width = 780;
        win_cfg.min_track_height = 520;
    } else if (opts.settings_mode) {
        win_cfg.title = L"QivPlayer — Device Settings";
        win_cfg.width = 960;
        win_cfg.height = 680;
        win_cfg.min_track_width = 760;
        win_cfg.min_track_height = 540;
    } else if (opts.location_picker_mode) {
        win_cfg.title = L"QivPlayer — Virtual Location";
        win_cfg.width = 980;
        win_cfg.height = 700;
        win_cfg.min_track_width = 760;
        win_cfg.min_track_height = 540;
    } else if (!opts.android_dir.empty()) {
        uint32_t target_guest_w = opts.android_profile_explicit
                                      ? ((opts.android_profile == qiv::app::AndroidProfile::Desktop) ? 1920u : 1280u)
                                      : hardware.default_width;
        uint32_t target_guest_h = opts.android_profile_explicit
                                      ? ((opts.android_profile == qiv::app::AndroidProfile::Desktop) ? 1080u : 720u)
                                      : hardware.default_height;
        if (opts.userdata_img_override.empty()) {
            const qiv::app::InstanceManager peek_mgr(instances_root);
            const std::string peek_id =
                opts.instance_id.empty() ? peek_mgr.resolve_preferred_instance_id() : opts.instance_id;
            if (auto loaded = peek_mgr.load_instance(peek_id); loaded.has_value()) {
                target_guest_w = loaded->width;
                target_guest_h = loaded->height;
                if (!benchmark_mode && loaded->remember_window_geometry &&
                    loaded->window_pos_x != INT32_MIN && loaded->window_client_w >= 320u &&
                    loaded->window_client_h >= 240u) {
                    const qiv::app::WindowRect saved{
                        loaded->window_pos_x, loaded->window_pos_y,
                        loaded->window_client_w, loaded->window_client_h};
                    RECT nc_rc{0, 0, 0, 0};
                    const UINT nc_dpi = GetDpiForSystem();
                    if (nc_dpi < 96u ||
                        !AdjustWindowRectExForDpi(&nc_rc, WS_OVERLAPPEDWINDOW, FALSE, 0, nc_dpi)) {
                        (void)AdjustWindowRectEx(&nc_rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
                    }
                    const uint32_t frame_w = static_cast<uint32_t>(std::max<LONG>(0, nc_rc.right - nc_rc.left));
                    const uint32_t frame_h = static_cast<uint32_t>(std::max<LONG>(0, nc_rc.bottom - nc_rc.top));
                    RECT probe_rc{
                        saved.x, saved.y,
                        saved.x + static_cast<LONG>(saved.client_w + frame_w),
                        saved.y + static_cast<LONG>(saved.client_h + frame_h)};
                    HMONITOR mon = MonitorFromRect(&probe_rc, MONITOR_DEFAULTTONULL);
                    if (mon != nullptr) {
                        MONITORINFO mi{};
                        mi.cbSize = sizeof(mi);
                        if (GetMonitorInfoW(mon, &mi) != FALSE) {
                            restored_win_rect =
                                qiv::app::validate_restored_window_rect(saved, mi.rcWork, frame_w, frame_h);
                        }
                    }
                }
            }
        }
        RECT work_area{0, 0, 1920, 1040};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0) == FALSE) {
            work_area = RECT{0, 0, 1920, 1040};
        }
        const uint32_t work_w = static_cast<uint32_t>(std::max<LONG>(640, work_area.right - work_area.left));
        const uint32_t work_h = static_cast<uint32_t>(std::max<LONG>(480, work_area.bottom - work_area.top));
        const UINT sys_dpi = GetDpiForSystem();
        const float sys_scale = (sys_dpi >= 96u) ? (static_cast<float>(sys_dpi) / 96.0f) : 1.0f;
        const uint32_t bar_h = show_fluent_top_bar
                                   ? qiv::shell::scale_px(qiv::shell::kDefaultTopBarHeight, sys_scale)
                                   : 0u;
        const uint32_t dock_w = show_fluent_top_bar
                                    ? qiv::shell::scale_px(qiv::shell::kDefaultRightDockWidth, sys_scale)
                                    : 0u;
        const auto [fit_w, fit_h] = qiv::shell::compute_fitted_window_client_size(
            target_guest_w, target_guest_h, bar_h, work_w, work_h, dock_w);
        win_cfg.width = restored_win_rect.has_value() ? restored_win_rect->client_w : fit_w;
        win_cfg.height = restored_win_rect.has_value() ? restored_win_rect->client_h : fit_h;
    } else {
        const UINT sys_dpi = GetDpiForSystem();
        const float sys_scale = (sys_dpi >= 96u) ? (static_cast<float>(sys_dpi) / 96.0f) : 1.0f;
        const uint32_t bar_h = show_fluent_top_bar
                                   ? qiv::shell::scale_px(qiv::shell::kDefaultTopBarHeight, sys_scale)
                                   : 0u;
        const uint32_t dock_w = show_fluent_top_bar
                                    ? qiv::shell::scale_px(qiv::shell::kDefaultRightDockWidth, sys_scale)
                                    : 0u;
        win_cfg.width = 1280u + dock_w;
        win_cfg.height = 720u + bar_h;
    }
    win_cfg.visible = !opts.probe_interop;

    auto win_res = qiv::shell::Win32Window::create(win_cfg);
    if (!win_res.has_value()) {
        std::fprintf(stderr, "Failed to create Win32 window: %s\n", win_res.error().c_str());
        return 1;
    }
    auto window = std::move(*win_res);
    if (restored_win_rect.has_value()) {
        window.set_window_position_and_client_size(
            restored_win_rect->x, restored_win_rect->y,
            restored_win_rect->client_w, restored_win_rect->client_h, true);
    }
    window.set_bring_to_front_message(qiv::app::ipc_bring_to_front_message());
    if (singleton_guard.has_value()) {
        singleton_guard->publish_hwnd(window.hwnd());
    }

    // Measure pure Win32 shell footprint BEFORE D3D11/DXGI/ImGui initialization.
    const auto pre_d3d11_mem = qiv::shell::query_process_memory();

    bool prefer_discrete_gpu = true;
    qiv::gfx::GfxBackendChoice startup_gfx_choice = opts.gfx_backend;
    if (!utility_window_mode && opts.userdata_img_override.empty()) {
        const qiv::app::InstanceManager peek_mgr(instances_root);
        const std::string peek_id =
            opts.instance_id.empty() ? peek_mgr.resolve_preferred_instance_id() : opts.instance_id;
        if (auto loaded = peek_mgr.load_instance(peek_id); loaded.has_value()) {
            prefer_discrete_gpu = loaded->prefer_discrete_gpu;
            if (!opts.gfx_backend_explicit) {
                if (auto parsed = qiv::gfx::parse_gfx_backend_choice(loaded->gfx_backend); parsed.has_value()) {
                    startup_gfx_choice = *parsed;
                }
            }
        }
    }
    const bool force_warp = (startup_gfx_choice == qiv::gfx::GfxBackendChoice::Software);

    auto sc_res = qiv::shell::D3D11SwapChain::create(
        window.hwnd(), window.client_width(), window.client_height(),
        opts.enable_d3d_debug, prefer_discrete_gpu && !force_warp, force_warp);
    if (!sc_res.has_value()) {
        std::fprintf(stderr, "Failed to initialize D3D11 swapchain: %s\n", sc_res.error().c_str());
        return 1;
    }
    auto swapchain = std::move(*sc_res);

    if (opts.probe_interop) {
        const auto probe = qiv::gfx::probe_dxgi_vulkan_interop(
            swapchain.device(), swapchain.adapter_info().luid, 256, 256);
        const bool ok = probe.vulkan_available && probe.luid_matched &&
                        probe.nt_handle_import_ok && probe.layout_transition_ok &&
                        probe.keyed_mutex_roundtrip_ok;
        std::printf(
            "vulkan_available=%s\nluid_matched=%s\nnt_handle_import_ok=%s\n"
            "layout_transition_ok=%s\nkeyed_mutex_roundtrip_ok=%s\n"
            "vk_device=%s\ndiagnostic=%s\n",
            probe.vulkan_available ? "true" : "false",
            probe.luid_matched ? "true" : "false",
            probe.nt_handle_import_ok ? "true" : "false",
            probe.layout_transition_ok ? "true" : "false",
            probe.keyed_mutex_roundtrip_ok ? "true" : "false",
            probe.vk_device_name.c_str(),
            probe.diagnostic.c_str());
        return ok ? 0 : 1;
    }

    qiv::shell::ImGuiOverlay overlay;
    if (!overlay.init(window.hwnd(), swapchain.device(), swapchain.context())) {
        std::fprintf(stderr, "Failed to initialize Dear ImGui overlay\n");
        return 1;
    }
    window.set_wndproc_hook([&overlay](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        return overlay.wndproc(hwnd, msg, wp, lp);
    });

    const std::filesystem::path effective_android_dir =
        opts.android_dir.empty() ? default_android_dir_guess() : opts.android_dir;
    const std::filesystem::path effective_kernel_path =
        opts.headless_opts.kernel_path.empty()
            ? (std::filesystem::path("build") / "guest" / "bzImage")
            : opts.headless_opts.kernel_path;
    const std::filesystem::path gms_overlay_path =
        resolve_gms_overlay_path(opts.gms_overlay_path, instances_root, effective_android_dir);

    qiv::app::InstanceManager instance_mgr(instances_root);
    qiv::app::InstanceLock active_lock;
    qiv::app::InstanceStopSignal active_stop_signal;
    std::optional<qiv::app::InstanceConfig> active_instance;
    std::optional<qiv::app::InstanceConfig> launch_instance_cfg;
    bool pending_mark_gms_booted = false;

    // Ensure at least one instance exists on first launch of Manager/Settings; never recreate
    // "default" if the user intentionally deleted it while keeping other instances.
    if (utility_window_mode && instance_mgr.list_instances().empty()) {
        const auto template_ud = effective_android_dir / "userdata.ext4.img";
        std::error_code ec;
        if (std::filesystem::is_regular_file(template_ud, ec)) {
            const qiv::shell::HardwareProfile* hw_defaults =
                opts.android_profile_explicit ? nullptr : &hardware;
            if (const auto def_res = instance_mgr.ensure_default_instance(
                    template_ud, opts.android_profile, hw_defaults);
                !def_res.has_value()) {
                std::fprintf(stderr, "[QivInstances] Warning: %s\n", def_res.error().c_str());
            }
        }
    }

    // Named Win32 IPC listeners for live cross-window synchronization.
    // Manager, Settings, and Emulator each listen on dedicated event names so signals never race.
    qiv::app::IpcSignalListener mgr_refresh_listener;
    qiv::app::IpcSignalListener settings_reload_listener;
    qiv::app::IpcSignalListener reload_listener;
    qiv::app::IpcSignalListener restart_listener;
    if (opts.manager_mode) {
        mgr_refresh_listener = qiv::app::IpcSignalListener::create(
            qiv::app::ipc_manager_refresh_event_name(instances_root));
    } else if (opts.settings_mode || opts.location_picker_mode) {
        settings_reload_listener = qiv::app::IpcSignalListener::create(
            qiv::app::ipc_settings_reload_event_name(instances_root, settings_target_id));
    } else if (opts.userdata_img_override.empty()) {
        const std::string emu_id =
            opts.instance_id.empty() ? instance_mgr.resolve_preferred_instance_id() : opts.instance_id;
        reload_listener = qiv::app::IpcSignalListener::create(
            qiv::app::ipc_reload_event_name(instances_root, emu_id));
        restart_listener = qiv::app::IpcSignalListener::create(
            qiv::app::ipc_restart_event_name(instances_root, emu_id));
    }

    // Optional live windowed WHPX guest + ANGLE/Vulkan zero-copy presentation mode.
    std::optional<qiv::shell::D3D11Compositor> compositor;
    qiv::gfx::FramePresenter presenter;
    std::unique_ptr<qiv::gpu_worker::GpuWorkerSupervisor> gpu_supervisor;
    std::unique_ptr<qiv::gfx::AngleBackend> angle_backend;
    std::unique_ptr<qiv::gfx::MfD3D11VideoBackend> video_backend;
    std::unique_ptr<qiv::gfx::VulkanBackend> vulkan_backend;
    std::optional<qiv::gfx::InteropProbeResult> startup_interop_probe;
    std::unique_ptr<qiv::vmm::Vm> vm;
    std::unique_ptr<qiv::devices::DeviceSet> devices;
    std::unique_ptr<qiv::app::PrivateAdbSupervisor> adb_supervisor;
    std::filesystem::path direct_adb_temp_dir;
    qiv::devices::VmBeforeDeviceSetGuard main_vm_dev_guard;

    struct VmBootResult {
        qiv::app::InstanceLock active_lock;
        qiv::app::InstanceStopSignal stop_signal;
        std::optional<qiv::app::InstanceConfig> active_instance;
        std::optional<qiv::app::InstanceConfig> launch_instance_cfg;
        bool pending_mark_gms_booted = false;
        std::optional<qiv::shell::D3D11Compositor> compositor;
        std::unique_ptr<qiv::gpu_worker::GpuWorkerSupervisor> gpu_supervisor;
        std::unique_ptr<qiv::gfx::AngleBackend> angle_backend;
        std::unique_ptr<qiv::gfx::MfD3D11VideoBackend> video_backend;
        std::unique_ptr<qiv::gfx::VulkanBackend> vulkan_backend;
        std::optional<qiv::gfx::InteropProbeResult> startup_interop_probe;
        std::unique_ptr<qiv::vmm::Vm> vm;
        std::unique_ptr<qiv::devices::DeviceSet> devices;
        std::unique_ptr<qiv::app::PrivateAdbSupervisor> adb_supervisor;
        std::filesystem::path direct_adb_temp_dir;
        qiv::app::RootMode active_root_mode = qiv::app::RootMode::Stock;
        uint64_t active_root_generation = 0u;
        std::string active_boot_id;
        std::string active_root_tuple_id;
        bool is_pending_root_activation = false;

        VmBootResult() = default;
        VmBootResult(const VmBootResult&) = delete;
        VmBootResult& operator=(const VmBootResult&) = delete;
        VmBootResult(VmBootResult&&) noexcept = default;
        VmBootResult& operator=(VmBootResult&&) noexcept = default;
        ~VmBootResult() {
            teardown();
        }

        void teardown() noexcept {
            {
                qiv::devices::VmBeforeDeviceSetGuard guard(vm.get(), nullptr);
                guard.teardown();
            }
            if (gpu_supervisor) {
                gpu_supervisor->attach_asg_device(nullptr);
            }
            if (devices && devices->asg_device() != nullptr) {
                devices->asg_device()->set_memtrack_query_callback({});
            }
            if (vulkan_backend) {
                vulkan_backend->set_asg_device(nullptr);
            }
            if (devices) {
                devices->stop();
                devices.reset();
            }
            if (video_backend) {
                video_backend->shutdown();
            }
            if (gpu_supervisor) {
                gpu_supervisor->shutdown();
            }
            if (vulkan_backend) {
                vulkan_backend->shutdown();
            }
            vm.reset();
            gpu_supervisor.reset();
            vulkan_backend.reset();
            video_backend.reset();
            angle_backend.reset();
            compositor.reset();
            if (adb_supervisor) {
                adb_supervisor->shutdown();
                adb_supervisor.reset();
            }
            if (!direct_adb_temp_dir.empty()) {
                std::error_code rm_ec;
                std::filesystem::remove_all(direct_adb_temp_dir, rm_ec);
                direct_adb_temp_dir.clear();
            }
            stop_signal.release();
            active_lock.release();
        }
    };

    qiv::input::KeymapProfile keymap = qiv::input::default_fps_profile();
    if (!opts.keymap_path.empty()) {
        auto km_res = qiv::input::load_keymap_file(opts.keymap_path);
        if (!km_res.has_value()) {
            std::fprintf(stderr, "Failed loading --keymap: %s\n", km_res.error().c_str());
            return 1;
        }
        keymap = *km_res;
    }

    const bool vm_window_mode =
        !utility_window_mode && (!opts.android_dir.empty() || !opts.headless_opts.kernel_path.empty());

    // Declared AFTER presenter and swapchain so any early return cancels/joins safely before teardown.
    qiv::app::BootWorker<VmBootResult> boot_worker;
    qiv::app::RootWorkspaceStore root_workspace_store(instance_mgr.developer_root());
    qiv::app::RootActivationController root_controller;
    const std::filesystem::path root_cache_dir =
        (instances_root.filename() == "instances")
            ? (instances_root.parent_path() / "root-cache")
            : (instances_root / "root-cache");
    qiv::app::RootMode active_root_mode = qiv::app::RootMode::Stock;
    uint64_t active_root_generation = 0u;
    std::string active_boot_id;
    std::string active_root_tuple_id;
    bool active_root_pending_activation = false;
    std::atomic<bool> active_root_committed{false};
    struct LiveRootProbeState {
        std::mutex mu;
        bool has_observation = false;
        qiv::app::RootProbeObservation obs{};
        std::chrono::steady_clock::time_point observed_at{};
        qiv::app::RootPhase phase = qiv::app::RootPhase::Off;
        qiv::app::RootErrorCode error_code = qiv::app::RootErrorCode::None;
        bool retryable = false;
    } live_root_probe;
    bool dev_root_probe_started = false;
    std::atomic<bool> dev_root_probe_cancel{false};
    std::thread dev_root_probe_thread;
    bool boot_adopted = false;
    bool boot_failed = false;
    std::chrono::steady_clock::time_point boot_android_start{};

    if (vm_window_mode) {
        const qiv::shell::AdapterInfo& adapter_info = swapchain.adapter_info();
        const LUID adapter_luid = adapter_info.luid;
        const auto shader_cache_dir = qiv::gfx::default_shader_cache_dir(
            adapter_luid, adapter_info.driver_version);
        ID3D11Device* const d3d_dev = swapchain.device();

        (void)boot_worker.start(
            [opts_copy = opts,
             launch_mode_copy = launch_mode,
             hardware_copy = hardware,
             adapter_info_copy = adapter_info,
             instances_root_copy = instances_root,
             kernel_path_copy = effective_kernel_path,
             gms_overlay_copy = gms_overlay_path,
             shader_cache_dir_copy = shader_cache_dir,
             adapter_luid,
             d3d_dev,
             &presenter](qiv::app::BootProgressSink& sink,
                         const std::atomic<bool>& cancel)
                -> std::expected<VmBootResult, std::string> {
                class InMemoryVerifiedLoader final : public qiv::vmm::VerifiedLoader {
                public:
                    InMemoryVerifiedLoader(
                        std::vector<uint8_t> bzimage,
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
                        return qiv::vmm::load_linux_64bit_from_bytes(
                            mem,
                            std::as_bytes(std::span<const uint8_t>(bzimage_)),
                            initramfs_,
                            cmdline_,
                            vcpu_count_,
                            committed_ram_bytes_);
                    }

                private:
                    std::vector<uint8_t> bzimage_;
                    std::vector<std::byte> initramfs_;
                    std::string cmdline_;
                    uint32_t vcpu_count_ = 2u;
                    uint64_t committed_ram_bytes_ = 0u;
                };

                VmBootResult out{};
                qiv::app::InstanceManager worker_mgr(instances_root_copy);
                auto hopts = opts_copy.headless_opts;
                std::optional<qiv::app::AndroidLaunchPlan> android_plan;
                std::optional<qiv::app::VerifiedManagedBootArtifacts> verified_artifacts;

                sink.update(qiv::app::BootStage::PreparingInstance, 0.12f,
                            "Preparing Android 16 instance...");
                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }

                if (!opts_copy.android_dir.empty()) {
                    const bool use_managed_instance = opts_copy.userdata_img_override.empty();
                    if (use_managed_instance) {
                        const std::string target_id =
                            opts_copy.instance_id.empty()
                                ? worker_mgr.resolve_preferred_instance_id()
                                : opts_copy.instance_id;
                        const qiv::shell::HardwareProfile* hw_defaults =
                            opts_copy.android_profile_explicit ? nullptr : &hardware_copy;
                        std::error_code def_ec;
                        const bool default_cfg_exists =
                            std::filesystem::is_regular_file(worker_mgr.config_path("default"), def_ec) && !def_ec;
                        def_ec.clear();
                        const bool default_userdata_exists =
                            std::filesystem::is_regular_file(worker_mgr.userdata_path("default"), def_ec) && !def_ec;
                        bool default_has_developer_dir = false;
                        if (default_cfg_exists && !default_userdata_exists) {
                            if (const auto def_cfg = worker_mgr.load_instance("default");
                                def_cfg.has_value() && qiv::app::is_valid_instance_uuid(def_cfg->instance_uuid)) {
                                const auto dev_dir = worker_mgr.developer_instance_dir(def_cfg->instance_uuid);
                                const DWORD dev_attrs = GetFileAttributesW(dev_dir.c_str());
                                if (dev_attrs != INVALID_FILE_ATTRIBUTES) {
                                    default_has_developer_dir = true;
                                } else {
                                    const DWORD err = GetLastError();
                                    default_has_developer_dir =
                                        (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND);
                                }
                            } else {
                                default_has_developer_dir = true;
                            }
                        }
                        const bool should_ensure_default = qiv::app::should_bootstrap_default_instance(
                            qiv::app::DefaultBootstrapInputs{
                                .target_id = target_id,
                                .default_cfg_exists = default_cfg_exists,
                                .default_userdata_exists = default_userdata_exists,
                                .instances_empty = worker_mgr.list_instances().empty(),
                                .force_stock_offline = opts_copy.force_stock_offline,
                                .activating_root_pending = !opts_copy.activate_root_pending_boot_id.empty(),
                                .default_has_developer_dir = default_has_developer_dir,
                            });
                        std::expected<qiv::app::InstanceConfig, std::string> cfg_res =
                            should_ensure_default
                                ? worker_mgr.ensure_default_instance(
                                      opts_copy.android_dir / "userdata.ext4.img",
                                      opts_copy.android_profile,
                                      hw_defaults)
                                : worker_mgr.load_instance(target_id);
                        if (!cfg_res.has_value()) {
                            return std::unexpected(
                                "Failed loading instance '" + target_id + "': " + cfg_res.error());
                        }
                        if (cancel.load(std::memory_order_acquire)) {
                            return std::unexpected("Cancelled");
                        }
                        auto lock_res = worker_mgr.acquire_lock(cfg_res->id);
                        if (!lock_res.has_value()) {
                            return std::unexpected(
                                "Cannot launch instance '" + cfg_res->id + "': " + lock_res.error());
                        }
                        out.active_lock = std::move(*lock_res);
                        if (auto sig_res = worker_mgr.create_stop_signal(cfg_res->id); sig_res.has_value()) {
                            out.stop_signal = std::move(*sig_res);
                        }
                        out.active_instance = *cfg_res;
                        qiv::app::InstanceConfig launch_cfg = *out.active_instance;
                        if (opts_copy.android_profile_explicit) {
                            launch_cfg.profile = opts_copy.android_profile;
                        }
                        if (opts_copy.vcpus_explicit) {
                            launch_cfg.vcpu_count = opts_copy.headless_opts.vcpu_count;
                        }
                        if (opts_copy.ram_mb_explicit) {
                            launch_cfg.ram_mb = opts_copy.headless_opts.ram_mb;
                        }
                        if (opts_copy.adb_port_explicit) {
                            launch_cfg.adb_port = opts_copy.headless_opts.adb_port;
                            launch_cfg.adb_enabled = (opts_copy.headless_opts.adb_port != 0u);
                        }
                        if (opts_copy.no_adb) {
                            launch_cfg.adb_enabled = false;
                        }
                        if (opts_copy.net_mode_override.has_value()) {
                            launch_cfg.net_mode = *opts_copy.net_mode_override;
                        }
                        std::error_code ec;
                        std::filesystem::path active_gms;
                        if constexpr (qiv::app::kExperimentalPlayFlowEnabled) {
                            if (!opts_copy.gms_overlay_path.empty()) {
                                active_gms = opts_copy.gms_overlay_path;
                            } else if (launch_cfg.gms_enabled &&
                                       std::filesystem::is_regular_file(gms_overlay_copy, ec)) {
                                active_gms = gms_overlay_copy;
                            }
                        } else if (launch_cfg.gms_enabled) {
                            std::fprintf(
                                stderr,
                                "[QivPolicy] Experimental Google Play overlay is disabled in public production "
                                "builds; booting clean AOSP base.\n");
                        }

                        const bool dev_root_allowed = qiv::app::is_developer_root_allowed_for_launch(
                            qiv::app::DeveloperLaunchEligibilityInputs{
                                .launch_mode = launch_mode_copy,
                                .headless = opts_copy.headless,
                                .has_userdata_override = !opts_copy.userdata_img_override.empty(),
                                .has_kernel_override = !opts_copy.headless_opts.kernel_path.empty(),
                                .has_initramfs_override = !opts_copy.headless_opts.initramfs_path.empty(),
                                .has_cmdline_override = opts_copy.cmdline_explicit,
                                .has_blk_override = !opts_copy.headless_opts.blk_disks.empty(),
                                .has_gms_override = !opts_copy.gms_overlay_path.empty(),
                                .has_explicit_android_dir_override = opts_copy.android_dir_explicit,
                            });

                        qiv::app::RootWorkspaceStore root_store(worker_mgr.developer_root());
                        if (opts_copy.force_stock_offline) {
                            auto stock_verified = qiv::app::prepare_verified_managed_boot_artifacts(
                                root_store,
                                worker_mgr,
                                out.active_instance->id,
                                opts_copy.android_dir,
                                {},
                                kernel_path_copy,
                                nullptr,
                                /*force_stock_offline=*/true);
                            if (!stock_verified.has_value()) {
                                return std::unexpected(
                                    "Offline Stock recovery failed (Stock disk was not recreated): " +
                                    stock_verified.error().message);
                            }
                            verified_artifacts = std::move(*stock_verified);
                            root_store.clear_live_status_snapshot(out.active_instance->instance_uuid);
                            out.active_root_mode = qiv::app::RootMode::Stock;
                        } else if (!opts_copy.activate_root_pending_boot_id.empty()) {
                            if (!dev_root_allowed) {
                                return std::unexpected(
                                    "Pending developer activation cannot be launched with headless mode or raw CLI overrides.");
                            }
                            if (!qiv::app::is_adb_ready_for_root_activation(
                                    launch_cfg.adb_enabled, launch_cfg.adb_port)) {
                                return std::unexpected(
                                    std::string(qiv::app::kEnableLocalAdbForRootGuidance));
                            }
                            if (!active_gms.empty()) {
                                return std::unexpected(
                                    "Pending developer activation cannot be launched with a GMS overlay attached.");
                            }
                            const auto pair_res = root_store.resolve_pending_boot_pair(
                                worker_mgr,
                                out.active_instance->id,
                                opts_copy.activate_root_pending_boot_id);
                            if (!pair_res.has_value() || !pair_res->boot_hashes.has_value()) {
                                return std::unexpected(
                                    "Pending developer boot pair unavailable: " +
                                    (pair_res.has_value() ? std::string("missing boot manifest")
                                                          : pair_res.error().message));
                            }
                            const auto& h = *pair_res->boot_hashes;
                            const qiv::app::RootTupleEntry* approved_tuple =
                                qiv::app::find_approved_root_tuple_for_hashes(
                                    h.kernel_sha256,
                                    h.system_sha256,
                                    h.vendor_sha256,
                                    h.ramdisk_sha256,
                                    h.initial_userdata_sha256);
                            if (approved_tuple == nullptr) {
                                return std::unexpected(
                                    "Pending developer root tuple is not approved by the built-in catalog.");
                            }
                            const auto dev_stage_dir =
                                qiv::app::resolve_developer_stage_dir(opts_copy.android_dir);
                            auto verified_res = qiv::app::prepare_verified_managed_boot_artifacts(
                                root_store,
                                worker_mgr,
                                out.active_instance->id,
                                opts_copy.android_dir,
                                dev_stage_dir,
                                kernel_path_copy,
                                approved_tuple,
                                /*force_stock_offline=*/false,
                                opts_copy.activate_root_pending_boot_id);
                            if (!verified_res.has_value()) {
                                return std::unexpected(
                                    "Verified pending developer boot preflight failed: " +
                                    verified_res.error().message);
                            }
                            verified_artifacts = std::move(*verified_res);
                            out.active_root_mode = qiv::app::RootMode::Developer;
                            out.active_root_generation = verified_artifacts->generation;
                            out.active_boot_id = opts_copy.activate_root_pending_boot_id;
                            out.active_root_tuple_id = approved_tuple->tuple_id;
                            out.is_pending_root_activation = true;
                        } else {
                            const auto root_insp = root_store.inspect(out.active_instance->instance_uuid);
                            if (!root_insp.has_value()) {
                                return std::unexpected(
                                    "Failed inspecting developer workspace: " + root_insp.error().message);
                            }
                            const bool is_dev_or_recovery =
                                root_insp->selected_mode == qiv::app::RootMode::Developer ||
                                root_insp->journal_corrupt ||
                                root_insp->pointer_ambiguous;

                            if (is_dev_or_recovery) {
                                if (!dev_root_allowed) {
                                    return std::unexpected(
                                        "Developer root mode cannot be launched with headless mode or raw CLI overrides.");
                                }
                                if (root_insp->journal_corrupt || root_insp->pointer_ambiguous) {
                                    return std::unexpected(
                                        "Developer workspace requires recovery. Use offline Stock recovery before launching.");
                                }
                                if (!active_gms.empty()) {
                                    return std::unexpected(
                                        "Developer root mode cannot be launched with a GMS overlay attached.");
                                }
                                const auto pair_res = root_store.resolve_boot_pair(
                                    worker_mgr,
                                    out.active_instance->id,
                                    opts_copy.android_dir / "android-ramdisk.cpio.gz");
                                if (!pair_res.has_value() || !pair_res->boot_hashes.has_value()) {
                                    return std::unexpected(
                                        "Developer root boot pair unavailable: " +
                                        (pair_res.has_value() ? std::string("missing boot manifest")
                                                              : pair_res.error().message));
                                }
                                const auto& h = *pair_res->boot_hashes;
                                const qiv::app::RootTupleEntry* approved_tuple =
                                    qiv::app::find_approved_root_tuple_for_hashes(
                                        h.kernel_sha256,
                                        h.system_sha256,
                                        h.vendor_sha256,
                                        h.ramdisk_sha256,
                                        h.initial_userdata_sha256);
                                if (approved_tuple == nullptr) {
                                    return std::unexpected(
                                        "Developer root tuple is not approved by the built-in catalog.");
                                }
                                const auto dev_stage_dir =
                                    qiv::app::resolve_developer_stage_dir(opts_copy.android_dir);
                                auto verified_res = qiv::app::prepare_verified_managed_boot_artifacts(
                                    root_store,
                                    worker_mgr,
                                    out.active_instance->id,
                                    opts_copy.android_dir,
                                    dev_stage_dir,
                                    kernel_path_copy,
                                    approved_tuple,
                                    /*force_stock_offline=*/false);
                                if (!verified_res.has_value()) {
                                    return std::unexpected(
                                        "Verified developer boot preflight failed: " +
                                        verified_res.error().message);
                                }
                                verified_artifacts = std::move(*verified_res);
                                out.active_root_mode = qiv::app::RootMode::Developer;
                                out.active_root_generation = verified_artifacts->generation;
                                out.active_boot_id = qiv::app::generate_instance_uuid();
                                out.active_root_tuple_id = approved_tuple->tuple_id;
                            } else {
                                auto stock_check = worker_mgr.load_stock_instance_strict(out.active_instance->id);
                                if (!stock_check.has_value()) {
                                    return std::unexpected(
                                        "Stock instance files missing: " + stock_check.error());
                                }
                            }
                        }

                        const std::filesystem::path plan_android_dir =
                            verified_artifacts.has_value()
                                ? verified_artifacts->android_dir
                                : opts_copy.android_dir;
                        const std::filesystem::path plan_userdata_path =
                            verified_artifacts.has_value()
                                ? verified_artifacts->userdata_img
                                : worker_mgr.userdata_path(out.active_instance->id);
                        auto plan_res = qiv::app::build_android_launch_plan(
                            plan_android_dir,
                            kernel_path_copy,
                            launch_cfg,
                            plan_userdata_path,
                            active_gms);
                        if (!plan_res.has_value()) {
                            return std::unexpected(
                                "Failed preparing Android launch plan: " + plan_res.error());
                        }
                        android_plan = std::move(*plan_res);
                        out.pending_mark_gms_booted =
                            !active_gms.empty() && !out.active_instance->gms_ever_booted;
                        hopts.adb_port = android_plan->adb_port;
                        out.launch_instance_cfg = std::move(launch_cfg);

                        if (!verified_artifacts.has_value() && active_gms.empty() &&
                            hopts.blk_disks.empty() &&
                            opts_copy.headless_opts.initramfs_path.empty()) {
                            if (const auto sp = qiv::app::ensure_userdata_sparse_size(
                                    android_plan->userdata_img, out.launch_instance_cfg->storage_gb);
                                !sp.has_value()) {
                                std::fprintf(stderr, "[QivStorage] Warning: %s\n", sp.error().c_str());
                            }
                            auto stock_verified = qiv::app::prepare_verified_managed_boot_artifacts(
                                root_store,
                                worker_mgr,
                                out.active_instance->id,
                                opts_copy.android_dir,
                                {},
                                kernel_path_copy,
                                nullptr,
                                /*force_stock_offline=*/true);
                            if (!stock_verified.has_value()) {
                                return std::unexpected(
                                    "Verified Stock boot preflight failed: " +
                                    stock_verified.error().message);
                            }
                            verified_artifacts = std::move(*stock_verified);
                            root_store.clear_live_status_snapshot(out.active_instance->instance_uuid);
                            out.active_root_mode = qiv::app::RootMode::Stock;
                        }
                    } else {
                        qiv::app::InstanceConfig direct_cfg{};
                        if (!opts_copy.android_profile_explicit) {
                            qiv::app::apply_hardware_defaults(direct_cfg, hardware_copy);
                        } else {
                            direct_cfg.profile = opts_copy.android_profile;
                            direct_cfg.vcpu_count =
                                (opts_copy.android_profile == qiv::app::AndroidProfile::Desktop) ? 4u : 2u;
                            direct_cfg.ram_mb =
                                (opts_copy.android_profile == qiv::app::AndroidProfile::Desktop) ? 4096u : 2048u;
                            direct_cfg.storage_gb =
                                (opts_copy.android_profile == qiv::app::AndroidProfile::Desktop) ? 64u : 16u;
                            direct_cfg.width =
                                (opts_copy.android_profile == qiv::app::AndroidProfile::Desktop) ? 1920u : 1280u;
                            direct_cfg.height =
                                (opts_copy.android_profile == qiv::app::AndroidProfile::Desktop) ? 1080u : 720u;
                            direct_cfg.dpi = qiv::app::compute_recommended_dpi(direct_cfg.width, direct_cfg.height);
                            direct_cfg.refresh_hz = 60u;
                        }
                        if (opts_copy.vcpus_explicit) {
                            direct_cfg.vcpu_count = opts_copy.headless_opts.vcpu_count;
                        }
                        if (opts_copy.ram_mb_explicit) {
                            direct_cfg.ram_mb = opts_copy.headless_opts.ram_mb;
                        }
                        direct_cfg.adb_port = opts_copy.headless_opts.adb_port;
                        direct_cfg.adb_enabled = !opts_copy.no_adb && (opts_copy.headless_opts.adb_port != 0u);
                        direct_cfg.net_mode =
                            opts_copy.net_mode_override.value_or(qiv::app::NetMode::Wifi);
                        direct_cfg.gms_enabled =
                            qiv::app::kExperimentalPlayFlowEnabled && !opts_copy.gms_overlay_path.empty();
                        const std::filesystem::path direct_gms =
                            qiv::app::kExperimentalPlayFlowEnabled ? opts_copy.gms_overlay_path
                                                                   : std::filesystem::path{};
                        auto plan_res = qiv::app::build_android_launch_plan(
                            opts_copy.android_dir,
                            kernel_path_copy,
                            direct_cfg,
                            opts_copy.userdata_img_override,
                            direct_gms);
                        if (!plan_res.has_value()) {
                            return std::unexpected(
                                "Failed preparing Android launch plan: " + plan_res.error());
                        }
                        android_plan = std::move(*plan_res);
                        hopts.adb_port = android_plan->adb_port;
                        out.launch_instance_cfg = std::move(direct_cfg);
                    }

                    hopts.kernel_path = android_plan->kernel_path;
                    if (opts_copy.headless_opts.initramfs_path.empty()) {
                        hopts.initramfs_path = android_plan->ramdisk_path;
                    }
                    if (!opts_copy.cmdline_explicit) {
                        hopts.cmdline = android_plan->cmdline;
                    }
                    if (!opts_copy.vcpus_explicit) {
                        hopts.vcpu_count = android_plan->vcpu_count;
                    }
                    if (!opts_copy.ram_mb_explicit) {
                        hopts.ram_mb = android_plan->initial_ram_mb;
                    }
                    if (!verified_artifacts.has_value() &&
                        out.active_instance.has_value() && out.launch_instance_cfg.has_value()) {
                        if (const auto sp = qiv::app::ensure_userdata_sparse_size(
                                android_plan->userdata_img, out.launch_instance_cfg->storage_gb);
                            !sp.has_value()) {
                            std::fprintf(stderr, "[QivStorage] Warning: %s\n", sp.error().c_str());
                        }
                    }
                    if (!verified_artifacts.has_value() && hopts.blk_disks.empty()) {
                        hopts.blk_disks.push_back({android_plan->system_img, true});
                        hopts.blk_disks.push_back({android_plan->vendor_img, true});
                        hopts.blk_disks.push_back({android_plan->userdata_img, false});
                        if (!android_plan->gms_overlay_img.empty()) {
                            hopts.blk_disks.push_back({android_plan->gms_overlay_img, true});
                        }
                    }
                }

                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }

                sink.update(qiv::app::BootStage::InitializingGraphics, 0.38f,
                            "Initializing Vulkan / ANGLE graphics...");
                auto comp_res = qiv::shell::D3D11Compositor::create(d3d_dev);
                if (!comp_res.has_value()) {
                    return std::unexpected(
                        "Failed to initialize D3D11 compositor: " + comp_res.error());
                }
                out.compositor.emplace(std::move(*comp_res));

                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }
                const uint64_t shader_cache_cap_bytes =
                    out.launch_instance_cfg.has_value()
                        ? (static_cast<uint64_t>(std::clamp(out.launch_instance_cfg->shader_cache_max_mb, 64u, 2048u)) *
                           1024ULL * 1024ULL)
                        : qiv::gfx::ShaderDiskCache::kDefaultMaxBytes;

                const std::string_view instance_gfx =
                    out.launch_instance_cfg.has_value()
                        ? std::string_view(out.launch_instance_cfg->gfx_backend)
                        : std::string_view{};
                const qiv::gfx::GfxBackendChoice requested_gfx =
                    opts_copy.gfx_backend_explicit
                        ? opts_copy.gfx_backend
                        : qiv::gfx::parse_gfx_backend_choice(instance_gfx).value_or(opts_copy.gfx_backend);
                const auto prelim_gpu_plan = qiv::gfx::resolve_cross_vendor_gpu_plan(
                    adapter_info_copy, requested_gfx, opts_copy.angle_sub_backend,
                    hardware_copy.prefer_angle_auto, /*vulkan_interop_ok=*/true);
                bool interop_ok = false;
                if (!adapter_info_copy.is_software &&
                    (prelim_gpu_plan.enable_vulkan || prelim_gpu_plan.allow_angle_vulkan)) {
                    sink.update(qiv::app::BootStage::InitializingGraphics, 0.52f,
                                "Probing Vulkan / DXGI zero-copy interop...");
                    const auto probe_d3d = create_isolated_probe_d3d11_device(adapter_luid);
                    out.startup_interop_probe = qiv::gfx::probe_dxgi_vulkan_interop(
                        probe_d3d ? probe_d3d.Get() : d3d_dev, adapter_luid, 128, 128);
                    interop_ok = out.startup_interop_probe->vulkan_available &&
                                 out.startup_interop_probe->luid_matched &&
                                 out.startup_interop_probe->nt_handle_import_ok &&
                                 out.startup_interop_probe->layout_transition_ok &&
                                 out.startup_interop_probe->keyed_mutex_roundtrip_ok;
                }
                const auto final_gpu_plan = qiv::gfx::resolve_cross_vendor_gpu_plan(
                    adapter_info_copy, requested_gfx, opts_copy.angle_sub_backend,
                    hardware_copy.prefer_angle_auto, interop_ok);
                const bool enable_vulkan_final =
                    !cancel.load(std::memory_order_acquire) && final_gpu_plan.enable_vulkan;

                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }

                const bool use_in_process_gpu =
#if QIV_IS_PUBLIC_RELEASE_BUILD
                    false;
#else
                    opts_copy.in_process_gpu;
#endif
                if (!use_in_process_gpu) {
                    qiv::gpu_worker::GpuWorkerConfig gcfg{};
                    gcfg.ui_d3d_device = d3d_dev;
                    gcfg.adapter_luid = adapter_luid;
                    gcfg.presenter = &presenter;
                    gcfg.shader_cache_dir = shader_cache_dir_copy;
                    gcfg.shader_cache_max_bytes = shader_cache_cap_bytes;
                    gcfg.enable_vulkan = enable_vulkan_final;
                    gcfg.angle_sub_backend = final_gpu_plan.angle_mode;
                    gcfg.enable_sandbox = true;
                    auto sup_res = qiv::gpu_worker::GpuWorkerSupervisor::create(gcfg);
                    if (!sup_res.has_value()) {
                        return std::unexpected(
                            "Failed to start sandboxed GPU worker: " + sup_res.error());
                    }
                    out.gpu_supervisor = std::move(*sup_res);
                } else {
                    auto angle_res = qiv::gfx::AngleBackend::create(
                        d3d_dev, &presenter, {}, shader_cache_dir_copy, shader_cache_cap_bytes,
                        {}, {}, final_gpu_plan.angle_mode);
                    if (!angle_res.has_value()) {
                        return std::unexpected(
                            "Failed to initialize ANGLE backend: " + angle_res.error());
                    }
                    out.angle_backend = std::move(*angle_res);
                    if (enable_vulkan_final) {
                        auto vk_res = qiv::gfx::VulkanBackend::create(
                            d3d_dev, adapter_luid, &presenter, nullptr, shader_cache_dir_copy, shader_cache_cap_bytes);
                        if (vk_res.has_value()) {
                            out.vulkan_backend = std::move(*vk_res);
                        } else {
                            std::fprintf(stderr,
                                         "[QivGfx] VulkanBackend unavailable (%s); falling back to ANGLE D3D11\n",
                                         vk_res.error().c_str());
                        }
                    }
                }

                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }

                sink.update(qiv::app::BootStage::StartingHypervisor, 0.68f,
                            "Starting WHPX hypervisor...");
                qiv::vmm::VmConfig vcfg{};
                vcfg.bzimage_path = hopts.kernel_path;
                vcfg.initramfs_path = hopts.initramfs_path;
                if (hopts.adb_port != 0u && android_plan.has_value()) {
                    const auto adb_exe = qiv::app::find_host_adb_executable();
                    if (!adb_exe.empty()) {
                        std::filesystem::path adb_home;
                        if (out.active_instance.has_value()) {
                            adb_home = worker_mgr.instance_dir(out.active_instance->id) / "adb_home";
                        } else {
                            std::error_code tmp_ec;
                            const auto temp_root = std::filesystem::temp_directory_path(tmp_ec);
                            if (!tmp_ec) {
                                auto temp_res = qiv::app::create_unique_private_adb_temp_dir(
                                    temp_root, L"qiv_direct_adb");
                                if (temp_res.has_value()) {
                                    out.direct_adb_temp_dir = std::move(*temp_res);
                                    adb_home = out.direct_adb_temp_dir;
                                } else {
                                    std::fprintf(stderr,
                                                 "[QivADB] Warning: private temp dir unavailable (%s)\n",
                                                 temp_res.error().c_str());
                                }
                            }
                        }
                        if (!adb_home.empty()) {
                            qiv::app::PrivateAdbConfig adb_cfg{};
                            adb_cfg.adb_exe = adb_exe;
                            adb_cfg.key_home_dir = adb_home;
                            adb_cfg.server_port = 0u;
                            auto sup_res = qiv::app::PrivateAdbSupervisor::create(std::move(adb_cfg));
                            if (sup_res.has_value()) {
                                out.adb_supervisor = std::move(*sup_res);
                            } else {
                                if (!out.direct_adb_temp_dir.empty()) {
                                    std::error_code rm_ec;
                                    std::filesystem::remove_all(out.direct_adb_temp_dir, rm_ec);
                                    out.direct_adb_temp_dir.clear();
                                }
                                std::fprintf(stderr,
                                             "[QivADB] Warning: private ADB supervisor unavailable (%s)\n",
                                             sup_res.error().c_str());
                            }
                        }
                    }
                    if (out.adb_supervisor) {
                        const auto pub_path = out.adb_supervisor->pubkey_path();
                        if (!pub_path.empty()) {
                            auto ov = qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(pub_path);
                            if (ov.has_value()) {
                                vcfg.extra_initramfs_cpio = std::move(*ov);
                            } else {
                                std::fprintf(stderr,
                                             "[QivADB] Warning: private adbkey.pub invalid (%s)\n",
                                             ov.error().c_str());
                            }
                        } else {
                            std::fprintf(stderr,
                                         "[QivADB] Warning: private adbkey.pub not found under '%s'\n",
                                         out.adb_supervisor->key_home_dir().string().c_str());
                        }
                    } else if (adb_exe.empty()) {
                        // Fallback only when adb.exe was unavailable and no PrivateAdbSupervisor started (Ruling 4).
                        vcfg.extra_initramfs_cpio = qiv::vmm::load_local_adb_key_initramfs_overlay();
                    }
                }
                vcfg.cmdline = hopts.cmdline;
                if (android_plan.has_value()) {
                    const bool vk_active = out.gpu_supervisor
                                               ? out.gpu_supervisor->vulkan_active()
                                               : (out.vulkan_backend != nullptr);
                    const uint32_t guest_vk_api = out.gpu_supervisor
                                                      ? out.gpu_supervisor->guest_vk_api_version()
                                                      : (out.vulkan_backend ? out.vulkan_backend->api_version() : 0u);
                    const uint32_t guest_gles_ver = out.gpu_supervisor
                                                        ? out.gpu_supervisor->guest_gles_version()
                                                        : (out.angle_backend ? out.angle_backend->backed_gles_version() : 0x30000u);
                    qiv::app::append_gfx_sku_cmdline(vcfg.cmdline, vk_active, guest_vk_api);
                    qiv::app::append_gles_version_cmdline(vcfg.cmdline, guest_gles_ver);
                }
                if (opts_copy.autostart_triangle &&
                    vcfg.cmdline.find("qiv.autostart=gles_triangle") == std::string::npos) {
                    vcfg.cmdline += " qiv.autostart=gles_triangle";
                }
                vcfg.vcpu_count = hopts.vcpu_count;
                vcfg.initial_ram_bytes = static_cast<uint64_t>(hopts.ram_mb) << 20;
                const uint64_t planned_max = android_plan.has_value()
                                                 ? (static_cast<uint64_t>(android_plan->max_ram_mb) << 20)
                                                 : (512ULL << 20);
                vcfg.max_ram_bytes = std::max<uint64_t>(vcfg.initial_ram_bytes, planned_max);
                vcfg.serial_tx_cb = [](uint8_t ch) {
                    std::fputc(static_cast<int>(ch), stdout);
                    if (ch == '\n') {
                        std::fflush(stdout);
                    }
                };

                std::unique_ptr<InMemoryVerifiedLoader> verified_loader;
                if (verified_artifacts.has_value()) {
                    const auto base_rd_bytes = std::as_bytes(
                        std::span<const uint8_t>(verified_artifacts->verified_ramdisk));
                    std::vector<std::byte> combined_initramfs;
                    if (!vcfg.extra_initramfs_cpio.empty()) {
                        combined_initramfs = qiv::vmm::concat_initramfs_cpio(
                            base_rd_bytes, vcfg.extra_initramfs_cpio);
                    } else {
                        combined_initramfs.assign(base_rd_bytes.begin(), base_rd_bytes.end());
                    }
                    vcfg.bzimage_path.clear();
                    vcfg.initramfs_path.clear();
                    vcfg.extra_initramfs_cpio.clear();
                    verified_loader = std::make_unique<InMemoryVerifiedLoader>(
                        std::move(verified_artifacts->verified_bzimage),
                        std::move(combined_initramfs),
                        vcfg.cmdline,
                        vcfg.vcpu_count,
                        vcfg.initial_ram_bytes);
                    vcfg.verified_loader = verified_loader.get();
                }

                auto vm_res = qiv::vmm::Vm::create_and_load(vcfg);
                if (!vm_res.has_value()) {
                    return std::unexpected("Failed to create guest VM: " + vm_res.error());
                }
                out.vm = std::move(*vm_res);

                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }

                sink.update(qiv::app::BootStage::StartingHypervisor, 0.78f,
                            "Attaching paravirtual devices...");
                qiv::devices::DeviceSetConfig dcfg{};
                for (const auto& blk : hopts.blk_disks) {
                    dcfg.blk_disks.push_back({blk.path, blk.read_only});
                }
                dcfg.enable_adb = (hopts.adb_port != 0u);
                dcfg.adb_port = hopts.adb_port;
                dcfg.enable_balloon = true;
                dcfg.enable_touch = true;
                dcfg.enable_audio =
                    !(out.launch_instance_cfg.has_value() && out.launch_instance_cfg->audio_disabled);
                dcfg.audio_enable_wasapi = true;
                dcfg.audio_initial_muted =
                    out.launch_instance_cfg.has_value() ? out.launch_instance_cfg->audio_muted : false;
                dcfg.audio_enable_capture = dcfg.enable_audio;
                dcfg.audio_output_endpoint_id =
                    out.launch_instance_cfg.has_value()
                        ? qiv::app::sanitize_audio_endpoint_id(out.launch_instance_cfg->audio_output_device_id)
                        : std::string("default");
                dcfg.audio_input_endpoint_id =
                    out.launch_instance_cfg.has_value()
                        ? qiv::app::sanitize_audio_endpoint_id(out.launch_instance_cfg->audio_input_device_id)
                        : std::string("default");
                dcfg.enable_camera = true;
                dcfg.camera_initial_source =
                    out.launch_instance_cfg.has_value()
                        ? qiv::app::sanitize_camera_source(out.launch_instance_cfg->camera_source)
                        : std::string("auto_webcam");
                dcfg.camera_initial_media_path =
                    out.launch_instance_cfg.has_value()
                        ? qiv::app::sanitize_camera_media_path(out.launch_instance_cfg->camera_media_path)
                        : std::string();
                dcfg.enable_gnss = true;
                if (out.launch_instance_cfg.has_value()) {
                    dcfg.gnss_cfg = build_gnss_device_config(*out.launch_instance_cfg);
                }
                qiv::gfx::IVideoColorBufferImporter* video_importer =
                    out.gpu_supervisor
                        ? static_cast<qiv::gfx::IVideoColorBufferImporter*>(out.gpu_supervisor.get())
                        : static_cast<qiv::gfx::IVideoColorBufferImporter*>(out.angle_backend.get());
                if (video_importer != nullptr && !adapter_info_copy.is_software) {
                    LUID vid_luid = adapter_luid;
                    (void)video_importer->get_adapter_luid(vid_luid);
                    if (auto vres = qiv::gfx::MfD3D11VideoBackend::create(video_importer, vid_luid);
                        vres.has_value()) {
                        out.video_backend = std::move(*vres);
                    }
                }
                dcfg.enable_video = true;
                dcfg.video_backend = out.video_backend.get();
                dcfg.enable_net = true;
                if (out.launch_instance_cfg.has_value()) {
                    dcfg.net_cfg.guest_mac = out.launch_instance_cfg->mac_addr;
                }
                if (android_plan.has_value()) {
                    dcfg.balloon_min_committed_slabs = android_plan->min_committed_slabs;
                }
                if (out.gpu_supervisor) {
                    dcfg.asg_external_worker = out.gpu_supervisor.get();
                } else {
                    dcfg.asg_session_factory = out.vulkan_backend
                                                   ? out.vulkan_backend->create_session_factory(out.angle_backend.get())
                                                   : out.angle_backend->create_session_factory();
                }

                std::expected<std::unique_ptr<qiv::devices::DeviceSet>, std::string> ds_res =
                    std::unexpected(std::string("uninitialized DeviceSet"));
                if (verified_artifacts.has_value()) {
                    dcfg.blk_disks.clear();
                    ds_res = qiv::devices::DeviceSet::attach_verified(
                        *out.vm, dcfg, std::move(verified_artifacts->adopted_blks));
                } else {
                    ds_res = qiv::devices::DeviceSet::create(*out.vm, dcfg);
                }
                if (!ds_res.has_value()) {
                    return std::unexpected("Failed to attach paravirt devices: " + ds_res.error());
                }
                out.devices = std::move(*ds_res);
                if (out.gpu_supervisor && out.devices->asg_device() != nullptr) {
                    out.gpu_supervisor->attach_asg_device(out.devices->asg_device());
                } else if (out.devices->asg_device() != nullptr) {
                    if (out.vulkan_backend) {
                        out.vulkan_backend->set_asg_device(out.devices->asg_device());
                    }
                    auto* angle_raw = out.angle_backend.get();
                    auto* vk_raw = out.vulkan_backend.get();
                    out.devices->asg_device()->set_memtrack_query_callback(
                        [angle_raw, vk_raw](uint32_t uid, uint64_t& gl_b, uint64_t& gfx_b) -> bool {
                            gl_b = (angle_raw != nullptr) ? angle_raw->uid_color_buffer_bytes(uid) : 0ULL;
                            gfx_b = (vk_raw != nullptr) ? vk_raw->uid_vram_bytes(uid) : 0ULL;
                            return true;
                        });
                }

                if (cancel.load(std::memory_order_acquire)) {
                    return std::unexpected("Cancelled");
                }

                out.devices->start();
                out.vm->start();
                return out;
            },
            qiv::app::BootStage::BootingAndroid);
    }

    qiv::shell::HudState hud{};
    hud.visible = false; // Consumer mode: Telemetry HUD hidden by default until F2.
    hud.manager_mode = opts.manager_mode;
    hud.settings_mode = opts.settings_mode;
    hud.location_picker_mode = opts.location_picker_mode;
    hud.dark_theme = qiv::app::load_ui_preferences(instances_root).dark_theme;
    hud.has_vm_session = vm_window_mode;
    hud.toolbar_visible = show_fluent_top_bar;
    hud.top_bar_height = show_fluent_top_bar ? qiv::shell::kDefaultTopBarHeight : 0u;
    hud.pre_d3d11_mem = pre_d3d11_mem;
    hud.hardware = hardware;
    hud.adapter = swapchain.adapter_info();
    hud.vsync = !opts.uncapped;
    hud.tearing_supported = swapchain.tearing_supported();
    if (vm_window_mode) {
        hud.boot.active = true;
        hud.boot.progress = 0.05f;
        hud.boot.title = "QivPlayer";
        hud.boot.stage_text = "Preparing Android 16 instance...";
        if (!opts.instance_id.empty()) {
            hud.active_instance_id = opts.instance_id;
        }
    }
    {
        std::error_code ec;
        hud.gms.overlay_present = std::filesystem::is_regular_file(gms_overlay_path, ec);
    }
    auto is_instance_running_or_restarting = [&](std::string_view id) -> bool {
        return instance_mgr.is_instance_running(id) ||
               qiv::app::is_ipc_presence_active(
                   qiv::app::ipc_restarting_event_name(instances_root, id));
    };

    auto populate_hud_webcams = [&](qiv::shell::HudState& target_hud) {
        target_hud.host_webcams.clear();
        for (const auto& cam : qiv::devices::enumerate_host_webcams()) {
            target_hud.host_webcams.push_back({cam.id, cam.friendly_name});
        }
    };

    auto populate_hud_audio_endpoints = [&](qiv::shell::HudState& target_hud) {
        target_hud.host_audio_outputs.clear();
        for (const auto& ep : qiv::devices::enumerate_audio_endpoints(false)) {
            target_hud.host_audio_outputs.push_back({ep.id, ep.friendly_name, ep.is_default});
        }
        target_hud.host_audio_inputs.clear();
        for (const auto& ep : qiv::devices::enumerate_audio_endpoints(true)) {
            target_hud.host_audio_inputs.push_back({ep.id, ep.friendly_name, ep.is_default});
        }
    };

    std::unique_ptr<qiv::app::MapGeoClient> map_geo_client;
    std::unique_ptr<qiv::shell::MapPickerView> map_picker_view;
    if (opts.location_picker_mode) {
        hud.active_instance_id = settings_target_id;
        map_geo_client = std::make_unique<qiv::app::MapGeoClient>();
        map_picker_view = std::make_unique<qiv::shell::MapPickerView>();
        map_picker_view->init(swapchain.device());
        map_geo_client->start(instances_root / ".map_tile_cache");
        if (auto loaded = instance_mgr.load_instance(settings_target_id); loaded.has_value()) {
            hud.active_instance_name = loaded->name;
            map_picker_view->set_instance_label(loaded->name);
            map_picker_view->state().set_center(loaded->gnss_latitude, loaded->gnss_longitude);
            map_picker_view->state().set_pin(
                loaded->gnss_latitude, loaded->gnss_longitude,
                loaded->gnss_altitude_m, loaded->gnss_preset_id);
            map_picker_view->set_auto_ip_center(loaded->gnss_use_ip_center);
            const std::wstring wtitle =
                L"QivPlayer — Virtual Location (" + utf8_to_wide(loaded->name) + L")";
            SetWindowTextW(window.hwnd(), wtitle.c_str());
            if (loaded->gnss_use_ip_center) {
                map_geo_client->request_approximate_ip_location();
            }
        }
    }

    hud.instances = build_instance_cards(instance_mgr, "");
    if (opts.settings_mode) {
        populate_hud_webcams(hud);
        populate_hud_audio_endpoints(hud);
        hud.active_instance_id = settings_target_id;
        hud.target_instance_running = is_instance_running_or_restarting(settings_target_id);
        for (const auto& card : hud.instances) {
            if (card.id == settings_target_id) {
                qiv::shell::populate_draft_from_card(hud.settings_draft, card);
                hud.active_instance_name = card.display_name;
                hud.active_camera_source = card.camera_source;
                hud.gms.target_instance_id = card.id;
                hud.gms.enabled_for_instance = card.gms_enabled;
                hud.gms.instance_gms_ever_booted = card.gms_ever_booted;
                const std::wstring wtitle = L"QivPlayer — Settings (" + utf8_to_wide(card.display_name) + L")";
                SetWindowTextW(window.hwnd(), wtitle.c_str());
                break;
            }
        }
    }
    hud.active_keymap = keymap;
    if (!opts.keymap_path.empty()) {
        hud.active_keymap_name = opts.keymap_path.stem().string();
    }
    hud.keymap_profiles = qiv::input::list_keymap_profiles(qiv::input::default_keymaps_dir());

    bool screenshot_requested_hotkey = false;
    bool fullscreen_requested_hotkey = false;
    std::unique_ptr<qiv::input::RawInputBridge> input_bridge;
    qiv::app::AppTabBridge app_tab_bridge;
    uint64_t last_app_tab_rev = 0u;

    window.set_wndproc_hook([&overlay, &hud, &input_bridge, &fullscreen_requested_hotkey, &app_tab_bridge](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> std::optional<LRESULT> {
        // Review Focus #4: Route key capture directly to KeymapEditor before Android / ImGui.
        if (overlay.is_keymap_editor_open() && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
            if (overlay.on_keymap_key_capture(static_cast<uint32_t>(wp))) {
                return 0;
            }
        }
        if (msg == WM_LBUTTONUP || msg == WM_KEYUP) {
            app_tab_bridge.notify_user_interaction();
        }
        if (!overlay.is_keymap_editor_open() && !hud.manager_mode &&
            !hud.settings_mode && !hud.location_picker_mode &&
            msg == WM_KEYDOWN && wp == VK_F11 && ((lp & (1LL << 30)) == 0) &&
            !input_bridge) {
            fullscreen_requested_hotkey = true;
            return 0;
        }
        const bool aim_locked = input_bridge && input_bridge->mode() == qiv::input::InputMode::AimLocked;
        const bool focus_lifecycle_msg = (msg == WM_KILLFOCUS || msg == WM_ACTIVATE);
        const bool any_ui = hud.visible || hud.toolbar_visible || hud.manager_mode ||
                            hud.settings_mode || hud.location_picker_mode ||
                            hud.boot.active || hud.show_gms_modal ||
                            overlay.is_keymap_editor_open();
        if ((focus_lifecycle_msg || !aim_locked) && any_ui) {
            if (auto res = overlay.wndproc(hwnd, msg, wp, lp); res.has_value() && !focus_lifecycle_msg) {
                return res;
            }
        }
        if (input_bridge && !hud.boot.active && !overlay.is_keymap_editor_open()) {
            if (auto res = input_bridge->handle_message(hwnd, msg, wp, lp); res.has_value()) {
                return res;
            }
        }
        return std::nullopt;
    });

    qiv::shell::FrameTimeTracker tracker;
    const float clear_rgba_dark[4] = {0.06f, 0.08f, 0.12f, 1.0f};
    const float clear_rgba_light[4] = {0.96f, 0.97f, 0.98f, 1.0f};

    using Clock = std::chrono::steady_clock;
    const auto app_start = Clock::now();
    auto prev_frame = app_start;
    auto last_mem_poll = prev_frame;
    hud.current_mem = qiv::shell::query_process_memory();

    auto set_toast = [&](std::string msg, double duration_s = 4.0) {
        hud.toast_message = std::move(msg);
        hud.toast_expires_at_s = hud.now_s + duration_s;
    };

    BackgroundToolRunner tool_runner;
    qiv::app::GmsOverlayInstaller gms_installer;
    bool gms_completion_handled = false;
    std::string gms_install_target_id;
    bool restart_on_exit = false;
    bool restart_force_stock_offline = false;
    uint32_t next_reboot_count = 0u;
    bool vm_exit_handled = false;

    std::unique_ptr<BalloonHudWorker> balloon_hud_worker;
    bool slabs_currently_pinned = false;
    bool pending_live_reload_after_boot = false;

    enum class RootPostAction : uint8_t {
        None = 0,
        BootStockIfClean,
        BootStockForceOffline,
    };
    struct RootUiDiskSnapshot {
        std::string instance_id;
        std::string instance_uuid;
        std::string display_name;
        std::optional<qiv::app::RootWorkspaceInspection> inspection;
        std::optional<qiv::app::RootLiveStatusRead> live_status;
        bool running_or_restarting = false;
        uint64_t developer_workspace_bytes = 0u;
        bool tuple_supported = false;
        std::string tuple_id;
        std::string magisk_version;
        std::string qivroot_version;
        uint64_t required_disk_bytes = 0u;
    };
    class RootUiRefreshWorker {
    public:
        RootUiRefreshWorker(
            qiv::app::InstanceManager& mgr,
            qiv::app::RootWorkspaceStore& store,
            std::filesystem::path instances_root_p,
            std::filesystem::path android_dir_p,
            std::filesystem::path kernel_path_p,
            bool periodic_poll)
            : mgr_(mgr),
              store_(store),
              instances_root_(std::move(instances_root_p)),
              android_dir_(std::move(android_dir_p)),
              kernel_path_(std::move(kernel_path_p)),
              periodic_poll_(periodic_poll) {
            worker_ = std::thread([this]() { run(); });
        }
        ~RootUiRefreshWorker() noexcept { stop(); }
        RootUiRefreshWorker(const RootUiRefreshWorker&) = delete;
        RootUiRefreshWorker& operator=(const RootUiRefreshWorker&) = delete;

        void request_refresh(const std::string& target_id) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                target_id_ = target_id;
                wake_ = true;
            }
            cv_.notify_one();
        }

        void set_target(const std::string& target_id) {
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (target_id_ != target_id) {
                    target_id_ = target_id;
                    wake_ = true;
                    changed = true;
                }
            }
            if (changed) {
                cv_.notify_one();
            }
        }

        [[nodiscard]] RootUiDiskSnapshot snapshot() const {
            std::lock_guard<std::mutex> lock(mu_);
            return latest_;
        }

        void stop() noexcept {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (stopped_) {
                    return;
                }
                stopped_ = true;
                wake_ = true;
            }
            cv_.notify_one();
            if (worker_.joinable()) {
                try {
                    worker_.join();
                } catch (...) {
                    std::fprintf(stderr, "[QivRoot] Warning: UI refresh worker join threw.\n");
                }
            }
        }

    private:
        void run() {
            bool stage_checked = false;
            bool tuple_supported = false;
            std::string tuple_id;
            std::string magisk_version;
            std::string qivroot_version;
            uint64_t required_disk_bytes = 0u;

            for (;;) {
                std::string tid;
                {
                    std::unique_lock<std::mutex> lock(mu_);
                    if (periodic_poll_) {
                        (void)cv_.wait_for(
                            lock, std::chrono::seconds(2),
                            [this]() { return stopped_ || wake_; });
                    } else {
                        cv_.wait(lock, [this]() { return stopped_ || wake_; });
                    }
                    if (stopped_) {
                        return;
                    }
                    wake_ = false;
                    tid = target_id_;
                }

                if (!stage_checked) {
                    stage_checked = true;
                    const auto catalog = qiv::app::builtin_approved_root_catalog();
                    if (!catalog.empty()) {
                        const auto& entry = catalog.front();
                        tuple_id = entry.tuple_id;
                        magisk_version = entry.magisk_version;
                        qivroot_version = entry.qivroot_apk_sha256.empty() ? "" : "0.1.1";
                        const auto dev_stage = qiv::app::resolve_developer_stage_dir(android_dir_);
                        tuple_supported =
                            is_regular_non_reparse_file(dev_stage / "system.erofs.img") &&
                            is_regular_non_reparse_file(dev_stage / "vendor.erofs.img") &&
                            is_regular_non_reparse_file(dev_stage / "android-ramdisk.cpio.gz") &&
                            is_regular_non_reparse_file(kernel_path_) &&
                            is_regular_non_reparse_file(android_dir_ / "userdata.ext4.img");
                        const auto tpl_clean = android_dir_ / "userdata.clean.ext4.img";
                        const auto tpl_stats = qiv::app::query_userdata_storage_stats(
                            is_regular_non_reparse_file(tpl_clean)
                                ? tpl_clean
                                : (android_dir_ / "userdata.ext4.img"));
                        const uint64_t base_bytes =
                            tpl_stats.has_value()
                                ? std::max<uint64_t>(tpl_stats->allocated_bytes, 512ULL << 20)
                                : (512ULL << 20);
                        required_disk_bytes = std::max<uint64_t>(
                            (2ULL * base_bytes) + entry.magisk_expected_bytes + (512ULL << 20),
                            2ULL << 30);
                    }
                }

                RootUiDiskSnapshot snap{};
                snap.instance_id = tid;
                snap.tuple_supported = tuple_supported;
                snap.tuple_id = tuple_id;
                snap.magisk_version = magisk_version;
                snap.qivroot_version = qivroot_version;
                snap.required_disk_bytes = required_disk_bytes;

                if (!tid.empty()) {
                    snap.running_or_restarting =
                        mgr_.is_instance_running(tid) ||
                        qiv::app::is_ipc_presence_active(
                            qiv::app::ipc_restarting_event_name(instances_root_, tid));
                    if (auto cfg = mgr_.load_instance(tid); cfg.has_value()) {
                        snap.instance_uuid = cfg->instance_uuid;
                        snap.display_name = cfg->name;
                        auto insp = store_.inspect(cfg->instance_uuid);
                        if (insp.has_value()) {
                            snap.inspection = *insp;
                            if (insp->has_developer_dir) {
                                snap.developer_workspace_bytes = measure_dir_bytes_bounded(
                                    mgr_.developer_root() / cfg->instance_uuid);
                                auto ls = store_.read_live_status_snapshot(cfg->instance_uuid);
                                if (ls.has_value() && ls->has_value()) {
                                    snap.live_status = std::move(**ls);
                                }
                            }
                        }
                    }
                }

                std::lock_guard<std::mutex> lock(mu_);
                latest_ = std::move(snap);
            }
        }

        qiv::app::InstanceManager& mgr_;
        qiv::app::RootWorkspaceStore& store_;
        std::filesystem::path instances_root_;
        std::filesystem::path android_dir_;
        std::filesystem::path kernel_path_;
        bool periodic_poll_ = false;
        mutable std::mutex mu_;
        std::condition_variable cv_;
        bool stopped_ = false;
        bool wake_ = false;
        std::string target_id_;
        RootUiDiskSnapshot latest_{};
        std::thread worker_;
    };

    RootUiRefreshWorker root_ui_worker(
        instance_mgr,
        root_workspace_store,
        instances_root,
        effective_android_dir,
        effective_kernel_path,
        opts.settings_mode);

    struct RootUiStateTracker {
        std::string last_target_id;
        std::string active_op_instance_id;
        bool was_in_progress = false;
        qiv::app::RootErrorCode last_error_code = qiv::app::RootErrorCode::None;
        bool last_retryable = false;
        std::string last_status_detail;
        RootPostAction pending_post_action = RootPostAction::None;
    } root_ui_cache;

    auto resolve_root_target_id = [&]() -> std::string {
        if (opts.settings_mode) {
            return std::string(settings_target_id);
        }
        if (active_instance.has_value()) {
            return active_instance->id;
        }
        return !settings_target_id.empty() ? std::string(settings_target_id) : opts.instance_id;
    };

    // Pure non-blocking UI update: ZERO filesystem, registry, or Win32 lock queries on render thread.
    auto refresh_root_ui = [&](bool force_disk_refresh) {
        const auto ctrl = root_controller.status();
        const std::string target_id = resolve_root_target_id();
        const auto now_rc = Clock::now();

        const bool instance_changed = (target_id != root_ui_cache.last_target_id);
        if (instance_changed) {
            root_ui_cache.last_target_id = target_id;
            if (!ctrl.in_progress || root_ui_cache.active_op_instance_id != target_id) {
                root_ui_cache.last_error_code = qiv::app::RootErrorCode::None;
                root_ui_cache.last_retryable = false;
                root_ui_cache.last_status_detail.clear();
            }
            root_ui_worker.request_refresh(target_id);
        } else if (force_disk_refresh) {
            root_ui_worker.request_refresh(target_id);
        } else {
            root_ui_worker.set_target(target_id);
        }

        const RootUiDiskSnapshot disk = root_ui_worker.snapshot();
        const bool disk_matches = (disk.instance_id == target_id);
        const bool op_for_target =
            ctrl.in_progress && root_ui_cache.active_op_instance_id == target_id;

        qiv::shell::HudRootUiState ui{};
        ui.supported_launch = qiv::app::is_developer_root_allowed_for_launch(
            qiv::app::DeveloperLaunchEligibilityInputs{
                .launch_mode = opts.settings_mode ? qiv::app::LaunchMode::Emulator : launch_mode,
                .headless = opts.headless,
                .has_userdata_override = !opts.userdata_img_override.empty(),
                .has_kernel_override = opts.settings_mode ? false : !opts.headless_opts.kernel_path.empty(),
                .has_initramfs_override = !opts.headless_opts.initramfs_path.empty(),
                .has_cmdline_override = opts.cmdline_explicit,
                .has_blk_override = !opts.headless_opts.blk_disks.empty(),
                .has_gms_override = !opts.gms_overlay_path.empty(),
                .has_explicit_android_dir_override = opts.settings_mode ? false : opts.android_dir_explicit,
            });
        ui.tuple_supported = disk.tuple_supported;
        ui.build_id = disk.tuple_id;
        ui.magisk_version = disk.magisk_version;
        ui.qivroot_version = disk.qivroot_version;
        ui.required_disk_bytes = disk.required_disk_bytes;
        if (disk_matches) {
            ui.instance_display_name = disk.display_name;
            ui.instance_uuid = disk.instance_uuid;
            ui.developer_workspace_bytes = disk.developer_workspace_bytes;
        }
        ui.in_progress = op_for_target;
        if (op_for_target) {
            ui.progress_stage = ctrl.stage;
            ui.bytes_done = ctrl.bytes_done;
            ui.bytes_total = ctrl.bytes_total;
        }

        const bool target_running_here =
            !utility_window_mode && active_instance.has_value() &&
            active_instance->id == target_id && vm != nullptr;
        const bool target_running_elsewhere =
            !target_running_here && disk_matches && disk.running_or_restarting;
        if (target_running_here) {
            ui.running_mode = (active_root_mode == qiv::app::RootMode::Developer)
                                  ? qiv::app::RootRunningMode::Developer
                                  : qiv::app::RootRunningMode::Stock;
        } else if (target_running_elsewhere) {
            if (disk.live_status.has_value() &&
                disk.live_status->file_age_ms < qiv::app::kMaxRootObservationTtlMs &&
                disk.live_status->snapshot.running_mode != qiv::app::RootRunningMode::Stopped) {
                ui.running_mode = disk.live_status->snapshot.running_mode;
            } else {
                ui.running_mode = qiv::app::RootRunningMode::Unknown;
            }
        } else {
            ui.running_mode = qiv::app::RootRunningMode::Stopped;
        }

        if (disk_matches && disk.inspection.has_value()) {
            const auto& insp = *disk.inspection;
            ui.has_developer_workspace = insp.has_developer_dir;
            ui.selected_mode = insp.selected_mode;
            ui.phase = insp.phase;
            ui.error_code = insp.error_code;
            if (insp.pending_generation.has_value()) {
                ui.requested_mode = qiv::app::RootMode::Developer;
            }
        }
        ui.can_remove_workspace = ui.has_developer_workspace &&
                                  !ctrl.in_progress &&
                                  ui.running_mode == qiv::app::RootRunningMode::Stopped;

        if (op_for_target) {
            ui.status_detail = ctrl.detail;
            switch (ctrl.stage) {
                case qiv::app::RootProgressStage::CheckingCompatibility:
                case qiv::app::RootProgressStage::VerifyingDownload:
                case qiv::app::RootProgressStage::PreparingWorkspace:
                    ui.phase = qiv::app::RootPhase::Preparing;
                    ui.requested_mode = qiv::app::RootMode::Developer;
                    break;
                case qiv::app::RootProgressStage::StartingAndroid:
                    ui.phase = qiv::app::RootPhase::Booting;
                    ui.requested_mode = qiv::app::RootMode::Developer;
                    break;
                case qiv::app::RootProgressStage::CheckingRuntime:
                    ui.phase = qiv::app::RootPhase::Verifying;
                    ui.requested_mode = qiv::app::RootMode::Developer;
                    break;
                case qiv::app::RootProgressStage::ReturningToStock:
                    ui.phase = qiv::app::RootPhase::Restoring;
                    ui.requested_mode = qiv::app::RootMode::Stock;
                    break;
                case qiv::app::RootProgressStage::RemovingWorkspace:
                    ui.phase = qiv::app::RootPhase::Restoring;
                    break;
                case qiv::app::RootProgressStage::Idle:
                    break;
            }
        } else if (!ctrl.in_progress || root_ui_cache.active_op_instance_id == target_id) {
            if (root_ui_cache.last_error_code != qiv::app::RootErrorCode::None) {
                ui.error_code = root_ui_cache.last_error_code;
                ui.retryable = root_ui_cache.last_retryable;
            }
            if (!root_ui_cache.last_status_detail.empty()) {
                ui.status_detail = root_ui_cache.last_status_detail;
            }
        }

        if (target_running_here && ui.running_mode == qiv::app::RootRunningMode::Developer) {
            std::lock_guard<std::mutex> lock(live_root_probe.mu);
            if (live_root_probe.has_observation) {
                const auto age_ms = static_cast<uint64_t>(std::max<int64_t>(
                    0,
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        now_rc - live_root_probe.observed_at)
                        .count()));
                const bool stale = age_ms >= qiv::app::kMaxRootObservationTtlMs;
                ui.runtime_state = live_root_probe.obs.runtime_state;
                ui.manager_state = live_root_probe.obs.manager_state;
                ui.runtime_stale = stale;
                ui.manager_stale = stale;
                if (!op_for_target && !stale) {
                    ui.phase = live_root_probe.phase;
                    if (live_root_probe.error_code != qiv::app::RootErrorCode::None) {
                        ui.error_code = live_root_probe.error_code;
                        ui.retryable = live_root_probe.retryable;
                    }
                }
            }
        } else if (target_running_elsewhere && disk_matches && disk.live_status.has_value() &&
                   disk.live_status->snapshot.running_mode == qiv::app::RootRunningMode::Developer) {
            const auto& ls = *disk.live_status;
            const bool stale = ls.file_age_ms >= qiv::app::kMaxRootObservationTtlMs;
            ui.runtime_state = ls.snapshot.runtime.state;
            ui.manager_state = ls.snapshot.manager.state;
            ui.runtime_stale = stale;
            ui.manager_stale = stale;
            if (!op_for_target && !stale) {
                ui.phase = ls.snapshot.phase;
                if (ls.snapshot.error_code != qiv::app::RootErrorCode::None) {
                    ui.error_code = ls.snapshot.error_code;
                    ui.retryable = ls.snapshot.retryable;
                }
            }
        }

        hud.root_ui = std::move(ui);
    };

    auto make_graceful_stop_cb = [&](const std::string& target_id)
        -> qiv::app::RootActivationController::StopSessionCallback {
        return [this_hwnd = window.hwnd(),
                &instance_mgr,
                is_self = (!utility_window_mode && active_instance.has_value() &&
                           active_instance->id == target_id),
                target_id](uint32_t timeout_ms, const std::atomic<bool>& cancel) -> bool {
            if (!instance_mgr.is_instance_running(target_id)) {
                return true;
            }
            if (is_self) {
                (void)PostMessageW(this_hwnd, WM_CLOSE, 0, 0);
            } else {
                (void)instance_mgr.signal_instance_stop(target_id);
            }
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancel.load(std::memory_order_acquire)) {
                    return false;
                }
                if (!instance_mgr.is_instance_running(target_id)) {
                    return true;
                }
                Sleep(100u);
            }
            return !instance_mgr.is_instance_running(target_id);
        };
    };

    refresh_root_ui(true);

    auto apply_live_reload_to_emulator = [&]() {
        hud.dark_theme = qiv::app::load_ui_preferences(instances_root).dark_theme;
        if (!active_instance.has_value()) {
            pending_live_reload_after_boot = true;
            return;
        }
        if (auto reloaded = instance_mgr.load_instance(active_instance->id); reloaded.has_value()) {
            const uint32_t prev_refresh_hz = active_instance->refresh_hz;
            const uint32_t prev_max_fps = active_instance->max_fps;
            const auto diff = qiv::app::classify_settings_diff(*active_instance, *reloaded);
            active_instance = *reloaded;
            hud.active_instance_name = reloaded->name;
            hud.audio_muted = reloaded->audio_muted;
            if (devices && devices->audio_device() != nullptr) {
                devices->audio_device()->set_muted(reloaded->audio_muted);
                devices->audio_device()->set_minimized_muted(
                    window.is_minimized() && reloaded->audio_auto_mute_minimized);
                devices->audio_device()->set_output_endpoint(
                    qiv::app::sanitize_audio_endpoint_id(reloaded->audio_output_device_id));
                devices->audio_device()->set_input_endpoint(
                    qiv::app::sanitize_audio_endpoint_id(reloaded->audio_input_device_id));
            }
            hud.active_camera_source = qiv::app::sanitize_camera_source(reloaded->camera_source);
            hud.active_camera_media_path = qiv::app::sanitize_camera_media_path(reloaded->camera_media_path);
            if (devices && devices->camera_device() != nullptr) {
                devices->camera_device()->set_source(
                    hud.active_camera_source,
                    hud.active_camera_media_path);
            }
            if (devices && devices->gnss_device() != nullptr) {
                devices->gnss_device()->apply_config(build_gnss_device_config(*reloaded));
            }
            const bool auto_rec = hardware.aggressive_balloon_reclaim || reloaded->smart_memory_reclaim;
            hud.memory.auto_reclaim = auto_rec;
            if (balloon_hud_worker) {
                balloon_hud_worker->set_auto_reclaim(auto_rec);
            }
            if (!opts.uncapped) {
                hud.vsync = reloaded->vsync;
            }
            hud.show_fps_overlay = reloaded->show_fps_overlay;
            hud.right_dock_collapsed = !reloaded->show_right_dock;
            hud.always_on_top = reloaded->always_on_top;
            window.set_always_on_top(reloaded->always_on_top);
            window.set_custom_cursor_enabled(reloaded->custom_cursor);
            const std::wstring wtitle = L"QivPlayer — " + utf8_to_wide(reloaded->name);
            SetWindowTextW(window.hwnd(), wtitle.c_str());
            hud.gms.enabled_for_instance = reloaded->gms_enabled;
            hud.gms.instance_gms_ever_booted = reloaded->gms_ever_booted;
            bool refresh_live_dispatched = false;
            if ((reloaded->refresh_hz != prev_refresh_hz || reloaded->max_fps != prev_max_fps) &&
                devices && devices->adb_bound_port() != 0u && !hud.boot.active) {
                const uint16_t adb_port = devices->adb_bound_port();
                const uint32_t target_hz = reloaded->refresh_hz;
                const auto cmds = qiv::app::build_live_refresh_adb_commands(
                    reloaded->width, reloaded->height, target_hz);
                const qiv::app::PrivateAdbSupervisor* adb_sup = adb_supervisor.get();
                refresh_live_dispatched = tool_runner.start_task(
                    "Applying refresh rate...",
                    [adb_sup, adb_port, cmds, target_hz](const std::atomic<bool>& cancel) -> std::string {
                        const std::wstring serial = L"127.0.0.1:" + std::to_wstring(adb_port);
                        if (const auto conn = run_adb_command_sync(adb_sup, 0u, {L"connect", serial}, &cancel);
                            !conn.has_value()) {
                            return "Saved " + std::to_string(target_hz) +
                                   " Hz — live switch pending (" + conn.error() + ")";
                        }
                        for (const auto& sub_args : cmds) {
                            if (const auto res = run_adb_command_sync(adb_sup, adb_port, sub_args, &cancel);
                                !res.has_value()) {
                                return "Saved " + std::to_string(target_hz) +
                                       " Hz — live switch pending (" + res.error() + ")";
                            }
                        }
                        return "Applied " + std::to_string(target_hz) + " Hz live.";
                    });
            }
            if (diff.boot_only_changed) {
                set_toast("Settings updated — restart to apply hardware changes.");
            } else if (diff.live_changed && !refresh_live_dispatched) {
                set_toast("Settings updated live.");
            }
        }
    };

    auto sync_slab_pinning = [&]() noexcept {
        if (!vm) {
            slabs_currently_pinned = false;
            return;
        }
        const bool want_pin = qiv::shell::should_pin_guest_slabs(hardware, window.is_minimized());
        slabs_currently_pinned = vm->slabs().slabs_pinned();
        if (want_pin == slabs_currently_pinned) {
            return;
        }
        if (const auto pin_res = vm->slabs().advise_pin_committed(want_pin); !pin_res.has_value()) {
            std::fprintf(stderr, "[QivVMM] Warning: slab %s failed: %s\n",
                         want_pin ? "pin" : "unpin", pin_res.error().c_str());
        }
        slabs_currently_pinned = vm->slabs().slabs_pinned();
    };

    auto adopt_boot_result = [&](VmBootResult res) {
        active_lock = std::move(res.active_lock);
        child_restart_handoff.release();
        active_stop_signal = std::move(res.stop_signal);
        active_instance = std::move(res.active_instance);
        launch_instance_cfg = std::move(res.launch_instance_cfg);
        pending_mark_gms_booted = res.pending_mark_gms_booted;
        compositor = std::move(res.compositor);
        gpu_supervisor = std::move(res.gpu_supervisor);
        angle_backend = std::move(res.angle_backend);
        video_backend = std::move(res.video_backend);
        vulkan_backend = std::move(res.vulkan_backend);
        startup_interop_probe = std::move(res.startup_interop_probe);
        vm = std::move(res.vm);
        devices = std::move(res.devices);
        adb_supervisor = std::move(res.adb_supervisor);
        direct_adb_temp_dir = std::move(res.direct_adb_temp_dir);
        res.direct_adb_temp_dir.clear();
        active_root_mode = res.active_root_mode;
        active_root_generation = res.active_root_generation;
        active_boot_id = std::move(res.active_boot_id);
        active_root_tuple_id = std::move(res.active_root_tuple_id);
        active_root_pending_activation = res.is_pending_root_activation;
        active_root_committed.store(false, std::memory_order_release);
        main_vm_dev_guard.vm = vm.get();
        main_vm_dev_guard.devices = devices.get();

        if (pending_mark_gms_booted && active_instance.has_value()) {
            active_instance->gms_ever_booted = true;
            if (const auto sv = instance_mgr.save_instance(*active_instance); !sv.has_value()) {
                std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
            }
            pending_mark_gms_booted = false;
        }
        if (active_instance.has_value()) {
            hud.active_instance_id = active_instance->id;
            hud.active_instance_name = active_instance->name;
            hud.active_net_mode = qiv::app::net_mode_to_string(active_instance->net_mode);
            hud.gms.enabled_for_instance = active_instance->gms_enabled;
            hud.gms.instance_gms_ever_booted = active_instance->gms_ever_booted;
            hud.gfx.configured_width = active_instance->width;
            hud.gfx.configured_height = active_instance->height;
            hud.audio_muted = active_instance->audio_muted;
            hud.active_camera_source = qiv::app::sanitize_camera_source(active_instance->camera_source);
            populate_hud_webcams(hud);
            populate_hud_audio_endpoints(hud);
            if (!opts.uncapped) {
                hud.vsync = active_instance->vsync;
            }
            hud.show_fps_overlay = active_instance->show_fps_overlay;
            hud.right_dock_collapsed = !active_instance->show_right_dock;
            hud.always_on_top = active_instance->always_on_top;
            window.set_always_on_top(active_instance->always_on_top);
            window.set_custom_cursor_enabled(active_instance->custom_cursor);
            const std::wstring wtitle = L"QivPlayer — " + utf8_to_wide(active_instance->name);
            SetWindowTextW(window.hwnd(), wtitle.c_str());
        } else if (launch_instance_cfg.has_value()) {
            hud.gfx.configured_width = launch_instance_cfg->width;
            hud.gfx.configured_height = launch_instance_cfg->height;
            hud.audio_muted = launch_instance_cfg->audio_muted;
            hud.active_camera_source = qiv::app::sanitize_camera_source(launch_instance_cfg->camera_source);
            populate_hud_webcams(hud);
            populate_hud_audio_endpoints(hud);
        }
        hud.instances = build_instance_cards(instance_mgr, active_instance ? active_instance->id : "");
        if (startup_interop_probe.has_value()) {
            hud.interop = to_hud_interop(*startup_interop_probe);
        }
        if (gpu_supervisor) {
            hud.gfx.active = true;
            hud.gfx.vulkan_active = gpu_supervisor->vulkan_active();
            hud.gfx.renderer_name = gpu_supervisor->renderer_label();
        } else if (vulkan_backend || angle_backend) {
            hud.gfx.active = true;
            hud.gfx.vulkan_active = (vulkan_backend != nullptr);
            hud.gfx.renderer_name = vulkan_backend
                                        ? vulkan_backend->renderer_label()
                                        : angle_backend->gl_renderer_string();
        }
        if (devices && devices->touch_device() != nullptr) {
            hud.input.active = true;
            qiv::input::RawInputBridge::Callbacks icb{};
            icb.ui_wants_mouse = [&overlay, &hud]() {
                const bool any_ui = hud.visible || hud.toolbar_visible || hud.boot.active ||
                                    hud.show_gms_modal || hud.manager_mode || hud.settings_mode ||
                                    hud.location_picker_mode;
                return any_ui && overlay.wants_mouse();
            };
            icb.ui_wants_keyboard = [&overlay, &hud]() {
                const bool any_ui = hud.visible || hud.toolbar_visible || hud.boot.active ||
                                    hud.show_gms_modal || hud.manager_mode || hud.settings_mode ||
                                    hud.location_picker_mode;
                return any_ui && overlay.wants_keyboard();
            };
            icb.on_toggle_hud = [&hud]() { hud.visible = !hud.visible; };
            icb.on_screenshot = [&screenshot_requested_hotkey]() { screenshot_requested_hotkey = true; };
            icb.on_toggle_fullscreen = [&fullscreen_requested_hotkey]() { fullscreen_requested_hotkey = true; };
            input_bridge = std::make_unique<qiv::input::RawInputBridge>(
                window.hwnd(), devices->touch_device(), keymap, std::move(icb));
            const uint32_t init_bar_h = overlay.effective_top_bar_height(hud);
            const uint32_t init_dock_w = overlay.effective_right_dock_width(hud);
            const auto init_vp = qiv::shell::compute_guest_viewport(
                swapchain.width(), swapchain.height(), init_bar_h, init_dock_w);
            const uint32_t gw = launch_instance_cfg.has_value() ? launch_instance_cfg->width : 1280u;
            const uint32_t gh = launch_instance_cfg.has_value() ? launch_instance_cfg->height : 720u;
            input_bridge->set_viewport(init_vp.width, init_vp.height, gw, gh, init_vp.y, init_dock_w);
        }
        if (devices && devices->balloon_device() != nullptr) {
            hud.memory.balloon_active = true;
            const bool want_auto_reclaim =
                hardware.aggressive_balloon_reclaim ||
                (launch_instance_cfg.has_value() && launch_instance_cfg->smart_memory_reclaim);
            hud.memory.auto_reclaim = want_auto_reclaim;
            if (!benchmark_mode && vm) {
                balloon_hud_worker = std::make_unique<BalloonHudWorker>(devices->balloon_device(), vm.get());
                balloon_hud_worker->set_aggressive_reclaim(hardware.aggressive_balloon_reclaim);
                balloon_hud_worker->set_auto_reclaim(want_auto_reclaim);
            }
        }
        sync_slab_pinning();
        if (!benchmark_mode && devices && devices->adb_bound_port() != 0u && adb_supervisor) {
            app_tab_bridge.start(
                devices->adb_bound_port(),
                adb_supervisor->adb_exe(),
                adb_supervisor.get());
        }
        if (active_instance.has_value()) {
            (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
            (void)qiv::app::pulse_ipc_event(
                qiv::app::ipc_settings_reload_event_name(instances_root, active_instance->id));
        }
        if (pending_live_reload_after_boot) {
            pending_live_reload_after_boot = false;
            apply_live_reload_to_emulator();
        }
        boot_adopted = true;
        boot_android_start = Clock::now();
    };

    uint32_t frames_rendered = 0;
    const auto benchmark_start = Clock::now();
    bool benchmark_armed = !(benchmark_mode && vm_window_mode);
    bool device_lost = false;
    bool thumb_captured_initial = false;
    std::chrono::steady_clock::time_point first_guest_frame_at{};
    std::chrono::steady_clock::time_point last_thumb_capture_at{};
    uint32_t last_guest_frame_w = 0u;
    uint32_t last_guest_frame_h = 0u;
    uint64_t host_vblank_seq_counter = 0ULL;
    auto last_instances_refresh_at = app_start;
    std::optional<Clock::time_point> pending_instances_refresh_at;

    auto capture_active_thumbnail = [&]() {
        if (benchmark_mode || !active_instance.has_value()) {
            return;
        }
        const auto gframe = presenter.latest();
        if (gframe.srv == nullptr) {
            return;
        }
        Microsoft::WRL::ComPtr<ID3D11Resource> res;
        gframe.srv->GetResource(&res);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        if (res && SUCCEEDED(res.As(&tex))) {
            const auto tpath = instance_mgr.thumbnail_path(active_instance->id);
            if (const auto cap = qiv::shell::capture_texture_to_thumbnail_png(
                    swapchain.device(),
                    swapchain.context(),
                    tex.Get(),
                    gframe.keyed_mutex.Get(),
                    tpath);
                cap.has_value()) {
                overlay.invalidate_thumbnail(active_instance->id);
            }
        }
    };

    auto consume_utility_ipc = [&]() {
        if (opts.manager_mode && mgr_refresh_listener.consume()) {
            hud.dark_theme = qiv::app::load_ui_preferences(instances_root).dark_theme;
            hud.instances = build_instance_cards(instance_mgr, "");
            last_instances_refresh_at = Clock::now();
        } else if (opts.settings_mode && settings_reload_listener.consume()) {
            std::error_code exist_ec;
            if (!std::filesystem::is_regular_file(
                    instance_mgr.config_path(settings_target_id), exist_ec) &&
                !exist_ec) {
                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                return;
            }
            hud.dark_theme = qiv::app::load_ui_preferences(instances_root).dark_theme;
            hud.target_instance_running = is_instance_running_or_restarting(settings_target_id);
            root_ui_worker.request_refresh(settings_target_id);
            if (!hud.settings_draft.dirty) {
                if (auto fresh = instance_mgr.load_instance(settings_target_id); fresh.has_value()) {
                    hud.settings_draft.camera_source = qiv::app::sanitize_camera_source(fresh->camera_source);
                    hud.settings_draft.camera_media_path = qiv::app::sanitize_camera_media_path(fresh->camera_media_path);
                    hud.settings_draft.audio_enabled = !fresh->audio_muted;
                    hud.settings_draft.audio_auto_mute_minimized = fresh->audio_auto_mute_minimized;
                    hud.settings_draft.audio_disabled = fresh->audio_disabled;
                    hud.settings_draft.audio_output_device_id =
                        qiv::app::sanitize_audio_endpoint_id(fresh->audio_output_device_id);
                    hud.settings_draft.audio_input_device_id =
                        qiv::app::sanitize_audio_endpoint_id(fresh->audio_input_device_id);
                    hud.settings_draft.gnss_mode = fresh->gnss_mode;
                    hud.settings_draft.gnss_preset_id = fresh->gnss_preset_id;
                    hud.settings_draft.gnss_latitude = fresh->gnss_latitude;
                    hud.settings_draft.gnss_longitude = fresh->gnss_longitude;
                    hud.settings_draft.gnss_altitude_m = fresh->gnss_altitude_m;
                    hud.settings_draft.gnss_gpx_path = fresh->gnss_gpx_path;
                    hud.settings_draft.gnss_gpx_speed_mps = fresh->gnss_gpx_speed_mps;
                    hud.settings_draft.gnss_gpx_loop = fresh->gnss_gpx_loop;
                    hud.settings_draft.gnss_use_ip_center = fresh->gnss_use_ip_center;
                    hud.settings_draft.width = fresh->width;
                    hud.settings_draft.height = fresh->height;
                    hud.settings_draft.dpi = fresh->dpi;
                    hud.settings_draft.auto_dpi = fresh->auto_dpi;
                    hud.settings_draft.refresh_hz = fresh->refresh_hz;
                    hud.settings_draft.vsync = fresh->vsync;
                    hud.settings_draft.max_fps = fresh->max_fps;
                    hud.settings_draft.show_fps_overlay = fresh->show_fps_overlay;
                    hud.settings_draft.idle_fps_reduction_enabled = fresh->idle_fps_reduction_enabled;
                    hud.settings_draft.idle_fps_limit = fresh->idle_fps_limit;
                    hud.settings_draft.remember_window_geometry = fresh->remember_window_geometry;
                    hud.settings_draft.custom_cursor = fresh->custom_cursor;
                    hud.settings_draft.adb_port = fresh->adb_port;
                    hud.settings_draft.adb_enabled = fresh->adb_enabled;
                }
            }
        } else if (opts.location_picker_mode && settings_reload_listener.consume()) {
            hud.dark_theme = qiv::app::load_ui_preferences(instances_root).dark_theme;
        }
    };

    auto consume_emulator_ipc = [&]() -> bool {
        if (restart_listener.consume()) {
            restart_on_exit = true;
            PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            return true;
        }
        if (reload_listener.consume()) {
            apply_live_reload_to_emulator();
        }
        return false;
    };

    uint32_t utility_warmup_frames = 0u;
    std::chrono::steady_clock::time_point last_paced_present_at{};
    auto query_window_monitor_hz = [&]() noexcept -> uint32_t {
        HMONITOR mon = MonitorFromWindow(window.hwnd(), MONITOR_DEFAULTTONEAREST);
        if (mon != nullptr) {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi) != FALSE) {
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) != FALSE &&
                    dm.dmDisplayFrequency >= 30u && dm.dmDisplayFrequency <= 480u) {
                    return static_cast<uint32_t>(dm.dmDisplayFrequency);
                }
            }
        }
        return 0u;
    };
    hud.host_monitor_max_hz = query_window_monitor_hz();
    while (window.pump_messages()) {
        if (active_stop_signal.is_signaled()) {
            PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            break;
        }
        if (!utility_window_mode && consume_emulator_ipc()) {
            break;
        }
        sync_slab_pinning();
        if (!utility_window_mode && devices && devices->audio_device() != nullptr && active_instance.has_value()) {
            const bool want_min_mute = window.is_minimized() && active_instance->audio_auto_mute_minimized;
            if (devices->audio_device()->is_minimized_muted() != want_min_mute) {
                devices->audio_device()->set_minimized_muted(want_min_mute);
            }
        }
        if (window.is_minimized()) {
            if (utility_window_mode) {
                HANDLE wake_ev = opts.manager_mode ? mgr_refresh_listener.native_handle()
                                                   : settings_reload_listener.native_handle();
                window.wait_for_ui_event(wake_ev, opts.manager_mode ? 5000u : INFINITE);
                consume_utility_ipc();
            } else {
                Sleep(16);
            }
            prev_frame = Clock::now();
            continue;
        }

        // On-demand zero-idle-CPU rendering gate for standalone Manager & Settings windows:
        // render smoothly at ~60 Hz while actively interacting or showing toasts/GMS progress,
        // then block inside MsgWaitForMultipleObjectsEx until the next Win32 or IPC event.
        if (utility_window_mode && !benchmark_mode && utility_warmup_frames >= 3u) {
            const uint64_t now_ms = GetTickCount64();
            const bool recently_active = (now_ms - window.last_input_tick_ms()) < 350ULL;
            const bool toast_active = !hud.toast_message.empty() && hud.now_s < hud.toast_expires_at_s;
            const bool gms_busy = gms_installer.is_running();
            const bool root_busy = root_controller.status().in_progress;
            const bool pending_refresh = pending_instances_refresh_at.has_value();
            const bool map_net_busy =
                opts.location_picker_mode && map_geo_client && map_geo_client->has_pending_work();
            const uint32_t wait_ms = (recently_active || toast_active || gms_busy || root_busy ||
                                      pending_refresh || map_net_busy)
                                         ? 24u
                                         : (opts.manager_mode ? 5000u : INFINITE);
            HANDLE wake_ev = opts.manager_mode ? mgr_refresh_listener.native_handle()
                                               : settings_reload_listener.native_handle();
            window.wait_for_ui_event(wake_ev, wait_ms);
            consume_utility_ipc();
            if (!window.pump_messages()) {
                break;
            }
            if (window.is_minimized()) {
                continue;
            }
        } else if (utility_window_mode) {
            consume_utility_ipc();
        }
        if (utility_window_mode && utility_warmup_frames < 3u) {
            ++utility_warmup_frames;
        }
        if (opts.settings_mode) {
            hud.target_instance_running = is_instance_running_or_restarting(settings_target_id);
        }

        uint32_t new_dpi = 0u;
        if (window.consume_dpi_changed(new_dpi)) {
            overlay.on_dpi_changed(new_dpi);
        }

        uint32_t new_w = 0;
        uint32_t new_h = 0;
        if (window.consume_resize_pending(new_w, new_h)) {
            if (!swapchain.resize(new_w, new_h)) {
                const HRESULT removed = swapchain.device()->GetDeviceRemovedReason();
                std::fprintf(stderr, "SwapChain resize(%u, %u) failed (device_removed_reason=0x%08X)\n",
                             new_w, new_h, static_cast<unsigned>(removed));
                device_lost = true;
                break;
            }
        }

        if (hud.request_probe_interop) {
            hud.request_probe_interop = false;
            const auto probe = qiv::gfx::probe_dxgi_vulkan_interop(
                swapchain.device(), swapchain.adapter_info().luid, 256, 256);
            hud.interop = to_hud_interop(probe);
        }

        if (!swapchain.wait_for_next_frame(1000)) {
            const HRESULT removed = swapchain.device()->GetDeviceRemovedReason();
            if (removed != S_OK) {
                std::fprintf(stderr, "D3D11 device lost while waiting for frame (reason=0x%08X)\n",
                             static_cast<unsigned>(removed));
                device_lost = true;
                break;
            }
            continue;
        }

        const auto now = Clock::now();
        hud.now_s = std::chrono::duration<double>(now - app_start).count();
        if (benchmark_armed && frames_rendered > 0) {
            const double dt_ms = std::chrono::duration<double, std::milli>(now - prev_frame).count();
            tracker.record_frame_ms(dt_ms);
            hud.fps = tracker.fps();
            hud.p50_ms = tracker.p50_ms();
            hud.p99_ms = tracker.p99_ms();
        }
        prev_frame = now;

        if (!benchmark_mode &&
            std::chrono::duration<double, std::milli>(now - last_mem_poll).count() >= 250.0) {
            hud.current_mem = qiv::shell::query_process_memory();
            last_mem_poll = now;
        }

        // Deferred Minor #5: Keep Device Manager Running/Stopped badges & thumbnails fresh automatically.
        if (!benchmark_mode && hud.manager_mode) {
            const bool delayed_due =
                pending_instances_refresh_at.has_value() && now >= *pending_instances_refresh_at;
            const bool periodic_due =
                std::chrono::duration<double, std::milli>(now - last_instances_refresh_at).count() >= 1200.0;
            if (delayed_due || periodic_due) {
                hud.instances = build_instance_cards(
                    instance_mgr, active_instance ? active_instance->id : "");
                last_instances_refresh_at = now;
                if (delayed_due) {
                    pending_instances_refresh_at.reset();
                }
            }
        }

        if (auto toast = tool_runner.consume_toast(); toast.has_value()) {
            set_toast(std::move(*toast));
        }

        // Poll non-blocking BootWorker and smoothly drive Fluent boot splash until first Android frame.
        if (vm_window_mode) {
            if (!boot_adopted && !boot_failed) {
                const auto bsnap = boot_worker.snapshot();
                hud.boot.progress = bsnap.progress;
                hud.boot.stage_text = bsnap.stage_label;
                if (bsnap.stage == qiv::app::BootStage::Failed) {
                    boot_failed = true;
                    hud.boot.failed = true;
                    hud.boot.error_text = bsnap.error_text;
                    std::fprintf(stderr, "[QivBoot] Startup failed: %s\n", bsnap.error_text.c_str());
                    if (benchmark_mode) {
                        break;
                    }
                } else if (auto res = boot_worker.take_result(); res.has_value()) {
                    adopt_boot_result(std::move(*res));
                }
            }
            if (hud.boot.active && !hud.boot.failed) {
                if (presenter.presented_frame_count() > 0u) {
                    hud.boot.active = false;
                    hud.boot.progress = 1.0f;
                    if (!dev_root_probe_started && !benchmark_mode &&
                        active_root_mode == qiv::app::RootMode::Developer &&
                        active_instance.has_value() && devices &&
                        devices->adb_bound_port() != 0u && adb_supervisor) {
                        const auto* tuple =
                            qiv::app::find_approved_root_tuple_by_id(active_root_tuple_id);
                        if (tuple != nullptr) {
                            dev_root_probe_started = true;
                            const qiv::app::PrivateAdbSupervisor* adb_ptr = adb_supervisor.get();
                            const uint16_t adb_port = devices->adb_bound_port();
                            const std::string inst_uuid = active_instance->instance_uuid;
                            const uint64_t gen_copy = active_root_generation;
                            const qiv::app::RootTupleEntry tuple_copy = *tuple;
                            dev_root_probe_thread = std::thread(
                                [adb_ptr, adb_port, inst_uuid, boot_id_copy = active_boot_id,
                                 gen_copy, tuple_copy, pending_init = active_root_pending_activation,
                                 lock_ptr = &active_lock,
                                 &root_workspace_store, &active_root_committed,
                                 &dev_root_probe_cancel, &live_root_probe]() {
                                    auto sleep_cancellable = [&](uint32_t total_ms) -> bool {
                                        uint32_t elapsed = 0u;
                                        while (elapsed < total_ms) {
                                            if (dev_root_probe_cancel.load(std::memory_order_acquire)) {
                                                return false;
                                            }
                                            const uint32_t step = std::min<uint32_t>(250u, total_ms - elapsed);
                                            Sleep(step);
                                            elapsed += step;
                                        }
                                        return !dev_root_probe_cancel.load(std::memory_order_acquire);
                                    };
                                    auto write_host_live = [&](const qiv::app::RootStatusSnapshot& s) {
                                        if (const auto w = root_workspace_store.write_live_status_snapshot(
                                                inst_uuid, s);
                                            !w.has_value()) {
                                            std::fprintf(stderr,
                                                         "[QivRoot] Warning: failed writing live_status.json (%d).\n",
                                                         static_cast<int>(w.error().code));
                                        }
                                    };

                                    const std::string serial =
                                        "127.0.0.1:" + std::to_string(adb_port);
                                    const std::wstring wserial =
                                        L"127.0.0.1:" + std::to_wstring(adb_port);
                                    const std::array<std::wstring_view, 2> conn_args{
                                        L"connect", wserial};
                                    bool pending_active = pending_init;
                                    uint64_t seq = 0u;
                                    int pending_attempts = 0;

                                    // Publish Verifying immediately so parent Settings advances to step 5 live.
                                    {
                                        qiv::app::RootStatusSnapshot init_snap{};
                                        init_snap.schema = qiv::app::kRootStatusSchemaVersion;
                                        init_snap.instance_id = inst_uuid;
                                        init_snap.generation = gen_copy;
                                        init_snap.boot_id = boot_id_copy;
                                        init_snap.sequence = ++seq;
                                        init_snap.selected_mode = pending_active
                                                                      ? qiv::app::RootMode::Stock
                                                                      : qiv::app::RootMode::Developer;
                                        init_snap.requested_mode = qiv::app::RootMode::Developer;
                                        init_snap.running_mode = qiv::app::RootRunningMode::Developer;
                                        init_snap.phase = qiv::app::RootPhase::Verifying;
                                        init_snap.runtime.state = qiv::app::RootRuntimeState::Unknown;
                                        init_snap.runtime.source = std::string(qiv::app::kRootRuntimeSource);
                                        init_snap.runtime.observed_at_ms = 0u;
                                        init_snap.runtime.expires_at_ms = qiv::app::kMaxRootObservationTtlMs;
                                        init_snap.manager.state = qiv::app::RootManagerState::Unknown;
                                        init_snap.manager.source = std::string(qiv::app::kRootManagerSource);
                                        init_snap.manager.observed_at_ms = 0u;
                                        init_snap.manager.expires_at_ms = qiv::app::kMaxRootObservationTtlMs;
                                        init_snap.build_id = tuple_copy.tuple_id;
                                        write_host_live(init_snap);
                                    }

                                    while (!dev_root_probe_cancel.load(std::memory_order_acquire)) {
                                        const auto conn_res = adb_ptr->run_server_command(
                                            conn_args, 6000u, 16384u, &dev_root_probe_cancel);
                                        if (dev_root_probe_cancel.load(std::memory_order_acquire)) {
                                            return;
                                        }
                                        bool probe_ok = false;
                                        if (conn_res.has_value() && !conn_res->timed_out &&
                                            conn_res->exit_code == 0) {
                                            auto obs = qiv::app::probe_developer_guest_health(
                                                *adb_ptr, serial, tuple_copy, &dev_root_probe_cancel);
                                            if (dev_root_probe_cancel.load(std::memory_order_acquire)) {
                                                return;
                                            }
                                            if (obs.has_value()) {
                                                probe_ok = true;
                                                const auto decision = qiv::app::evaluate_probe_transition(
                                                    pending_active, *obs, tuple_copy.magisk_version);
                                                if (pending_active && decision.commit_allowed &&
                                                    lock_ptr != nullptr && lock_ptr->valid()) {
                                                    const auto com = root_workspace_store.commit_candidate(
                                                        *lock_ptr, inst_uuid, boot_id_copy, true, true);
                                                    if (com.has_value()) {
                                                        pending_active = false;
                                                        active_root_committed.store(
                                                            true, std::memory_order_release);
                                                    } else {
                                                        std::fprintf(stderr,
                                                                     "[QivRoot] Warning: commit_candidate failed (%d).\n",
                                                                     static_cast<int>(com.error().code));
                                                    }
                                                }
                                                const qiv::app::RootPhase eff_phase =
                                                    (pending_active && decision.commit_allowed)
                                                        ? qiv::app::RootPhase::Verifying
                                                        : decision.next_phase;
                                                {
                                                    std::lock_guard<std::mutex> lock(live_root_probe.mu);
                                                    live_root_probe.has_observation = true;
                                                    live_root_probe.obs = *obs;
                                                    live_root_probe.observed_at = Clock::now();
                                                    live_root_probe.phase = eff_phase;
                                                    live_root_probe.error_code = decision.error_code;
                                                    live_root_probe.retryable = decision.retryable;
                                                }
                                                qiv::app::RootStatusSnapshot snap{};
                                                snap.schema = qiv::app::kRootStatusSchemaVersion;
                                                snap.instance_id = inst_uuid;
                                                snap.generation = gen_copy;
                                                snap.boot_id = boot_id_copy;
                                                snap.sequence = ++seq;
                                                snap.selected_mode = pending_active
                                                                         ? qiv::app::RootMode::Stock
                                                                         : qiv::app::RootMode::Developer;
                                                snap.requested_mode =
                                                    (eff_phase == qiv::app::RootPhase::Verifying)
                                                        ? std::optional<qiv::app::RootMode>(qiv::app::RootMode::Developer)
                                                        : std::nullopt;
                                                snap.running_mode = qiv::app::RootRunningMode::Developer;
                                                snap.phase = eff_phase;
                                                snap.runtime.state = obs->runtime_state;
                                                snap.runtime.source = std::string(qiv::app::kRootRuntimeSource);
                                                snap.runtime.observed_at_ms = obs->guest_observed_ms;
                                                snap.runtime.expires_at_ms =
                                                    obs->guest_observed_ms + qiv::app::kMaxRootObservationTtlMs;
                                                snap.manager.state = obs->manager_state;
                                                snap.manager.source = std::string(qiv::app::kRootManagerSource);
                                                snap.manager.observed_at_ms = obs->guest_observed_ms;
                                                snap.manager.expires_at_ms =
                                                    obs->guest_observed_ms + qiv::app::kMaxRootObservationTtlMs;
                                                snap.build_id = tuple_copy.tuple_id;
                                                snap.magisk_version =
                                                    (obs->magisk_version.has_value() &&
                                                     !obs->magisk_version->empty())
                                                        ? obs->magisk_version
                                                        : std::nullopt;
                                                snap.error_code = decision.error_code;
                                                snap.retryable = decision.retryable;
                                                write_host_live(snap);
                                                if (const auto pub = qiv::app::publish_readonly_status_snapshot(
                                                        *adb_ptr, serial, snap);
                                                    !pub.has_value()) {
                                                    std::fprintf(stderr,
                                                                 "[QivRoot] Warning: failed publishing status snapshot (%d).\n",
                                                                 static_cast<int>(pub.error().code));
                                                }
                                            }
                                        }
                                        if (pending_active) {
                                            ++pending_attempts;
                                            if (pending_attempts >= 30) {
                                                // Allow ~60s for early Android boot before stopping pending retries.
                                                return;
                                            }
                                            if (!sleep_cancellable(2000u)) {
                                                return;
                                            }
                                        } else {
                                            if (!sleep_cancellable(probe_ok ? 15000u : 10000u)) {
                                                return;
                                            }
                                        }
                                    }
                                });
                        }
                    }
                } else if (boot_adopted) {
                    const double boot_s =
                        std::chrono::duration<double>(now - boot_android_start).count();
                    hud.boot.progress = std::min(0.97f, 0.85f + 0.12f * static_cast<float>(boot_s / 15.0));
                    hud.boot.stage_text = "Booting Android 16...";
                    if (devices && devices->asg_device() != nullptr) {
                        const bool peer_ready =
                            (devices->balloon_device() != nullptr && devices->balloon_device()->is_guest_ready()) ||
                            (devices->touch_device() != nullptr && devices->touch_device()->is_guest_ready()) ||
                            (devices->audio_device() != nullptr && devices->audio_device()->is_guest_ready()) ||
                            (devices->net_device() != nullptr && devices->net_device()->is_guest_ready()) ||
                            (devices->camera_device() != nullptr && devices->camera_device()->is_guest_ready());
                        if (const auto abi_err = qiv::devices::check_asg_guest_abi_ready(
                                devices->asg_device()->is_guest_ready(), peer_ready, boot_s);
                            abi_err.has_value()) {
                            boot_failed = true;
                            hud.boot.failed = true;
                            hud.boot.error_text = *abi_err;
                            std::fprintf(stderr, "[QivBoot] %s\n", abi_err->c_str());
                            if (benchmark_mode) {
                                break;
                            }
                        }
                    }
                }
            }
            if (hud.boot.request_close) {
                hud.boot.request_close = false;
                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            }
        } else if (hud.boot.request_close) {
            hud.boot.request_close = false;
            PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
        }

        // React cleanly to in-guest reboot, ACPI poweroff, or fatal VM exit (zero freeze).
        if (!vm_exit_handled && vm && vm->stop_requested()) {
            const auto reason = vm->exit_reason();
            constexpr uint32_t kMaxAutoReboots = 3u;
            if (reason == qiv::vmm::VmExitReason::GuestReboot) {
                vm_exit_handled = true;
                const double uptime_s =
                    std::chrono::duration<double>(now - boot_android_start).count();
                if (active_instance.has_value() && uptime_s >= 5.0 && opts.reboot_count < kMaxAutoReboots) {
                    restart_on_exit = true;
                    next_reboot_count = opts.reboot_count + 1u;
                } else if (opts.reboot_count >= kMaxAutoReboots) {
                    std::fprintf(stderr, "[QivVMM] Suppressing auto-restart after %u consecutive guest reboots.\n",
                                 opts.reboot_count);
                }
                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            } else if (reason == qiv::vmm::VmExitReason::GuestPowerOff) {
                vm_exit_handled = true;
                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            } else if (reason == qiv::vmm::VmExitReason::FatalError) {
                vm_exit_handled = true;
                if (active_instance.has_value() &&
                    active_root_mode == qiv::app::RootMode::Developer &&
                    !active_boot_id.empty()) {
                    qiv::app::RootWorkspaceStore root_store(instance_mgr.developer_root());
                    if (const auto ex = root_store.record_writer_exit(
                            active_instance->instance_uuid, active_boot_id);
                        !ex.has_value()) {
                        std::fprintf(stderr,
                                     "[QivRoot] Warning: failed recording writer exit (%d).\n",
                                     static_cast<int>(ex.error().code));
                    }
                }
                std::fprintf(stderr, "[QivVMM] Guest exited with fatal VM error; closing window.\n");
                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            }
        }

        // Poll background 1-click Google Play Store installer progress without blocking UI thread.
        {
            const auto gp = gms_installer.progress();
            hud.gms.installing = gms_installer.is_running();
            hud.gms.stage_text = gp.status_text;
            hud.gms.error_text = gp.error_text;
            if (gp.bytes_total > 0ULL) {
                hud.gms.progress = std::clamp(
                    static_cast<float>(gp.bytes_done) / static_cast<float>(gp.bytes_total), 0.0f, 1.0f);
            } else if (gp.stage == qiv::app::GmsInstallStage::Completed) {
                hud.gms.progress = 1.0f;
            } else if (gp.stage == qiv::app::GmsInstallStage::PackingOverlay) {
                hud.gms.progress = 0.85f;
            } else if (gp.stage == qiv::app::GmsInstallStage::ExtractingArchive) {
                hud.gms.progress = 0.65f;
            } else if (gp.stage == qiv::app::GmsInstallStage::VerifyingChecksum) {
                hud.gms.progress = 0.55f;
            } else if (gp.stage == qiv::app::GmsInstallStage::ResolvingManifest) {
                hud.gms.progress = 0.08f;
            }
            if (gp.stage == qiv::app::GmsInstallStage::Completed && !gms_completion_handled) {
                gms_completion_handled = true;
                hud.gms.overlay_present = true;
                hud.gms.enabled_for_instance = true;
                hud.gms.restart_recommended = true;
                const std::string target_id =
                    !gms_install_target_id.empty()
                        ? gms_install_target_id
                        : (active_instance ? active_instance->id
                                           : instance_mgr.resolve_preferred_instance_id());
                if (auto loaded = instance_mgr.load_instance(target_id); loaded.has_value()) {
                    loaded->gms_enabled = true;
                    if (const auto sv = instance_mgr.save_instance(*loaded); !sv.has_value()) {
                        std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
                    }
                    if (active_instance && active_instance->id == loaded->id) {
                        active_instance = *loaded;
                    }
                    if (hud.settings_draft.instance_id == loaded->id) {
                        hud.settings_draft.gms_enabled = true;
                    }
                    (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
                    (void)qiv::app::pulse_ipc_event(qiv::app::ipc_reload_event_name(instances_root, loaded->id));
                }
                hud.instances = build_instance_cards(
                    instance_mgr, active_instance ? active_instance->id : "");
                set_toast("Google Play Store overlay ready — restart device to activate.", 6.0);
            }
        }

        // Non-blocking poll of RootActivationController + cached workspace status (zero render-loop hashing/ADB).
        {
            const auto rctrl = root_controller.status();
            const bool finished_now = root_ui_cache.was_in_progress && !rctrl.in_progress;
            root_ui_cache.was_in_progress = rctrl.in_progress;
            if (finished_now) {
                root_ui_cache.last_error_code = rctrl.error_code;
                root_ui_cache.last_retryable = rctrl.retryable;
                root_ui_cache.last_status_detail = rctrl.detail;
                refresh_root_ui(true);
                const std::string target_id =
                    !root_ui_cache.active_op_instance_id.empty()
                        ? root_ui_cache.active_op_instance_id
                        : resolve_root_target_id();
                root_ui_cache.active_op_instance_id.clear();
                if (!target_id.empty()) {
                    (void)qiv::app::pulse_ipc_event(
                        qiv::app::ipc_manager_refresh_event_name(instances_root));
                    (void)qiv::app::pulse_ipc_event(
                        qiv::app::ipc_settings_reload_event_name(instances_root, target_id));
                }
                const RootPostAction post_act = root_ui_cache.pending_post_action;
                root_ui_cache.pending_post_action = RootPostAction::None;
                if ((post_act == RootPostAction::BootStockIfClean ||
                     post_act == RootPostAction::BootStockForceOffline) &&
                    rctrl.error_code == qiv::app::RootErrorCode::None &&
                    !target_id.empty()) {
                    const auto disk_snap = root_ui_worker.snapshot();
                    const bool corrupt =
                        disk_snap.instance_id == target_id &&
                        disk_snap.inspection.has_value() &&
                        (disk_snap.inspection->journal_corrupt ||
                         disk_snap.inspection->pointer_ambiguous);
                    const bool force_offline =
                        (post_act == RootPostAction::BootStockForceOffline) || corrupt;
                    if (opts.settings_mode) {
                        (void)spawn_qivplayer_instance_process(
                            effective_android_dir,
                            instances_root,
                            effective_kernel_path,
                            target_id,
                            opts.gms_overlay_path,
                            0u,
                            false,
                            opts.keymap_path,
                            0u,
                            force_offline);
                        set_toast(
                            corrupt
                                ? "Booting Stock offline (corrupt developer metadata preserved)..."
                                : "Booting Stock mode...",
                            5.0);
                    } else if (active_instance.has_value() && active_instance->id == target_id) {
                        restart_on_exit = true;
                        restart_force_stock_offline = force_offline;
                        PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                    }
                } else if (!rctrl.detail.empty()) {
                    set_toast(rctrl.detail, 5.0);
                }
            } else {
                refresh_root_ui(false);
            }
        }

        // Non-blocking HUD sync with background BalloonHudWorker.
        if (balloon_hud_worker) {
            balloon_hud_worker->set_auto_reclaim(hud.memory.auto_reclaim);
            if (hud.memory.request_reclaim_slabs) {
                hud.memory.request_reclaim_slabs = false;
                balloon_hud_worker->trigger_manual_reclaim();
            }
            const auto snap = balloon_hud_worker->snapshot();
            hud.memory.total_slabs = snap.total_slabs;
            hud.memory.committed_slabs = snap.committed_slabs;
            hud.memory.ballooned_slabs = snap.ballooned_slabs;
            hud.memory.guest_mem_total_kb = snap.guest_mem_total_kb;
            hud.memory.guest_mem_available_kb = snap.guest_mem_available_kb;
            hud.memory.guest_zram_used_kb = snap.guest_zram_used_kb;
        }
        hud.memory.slabs_pinned = slabs_currently_pinned;

        if (hud.request_open_keymap_editor) {
            hud.request_open_keymap_editor = false;
            // Review Focus #4: Always exit Aim Lock before opening the visual Keymap Editor.
            if (input_bridge) {
                input_bridge->force_release_and_unlock();
            }
            hud.keymap_profiles = qiv::input::list_keymap_profiles(qiv::input::default_keymaps_dir());
            overlay.open_keymap_editor(keymap, hud.active_keymap_name, hud.keymap_profiles);
        }

        decltype(presenter.latest()) latest_gframe{};
        if (vm_window_mode && compositor.has_value()) {
            latest_gframe = presenter.latest();
        }
        const float* bg_rgba =
            (!hud.dark_theme && latest_gframe.srv == nullptr) ? clear_rgba_light : clear_rgba_dark;
        swapchain.begin_frame(bg_rgba);
        if (vm_window_mode && compositor.has_value()) {
            hud.gfx.guest_frames = presenter.presented_frame_count();
            hud.gfx.active_contexts = (devices && devices->asg_device())
                                          ? devices->asg_device()->active_context_count()
                                          : 0u;
            if (gpu_supervisor) {
                static auto last_worker_tel_poll = std::chrono::steady_clock::time_point{};
                static uint32_t last_seen_restarts = 0u;
                static bool last_seen_halted = false;
                const auto now_tel = std::chrono::steady_clock::now();
                if (now_tel - last_worker_tel_poll >= std::chrono::milliseconds(250)) {
                    last_worker_tel_poll = now_tel;
                    gpu_supervisor->request_telemetry_refresh();
                    const uint32_t rc = gpu_supervisor->restart_count();
                    const bool halted = gpu_supervisor->is_halted();
                    if (rc != last_seen_restarts || (halted && !last_seen_halted)) {
                        last_seen_restarts = rc;
                        last_seen_halted = halted;
                        hud.gfx.vulkan_active = gpu_supervisor->vulkan_active();
                        hud.gfx.renderer_name = gpu_supervisor->renderer_label();
                        if (auto bmsg = gpu_supervisor->banner_message(); !bmsg.empty()) {
                            set_toast(std::move(bmsg), halted ? 10.0 : 5.0);
                        }
                    }
                }
                const auto cached_worker_tel = gpu_supervisor->cached_telemetry_snapshot();
                hud.gfx.cpu_readbacks = cached_worker_tel.cpu_readbacks;
                hud.gfx.transcoded_textures = cached_worker_tel.transcoded_textures;
                hud.gfx.transcoded_vram_saved_bytes = cached_worker_tel.transcoded_vram_saved;
                hud.gfx.shader_cache_hits = cached_worker_tel.shader_cache_hits;
                hud.gfx.shader_cache_bytes = cached_worker_tel.shader_cache_bytes;
                hud.gfx.vk_pipeline_cache_loaded = cached_worker_tel.vk_pipeline_cache_loaded;
                hud.gfx.vk_submissions = cached_worker_tel.vk_submissions;
                hud.gfx.vk_active_sessions = cached_worker_tel.vk_active_sessions;
            } else {
                hud.gfx.cpu_readbacks =
                    (angle_backend ? angle_backend->cpu_readback_count() : 0ULL) +
                    (vulkan_backend ? vulkan_backend->cpu_readback_count() : 0ULL);
                hud.gfx.transcoded_textures =
                    (angle_backend ? angle_backend->transcoded_texture_count() : 0ULL) +
                    (vulkan_backend ? vulkan_backend->transcoded_texture_count() : 0ULL);
                hud.gfx.transcoded_vram_saved_bytes =
                    (angle_backend ? angle_backend->transcoded_vram_saved_bytes() : 0ULL) +
                    (vulkan_backend ? vulkan_backend->transcoded_vram_saved_bytes() : 0ULL);
                hud.gfx.shader_cache_hits =
                    angle_backend ? angle_backend->shader_cache_hits() : 0ULL;
                hud.gfx.shader_cache_bytes =
                    (angle_backend ? angle_backend->shader_cache_bytes() : 0ULL) +
                    (vulkan_backend ? vulkan_backend->pipeline_cache_bytes() : 0ULL);
                hud.gfx.vk_pipeline_cache_loaded =
                    vulkan_backend ? vulkan_backend->pipeline_cache_loaded() : false;
                hud.gfx.vk_submissions =
                    vulkan_backend ? vulkan_backend->vk_submissions_count() : 0ULL;
                hud.gfx.vk_active_sessions =
                    vulkan_backend ? vulkan_backend->vk_active_sessions_count() : 0u;
            }
            hud.gfx.frame_width = latest_gframe.width;
            hud.gfx.frame_height = latest_gframe.height;
            const uint32_t bar_h = overlay.effective_top_bar_height(hud);
            const uint32_t dock_w = overlay.effective_right_dock_width(hud);
            const auto vp = qiv::shell::compute_guest_viewport(
                swapchain.width(), swapchain.height(), bar_h, dock_w);
            if (latest_gframe.width > 0u && latest_gframe.height > 0u) {
                if (last_guest_frame_w > 0u && last_guest_frame_h > 0u &&
                    ((last_guest_frame_w > last_guest_frame_h) != (latest_gframe.width > latest_gframe.height))) {
                    // Guest orientation flipped live: resize non-fullscreen, non-maximized window cleanly.
                    if (!window.is_fullscreen() && !window.is_minimized() &&
                        !window.is_maximized() && !benchmark_mode) {
                        RECT work_rc{0, 0, 1920, 1040};
                        HMONITOR mon = MonitorFromWindow(window.hwnd(), MONITOR_DEFAULTTONEAREST);
                        MONITORINFO mi{};
                        mi.cbSize = sizeof(mi);
                        if (mon != nullptr && GetMonitorInfoW(mon, &mi) != FALSE) {
                            work_rc = mi.rcWork;
                        } else {
                            (void)SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_rc, 0);
                        }
                        const uint32_t ww = static_cast<uint32_t>(std::max<LONG>(640, work_rc.right - work_rc.left));
                        const uint32_t wh = static_cast<uint32_t>(std::max<LONG>(480, work_rc.bottom - work_rc.top));
                        const auto [fit_w, fit_h] = qiv::shell::compute_fitted_window_client_size(
                            latest_gframe.width, latest_gframe.height, bar_h, ww, wh, dock_w);
                        window.set_window_position_and_client_size(0, 0, fit_w, fit_h, false);
                    }
                }
                last_guest_frame_w = latest_gframe.width;
                last_guest_frame_h = latest_gframe.height;
            }
            const bool want_custom_cursor =
                active_instance.has_value() && active_instance->custom_cursor &&
                !hud.input.aim_locked && !hud.boot.active;
            window.set_custom_cursor_enabled(want_custom_cursor);
            window.set_custom_cursor_rect(RECT{
                static_cast<LONG>(vp.x),
                static_cast<LONG>(vp.y),
                static_cast<LONG>(vp.x + vp.width),
                static_cast<LONG>(vp.y + vp.height),
            });
            if (input_bridge) {
                const uint32_t fallback_w = launch_instance_cfg.has_value() ? launch_instance_cfg->width : 1280u;
                const uint32_t fallback_h = launch_instance_cfg.has_value() ? launch_instance_cfg->height : 720u;
                const uint32_t gw = (latest_gframe.width > 0u) ? latest_gframe.width : fallback_w;
                const uint32_t gh = (latest_gframe.height > 0u) ? latest_gframe.height : fallback_h;
                input_bridge->set_viewport(vp.width, vp.height, gw, gh, vp.y, dock_w);
            }
            if (latest_gframe.srv != nullptr) {
                compositor->draw(
                    swapchain.context(),
                    latest_gframe.srv.Get(),
                    swapchain.width(),
                    swapchain.height(),
                    latest_gframe.width,
                    latest_gframe.height,
                    latest_gframe.y_inverted,
                    latest_gframe.keyed_mutex.Get(),
                    bar_h,
                    dock_w);
                if (!benchmark_mode && active_instance.has_value()) {
                    if (first_guest_frame_at == Clock::time_point{}) {
                        first_guest_frame_at = now;
                    } else if (!thumb_captured_initial &&
                               std::chrono::duration<double>(now - first_guest_frame_at).count() >= 3.0) {
                        capture_active_thumbnail();
                        thumb_captured_initial = true;
                        last_thumb_capture_at = now;
                    } else if (thumb_captured_initial &&
                               std::chrono::duration<double>(now - last_thumb_capture_at).count() >= 15.0) {
                        capture_active_thumbnail();
                        last_thumb_capture_at = now;
                    }
                }
            }
        }
        if (input_bridge && devices && devices->touch_device() != nullptr) {
            hud.input.aim_locked = (input_bridge->mode() == qiv::input::InputMode::AimLocked);
            hud.input.active_touches = input_bridge->active_touch_count();
            hud.input.events_pushed = devices->touch_device()->events_pushed();
            hud.input.events_dropped = devices->touch_device()->events_dropped();
        }
        if (const uint64_t rev = app_tab_bridge.revision(); rev != last_app_tab_rev) {
            last_app_tab_rev = rev;
            const auto entries = app_tab_bridge.snapshot_tabs();
            hud.app_tabs.clear();
            hud.app_tabs.reserve(entries.size());
            for (const auto& e : entries) {
                hud.app_tabs.push_back(qiv::shell::HudAppTab{
                    .task_id = e.task_id,
                    .package_name = e.package_name,
                    .title = e.title,
                    .active = e.active,
                });
            }
        }
        if (opts.location_picker_mode && map_geo_client && map_picker_view) {
            auto ready = map_geo_client->poll_ready_tiles();
            for (const auto& t : ready) {
                map_picker_view->ingest_tile_png(t.key, t.png_bytes);
            }
            auto failed_tiles = map_geo_client->poll_failed_tiles();
            for (const auto& fk : failed_tiles) {
                map_picker_view->note_tile_failed(fk);
            }
            if (auto sres = map_geo_client->poll_search_result(); sres.has_value()) {
                if (sres->result.has_value()) {
                    const size_t n = sres->result->size();
                    map_picker_view->set_search_results(
                        std::move(*sres->result),
                        n == 0u ? "No places found for query."
                                : ("Found " + std::to_string(n) + " result(s). Click one to pin."));
                } else {
                    map_picker_view->set_search_results({}, "Search failed: " + sres->result.error());
                }
            }
            if (auto ipres = map_geo_client->poll_ip_geo_result(); ipres.has_value()) {
                map_picker_view->set_ip_geo_result(ipres->result);
            }
            map_picker_view->set_offline_hint(map_geo_client->is_offline_hint());
        }

        qiv::shell::MapPickerUiActions map_actions{};
        overlay.render(hud, map_picker_view.get(), &map_actions);

        if (opts.location_picker_mode && map_geo_client && map_picker_view) {
            for (const auto& tk : map_actions.tiles_to_request) {
                map_geo_client->request_tile(tk);
            }
            if (map_actions.search_query.has_value()) {
                (void)map_geo_client->request_search(*map_actions.search_query);
            }
            if (map_actions.request_ip_geo) {
                map_geo_client->request_approximate_ip_location();
            }
            if (map_actions.auto_ip_center_changed) {
                if (auto loaded = instance_mgr.load_instance(settings_target_id); loaded.has_value()) {
                    loaded->gnss_use_ip_center = map_actions.auto_ip_center_value;
                    if (const auto sv = instance_mgr.save_instance(*loaded); !sv.has_value()) {
                        std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
                    }
                    (void)qiv::app::pulse_ipc_event(
                        qiv::app::ipc_settings_reload_event_name(instances_root, loaded->id));
                }
            }
            if (map_actions.apply_live) {
                if (auto loaded = instance_mgr.load_instance(settings_target_id); loaded.has_value()) {
                    const auto& st = map_picker_view->state();
                    loaded->gnss_mode = "fixed";
                    loaded->gnss_preset_id = st.preset_id;
                    loaded->gnss_latitude = st.pin_lat;
                    loaded->gnss_longitude = st.pin_lon;
                    loaded->gnss_altitude_m = st.pin_altitude_m;
                    qiv::app::sanitize_gnss_config(*loaded);
                    if (auto sv = instance_mgr.save_instance(*loaded); sv.has_value()) {
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_reload_event_name(instances_root, loaded->id));
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_settings_reload_event_name(instances_root, loaded->id));
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_manager_refresh_event_name(instances_root));
                        map_picker_view->state().status_text = "Virtual location applied live.";
                        set_toast("Virtual location applied live.", 3.0);
                    } else {
                        map_picker_view->state().status_text = "Save failed: " + sv.error();
                    }
                }
            }
            if (map_actions.close_window) {
                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
            }
        }

        // Handle navigation actions.
        if (hud.pending_nav_action != qiv::shell::HudNavAction::None) {
            const auto action = hud.pending_nav_action;
            hud.pending_nav_action = qiv::shell::HudNavAction::None;
            if (action == qiv::shell::HudNavAction::ToggleHud) {
                hud.visible = !hud.visible;
            } else if (input_bridge) {
                if (action == qiv::shell::HudNavAction::Home) {
                    for (auto& t : hud.app_tabs) {
                        t.active = false;
                    }
                    app_tab_bridge.request_refresh();
                } else if (action == qiv::shell::HudNavAction::Back ||
                           action == qiv::shell::HudNavAction::Recents) {
                    app_tab_bridge.notify_user_interaction();
                }
                switch (action) {
                    case qiv::shell::HudNavAction::Back:
                        input_bridge->send_android_key_click(158u);
                        break;
                    case qiv::shell::HudNavAction::Home:
                        input_bridge->send_android_key_click(172u);
                        break;
                    case qiv::shell::HudNavAction::Recents:
                        input_bridge->send_android_key_click(580u);
                        break;
                    case qiv::shell::HudNavAction::VolumeUp:
                        input_bridge->send_android_key_click(115u);
                        break;
                    case qiv::shell::HudNavAction::VolumeDown:
                        input_bridge->send_android_key_click(114u);
                        break;
                    case qiv::shell::HudNavAction::Power:
                        input_bridge->send_android_key_click(116u);
                        break;
                    case qiv::shell::HudNavAction::ToggleAimLock:
                        input_bridge->toggle_aim_lock();
                        break;
                    case qiv::shell::HudNavAction::ToggleHud:
                    case qiv::shell::HudNavAction::None:
                        break;
                }
            }
        }

        if (screenshot_requested_hotkey &&
            hud.pending_ui_action.kind == qiv::shell::HudUiActionKind::None) {
            screenshot_requested_hotkey = false;
            hud.pending_ui_action.kind = qiv::shell::HudUiActionKind::TakeScreenshot;
        }
        if (fullscreen_requested_hotkey &&
            hud.pending_ui_action.kind == qiv::shell::HudUiActionKind::None) {
            fullscreen_requested_hotkey = false;
            hud.pending_ui_action.kind = qiv::shell::HudUiActionKind::ToggleFullscreen;
        }

        // Handle Fluent Shell UI management actions.
        if (hud.pending_ui_action.kind != qiv::shell::HudUiActionKind::None) {
            auto act = std::move(hud.pending_ui_action);
            hud.pending_ui_action = {};
            const std::string active_id = active_instance ? active_instance->id : "";

            switch (act.kind) {
                case qiv::shell::HudUiActionKind::RefreshInstances: {
                    hud.instances = build_instance_cards(instance_mgr, active_id);
                    break;
                }
                case qiv::shell::HudUiActionKind::TakeScreenshot: {
                    if (latest_gframe.srv == nullptr) {
                        set_toast("No active Android frame to capture yet.");
                    } else {
                        Microsoft::WRL::ComPtr<ID3D11Resource> res;
                        latest_gframe.srv->GetResource(&res);
                        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
                        if (res && SUCCEEDED(res.As(&tex))) {
                            const auto out_png = qiv::shell::default_screenshot_path();
                            const auto cap = qiv::shell::capture_texture_to_png(
                                swapchain.device(),
                                swapchain.context(),
                                tex.Get(),
                                latest_gframe.keyed_mutex.Get(),
                                out_png);
                            if (cap.has_value()) {
                                set_toast("Screenshot saved: " + cap->filename().string());
                            } else {
                                set_toast("Screenshot failed: " + cap.error());
                            }
                        } else {
                            set_toast("Screenshot failed: could not resolve frame texture.");
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::InstallApk: {
                    if (!devices || devices->adb_bound_port() == 0u) {
                        set_toast("ADB is not active on this instance.");
                    } else if (!adb_supervisor) {
                        set_toast("Private ADB supervisor is not active (adb.exe unavailable).");
                    } else if (auto apk = qiv::shell::pick_apk_file_dialog(window.hwnd()); apk.has_value()) {
                        const uint16_t port = devices->adb_bound_port();
                        const qiv::app::PrivateAdbSupervisor* adb_sup = adb_supervisor.get();
                        const std::filesystem::path& apk_path = *apk;
                        const auto u8_name = apk_path.u8string();
                        const std::string utf8_path(
                            reinterpret_cast<const char*>(u8_name.data()), u8_name.size());
                        const auto pkg_kind = qiv::app::classify_apk_package_path(utf8_path);
                        if (pkg_kind == qiv::app::ApkPackageKind::Unsupported) {
                            set_toast("Unsupported package type (expected .apk, .apks, .xapk, or .apkm).", 4.0);
                            break;
                        }
                        if (!tool_runner.start_task(
                                "Installing " + apk_path.filename().string() + "...",
                                [adb_sup, port, apk_copy = apk_path, pkg_kind](const std::atomic<bool>& cancel) -> std::string {
                                    const std::wstring serial = L"127.0.0.1:" + std::to_wstring(port);
                                    if (const auto conn = run_adb_command_sync(adb_sup, 0u, {L"connect", serial}, &cancel); !conn.has_value()) {
                                        return "APK install failed: " + conn.error();
                                    }
                                    if (pkg_kind == qiv::app::ApkPackageKind::SingleApk) {
                                        auto res = run_adb_command_sync(
                                            adb_sup, port, {L"install", L"-r", apk_copy.wstring()}, &cancel);
                                        if (!res.has_value()) {
                                            return "APK install failed: " + res.error();
                                        }
                                        return "Installed APK: " + apk_copy.filename().string();
                                    }

                                    // Split bundle (.apks / .xapk / .apkm): pre-validated staging + install-multiple + OBB push.
                                    auto staged = qiv::app::stage_apk_bundle_for_install(apk_copy, &cancel);
                                    if (!staged.has_value()) {
                                        return "Bundle install failed: " + staged.error();
                                    }
                                    std::vector<std::wstring> cmd{L"install-multiple", L"-r"};
                                    for (const auto& split_apk : staged->apk_paths) {
                                        cmd.push_back(split_apk.wstring());
                                    }
                                    if (const auto ires = run_adb_command_sync(adb_sup, port, cmd, &cancel); !ires.has_value()) {
                                        return "Split-APK install failed: " + ires.error();
                                    }
                                    for (const auto& [host_obb, remote_obb] : staged->obb_files) {
                                        const size_t slash = remote_obb.rfind('/');
                                        if (slash != std::string::npos) {
                                            const std::wstring remote_dir =
                                                utf8_to_wide(remote_obb.substr(0u, slash));
                                            if (const auto mk = run_adb_command_sync(
                                                    adb_sup, port, {L"shell", L"mkdir", L"-p", remote_dir}, &cancel);
                                                !mk.has_value()) {
                                                return "Installed split APKs, but creating OBB directory failed: " +
                                                       mk.error();
                                            }
                                        }
                                        if (const auto pres = run_adb_command_sync(
                                                adb_sup, port, {L"push", host_obb.wstring(), utf8_to_wide(remote_obb)},
                                                &cancel);
                                            !pres.has_value()) {
                                            return "Installed split APKs, but OBB push failed: " + pres.error();
                                        }
                                    }
                                    return "Installed bundle (" +
                                           std::to_string(staged->apk_paths.size()) + " APK(s)" +
                                           (staged->obb_files.empty()
                                                ? ""
                                                : (", " + std::to_string(staged->obb_files.size()) + " OBB")) +
                                           "): " + apk_copy.filename().string();
                                })) {
                            set_toast("Another ADB task is already running.");
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::DiskCleanup: {
                    const std::string target_id = act.target_instance_id.empty()
                                                      ? active_id
                                                      : act.target_instance_id;
                    uint16_t port = 0u;
                    if (active_instance && active_instance->id == target_id &&
                        devices && devices->adb_bound_port() != 0u) {
                        port = devices->adb_bound_port();
                    } else if (!target_id.empty() && instance_mgr.is_instance_running(target_id)) {
                        if (auto loaded = instance_mgr.load_instance(target_id); loaded.has_value()) {
                            port = loaded->adb_enabled ? loaded->adb_port : 0u;
                        }
                    }
                    if (port == 0u) {
                        set_toast("Launch this instance to run Android fstrim disk cleanup.");
                    } else {
                        const bool use_session_sup =
                            (adb_supervisor != nullptr && active_instance.has_value() &&
                             active_instance->id == target_id);
                        const qiv::app::PrivateAdbSupervisor* adb_sup =
                            use_session_sup ? adb_supervisor.get() : nullptr;
                        std::filesystem::path target_adb_home;
                        if (adb_sup == nullptr) {
                            if (!qiv::app::is_valid_instance_id(target_id)) {
                                set_toast("Disk cleanup failed: invalid target instance id.");
                                break;
                            }
                            target_adb_home = instance_mgr.instance_dir(target_id) / "adb_home";
                            const DWORD home_attrs = GetFileAttributesW(target_adb_home.c_str());
                            if (home_attrs == INVALID_FILE_ATTRIBUTES) {
                                set_toast("Disk cleanup failed: target instance private adb_home is missing (relaunch the instance once).");
                                break;
                            }
                            if ((home_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
                                (home_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                                set_toast("Disk cleanup failed: refusing unsafe target instance adb_home.");
                                break;
                            }
                        }
                        if (!tool_runner.start_task(
                                "Running Android disk cleanup (fstrim)...",
                                [adb_sup, target_adb_home, port](const std::atomic<bool>& cancel) -> std::string {
                                    std::unique_ptr<qiv::app::PrivateAdbSupervisor> temp_sup;
                                    struct TempSupGuard {
                                        std::unique_ptr<qiv::app::PrivateAdbSupervisor>& sup;
                                        ~TempSupGuard() {
                                            if (sup) {
                                                sup->shutdown();
                                                sup.reset();
                                            }
                                        }
                                    } guard{temp_sup};

                                    const qiv::app::PrivateAdbSupervisor* active_sup = adb_sup;
                                    if (active_sup == nullptr) {
                                        const auto adb_exe = qiv::app::find_host_adb_executable();
                                        if (adb_exe.empty()) {
                                            return "Disk cleanup failed: adb.exe not found on PATH or Android SDK platform-tools";
                                        }
                                        qiv::app::PrivateAdbConfig cfg{};
                                        cfg.adb_exe = adb_exe;
                                        cfg.key_home_dir = target_adb_home;
                                        cfg.server_port = 0u;
                                        auto sup_res = qiv::app::PrivateAdbSupervisor::create(std::move(cfg));
                                        if (!sup_res.has_value()) {
                                            return "Disk cleanup failed: " + sup_res.error();
                                        }
                                        temp_sup = std::move(*sup_res);
                                        active_sup = temp_sup.get();
                                    }

                                    const std::wstring serial = L"127.0.0.1:" + std::to_wstring(port);
                                    if (const auto conn = run_adb_command_sync(active_sup, 0u, {L"connect", serial}, &cancel); !conn.has_value()) {
                                        return "Disk cleanup failed: " + conn.error();
                                    }
                                    auto res = run_adb_command_sync(
                                        active_sup, port, {L"shell", L"sm", L"fstrim"}, &cancel);
                                    if (!res.has_value()) {
                                        return "Disk cleanup failed: " + res.error();
                                    }
                                    return "Disk cleanup (fstrim) completed.";
                                })) {
                            set_toast("Another ADB task is already running.");
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::OpenManagerWindow: {
                    if (!spawn_qivplayer_helper_window(
                            effective_android_dir, instances_root, effective_kernel_path,
                            opts.gms_overlay_path, L"--manager")) {
                        set_toast("Failed opening Multi-Device Manager window.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::OpenSettingsWindow: {
                    const std::string target_id =
                        act.target_instance_id.empty()
                            ? (!active_id.empty() ? active_id
                                                  : instance_mgr.resolve_preferred_instance_id())
                            : act.target_instance_id;
                    const std::wstring mode_args =
                        L"--settings --instance " + quote_win32_arg(utf8_to_wide(target_id));
                    if (!spawn_qivplayer_helper_window(
                            effective_android_dir, instances_root, effective_kernel_path,
                            opts.gms_overlay_path, mode_args)) {
                        set_toast("Failed opening Device Settings window.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::OpenLocationPicker: {
                    const std::string target_id =
                        act.target_instance_id.empty()
                            ? (!active_id.empty() ? active_id
                                                  : (!settings_target_id.empty()
                                                         ? settings_target_id
                                                         : instance_mgr.resolve_preferred_instance_id()))
                            : act.target_instance_id;
                    const std::wstring mode_args =
                        L"--location-picker --instance " + quote_win32_arg(utf8_to_wide(target_id));
                    if (!spawn_qivplayer_helper_window(
                            effective_android_dir, instances_root, effective_kernel_path,
                            opts.gms_overlay_path, mode_args)) {
                        set_toast("Failed opening Virtual Location picker window.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::CloseSettingsWindow: {
                    PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                    break;
                }
                case qiv::shell::HudUiActionKind::ToggleTheme: {
                    qiv::app::UiPreferences prefs{};
                    prefs.dark_theme = hud.dark_theme;
                    (void)qiv::app::save_ui_preferences(instances_root, prefs);
                    (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
                    for (const auto& inst : instance_mgr.list_instances()) {
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_reload_event_name(instances_root, inst.id));
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_settings_reload_event_name(instances_root, inst.id));
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::ToggleFullscreen: {
                    if (!utility_window_mode) {
                        window.set_fullscreen(!window.is_fullscreen());
                        hud.fullscreen = window.is_fullscreen();
                        set_toast(
                            hud.fullscreen
                                ? "Borderless Fullscreen — press F11 to exit"
                                : "Exited Borderless Fullscreen",
                            3.0);
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::ToggleAlwaysOnTop: {
                    window.set_always_on_top(!window.is_always_on_top());
                    hud.always_on_top = window.is_always_on_top();
                    set_toast(
                        hud.always_on_top ? "Always on Top enabled" : "Always on Top disabled",
                        2.5);
                    break;
                }
                case qiv::shell::HudUiActionKind::ToggleMute: {
                    hud.audio_muted = !hud.audio_muted;
                    if (devices && devices->audio_device() != nullptr) {
                        devices->audio_device()->set_muted(hud.audio_muted);
                    }
                    if (active_instance.has_value()) {
                        active_instance->audio_muted = hud.audio_muted;
                        if (const auto sv = instance_mgr.save_instance(*active_instance); !sv.has_value()) {
                            std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
                        }
                        if (hud.settings_draft.instance_id == active_instance->id) {
                            hud.settings_draft.audio_enabled = !hud.audio_muted;
                        }
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_settings_reload_event_name(instances_root, active_instance->id));
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_manager_refresh_event_name(instances_root));
                    }
                    set_toast(hud.audio_muted ? "Audio muted" : "Audio unmuted", 2.0);
                    break;
                }
                case qiv::shell::HudUiActionKind::RefreshCameras: {
                    populate_hud_webcams(hud);
                    populate_hud_audio_endpoints(hud);
                    set_toast(
                        hud.host_webcams.empty()
                            ? "No host webcams detected (AOSP Virtual Scene ready)"
                            : ("Detected " + std::to_string(hud.host_webcams.size()) + " host webcam(s)"),
                        2.5);
                    break;
                }
                case qiv::shell::HudUiActionKind::RefreshAudioDevices: {
                    populate_hud_audio_endpoints(hud);
                    set_toast(
                        "Detected " + std::to_string(hud.host_audio_outputs.size()) + " speaker(s), " +
                            std::to_string(hud.host_audio_inputs.size()) + " microphone(s)",
                        2.5);
                    break;
                }
                case qiv::shell::HudUiActionKind::SetCameraSource: {
                    const std::string clean_cam =
                        qiv::app::sanitize_camera_source(act.target_camera_source);
                    const std::string media_path =
                        active_instance.has_value()
                            ? qiv::app::sanitize_camera_media_path(active_instance->camera_media_path)
                            : std::string{};
                    hud.active_camera_source = clean_cam;
                    hud.active_camera_media_path = media_path;
                    if (devices && devices->camera_device() != nullptr) {
                        devices->camera_device()->set_source(clean_cam, media_path);
                    }
                    if (active_instance.has_value()) {
                        active_instance->camera_source = clean_cam;
                        if (const auto sv = instance_mgr.save_instance(*active_instance); !sv.has_value()) {
                            std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
                        }
                        if (hud.settings_draft.instance_id == active_instance->id) {
                            hud.settings_draft.camera_source = clean_cam;
                            hud.settings_draft.camera_media_path = media_path;
                        }
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_settings_reload_event_name(instances_root, active_instance->id));
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_manager_refresh_event_name(instances_root));
                    }
                    std::string toast_lbl = "Camera: Auto Webcam";
                    if (clean_cam == "virtual") {
                        toast_lbl = "Camera: AOSP Virtual Scene";
                    } else if (clean_cam == "screen_region") {
                        toast_lbl = "Camera: Screen Region (opens when guest uses camera)";
                    } else if (clean_cam == "image_file") {
                        toast_lbl = "Camera: Image / QR Code File";
                    } else if (clean_cam == "video_file") {
                        toast_lbl = "Camera: Video File (MP4)";
                    } else if (clean_cam.starts_with("webcam:")) {
                        toast_lbl = "Camera: Host Webcam selected";
                    }
                    set_toast(std::move(toast_lbl), 3.0);
                    break;
                }
                case qiv::shell::HudUiActionKind::BrowseCameraImageFile:
                case qiv::shell::HudUiActionKind::BrowseCameraVideoFile: {
                    const bool is_img =
                        (act.kind == qiv::shell::HudUiActionKind::BrowseCameraImageFile);
                    const std::string src_tok = is_img ? "image_file" : "video_file";
                    const auto picked = is_img
                                            ? qiv::shell::pick_camera_image_file_dialog(window.hwnd())
                                            : qiv::shell::pick_camera_video_file_dialog(window.hwnd());
                    if (!picked.has_value()) {
                        break;
                    }
                    const auto u8 = picked->u8string();
                    const std::string path_utf8(
                        reinterpret_cast<const char*>(u8.data()), u8.size());
                    if (const auto chk = qiv::app::validate_camera_media_file(src_tok, path_utf8);
                        !chk.has_value()) {
                        set_toast("Invalid camera media file: " + chk.error(), 4.5);
                        break;
                    }
                    if (opts.settings_mode) {
                        hud.settings_draft.camera_source = src_tok;
                        hud.settings_draft.camera_media_path = path_utf8;
                        hud.settings_draft.dirty = true;
                    } else {
                        hud.active_camera_source = src_tok;
                        hud.active_camera_media_path = path_utf8;
                        if (devices && devices->camera_device() != nullptr) {
                            devices->camera_device()->set_source(src_tok, path_utf8);
                        }
                        if (active_instance.has_value()) {
                            active_instance->camera_source = src_tok;
                            active_instance->camera_media_path = path_utf8;
                            if (const auto sv = instance_mgr.save_instance(*active_instance); !sv.has_value()) {
                                std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
                            }
                            hud.instances = build_instance_cards(instance_mgr, active_id);
                            (void)qiv::app::pulse_ipc_event(
                                qiv::app::ipc_settings_reload_event_name(instances_root, active_instance->id));
                            (void)qiv::app::pulse_ipc_event(
                                qiv::app::ipc_manager_refresh_event_name(instances_root));
                        }
                        set_toast(
                            is_img ? "Camera: Image / QR Code applied live."
                                   : "Camera: Looping Video File applied live.",
                            3.0);
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::BrowseGpxFile: {
                    if (auto gpx = qiv::shell::pick_gpx_file_dialog(window.hwnd()); gpx.has_value()) {
                        const auto u8 = gpx->u8string();
                        hud.settings_draft.gnss_gpx_path.assign(
                            reinterpret_cast<const char*>(u8.data()), u8.size());
                        hud.settings_draft.gnss_mode = "gpx";
                        hud.settings_draft.dirty = true;
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::SetGnssLocation: {
                    const std::string target_id = act.target_instance_id.empty()
                                                      ? (!active_id.empty() ? active_id : settings_target_id)
                                                      : act.target_instance_id;
                    if (act.settings.gnss_mode == "gpx") {
                        if (const auto gpx_chk = qiv::app::validate_gnss_gpx_file(act.settings.gnss_gpx_path);
                            !gpx_chk.has_value()) {
                            set_toast("Invalid GPX route: " + gpx_chk.error(), 4.0);
                            break;
                        }
                    }
                    auto loaded = instance_mgr.load_instance(target_id);
                    if (!loaded.has_value()) {
                        set_toast("Failed applying virtual location: " + loaded.error());
                        break;
                    }
                    loaded->gnss_mode = act.settings.gnss_mode;
                    loaded->gnss_preset_id = act.settings.gnss_preset_id;
                    loaded->gnss_latitude = act.settings.gnss_latitude;
                    loaded->gnss_longitude = act.settings.gnss_longitude;
                    loaded->gnss_altitude_m = act.settings.gnss_altitude_m;
                    loaded->gnss_gpx_path = act.settings.gnss_gpx_path;
                    loaded->gnss_gpx_speed_mps = act.settings.gnss_gpx_speed_mps;
                    loaded->gnss_gpx_loop = act.settings.gnss_gpx_loop;
                    loaded->gnss_use_ip_center = act.settings.gnss_use_ip_center;
                    qiv::app::sanitize_gnss_config(*loaded);
                    if (auto sv = instance_mgr.save_instance(*loaded); !sv.has_value()) {
                        set_toast("Failed saving virtual location: " + sv.error());
                        break;
                    }
                    if (active_instance && active_instance->id == loaded->id) {
                        active_instance = *loaded;
                        if (devices && devices->gnss_device() != nullptr) {
                            devices->gnss_device()->apply_config(build_gnss_device_config(*loaded));
                        }
                    }
                    if (hud.settings_draft.instance_id == loaded->id) {
                        qiv::app::InstanceConfig draft_projected = *loaded;
                        draft_projected.name = act.settings.display_name.empty()
                                                   ? loaded->name
                                                   : act.settings.display_name;
                        if (auto parsed_prof = qiv::app::parse_android_profile(act.settings.profile_name);
                            parsed_prof.has_value()) {
                            draft_projected.profile = *parsed_prof;
                        }
                        draft_projected.vcpu_count = act.settings.vcpus;
                        draft_projected.ram_mb = act.settings.ram_mb;
                        draft_projected.storage_gb = act.settings.storage_gb;
                        draft_projected.shader_cache_max_mb = act.settings.shader_cache_max_mb;
                        draft_projected.prefer_discrete_gpu = act.settings.prefer_discrete_gpu;
                        draft_projected.smart_memory_reclaim = act.settings.smart_memory_opt;
                        draft_projected.width = act.settings.width;
                        draft_projected.height = act.settings.height;
                        draft_projected.dpi = act.settings.dpi;
                        draft_projected.auto_dpi = act.settings.auto_dpi;
                        draft_projected.refresh_hz = act.settings.refresh_hz;
                        draft_projected.gfx_backend = act.settings.gfx_backend;
                        draft_projected.audio_muted = !act.settings.audio_enabled;
                        draft_projected.audio_auto_mute_minimized = act.settings.audio_auto_mute_minimized;
                        draft_projected.audio_disabled = act.settings.audio_disabled;
                        draft_projected.audio_output_device_id =
                            qiv::app::sanitize_audio_endpoint_id(act.settings.audio_output_device_id);
                        draft_projected.audio_input_device_id =
                            qiv::app::sanitize_audio_endpoint_id(act.settings.audio_input_device_id);
                        draft_projected.camera_source =
                            qiv::app::sanitize_camera_source(act.settings.camera_source);
                        draft_projected.camera_media_path =
                            qiv::app::sanitize_camera_media_path(act.settings.camera_media_path);
                        draft_projected.vsync = act.settings.vsync;
                        draft_projected.show_right_dock = act.settings.show_right_dock;
                        draft_projected.always_on_top = act.settings.always_on_top;
                        draft_projected.net_mode = (act.settings.net_mode == "ethernet")
                                                       ? qiv::app::NetMode::Ethernet
                                                       : qiv::app::NetMode::Wifi;
                        draft_projected.wifi_ssid = act.settings.wifi_ssid;
                        draft_projected.carrier_name = act.settings.carrier_name;
                        draft_projected.mcc_mnc = act.settings.carrier_mcc_mnc;
                        draft_projected.imei = act.settings.imei;
                        draft_projected.phone_number = act.settings.phone_number;
                        draft_projected.model_preset_id = act.settings.model_preset_id;
                        draft_projected.device_brand = act.settings.device_brand;
                        draft_projected.device_manufacturer = act.settings.device_manufacturer;
                        draft_projected.device_model = act.settings.device_model;
                        draft_projected.device_code = act.settings.device_code;
                        draft_projected.gpu_preset_id = act.settings.gpu_preset_id;
                        draft_projected.gpu_vendor = act.settings.gpu_vendor;
                        draft_projected.gpu_renderer = act.settings.gpu_renderer;
                        draft_projected.identity_overrides_enabled = act.settings.identity_overrides_enabled;
                        draft_projected.adb_enabled = act.settings.adb_enabled;
                        draft_projected.gms_enabled = act.settings.gms_enabled;

                        hud.settings_draft.gnss_mode = loaded->gnss_mode;
                        hud.settings_draft.gnss_preset_id = loaded->gnss_preset_id;
                        hud.settings_draft.gnss_latitude = loaded->gnss_latitude;
                        hud.settings_draft.gnss_longitude = loaded->gnss_longitude;
                        hud.settings_draft.gnss_altitude_m = loaded->gnss_altitude_m;
                        hud.settings_draft.gnss_gpx_path = loaded->gnss_gpx_path;
                        hud.settings_draft.gnss_gpx_speed_mps = loaded->gnss_gpx_speed_mps;
                        hud.settings_draft.gnss_gpx_loop = loaded->gnss_gpx_loop;
                        hud.settings_draft.gnss_use_ip_center = loaded->gnss_use_ip_center;
                        if (!qiv::app::has_non_gnss_settings_diff(*loaded, draft_projected)) {
                            hud.settings_draft.dirty = false;
                        }
                    }
                    hud.instances = build_instance_cards(instance_mgr, active_id);
                    (void)qiv::app::pulse_ipc_event(
                        qiv::app::ipc_reload_event_name(instances_root, loaded->id));
                    (void)qiv::app::pulse_ipc_event(
                        qiv::app::ipc_settings_reload_event_name(instances_root, loaded->id));
                    (void)qiv::app::pulse_ipc_event(
                        qiv::app::ipc_manager_refresh_event_name(instances_root));
                    set_toast("Virtual location applied live.", 3.0);
                    break;
                }
                case qiv::shell::HudUiActionKind::SaveSettings:
                case qiv::shell::HudUiActionKind::SaveSettingsAndRestart:
                case qiv::shell::HudUiActionKind::SaveSettingsAndStart: {
                    const bool want_restart =
                        (act.kind == qiv::shell::HudUiActionKind::SaveSettingsAndRestart);
                    const bool want_start =
                        (act.kind == qiv::shell::HudUiActionKind::SaveSettingsAndStart);
                    const std::string target_id = act.target_instance_id.empty()
                                                      ? (!active_id.empty() ? active_id : settings_target_id)
                                                      : act.target_instance_id;
                    auto loaded = instance_mgr.load_instance(target_id);
                    if (!loaded.has_value()) {
                        set_toast("Failed saving settings: " + loaded.error());
                    } else {
                        const qiv::app::InstanceConfig before_cfg = *loaded;
                        const auto clean_ssid = qiv::app::sanitize_cmdline_token(act.settings.wifi_ssid, 32u);
                        if (!clean_ssid.has_value()) {
                            set_toast("Invalid Wi-Fi SSID (use 1-32 chars [A-Za-z0-9._-]).");
                            break;
                        }
                        const auto clean_car = qiv::app::sanitize_cmdline_token(act.settings.carrier_name, 32u);
                        if (!clean_car.has_value()) {
                            set_toast("Invalid carrier name (use 1-32 chars [A-Za-z0-9._-]).");
                            break;
                        }
                        if (!qiv::app::is_valid_mcc_mnc(act.settings.carrier_mcc_mnc)) {
                            set_toast("Invalid MCC/MNC (expected 5-6 digits).");
                            break;
                        }
                        if (!act.settings.imei.empty() && !qiv::app::is_valid_luhn_imei(act.settings.imei)) {
                            set_toast("Invalid IMEI (expected 15-digit Luhn-valid number).");
                            break;
                        }
                        if (!act.settings.phone_number.empty() && !qiv::app::is_valid_msisdn(act.settings.phone_number)) {
                            set_toast("Invalid phone number (expected optional '+' and 4-17 digits).");
                            break;
                        }
                        if (!qiv::app::encode_boot_prop_value(act.settings.device_brand, qiv::app::kMaxBootIdentityShortLen).has_value() ||
                            !qiv::app::encode_boot_prop_value(act.settings.device_manufacturer, qiv::app::kMaxBootIdentityShortLen).has_value() ||
                            !qiv::app::encode_boot_prop_value(act.settings.device_model, qiv::app::kMaxBootIdentityLongLen).has_value() ||
                            !qiv::app::encode_boot_prop_value(act.settings.device_code, qiv::app::kMaxBootIdentityShortLen).has_value()) {
                            set_toast("Invalid device identity fields (ASCII [A-Za-z0-9._()+- ], <=32 chars; model <=48).");
                            break;
                        }
                        if (act.settings.gpu_preset_id == qiv::app::kCustomPresetId &&
                            !qiv::app::is_valid_custom_gpu_identity(act.settings.gpu_vendor, act.settings.gpu_renderer)) {
                            set_toast("Invalid GPU vendor/renderer string (vendor <=32 chars, renderer <=48).");
                            break;
                        }
                        if ((!act.settings.gpu_vendor.empty() &&
                             !qiv::app::encode_boot_prop_value(act.settings.gpu_vendor, qiv::app::kMaxBootIdentityShortLen).has_value()) ||
                            (!act.settings.gpu_renderer.empty() &&
                             !qiv::app::encode_boot_prop_value(act.settings.gpu_renderer, qiv::app::kMaxBootIdentityLongLen).has_value())) {
                            set_toast("Invalid GPU vendor/renderer string (vendor <=32 chars, renderer <=48).");
                            break;
                        }
                        if (act.settings.gnss_mode == "gpx") {
                            if (const auto gpx_chk = qiv::app::validate_gnss_gpx_file(act.settings.gnss_gpx_path);
                                !gpx_chk.has_value()) {
                                set_toast("Invalid GPX route: " + gpx_chk.error(), 4.0);
                                break;
                            }
                        }
                        if ((act.settings.camera_source == "image_file" ||
                             act.settings.camera_source == "video_file") &&
                            !act.settings.camera_media_path.empty()) {
                            if (const auto mchk = qiv::app::validate_camera_media_file(
                                    act.settings.camera_source, act.settings.camera_media_path);
                                !mchk.has_value()) {
                                set_toast("Invalid camera media file: " + mchk.error(), 4.5);
                                break;
                            }
                        }
                        const auto ud_stats = qiv::app::query_userdata_storage_stats(
                            instance_mgr.userdata_path(loaded->id));
                        const uint32_t existing_gb = (ud_stats.has_value() && ud_stats->logical_bytes > 0ULL)
                            ? qiv::app::min_storage_tier_gb_for_logical_bytes(ud_stats->logical_bytes)
                            : 4u;
                        const auto host_lim = qiv::shell::compute_host_resource_limits(
                            hardware.host_ram_bytes, hardware.logical_cpus);
                        loaded->name = act.settings.display_name.empty()
                                           ? loaded->name
                                           : act.settings.display_name;
                        loaded->device_name = qiv::app::resolve_device_name_from_display(loaded->name);
                        loaded->vcpu_count = std::clamp(act.settings.vcpus, 1u, host_lim.max_vcpus);
                        loaded->ram_mb = std::clamp(act.settings.ram_mb, 1024u, host_lim.max_ram_mb);
                        loaded->storage_gb = std::max(existing_gb, std::clamp(act.settings.storage_gb, 4u, 256u));
                        loaded->shader_cache_max_mb = std::clamp(act.settings.shader_cache_max_mb, 64u, 2048u);
                        loaded->prefer_discrete_gpu = act.settings.prefer_discrete_gpu;
                        loaded->smart_memory_reclaim = act.settings.smart_memory_opt;
                        loaded->width = std::clamp(act.settings.width, 540u, 3840u);
                        loaded->height = std::clamp(act.settings.height, 540u, 3840u);
                        loaded->auto_dpi = act.settings.auto_dpi;
                        loaded->dpi = loaded->auto_dpi
                                          ? qiv::app::compute_recommended_dpi(loaded->width, loaded->height)
                                          : std::clamp(act.settings.dpi, 120u, 640u);
                        if (act.settings.refresh_hz == 90u || act.settings.refresh_hz == 120u ||
                            act.settings.refresh_hz == 144u || act.settings.refresh_hz == 165u ||
                            act.settings.refresh_hz == 240u) {
                            loaded->refresh_hz = act.settings.refresh_hz;
                        } else {
                            loaded->refresh_hz = 60u;
                        }
                        if (auto parsed_prof = qiv::app::parse_android_profile(act.settings.profile_name);
                            parsed_prof.has_value()) {
                            loaded->profile = *parsed_prof;
                        }
                        if (act.settings.gfx_backend == "vulkan" ||
                            act.settings.gfx_backend == "angle" ||
                            act.settings.gfx_backend == "software") {
                            loaded->gfx_backend = act.settings.gfx_backend;
                        } else {
                            loaded->gfx_backend = "auto";
                        }
                        loaded->audio_muted = !act.settings.audio_enabled;
                        loaded->audio_auto_mute_minimized = act.settings.audio_auto_mute_minimized;
                        loaded->audio_disabled = act.settings.audio_disabled;
                        loaded->audio_output_device_id =
                            qiv::app::sanitize_audio_endpoint_id(act.settings.audio_output_device_id);
                        loaded->audio_input_device_id =
                            qiv::app::sanitize_audio_endpoint_id(act.settings.audio_input_device_id);
                        loaded->camera_source = qiv::app::sanitize_camera_source(act.settings.camera_source);
                        loaded->camera_media_path =
                            qiv::app::sanitize_camera_media_path(act.settings.camera_media_path);
                        loaded->gnss_mode = act.settings.gnss_mode;
                        loaded->gnss_preset_id = act.settings.gnss_preset_id;
                        loaded->gnss_latitude = act.settings.gnss_latitude;
                        loaded->gnss_longitude = act.settings.gnss_longitude;
                        loaded->gnss_altitude_m = act.settings.gnss_altitude_m;
                        loaded->gnss_gpx_path = act.settings.gnss_gpx_path;
                        loaded->gnss_gpx_speed_mps = act.settings.gnss_gpx_speed_mps;
                        loaded->gnss_gpx_loop = act.settings.gnss_gpx_loop;
                        loaded->gnss_use_ip_center = act.settings.gnss_use_ip_center;
                        qiv::app::sanitize_gnss_config(*loaded);
                        loaded->vsync = act.settings.vsync;
                        loaded->max_fps = act.settings.max_fps;
                        loaded->show_fps_overlay = act.settings.show_fps_overlay;
                        loaded->idle_fps_reduction_enabled = act.settings.idle_fps_reduction_enabled;
                        loaded->idle_fps_limit = act.settings.idle_fps_limit;
                        loaded->remember_window_geometry = act.settings.remember_window_geometry;
                        loaded->custom_cursor = act.settings.custom_cursor;
                        qiv::app::sanitize_display_config(*loaded);
                        loaded->show_right_dock = act.settings.show_right_dock;
                        loaded->always_on_top = act.settings.always_on_top;
                        loaded->net_mode = (act.settings.net_mode == "ethernet")
                                               ? qiv::app::NetMode::Ethernet
                                               : qiv::app::NetMode::Wifi;
                        loaded->wifi_ssid = *clean_ssid;
                        loaded->carrier_name = *clean_car;
                        loaded->mcc_mnc = act.settings.carrier_mcc_mnc;
                        if (!act.settings.imei.empty()) {
                            loaded->imei = act.settings.imei;
                        }
                        if (!act.settings.phone_number.empty()) {
                            loaded->phone_number = act.settings.phone_number;
                        }
                        loaded->model_preset_id = act.settings.model_preset_id.empty()
                                                      ? std::string(qiv::app::kCustomPresetId)
                                                      : act.settings.model_preset_id;
                        loaded->device_brand = act.settings.device_brand;
                        loaded->device_manufacturer = act.settings.device_manufacturer;
                        loaded->device_model = act.settings.device_model;
                        loaded->device_code = act.settings.device_code;
                        loaded->gpu_preset_id = act.settings.gpu_preset_id;
                        loaded->gpu_vendor = act.settings.gpu_vendor;
                        loaded->gpu_renderer = act.settings.gpu_renderer;
                        loaded->identity_overrides_enabled =
                            act.settings.identity_overrides_enabled &&
                            qiv::app::presets_allowed_under_policy(qiv::app::kIdentityPolicy);
                        loaded->adb_enabled = act.settings.adb_enabled;
                        // The UI can never store a neutral or broken identity (Phase 6I, D21).
                        qiv::app::normalize_instance_identity(*loaded);
                        if (auto sv = instance_mgr.save_instance(*loaded); sv.has_value()) {
                            const auto diff = qiv::app::classify_settings_diff(before_cfg, *loaded);
                            qiv::app::UiPreferences prefs{};
                            prefs.dark_theme = hud.dark_theme;
                            (void)qiv::app::save_ui_preferences(instances_root, prefs);
                            (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));

                            const bool target_running = is_instance_running_or_restarting(loaded->id);
                            hud.target_instance_running = target_running;
                            hud.settings_draft.dirty = false;
                            if (opts.settings_mode) {
                                const std::wstring wtitle =
                                    L"QivPlayer — Settings (" + utf8_to_wide(loaded->name) + L")";
                                SetWindowTextW(window.hwnd(), wtitle.c_str());
                            }

                            if (want_restart) {
                                if (target_running) {
                                    (void)qiv::app::pulse_ipc_event(
                                        qiv::app::ipc_restart_event_name(instances_root, loaded->id));
                                } else {
                                    // Review Focus #5: Instance stopped before Save & Restart clicked -> start cleanly.
                                    (void)spawn_qivplayer_instance_process(
                                        effective_android_dir, instances_root, effective_kernel_path,
                                        loaded->id, opts.gms_overlay_path, 0u, opts.uncapped, opts.keymap_path);
                                }
                                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                                break;
                            }
                            if (want_start) {
                                if (target_running) {
                                    (void)qiv::app::pulse_ipc_event(
                                        qiv::app::ipc_reload_event_name(instances_root, loaded->id));
                                } else {
                                    (void)spawn_qivplayer_instance_process(
                                        effective_android_dir, instances_root, effective_kernel_path,
                                        loaded->id, opts.gms_overlay_path, 0u, opts.uncapped, opts.keymap_path);
                                }
                                PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                                break;
                            }

                            if (target_running) {
                                (void)qiv::app::pulse_ipc_event(
                                    qiv::app::ipc_reload_event_name(instances_root, loaded->id));
                                set_toast(
                                    diff.boot_only_changed
                                        ? "Settings saved — live changes applied; restart to apply hardware changes."
                                        : "Settings saved and applied live.");
                            } else {
                                set_toast("Settings saved.");
                            }
                            hud.instances = build_instance_cards(instance_mgr, active_id);
                        } else {
                            set_toast("Failed saving settings: " + sv.error());
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::CreateInstance: {
                    const qiv::shell::HardwareProfile* hw_defaults =
                        opts.android_profile_explicit ? nullptr : &hardware;
                    const auto res = instance_mgr.create_instance(
                        act.new_name.empty() ? "QivPlayer" : act.new_name,
                        effective_android_dir / "userdata.ext4.img",
                        opts.android_profile,
                        hw_defaults);
                    if (res.has_value()) {
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        set_toast("Created instance: " + res->name);
                    } else {
                        set_toast("Create failed: " + res.error());
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::CloneInstance: {
                    const auto res = instance_mgr.clone_instance(act.target_instance_id, act.new_name);
                    if (res.has_value()) {
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        set_toast("Cloned instance: " + res->name);
                    } else {
                        set_toast("Clone failed: " + res.error());
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::RenameInstance: {
                    const auto res = instance_mgr.rename_instance(act.target_instance_id, act.new_name);
                    if (res.has_value()) {
                        if (active_instance && active_instance->id == res->id) {
                            active_instance->name = res->name;
                            hud.active_instance_name = res->name;
                        }
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        set_toast("Renamed instance to: " + res->name);
                    } else {
                        set_toast("Rename failed: " + res.error());
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::DeleteInstance: {
                    const auto res = instance_mgr.delete_instance(act.target_instance_id);
                    if (res.has_value()) {
                        overlay.invalidate_thumbnail(act.target_instance_id);
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_manager_refresh_event_name(instances_root));
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_settings_reload_event_name(
                                instances_root, act.target_instance_id));
                        set_toast("Deleted instance.");
                    } else {
                        set_toast("Delete failed: " + res.error());
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::LaunchInstance: {
                    if (!act.batch_instance_ids.empty()) {
                        size_t launched = 0u;
                        for (const auto& id : act.batch_instance_ids) {
                            if (spawn_qivplayer_instance_process(
                                    effective_android_dir,
                                    instances_root,
                                    effective_kernel_path,
                                    id,
                                    opts.gms_overlay_path)) {
                                ++launched;
                            }
                        }
                        if (launched > 0u) {
                            set_toast("Launched " + std::to_string(launched) + " instance(s).");
                            pending_instances_refresh_at = now + std::chrono::milliseconds(500);
                        } else {
                            set_toast("Failed launching selected instances.");
                        }
                    } else if (spawn_qivplayer_instance_process(
                                   effective_android_dir,
                                   instances_root,
                                   effective_kernel_path,
                                   act.target_instance_id,
                                   opts.gms_overlay_path)) {
                        set_toast("Launched instance: " + act.target_instance_id);
                        pending_instances_refresh_at = now + std::chrono::milliseconds(500);
                    } else {
                        set_toast("Failed launching instance process.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::RestartDevice: {
                    if (active_instance.has_value()) {
                        restart_on_exit = true;
                        PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                    } else {
                        set_toast("Restart is available for managed Android instances.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::RotateDevice: {
                    if (!active_instance.has_value()) {
                        set_toast("Rotate is available for managed Android instances.");
                    } else if (auto rot = instance_mgr.rotate_instance_display(active_instance->id);
                               rot.has_value()) {
                        active_instance = *rot;
                        hud.gfx.configured_width = rot->width;
                        hud.gfx.configured_height = rot->height;
                        (void)qiv::app::pulse_ipc_event(
                            qiv::app::ipc_settings_reload_event_name(instances_root, rot->id));
                        const uint16_t adb_port =
                            (devices && devices->adb_bound_port() != 0u) ? devices->adb_bound_port() : 0u;
                        if (adb_port == 0u || hud.boot.active) {
                            set_toast("Saved rotation — applies on next restart.");
                        } else {
                            const auto cmds = qiv::app::build_live_rotate_adb_commands(
                                rot->width, rot->height, rot->refresh_hz, rot->dpi);
                            const uint32_t new_w = rot->width;
                            const uint32_t new_h = rot->height;
                            const qiv::app::PrivateAdbSupervisor* adb_sup = adb_supervisor.get();
                            if (!tool_runner.start_task(
                                    "Rotating display...",
                                    [adb_sup, adb_port, cmds, new_w, new_h](const std::atomic<bool>& cancel) -> std::string {
                                        const std::wstring serial = L"127.0.0.1:" + std::to_wstring(adb_port);
                                        if (const auto conn = run_adb_command_sync(adb_sup, 0u, {L"connect", serial}, &cancel);
                                            !conn.has_value()) {
                                            return "Saved rotation — ADB busy; applies after boot (" + conn.error() + ")";
                                        }
                                        for (const auto& sub_args : cmds) {
                                            if (const auto res = run_adb_command_sync(adb_sup, adb_port, sub_args, &cancel);
                                                !res.has_value()) {
                                                return "Saved rotation — live switch pending (" + res.error() + ")";
                                            }
                                        }
                                        return "Rotated live to " + std::to_string(new_w) + "x" +
                                               std::to_string(new_h) + ".";
                                    })) {
                                set_toast("Saved rotation — another ADB task is busy.");
                            }
                        }
                    } else {
                        set_toast("Rotate failed: " + rot.error());
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::StopInstance: {
                    std::vector<std::string> targets = act.batch_instance_ids;
                    if (targets.empty() && !act.target_instance_id.empty()) {
                        targets.push_back(act.target_instance_id);
                    }
                    size_t stopped = 0u;
                    bool stop_self = false;
                    for (const auto& id : targets) {
                        if (!active_id.empty() && id == active_id) {
                            stop_self = true;
                            ++stopped;
                        } else if (instance_mgr.signal_instance_stop(id)) {
                            ++stopped;
                        }
                    }
                    if (stop_self) {
                        PostMessageW(window.hwnd(), WM_CLOSE, 0, 0);
                    } else if (stopped > 0u) {
                        set_toast("Sent graceful shutdown to " + std::to_string(stopped) + " instance(s).");
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        pending_instances_refresh_at = now + std::chrono::milliseconds(400);
                    } else {
                        set_toast("Target instance is not running or cannot be signaled.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::ApplyKeymapLive: {
                    keymap = act.keymap_profile;
                    hud.active_keymap = keymap;
                    if (input_bridge) {
                        input_bridge->set_profile(keymap);
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::SaveKeymapProfile: {
                    const auto clean = qiv::input::sanitize_keymap_profile_name(act.keymap_profile_name);
                    if (!clean.has_value()) {
                        set_toast("Invalid keymap name (use 1-40 chars [A-Za-z0-9 _-]).");
                    } else if (qiv::input::is_reserved_keymap_profile_name(*clean)) {
                        set_toast("'Default FPS' is reserved; choose a custom profile name.");
                    } else {
                        const auto dir = qiv::input::default_keymaps_dir();
                        const auto out_file = dir / (*clean + ".json");
                        if (auto sv = qiv::input::save_keymap_file(out_file, act.keymap_profile);
                            sv.has_value()) {
                            keymap = act.keymap_profile;
                            hud.active_keymap = keymap;
                            hud.active_keymap_name = *clean;
                            if (input_bridge) {
                                input_bridge->set_profile(keymap);
                            }
                            hud.keymap_profiles = qiv::input::list_keymap_profiles(dir);
                            overlay.set_keymap_available_profiles(hud.keymap_profiles);
                            overlay.set_keymap_editor_profile(keymap, *clean);
                            set_toast("Saved & applied keymap profile: " + *clean);
                        } else {
                            set_toast("Save keymap failed: " + sv.error());
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::LoadKeymapProfile: {
                    if (act.keymap_profile_name == "Default FPS") {
                        keymap = qiv::input::default_fps_profile();
                        hud.active_keymap = keymap;
                        hud.active_keymap_name = "Default FPS";
                        if (input_bridge) {
                            input_bridge->set_profile(keymap);
                        }
                        overlay.set_keymap_editor_profile(keymap, "Default FPS");
                        set_toast("Loaded Default FPS keymap profile.");
                    } else {
                        const auto clean = qiv::input::sanitize_keymap_profile_name(act.keymap_profile_name);
                        if (!clean.has_value()) {
                            set_toast("Invalid keymap profile name.");
                        } else {
                            const auto path = qiv::input::default_keymaps_dir() / (*clean + ".json");
                            if (auto ld = qiv::input::load_keymap_file(path); ld.has_value()) {
                                keymap = *ld;
                                hud.active_keymap = keymap;
                                hud.active_keymap_name = *clean;
                                if (input_bridge) {
                                    input_bridge->set_profile(keymap);
                                }
                                overlay.set_keymap_editor_profile(keymap, *clean);
                                set_toast("Loaded keymap profile: " + *clean);
                            } else {
                                set_toast("Load keymap failed: " + ld.error());
                            }
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::BrowseLocalGmsZip: {
                    if (auto zip = qiv::shell::pick_gms_archive_dialog(window.hwnd()); zip.has_value()) {
                        hud.gms.local_zip_path = zip->string();
                        hud.gms.use_local_zip = true;
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::StartGmsInstall: {
                    if (const auto policy_check = qiv::app::validate_play_flow_policy(
                            qiv::app::kPlayFlowPolicy, hud.gms.disclaimer_accepted);
                        !policy_check.has_value()) {
                        hud.gms.error_text = policy_check.error();
                        set_toast(hud.gms.error_text);
                        break;
                    }
                    const std::string target_id =
                        !act.target_instance_id.empty()
                            ? act.target_instance_id
                            : (!active_id.empty() ? active_id
                                                  : instance_mgr.resolve_preferred_instance_id());
                    std::error_code ec;
                    // If overlay already exists and user isn't importing a custom local ZIP, enable directly!
                    if (std::filesystem::is_regular_file(gms_overlay_path, ec) && !act.use_local_gms_zip) {
                        hud.gms.overlay_present = true;
                        hud.gms.enabled_for_instance = true;
                        hud.gms.restart_recommended = true;
                        if (auto loaded = instance_mgr.load_instance(target_id); loaded.has_value()) {
                            loaded->gms_enabled = true;
                            if (const auto sv = instance_mgr.save_instance(*loaded); !sv.has_value()) {
                                std::fprintf(stderr, "[QivInstances] Warning: %s\n", sv.error().c_str());
                            }
                            if (active_instance && active_instance->id == loaded->id) {
                                active_instance = *loaded;
                            }
                            if (hud.settings_draft.instance_id == loaded->id) {
                                hud.settings_draft.gms_enabled = true;
                            }
                        }
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_reload_event_name(instances_root, target_id));
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_settings_reload_event_name(instances_root, target_id));
                        set_toast("Google Play Store enabled — restart device to activate.");
                    } else {
                        gms_completion_handled = false;
                        gms_install_target_id = target_id;
                        hud.gms.error_text.clear();
                        hud.gms.restart_recommended = false;
                        qiv::app::GmsInstallRequest req{};
                        req.disclaimer_accepted = hud.gms.disclaimer_accepted;
                        req.kernel_path = effective_kernel_path;
                        req.packer_initramfs_path = resolve_gms_packer_initramfs_path(effective_kernel_path);
                        req.output_overlay_path = gms_overlay_path;
                        req.local_source_path = act.use_local_gms_zip
                                                    ? std::filesystem::path(act.local_gms_zip_path)
                                                    : std::filesystem::path{};
                        auto sres = act.use_local_gms_zip
                                        ? gms_installer.start_local_source_install(req)
                                        : gms_installer.start_sdk_install(req);
                        if (!sres.has_value()) {
                            hud.gms.error_text = sres.error();
                        }
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::CancelGmsInstall: {
                    gms_installer.cancel();
                    set_toast("Cancelled Play Store download.");
                    break;
                }
                case qiv::shell::HudUiActionKind::DisableGms: {
                    const std::string target_id = act.target_instance_id.empty()
                                                      ? active_id
                                                      : act.target_instance_id;
                    auto dres = instance_mgr.disable_gms_safe(
                        target_id, act.wipe_userdata, effective_android_dir / "userdata.ext4.img");
                    if (dres.has_value()) {
                        if (active_instance && active_instance->id == dres->id) {
                            active_instance = *dres;
                            hud.gms.enabled_for_instance = false;
                            hud.gms.instance_gms_ever_booted = dres->gms_ever_booted;
                        }
                        if (hud.settings_draft.instance_id == dres->id) {
                            hud.settings_draft.gms_enabled = false;
                            hud.settings_draft.gms_ever_booted = dres->gms_ever_booted;
                        }
                        hud.instances = build_instance_cards(instance_mgr, active_id);
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_reload_event_name(instances_root, target_id));
                        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_settings_reload_event_name(instances_root, target_id));
                        set_toast("Google Play Store disabled — restart device to apply.");
                    } else {
                        set_toast("Cannot disable Play Store: " + dres.error());
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::ActivateAppTab: {
                    app_tab_bridge.request_activate_tab(act.target_task_id, act.target_package_name);
                    break;
                }
                case qiv::shell::HudUiActionKind::CloseAppTab: {
                    app_tab_bridge.request_close_tab(act.target_task_id, act.target_package_name);
                    break;
                }
                case qiv::shell::HudUiActionKind::RequestEnableRoot: {
                    const std::string target_id =
                        act.target_instance_id.empty() ? resolve_root_target_id() : act.target_instance_id;
                    const auto disk_snap = root_ui_worker.snapshot();
                    if (!hud.root_ui.supported_launch || !hud.root_ui.tuple_supported || target_id.empty()) {
                        set_toast("Developer root activation is unavailable for this launch or image set.");
                        break;
                    }
                    const auto* tuple = qiv::app::find_approved_root_tuple_by_id(disk_snap.tuple_id);
                    if (tuple == nullptr) {
                        set_toast("No approved developer root tuple matched.");
                        break;
                    }
                    if (root_controller.status().in_progress) {
                        set_toast("Another root operation is already running.");
                        break;
                    }
                    const auto target_cfg = instance_mgr.load_instance(target_id);
                    if (!target_cfg.has_value()) {
                        set_toast("Target instance could not be loaded.");
                        break;
                    }
                    if (!qiv::app::is_adb_ready_for_root_activation(
                            target_cfg->adb_enabled, target_cfg->adb_port)) {
                        set_toast(std::string(qiv::app::kEnableLocalAdbForRootGuidance), 5.0);
                        break;
                    }
                    const std::string expected_uuid =
                        (disk_snap.instance_id == target_id) ? disk_snap.instance_uuid : std::string{};
                    qiv::app::RootActivationController::EnableRequest req{};
                    req.store = &root_workspace_store;
                    req.mgr = &instance_mgr;
                    req.instance_id = target_id;
                    req.stock_stage_dir = effective_android_dir;
                    req.dev_stage_dir = qiv::app::resolve_developer_stage_dir(effective_android_dir);
                    req.kernel_path = effective_kernel_path;
                    req.cache_dir = root_cache_dir;
                    req.tuple = *tuple;
                    req.stop_timeout_ms = 15000u;
                    req.child_commits_candidate = true;
                    req.stop_session = make_graceful_stop_cb(target_id);
                    req.derive_ramdisk = derive_dev_ramdisk_via_tool_or_staged;
                    req.launch_pending =
                        [&instance_mgr,
                         &root_workspace_store,
                         effective_android_dir,
                         instances_root,
                         effective_kernel_path,
                         gms_override = opts.gms_overlay_path,
                         keymap_override = opts.keymap_path,
                         target_id,
                         expected_uuid](
                            const std::string& boot_id,
                            const qiv::app::RootTupleEntry& t,
                            const std::atomic<bool>& cancel,
                            const std::function<void()>& on_checking_runtime)
                            -> std::expected<qiv::app::RootProbeObservation, std::string> {
                        HANDLE child_proc = nullptr;
                        if (!spawn_qivplayer_instance_process(
                                effective_android_dir,
                                instances_root,
                                effective_kernel_path,
                                target_id,
                                gms_override,
                                0u,
                                false,
                                keymap_override,
                                0u,
                                /*force_stock_offline=*/false,
                                boot_id,
                                &child_proc)) {
                            return std::unexpected("failed spawning managed activation child");
                        }
                        struct ProcGuard {
                            HANDLE h = nullptr;
                            ~ProcGuard() noexcept {
                                if (h != nullptr) {
                                    (void)CloseHandle(h);
                                }
                            }
                        } proc_guard{child_proc};

                        std::string inst_uuid = expected_uuid;
                        if (inst_uuid.empty()) {
                            if (auto cfg = instance_mgr.load_instance(target_id); cfg.has_value()) {
                                inst_uuid = cfg->instance_uuid;
                            }
                        }
                        bool notified_checking = false;
                        const auto deadline =
                            std::chrono::steady_clock::now() + std::chrono::seconds(120);
                        while (std::chrono::steady_clock::now() < deadline) {
                            if (cancel.load(std::memory_order_acquire)) {
                                // Graceful stop only; never TerminateProcess a VM session.
                                (void)instance_mgr.signal_instance_stop(target_id);
                                if (proc_guard.h != nullptr) {
                                    (void)WaitForSingleObject(proc_guard.h, 15000u);
                                }
                                return std::unexpected("cancelled");
                            }
                            if (!inst_uuid.empty()) {
                                if (auto ls = root_workspace_store.read_live_status_snapshot(inst_uuid);
                                    ls.has_value() && ls->has_value()) {
                                    if (!notified_checking &&
                                        (*ls)->snapshot.boot_id == boot_id &&
                                        ((*ls)->snapshot.phase == qiv::app::RootPhase::Verifying ||
                                         (*ls)->snapshot.phase == qiv::app::RootPhase::Active)) {
                                        notified_checking = true;
                                        if (on_checking_runtime) {
                                            on_checking_runtime();
                                        }
                                    }
                                }
                                if (auto insp = root_workspace_store.inspect(inst_uuid);
                                    insp.has_value() && !insp->pending_generation.has_value() &&
                                    insp->selected_mode == qiv::app::RootMode::Developer &&
                                    insp->committed_generation.has_value()) {
                                    qiv::app::RootProbeObservation ok_obs{};
                                    ok_obs.runtime_state = qiv::app::RootRuntimeState::Responding;
                                    ok_obs.manager_state = qiv::app::RootManagerState::Verified;
                                    ok_obs.magisk_version = t.magisk_version;
                                    return ok_obs;
                                }
                            }
                            if (proc_guard.h != nullptr &&
                                WaitForSingleObject(proc_guard.h, 0u) == WAIT_OBJECT_0) {
                                return std::unexpected("activation child exited before committing");
                            }
                            Sleep(200u);
                        }
                        // Graceful stop only on activation timeout; never TerminateProcess a VM session.
                        (void)instance_mgr.signal_instance_stop(target_id);
                        if (proc_guard.h != nullptr) {
                            (void)WaitForSingleObject(proc_guard.h, 15000u);
                        }
                        return std::unexpected("timed out waiting for developer activation");
                    };
                    if (root_controller.start_enable(std::move(req))) {
                        root_ui_cache.active_op_instance_id = target_id;
                        root_ui_cache.last_error_code = qiv::app::RootErrorCode::None;
                        root_ui_cache.last_retryable = false;
                        root_ui_cache.last_status_detail.clear();
                        root_ui_cache.pending_post_action = RootPostAction::None;
                        refresh_root_ui(false);
                        set_toast("Preparing isolated developer workspace...", 3.5);
                    } else {
                        set_toast("Another root operation is already running.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::CancelRootOperation: {
                    root_controller.request_cancel();
                    set_toast("Cancelling root operation...", 3.0);
                    break;
                }
                case qiv::shell::HudUiActionKind::ReturnToStockAndRestart: {
                    const std::string target_id =
                        act.target_instance_id.empty() ? resolve_root_target_id() : act.target_instance_id;
                    if (target_id.empty()) {
                        set_toast("No target instance selected.");
                        break;
                    }
                    if (root_controller.status().in_progress) {
                        set_toast("Another root operation is already running.");
                        break;
                    }
                    qiv::app::RootActivationController::ReturnToStockRequest req{};
                    req.store = &root_workspace_store;
                    req.mgr = &instance_mgr;
                    req.instance_id = target_id;
                    req.stock_ramdisk_path = effective_android_dir / "android-ramdisk.cpio.gz";
                    req.stop_timeout_ms = 15000u;
                    req.stop_session = make_graceful_stop_cb(target_id);
                    if (root_controller.start_return_to_stock(std::move(req))) {
                        root_ui_cache.active_op_instance_id = target_id;
                        root_ui_cache.last_error_code = qiv::app::RootErrorCode::None;
                        root_ui_cache.last_retryable = false;
                        root_ui_cache.last_status_detail.clear();
                        root_ui_cache.pending_post_action = RootPostAction::BootStockIfClean;
                        refresh_root_ui(false);
                        set_toast("Returning instance to Stock mode...", 3.5);
                    } else {
                        set_toast("Another root operation is already running.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::BootStockNowOffline: {
                    const std::string target_id =
                        act.target_instance_id.empty() ? resolve_root_target_id() : act.target_instance_id;
                    if (target_id.empty()) {
                        set_toast("No target instance selected.");
                        break;
                    }
                    if (root_controller.status().in_progress) {
                        set_toast("Another root operation is already running.");
                        break;
                    }
                    qiv::app::RootActivationController::ReturnToStockRequest req{};
                    req.store = &root_workspace_store;
                    req.mgr = &instance_mgr;
                    req.instance_id = target_id;
                    req.stock_ramdisk_path = effective_android_dir / "android-ramdisk.cpio.gz";
                    req.stop_timeout_ms = 15000u;
                    req.stop_session = make_graceful_stop_cb(target_id);
                    if (root_controller.start_return_to_stock(std::move(req))) {
                        root_ui_cache.active_op_instance_id = target_id;
                        root_ui_cache.last_error_code = qiv::app::RootErrorCode::None;
                        root_ui_cache.last_retryable = false;
                        root_ui_cache.last_status_detail.clear();
                        root_ui_cache.pending_post_action = RootPostAction::BootStockForceOffline;
                        refresh_root_ui(false);
                        set_toast("Running offline Stock recovery...", 3.5);
                    } else {
                        set_toast("Another root operation is already running.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::RemoveDeveloperWorkspace: {
                    const std::string target_id =
                        act.target_instance_id.empty() ? resolve_root_target_id() : act.target_instance_id;
                    if (target_id.empty()) {
                        set_toast("No target instance selected.");
                        break;
                    }
                    if (root_controller.status().in_progress) {
                        set_toast("Another root operation is already running.");
                        break;
                    }
                    const auto disk_snap = root_ui_worker.snapshot();
                    if (disk_snap.instance_id == target_id && disk_snap.running_or_restarting) {
                        set_toast("Stop this instance before removing its developer workspace.");
                        break;
                    }
                    qiv::app::RootActivationController::RemoveWorkspaceRequest req{};
                    req.store = &root_workspace_store;
                    req.mgr = &instance_mgr;
                    req.instance_id = target_id;
                    req.stop_timeout_ms = 0u;
                    if (root_controller.start_remove_workspace(std::move(req))) {
                        root_ui_cache.active_op_instance_id = target_id;
                        root_ui_cache.last_error_code = qiv::app::RootErrorCode::None;
                        root_ui_cache.last_retryable = false;
                        root_ui_cache.last_status_detail.clear();
                        root_ui_cache.pending_post_action = RootPostAction::None;
                        refresh_root_ui(false);
                        set_toast("Removing developer workspace...", 3.5);
                    } else {
                        set_toast("Another root operation is already running.");
                    }
                    break;
                }
                case qiv::shell::HudUiActionKind::ExportRootDiagnostic: {
                    const auto disk_snap = root_ui_worker.snapshot();
                    qiv::app::RootStatusSnapshot snap{};
                    snap.schema = qiv::app::kRootStatusSchemaVersion;
                    snap.instance_id = hud.root_ui.instance_uuid;
                    snap.generation =
                        (disk_snap.inspection.has_value() &&
                         disk_snap.inspection->committed_generation.has_value())
                            ? *disk_snap.inspection->committed_generation
                            : active_root_generation;
                    snap.boot_id = active_boot_id;
                    snap.sequence = 1u;
                    snap.requested_mode = hud.root_ui.requested_mode;
                    snap.selected_mode = hud.root_ui.selected_mode;
                    snap.running_mode = hud.root_ui.running_mode;
                    snap.phase = hud.root_ui.phase;
                    snap.runtime.state = hud.root_ui.runtime_stale
                                             ? qiv::app::RootRuntimeState::Unknown
                                             : hud.root_ui.runtime_state;
                    snap.manager.state = hud.root_ui.manager_stale
                                             ? qiv::app::RootManagerState::Unknown
                                             : hud.root_ui.manager_state;
                    snap.build_id = hud.root_ui.build_id;
                    if (!hud.root_ui.magisk_version.empty()) {
                        snap.magisk_version = hud.root_ui.magisk_version;
                    }
                    if (!hud.root_ui.qivroot_version.empty()) {
                        snap.qiv_root_version = hud.root_ui.qivroot_version;
                    }
                    snap.error_code = hud.root_ui.error_code;
                    snap.retryable = hud.root_ui.retryable;

                    const std::string diag =
                        qiv::app::format_sanitized_root_diagnostic(snap, disk_snap.tuple_id);
                    const bool copied = copy_utf8_to_clipboard(window.hwnd(), diag);
                    bool saved = false;
                    if (const auto out_path = qiv::shell::save_root_diagnostic_dialog(window.hwnd());
                        out_path.has_value()) {
                        std::ofstream ofs(*out_path, std::ios::binary | std::ios::trunc);
                        if (ofs.is_open()) {
                            ofs.write(diag.data(), static_cast<std::streamsize>(diag.size()));
                            ofs.put('\n');
                            saved = ofs.good();
                        }
                    }
                    if (copied && saved) {
                        root_ui_cache.last_status_detail =
                            "Sanitized diagnostic report copied and saved.";
                    } else if (copied) {
                        root_ui_cache.last_status_detail =
                            "Sanitized diagnostic report copied to clipboard.";
                    } else if (saved) {
                        root_ui_cache.last_status_detail =
                            "Sanitized diagnostic report saved.";
                    } else {
                        root_ui_cache.last_status_detail =
                            "Diagnostic export cancelled or clipboard unavailable.";
                    }
                    refresh_root_ui(false);
                    set_toast(root_ui_cache.last_status_detail, 4.0);
                    break;
                }
                case qiv::shell::HudUiActionKind::None:
                    break;
            }
        }

        qiv::app::DisplayPacingDecision pacing{};
        uint64_t host_monitor_period_ns = 0ULL;
        if (vm_window_mode) {
            const uint32_t cfg_max_fps = active_instance.has_value()
                                             ? active_instance->max_fps
                                             : (launch_instance_cfg.has_value() ? launch_instance_cfg->max_fps : 60u);
            const bool cfg_idle_en = active_instance.has_value() && active_instance->idle_fps_reduction_enabled;
            const uint32_t cfg_idle_lim = active_instance.has_value() ? active_instance->idle_fps_limit : 15u;
            const uint64_t now_tick_ms = GetTickCount64();
            const uint64_t last_in_ms = window.last_input_tick_ms();
            const uint64_t idle_ms = (now_tick_ms >= last_in_ms) ? (now_tick_ms - last_in_ms) : 0ULL;
            pacing = qiv::app::compute_display_pacing(
                cfg_max_fps, cfg_idle_en, cfg_idle_lim, idle_ms, benchmark_mode, window.is_minimized());
            hud.idle_fps_throttled = pacing.idle_throttled;

            const uint32_t fb_hz = active_instance.has_value() ? active_instance->refresh_hz : 60u;
            const auto vbt = swapchain.query_vblank_timing(fb_hz);
            host_monitor_period_ns = vbt.from_dwm ? vbt.period_ns : 0ULL;
            if (devices && devices->asg_device() != nullptr) {
                QivAsgVblankTelemetry wire_vb{};
                wire_vb.flags = QIV_ASG_VBLANK_FLAG_VALID |
                                (hud.vsync ? QIV_ASG_VBLANK_FLAG_VSYNC : 0u) |
                                (pacing.idle_throttled ? QIV_ASG_VBLANK_FLAG_IDLE_CAP : 0u);
                const uint64_t qpc_epoch_base =
                    (vbt.period_ns > 0ULL) ? ((vbt.qpc_ns / vbt.period_ns) * vbt.period_ns) : 0ULL;
                wire_vb.host_vblank_ns = qpc_epoch_base + vbt.phase_ns;
                wire_vb.host_period_ns = vbt.period_ns;
                wire_vb.host_vblank_count = ++host_vblank_seq_counter;
                wire_vb.target_refresh_hz = pacing.effective_fps;
                wire_vb.host_qpc_now_ns = vbt.qpc_ns;
                devices->asg_device()->publish_vblank_telemetry(wire_vb);
            }
        }

        const auto status = swapchain.present(hud.vsync, !hud.vsync);
        if (status == qiv::shell::PresentStatus::DeviceLost) {
            const HRESULT reason = swapchain.device()->GetDeviceRemovedReason();
            std::fprintf(stderr, "D3D11 device lost during Present (hr=0x%08X, reason=0x%08X)\n",
                         static_cast<unsigned>(swapchain.last_present_hr()),
                         static_cast<unsigned>(reason));
            device_lost = true;
            break;
        }
        if (status == qiv::shell::PresentStatus::Error) {
            std::fprintf(stderr, "DXGI Present failed with HRESULT 0x%08X\n",
                         static_cast<unsigned>(swapchain.last_present_hr()));
            device_lost = true;
            break;
        }
        if (status == qiv::shell::PresentStatus::Occluded && !benchmark_mode) {
            Sleep(16);
            last_paced_present_at = Clock::time_point{};
        } else if (vm_window_mode &&
                   qiv::app::should_pace_host_present(
                       pacing, hud.vsync, host_monitor_period_ns, benchmark_mode)) {
            const auto interval = std::chrono::microseconds(pacing.frame_interval_us);
            const auto after_present = Clock::now();
            if (last_paced_present_at == Clock::time_point{} ||
                after_present > last_paced_present_at + interval * 2) {
                last_paced_present_at = now;
            }
            const auto target_deadline = last_paced_present_at + interval;
            if (target_deadline > after_present) {
                const auto remaining_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(target_deadline - after_present).count());
                if (remaining_us >= 1000ULL) {
                    const uint32_t wait_ms = static_cast<uint32_t>(
                        std::min<uint64_t>(remaining_us / 1000ULL, 100ULL));
                    if (pacing.idle_throttled) {
                        // Wake immediately on the very first host mouse/keyboard message (Review Focus #5).
                        window.wait_for_ui_event(nullptr, wait_ms);
                    } else {
                        Sleep(wait_ms);
                    }
                }
            }
            last_paced_present_at = pacing.idle_throttled ? Clock::now() : target_deadline;
        } else {
            last_paced_present_at = Clock::time_point{};
        }

        if (!benchmark_armed) {
            if (presenter.presented_frame_count() > 0u) {
                benchmark_armed = true;
                frames_rendered = 0;
                prev_frame = Clock::now();
            } else if (std::chrono::duration<double, std::milli>(Clock::now() - benchmark_start).count() > 15000.0) {
                break;
            }
        } else {
            ++frames_rendered;
            if (benchmark_mode && frames_rendered >= opts.benchmark_frames) {
                break;
            }
        }
    }

    // Persist normal window position/size cleanly on exit when Remember Window Geometry is enabled.
    if (!utility_window_mode && !benchmark_mode && active_instance.has_value() &&
        active_instance->remember_window_geometry) {
        if (const auto geom = window.query_window_geometry(); geom.has_value()) {
            if (auto fresh = instance_mgr.load_instance(active_instance->id); fresh.has_value()) {
                fresh->window_pos_x = geom->x;
                fresh->window_pos_y = geom->y;
                fresh->window_client_w = geom->client_w;
                fresh->window_client_h = geom->client_h;
                qiv::app::sanitize_display_config(*fresh);
                if (const auto save_res = instance_mgr.save_instance(*fresh); !save_res.has_value()) {
                    std::fprintf(stderr, "[QivPlayer] Failed saving window geometry: %s\n",
                                 save_res.error().c_str());
                }
            }
        }
    }

    // Capture final Device Manager thumbnail cleanly before tearing down D3D11/VM.
    capture_active_thumbnail();

    // Strict reverse-order teardown BEFORE D3D11SwapChain destruction.
    dev_root_probe_cancel.store(true, std::memory_order_release);
    if (dev_root_probe_thread.joinable()) {
        dev_root_probe_thread.join();
    }
    if (active_instance.has_value() &&
        active_root_mode == qiv::app::RootMode::Developer &&
        !active_boot_id.empty()) {
        const bool uncommitted_pending =
            active_root_pending_activation &&
            !active_root_committed.load(std::memory_order_acquire);
        if (uncommitted_pending) {
            if (const auto ex = root_workspace_store.record_writer_exit(
                    active_instance->instance_uuid, active_boot_id);
                !ex.has_value()) {
                std::fprintf(stderr,
                             "[QivRoot] Warning: failed recording writer exit (%d).\n",
                             static_cast<int>(ex.error().code));
            }
        }
        root_workspace_store.clear_live_status_snapshot(active_instance->instance_uuid);
    } else if (active_instance.has_value()) {
        root_workspace_store.clear_live_status_snapshot(active_instance->instance_uuid);
    }
    boot_worker.cancel();
    boot_worker.join();
    if (auto leftover = boot_worker.take_result(); leftover.has_value()) {
        leftover->teardown();
    }
    gms_installer.cancel();
    gms_installer.wait();
    tool_runner.cancel();
    tool_runner.join();
    app_tab_bridge.stop();
    if (adb_supervisor) {
        adb_supervisor->shutdown();
        adb_supervisor.reset();
    }
    if (!direct_adb_temp_dir.empty()) {
        std::error_code rm_ec;
        std::filesystem::remove_all(direct_adb_temp_dir, rm_ec);
        direct_adb_temp_dir.clear();
    }
    if (map_geo_client) {
        map_geo_client->stop();
        map_geo_client.reset();
    }
    if (map_picker_view) {
        map_picker_view->shutdown();
        map_picker_view.reset();
    }

    if (input_bridge) {
        input_bridge->force_release_and_unlock();
        window.set_wndproc_hook({});
        input_bridge.reset();
    }
    if (balloon_hud_worker) {
        balloon_hud_worker->stop();
        balloon_hud_worker.reset();
    }
    main_vm_dev_guard.dismiss();
    if (vm) {
        vm->request_stop();
        vm->join();
    }
    if (gpu_supervisor) {
        gpu_supervisor->attach_asg_device(nullptr);
    }
    if (devices && devices->asg_device() != nullptr) {
        devices->asg_device()->set_memtrack_query_callback({});
    }
    if (vulkan_backend) {
        vulkan_backend->set_asg_device(nullptr);
    }
    if (devices) {
        devices->stop();
        devices.reset();
    }
    if (video_backend) {
        video_backend->shutdown();
    }
    if (gpu_supervisor) {
        gpu_supervisor->shutdown();
    }
    if (vulkan_backend) {
        vulkan_backend->shutdown();
    }
    vm.reset();
    gpu_supervisor.reset();
    vulkan_backend.reset();
    video_backend.reset();
    angle_backend.reset();
    compositor.reset();
    const std::string managed_exit_id =
        active_instance.has_value()
            ? active_instance->id
            : ((!utility_window_mode && opts.userdata_img_override.empty())
                   ? (opts.instance_id.empty() ? instance_mgr.resolve_preferred_instance_id()
                                               : opts.instance_id)
                   : std::string{});

    // Hold a Local\ restart-handoff presence marker BEFORE releasing active_lock so Settings
    // never observes a false "Stopped" gap during --wait-pid restart handoff.
    qiv::app::ScopedIpcPresence parent_restart_handoff;
    if (restart_on_exit && !managed_exit_id.empty()) {
        parent_restart_handoff = qiv::app::ScopedIpcPresence::create(
            qiv::app::ipc_restarting_event_name(instances_root, managed_exit_id));
    }

    active_stop_signal.release();
    active_lock.release();
    child_restart_handoff.release();

    // Join root workers strictly after VM shutdown and InstanceLock release so self-stop
    // actions in an Emulator window never deadlock waiting for their own lock.
    root_controller.request_cancel();
    root_controller.join();
    root_ui_worker.stop();

    if (restart_on_exit && !managed_exit_id.empty()) {
        if (spawn_qivplayer_instance_process(
                effective_android_dir,
                instances_root,
                effective_kernel_path,
                managed_exit_id,
                opts.gms_overlay_path,
                static_cast<uint32_t>(GetCurrentProcessId()),
                opts.uncapped,
                opts.keymap_path,
                next_reboot_count,
                restart_force_stock_offline)) {
            // Briefly await the child process opening its own handoff handle before exiting.
            parent_restart_handoff.wait(500u);
        }
    } else if (!utility_window_mode && !managed_exit_id.empty()) {
        (void)qiv::app::pulse_ipc_event(qiv::app::ipc_manager_refresh_event_name(instances_root));
        (void)qiv::app::pulse_ipc_event(
            qiv::app::ipc_settings_reload_event_name(instances_root, managed_exit_id));
    }

    if (device_lost) {
        return 1;
    }

    if (benchmark_mode) {
        if (vm_window_mode) {
            std::printf(
                "frames=%u\nguest_frames=%llu\ncpu_readbacks=%llu\navg_fps=%.2f\np50_ms=%.3f\np99_ms=%.3f\n",
                frames_rendered,
                static_cast<unsigned long long>(presenter.presented_frame_count()),
                static_cast<unsigned long long>(hud.gfx.cpu_readbacks),
                tracker.fps(),
                tracker.p50_ms(),
                tracker.p99_ms());
            const bool ok = (tracker.fps() >= 120.0 || !opts.uncapped) &&
                            (presenter.presented_frame_count() > 0u) &&
                            (hud.gfx.cpu_readbacks == 0u);
            return ok ? 0 : 1;
        }
        // Measure D3D11 + DXGI + ImGui footprint BEFORE loading the Vulkan ICD.
        const auto d3d11_imgui_mem = qiv::shell::query_process_memory();

        const bool is_software_warp = swapchain.adapter_info().is_software;
        qiv::gfx::InteropProbeResult probe{};
        bool interop_ok = false;
        if (is_software_warp) {
            probe.diagnostic = "Skipped in Software (WARP) mode";
        } else {
            probe = qiv::gfx::probe_dxgi_vulkan_interop(
                swapchain.device(), swapchain.adapter_info().luid, 256, 256);
            interop_ok = probe.vulkan_available && probe.luid_matched &&
                         probe.nt_handle_import_ok && probe.layout_transition_ok &&
                         probe.keyed_mutex_roundtrip_ok;
        }
        const auto post_interop_mem = qiv::shell::query_process_memory();

        const double pre_d3d11_ws_mb = bytes_to_mib(pre_d3d11_mem.private_working_set_bytes);
        const double d3d11_imgui_ws_mb = bytes_to_mib(d3d11_imgui_mem.private_working_set_bytes);
        const double total_ws_mb = bytes_to_mib(d3d11_imgui_mem.total_working_set_bytes);
        const double post_interop_ws_mb = bytes_to_mib(post_interop_mem.private_working_set_bytes);
        const double commit_mb = bytes_to_mib(d3d11_imgui_mem.commit_charge_bytes);
        const double avg_fps = tracker.fps();
        const double p50_ms = tracker.p50_ms();
        const double p99_ms = tracker.p99_ms();

        std::printf(
            "frames=%u\n"
            "software_warp=%s\n"
            "pre_d3d11_ws_mb=%.2f\n"
            "d3d11_imgui_ws_mb=%.2f\n"
            "total_ws_mb=%.2f\n"
            "post_interop_ws_mb=%.2f\n"
            "commit_mb=%.2f\n"
            "avg_fps=%.2f\n"
            "p50_ms=%.3f\n"
            "p99_ms=%.3f\n"
            "interop_ok=%s\n"
            "interop_device=%s\n"
            "interop_diagnostic=%s\n",
            frames_rendered,
            is_software_warp ? "true" : "false",
            pre_d3d11_ws_mb,
            d3d11_imgui_ws_mb,
            total_ws_mb,
            post_interop_ws_mb,
            commit_mb,
            avg_fps,
            p50_ms,
            p99_ms,
            interop_ok ? "true" : "false",
            probe.vk_device_name.c_str(),
            probe.diagnostic.c_str());

        const bool fps_gate_ok = opts.uncapped ? (avg_fps >= 120.0) : (avg_fps > 0.0);
        const bool gate_passed =
            (pre_d3d11_ws_mb < 20.0) &&
            (d3d11_imgui_ws_mb <= 110.0) &&
            fps_gate_ok &&
            (is_software_warp || interop_ok);

        return gate_passed ? 0 : 1;
    }

    return 0;
}

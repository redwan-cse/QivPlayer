// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/app_tab_bridge.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <unordered_set>

namespace qiv::app {

namespace {

std::wstring quote_arg(const std::wstring& arg) {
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

std::wstring ascii_to_wide(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string_view trim_sv(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1u);
    }
    return sv;
}

std::optional<int32_t> parse_positive_i32(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    int32_t v = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || v <= 0) {
        return std::nullopt;
    }
    return v;
}

// Extracts package name from a component token like "com.android.camera2/com.android.camera.CameraActivity"
// or an affinity token like "10105:com.android.camera2" or "com.android.settings".
std::string extract_pkg_token(std::string_view raw) {
    // Strip trailing delimiters used by dumpsys lines.
    const auto end = raw.find_first_of(" \t\r\n},]");
    if (end != std::string_view::npos) {
        raw = raw.substr(0u, end);
    }
    if (const auto slash = raw.find('/'); slash != std::string_view::npos) {
        raw = raw.substr(0u, slash);
    }
    if (const auto colon = raw.rfind(':'); colon != std::string_view::npos) {
        raw = raw.substr(colon + 1u);
    }
    return std::string(raw);
}

std::string parse_resumed_pkg_from_event_line(std::string_view line) {
    if (line.find("wm_set_resumed_activity") == std::string_view::npos) {
        return {};
    }
    const auto lb = line.find('[');
    const auto rb = line.find(']', lb == std::string_view::npos ? 0u : lb);
    if (lb == std::string_view::npos || rb == std::string_view::npos || rb <= lb + 1u) {
        return {};
    }
    // Format: [User,Token,ComponentName,Reason] -> 3rd comma-separated field contains pkg/activity.
    std::string_view inside = line.substr(lb + 1u, rb - lb - 1u);
    const auto c1 = inside.find(',');
    if (c1 == std::string_view::npos) {
        return {};
    }
    const auto c2 = inside.find(',', c1 + 1u);
    if (c2 == std::string_view::npos) {
        return {};
    }
    const auto c3 = inside.find(',', c2 + 1u);
    std::string_view comp = (c3 == std::string_view::npos)
                                ? inside.substr(c2 + 1u)
                                : inside.substr(c2 + 1u, c3 - c2 - 1u);
    std::string pkg = extract_pkg_token(trim_sv(comp));
    return is_valid_android_package_name(pkg) ? pkg : std::string{};
}

} // namespace

bool is_valid_android_package_name(std::string_view pkg) noexcept {
    if (pkg.size() < 3u || pkg.size() > 128u) {
        return false;
    }
    if (pkg.front() == '.' || pkg.back() == '.') {
        return false;
    }
    bool prev_dot = false;
    for (char c : pkg) {
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_';
        if (!ok) {
            return false;
        }
        if (c == '.') {
            if (prev_dot) {
                return false;
            }
            prev_dot = true;
        } else {
            prev_dot = false;
        }
    }
    return true;
}

bool is_excluded_system_tab_package(std::string_view pkg) noexcept {
    static constexpr std::array<std::string_view, 11> kExcluded = {
        "android",
        "com.android.launcher3",
        "com.android.systemui",
        "com.android.permissioncontroller",
        "com.google.android.permissioncontroller",
        "com.android.packageinstaller",
        "com.google.android.packageinstaller",
        "com.android.provision",
        "com.android.intentresolver",
        "com.android.inputmethod.latin",
        "com.android.captiveportallogin",
    };
    for (std::string_view ex : kExcluded) {
        if (pkg == ex) {
            return true;
        }
    }
    return false;
}

std::string friendly_app_tab_label(std::string_view pkg) {
    struct KnownApp {
        std::string_view pkg;
        const char* label;
    };
    static constexpr std::array<KnownApp, 24> kKnown = {{
        {"com.android.gallery3d", "Gallery"},
        {"com.android.camera2", "Camera"},
        {"org.chromium.chrome", "Chromium"},
        {"com.android.chrome", "Chrome"},
        {"org.mozilla.firefox", "Firefox"},
        {"com.android.contacts", "Contacts"},
        {"com.android.documentsui", "Files"},
        {"com.google.android.documentsui", "Files"},
        {"com.android.settings", "Settings"},
        {"com.android.vending", "Play Store"},
        {"com.google.android.youtube", "YouTube"},
        {"com.whatsapp", "WhatsApp"},
        {"com.facebook.katana", "Facebook"},
        {"com.facebook.lite", "Facebook Lite"},
        {"com.facebook.orca", "Messenger"},
        {"com.instagram.android", "Instagram"},
        {"com.zhiliaoapp.musically", "TikTok"},
        {"com.ss.android.ugc.trill", "TikTok"},
        {"com.king.candycrushsaga", "Candy Crush"},
        {"com.google.android.gm", "Gmail"},
        {"com.google.android.apps.maps", "Maps"},
        {"com.android.deskclock", "Clock"},
        {"com.android.calculator2", "Calculator"},
        {"com.android.wallpaper", "Wallpaper"},
    }};
    for (const auto& k : kKnown) {
        if (pkg == k.pkg) {
            return k.label;
        }
    }

    // Fallback: take the last dot-separated segment and title-case words split by '_' or '-'.
    std::string_view tail = pkg;
    if (const auto dot = pkg.rfind('.'); dot != std::string_view::npos && dot + 1u < pkg.size()) {
        tail = pkg.substr(dot + 1u);
    }
    std::string out;
    out.reserve(tail.size());
    bool cap_next = true;
    for (char c : tail) {
        if (c == '_' || c == '-') {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            cap_next = true;
            continue;
        }
        if (cap_next) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            cap_next = false;
        } else {
            out.push_back(c);
        }
    }
    return out.empty() ? std::string(pkg) : out;
}

std::string parse_top_resumed_package(std::string_view dumpsys_output) {
    // Matches lines like: "topResumedActivity=ActivityRecord{... u0 com.android.camera2/com.android.camera.CameraActivity t14}"
    // or "mResumedActivity: ActivityRecord{... u0 com.android.gallery3d/.app.GalleryActivity t13}"
    size_t pos = 0u;
    while (pos < dumpsys_output.size()) {
        const size_t eol = dumpsys_output.find('\n', pos);
        const std::string_view line = (eol == std::string_view::npos)
                                          ? dumpsys_output.substr(pos)
                                          : dumpsys_output.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? dumpsys_output.size() : (eol + 1u);
        if (line.find("topResumedActivity=") == std::string_view::npos &&
            line.find("mResumedActivity:") == std::string_view::npos) {
            continue;
        }
        if (const auto u0 = line.find(" u0 "); u0 != std::string_view::npos) {
            const std::string pkg = extract_pkg_token(line.substr(u0 + 4u));
            if (is_valid_android_package_name(pkg)) {
                return pkg;
            }
        }
    }
    return {};
}

std::vector<AppTabEntry> parse_aosp16_recent_tasks(
    std::string_view dumpsys_recents_output,
    std::string_view resumed_pkg) {
    std::vector<AppTabEntry> out;
    std::unordered_set<std::string> seen_pkgs;

    bool in_task = false;
    bool cur_is_home = false;
    bool cur_visible = false;
    int32_t cur_task_id = -1;
    std::string cur_pkg;

    auto flush_task = [&]() {
        if (!in_task) {
            return;
        }
        in_task = false;
        if (cur_is_home || cur_task_id <= 0 || cur_pkg.empty()) {
            return;
        }
        if (!is_valid_android_package_name(cur_pkg) || is_excluded_system_tab_package(cur_pkg)) {
            return;
        }
        if (!seen_pkgs.insert(cur_pkg).second) {
            return;
        }
        AppTabEntry entry{};
        entry.task_id = cur_task_id;
        entry.package_name = cur_pkg;
        entry.title = friendly_app_tab_label(cur_pkg);
        if (!resumed_pkg.empty()) {
            entry.active = (cur_pkg == resumed_pkg);
        } else {
            entry.active = cur_visible && out.empty();
        }
        out.push_back(std::move(entry));
    };

    size_t pos = 0u;
    while (pos < dumpsys_recents_output.size()) {
        const size_t eol = dumpsys_recents_output.find('\n', pos);
        const std::string_view line = (eol == std::string_view::npos)
                                          ? dumpsys_recents_output.substr(pos)
                                          : dumpsys_recents_output.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? dumpsys_recents_output.size() : (eol + 1u);

        if (line.find("Visible recent tasks") != std::string_view::npos) {
            flush_task();
            break;
        }

        if (const auto rec_pos = line.find("* Recent #"); rec_pos != std::string_view::npos) {
            flush_task();
            cur_is_home = (line.find("type=home") != std::string_view::npos) ||
                          (line.find("type=recents") != std::string_view::npos);
            cur_visible = (line.find("visible=true") != std::string_view::npos);
            cur_task_id = -1;
            cur_pkg.clear();
            in_task = true;

            if (const auto task_pos = line.find("Task{", rec_pos); task_pos != std::string_view::npos) {
                if (const auto hash_pos = line.find('#', task_pos + 5u); hash_pos != std::string_view::npos) {
                    const size_t d_start = hash_pos + 1u;
                    size_t d_end = d_start;
                    while (d_end < line.size() && line[d_end] >= '0' && line[d_end] <= '9') {
                        ++d_end;
                    }
                    if (auto tid = parse_positive_i32(line.substr(d_start, d_end - d_start)); tid.has_value()) {
                        cur_task_id = *tid;
                    }
                }
                if (const auto aff_pos = line.find(" A=", task_pos); aff_pos != std::string_view::npos) {
                    // Extract strictly up to the next attribute delimiter (' ' or '}'), handling
                    // AOSP 16 suffixes like `nonResizable}` cleanly while still poisoning injected tokens.
                    const size_t val_start = aff_pos + 3u;
                    const size_t val_end = line.find_first_of(" }\r\n", val_start);
                    const std::string_view raw_aff =
                        (val_end != std::string_view::npos)
                            ? line.substr(val_start, val_end - val_start)
                            : line.substr(val_start);
                    const bool has_shell_meta =
                        raw_aff.find_first_of(";&|$`'\"") != std::string_view::npos;
                    if (has_shell_meta) {
                        cur_task_id = -1;
                    } else {
                        const std::string candidate = extract_pkg_token(raw_aff);
                        if (is_valid_android_package_name(candidate)) {
                            cur_pkg = candidate;
                        }
                    }
                }
            }
            continue;
        }

        if (in_task && cur_task_id > 0) {
            // Prefer authoritative package name from mActivityComponent / realActivity / origActivity
            // over taskAffinity (A=), because apps like Camera2 and Settings declare custom taskAffinity
            // ("com.android.camera.CameraActivity", "com.android.settings.root").
            if (const auto mc = line.find("mActivityComponent="); mc != std::string_view::npos) {
                const std::string candidate = extract_pkg_token(line.substr(mc + 19u));
                if (is_valid_android_package_name(candidate)) {
                    cur_pkg = candidate;
                }
            } else if (const auto ra = line.find("realActivity="); ra != std::string_view::npos) {
                const std::string candidate = extract_pkg_token(line.substr(ra + 13u));
                if (is_valid_android_package_name(candidate)) {
                    cur_pkg = candidate;
                }
            } else if (const auto oa = line.find("origActivity="); oa != std::string_view::npos) {
                const std::string candidate = extract_pkg_token(line.substr(oa + 13u));
                if (is_valid_android_package_name(candidate)) {
                    cur_pkg = candidate;
                }
            } else if (cur_pkg.empty()) {
                if (const auto cmp = line.find("cmp="); cmp != std::string_view::npos) {
                    const std::string candidate = extract_pkg_token(line.substr(cmp + 4u));
                    if (is_valid_android_package_name(candidate)) {
                        cur_pkg = candidate;
                    }
                }
            }
        }
    }
    flush_task();

    // If resumed_pkg is an excluded system package (e.g. Launcher3), clear active on all app tabs.
    if (!resumed_pkg.empty() && is_excluded_system_tab_package(resumed_pkg)) {
        for (auto& t : out) {
            t.active = false;
        }
    }
    return out;
}

std::filesystem::path find_host_adb_executable() {
    std::error_code ec;
    auto check_env_path = [&](const wchar_t* var, const wchar_t* suffix) -> std::filesystem::path {
        wchar_t buf[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(var, buf, MAX_PATH);
        if (n > 0u && n < MAX_PATH) {
            std::filesystem::path p(buf);
            if (suffix != nullptr && suffix[0] != L'\0') {
                p /= suffix;
            }
            if (std::filesystem::is_regular_file(p, ec)) {
                return p;
            }
        }
        return {};
    };

    if (auto p = check_env_path(L"QIV_ADB_EXE", nullptr); !p.empty()) {
        return p;
    }
    if (auto p = check_env_path(L"ANDROID_HOME", L"platform-tools\\adb.exe"); !p.empty()) {
        return p;
    }
    if (auto p = check_env_path(L"ANDROID_SDK_ROOT", L"platform-tools\\adb.exe"); !p.empty()) {
        return p;
    }
    if (auto p = check_env_path(L"LOCALAPPDATA", L"Android\\Sdk\\platform-tools\\adb.exe"); !p.empty()) {
        return p;
    }

    wchar_t found[MAX_PATH]{};
    if (SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, found, nullptr) > 0u) {
        return std::filesystem::path(found);
    }
    return {};
}

AppTabBridge::~AppTabBridge() {
    stop();
}

void AppTabBridge::start(uint16_t adb_port, std::filesystem::path adb_exe) {
    stop();
    if (adb_port == 0u) {
        return;
    }
    if (adb_exe.empty()) {
        adb_exe = find_host_adb_executable();
    }
    std::error_code ec;
    if (adb_exe.empty() || !std::filesystem::is_regular_file(adb_exe, ec)) {
        // Dormant cleanly with zero CPU and zero error spam when host adb.exe is absent.
        return;
    }
    adb_port_ = adb_port;
    adb_exe_ = std::move(adb_exe);
    serial_ = L"127.0.0.1:" + std::to_wstring(adb_port_);
    stopping_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    event_stream_alive_.store(false, std::memory_order_release);

    action_thread_ = std::thread(&AppTabBridge::action_loop, this);
    event_thread_ = std::thread(&AppTabBridge::event_loop, this);
}

void AppTabBridge::stop() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    stopping_.store(true, std::memory_order_release);
    terminate_logcat_child();
    work_cv_.notify_all();
    if (event_thread_.joinable()) {
        event_thread_.join();
    }
    if (action_thread_.joinable()) {
        action_thread_.join();
    }
    terminate_logcat_child();
}

void AppTabBridge::notify_user_interaction() noexcept {
    if (!running_.load(std::memory_order_acquire) || event_stream_alive_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(work_mu_);
    schedule_refresh_locked(std::chrono::milliseconds(400));
    work_cv_.notify_one();
}

void AppTabBridge::request_refresh() noexcept {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(work_mu_);
    schedule_refresh_locked(std::chrono::milliseconds(100));
    work_cv_.notify_one();
}

void AppTabBridge::request_activate_tab(int32_t task_id, std::string package_name) {
    if (!running_.load(std::memory_order_acquire) || task_id <= 0 ||
        !is_valid_android_package_name(package_name)) {
        return;
    }
    {
        std::lock_guard tlock(tabs_mu_);
        for (auto& t : tabs_) {
            t.active = (t.task_id == task_id);
        }
        revision_.fetch_add(1u, std::memory_order_release);
    }
    {
        std::lock_guard lock(work_mu_);
        actions_.push_back(PendingAction{ActionKind::Activate, task_id, std::move(package_name)});
    }
    work_cv_.notify_one();
}

void AppTabBridge::request_close_tab(int32_t task_id, std::string package_name) {
    if (!running_.load(std::memory_order_acquire) || task_id <= 0 ||
        !is_valid_android_package_name(package_name)) {
        return;
    }
    // Optimistically remove from UI immediately for snappy MuMu-style feel.
    {
        std::lock_guard tlock(tabs_mu_);
        std::erase_if(tabs_, [&](const AppTabEntry& t) {
            return t.task_id == task_id || t.package_name == package_name;
        });
        revision_.fetch_add(1u, std::memory_order_release);
    }
    {
        std::lock_guard lock(work_mu_);
        actions_.push_back(PendingAction{ActionKind::Close, task_id, std::move(package_name)});
    }
    work_cv_.notify_one();
}

std::vector<AppTabEntry> AppTabBridge::snapshot_tabs() const {
    std::lock_guard lock(tabs_mu_);
    return tabs_;
}

void AppTabBridge::schedule_refresh_locked(std::chrono::milliseconds delay) {
    const auto due = std::chrono::steady_clock::now() + delay;
    if (!refresh_pending_ || due < refresh_due_) {
        refresh_due_ = due;
        refresh_pending_ = true;
    }
}

void AppTabBridge::terminate_logcat_child() noexcept {
    std::lock_guard lock(child_mu_);
    if (logcat_proc_ != nullptr) {
        (void)TerminateProcess(logcat_proc_, 0u);
        CloseHandle(logcat_proc_);
        logcat_proc_ = nullptr;
    }
    if (logcat_job_ != nullptr) {
        CloseHandle(logcat_job_);
        logcat_job_ = nullptr;
    }
    if (logcat_stdout_read_ != nullptr) {
        CloseHandle(logcat_stdout_read_);
        logcat_stdout_read_ = nullptr;
    }
}

bool AppTabBridge::run_adb_capture(const std::wstring& args, std::string& out, uint32_t timeout_ms) {
    out.clear();
    if (stopping_.load(std::memory_order_acquire) || adb_exe_.empty()) {
        return false;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (CreatePipe(&rd, &wr, &sa, 0u) == FALSE) {
        return false;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0u);

    std::wstring cmd = quote_arg(adb_exe_.wstring()) + L" " + args;
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        adb_exe_.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (ok == FALSE) {
        CloseHandle(rd);
        return false;
    }
    CloseHandle(pi.hThread);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[4096];
    for (;;) {
        if (stopping_.load(std::memory_order_acquire)) {
            (void)TerminateProcess(pi.hProcess, 1u);
            break;
        }
        DWORD avail = 0u;
        if (PeekNamedPipe(rd, nullptr, 0u, nullptr, &avail, nullptr) != FALSE && avail > 0u) {
            DWORD got = 0u;
            const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf)));
            if (ReadFile(rd, buf, to_read, &got, nullptr) != FALSE && got > 0u) {
                if (out.size() < 262144u) {
                    out.append(buf, got);
                }
            }
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 15u) == WAIT_OBJECT_0) {
            DWORD got = 0u;
            while (PeekNamedPipe(rd, nullptr, 0u, nullptr, &avail, nullptr) != FALSE && avail > 0u) {
                if (ReadFile(rd, buf, std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf))), &got, nullptr) == FALSE ||
                    got == 0u) {
                    break;
                }
                if (out.size() < 262144u) {
                    out.append(buf, got);
                }
            }
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            (void)TerminateProcess(pi.hProcess, 1u);
            CloseHandle(rd);
            CloseHandle(pi.hProcess);
            return false;
        }
    }

    DWORD exit_code = 1u;
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(rd);
    CloseHandle(pi.hProcess);
    return !stopping_.load(std::memory_order_acquire) && exit_code == 0u;
}

void AppTabBridge::perform_snapshot_refresh() {
    std::string combined;
    const std::wstring cmd =
        L"-s " + serial_ +
        L" shell \"dumpsys activity recents; echo __QIV_TOP__; dumpsys activity activities | grep -m1 -E 'topResumedActivity=|mResumedActivity:'\"";
    if (!run_adb_capture(cmd, combined, 4000u)) {
        return;
    }
    std::string_view recents_part = combined;
    std::string_view top_part;
    if (const auto sep = combined.find("__QIV_TOP__"); sep != std::string::npos) {
        recents_part = std::string_view(combined).substr(0u, sep);
        top_part = std::string_view(combined).substr(sep + 11u);
    }
    std::string resumed = parse_top_resumed_package(top_part);
    if (resumed.empty()) {
        std::lock_guard lock(work_mu_);
        resumed = hinted_resumed_pkg_;
    }
    auto parsed = parse_aosp16_recent_tasks(recents_part, resumed);
    {
        std::lock_guard tlock(tabs_mu_);
        tabs_ = std::move(parsed);
        revision_.fetch_add(1u, std::memory_order_release);
    }
}

void AppTabBridge::action_loop() {
    for (;;) {
        PendingAction action{};
        bool has_action = false;
        bool do_refresh = false;
        {
            std::unique_lock lock(work_mu_);
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            if (!actions_.empty()) {
                action = std::move(actions_.front());
                actions_.pop_front();
                has_action = true;
            } else if (refresh_pending_) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= refresh_due_) {
                    refresh_pending_ = false;
                    do_refresh = true;
                } else {
                    work_cv_.wait_until(lock, refresh_due_, [&]() {
                        return stopping_.load(std::memory_order_acquire) || !actions_.empty();
                    });
                    continue;
                }
            } else {
                work_cv_.wait(lock, [&]() {
                    return stopping_.load(std::memory_order_acquire) || !actions_.empty() || refresh_pending_;
                });
                continue;
            }
        }

        if (stopping_.load(std::memory_order_acquire)) {
            return;
        }

        if (has_action) {
            std::string dummy;
            if (action.kind == ActionKind::Activate) {
                if (action.task_id > 0 && is_valid_android_package_name(action.package_name)) {
                    const std::wstring focus_args =
                        L"-s " + serial_ + L" shell cmd activity task focus " +
                        std::to_wstring(action.task_id);
                    if (!run_adb_capture(focus_args, dummy, 3000u)) {
                        const std::wstring fallback_args =
                            L"-s " + serial_ + L" shell monkey -p " +
                            ascii_to_wide(action.package_name) +
                            L" -c android.intent.category.LAUNCHER 1";
                        (void)run_adb_capture(fallback_args, dummy, 4000u);
                    }
                    {
                        std::lock_guard lock(work_mu_);
                        hinted_resumed_pkg_ = action.package_name;
                        schedule_refresh_locked(std::chrono::milliseconds(150));
                    }
                }
            } else if (action.kind == ActionKind::Close) {
                if (action.task_id > 0 && is_valid_android_package_name(action.package_name)) {
                    const std::wstring rm_args =
                        L"-s " + serial_ + L" shell cmd activity stack remove " +
                        std::to_wstring(action.task_id);
                    (void)run_adb_capture(rm_args, dummy, 3000u);
                    const std::wstring stop_args =
                        L"-s " + serial_ + L" shell cmd activity force-stop " +
                        ascii_to_wide(action.package_name);
                    (void)run_adb_capture(stop_args, dummy, 3000u);
                    {
                        std::lock_guard lock(work_mu_);
                        schedule_refresh_locked(std::chrono::milliseconds(150));
                    }
                }
            }
        } else if (do_refresh) {
            perform_snapshot_refresh();
        }
    }
}

void AppTabBridge::event_loop() {
    // Wait gently until local loopback adbd accepts connection (auto-authorized via /adb_keys).
    bool connected = false;
    for (int attempt = 0; attempt < 30 && !stopping_.load(std::memory_order_acquire); ++attempt) {
        std::string out;
        if (run_adb_capture(L"connect " + serial_, out, 3000u)) {
            std::string boot_chk;
            if (run_adb_capture(L"-s " + serial_ + L" shell getprop sys.boot_completed", boot_chk, 2500u) &&
                trim_sv(boot_chk) == "1") {
                connected = true;
                break;
            }
        }
        std::unique_lock lock(work_mu_);
        work_cv_.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
            return stopping_.load(std::memory_order_acquire);
        });
    }
    if (!connected || stopping_.load(std::memory_order_acquire)) {
        return;
    }

    // Trigger one initial snapshot right after boot_completed.
    {
        std::lock_guard lock(work_mu_);
        schedule_refresh_locked(std::chrono::milliseconds(50));
    }
    work_cv_.notify_one();

    // Primary zero-idle-CPU event stream: blocks inside Android logd kernel socket.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (CreatePipe(&rd, &wr, &sa, 0u) == FALSE) {
        return;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0u);

    const std::wstring cmd =
        quote_arg(adb_exe_.wstring()) + L" -s " + serial_ +
        L" shell logcat -b events -T 1 -s wm_set_resumed_activity:I wm_task_removed:I wm_task_created:I wm_task_moved:I";
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        adb_exe_.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (ok == FALSE) {
        CloseHandle(rd);
        return;
    }
    CloseHandle(pi.hThread);

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        (void)SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
        (void)AssignProcessToJobObject(job, pi.hProcess);
    }

    {
        std::lock_guard lock(child_mu_);
        if (stopping_.load(std::memory_order_acquire)) {
            (void)TerminateProcess(pi.hProcess, 0u);
            CloseHandle(pi.hProcess);
            if (job != nullptr) {
                CloseHandle(job);
            }
            CloseHandle(rd);
            return;
        }
        logcat_job_ = job;
        logcat_proc_ = pi.hProcess;
        logcat_stdout_read_ = rd;
    }

    event_stream_alive_.store(true, std::memory_order_release);

    std::string line_buf;
    char chunk[1024];
    for (;;) {
        DWORD got = 0u;
        if (ReadFile(rd, chunk, static_cast<DWORD>(sizeof(chunk)), &got, nullptr) == FALSE || got == 0u) {
            break;
        }
        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }
        line_buf.append(chunk, got);
        bool saw_event = false;
        std::string latest_resumed;
        for (;;) {
            const auto nl = line_buf.find('\n');
            if (nl == std::string::npos) {
                break;
            }
            const std::string_view line(line_buf.data(), nl);
            if (line.find("wm_set_resumed_activity") != std::string_view::npos ||
                line.find("wm_task_removed") != std::string_view::npos ||
                line.find("wm_task_created") != std::string_view::npos ||
                line.find("wm_task_moved") != std::string_view::npos) {
                saw_event = true;
                if (auto pkg = parse_resumed_pkg_from_event_line(line); !pkg.empty()) {
                    latest_resumed = std::move(pkg);
                }
            }
            line_buf.erase(0u, nl + 1u);
        }
        if (saw_event) {
            std::lock_guard lock(work_mu_);
            if (!latest_resumed.empty()) {
                hinted_resumed_pkg_ = std::move(latest_resumed);
            }
            schedule_refresh_locked(std::chrono::milliseconds(150));
            work_cv_.notify_one();
        }
    }

    event_stream_alive_.store(false, std::memory_order_release);
    terminate_logcat_child();
}

} // namespace qiv::app

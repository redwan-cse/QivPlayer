// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/app_tab_bridge.hpp"
#include "app/private_adb_supervisor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <unordered_set>

namespace qiv::app {

namespace {

struct ScopedProcAttrList {
    std::vector<std::byte> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;

    ScopedProcAttrList() = default;
    ~ScopedProcAttrList() {
        if (list != nullptr) {
            DeleteProcThreadAttributeList(list);
        }
    }
    ScopedProcAttrList(const ScopedProcAttrList&) = delete;
    ScopedProcAttrList& operator=(const ScopedProcAttrList&) = delete;

    bool init(std::span<HANDLE> inherit_handles) {
        SIZE_T needed = 0u;
        (void)InitializeProcThreadAttributeList(nullptr, 1u, 0u, &needed);
        if (needed == 0u) {
            return false;
        }
        storage.resize(needed);
        auto* attr = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (InitializeProcThreadAttributeList(attr, 1u, 0u, &needed) == FALSE) {
            storage.clear();
            return false;
        }
        list = attr;
        return UpdateProcThreadAttribute(
                   list,
                   0u,
                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                   inherit_handles.data(),
                   inherit_handles.size() * sizeof(HANDLE),
                   nullptr,
                   nullptr) != FALSE;
    }
};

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

AppTabBridge::AppTabBridge() = default;

AppTabBridge::~AppTabBridge() {
    stop();
}

void AppTabBridge::start(
    uint16_t adb_port,
    std::filesystem::path adb_exe,
    const PrivateAdbSupervisor* supervisor) {
    stop();
    if (adb_port == 0u) {
        return;
    }
    if (supervisor != nullptr) {
        active_supervisor_ = supervisor;
        adb_exe_ = supervisor->adb_exe();
    } else {
        if (adb_exe.empty()) {
            adb_exe = find_host_adb_executable();
        }
        std::error_code ec;
        if (adb_exe.empty() || !std::filesystem::is_regular_file(adb_exe, ec)) {
            // Dormant cleanly with zero CPU and zero error spam when host adb.exe is absent.
            return;
        }
        const auto temp_root = std::filesystem::temp_directory_path(ec);
        if (ec) {
            return;
        }
        auto temp_res = create_unique_private_adb_temp_dir(temp_root, L"qiv_apptab_adb");
        if (!temp_res.has_value()) {
            return;
        }
        PrivateAdbConfig cfg{};
        cfg.adb_exe = adb_exe;
        cfg.key_home_dir = *temp_res;
        cfg.server_port = 0u;
        auto sup_res = PrivateAdbSupervisor::create(std::move(cfg));
        if (!sup_res.has_value()) {
            // Fail closed: remove only the directory exclusively created above; never fall back to port 5037.
            std::error_code rm_ec;
            std::filesystem::remove_all(*temp_res, rm_ec);
            return;
        }
        owned_temp_dir_ = std::move(*temp_res);
        owned_supervisor_ = std::move(*sup_res);
        active_supervisor_ = owned_supervisor_.get();
        adb_exe_ = active_supervisor_->adb_exe();
    }
    adb_port_ = adb_port;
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
    active_supervisor_ = nullptr;
    if (owned_supervisor_) {
        owned_supervisor_->shutdown();
        owned_supervisor_.reset();
    }
    if (!owned_temp_dir_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(owned_temp_dir_, ec);
        owned_temp_dir_.clear();
    }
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
    // Optimistically remove from UI immediately for a snappy desktop-tab feel.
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
}

bool AppTabBridge::run_adb_server_capture(
    std::span<const std::wstring_view> args,
    std::string& out,
    uint32_t timeout_ms) {
    out.clear();
    if (stopping_.load(std::memory_order_acquire) || active_supervisor_ == nullptr) {
        return false;
    }
    auto res = active_supervisor_->run_server_command(args, timeout_ms, 262144u, &stopping_);
    if (!res.has_value() || res->timed_out || res->exit_code != 0 ||
        stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    out = std::move(res->stdout_text);
    return true;
}

bool AppTabBridge::run_adb_device_capture(
    std::span<const std::wstring_view> args,
    std::string& out,
    uint32_t timeout_ms) {
    out.clear();
    if (stopping_.load(std::memory_order_acquire) || active_supervisor_ == nullptr) {
        return false;
    }
    auto res = active_supervisor_->run_for_device(adb_port_, args, timeout_ms, 262144u, &stopping_);
    if (!res.has_value() || res->timed_out || res->exit_code != 0 ||
        stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    out = std::move(res->stdout_text);
    return true;
}

void AppTabBridge::perform_snapshot_refresh() {
    std::string combined;
    static constexpr std::array<std::wstring_view, 2> kSnapshotArgs = {
        L"shell",
        L"dumpsys activity recents; echo __QIV_TOP__; dumpsys activity activities | grep -m1 -E 'topResumedActivity=|mResumedActivity:' || true",
    };
    if (!run_adb_device_capture(kSnapshotArgs, combined, 4000u)) {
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
                    const std::wstring tid_w = std::to_wstring(action.task_id);
                    const std::array<std::wstring_view, 5> focus_args = {
                        L"shell", L"cmd", L"activity", L"task", L"focus",
                    };
                    std::array<std::wstring_view, 6> focus_full{
                        focus_args[0], focus_args[1], focus_args[2], focus_args[3], focus_args[4], tid_w};
                    if (!run_adb_device_capture(focus_full, dummy, 3000u)) {
                        const std::wstring pkg_w = ascii_to_wide(action.package_name);
                        const std::array<std::wstring_view, 7> fallback_args = {
                            L"shell", L"monkey", L"-p", pkg_w,
                            L"-c", L"android.intent.category.LAUNCHER", L"1",
                        };
                        (void)run_adb_device_capture(fallback_args, dummy, 4000u);
                    }
                    {
                        std::lock_guard lock(work_mu_);
                        hinted_resumed_pkg_ = action.package_name;
                        schedule_refresh_locked(std::chrono::milliseconds(150));
                    }
                }
            } else if (action.kind == ActionKind::Close) {
                if (action.task_id > 0 && is_valid_android_package_name(action.package_name)) {
                    const std::wstring tid_w = std::to_wstring(action.task_id);
                    const std::array<std::wstring_view, 6> rm_args = {
                        L"shell", L"cmd", L"activity", L"stack", L"remove", tid_w,
                    };
                    (void)run_adb_device_capture(rm_args, dummy, 3000u);
                    const std::wstring pkg_w = ascii_to_wide(action.package_name);
                    const std::array<std::wstring_view, 5> stop_args = {
                        L"shell", L"cmd", L"activity", L"force-stop", pkg_w,
                    };
                    (void)run_adb_device_capture(stop_args, dummy, 3000u);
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
    // Disconnect before retry after any failed/offline probe and widen the virgin-boot window (#20).
    constexpr int kMaxConnectAttempts = 90;
    bool connected = false;
    bool needs_disconnect = false;
    for (int attempt = 0; attempt < kMaxConnectAttempts && !stopping_.load(std::memory_order_acquire); ++attempt) {
        if (needs_disconnect) {
            std::string disc_out;
            const std::array<std::wstring_view, 2> disc_args{L"disconnect", serial_};
            (void)run_adb_server_capture(disc_args, disc_out, 2000u);
        }
        std::string out;
        const std::array<std::wstring_view, 2> conn_args{L"connect", serial_};
        if (run_adb_server_capture(conn_args, out, 3000u) &&
            out.find("offline") == std::string::npos) {
            std::string boot_chk;
            static constexpr std::array<std::wstring_view, 3> kBootArgs{
                L"shell", L"getprop", L"sys.boot_completed"};
            if (run_adb_device_capture(kBootArgs, boot_chk, 2500u) &&
                trim_sv(boot_chk) == "1") {
                connected = true;
                break;
            }
        }
        needs_disconnect = true;
        std::unique_lock lock(work_mu_);
        work_cv_.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
            return stopping_.load(std::memory_order_acquire);
        });
    }
    if (!connected || stopping_.load(std::memory_order_acquire) || active_supervisor_ == nullptr) {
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

    static constexpr std::array<std::wstring_view, 11> kLogcatArgs = {
        L"shell", L"logcat", L"-b", L"events", L"-T", L"1", L"-s",
        L"wm_set_resumed_activity:I", L"wm_task_removed:I", L"wm_task_created:I",
        L"wm_task_moved:I",
    };
    auto cmd_res = build_private_adb_cmdline(
        active_supervisor_->adb_exe(),
        active_supervisor_->server_port(),
        adb_port_,
        kLogcatArgs);
    if (!cmd_res.has_value()) {
        CloseHandle(wr);
        CloseHandle(rd);
        return;
    }
    std::array<HANDLE, 1> inherit_list{wr};
    ScopedProcAttrList attr_list;
    if (!attr_list.init(inherit_list)) {
        CloseHandle(wr);
        CloseHandle(rd);
        return;
    }

    std::vector<wchar_t> cmd_buf(cmd_res->begin(), cmd_res->end());
    cmd_buf.push_back(L'\0');
    std::vector<wchar_t> env_buf = active_supervisor_->child_env_block();

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.StartupInfo.hStdInput = INVALID_HANDLE_VALUE;
    si.lpAttributeList = attr_list.list;

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        active_supervisor_->adb_exe().c_str(),
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
        env_buf.data(),
        nullptr,
        reinterpret_cast<STARTUPINFOW*>(&si),
        &pi);
    CloseHandle(wr);
    if (ok == FALSE) {
        CloseHandle(rd);
        return;
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    bool assigned = false;
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) != FALSE) {
            assigned = (AssignProcessToJobObject(job, pi.hProcess) != FALSE);
        }
    }
    if (!assigned || ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        (void)TerminateProcess(pi.hProcess, 0u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job != nullptr) {
            CloseHandle(job);
        }
        CloseHandle(rd);
        return;
    }
    CloseHandle(pi.hThread);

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

    CloseHandle(rd);
    event_stream_alive_.store(false, std::memory_order_release);
    terminate_logcat_child();
}

} // namespace qiv::app

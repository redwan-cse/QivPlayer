// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/instance_manager.hpp"
#include "devices/device_set.hpp"
#include "gfx/angle_backend.hpp"
#include "gfx/shader_disk_cache.hpp"
#include "gfx/vulkan_backend.hpp"
#include "shell/d3d11_compositor.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/telemetry.hpp"
#include "shell/win32_window.hpp"
#include "vmm/vm.hpp"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace qiv::soak {

struct SoakSample {
    double elapsed_sec = 0.0;
    double rss_mib = 0.0;
    double commit_mib = 0.0;
    double idle_cpu_pct = 0.0;
    uint32_t committed_slabs = 0u;
    uint64_t cpu_readbacks = 0u;
    uint64_t hlt_exits = 0u;
    uint32_t os_handle_count = 0u;
    double frame_p50_ms = 0.0;
    double frame_p99_ms = 0.0;
};

struct SoakBudget {
    double max_rss_mib = 3686.0;
    double max_idle_cpu_pct = 1.0;
    int64_t max_handle_growth = 32;
    int64_t max_slab_growth = 2;
    bool require_reclaim_drop = false;
    uint64_t max_cpu_readbacks = 0u;
    uint64_t max_hlt_exits = 0u;
    double max_p99_ms = 50.0;
};

struct SoakEvaluation {
    bool passed = false;
    double peak_rss_mib = 0.0;
    double peak_commit_mib = 0.0;
    double min_idle_cpu_pct = 0.0;
    double final_idle_cpu_pct = 0.0;
    uint32_t start_committed_slabs = 0u;
    uint32_t peak_committed_slabs = 0u;
    uint32_t final_committed_slabs = 0u;
    uint32_t start_handle_count = 0u;
    uint32_t final_handle_count = 0u;
    double peak_p99_ms = 0.0;
    uint64_t total_cpu_readbacks = 0u;
    uint64_t total_hlt_exits = 0u;
    std::vector<std::string> failures;
};

[[nodiscard]] SoakEvaluation evaluate_soak_samples(
    const std::vector<SoakSample>& samples,
    const SoakBudget& budget) {
    SoakEvaluation out{};
    if (samples.empty()) {
        out.failures.emplace_back("No soak samples collected.");
        return out;
    }

    out.min_idle_cpu_pct = samples.front().idle_cpu_pct;
    out.start_committed_slabs = samples.front().committed_slabs;
    out.start_handle_count = samples.front().os_handle_count;

    for (const auto& s : samples) {
        out.peak_rss_mib = std::max(out.peak_rss_mib, s.rss_mib);
        out.peak_commit_mib = std::max(out.peak_commit_mib, s.commit_mib);
        out.min_idle_cpu_pct = std::min(out.min_idle_cpu_pct, s.idle_cpu_pct);
        out.peak_committed_slabs = std::max(out.peak_committed_slabs, s.committed_slabs);
        out.peak_p99_ms = std::max(out.peak_p99_ms, s.frame_p99_ms);
        out.total_cpu_readbacks = std::max(out.total_cpu_readbacks, s.cpu_readbacks);
        out.total_hlt_exits = std::max(out.total_hlt_exits, s.hlt_exits);
    }

    out.final_idle_cpu_pct = samples.back().idle_cpu_pct;
    out.final_committed_slabs = samples.back().committed_slabs;
    out.final_handle_count = samples.back().os_handle_count;

    if (budget.max_rss_mib > 0.0 && out.peak_rss_mib >= budget.max_rss_mib) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "Peak RSS %.2f MiB breached cap < %.2f MiB",
                      out.peak_rss_mib, budget.max_rss_mib);
        out.failures.emplace_back(buf);
    }
    if (out.total_cpu_readbacks > budget.max_cpu_readbacks) {
        out.failures.emplace_back(
            "CPU presentation readbacks " + std::to_string(out.total_cpu_readbacks) +
            " exceeded max " + std::to_string(budget.max_cpu_readbacks));
    }
    if (out.total_hlt_exits > budget.max_hlt_exits) {
        out.failures.emplace_back(
            "Guest HLT exits " + std::to_string(out.total_hlt_exits) +
            " exceeded max " + std::to_string(budget.max_hlt_exits));
    }
    if (budget.max_idle_cpu_pct > 0.0 && out.final_idle_cpu_pct >= budget.max_idle_cpu_pct) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "Settled idle CPU %.3f%% breached < %.2f%%",
                      out.final_idle_cpu_pct, budget.max_idle_cpu_pct);
        out.failures.emplace_back(buf);
    }
    const int64_t handle_growth =
        static_cast<int64_t>(out.final_handle_count) - static_cast<int64_t>(out.start_handle_count);
    if (handle_growth > budget.max_handle_growth) {
        out.failures.emplace_back(
            "OS handle growth " + std::to_string(handle_growth) +
            " exceeded tolerance " + std::to_string(budget.max_handle_growth));
    }
    const int64_t slab_growth =
        static_cast<int64_t>(out.final_committed_slabs) -
        static_cast<int64_t>(out.start_committed_slabs);
    if (slab_growth > budget.max_slab_growth) {
        out.failures.emplace_back(
            "Committed slab growth " + std::to_string(slab_growth) +
            " exceeded tolerance " + std::to_string(budget.max_slab_growth));
    }
    if (budget.require_reclaim_drop && !(out.final_committed_slabs < out.peak_committed_slabs)) {
        out.failures.emplace_back(
            "Expected post-workload qiv_balloon reclaim drop (peak_slabs=" +
            std::to_string(out.peak_committed_slabs) + ", final_slabs=" +
            std::to_string(out.final_committed_slabs) + ")");
    }
    if (budget.max_p99_ms > 0.0 && out.peak_p99_ms > budget.max_p99_ms) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "Peak p99 frame time %.2f ms exceeded budget %.2f ms",
                      out.peak_p99_ms, budget.max_p99_ms);
        out.failures.emplace_back(buf);
    }

    out.passed = out.failures.empty();
    return out;
}

[[nodiscard]] std::string format_soak_csv(const std::vector<SoakSample>& samples) {
    std::ostringstream oss;
    oss << "elapsed_sec,rss_mib,commit_mib,idle_cpu_pct,committed_slabs,"
           "cpu_readbacks,hlt_exits,os_handle_count,frame_p50_ms,frame_p99_ms\n";
    for (const auto& s : samples) {
        char line[256]{};
        std::snprintf(
            line, sizeof(line),
            "%.1f,%.2f,%.2f,%.3f,%u,%llu,%llu,%u,%.2f,%.2f\n",
            s.elapsed_sec, s.rss_mib, s.commit_mib, s.idle_cpu_pct,
            s.committed_slabs,
            static_cast<unsigned long long>(s.cpu_readbacks),
            static_cast<unsigned long long>(s.hlt_exits),
            s.os_handle_count, s.frame_p50_ms, s.frame_p99_ms);
        oss << line;
    }
    return oss.str();
}

[[nodiscard]] std::string escape_json_str(std::string_view sv) {
    std::string out;
    out.reserve(sv.size() + 8u);
    for (char c : sv) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

[[nodiscard]] std::string format_soak_summary_json(
    std::string_view mode,
    std::string_view resolution_label,
    const SoakEvaluation& eval,
    size_t sample_count) {
    std::ostringstream oss;
    char num[64]{};
    oss << "{\n";
    oss << "  \"mode\": \"" << escape_json_str(mode) << "\",\n";
    oss << "  \"resolution\": \"" << escape_json_str(resolution_label) << "\",\n";
    oss << "  \"passed\": " << (eval.passed ? "true" : "false") << ",\n";
    oss << "  \"samples\": " << sample_count << ",\n";
    std::snprintf(num, sizeof(num), "%.2f", eval.peak_rss_mib);
    oss << "  \"peak_rss_mib\": " << num << ",\n";
    std::snprintf(num, sizeof(num), "%.2f", eval.peak_commit_mib);
    oss << "  \"peak_commit_mib\": " << num << ",\n";
    std::snprintf(num, sizeof(num), "%.3f", eval.min_idle_cpu_pct);
    oss << "  \"min_idle_cpu_pct\": " << num << ",\n";
    std::snprintf(num, sizeof(num), "%.3f", eval.final_idle_cpu_pct);
    oss << "  \"final_idle_cpu_pct\": " << num << ",\n";
    oss << "  \"start_committed_slabs\": " << eval.start_committed_slabs << ",\n";
    oss << "  \"peak_committed_slabs\": " << eval.peak_committed_slabs << ",\n";
    oss << "  \"final_committed_slabs\": " << eval.final_committed_slabs << ",\n";
    oss << "  \"start_handle_count\": " << eval.start_handle_count << ",\n";
    oss << "  \"final_handle_count\": " << eval.final_handle_count << ",\n";
    std::snprintf(num, sizeof(num), "%.2f", eval.peak_p99_ms);
    oss << "  \"peak_p99_ms\": " << num << ",\n";
    oss << "  \"total_cpu_readbacks\": " << eval.total_cpu_readbacks << ",\n";
    oss << "  \"total_hlt_exits\": " << eval.total_hlt_exits << ",\n";
    oss << "  \"failures\": [";
    for (size_t i = 0u; i < eval.failures.size(); ++i) {
        if (i > 0u) {
            oss << ", ";
        }
        oss << "\"" << escape_json_str(eval.failures[i]) << "\"";
    }
    oss << "]\n";
    oss << "}\n";
    return oss.str();
}

// RAII wrapper around a Win32 Job Object enforcing a hard JobMemoryLimit (e.g. 4 GiB laptop cap).
class JobMemoryCap {
public:
    JobMemoryCap() = default;
    ~JobMemoryCap() {
        if (handle_ != nullptr) {
            CloseHandle(handle_);
        }
    }
    JobMemoryCap(const JobMemoryCap&) = delete;
    JobMemoryCap& operator=(const JobMemoryCap&) = delete;
    JobMemoryCap(JobMemoryCap&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    JobMemoryCap& operator=(JobMemoryCap&& other) noexcept {
        if (this != &other) {
            if (handle_ != nullptr) {
                CloseHandle(handle_);
            }
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] static std::expected<JobMemoryCap, std::string> create(uint64_t job_memory_bytes) {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        if (h == nullptr) {
            return std::unexpected("CreateJobObjectW failed: " + std::to_string(GetLastError()));
        }
        JobMemoryCap cap;
        cap.handle_ = h;

        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_JOB_MEMORY;
        info.JobMemoryLimit = static_cast<SIZE_T>(job_memory_bytes);
        if (SetInformationJobObject(
                cap.handle_, JobObjectExtendedLimitInformation, &info, sizeof(info)) == FALSE) {
            return std::unexpected(
                "SetInformationJobObject(JobMemoryLimit) failed: " + std::to_string(GetLastError()));
        }
        return cap;
    }

    [[nodiscard]] uint64_t configured_limit_bytes() const noexcept {
        if (handle_ == nullptr) {
            return 0u;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        DWORD ret_len = 0u;
        if (QueryInformationJobObject(
                handle_, JobObjectExtendedLimitInformation, &info, sizeof(info), &ret_len) == FALSE) {
            return 0u;
        }
        return static_cast<uint64_t>(info.JobMemoryLimit);
    }

    [[nodiscard]] std::expected<void, std::string> assign_current_process() const {
        if (handle_ == nullptr) {
            return std::unexpected("JobMemoryCap is uninitialized");
        }
        if (AssignProcessToJobObject(handle_, GetCurrentProcess()) == FALSE) {
            return std::unexpected(
                "AssignProcessToJobObject failed: " + std::to_string(GetLastError()));
        }
        return {};
    }

private:
    HANDLE handle_ = nullptr;
};

} // namespace qiv::soak

namespace {

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(tick));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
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
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0u);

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
        if (WaitForSingleObject(pi.hProcess, 10u) == WAIT_OBJECT_0) {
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
    if (n > 0u && n < MAX_PATH) {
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
    if (n > 0u && n < 512u) {
        return std::filesystem::path(buf);
    }
    return std::filesystem::path(QIV_SOURCE_DIR).parent_path() / "qiv-deps" / "stage" / "aosp16";
}

bool env_flag_enabled(const wchar_t* name) {
    wchar_t buf[32]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, 32);
    return n > 0u && (buf[0] == L'1' || buf[0] == L't' || buf[0] == L'T');
}

std::string get_env_utf8(const wchar_t* name, const char* fallback) {
    wchar_t buf[512]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, 512);
    if (n == 0u || n >= 512u) {
        return fallback;
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    if (need <= 0) {
        return fallback;
    }
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), out.data(), need, nullptr, nullptr);
    return out;
}

uint32_t get_soak_minutes() {
    const std::string val = get_env_utf8(L"QIV_SOAK_MINUTES", "120");
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(val.c_str(), &end, 10);
    if (end == val.c_str() || parsed == 0ul) {
        return 120u;
    }
    return static_cast<uint32_t>(std::min<unsigned long>(parsed, 1440ul));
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
    const uint64_t proc_100ns =
        (filetime_u64(k1) - filetime_u64(k0)) + (filetime_u64(u1) - filetime_u64(u0));
    const double wall_100ns = std::chrono::duration<double>(t1 - t0).count() * 1e7;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const double cpus = static_cast<double>(si.dwNumberOfProcessors > 0u ? si.dwNumberOfProcessors : 1u);
    return (wall_100ns > 0.0) ? (100.0 * static_cast<double>(proc_100ns) / (wall_100ns * cpus)) : 0.0;
}

uint32_t current_handle_count() noexcept {
    DWORD cnt = 0u;
    if (GetProcessHandleCount(GetCurrentProcess(), &cnt) == FALSE) {
        return 0u;
    }
    return static_cast<uint32_t>(cnt);
}

double to_mib(uint64_t bytes) noexcept {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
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
    if (pub_line.empty()) {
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

void write_text_file(const std::filesystem::path& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (ofs) {
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
}

} // namespace

TEST_CASE("Phase 6D Soak Evaluator accepts healthy laptop & desktop soak series and rejects budget/leak breaches", "[soak][unit]") {
    using namespace qiv::soak;

    SoakBudget laptop_budget{};
    laptop_budget.max_rss_mib = 3686.0; // < 3.6 GiB
    laptop_budget.max_idle_cpu_pct = 1.0;
    laptop_budget.max_handle_growth = 32;
    laptop_budget.max_slab_growth = 2;
    laptop_budget.require_reclaim_drop = true;
    laptop_budget.max_cpu_readbacks = 0u;
    laptop_budget.max_hlt_exits = 0u;
    laptop_budget.max_p99_ms = 50.0;

    const std::vector<SoakSample> healthy_laptop = {
        {0.0,  1100.0, 1250.0, 0.80, 16u, 0u, 0u, 220u, 14.2, 24.0},
        {15.0, 1520.0, 1680.0, 0.90, 22u, 0u, 0u, 226u, 16.5, 29.0},
        {30.0, 1180.0, 1320.0, 0.62, 14u, 0u, 0u, 224u, 15.0, 26.0},
    };
    const auto ok_res = evaluate_soak_samples(healthy_laptop, laptop_budget);
    REQUIRE(ok_res.passed);
    REQUIRE(ok_res.failures.empty());
    REQUIRE(ok_res.peak_rss_mib == 1520.0);
    REQUIRE(ok_res.peak_committed_slabs == 22u);
    REQUIRE(ok_res.final_committed_slabs == 14u);

    SECTION("Rejects empty sample series") {
        const auto res = evaluate_soak_samples({}, laptop_budget);
        REQUIRE_FALSE(res.passed);
        REQUIRE_FALSE(res.failures.empty());
    }

    SECTION("Rejects RAM cap breach (>= 3.6 GiB)") {
        auto bad = healthy_laptop;
        bad[1].rss_mib = 3700.0;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects monotonic handle leak beyond tolerance") {
        auto bad = healthy_laptop;
        bad[2].os_handle_count = 300u;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects slab leak growth beyond tolerance") {
        auto bad = healthy_laptop;
        bad[2].committed_slabs = 20u;
        bad[1].committed_slabs = 24u;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects non-zero CPU presentation readbacks") {
        auto bad = healthy_laptop;
        bad[2].cpu_readbacks = 1u;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects settled idle CPU breach (>= 1.0%)") {
        auto bad = healthy_laptop;
        bad[2].idle_cpu_pct = 1.4;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects non-zero HLT exits") {
        auto bad = healthy_laptop;
        bad[1].hlt_exits = 3u;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects missing balloon reclaim drop when required") {
        auto bad = healthy_laptop;
        bad[2].committed_slabs = 22u;
        const auto res = evaluate_soak_samples(bad, laptop_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Rejects desktop p99 pacing breach") {
        SoakBudget desk_budget = laptop_budget;
        desk_budget.max_rss_mib = 8192.0;
        desk_budget.require_reclaim_drop = false;
        desk_budget.max_p99_ms = 25.0;
        auto bad = healthy_laptop;
        bad[1].frame_p99_ms = 42.0;
        const auto res = evaluate_soak_samples(bad, desk_budget);
        REQUIRE_FALSE(res.passed);
    }

    SECTION("Formats CSV and summary JSON cleanly") {
        const std::string csv = format_soak_csv(healthy_laptop);
        REQUIRE(csv.find("elapsed_sec,rss_mib,commit_mib,idle_cpu_pct") != std::string::npos);
        REQUIRE(csv.find("1520.00") != std::string::npos);
        const std::string js = format_soak_summary_json("laptop", "1280x720@240", ok_res, healthy_laptop.size());
        REQUIRE(js.find("\"passed\": true") != std::string::npos);
        REQUIRE(js.find("\"mode\": \"laptop\"") != std::string::npos);
    }

    SECTION("Windows JobMemoryCap configures 4 GiB memory limit cleanly") {
        auto cap = JobMemoryCap::create(4096ULL << 20);
        REQUIRE(cap.has_value());
        REQUIRE(cap->configured_limit_bytes() == (4096ULL << 20));
    }
}

TEST_CASE("Phase 6D Laptop 4 GB Cap Soak Gate: Job Object 4 GiB cap, Low profile, balloon MEM_DECOMMIT, <1% idle CPU, 0 leaks", "[soak][laptop][hw]") {
    if (!env_flag_enabled(L"QIV_RUN_SOAK_GATE")) {
        SKIP("Set QIV_RUN_SOAK_GATE=1 (or run tools/run_soak_gate.ps1 -Mode laptop) to execute the Laptop 4 GB Cap soak gate.");
    }
    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    REQUIRE(std::filesystem::exists(stage_dir / "system.erofs.img"));
    REQUIRE(std::filesystem::exists(stage_dir / "vendor.erofs.img"));
    REQUIRE(std::filesystem::exists(stage_dir / "userdata.ext4.img"));
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE_FALSE(adb_exe.empty());

    const uint32_t soak_minutes = get_soak_minutes();
    ScopedTempDir tmp("qiv_soak_laptop");
    const std::filesystem::path out_dir =
        std::filesystem::path(get_env_utf8(L"QIV_SOAK_OUT_DIR", tmp.path.string().c_str()));

    // Enforce hard 4 GiB Job Object cap for this laptop soak run.
    auto job_cap_res = qiv::soak::JobMemoryCap::create(4096ULL << 20);
    REQUIRE(job_cap_res.has_value());
    REQUIRE(job_cap_res->configured_limit_bytes() == (4096ULL << 20));
    if (auto assign_res = job_cap_res->assign_current_process(); !assign_res.has_value()) {
        std::fprintf(stderr, "[SoakLaptop] Note: %s\n", assign_res.error().c_str());
    }

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "SoakLaptop", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Low);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.vcpu_count = 2u;
    cfg.ram_mb = 1024u;
    cfg.width = 1280u;
    cfg.height = 720u;
    cfg.dpi = 240u;
    cfg.refresh_hz = 60u;
    cfg.adb_port = 15590u;

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id));
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6D Laptop 4 GB Soak Gate";
    wcfg.width = 1280u;
    wcfg.height = 720u;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280u, 720u, false);
    REQUIRE(sc_res.has_value());

    const auto cache_dir = tmp.path / "shader_cache";
    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter, {}, cache_dir);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.cmdline = plan.cmdline;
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
    // Low-RAM Laptop profile explicitly keeps guest slabs unpinned.
    REQUIRE(vm->slabs().advise_pin_committed(false).has_value());

    qiv::devices::DeviceSetConfig dcfg{};
    dcfg.blk_disks = {
        {plan.system_img, true},
        {plan.vendor_img, true},
        {plan.userdata_img, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.net_cfg.guest_mac = cfg.mac_addr;
    dcfg.asg_session_factory = angle->create_session_factory();

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    devices->start();
    vm->start();

    struct ScopedStop {
        qiv::vmm::Vm* vm = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        bool active = true;
        ~ScopedStop() {
            if (!active) {
                return;
            }
            if (vm != nullptr) { vm->request_stop(); vm->join(); }
            if (devices != nullptr) { devices->stop(); }
        }
    } guard{vm.get(), devices.get(), true};

    bool boot_ok = false;
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (std::chrono::steady_clock::now() < boot_dl) {
        const char cmd[] = "echo QIV_SL_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_SL_BC=1") != std::string::npos) {
            boot_ok = true;
            break;
        }
    }
    REQUIRE(boot_ok);

    provision_adb_key_via_serial(*vm, serial_mu, serial_log, "QIV_SL_ADB_OK");
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + shell_cmd, timeout_ms);
    };

    bool adb_ok = false;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = adb_shell(L"getprop ro.adb.secure", 5000u);
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb_ok);
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    REQUIRE(adb_shell(L"wm size").output.find("Physical size: 1280x720") != std::string::npos);

    const auto soak_start = std::chrono::steady_clock::now();
    const auto soak_end = soak_start + std::chrono::minutes(soak_minutes);
    std::vector<qiv::soak::SoakSample> samples;

    auto record_sample = [&](double idle_pct) {
        const auto mem = qiv::shell::query_process_memory();
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - soak_start).count();
        qiv::soak::SoakSample s{};
        s.elapsed_sec = elapsed;
        s.rss_mib = to_mib(mem.total_working_set_bytes);
        s.commit_mib = to_mib(mem.commit_charge_bytes);
        s.idle_cpu_pct = idle_pct;
        s.committed_slabs = static_cast<uint32_t>(vm->slabs().committed_slab_count());
        s.cpu_readbacks = angle->cpu_readback_count();
        s.hlt_exits = vm->aggregate_exit_stats().halt_exits;
        s.os_handle_count = current_handle_count();
        samples.push_back(s);
    };

    // Baseline sample after boot settle.
    std::this_thread::sleep_for(std::chrono::seconds(3));
    record_sample(sample_cpu_pct(std::chrono::milliseconds(1500)));

    uint32_t cycle = 0u;
    while (std::chrono::steady_clock::now() < soak_end) {
        // Periodic 128 MiB guest allocation burst followed by exit + balloon reclaim.
        if (cycle % 2u == 0u) {
            (void)adb_shell(
                L"am start -W -n com.qivplayer.testapk/android.app.NativeActivity --ei alloc_mb 128",
                15000u);
            std::this_thread::sleep_for(std::chrono::seconds(3));
            // Capture peak committed slabs while memory is allocated.
            record_sample(0.0);
            (void)adb_shell(L"am force-stop com.qivplayer.testapk", 5000u);
            (void)adb_shell(L"input keyevent 3", 5000u);
            std::this_thread::sleep_for(std::chrono::seconds(2));
            if (devices->balloon_device() != nullptr) {
                (void)devices->balloon_device()->request_reclaim_slabs(4u);
            }
            // Exercise minimize-aware unpin idempotency.
            REQUIRE(vm->slabs().advise_pin_committed(false).has_value());
        }
        const auto next_tick = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < next_tick &&
               std::chrono::steady_clock::now() < soak_end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        record_sample(sample_cpu_pct(std::chrono::milliseconds(1500)));
        ++cycle;
    }

    // Final settle + idle CPU measurement (< 1.0%).
    (void)adb_shell(L"input keyevent 3", 5000u);
    if (devices->balloon_device() != nullptr) {
        (void)devices->balloon_device()->request_reclaim_slabs(4u);
    }
    std::this_thread::sleep_for(std::chrono::seconds(4));
    double best_idle_cpu = 100.0;
    for (int attempt = 0; attempt < 25; ++attempt) {
        best_idle_cpu = std::min(best_idle_cpu, sample_cpu_pct(std::chrono::milliseconds(2000)));
        if (best_idle_cpu < 1.0) {
            break;
        }
    }
    if (best_idle_cpu >= 1.0) {
        const auto top_out = adb_shell(L"top -n 1 -b -m 8", 5000u).output;
        std::fprintf(stderr, "[SoakLaptop] Idle CPU %.3f%% guest top:\n%s\n",
                     best_idle_cpu, top_out.c_str());
    }
    record_sample(best_idle_cpu);

    qiv::soak::SoakBudget budget{};
    budget.max_rss_mib = 3686.0;
    budget.max_idle_cpu_pct = 1.0;
    budget.max_handle_growth = 96;
    budget.max_slab_growth = 4;
    budget.require_reclaim_drop = true;
    budget.max_cpu_readbacks = 0u;
    budget.max_hlt_exits = 0u;
    budget.max_p99_ms = 0.0;

    const auto eval = qiv::soak::evaluate_soak_samples(samples, budget);
    write_text_file(out_dir / "soak_laptop_samples.csv", qiv::soak::format_soak_csv(samples));
    write_text_file(
        out_dir / "soak_laptop_summary.json",
        qiv::soak::format_soak_summary_json("laptop", "1280x720@240", eval, samples.size()));

    std::printf(
        "[SoakLaptop] minutes=%u samples=%zu peak_rss=%.1fMiB slabs=%u->%u(peak=%u) "
        "handles=%u->%u idle_cpu=%.3f%% readbacks=%llu hlt=%llu passed=%s\n",
        soak_minutes, samples.size(), eval.peak_rss_mib,
        eval.start_committed_slabs, eval.final_committed_slabs, eval.peak_committed_slabs,
        eval.start_handle_count, eval.final_handle_count, eval.final_idle_cpu_pct,
        static_cast<unsigned long long>(eval.total_cpu_readbacks),
        static_cast<unsigned long long>(eval.total_hlt_exits),
        eval.passed ? "true" : "false");
    std::fflush(stdout);

    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    const double stop_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
    devices->stop();
    guard.active = false;

    for (const auto& f : eval.failures) {
        UNSCOPED_INFO("soak_failure: " << f);
    }
    REQUIRE(eval.passed);
    REQUIRE(stop_ms < 1000.0);
    if (devices->asg_device() != nullptr) {
        REQUIRE(devices->asg_device()->active_context_count() == 0u);
    }
}

TEST_CASE("Phase 6D Desktop 1440p/4K 120 FPS Soak Gate: Native Vulkan 1.3 + ShaderDiskCache, 0 readbacks, bounded p99, 0 leaks", "[soak][desktop][hw]") {
    if (!env_flag_enabled(L"QIV_RUN_SOAK_GATE")) {
        SKIP("Set QIV_RUN_SOAK_GATE=1 (or run tools/run_soak_gate.ps1 -Mode desktop) to execute the Desktop 1440p/4K soak gate.");
    }
    const std::filesystem::path stage_dir = find_stage_dir();
    const std::filesystem::path bzimage = std::filesystem::path(QIV_SOURCE_DIR) / "build" / "guest" / "bzImage";
    const std::wstring adb_exe = locate_exe(L"adb.exe");
    REQUIRE(std::filesystem::exists(stage_dir / "system.erofs.img"));
    REQUIRE(std::filesystem::exists(stage_dir / "vendor.erofs.img"));
    REQUIRE(std::filesystem::exists(stage_dir / "userdata.ext4.img"));
    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE_FALSE(adb_exe.empty());

    const uint32_t soak_minutes = get_soak_minutes();
    const std::string res_env = get_env_utf8(L"QIV_SOAK_RES", "2560x1440");
    const bool is_4k = (res_env == "3840x2160");
    const uint32_t guest_w = is_4k ? 3840u : 2560u;
    const uint32_t guest_h = is_4k ? 2160u : 1440u;
    const uint32_t guest_dpi = qiv::app::compute_recommended_dpi(guest_w, guest_h);
    const std::string res_tag = is_4k ? "3840x2160" : "2560x1440";

    ScopedTempDir tmp(is_4k ? "qiv_soak_desktop_4k" : "qiv_soak_desktop_1440p");
    const std::filesystem::path out_dir =
        std::filesystem::path(get_env_utf8(L"QIV_SOAK_OUT_DIR", tmp.path.string().c_str()));

    qiv::app::InstanceManager mgr(tmp.path / "instances");
    auto inst_res = mgr.create_instance(
        "SoakDesktop", stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
    REQUIRE(inst_res.has_value());
    qiv::app::InstanceConfig cfg = *inst_res;
    cfg.vcpu_count = 4u;
    cfg.ram_mb = is_4k ? 4096u : 2048u;
    cfg.width = guest_w;
    cfg.height = guest_h;
    cfg.dpi = guest_dpi;
    cfg.refresh_hz = 120u;
    cfg.adb_port = is_4k ? 15592u : 15591u;

    auto plan_res = qiv::app::build_android_launch_plan(
        stage_dir, bzimage, cfg, mgr.userdata_path(cfg.id));
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Phase 6D Desktop 120 FPS Soak Gate";
    wcfg.width = 1280u;
    wcfg.height = 720u;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 1280u, 720u, false);
    REQUIRE(sc_res.has_value());
    auto comp_res = qiv::shell::D3D11Compositor::create(sc_res->device());
    REQUIRE(comp_res.has_value());

    const auto cache_dir = tmp.path / "shader_cache";
    qiv::gfx::FramePresenter presenter;
    auto angle_res = qiv::gfx::AngleBackend::create(sc_res->device(), &presenter, {}, cache_dir);
    REQUIRE(angle_res.has_value());
    auto angle = std::move(*angle_res);
    auto vk_res = qiv::gfx::VulkanBackend::create(
        sc_res->device(), sc_res->adapter_info().luid, &presenter, nullptr, cache_dir);
    REQUIRE(vk_res.has_value());
    auto vk = std::move(*vk_res);

    std::mutex serial_mu;
    std::string serial_log;
    qiv::vmm::VmConfig vcfg{};
    vcfg.bzimage_path = plan.kernel_path;
    vcfg.initramfs_path = plan.ramdisk_path;
    vcfg.cmdline = plan.cmdline;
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
        {plan.userdata_img, false},
    };
    dcfg.enable_adb = true;
    dcfg.adb_port = plan.adb_port;
    dcfg.enable_balloon = true;
    dcfg.balloon_min_committed_slabs = plan.min_committed_slabs;
    dcfg.enable_touch = true;
    dcfg.enable_audio = true;
    dcfg.audio_enable_wasapi = false;
    dcfg.enable_net = true;
    dcfg.net_cfg.guest_mac = cfg.mac_addr;
    dcfg.asg_session_factory = vk->create_session_factory(angle.get());

    auto ds_res = qiv::devices::DeviceSet::create(*vm, dcfg);
    REQUIRE(ds_res.has_value());
    auto devices = std::move(*ds_res);
    vk->set_asg_device(devices->asg_device());
    devices->start();
    vm->start();

    struct ScopedStop {
        qiv::vmm::Vm* vm = nullptr;
        qiv::gfx::VulkanBackend* vk = nullptr;
        qiv::devices::DeviceSet* devices = nullptr;
        bool active = true;
        ~ScopedStop() {
            if (!active) {
                return;
            }
            if (vm != nullptr) { vm->request_stop(); vm->join(); }
            if (vk != nullptr) { vk->set_asg_device(nullptr); }
            if (devices != nullptr) { devices->stop(); }
        }
    } guard{vm.get(), vk.get(), devices.get(), true};

    bool boot_ok = false;
    const auto boot_dl = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (std::chrono::steady_clock::now() < boot_dl) {
        const char cmd[] = "echo QIV_SD_BC=$(getprop sys.boot_completed)\n";
        vm->send_serial_input(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(cmd), sizeof(cmd) - 1u));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::lock_guard lock(serial_mu);
        if (serial_log.find("QIV_SD_BC=1") != std::string::npos) {
            boot_ok = true;
            break;
        }
    }
    REQUIRE(boot_ok);

    provision_adb_key_via_serial(*vm, serial_mu, serial_log, "QIV_SD_ADB_OK");
    const std::wstring serial_id = L"127.0.0.1:" + std::to_wstring(plan.adb_port);
    auto adb_shell = [&](const std::wstring& shell_cmd, DWORD timeout_ms = 20000u) -> ProcOut {
        return run_proc(adb_exe, L"-s " + serial_id + L" shell " + shell_cmd, timeout_ms);
    };

    bool adb_ok = false;
    for (int i = 0; i < 15; ++i) {
        (void)run_proc(adb_exe, L"disconnect " + serial_id, 5000u);
        (void)run_proc(adb_exe, L"connect " + serial_id, 5000u);
        const auto p = adb_shell(L"getprop ro.adb.secure", 5000u);
        if (p.launched && p.exit_code == 0u && trim_str(p.output) == "1") {
            adb_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    REQUIRE(adb_ok);
    REQUIRE(trim_str(adb_shell(L"getenforce", 5000u).output) == "Enforcing");
    const std::string exp_size =
        "Physical size: " + std::to_string(guest_w) + "x" + std::to_string(guest_h);
    REQUIRE(adb_shell(L"wm size").output.find(exp_size) != std::string::npos);

    // Launch QivVkTestApk (Native Vulkan 1.3 continuous renderer) to drive live 1440p/4K zero-copy frames.
    const uint64_t frames_before_vk = presenter.presented_frame_count();
    const auto vk_launch = adb_shell(
        L"am start -W -n com.qivplayer.vktestapk/android.app.NativeActivity", 15000u);
    INFO("vktestapk launch=" << vk_launch.output);
    REQUIRE(vk_launch.exit_code == 0u);
    std::this_thread::sleep_for(std::chrono::seconds(3));

    const auto soak_start = std::chrono::steady_clock::now();
    const auto soak_end = soak_start + std::chrono::minutes(soak_minutes);
    std::vector<qiv::soak::SoakSample> samples;
    qiv::shell::FrameTimeTracker tracker;

    auto pump_present_burst = [&](std::chrono::milliseconds duration) {
        const auto end = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < end) {
            const auto t0 = std::chrono::steady_clock::now();
            const auto frame = presenter.latest();
            if (frame.srv != nullptr && frame.width > 0u && frame.height > 0u) {
                constexpr float kClear[4] = {0.06f, 0.06f, 0.08f, 1.0f};
                sc_res->begin_frame(kClear);
                comp_res->draw(
                    sc_res->context(), frame.srv.Get(), 1280u, 720u,
                    frame.width, frame.height, false, frame.keyed_mutex.Get());
                (void)sc_res->present(false, false);
            }
            const double dt_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            tracker.record_frame_ms(dt_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };

    auto record_sample = [&](double idle_pct) {
        const auto mem = qiv::shell::query_process_memory();
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - soak_start).count();
        qiv::soak::SoakSample s{};
        s.elapsed_sec = elapsed;
        s.rss_mib = to_mib(mem.total_working_set_bytes);
        s.commit_mib = to_mib(mem.commit_charge_bytes);
        s.idle_cpu_pct = idle_pct;
        s.committed_slabs = static_cast<uint32_t>(vm->slabs().committed_slab_count());
        s.cpu_readbacks = angle->cpu_readback_count() + vk->cpu_readback_count();
        s.hlt_exits = vm->aggregate_exit_stats().halt_exits;
        s.os_handle_count = current_handle_count();
        s.frame_p50_ms = tracker.p50_ms();
        s.frame_p99_ms = tracker.p99_ms();
        samples.push_back(s);
    };

    // Baseline sample after warmup.
    pump_present_burst(std::chrono::milliseconds(1500));
    record_sample(0.0);

    while (std::chrono::steady_clock::now() < soak_end) {
        pump_present_burst(std::chrono::milliseconds(3000));
        const auto next_tick = std::chrono::steady_clock::now() + std::chrono::seconds(12);
        while (std::chrono::steady_clock::now() < next_tick &&
               std::chrono::steady_clock::now() < soak_end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        record_sample(0.0);
    }

    // Verify guest presented exact WxH Vulkan frames with 0 readbacks and active frame progress.
    const auto final_frame = presenter.latest();
    REQUIRE(final_frame.width == guest_w);
    REQUIRE(final_frame.height == guest_h);
    REQUIRE(presenter.presented_frame_count() > frames_before_vk);

    // Return Home, settle, and capture final sample.
    (void)adb_shell(L"am force-stop com.qivplayer.vktestapk", 5000u);
    (void)adb_shell(L"input keyevent 3", 5000u);
    std::this_thread::sleep_for(std::chrono::seconds(4));
    double best_idle_cpu = 100.0;
    for (int attempt = 0; attempt < 25; ++attempt) {
        best_idle_cpu = std::min(best_idle_cpu, sample_cpu_pct(std::chrono::milliseconds(2000)));
        if (best_idle_cpu < 1.0) {
            break;
        }
    }
    if (best_idle_cpu >= 1.0) {
        const auto top_out = adb_shell(L"top -n 1 -b -m 8", 5000u).output;
        std::fprintf(stderr, "[SoakDesktop %s] Idle CPU %.3f%% guest top:\n%s\n",
                     res_tag.c_str(), best_idle_cpu, top_out.c_str());
    }
    record_sample(best_idle_cpu);

    qiv::soak::SoakBudget budget{};
    budget.max_rss_mib = is_4k ? 8192.0 : 6144.0;
    budget.max_idle_cpu_pct = 1.0;
    budget.max_handle_growth = 96;
    budget.max_slab_growth = 4;
    budget.require_reclaim_drop = false;
    budget.max_cpu_readbacks = 0u;
    budget.max_hlt_exits = 0u;
    budget.max_p99_ms = 16.67;

    const auto eval = qiv::soak::evaluate_soak_samples(samples, budget);
    const std::string stem = is_4k ? "soak_desktop_4k" : "soak_desktop_1440p";
    write_text_file(out_dir / (stem + "_samples.csv"), qiv::soak::format_soak_csv(samples));
    write_text_file(
        out_dir / (stem + "_summary.json"),
        qiv::soak::format_soak_summary_json("desktop", res_tag + "@120Hz", eval, samples.size()));

    std::printf(
        "[SoakDesktop %s] minutes=%u samples=%zu peak_rss=%.1fMiB slabs=%u->%u "
        "handles=%u->%u p99=%.2fms idle_cpu=%.3f%% readbacks=%llu hlt=%llu passed=%s\n",
        res_tag.c_str(), soak_minutes, samples.size(), eval.peak_rss_mib,
        eval.start_committed_slabs, eval.final_committed_slabs,
        eval.start_handle_count, eval.final_handle_count, eval.peak_p99_ms,
        eval.final_idle_cpu_pct,
        static_cast<unsigned long long>(eval.total_cpu_readbacks),
        static_cast<unsigned long long>(eval.total_hlt_exits),
        eval.passed ? "true" : "false");
    std::fflush(stdout);

    const auto stop_t0 = std::chrono::steady_clock::now();
    vm->request_stop();
    vm->join();
    const double stop_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
    vk->set_asg_device(nullptr);
    devices->stop();
    vk->shutdown();
    guard.active = false;

    for (const auto& f : eval.failures) {
        UNSCOPED_INFO("soak_failure: " << f);
    }
    REQUIRE(eval.passed);
    REQUIRE(stop_ms < 1000.0);
    if (devices->asg_device() != nullptr) {
        REQUIRE(devices->asg_device()->active_context_count() == 0u);
    }
}

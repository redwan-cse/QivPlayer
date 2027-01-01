// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/app_tab_bridge.hpp"
#include "app/private_adb_supervisor.hpp"
#include "devices/device_set.hpp"
#include "vmm/vm.hpp"

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

uint64_t filetime_to_100ns(const FILETIME& ft) noexcept {
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return ui.QuadPart;
}

uint64_t query_process_cpu_100ns() noexcept {
    FILETIME create{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user)) {
        return 0;
    }
    return filetime_to_100ns(kernel) + filetime_to_100ns(user);
}

std::string to_wsl_path(const std::filesystem::path& win_path) {
    const std::string s = std::filesystem::absolute(win_path).string();
    if (s.size() >= 2 && s[1] == ':') {
        char drive = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
        std::string rest = s.substr(2);
        std::replace(rest.begin(), rest.end(), '\\', '/');
        return std::string("/mnt/") + drive + rest;
    }
    std::string out = s;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

struct ProcessResult {
    bool launched = false;
    bool timed_out = false;
    DWORD exit_code = 1;
    std::string output;
};

bool run_detached_no_inherit(const std::wstring& cmdline, uint32_t timeout_ms) {
    std::wstring mutable_cmd = cmdline;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    const DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 1;
    if (wait == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return wait == WAIT_OBJECT_0 && code == 0;
}

ProcessResult run_process_capture(const std::wstring& cmdline, uint32_t timeout_ms) {
    ProcessResult res{};

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        return res;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = INVALID_HANDLE_VALUE;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;

    std::wstring mutable_cmd = cmdline;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        return res;
    }
    CloseHandle(write_pipe);
    res.launched = true;

    std::string captured;
    auto drain_pipe = [&]() {
        DWORD avail = 0u;
        while (PeekNamedPipe(read_pipe, nullptr, 0u, nullptr, &avail, nullptr) && avail > 0u) {
            char buf[4096]{};
            DWORD got = 0u;
            const DWORD want = std::min<DWORD>(avail, static_cast<DWORD>(sizeof(buf)));
            if (!ReadFile(read_pipe, buf, want, &got, nullptr) || got == 0u) {
                break;
            }
            captured.append(buf, got);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        drain_pipe();
        const DWORD wait = WaitForSingleObject(pi.hProcess, 10u);
        if (wait == WAIT_OBJECT_0) {
            GetExitCodeProcess(pi.hProcess, &res.exit_code);
            drain_pipe();
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            res.timed_out = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            drain_pipe();
            break;
        }
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(read_pipe);
    res.output = std::move(captured);
    return res;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string generate_file_and_sha256(const std::filesystem::path& path, size_t total_bytes) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    REQUIRE(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0);
    REQUIRE(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());

    std::vector<uint8_t> chunk(1024u * 1024u);
    uint64_t x = 0x9E3779B97F4A7C15ULL;
    size_t written = 0;
    while (written < total_bytes) {
        const size_t n = std::min(chunk.size(), total_bytes - written);
        for (size_t i = 0; i + 8 <= n; i += 8) {
            x ^= x >> 12;
            x ^= x << 25;
            x ^= x >> 27;
            const uint64_t v = x * 0x2545F4914F6CDD1DULL;
            std::memcpy(chunk.data() + i, &v, sizeof(v));
        }
        out.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(n));
        REQUIRE(out.good());
        REQUIRE(BCryptHashData(hash, chunk.data(), static_cast<ULONG>(n), 0) == 0);
        written += n;
    }
    out.flush();
    out.close();

    std::array<uint8_t, 32> digest{};
    REQUIRE(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (uint8_t b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return hex;
}

struct LoopbackAudit {
    int loopback_listeners = 0;
    int non_loopback_listeners = 0;
    int ipv6_listeners = 0;
};

LoopbackAudit audit_tcp_port_listeners(uint16_t host_port) {
    LoopbackAudit audit{};
    ULONG buf_size = 0;
    (void)GetTcpTable2(nullptr, &buf_size, FALSE);
    if (buf_size > 0) {
        std::vector<uint8_t> buf(buf_size);
        auto* table = reinterpret_cast<PMIB_TCPTABLE2>(buf.data());
        if (GetTcpTable2(table, &buf_size, FALSE) == NO_ERROR) {
            const uint32_t loopback_nbo = htonl(INADDR_LOOPBACK);
            for (DWORD i = 0; i < table->dwNumEntries; ++i) {
                const auto& row = table->table[i];
                if (row.dwState != MIB_TCP_STATE_LISTEN) {
                    continue;
                }
                const uint16_t local_port = ntohs(static_cast<uint16_t>(row.dwLocalPort & 0xFFFFu));
                if (local_port != host_port) {
                    continue;
                }
                if (row.dwLocalAddr == loopback_nbo) {
                    ++audit.loopback_listeners;
                } else {
                    ++audit.non_loopback_listeners;
                }
            }
        }
    }

    ULONG buf6_size = 0;
    (void)GetTcp6Table2(nullptr, &buf6_size, FALSE);
    if (buf6_size > 0) {
        std::vector<uint8_t> buf6(buf6_size);
        auto* table6 = reinterpret_cast<PMIB_TCP6TABLE2>(buf6.data());
        if (GetTcp6Table2(table6, &buf6_size, FALSE) == NO_ERROR) {
            for (DWORD i = 0; i < table6->dwNumEntries; ++i) {
                const auto& row = table6->table[i];
                if (row.State != MIB_TCP_STATE_LISTEN) {
                    continue;
                }
                const uint16_t local_port = ntohs(static_cast<uint16_t>(row.dwLocalPort & 0xFFFFu));
                if (local_port == host_port) {
                    ++audit.ipv6_listeners;
                }
            }
        }
    }
    return audit;
}

std::string trim_whitespace(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == '\r' || s[start] == '\n' || s[start] == ' ' || s[start] == '\t')) {
        ++start;
    }
    return s.substr(start);
}

struct ScopedTempCleanup {
    std::filesystem::path dir;
    ~ScopedTempCleanup() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace

TEST_CASE("Phase 2 Gate: EROFS/ext4 block storage, 127.0.0.1:5555 ADB, 100 MiB push SHA-256, zero NIC, <1.0% idle CPU",
          "[vmm][devices][phase2][hw]") {
    const std::filesystem::path repo_root = QIV_SOURCE_DIR;
    const std::filesystem::path bzimage = repo_root / "build" / "guest" / "bzImage";
    const std::filesystem::path initramfs = repo_root / "build" / "guest" / "initramfs.cpio.gz";
    const std::filesystem::path mk_disks_script = repo_root / "guest" / "tests" / "mk_phase2_disks.sh";

    REQUIRE(std::filesystem::exists(bzimage));
    REQUIRE(std::filesystem::exists(initramfs));
    REQUIRE(std::filesystem::exists(mk_disks_script));

    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() /
        ("qiv_phase2_gate_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir);
    ScopedTempCleanup cleanup{temp_dir};

    // 1. Build real EROFS RO image + real 160 MiB sparse ext4 RW image in WSL2.
    {
        const std::string wsl_cmd =
            "wsl.exe -d Ubuntu -- bash " + to_wsl_path(mk_disks_script) + " " + to_wsl_path(temp_dir);
        const auto res = run_process_capture(utf8_to_wide(wsl_cmd), 60000);
        INFO("mk_phase2_disks output:\n" << res.output);
        REQUIRE(res.launched);
        REQUIRE_FALSE(res.timed_out);
        REQUIRE(res.exit_code == 0);
    }

    const std::filesystem::path erofs_img = temp_dir / "sys.erofs";
    const std::filesystem::path ext4_img = temp_dir / "data.ext4";
    const std::filesystem::path erofs_sha_file = temp_dir / "payload.sha256";
    REQUIRE(std::filesystem::exists(erofs_img));
    REQUIRE(std::filesystem::exists(ext4_img));
    REQUIRE(std::filesystem::exists(erofs_sha_file));

    std::string expected_erofs_sha;
    {
        std::ifstream f(erofs_sha_file);
        std::getline(f, expected_erofs_sha);
        expected_erofs_sha = trim_whitespace(expected_erofs_sha);
    }
    REQUIRE(expected_erofs_sha.size() == 64);

    // Stop any lingering global port-5037 adb.exe server so its built-in emulator-5554 scanner
    // does not hijack 127.0.0.1:5555 (QivAdbBridge S4.5 protects guest-authenticated clients),
    // then run all Phase 2 ADB traffic via an isolated PrivateAdbSupervisor (ADB_LOCAL_TRANSPORT_MAX_PORT=5554).
    const auto adb_exe = qiv::app::find_host_adb_executable();
    REQUIRE_FALSE(adb_exe.empty());
    (void)run_detached_no_inherit(L"\"" + adb_exe.wstring() + L"\" kill-server", 5000);

    qiv::app::PrivateAdbConfig adb_cfg{};
    adb_cfg.adb_exe = adb_exe;
    adb_cfg.key_home_dir = temp_dir / "adb_home";
    auto adb_sup_res = qiv::app::PrivateAdbSupervisor::create(std::move(adb_cfg));
    INFO((adb_sup_res.has_value() ? std::string("OK") : adb_sup_res.error()));
    REQUIRE(adb_sup_res.has_value());
    auto adb_sup = std::move(*adb_sup_res);
    struct SupervisorShutdownGuard {
        qiv::app::PrivateAdbSupervisor* sup = nullptr;
        ~SupervisorShutdownGuard() {
            if (sup != nullptr) {
                sup->shutdown();
            }
        }
    } adb_sup_guard{adb_sup.get()};

    // 2. Boot Vm + DeviceSet (qiv_blk0 EROFS RO, qiv_blk1 ext4 RW, qiv_adb on 127.0.0.1:5555).
    std::mutex serial_mu;
    std::condition_variable serial_cv;
    std::string serial_log;

    qiv::vmm::VmConfig vm_cfg{};
    vm_cfg.bzimage_path = bzimage;
    vm_cfg.initramfs_path = initramfs;
    vm_cfg.cmdline = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1";
    vm_cfg.vcpu_count = 2;
    vm_cfg.initial_ram_bytes = 256ULL << 20;
    vm_cfg.max_ram_bytes = 512ULL << 20;
    vm_cfg.serial_tx_cb = [&](uint8_t ch) {
        {
            std::lock_guard lock(serial_mu);
            serial_log.push_back(static_cast<char>(ch));
        }
        serial_cv.notify_all();
    };

    const auto boot_start = std::chrono::steady_clock::now();
    auto vm_res = qiv::vmm::Vm::create_and_load(vm_cfg);
    INFO((vm_res.has_value() ? std::string("OK") : vm_res.error()));
    REQUIRE(vm_res.has_value());
    auto vm = std::move(*vm_res);

    qiv::devices::DeviceSetConfig dev_cfg{};
    dev_cfg.blk_disks.push_back({erofs_img, true});
    dev_cfg.blk_disks.push_back({ext4_img, false});
    dev_cfg.enable_adb = true;
    dev_cfg.adb_port = QIV_ADB_DEFAULT_PORT; // 5555

    auto dev_res = qiv::devices::DeviceSet::create(*vm, dev_cfg);
    INFO((dev_res.has_value() ? std::string("OK") : dev_res.error()));
    REQUIRE(dev_res.has_value());
    auto devices = std::move(*dev_res);
    REQUIRE(devices->adb_bound_port() == 5555);

    // 3. Audit live OS IPv4 & IPv6 TCP tables: port 5555 MUST listen exclusively on 127.0.0.1
    // (never 0.0.0.0 or dual-stack IPv6 ::).
    const auto audit = audit_tcp_port_listeners(5555);
    INFO("loopback_listeners=" << audit.loopback_listeners
         << " non_loopback_listeners=" << audit.non_loopback_listeners
         << " ipv6_listeners=" << audit.ipv6_listeners);
    REQUIRE(audit.loopback_listeners == 1);
    REQUIRE(audit.non_loopback_listeners == 0);
    REQUIRE(audit.ipv6_listeners == 0);

    devices->start();
    vm->start();

    bool ready = false;
    {
        std::unique_lock lock(serial_mu);
        ready = serial_cv.wait_for(lock, std::chrono::milliseconds(5000), [&]() {
            return serial_log.find("QIV_PHASE1_READY") != std::string::npos || vm->stop_requested();
        });
    }
    const double boot_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - boot_start).count();
    {
        std::lock_guard lock(serial_mu);
        INFO("boot_ms=" << boot_ms << "\n--- SERIAL LOG ---\n" << serial_log << "\n------------------");
        REQUIRE(ready);
        REQUIRE(serial_log.find("qiv_bus: discovered QivPlayer paravirt bus v1 (3 devices)") != std::string::npos);
        REQUIRE(serial_log.find("qiv_blk: registered /dev/qiv_blk0") != std::string::npos);
        REQUIRE(serial_log.find("qiv_blk: registered /dev/qiv_blk1") != std::string::npos);
        REQUIRE(serial_log.find("qiv_adb: registered /dev/qiv_adb") != std::string::npos);
    }

    // Give PID 1 a tiny moment to fork /bin/qiv_adbd and open /dev/qiv_adb.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // 4a. Disconnect any stale transport on 127.0.0.1:5555, then connect fresh via private supervisor.
    static constexpr std::array<std::wstring_view, 2> kDiscArgs{L"disconnect", L"127.0.0.1:5555"};
    static constexpr std::array<std::wstring_view, 2> kConnArgs{L"connect", L"127.0.0.1:5555"};
    (void)adb_sup->run_server_command(kDiscArgs, 5000u);
    {
        const auto res = adb_sup->run_server_command(kConnArgs, 15000u);
        REQUIRE(res.has_value());
        const std::string combined = res->stdout_text + res->stderr_text;
        INFO("adb connect output:\n" << combined);
        REQUIRE_FALSE(res->timed_out);
        REQUIRE(res->exit_code == 0);
        REQUIRE(combined.find("connected to 127.0.0.1:5555") != std::string::npos);
    }

    // 4b. adb shell: kernel version, SMP cores, and ZERO virtual/hardware NICs
    //     (only kernel software-only loopback/netd dummy+vti pseudo-interfaces allowed).
    {
        static constexpr std::array<std::wstring_view, 2> kSysInfoArgs{
            L"shell",
            L"echo K=$(uname -r) N=$(nproc) NET=$(ls /sys/class/net | tr '\\n' ',')END",
        };
        const auto res = adb_sup->run_for_device(QIV_ADB_DEFAULT_PORT, kSysInfoArgs, 15000u);
        REQUIRE(res.has_value());
        const std::string combined = res->stdout_text + res->stderr_text;
        INFO("adb shell sysinfo output:\n" << combined);
        REQUIRE_FALSE(res->timed_out);
        REQUIRE(res->exit_code == 0);
        REQUIRE(combined.find("K=6.1.") != std::string::npos);
        REQUIRE(combined.find("N=2") != std::string::npos);
        const size_t net_pos = combined.find("NET=");
        const size_t end_pos = combined.find("END", net_pos == std::string::npos ? 0u : net_pos);
        REQUIRE(net_pos != std::string::npos);
        REQUIRE(end_pos != std::string::npos);
        const std::string net_list = combined.substr(net_pos + 4u, end_pos - (net_pos + 4u));
        bool saw_lo = false;
        size_t cur = 0u;
        while (cur < net_list.size()) {
            const size_t comma = net_list.find(',', cur);
            const std::string iface =
                (comma == std::string::npos) ? net_list.substr(cur) : net_list.substr(cur, comma - cur);
            cur = (comma == std::string::npos) ? net_list.size() : (comma + 1u);
            if (iface.empty()) {
                continue;
            }
            if (iface == "lo") {
                saw_lo = true;
            }
            const bool is_software_pseudo_iface =
                (iface == "lo" || iface == "dummy0" || iface == "ip_vti0" ||
                 iface == "ip6_vti0" || iface == "ip6tnl0");
            INFO("unexpected net interface: " << iface);
            REQUIRE(is_software_pseudo_iface);
        }
        REQUIRE(saw_lo);
    }

    // 4c. Mount EROFS RO (/dev/qiv_blk0) + ext4 RW (/dev/qiv_blk1), verify EROFS SHA-256 & RO refusal
    {
        static constexpr std::array<std::wstring_view, 2> kMountArgs{
            L"shell",
            L"mount -t erofs -o ro /dev/qiv_blk0 /mnt/sys && "
            L"mount -t ext4 /dev/qiv_blk1 /mnt/data && "
            L"sha256sum /mnt/sys/payload.bin && "
            L"(echo bad > /mnt/sys/nope 2>&1 || echo QIV_RO_REFUSED)",
        };
        const auto res = adb_sup->run_for_device(QIV_ADB_DEFAULT_PORT, kMountArgs, 20000u);
        REQUIRE(res.has_value());
        const std::string combined = res->stdout_text + res->stderr_text;
        INFO("adb mount/erofs output:\n" << combined);
        REQUIRE_FALSE(res->timed_out);
        REQUIRE(res->exit_code == 0);
        REQUIRE(combined.find(expected_erofs_sha) != std::string::npos);
        REQUIRE(combined.find("QIV_RO_REFUSED") != std::string::npos);
    }

    // 4d. Real Windows `adb logcat -d`
    {
        static constexpr std::array<std::wstring_view, 2> kLogcatArgs{L"logcat", L"-d"};
        const auto res = adb_sup->run_for_device(QIV_ADB_DEFAULT_PORT, kLogcatArgs, 15000u);
        REQUIRE(res.has_value());
        const std::string combined = res->stdout_text + res->stderr_text;
        INFO("adb logcat -d output (first 1024B):\n" << combined.substr(0, 1024));
        REQUIRE_FALSE(res->timed_out);
        REQUIRE(res->exit_code == 0);
        REQUIRE(combined.find("qiv_bus:") != std::string::npos);
        REQUIRE(combined.find("qiv_adb:") != std::string::npos);
    }

    // 4e. 100 MiB `adb push` to ext4 RW + umount/remount persistence + exact SHA-256 match
    constexpr size_t kPushBytes = 100u * 1024u * 1024u;
    const std::filesystem::path host_100m = temp_dir / "host_100m.bin";
    const std::string expected_100m_sha = generate_file_and_sha256(host_100m, kPushBytes);
    REQUIRE(expected_100m_sha.size() == 64);

    const auto push_start = std::chrono::steady_clock::now();
    {
        const std::wstring host_100m_w = host_100m.wstring();
        const std::array<std::wstring_view, 3> push_args{
            L"push", host_100m_w, L"/mnt/data/payload100m.bin"};
        const auto res = adb_sup->run_for_device(QIV_ADB_DEFAULT_PORT, push_args, 60000u);
        REQUIRE(res.has_value());
        INFO("adb push 100 MiB output:\n" << res->stdout_text << res->stderr_text);
        REQUIRE_FALSE(res->timed_out);
        REQUIRE(res->exit_code == 0);
    }
    const double push_sec = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - push_start).count();
    const double push_mib_s = 100.0 / (push_sec > 1e-6 ? push_sec : 1e-6);

    {
        static constexpr std::array<std::wstring_view, 2> kRemountArgs{
            L"shell",
            L"sync && umount /mnt/data && "
            L"mount -t ext4 /dev/qiv_blk1 /mnt/data && sha256sum /mnt/data/payload100m.bin",
        };
        const auto res = adb_sup->run_for_device(QIV_ADB_DEFAULT_PORT, kRemountArgs, 30000u);
        REQUIRE(res.has_value());
        const std::string combined = res->stdout_text + res->stderr_text;
        INFO("adb remount sha256sum output:\n" << combined << "\nexpected: " << expected_100m_sha);
        REQUIRE_FALSE(res->timed_out);
        REQUIRE(res->exit_code == 0);
        REQUIRE(combined.find(expected_100m_sha) != std::string::npos);
    }

    // 4f. Review Focus #3: Live disconnect & reconnect mid-session against /dev/qiv_adb + qiv_adbd
    {
        const auto disc = adb_sup->run_server_command(kDiscArgs, 10000u);
        REQUIRE(disc.has_value());
        INFO("adb mid-session disconnect output:\n" << disc->stdout_text << disc->stderr_text);
        REQUIRE_FALSE(disc->timed_out);

        const auto reconn = adb_sup->run_server_command(kConnArgs, 15000u);
        REQUIRE(reconn.has_value());
        const std::string reconn_combined = reconn->stdout_text + reconn->stderr_text;
        INFO("adb mid-session reconnect output:\n" << reconn_combined);
        REQUIRE_FALSE(reconn->timed_out);
        REQUIRE(reconn->exit_code == 0);
        REQUIRE(reconn_combined.find("connected to 127.0.0.1:5555") != std::string::npos);

        static constexpr std::array<std::wstring_view, 2> kReconnShellArgs{
            L"shell", L"echo QIV_RECONNECT_OK"};
        const auto post = adb_sup->run_for_device(QIV_ADB_DEFAULT_PORT, kReconnShellArgs, 15000u);
        REQUIRE(post.has_value());
        const std::string post_combined = post->stdout_text + post->stderr_text;
        INFO("adb post-reconnect shell output:\n" << post_combined);
        REQUIRE_FALSE(post->timed_out);
        REQUIRE(post->exit_code == 0);
        REQUIRE(post_combined.find("QIV_RECONNECT_OK") != std::string::npos);
    }

    // Disconnect ADB cleanly before measuring idle CPU.
    {
        const auto res = adb_sup->run_server_command(kDiscArgs, 10000u);
        REQUIRE(res.has_value());
        INFO("adb disconnect output:\n" << res->stdout_text << res->stderr_text);
        REQUIRE_FALSE(res->timed_out);
    }

    // 5. Measure 5.0 seconds of idle host CPU with all Phase 2 devices attached.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const uint64_t cpu_start_100ns = query_process_cpu_100ns();
    const auto wall_start = std::chrono::steady_clock::now();

    std::this_thread::sleep_for(std::chrono::milliseconds(5000));

    const auto wall_end = std::chrono::steady_clock::now();
    const uint64_t cpu_end_100ns = query_process_cpu_100ns();

    const double wall_sec = std::chrono::duration<double>(wall_end - wall_start).count();
    const double cpu_sec = static_cast<double>(cpu_end_100ns - cpu_start_100ns) / 1e7;
    const DWORD active_cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    const double logical_cpus = static_cast<double>(active_cpus ? active_cpus : 1u);
    const double single_core_pct = (cpu_sec / wall_sec) * 100.0;
    const double total_host_pct = (cpu_sec / (wall_sec * logical_cpus)) * 100.0;

    // 6. Clean shutdown of DeviceSet + Vm within < 500 ms.
    const auto stop_start = std::chrono::steady_clock::now();
    devices->stop();
    vm->request_stop();
    vm->join();
    const double stop_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - stop_start).count();

    const auto final_stats = vm->aggregate_exit_stats();
    std::printf(
        "[Phase 2 Gate] boot_ms=%.2f push_100m_sec=%.2f push_mib_s=%.1f "
        "single_core_idle_cpu=%.3f%% total_host_idle_cpu=%.3f%% "
        "halt_exits=%llu unhandled_exits=%llu stop_ms=%.2f\n",
        boot_ms,
        push_sec,
        push_mib_s,
        single_core_pct,
        total_host_pct,
        static_cast<unsigned long long>(final_stats.halt_exits),
        static_cast<unsigned long long>(final_stats.unhandled_exits),
        stop_ms);

    INFO("boot_ms=" << boot_ms << " push_mib_s=" << push_mib_s
         << " single_core_pct=" << single_core_pct
         << " total_host_pct=" << total_host_pct
         << " halt_exits=" << final_stats.halt_exits
         << " unhandled_exits=" << final_stats.unhandled_exits
         << " stop_ms=" << stop_ms);

    REQUIRE(total_host_pct < 1.0);
    REQUIRE(single_core_pct < 1.0);
    REQUIRE(final_stats.halt_exits == 0);
    REQUIRE(final_stats.unhandled_exits == 0);
    REQUIRE(stop_ms < 500.0);
}

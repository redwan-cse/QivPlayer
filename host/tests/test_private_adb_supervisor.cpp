// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/app_tab_bridge.hpp"
#include "app/private_adb_supervisor.hpp"
#include "vmm/adb_key_cpio.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct TempDir {
    std::filesystem::path path;
    std::vector<std::filesystem::path> junctions;

    explicit TempDir(const char* prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(tick));
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        for (const auto& j : junctions) {
            (void)RemoveDirectoryW(j.c_str());
        }
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

bool create_dir_junction(const std::filesystem::path& link_path, const std::filesystem::path& target_path) {
    const std::wstring cmd =
        L"cmd.exe /d /c mklink /J \"" + link_path.wstring() + L"\" \"" + target_path.wstring() + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            nullptr, cmd_mut.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) == FALSE) {
        return false;
    }
    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 10000u);
    DWORD exit_code = 1u;
    if (wait_rc == WAIT_OBJECT_0) {
        (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        (void)TerminateProcess(pi.hProcess, 1u);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (wait_rc != WAIT_OBJECT_0 || exit_code != 0u) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(link_path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
}

std::wstring to_lower_ascii(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

struct ParsedEnv {
    bool double_nul_terminated = false;
    std::vector<std::pair<std::wstring, std::wstring>> entries;
};

ParsedEnv parse_env_block(const std::vector<wchar_t>& block) {
    ParsedEnv out{};
    out.double_nul_terminated =
        block.size() >= 2u && block[block.size() - 1u] == L'\0' && block[block.size() - 2u] == L'\0';
    size_t i = 0u;
    while (i < block.size() && block[i] != L'\0') {
        size_t end = i;
        while (end < block.size() && block[end] != L'\0') {
            ++end;
        }
        const std::wstring_view item(block.data() + i, end - i);
        const size_t eq = item.find(L'=');
        if (eq != std::wstring_view::npos && eq > 0u) {
            out.entries.emplace_back(
                std::wstring(item.substr(0u, eq)),
                std::wstring(item.substr(eq + 1u)));
        }
        i = (end < block.size()) ? (end + 1u) : end;
    }
    return out;
}

void write_text_file(const std::filesystem::path& p, std::string_view text) {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    REQUIRE(ofs.good());
}

std::wstring make_parent_env(const std::vector<std::wstring_view>& kvs) {
    std::wstring block;
    for (std::wstring_view kv : kvs) {
        block.append(kv);
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

} // namespace

TEST_CASE("build_isolated_adb_env_block overrides homes and pins owned ADB_VENDOR_KEYS",
          "[private_adb][phase7b8]") {
    const std::filesystem::path isolated_home = L"C:\\QivTemp\\isolated_adb_home";
    const std::wstring parent_env = make_parent_env({
        L"PATH=C:\\Windows\\System32",
        L"adb_vendor_keys=C:\\leak\\vendor.key",
        L"Android_Serial=emulator-5554",
        L"ANDROID_USER_HOME=C:\\Users\\RealUser\\.android",
        L"userprofile=C:\\Users\\RealUser",
        L"ANDROID_ADB_SERVER_PORT=5037",
        L"ANDROID_ADB_SERVER_ADDRESS=0.0.0.0",
        L"ADB_LOCAL_TRANSPORT_MAX_PORT=5585",
        L"adb_server_socket=tcp:127.0.0.1:5037",
        L"CUSTOM_KEEP=ok",
    });

    const auto block = qiv::app::build_isolated_adb_env_block(isolated_home, 15049u, parent_env);
    const auto parsed = parse_env_block(block);

    REQUIRE(parsed.double_nul_terminated);

    std::map<std::wstring, std::vector<std::wstring>> by_key;
    for (const auto& [k, v] : parsed.entries) {
        by_key[to_lower_ascii(k)].push_back(v);
    }

    REQUIRE(by_key[L"adb_vendor_keys"].size() == 1u);
    CHECK(by_key[L"adb_vendor_keys"][0] == (isolated_home / L"adbkey").wstring());
    CHECK(by_key[L"adb_vendor_keys"][0].find(L"leak") == std::wstring::npos);
    CHECK_FALSE(by_key.contains(L"android_serial"));
    CHECK_FALSE(by_key.contains(L"adb_server_socket"));

    REQUIRE(by_key[L"android_user_home"].size() == 1u);
    CHECK(by_key[L"android_user_home"][0] == isolated_home.wstring());
    REQUIRE(by_key[L"userprofile"].size() == 1u);
    CHECK(by_key[L"userprofile"][0] == isolated_home.wstring());
    REQUIRE(by_key[L"android_adb_server_port"].size() == 1u);
    CHECK(by_key[L"android_adb_server_port"][0] == L"15049");
    REQUIRE(by_key[L"android_adb_server_address"].size() == 1u);
    CHECK(by_key[L"android_adb_server_address"][0] == L"127.0.0.1");
    REQUIRE(by_key[L"adb_local_transport_max_port"].size() == 1u);
    CHECK(by_key[L"adb_local_transport_max_port"][0] == L"5554");

    REQUIRE(by_key[L"path"].size() == 1u);
    CHECK(by_key[L"path"][0] == L"C:\\Windows\\System32");
    REQUIRE(by_key[L"custom_keep"].size() == 1u);
    CHECK(by_key[L"custom_keep"][0] == L"ok");
}

TEST_CASE("build_private_adb_cmdline always binds 127.0.0.1 private port and rejects 5037",
          "[private_adb][phase7b8]") {
    const std::filesystem::path adb = L"C:\\Android Sdk\\platform-tools\\adb.exe";

    const std::array<std::wstring_view, 2> connect_args{L"connect", L"127.0.0.1:15701"};
    const auto server_cmd = qiv::app::build_private_adb_cmdline(adb, 15049u, 0u, connect_args);
    REQUIRE(server_cmd.has_value());
    CHECK(*server_cmd ==
          L"\"C:\\Android Sdk\\platform-tools\\adb.exe\" -H 127.0.0.1 -P 15049 \"connect\" \"127.0.0.1:15701\"");

    const std::array<std::wstring_view, 3> shell_args{L"shell", L"getprop", L"sys.boot_completed"};
    const auto dev_cmd = qiv::app::build_private_adb_cmdline(adb, 15049u, 15701u, shell_args);
    REQUIRE(dev_cmd.has_value());
    CHECK(*dev_cmd ==
          L"\"C:\\Android Sdk\\platform-tools\\adb.exe\" -H 127.0.0.1 -P 15049 -s 127.0.0.1:15701 \"shell\" \"getprop\" \"sys.boot_completed\"");

    CHECK_FALSE(qiv::app::build_private_adb_cmdline(adb, 5037u, 15701u, shell_args).has_value());
    CHECK_FALSE(qiv::app::build_private_adb_cmdline(adb, 0u, 15701u, shell_args).has_value());
    CHECK_FALSE(qiv::app::build_private_adb_cmdline({}, 15049u, 15701u, shell_args).has_value());

    const std::wstring prefix =
        L"\"C:\\Android Sdk\\platform-tools\\adb.exe\" -H 127.0.0.1 -P 15049 \"\"";
    REQUIRE(prefix.size() < 32700u);
    const std::wstring exact_payload(32700u - prefix.size(), L'x');
    const std::array<std::wstring_view, 1> exact_args{exact_payload};
    const auto exact_cmd = qiv::app::build_private_adb_cmdline(adb, 15049u, 0u, exact_args);
    REQUIRE(exact_cmd.has_value());
    CHECK(exact_cmd->size() == 32700u);

    const std::wstring over_payload(32701u - prefix.size(), L'x');
    const std::array<std::wstring_view, 1> over_args{over_payload};
    CHECK_FALSE(qiv::app::build_private_adb_cmdline(adb, 15049u, 0u, over_args).has_value());
}

TEST_CASE("PrivateAdbSupervisor rejects missing adb_exe, server_port 5037, and reparse key_home_dir",
          "[private_adb][phase7b8]") {
    TempDir tmp("qiv_priv_adb_neg");
    const auto fake_adb = tmp.path / "fake_adb.exe";
    write_text_file(fake_adb, "MZ");
    const auto real_home = tmp.path / "real_home";
    std::filesystem::create_directories(real_home);
    const auto junction_home = tmp.path / "junction_home";
    REQUIRE(create_dir_junction(junction_home, real_home));
    tmp.junctions.push_back(junction_home);

    // Reject global port 5037.
    {
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = fake_adb;
        cfg.key_home_dir = real_home;
        cfg.server_port = 5037u;
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
    }
    // Reject missing adb_exe.
    {
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = tmp.path / "does_not_exist_adb.exe";
        cfg.key_home_dir = real_home;
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
    }
    // Reject directory adb_exe.
    {
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = real_home;
        cfg.key_home_dir = real_home;
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
    }
    // Reject empty key_home_dir.
    {
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = fake_adb;
        cfg.key_home_dir.clear();
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
    }
    // Reject directory junction (FILE_ATTRIBUTE_REPARSE_POINT) at key_home_dir.
    {
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = fake_adb;
        cfg.key_home_dir = junction_home;
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
    }
    // Reject ';' delimiter (Win32 ADB_VENDOR_KEYS path-list separator) and control characters.
    {
        const auto semi_home = tmp.path / L"home;C:\\leak\\vendor.key";
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = fake_adb;
        cfg.key_home_dir = semi_home;
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
        CHECK_FALSE(std::filesystem::exists(semi_home));
    }
    {
        qiv::app::PrivateAdbConfig cfg{};
        cfg.adb_exe = fake_adb;
        cfg.key_home_dir = tmp.path / L"home\nctrl";
        CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(cfg).has_value());
    }
}

TEST_CASE("load_adb_key_initramfs_overlay_from_file_checked enforces single-line non-reparse pubkey",
          "[private_adb][phase7b8]") {
    TempDir tmp("qiv_adb_key_checked");
    std::string valid_b64;
    for (int i = 0; i < 64; ++i) {
        valid_b64 += "ABCD";
    }
    const std::string valid_line = valid_b64 + "= qiv@isolated\n";
    const auto pub_valid = tmp.path / "adbkey.pub";
    write_text_file(pub_valid, valid_line);

    const auto checked_ok = qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(pub_valid);
    const auto legacy_ok = qiv::vmm::load_adb_key_initramfs_overlay_from_file(pub_valid);
    REQUIRE(checked_ok.has_value());
    CHECK(*checked_ok == legacy_ok);
    REQUIRE_FALSE(checked_ok->empty());

    // Multi-line pubkey must be rejected (guest do_qiv_sync_adb_key rejects '\n').
    const auto pub_multi = tmp.path / "adbkey_multi.pub";
    write_text_file(pub_multi, valid_line + valid_line);
    CHECK_FALSE(qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(pub_multi).has_value());

    // Missing file must be rejected.
    CHECK_FALSE(qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(tmp.path / "missing.pub").has_value());

    // Oversized file (> 2048 bytes) must be rejected.
    const auto pub_big = tmp.path / "adbkey_big.pub";
    write_text_file(pub_big, std::string(2049u, 'A'));
    CHECK_FALSE(qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(pub_big).has_value());

    // Directory junction (reparse point) must be rejected.
    const auto target_dir = tmp.path / "real_dir";
    std::filesystem::create_directories(target_dir);
    write_text_file(target_dir / "adbkey.pub", valid_line);
    const auto junc_dir = tmp.path / "junc_dir";
    REQUIRE(create_dir_junction(junc_dir, target_dir));
    tmp.junctions.push_back(junc_dir);
    CHECK_FALSE(qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(junc_dir / "adbkey.pub").has_value());
    CHECK_FALSE(qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(junc_dir).has_value());
}

TEST_CASE("PrivateAdbSupervisor starts isolated loopback server, generates key, and cleans up",
          "[private_adb][phase7b8]") {
    const auto adb_exe = qiv::app::find_host_adb_executable();
    if (adb_exe.empty()) {
        SKIP("host adb.exe not installed");
    }

    TempDir tmp("qiv_priv_adb_live");
    const auto isolated_home = tmp.path / "adb_home";

    qiv::app::PrivateAdbConfig cfg{};
    cfg.adb_exe = adb_exe;
    cfg.key_home_dir = isolated_home;
    cfg.server_port = 0u;
    cfg.default_timeout_ms = 10000u;

    auto sup_res = qiv::app::PrivateAdbSupervisor::create(cfg);
    if (!sup_res.has_value()) {
        INFO("create() error: " << sup_res.error());
        FAIL("PrivateAdbSupervisor::create failed: " << sup_res.error());
    }
    REQUIRE(sup_res.has_value());
    auto sup = std::move(*sup_res);

    CHECK(sup->server_port() != 0u);
    CHECK(sup->server_port() != 5037u);
    CHECK(sup->server_port() != 5555u);
    CHECK(sup->key_home_dir() == isolated_home);

    const auto pub = sup->pubkey_path();
    REQUIRE_FALSE(pub.empty());
    CHECK(pub.wstring().find(isolated_home.wstring()) == 0u);
    const auto ov = qiv::vmm::load_adb_key_initramfs_overlay_from_file_checked(pub);
    REQUIRE(ov.has_value());
    CHECK_FALSE(ov->empty());

    const std::array<std::wstring_view, 1> ver_args{L"version"};
    const auto ver = sup->run_server_command(ver_args, 5000u);
    REQUIRE(ver.has_value());
    CHECK(ver->exit_code == 0);
    CHECK_FALSE(ver->timed_out);
    CHECK(ver->stdout_text.find("Android Debug Bridge") != std::string::npos);

    const std::array<std::wstring_view, 1> dev_args{L"devices"};
    const auto dev = sup->run_server_command(dev_args, 5000u);
    REQUIRE(dev.has_value());
    CHECK(dev->exit_code == 0);
    CHECK_FALSE(dev->timed_out);
    CHECK(dev->stdout_text.find("List of devices attached") != std::string::npos);

    auto read_all = [](const std::filesystem::path& p) -> std::string {
        std::ifstream ifs(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };
    const auto priv = isolated_home / L"adbkey";
    const std::string priv_before = read_all(priv);
    const std::string pub_before = read_all(pub);
    REQUIRE_FALSE(priv_before.empty());
    REQUIRE_FALSE(pub_before.empty());

    sup->shutdown();
    sup->shutdown();

    // Reopening the same key_home_dir must reuse existing adbkey/adbkey.pub untouched.
    auto sup2_res = qiv::app::PrivateAdbSupervisor::create(cfg);
    REQUIRE(sup2_res.has_value());
    CHECK(read_all(priv) == priv_before);
    CHECK(read_all(pub) == pub_before);
    (*sup2_res)->shutdown();

    // Half-present key pairs must fail closed without overwriting existing files.
    const auto orphan_priv_dir = tmp.path / "orphan_priv";
    std::filesystem::create_directories(orphan_priv_dir);
    write_text_file(orphan_priv_dir / L"adbkey", "KEEP_PRIV");
    qiv::app::PrivateAdbConfig orphan_priv_cfg = cfg;
    orphan_priv_cfg.key_home_dir = orphan_priv_dir;
    CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(orphan_priv_cfg).has_value());
    CHECK(read_all(orphan_priv_dir / L"adbkey") == "KEEP_PRIV");

    const auto orphan_pub_dir = tmp.path / "orphan_pub";
    std::filesystem::create_directories(orphan_pub_dir);
    write_text_file(orphan_pub_dir / L"adbkey.pub", "KEEP_PUB");
    qiv::app::PrivateAdbConfig orphan_pub_cfg = cfg;
    orphan_pub_cfg.key_home_dir = orphan_pub_dir;
    CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(orphan_pub_cfg).has_value());
    CHECK(read_all(orphan_pub_dir / L"adbkey.pub") == "KEEP_PUB");

    // Pre-existing directory or junction at adbkey.pub without adbkey must fail closed before keygen.
    const auto dir_pub_home = tmp.path / "dir_pub_home";
    std::filesystem::create_directories(dir_pub_home / L"adbkey.pub");
    qiv::app::PrivateAdbConfig dir_pub_cfg = cfg;
    dir_pub_cfg.key_home_dir = dir_pub_home;
    CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(dir_pub_cfg).has_value());
    CHECK(std::filesystem::is_directory(dir_pub_home / L"adbkey.pub"));
    CHECK_FALSE(std::filesystem::exists(dir_pub_home / L"adbkey"));

    const auto junc_pub_home = tmp.path / "junc_pub_home";
    const auto junc_pub_target = tmp.path / "junc_pub_target";
    std::filesystem::create_directories(junc_pub_home);
    std::filesystem::create_directories(junc_pub_target);
    REQUIRE(create_dir_junction(junc_pub_home / L"adbkey.pub", junc_pub_target));
    tmp.junctions.push_back(junc_pub_home / L"adbkey.pub");
    qiv::app::PrivateAdbConfig junc_pub_cfg = cfg;
    junc_pub_cfg.key_home_dir = junc_pub_home;
    CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(junc_pub_cfg).has_value());
    CHECK_FALSE(std::filesystem::exists(junc_pub_home / L"adbkey"));

    // Early create() failure before server launch must NOT send kill-server to the target port.
    auto live_sup_res = qiv::app::PrivateAdbSupervisor::create(cfg);
    REQUIRE(live_sup_res.has_value());
    auto live_sup = std::move(*live_sup_res);
    qiv::app::PrivateAdbConfig blocked_same_port = orphan_pub_cfg;
    blocked_same_port.server_port = live_sup->server_port();
    CHECK_FALSE(qiv::app::PrivateAdbSupervisor::create(blocked_same_port).has_value());
    const auto still_alive = live_sup->run_server_command(dev_args, 5000u);
    REQUIRE(still_alive.has_value());
    CHECK(still_alive->exit_code == 0);
    CHECK(still_alive->stdout_text.find("List of devices attached") != std::string::npos);
    live_sup->shutdown();
}

TEST_CASE("listener_table_confirms_pid enforces strict 127.0.0.1 loopback and expected PID",
          "[private_adb][phase7b8]") {
    using qiv::app::TcpListenerEntry;
    using qiv::app::listener_table_confirms_pid;

    const std::array<TcpListenerEntry, 0> empty{};
    CHECK_FALSE(listener_table_confirms_pid(empty, 15049u, 1234u));

    const std::array<TcpListenerEntry, 1> matching{{
        {.local_addr_host_order = 0x7F000001u, .local_port = 15049u, .owning_pid = 1234u},
    }};
    CHECK(listener_table_confirms_pid(matching, 15049u, 1234u));
    CHECK_FALSE(listener_table_confirms_pid(matching, 15050u, 1234u));
    CHECK_FALSE(listener_table_confirms_pid(matching, 15049u, 9999u));
    CHECK_FALSE(listener_table_confirms_pid(matching, 0u, 1234u));
    CHECK_FALSE(listener_table_confirms_pid(matching, 15049u, 0u));

    const std::array<TcpListenerEntry, 1> wildcard{{
        {.local_addr_host_order = 0x00000000u, .local_port = 15049u, .owning_pid = 1234u},
    }};
    CHECK_FALSE(listener_table_confirms_pid(wildcard, 15049u, 1234u));

    const std::array<TcpListenerEntry, 2> mixed{{
        {.local_addr_host_order = 0x00000000u, .local_port = 15049u, .owning_pid = 9999u},
        {.local_addr_host_order = 0x7F000001u, .local_port = 15049u, .owning_pid = 1234u},
    }};
    CHECK(listener_table_confirms_pid(mixed, 15049u, 1234u));
}

TEST_CASE("create_unique_private_adb_temp_dir creates distinct exclusive nonce directories",
          "[private_adb][phase7b8]") {
    TempDir tmp("qiv_priv_adb_tmpdir");
    const auto d1 = qiv::app::create_unique_private_adb_temp_dir(tmp.path, L"qiv_test_adb");
    const auto d2 = qiv::app::create_unique_private_adb_temp_dir(tmp.path, L"qiv_test_adb");
    REQUIRE(d1.has_value());
    REQUIRE(d2.has_value());
    CHECK(*d1 != *d2);
    CHECK(std::filesystem::is_directory(*d1));
    CHECK(std::filesystem::is_directory(*d2));
    CHECK(d1->filename().wstring().find(L"qiv_test_adb_") == 0u);
    CHECK_FALSE(qiv::app::create_unique_private_adb_temp_dir({}, L"qiv_test_adb").has_value());
    CHECK_FALSE(qiv::app::create_unique_private_adb_temp_dir(tmp.path, {}).has_value());
}

TEST_CASE("drain_pipe_nonblocking_bounded caps iterations, bytes per poll, and retained output",
          "[private_adb][phase7b8]") {
    using qiv::app::drain_pipe_nonblocking_bounded;
    using qiv::app::kMaxPipeDrainBytesPerPoll;

    std::string dst;
    CHECK(drain_pipe_nonblocking_bounded(nullptr, dst, 4096u) == 0u);
    CHECK(drain_pipe_nonblocking_bounded(INVALID_HANDLE_VALUE, dst, 4096u) == 0u);

    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    REQUIRE(CreatePipe(&rd, &wr, nullptr, 131072u) != FALSE);

    const std::string payload(100000u, 'Q');
    DWORD written = 0u;
    REQUIRE(WriteFile(wr, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr) != FALSE);
    REQUIRE(written == payload.size());

    // Zero budgets consume nothing.
    CHECK(drain_pipe_nonblocking_bounded(rd, dst, payload.size(), 0u, 65536u) == 0u);
    CHECK(drain_pipe_nonblocking_bounded(rd, dst, payload.size(), 16u, 0u) == 0u);

    // Explicit iteration cap of 2 chunks (2 * 4096 = 8192 bytes) leaves remainder queued.
    const size_t step1 = drain_pipe_nonblocking_bounded(rd, dst, 4096u, 2u, kMaxPipeDrainBytesPerPoll);
    CHECK(step1 == 8192u);
    CHECK(dst.size() == 4096u); // Retained output capped at max_bytes even while draining.

    // Default single-poll call drains strictly <= kMaxPipeDrainBytesPerPoll (65536 bytes).
    std::string full_dst;
    const size_t step2 = drain_pipe_nonblocking_bounded(rd, full_dst, payload.size());
    CHECK(step2 == kMaxPipeDrainBytesPerPoll);
    CHECK(full_dst.size() == kMaxPipeDrainBytesPerPoll);

    // Remainder (100000 - 8192 - 65536 = 26272 bytes) is still readable on the next poll.
    const size_t step3 = drain_pipe_nonblocking_bounded(rd, full_dst, payload.size());
    CHECK(step3 == payload.size() - step1 - step2);
    CHECK(step1 + step2 + step3 == payload.size());
    CHECK(drain_pipe_nonblocking_bounded(rd, full_dst, payload.size()) == 0u);

    CloseHandle(wr);
    CloseHandle(rd);
}

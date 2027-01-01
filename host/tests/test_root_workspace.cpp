// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/instance_manager.hpp"
#include "app/root_status_contract.hpp"
#include "app/root_workspace.hpp"

#include <Windows.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr std::string_view kFixtureInstanceId = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
constexpr std::string_view kFixtureBootId = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
constexpr std::string_view kOtherBootId = "cccccccc-cccc-4ccc-8ccc-cccccccccccc";
constexpr uint64_t kFixtureGeneration = 7u;
constexpr uint64_t kFixtureLastSequence = 10u;
constexpr uint64_t kFixtureNowMs = 10000u;

struct EmbeddedFixture {
    const char* name;
    bool should_pass;
    std::string_view json;
};

constexpr std::array<EmbeddedFixture, 12> kEmbeddedFixtures = {{
    {"candidate.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": "developer",
  "selectedMode": "stock",
  "runningMode": "developer",
  "phase": "verifying",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false
}
)json"},
    {"healthy.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "active",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false
}
)json"},
    {"incompatible.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "degraded",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "incompatible",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": "incompatible",
  "retryable": true
}
)json"},
    {"manager-only.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "degraded",
  "runtime": {
    "state": "absent",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": "runtimeUnavailable",
  "retryable": true
}
)json"},
    {"missing-manager.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "degraded",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "absent",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": "managerUnavailable",
  "retryable": true
}
)json"},
    {"recovery.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "unknown",
  "phase": "recoveryRequired",
  "runtime": {
    "state": "unknown",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "unknown",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": null,
  "qivRootVersion": "0.1.0",
  "errorCode": "ambiguousPair",
  "retryable": false
}
)json"},
    {"stale-runtime.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "degraded",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 10000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": "runtimeUnavailable",
  "retryable": true
}
)json"},
    {"stock.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "stock",
  "runningMode": "stock",
  "phase": "off",
  "runtime": {
    "state": "absent",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "absent",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": null,
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false
}
)json"},
    {"stopped.json", true,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "stock",
  "runningMode": "stopped",
  "phase": "off",
  "runtime": {
    "state": "unknown",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "unknown",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": null,
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false
}
)json"},
    {"invalid-action.json", false,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "active",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false,
  "action": "switch"
}
)json"},
    {"invalid-active.json", false,
R"json({
  "schema": 1,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "stock",
  "runningMode": "developer",
  "phase": "active",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false
}
)json"},
    {"invalid-schema.json", false,
R"json({
  "schema": 2,
  "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
  "generation": 7,
  "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
  "sequence": 11,
  "requestedMode": null,
  "selectedMode": "developer",
  "runningMode": "developer",
  "phase": "active",
  "runtime": {
    "state": "responding",
    "source": "daemonVersion",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "manager": {
    "state": "verified",
    "source": "packageIdentity",
    "observedAtMs": 9000,
    "expiresAtMs": 12000
  },
  "buildId": "lab-36",
  "magiskVersion": "31.1",
  "qivRootVersion": "0.1.0",
  "errorCode": null,
  "retryable": false
}
)json"},
}};

std::optional<std::filesystem::path> get_env_fixtures_dir() {
    const DWORD needed = GetEnvironmentVariableW(L"QIV_ROOT_FIXTURES_DIR", nullptr, 0u);
    if (needed == 0u) {
        return std::nullopt;
    }
    std::wstring buf(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(L"QIV_ROOT_FIXTURES_DIR", buf.data(), needed);
    if (written == 0u || written >= needed) {
        return std::nullopt;
    }
    buf.resize(written);
    if (buf.empty()) {
        return std::nullopt;
    }
    return std::filesystem::path(std::move(buf));
}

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

std::string read_file_bytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    REQUIRE(ifs.is_open());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void write_file_bytes(const std::filesystem::path& p, std::string_view data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    REQUIRE_FALSE(ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    REQUIRE(ofs.good());
}

qiv::app::RootSessionContext make_fixture_session() {
    qiv::app::RootSessionContext ctx{};
    ctx.instance_id = std::string(kFixtureInstanceId);
    ctx.generation = kFixtureGeneration;
    ctx.boot_id = std::string(kFixtureBootId);
    ctx.last_sequence = kFixtureLastSequence;
    ctx.now_ms = kFixtureNowMs;
    return ctx;
}

qiv::app::RootGenerationHashes make_hashes(char fill_char) {
    qiv::app::RootGenerationHashes h{};
    h.kernel_sha256.assign(64u, fill_char);
    h.system_sha256.assign(64u, fill_char);
    h.vendor_sha256.assign(64u, fill_char);
    h.ramdisk_sha256.assign(64u, fill_char);
    h.initial_userdata_sha256.assign(64u, fill_char);
    return h;
}

qiv::app::RootStatusSnapshot make_valid_active_snapshot() {
    qiv::app::RootStatusSnapshot s{};
    s.schema = 1u;
    s.instance_id = std::string(kFixtureInstanceId);
    s.generation = kFixtureGeneration;
    s.boot_id = std::string(kFixtureBootId);
    s.sequence = 11u;
    s.requested_mode = std::nullopt;
    s.selected_mode = qiv::app::RootMode::Developer;
    s.running_mode = qiv::app::RootRunningMode::Developer;
    s.phase = qiv::app::RootPhase::Active;
    s.runtime.state = qiv::app::RootRuntimeState::Responding;
    s.runtime.source = "daemonVersion";
    s.runtime.observed_at_ms = 9000u;
    s.runtime.expires_at_ms = 12000u;
    s.manager.state = qiv::app::RootManagerState::Verified;
    s.manager.source = "packageIdentity";
    s.manager.observed_at_ms = 9000u;
    s.manager.expires_at_ms = 12000u;
    s.build_id = "lab-36";
    s.magisk_version = "31.1";
    s.qiv_root_version = "0.1.0";
    s.error_code = qiv::app::RootErrorCode::None;
    s.retryable = false;
    return s;
}

std::string replace_once(std::string s, std::string_view needle, std::string_view repl) {
    const size_t pos = s.find(needle);
    REQUIRE(pos != std::string::npos);
    s.replace(pos, needle.size(), repl);
    return s;
}

struct WorkspaceFixture {
    TempDir tmp;
    std::filesystem::path instances_root;
    std::filesystem::path template_userdata;
    std::filesystem::path stock_ramdisk;
    std::filesystem::path derived_ramdisk_v1;
    std::filesystem::path derived_ramdisk_v2;
    qiv::app::InstanceManager mgr;
    qiv::app::InstanceConfig cfg;

    explicit WorkspaceFixture(const char* prefix)
        : tmp(prefix),
          instances_root(tmp.path / "instances"),
          template_userdata(tmp.path / "template_userdata.ext4.img"),
          stock_ramdisk(tmp.path / "stock-ramdisk.cpio.gz"),
          derived_ramdisk_v1(tmp.path / "dev-ramdisk-v1.cpio.gz"),
          derived_ramdisk_v2(tmp.path / "dev-ramdisk-v2.cpio.gz"),
          mgr(instances_root) {
        write_file_bytes(template_userdata, "STOCK_TEMPLATE_USERDATA_V0");
        write_file_bytes(stock_ramdisk, "STOCK_RAMDISK_V0");
        write_file_bytes(derived_ramdisk_v1, "DEV_RAMDISK_V1");
        write_file_bytes(derived_ramdisk_v2, "DEV_RAMDISK_V2");
        auto ensured = mgr.ensure_default_instance(template_userdata);
        REQUIRE(ensured.has_value());
        cfg = *ensured;
        REQUIRE(qiv::app::is_valid_instance_uuid(cfg.instance_uuid));
    }

    qiv::app::RootWorkspaceStore make_store() const {
        return qiv::app::RootWorkspaceStore(mgr.developer_root());
    }
};

} // namespace

TEST_CASE("Root status contract matches all 12 QivRoot v1 fixtures", "[root_workspace][phase7b8]") {
    const auto session = make_fixture_session();
    const auto env_dir = get_env_fixtures_dir();
    if (env_dir.has_value()) {
        std::error_code ec;
        REQUIRE(std::filesystem::is_directory(*env_dir, ec));
        REQUIRE_FALSE(ec);
    }

    for (const auto& fx : kEmbeddedFixtures) {
        INFO("Fixture: " << fx.name);
        if (env_dir.has_value()) {
            const std::string disk_body = read_file_bytes(*env_dir / fx.name);
            CHECK(disk_body == fx.json);
        }
        const auto parsed = qiv::app::parse_root_status_json(fx.json, session);
        if (fx.should_pass) {
            REQUIRE(parsed.has_value());
            CHECK(qiv::app::validate_root_status_snapshot(*parsed).has_value());
            const auto serialized = qiv::app::serialize_root_status_json(*parsed);
            REQUIRE(serialized.has_value());
            CHECK(serialized->size() <= qiv::app::kMaxRootStatusJsonBytes);
            const auto roundtrip = qiv::app::parse_root_status_json(*serialized, session);
            REQUIRE(roundtrip.has_value());
            CHECK(roundtrip->phase == parsed->phase);
            CHECK(roundtrip->error_code == parsed->error_code);
            CHECK(roundtrip->sequence == parsed->sequence);
            if (std::string_view(fx.name) == "stale-runtime.json") {
                CHECK(qiv::app::effective_runtime_state(*parsed, kFixtureNowMs) ==
                      qiv::app::RootRuntimeState::Unknown);
                CHECK(qiv::app::effective_manager_state(*parsed, kFixtureNowMs) ==
                      qiv::app::RootManagerState::Verified);
            }
        } else {
            CHECK_FALSE(parsed.has_value());
        }
    }
}

TEST_CASE("Root status contract rejects duplicate keys, floats, oversize, unknown fields, TTL bounds, replay, and invalid allOf",
          "[root_workspace][phase7b8]") {
    const auto base = make_valid_active_snapshot();
    const auto base_json_res = qiv::app::serialize_root_status_json(base);
    REQUIRE(base_json_res.has_value());
    const std::string base_json = *base_json_res;
    const auto session = make_fixture_session();

    // Valid baseline succeeds.
    REQUIRE(qiv::app::parse_root_status_json(base_json, session).has_value());

    // > 4096 B rejected.
    std::string padded = base_json;
    padded.insert(0u, qiv::app::kMaxRootStatusJsonBytes + 1u - padded.size(), ' ');
    REQUIRE(padded.size() == qiv::app::kMaxRootStatusJsonBytes + 1u);
    CHECK_FALSE(qiv::app::parse_root_status_json(padded, session).has_value());

    // Exact 4096 B with whitespace allowed.
    std::string exact = base_json;
    exact.insert(0u, qiv::app::kMaxRootStatusJsonBytes - exact.size(), ' ');
    REQUIRE(exact.size() == qiv::app::kMaxRootStatusJsonBytes);
    CHECK(qiv::app::parse_root_status_json(exact, session).has_value());

    // Duplicate top-level key and nested key rejected.
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"schema\":1,", "\"schema\":1,\"schema\":1,"), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"source\":\"daemonVersion\",",
                     "\"source\":\"daemonVersion\",\"source\":\"daemonVersion\","),
        session).has_value());

    // Strict unsigned integer syntax: reject float 1.0, leading +, negative, exponent, leading zero.
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"sequence\":11", "\"sequence\":11.0"), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"sequence\":11", "\"sequence\":+11"), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"generation\":7", "\"generation\":-1"), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"sequence\":11", "\"sequence\":1e1"), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"sequence\":11", "\"sequence\":011"), session).has_value());

    // Trailing junk, unknown field, missing field, unpaired surrogate.
    CHECK_FALSE(qiv::app::parse_root_status_json(base_json + "{}", session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"retryable\":false}", "\"retryable\":false,\"extra\":1}"), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"buildId\":\"lab-36\",", ""), session).has_value());
    CHECK_FALSE(qiv::app::parse_root_status_json(
        replace_once(base_json, "\"buildId\":\"lab-36\"", "\"buildId\":\"lab\\uD800\""), session).has_value());

    // TTL bounds: 0 ms and 30001 ms rejected; 30000 ms accepted.
    {
        auto s = base;
        s.runtime.expires_at_ms = s.runtime.observed_at_ms;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.runtime.expires_at_ms = s.runtime.observed_at_ms + qiv::app::kMaxRootObservationTtlMs + 1u;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.runtime.expires_at_ms = s.runtime.observed_at_ms + qiv::app::kMaxRootObservationTtlMs;
        CHECK(qiv::app::validate_root_status_snapshot(s).has_value());
    }

    // Replayed sequence, wrong boot_id, wrong instance_id, wrong generation, future observed, expired active.
    {
        auto replay_session = session;
        replay_session.last_sequence = 11u;
        CHECK_FALSE(qiv::app::parse_root_status_json(base_json, replay_session).has_value());
    }
    {
        auto wrong_boot = session;
        wrong_boot.boot_id = std::string(kOtherBootId);
        CHECK_FALSE(qiv::app::parse_root_status_json(base_json, wrong_boot).has_value());
    }
    {
        auto future_obs = base;
        future_obs.runtime.observed_at_ms = 10001u;
        future_obs.runtime.expires_at_ms = 12000u;
        const auto j = qiv::app::serialize_root_status_json(future_obs);
        REQUIRE(j.has_value());
        CHECK_FALSE(qiv::app::parse_root_status_json(*j, session).has_value());
    }
    {
        auto expired_active = session;
        expired_active.now_ms = 12000u;
        CHECK_FALSE(qiv::app::parse_root_status_json(base_json, expired_active).has_value());
    }

    // All 8 allOf invariants reject invalid combinations.
    {
        auto s = base;
        s.magisk_version = std::nullopt;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::Off;
        s.selected_mode = qiv::app::RootMode::Developer;
        s.running_mode = qiv::app::RootRunningMode::Stopped;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::Degraded;
        s.requested_mode = qiv::app::RootMode::Developer;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::Preparing;
        s.requested_mode = std::nullopt;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::Booting;
        s.requested_mode = qiv::app::RootMode::Stock;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::Verifying;
        s.requested_mode = qiv::app::RootMode::Developer;
        s.running_mode = qiv::app::RootRunningMode::Unknown;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::Restoring;
        s.requested_mode = qiv::app::RootMode::Developer;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }
    {
        auto s = base;
        s.phase = qiv::app::RootPhase::RecoveryRequired;
        s.requested_mode = qiv::app::RootMode::Stock;
        CHECK_FALSE(qiv::app::validate_root_status_snapshot(s).has_value());
    }

    // Sanitized diagnostic omits host paths, keys, and arbitrary app lists.
    const std::string diag = qiv::app::format_sanitized_root_diagnostic(
        base, R"(C:\Users\Secret\key.pem com.example.privateapp)");
    CHECK(diag.find("Users") == std::string::npos);
    CHECK(diag.find("Secret") == std::string::npos);
    CHECK(diag.find("key.pem") == std::string::npos);
    CHECK(diag.find("privateapp") == std::string::npos);
    CHECK(diag.find("redacted") != std::string::npos);
    CHECK(diag.find("phase=active") != std::string::npos);
}

TEST_CASE("RootWorkspaceStore crash before and after pointer replacement preserves invariants",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_crash");
    auto store = fx.make_store();
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());

    const std::string boot1 = qiv::app::generate_instance_uuid();
    auto en = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('a'), boot1);
    REQUIRE(en.has_value());
    REQUIRE(en->pending_generation.has_value());
    const uint64_t gen1 = *en->pending_generation;
    auto c1 = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true);
    REQUIRE(c1.has_value());
    CHECK(c1->selected_mode == qiv::app::RootMode::Developer);
    CHECK(c1->committed_generation == gen1);

    const auto gen1_ud_path =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::to_string(gen1) / "userdata.ext4.img";
    write_file_bytes(gen1_ud_path, "DEV_GEN1_DATA_MODIFIED");

    // Crash BEFORE pointer replace during update to gen2 -> gen1 remains active/selected, gen2 isolated.
    const std::string boot2 = qiv::app::generate_instance_uuid();
    auto up2 = store.begin_update(
        *lock, fx.cfg.instance_uuid, gen1, fx.derived_ramdisk_v2, make_hashes('b'), boot2);
    REQUIRE(up2.has_value());
    REQUIRE(up2->pending_generation.has_value());
    const uint64_t gen2 = *up2->pending_generation;
    CHECK(gen2 > gen1);

    auto fail_before = store.commit_candidate(
        *lock, fx.cfg.instance_uuid, boot2, true, true,
        qiv::app::RootFaultPoint::BeforePointerReplace);
    CHECK_FALSE(fail_before.has_value());

    auto rec_before = store.reconcile_after_crash(*lock, fx.cfg.instance_uuid);
    REQUIRE(rec_before.has_value());
    CHECK(rec_before->selected_mode == qiv::app::RootMode::Developer);
    CHECK(rec_before->committed_generation == gen1);
    CHECK_FALSE(rec_before->pending_generation.has_value());
    CHECK(read_file_bytes(gen1_ud_path) == "DEV_GEN1_DATA_MODIFIED");
    const auto gen2_ud_path =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::to_string(gen2) / "userdata.ext4.img";
    CHECK(std::filesystem::exists(gen2_ud_path));
    CHECK(read_file_bytes(gen2_ud_path) == "DEV_GEN1_DATA_MODIFIED");

    // Crash AFTER pointer replace during update to gen3 -> gen3 kept even with stale operation.json.
    const std::string boot3 = qiv::app::generate_instance_uuid();
    auto up3 = store.begin_update(
        *lock, fx.cfg.instance_uuid, gen1, fx.derived_ramdisk_v2, make_hashes('c'), boot3);
    REQUIRE(up3.has_value());
    REQUIRE(up3->pending_generation.has_value());
    const uint64_t gen3 = *up3->pending_generation;
    CHECK(gen3 > gen2);

    auto fail_after = store.commit_candidate(
        *lock, fx.cfg.instance_uuid, boot3, true, true,
        qiv::app::RootFaultPoint::AfterPointerReplace);
    CHECK_FALSE(fail_after.has_value());
    CHECK(std::filesystem::exists(fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "operation.json"));

    auto rec_after = store.reconcile_after_crash(*lock, fx.cfg.instance_uuid);
    REQUIRE(rec_after.has_value());
    CHECK(rec_after->selected_mode == qiv::app::RootMode::Developer);
    CHECK(rec_after->committed_generation == gen3);
    CHECK(rec_after->last_committed_generation == gen3);
    CHECK_FALSE(rec_after->pending_generation.has_value());
    CHECK_FALSE(std::filesystem::exists(fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "operation.json"));
    CHECK(read_file_bytes(gen1_ud_path) == "DEV_GEN1_DATA_MODIFIED");
    const auto resolved = store.resolve_boot_pair(fx.mgr, "default", fx.stock_ramdisk);
    REQUIRE(resolved.has_value());
    CHECK(resolved->mode == qiv::app::RootMode::Developer);
    CHECK(resolved->generation == gen3);
}

TEST_CASE("Corrupt journal and ambiguous pair preserve both generations and keep offline stock recovery working",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_corrupt");
    auto store = fx.make_store();
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());

    const std::string boot1 = qiv::app::generate_instance_uuid();
    auto en = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('1'), boot1);
    REQUIRE(en.has_value());
    const uint64_t gen1 = *en->pending_generation;
    REQUIRE(store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true).has_value());

    const auto gen1_ud =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::to_string(gen1) / "userdata.ext4.img";
    write_file_bytes(gen1_ud, "GEN1_SENTINEL");

    const std::string boot2 = qiv::app::generate_instance_uuid();
    auto up = store.begin_update(
        *lock, fx.cfg.instance_uuid, gen1, fx.derived_ramdisk_v2, make_hashes('2'), boot2,
        qiv::app::RootFaultPoint::CorruptJournal);
    REQUIRE_FALSE(up.has_value());
    CHECK(up.error().code == qiv::app::RootErrorCode::AmbiguousPair);

    // Prepare gen2 bytes to verify corrupt journal / ambiguous pair never deletes either generation.
    const auto gen2_ud =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" / "99" / "userdata.ext4.img";
    write_file_bytes(gen2_ud, "GEN99_SENTINEL");

    auto insp_corrupt = store.inspect(fx.cfg.instance_uuid);
    REQUIRE(insp_corrupt.has_value());
    CHECK(insp_corrupt->journal_corrupt);
    CHECK(insp_corrupt->phase == qiv::app::RootPhase::RecoveryRequired);
    CHECK(insp_corrupt->error_code == qiv::app::RootErrorCode::AmbiguousPair);

    auto rec_corrupt = store.reconcile_after_crash(*lock, fx.cfg.instance_uuid);
    REQUIRE(rec_corrupt.has_value());
    CHECK(rec_corrupt->phase == qiv::app::RootPhase::RecoveryRequired);
    CHECK(rec_corrupt->error_code == qiv::app::RootErrorCode::AmbiguousPair);
    CHECK(read_file_bytes(gen1_ud) == "GEN1_SENTINEL");
    CHECK(read_file_bytes(gen2_ud) == "GEN99_SENTINEL");

    // Offline stock recovery ignores corrupt .developer/ completely.
    auto stock_pair = store.select_stock_offline(fx.mgr, "default", fx.stock_ramdisk);
    REQUIRE(stock_pair.has_value());
    CHECK(stock_pair->mode == qiv::app::RootMode::Stock);
    CHECK(stock_pair->generation == 0u);
    CHECK(stock_pair->userdata_path == fx.mgr.userdata_path("default"));

    // Ambiguous pointer also preserves both generations and blocks resolve_boot_pair().
    qiv::app::RootStateRecord amb{};
    amb.schema = 1u;
    amb.instance_uuid = fx.cfg.instance_uuid;
    amb.selected_mode = qiv::app::RootMode::Developer;
    amb.generation = gen1;
    amb.last_committed_generation = gen1;
    amb.epoch = 5u;
    amb.ambiguous = true;
    const auto amb_json = qiv::app::serialize_root_state_json(amb);
    REQUIRE(amb_json.has_value());
    write_file_bytes(fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "state.json", *amb_json);
    std::filesystem::remove(fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "operation.json");

    auto resolved = store.resolve_boot_pair(fx.mgr, "default", fx.stock_ramdisk);
    REQUIRE_FALSE(resolved.has_value());
    CHECK(resolved.error().code == qiv::app::RootErrorCode::AmbiguousPair);
    CHECK(read_file_bytes(gen1_ud) == "GEN1_SENTINEL");
    CHECK(read_file_bytes(gen2_ud) == "GEN99_SENTINEL");
    CHECK(store.select_stock_offline(fx.mgr, "default", fx.stock_ramdisk).has_value());
}

TEST_CASE("select_stock_offline returns StockMissing without recreating userdata or touching .developer",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_stock_missing");
    auto store = fx.make_store();
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());

    const std::string boot1 = qiv::app::generate_instance_uuid();
    auto en = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('d'), boot1);
    REQUIRE(en.has_value());
    REQUIRE(store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true).has_value());

    const auto stock_ud = fx.mgr.userdata_path("default");
    std::filesystem::remove(stock_ud);
    REQUIRE_FALSE(std::filesystem::exists(stock_ud));

    auto res = store.select_stock_offline(fx.mgr, "default", fx.stock_ramdisk);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == qiv::app::RootErrorCode::StockMissing);
    CHECK_FALSE(std::filesystem::exists(stock_ud));
    CHECK(fx.mgr.has_developer_workspace(fx.cfg.instance_uuid));
}

TEST_CASE("Retry allocates fresh generation after cancel and reopen reuses last_committed without copying",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_retry_reopen");
    auto store = fx.make_store();
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());

    // First attempt cancelled by matching writer exit; stale exit ignored.
    const std::string boot1 = qiv::app::generate_instance_uuid();
    const std::string stale_boot = qiv::app::generate_instance_uuid();
    auto en1 = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('e'), boot1);
    REQUIRE(en1.has_value());
    const uint64_t orphan_gen = *en1->pending_generation;

    auto stale_exit = store.record_writer_exit(fx.cfg.instance_uuid, stale_boot);
    REQUIRE(stale_exit.has_value());
    CHECK(stale_exit->pending_generation == orphan_gen);

    auto wrong_commit = store.commit_candidate(*lock, fx.cfg.instance_uuid, stale_boot, true, true);
    CHECK_FALSE(wrong_commit.has_value());
    auto missing_sig = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, false);
    CHECK_FALSE(missing_sig.has_value());

    auto real_exit = store.record_writer_exit(fx.cfg.instance_uuid, boot1);
    REQUIRE(real_exit.has_value());
    CHECK_FALSE(store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true).has_value());

    auto rec = store.reconcile_after_crash(*lock, fx.cfg.instance_uuid);
    REQUIRE(rec.has_value());
    CHECK(rec->selected_mode == qiv::app::RootMode::Stock);
    CHECK_FALSE(rec->last_committed_generation.has_value());

    // Retry allocates a fresh generation > orphan_gen without deleting or adopting orphan_gen.
    const std::string boot2 = qiv::app::generate_instance_uuid();
    auto en2 = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v2, fx.template_userdata,
        make_hashes('f'), boot2);
    REQUIRE(en2.has_value());
    REQUIRE(en2->pending_generation.has_value());
    const uint64_t gen2 = *en2->pending_generation;
    CHECK(gen2 > orphan_gen);
    CHECK(std::filesystem::exists(
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::to_string(orphan_gen) / "userdata.ext4.img"));

    REQUIRE(store.commit_candidate(*lock, fx.cfg.instance_uuid, boot2, true, true).has_value());
    const auto gen2_ud =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::to_string(gen2) / "userdata.ext4.img";
    write_file_bytes(gen2_ud, "DEV_GEN2_PERSISTED");

    // Simulate clean return to stock preserving last_committed_generation = gen2.
    qiv::app::RootStateRecord returned_stock{};
    returned_stock.schema = 1u;
    returned_stock.instance_uuid = fx.cfg.instance_uuid;
    returned_stock.selected_mode = qiv::app::RootMode::Stock;
    returned_stock.generation = 0u;
    returned_stock.last_committed_generation = gen2;
    returned_stock.epoch = gen2 + 1u;
    returned_stock.ambiguous = false;
    const auto rs_json = qiv::app::serialize_root_state_json(returned_stock);
    REQUIRE(rs_json.has_value());
    write_file_bytes(fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "state.json", *rs_json);

    // Reopen reuses gen2 directly without copying or wiping userdata.
    const std::string boot3 = qiv::app::generate_instance_uuid();
    auto reopened = store.begin_reopen(*lock, fx.cfg.instance_uuid, gen2, boot3);
    REQUIRE(reopened.has_value());
    CHECK(reopened->pending_generation == gen2);
    CHECK(reopened->selected_mode == qiv::app::RootMode::Stock); // stays stock until commit

    auto committed_reopen = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot3, true, true);
    REQUIRE(committed_reopen.has_value());
    CHECK(committed_reopen->selected_mode == qiv::app::RootMode::Developer);
    CHECK(committed_reopen->committed_generation == gen2);
    CHECK(read_file_bytes(gen2_ud) == "DEV_GEN2_PERSISTED");
}

TEST_CASE("evaluate_resume enters Degraded without mutating developer userdata and remove requires unlocked instance",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_degraded_remove");
    auto store = fx.make_store();
    const auto stock_ud = fx.mgr.userdata_path("default");
    const std::string stock_bytes = read_file_bytes(stock_ud);

    {
        auto lock = fx.mgr.acquire_lock("default");
        REQUIRE(lock.has_value());

        const std::string boot1 = qiv::app::generate_instance_uuid();
        auto en = store.begin_enable(
            *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
            make_hashes('9'), boot1);
        REQUIRE(en.has_value());
        const uint64_t gen1 = *en->pending_generation;
        REQUIRE(store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true).has_value());

        const auto gen1_ud =
            fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
            std::to_string(gen1) / "userdata.ext4.img";
        write_file_bytes(gen1_ud, "DEV_USERDATA_MUST_SURVIVE");

        auto degraded = store.evaluate_resume(fx.cfg.instance_uuid, true, false);
        REQUIRE(degraded.has_value());
        CHECK(degraded->phase == qiv::app::RootPhase::Degraded);
        CHECK(degraded->error_code == qiv::app::RootErrorCode::ManagerUnavailable);
        CHECK(degraded->committed_generation == gen1);
        CHECK(read_file_bytes(gen1_ud) == "DEV_USERDATA_MUST_SURVIVE");

        // Second lock attempt / remove while lock held fails Busy.
        auto busy_rm = store.remove_developer_workspace(fx.mgr, "default");
        REQUIRE_FALSE(busy_rm.has_value());
        CHECK(busy_rm.error().code == qiv::app::RootErrorCode::Busy);
        CHECK(fx.mgr.has_developer_workspace(fx.cfg.instance_uuid));
    }

    // Released lock allows explicit removal while leaving Stock untouched.
    auto ok_rm = store.remove_developer_workspace(fx.mgr, "default");
    REQUIRE(ok_rm.has_value());
    CHECK_FALSE(fx.mgr.has_developer_workspace(fx.cfg.instance_uuid));
    CHECK(read_file_bytes(stock_ud) == stock_bytes);
}

TEST_CASE("RootWorkspaceStore rejects reparse point under .developer directory",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_reparse");
    const auto decoy_dir = fx.tmp.path / "decoy_target";
    std::filesystem::create_directories(decoy_dir);
    std::filesystem::create_directories(fx.mgr.developer_root());
    const auto junction_ws = fx.mgr.developer_instance_dir(fx.cfg.instance_uuid);
    REQUIRE(create_dir_junction(junction_ws, decoy_dir));
    fx.tmp.junctions.push_back(junction_ws);

    auto store = fx.make_store();
    CHECK_FALSE(store.inspect(fx.cfg.instance_uuid).has_value());
    CHECK_FALSE(store.remove_developer_workspace(fx.mgr, "default").has_value());
}

TEST_CASE("RootWorkspaceStore hardening: unicode dirnames, monotonic reopen epoch, stale commit checks, stock ramdisk validation, nonexistent remove",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_harden");
    auto store = fx.make_store();

    // Nonexistent remove returns StockMissing and never creates an orphan directory or lock file.
    auto rm_missing = store.remove_developer_workspace(fx.mgr, "nonexistent");
    REQUIRE_FALSE(rm_missing.has_value());
    CHECK(rm_missing.error().code == qiv::app::RootErrorCode::StockMissing);
    CHECK_FALSE(std::filesystem::exists(fx.mgr.instance_dir("nonexistent")));

    // select_stock_offline validates stock_ramdisk exists and is a regular non-reparse file.
    auto missing_rd = store.select_stock_offline(fx.mgr, "default", fx.tmp.path / "missing.cpio.gz");
    REQUIRE_FALSE(missing_rd.has_value());
    CHECK(missing_rd.error().code == qiv::app::RootErrorCode::StockMissing);
    auto dir_rd = store.select_stock_offline(fx.mgr, "default", fx.tmp.path);
    REQUIRE_FALSE(dir_rd.has_value());
    CHECK(dir_rd.error().code == qiv::app::RootErrorCode::Incompatible);

    // Enable & commit gen1.
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());
    const std::string boot1 = qiv::app::generate_instance_uuid();
    auto en = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('4'), boot1);
    REQUIRE(en.has_value());
    const uint64_t gen1 = *en->pending_generation;
    auto c1 = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true);
    REQUIRE(c1.has_value());
    CHECK(c1->committed_generation == gen1);

    // Non-ASCII Unicode filename/directory inside generations/ must never crash/terminate directory scan.
    const auto unicode_dir =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::filesystem::path(L"caf\u00e9_\u65e5\u672c\u8a9e");
    std::error_code ec;
    std::filesystem::create_directories(unicode_dir, ec);
    REQUIRE_FALSE(ec);
    const auto unicode_file =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::filesystem::path(L"note_\u03a9.txt");
    write_file_bytes(unicode_file, "unicode-safe");

    // Return to Stock preserving last_committed_generation = gen1, epoch = gen1 + 1.
    const uint64_t stock_epoch = gen1 + 1u;
    qiv::app::RootStateRecord stock_state{};
    stock_state.schema = 1u;
    stock_state.instance_uuid = fx.cfg.instance_uuid;
    stock_state.selected_mode = qiv::app::RootMode::Stock;
    stock_state.generation = 0u;
    stock_state.last_committed_generation = gen1;
    stock_state.epoch = stock_epoch;
    stock_state.ambiguous = false;
    const auto stock_json = qiv::app::serialize_root_state_json(stock_state);
    REQUIRE(stock_json.has_value());
    write_file_bytes(fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "state.json", *stock_json);

    // Crash BEFORE pointer replace during begin_reopen must advance state.json epoch monotonically.
    const std::string boot2 = qiv::app::generate_instance_uuid();
    auto reopen = store.begin_reopen(*lock, fx.cfg.instance_uuid, gen1, boot2);
    REQUIRE(reopen.has_value());
    const uint64_t reopen_epoch = reopen->epoch;
    CHECK(reopen_epoch > stock_epoch);
    CHECK_FALSE(store.commit_candidate(
        *lock, fx.cfg.instance_uuid, boot2, true, true,
        qiv::app::RootFaultPoint::BeforePointerReplace).has_value());

    auto rec = store.reconcile_after_crash(*lock, fx.cfg.instance_uuid);
    REQUIRE(rec.has_value());
    CHECK(rec->selected_mode == qiv::app::RootMode::Stock);
    CHECK(rec->last_committed_generation == gen1);
    CHECK(rec->epoch == reopen_epoch);

    // commit_candidate rejects stale op.epoch <= state.epoch and mismatched op.kind/source_generation.
    const auto op_path = fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "operation.json";
    {
        qiv::app::RootOperationRecord stale_op{};
        stale_op.schema = 1u;
        stale_op.instance_uuid = fx.cfg.instance_uuid;
        stale_op.kind = qiv::app::RootOperationKind::Reopen;
        stale_op.epoch = reopen_epoch; // equal to state.epoch -> stale!
        stale_op.candidate_generation = gen1;
        stale_op.source_generation = 0u;
        stale_op.boot_id = boot2;
        stale_op.stage = qiv::app::RootOperationStage::Published;
        const auto op_json = qiv::app::serialize_root_operation_json(stale_op);
        REQUIRE(op_json.has_value());
        write_file_bytes(op_path, *op_json);
        auto res = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot2, true, true);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::Busy);
    }
    {
        qiv::app::RootOperationRecord wrong_kind{};
        wrong_kind.schema = 1u;
        wrong_kind.instance_uuid = fx.cfg.instance_uuid;
        wrong_kind.kind = qiv::app::RootOperationKind::Update;
        wrong_kind.epoch = reopen_epoch + 1u;
        wrong_kind.candidate_generation = gen1 + 5u;
        wrong_kind.source_generation = gen1;
        wrong_kind.boot_id = boot2;
        wrong_kind.stage = qiv::app::RootOperationStage::Published;
        const auto op_json = qiv::app::serialize_root_operation_json(wrong_kind);
        REQUIRE(op_json.has_value());
        write_file_bytes(op_path, *op_json);
        auto res = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot2, true, true);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::AmbiguousPair);
    }
    {
        // Enable/Retry conflicts when last_committed_generation != 0.
        qiv::app::RootOperationRecord bad_retry{};
        bad_retry.schema = 1u;
        bad_retry.instance_uuid = fx.cfg.instance_uuid;
        bad_retry.kind = qiv::app::RootOperationKind::Retry;
        bad_retry.epoch = reopen_epoch + 2u;
        bad_retry.candidate_generation = gen1 + 6u;
        bad_retry.source_generation = 0u;
        bad_retry.boot_id = boot2;
        bad_retry.stage = qiv::app::RootOperationStage::Published;
        const auto op_json = qiv::app::serialize_root_operation_json(bad_retry);
        REQUIRE(op_json.has_value());
        write_file_bytes(op_path, *op_json);
        auto res = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot2, true, true);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::AmbiguousPair);
    }

    // record_writer_exit after operation.json deletion must never resurrect operation.json.
    std::filesystem::remove(op_path);
    auto exit_noop = store.record_writer_exit(fx.cfg.instance_uuid, boot2);
    REQUIRE(exit_noop.has_value());
    CHECK_FALSE(std::filesystem::exists(op_path));
}

TEST_CASE("win32_op_file_is_absent fails closed on non-absence Win32 errors",
          "[root_workspace][phase7b8]") {
    using qiv::app::win32_op_file_is_absent;

    CHECK(win32_op_file_is_absent(INVALID_FILE_ATTRIBUTES, ERROR_FILE_NOT_FOUND));
    CHECK(win32_op_file_is_absent(INVALID_FILE_ATTRIBUTES, ERROR_PATH_NOT_FOUND));

    CHECK_FALSE(win32_op_file_is_absent(INVALID_FILE_ATTRIBUTES, ERROR_ACCESS_DENIED));
    CHECK_FALSE(win32_op_file_is_absent(INVALID_FILE_ATTRIBUTES, ERROR_SHARING_VIOLATION));
    CHECK_FALSE(win32_op_file_is_absent(INVALID_FILE_ATTRIBUTES, ERROR_LOCK_VIOLATION));
    CHECK_FALSE(win32_op_file_is_absent(INVALID_FILE_ATTRIBUTES, ERROR_IO_DEVICE));

    CHECK_FALSE(win32_op_file_is_absent(FILE_ATTRIBUTE_NORMAL, ERROR_SUCCESS));
    CHECK_FALSE(win32_op_file_is_absent(FILE_ATTRIBUTE_NORMAL, ERROR_FILE_NOT_FOUND));
}

TEST_CASE("Monotonic generation guards reject regressive Update and inconsistent state.json",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_monotonic");
    auto store = fx.make_store();
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());

    // validate_root_state_record() and parse_root_state_json() reject lastCommittedGeneration < generation.
    {
        qiv::app::RootStateRecord bad{};
        bad.schema = 1u;
        bad.instance_uuid = fx.cfg.instance_uuid;
        bad.selected_mode = qiv::app::RootMode::Developer;
        bad.generation = 5u;
        bad.last_committed_generation = 4u;
        bad.epoch = 5u;
        bad.ambiguous = false;
        CHECK_FALSE(qiv::app::validate_root_state_record(bad).has_value());
        CHECK_FALSE(qiv::app::serialize_root_state_json(bad).has_value());

        const std::string bad_json =
            std::string(R"({"schema":1,"instanceUuid":")") + fx.cfg.instance_uuid +
            R"(","selectedMode":"developer","generation":5,"lastCommittedGeneration":4,"epoch":5,"ambiguous":false})";
        CHECK_FALSE(qiv::app::parse_root_state_json(bad_json).has_value());

        bad.last_committed_generation = 5u;
        CHECK(qiv::app::validate_root_state_record(bad).has_value());
        bad.last_committed_generation = 6u;
        CHECK(qiv::app::validate_root_state_record(bad).has_value());
    }

    // Enable & commit gen1, then update & commit gen2.
    const std::string boot1 = qiv::app::generate_instance_uuid();
    auto en = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('1'), boot1);
    REQUIRE(en.has_value());
    const uint64_t gen1 = *en->pending_generation;
    REQUIRE(store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true).has_value());

    const std::string boot2 = qiv::app::generate_instance_uuid();
    auto up = store.begin_update(
        *lock, fx.cfg.instance_uuid, gen1, fx.derived_ramdisk_v2, make_hashes('2'), boot2);
    REQUIRE(up.has_value());
    const uint64_t gen2 = *up->pending_generation;
    REQUIRE(gen2 > gen1);
    auto c2 = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot2, true, true);
    REQUIRE(c2.has_value());
    REQUIRE(c2->committed_generation == gen2);

    const auto op_path = fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "operation.json";
    const std::string boot3 = qiv::app::generate_instance_uuid();
    {
        // Older candidate generation (< st.generation) with higher epoch must be rejected by commit_candidate().
        qiv::app::RootOperationRecord regressive{};
        regressive.schema = 1u;
        regressive.instance_uuid = fx.cfg.instance_uuid;
        regressive.kind = qiv::app::RootOperationKind::Update;
        regressive.epoch = c2->epoch + 10u;
        regressive.candidate_generation = gen1;
        regressive.source_generation = gen2;
        regressive.boot_id = boot3;
        regressive.stage = qiv::app::RootOperationStage::Published;
        const auto op_json = qiv::app::serialize_root_operation_json(regressive);
        REQUIRE(op_json.has_value());
        write_file_bytes(op_path, *op_json);
        auto res = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot3, true, true);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::AmbiguousPair);
        CHECK(res.error().message.find("does not advance") != std::string::npos);
    }
    {
        // Equal candidate generation (== st.generation) with higher epoch must fail closed too.
        const std::string eq_json =
            std::string(R"({"schema":1,"instanceUuid":")") + fx.cfg.instance_uuid +
            R"(","kind":"update","epoch":)" + std::to_string(c2->epoch + 11u) +
            R"(,"candidateGeneration":)" + std::to_string(gen2) +
            R"(,"sourceGeneration":)" + std::to_string(gen2) +
            R"(,"bootId":")" + boot3 + R"(","stage":"published","writerExited":false})";
        CHECK_FALSE(qiv::app::parse_root_operation_json(eq_json).has_value());
        write_file_bytes(op_path, eq_json);
        auto res = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot3, true, true);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::AmbiguousPair);
    }
}

TEST_CASE("InstanceLock binds to instance id and UUID and RootWorkspaceStore rejects cross-instance locks",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_lock_bind");
    auto store = fx.make_store();

    auto inst_b_res = fx.mgr.create_instance("Second", fx.template_userdata);
    REQUIRE(inst_b_res.has_value());
    const auto inst_b = *inst_b_res;
    REQUIRE(qiv::app::is_valid_instance_uuid(inst_b.instance_uuid));
    REQUIRE(inst_b.instance_uuid != fx.cfg.instance_uuid);

    auto lock_a = fx.mgr.acquire_lock("default");
    REQUIRE(lock_a.has_value());
    CHECK(lock_a->valid());
    CHECK(lock_a->instance_id() == "default");
    CHECK(lock_a->instance_uuid() == fx.cfg.instance_uuid);
    CHECK(lock_a->lock_path() == fx.mgr.lock_path("default"));

    // Move semantics transfer binding and clear moved-from state.
    qiv::app::InstanceLock moved_a = std::move(*lock_a);
    CHECK_FALSE(lock_a->valid());
    CHECK(lock_a->instance_id().empty());
    CHECK(lock_a->instance_uuid().empty());
    CHECK(moved_a.valid());
    CHECK(moved_a.instance_id() == "default");
    CHECK(moved_a.instance_uuid() == fx.cfg.instance_uuid);

    const std::string boot_b = qiv::app::generate_instance_uuid();
    auto en_wrong = store.begin_enable(
        moved_a, fx.mgr, inst_b.id, fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('a'), boot_b);
    REQUIRE_FALSE(en_wrong.has_value());
    CHECK(en_wrong.error().code == qiv::app::RootErrorCode::Busy);

    auto up_wrong = store.begin_update(
        moved_a, inst_b.instance_uuid, 1u, fx.derived_ramdisk_v2, make_hashes('b'), boot_b);
    REQUIRE_FALSE(up_wrong.has_value());
    CHECK(up_wrong.error().code == qiv::app::RootErrorCode::Busy);

    auto reopen_wrong = store.begin_reopen(moved_a, inst_b.instance_uuid, 1u, boot_b);
    REQUIRE_FALSE(reopen_wrong.has_value());
    CHECK(reopen_wrong.error().code == qiv::app::RootErrorCode::Busy);

    auto commit_wrong = store.commit_candidate(moved_a, inst_b.instance_uuid, boot_b, true, true);
    REQUIRE_FALSE(commit_wrong.has_value());
    CHECK(commit_wrong.error().code == qiv::app::RootErrorCode::Busy);

    auto rec_wrong = store.reconcile_after_crash(moved_a, inst_b.instance_uuid);
    REQUIRE_FALSE(rec_wrong.has_value());
    CHECK(rec_wrong.error().code == qiv::app::RootErrorCode::Busy);

    // Prepare a real pending workspace on Instance B using its own lock; Instance A's lock must still fail Busy.
    {
        auto lock_b = fx.mgr.acquire_lock(inst_b.id);
        REQUIRE(lock_b.has_value());
        auto en_b = store.begin_enable(
            *lock_b, fx.mgr, inst_b.id, fx.derived_ramdisk_v1, fx.template_userdata,
            make_hashes('c'), boot_b);
        REQUIRE(en_b.has_value());
        auto commit_wrong_live = store.commit_candidate(moved_a, inst_b.instance_uuid, boot_b, true, true);
        REQUIRE_FALSE(commit_wrong_live.has_value());
        CHECK(commit_wrong_live.error().code == qiv::app::RootErrorCode::Busy);
    }

    // acquire_lock() must NOT mutate instance.json when instance_uuid is absent.
    const std::string legacy_id = "legacy-no-uuid";
    const auto legacy_cfg_path = fx.mgr.config_path(legacy_id);
    const std::string legacy_json = R"({"id":"legacy-no-uuid","name":"Legacy"})";
    write_file_bytes(legacy_cfg_path, legacy_json);
    write_file_bytes(fx.mgr.userdata_path(legacy_id), "LEGACY_UD");
    auto legacy_lock = fx.mgr.acquire_lock(legacy_id);
    REQUIRE(legacy_lock.has_value());
    CHECK(legacy_lock->instance_id() == legacy_id);
    CHECK(legacy_lock->instance_uuid().empty());
    CHECK(read_file_bytes(legacy_cfg_path) == legacy_json);
    auto legacy_en = store.begin_enable(
        *legacy_lock, fx.mgr, legacy_id, fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('d'), boot_b);
    REQUIRE_FALSE(legacy_en.has_value());
    CHECK(legacy_en.error().code == qiv::app::RootErrorCode::Busy);
    CHECK(read_file_bytes(legacy_cfg_path) == legacy_json);

    // release() clears identity binding.
    moved_a.release();
    CHECK_FALSE(moved_a.valid());
    CHECK(moved_a.instance_id().empty());
    CHECK(moved_a.instance_uuid().empty());
}

TEST_CASE("parse_guest_uptime_ms parses /proc/uptime cleanly and rejects malformed output",
          "[root_workspace][phase7b8]") {
    {
        auto r = qiv::app::parse_guest_uptime_ms("123.45 456.78\n");
        REQUIRE(r.has_value());
        CHECK(*r == 123450u);
    }
    {
        auto r = qiv::app::parse_guest_uptime_ms("0.00 0.00");
        REQUIRE(r.has_value());
        CHECK(*r == 0u);
    }
    {
        auto r = qiv::app::parse_guest_uptime_ms("123.4 0");
        REQUIRE(r.has_value());
        CHECK(*r == 123400u);
    }
    {
        auto r = qiv::app::parse_guest_uptime_ms("123.456 0");
        REQUIRE(r.has_value());
        CHECK(*r == 123456u);
    }
    {
        auto r = qiv::app::parse_guest_uptime_ms("42 99");
        REQUIRE(r.has_value());
        CHECK(*r == 42000u);
    }
    {
        auto r = qiv::app::parse_guest_uptime_ms("12.34567 0.00\n");
        REQUIRE(r.has_value());
        CHECK(*r == 12345u);
    }
    // Reject malformed inputs and overflow (> UINT64_MAX / 1000).
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("   \n").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("-1.00 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("+1.00 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("abc 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("12. 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms(".50 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("12.3a 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("18446744073709552.00 0.00").has_value());
    CHECK_FALSE(qiv::app::parse_guest_uptime_ms("18446744073709551.616 0.00").has_value());
    {
        auto r = qiv::app::parse_guest_uptime_ms("18446744073709551.615 0.00");
        REQUIRE(r.has_value());
        CHECK(*r == UINT64_MAX);
    }
}

TEST_CASE("build_readonly_status_push_payload enforces 4096 B schema v1 cap and strict loopback serial",
          "[root_workspace][phase7b8]") {
    const auto base = make_valid_active_snapshot();
    const auto expected_json = qiv::app::serialize_root_status_json(base);
    REQUIRE(expected_json.has_value());

    {
        auto res = qiv::app::build_readonly_status_push_payload(base, "127.0.0.1:5555");
        REQUIRE(res.has_value());
        CHECK(*res == *expected_json);
        CHECK(res->size() <= qiv::app::kMaxRootStatusJsonBytes);
    }

    // Invalid snapshot rejected.
    {
        auto bad = base;
        bad.magisk_version = std::nullopt;
        auto res = qiv::app::build_readonly_status_push_payload(bad, "127.0.0.1:5555");
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::Incompatible);
    }

    // Oversized (> 4096 B) payload rejected.
    {
        auto huge = base;
        huge.build_id.assign(qiv::app::kMaxRootStatusJsonBytes + 32u, 'a');
        auto res = qiv::app::build_readonly_status_push_payload(huge, "127.0.0.1:5555");
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::Incompatible);
    }

    // Non-loopback and shell-metacharacter serials rejected.
    for (std::string_view bad_serial : {
             std::string_view{""},
             std::string_view{"0.0.0.0:5555"},
             std::string_view{"192.168.1.10:5555"},
             std::string_view{"localhost:5555"},
             std::string_view{"[::1]:5555"},
             std::string_view{"127.0.0.1:0"},
             std::string_view{"127.0.0.1:65536"},
             std::string_view{"127.0.0.1:05555"},
             std::string_view{"127.0.0.1:"},
             std::string_view{"127.0.0.1:5555;id"},
             std::string_view{"127.0.0.1:5555$(id)"},
             std::string_view{"127.0.0.1:5555\nid"},
             std::string_view{"127.0.0.1:5555 "},
             std::string_view{" 127.0.0.1:5555"},
             std::string_view{"emulator-5554"},
         }) {
        INFO("bad_serial=" << bad_serial);
        auto res = qiv::app::build_readonly_status_push_payload(base, bad_serial);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == qiv::app::RootErrorCode::Incompatible);
    }
}

TEST_CASE("RootWorkspaceStore switch_to_stock flips selected_mode to Stock and preserves generation for begin_reopen",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_switch_stock");
    auto store = fx.make_store();
    const auto lock = fx.mgr.acquire_lock("default");
    REQUIRE(lock.has_value());

    // Commit gen1 developer workspace and write a sentinel into developer userdata.
    const std::string boot1 = qiv::app::generate_instance_uuid();
    auto en = store.begin_enable(
        *lock, fx.mgr, "default", fx.derived_ramdisk_v1, fx.template_userdata,
        make_hashes('a'), boot1);
    REQUIRE(en.has_value());
    const uint64_t gen1 = *en->pending_generation;
    auto c1 = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot1, true, true);
    REQUIRE(c1.has_value());
    const uint64_t dev_epoch = c1->epoch;
    CHECK(c1->selected_mode == qiv::app::RootMode::Developer);

    const auto gen1_ud =
        fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "generations" /
        std::to_string(gen1) / "userdata.ext4.img";
    write_file_bytes(gen1_ud, "DEV_PERSISTED_DATA");

    // Reject invalid lock.
    const qiv::app::InstanceLock empty_lock;
    auto bad_lock_res = store.switch_to_stock(empty_lock, fx.cfg.instance_uuid);
    REQUIRE_FALSE(bad_lock_res.has_value());
    CHECK(bad_lock_res.error().code == qiv::app::RootErrorCode::Busy);

    // Switch back to Stock preserving gen1 and incrementing epoch.
    auto sw = store.switch_to_stock(*lock, fx.cfg.instance_uuid);
    REQUIRE(sw.has_value());
    CHECK(sw->selected_mode == qiv::app::RootMode::Stock);
    CHECK_FALSE(sw->committed_generation.has_value());
    CHECK(sw->last_committed_generation == gen1);
    CHECK(sw->epoch > dev_epoch);
    CHECK(sw->phase == qiv::app::RootPhase::Off);
    CHECK(read_file_bytes(gen1_ud) == "DEV_PERSISTED_DATA");

    auto boot_pair = store.resolve_boot_pair(fx.mgr, "default", fx.stock_ramdisk);
    REQUIRE(boot_pair.has_value());
    CHECK(boot_pair->mode == qiv::app::RootMode::Stock);

    // Reopen gen1 cleanly after switching to Stock.
    const std::string boot2 = qiv::app::generate_instance_uuid();
    auto ro = store.begin_reopen(*lock, fx.cfg.instance_uuid, gen1, boot2);
    REQUIRE(ro.has_value());
    CHECK(ro->pending_generation == gen1);
    auto c2 = store.commit_candidate(*lock, fx.cfg.instance_uuid, boot2, true, true);
    REQUIRE(c2.has_value());
    CHECK(c2->selected_mode == qiv::app::RootMode::Developer);
    CHECK(c2->committed_generation == gen1);
    CHECK(read_file_bytes(gen1_ud) == "DEV_PERSISTED_DATA");

    // Corrupt operation journal fails closed without deleting generations.
    const auto op_path = fx.mgr.developer_instance_dir(fx.cfg.instance_uuid) / "operation.json";
    write_file_bytes(op_path, "{corrupt");
    auto corrupt_sw = store.switch_to_stock(*lock, fx.cfg.instance_uuid);
    REQUIRE_FALSE(corrupt_sw.has_value());
    CHECK(corrupt_sw.error().code == qiv::app::RootErrorCode::AmbiguousPair);
    CHECK(read_file_bytes(gen1_ud) == "DEV_PERSISTED_DATA");
}

TEST_CASE("RootWorkspaceStore clear_live_status_snapshot deletes regular file and refuses junction parent",
          "[root_workspace][phase7b8]") {
    WorkspaceFixture fx("qiv_root_clear_live_chain");
    auto store = fx.make_store();

    // 1. Valid snapshot is cleared cleanly.
    const auto ws_dir = fx.mgr.developer_instance_dir(fx.cfg.instance_uuid);
    const auto snap_path = ws_dir / "live_status.json";
    write_file_bytes(snap_path, "{\"schema\":1}");
    REQUIRE(std::filesystem::is_regular_file(snap_path));
    store.clear_live_status_snapshot(fx.cfg.instance_uuid);
    CHECK_FALSE(std::filesystem::exists(snap_path));

    // 2. Junction parent under .developer/<uuid> refuses deletion so decoy target survives.
    const auto decoy_dir = fx.tmp.path / "decoy_live_target";
    const auto decoy_snap = decoy_dir / "live_status.json";
    write_file_bytes(decoy_snap, "{\"schema\":1}");
    std::error_code ec;
    std::filesystem::remove_all(ws_dir, ec);
    REQUIRE(create_dir_junction(ws_dir, decoy_dir));
    fx.tmp.junctions.push_back(ws_dir);

    store.clear_live_status_snapshot(fx.cfg.instance_uuid);
    CHECK(std::filesystem::is_regular_file(decoy_snap));
}

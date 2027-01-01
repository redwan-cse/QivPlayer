// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "app/cli_mode.hpp"
#include "app/instance_manager.hpp"
#include "app/root_catalog.hpp"
#include "app/root_controller.hpp"
#include "app/root_status_contract.hpp"
#include "app/root_workspace.hpp"

#include <Windows.h>
#include <bcrypt.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <thread>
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

std::vector<uint8_t> make_pattern(size_t size, uint8_t seed) {
    std::vector<uint8_t> buf(size);
    for (size_t i = 0u; i < size; ++i) {
        buf[i] = static_cast<uint8_t>((seed + (i * 31u)) & 0xFFu);
    }
    return buf;
}

void write_bytes(const std::filesystem::path& p, std::span<const uint8_t> data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    REQUIRE_FALSE(ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    REQUIRE(ofs.good());
}

bool write_bytes_plain(const std::filesystem::path& p, std::span<const uint8_t> data) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    return ofs.good();
}

std::string sha256_hex(std::span<const uint8_t> data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    REQUIRE(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0u) == 0);
    BCRYPT_HASH_HANDLE hash = nullptr;
    REQUIRE(BCryptCreateHash(alg, &hash, nullptr, 0u, nullptr, 0u, 0u) == 0);
    if (!data.empty()) {
        REQUIRE(BCryptHashData(
                    hash,
                    const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(data.data())),
                    static_cast<ULONG>(data.size()),
                    0u) == 0);
    }
    std::array<uint8_t, 32> digest{};
    REQUIRE(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0u) == 0);
    (void)BCryptDestroyHash(hash);
    (void)BCryptCloseAlgorithmProvider(alg, 0u);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64u);
    for (uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

bool wait_controller_idle(
    const qiv::app::RootActivationController& ctrl,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!ctrl.status().in_progress) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return !ctrl.status().in_progress;
}

void append_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void append_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void append_u64_le(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

void append_u32_prefixed(std::vector<uint8_t>& out, std::span<const uint8_t> bytes) {
    append_u32_le(out, static_cast<uint32_t>(bytes.size()));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

struct MinimalApkFixture {
    std::vector<uint8_t> bytes;
    std::string apk_sha256;
    std::string signer_sha256;
};

MinimalApkFixture build_minimal_valid_magisk_apk() {
    static constexpr std::array<std::string_view, 7> kElfs = {
        "lib/x86_64/libbootctl.so",
        "lib/x86_64/libbusybox.so",
        "lib/x86_64/libinit-ld.so",
        "lib/x86_64/libmagisk.so",
        "lib/x86_64/libmagiskboot.so",
        "lib/x86_64/libmagiskinit.so",
        "lib/x86_64/libmagiskpolicy.so",
    };
    const std::vector<uint8_t> cert = {
        0x30u, 0x0Eu, 0x02u, 0x01u, 0x07u, 'Q', 'I', 'V', 'T', 'E', 'S', 'T', '0', '1',
    };
    const std::array<uint8_t, 4> fake = {1u, 2u, 3u, 4u};
    std::vector<uint8_t> digests;
    append_u32_prefixed(digests, fake);
    std::vector<uint8_t> certs_buf;
    append_u32_prefixed(certs_buf, cert);
    std::vector<uint8_t> signed_data;
    append_u32_prefixed(signed_data, digests);
    append_u32_prefixed(signed_data, certs_buf);
    append_u32_le(signed_data, 0u);
    std::vector<uint8_t> signer;
    append_u32_prefixed(signer, signed_data);
    append_u32_prefixed(signer, fake);
    append_u32_prefixed(signer, fake);
    std::vector<uint8_t> signers;
    append_u32_prefixed(signers, signer);
    std::vector<uint8_t> v2_val;
    append_u32_prefixed(v2_val, signers);

    std::vector<uint8_t> out;
    std::vector<uint32_t> local_offsets;
    for (std::string_view name : kElfs) {
        local_offsets.push_back(static_cast<uint32_t>(out.size()));
        append_u32_le(out, 0x04034b50u);
        append_u16_le(out, 20u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u32_le(out, 0u);
        append_u32_le(out, 4u);
        append_u32_le(out, 4u);
        append_u16_le(out, static_cast<uint16_t>(name.size()));
        append_u16_le(out, 0u);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), fake.begin(), fake.end());
    }
    std::vector<uint8_t> pairs;
    append_u64_le(pairs, 4ULL + static_cast<uint64_t>(v2_val.size()));
    append_u32_le(pairs, 0x7109871au);
    pairs.insert(pairs.end(), v2_val.begin(), v2_val.end());
    const uint64_t block_size = static_cast<uint64_t>(pairs.size()) + 24ULL;
    append_u64_le(out, block_size);
    out.insert(out.end(), pairs.begin(), pairs.end());
    append_u64_le(out, block_size);
    static constexpr std::string_view kMagic = "APK Sig Block 42";
    out.insert(out.end(), kMagic.begin(), kMagic.end());

    const uint32_t cd_off = static_cast<uint32_t>(out.size());
    for (size_t i = 0u; i < kElfs.size(); ++i) {
        const std::string_view name = kElfs[i];
        append_u32_le(out, 0x02014b50u);
        append_u16_le(out, 20u);
        append_u16_le(out, 20u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u32_le(out, 0u);
        append_u32_le(out, 4u);
        append_u32_le(out, 4u);
        append_u16_le(out, static_cast<uint16_t>(name.size()));
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u16_le(out, 0u);
        append_u32_le(out, 0u);
        append_u32_le(out, local_offsets[i]);
        out.insert(out.end(), name.begin(), name.end());
    }
    const uint32_t cd_sz = static_cast<uint32_t>(out.size()) - cd_off;
    append_u32_le(out, 0x06054b50u);
    append_u16_le(out, 0u);
    append_u16_le(out, 0u);
    append_u16_le(out, static_cast<uint16_t>(kElfs.size()));
    append_u16_le(out, static_cast<uint16_t>(kElfs.size()));
    append_u32_le(out, cd_sz);
    append_u32_le(out, cd_off);
    append_u16_le(out, 0u);

    return MinimalApkFixture{
        .bytes = out,
        .apk_sha256 = sha256_hex(out),
        .signer_sha256 = sha256_hex(cert),
    };
}

} // namespace

TEST_CASE(
    "is_safe_guest_apk_path allows Android 11-16 obfuscated paths and rejects traversal or shell chars",
    "[root_controller][phase7b8]") {
    using qiv::app::is_safe_guest_apk_path;

    CHECK(is_safe_guest_apk_path("/data/app/~~AbCdEf1234==/com.topjohnwu.magisk-XyZ_56-==/base.apk"));
    CHECK(is_safe_guest_apk_path("/data/app/com.topjohnwu.magisk-1/base.apk"));
    CHECK_FALSE(is_safe_guest_apk_path(""));
    CHECK_FALSE(is_safe_guest_apk_path("/system/app/Magisk/Magisk.apk"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/pkg/base.so"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/../secret/base.apk"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app//~~abc==/pkg/base.apk"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/pkg/base.apk;id"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/pkg/base.apk$(id)"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/pkg/base.apk\n"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/pkg\\base.apk"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/~~abc==/pkg with space/base.apk"));
    CHECK_FALSE(is_safe_guest_apk_path("/data/app/" + std::string(260u, 'a') + ".apk"));
}

TEST_CASE(
    "is_developer_root_allowed_for_launch rejects headless and every raw override",
    "[root_controller][phase7b8]") {
    using qiv::app::DeveloperLaunchEligibilityInputs;
    using qiv::app::is_developer_root_allowed_for_launch;
    using qiv::app::LaunchMode;

    const DeveloperLaunchEligibilityInputs base{.launch_mode = LaunchMode::Emulator};
    CHECK(is_developer_root_allowed_for_launch(base));

    CHECK_FALSE(is_developer_root_allowed_for_launch({.launch_mode = LaunchMode::Manager}));
    CHECK_FALSE(is_developer_root_allowed_for_launch({.launch_mode = LaunchMode::Settings}));
    CHECK_FALSE(is_developer_root_allowed_for_launch({.launch_mode = LaunchMode::LocationPicker}));
    CHECK_FALSE(is_developer_root_allowed_for_launch({.launch_mode = LaunchMode::CliUtility}));

    auto with_override = base;
    with_override.headless = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_userdata_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_kernel_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_initramfs_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_cmdline_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_blk_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_gms_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));

    with_override = base;
    with_override.has_explicit_android_dir_override = true;
    CHECK_FALSE(is_developer_root_allowed_for_launch(with_override));
}

TEST_CASE(
    "prepare_verified_managed_boot_artifacts fails closed on hash mismatch and never recreates missing stock disk",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_ctrl_boot");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = resolve_developer_stage_dir(stock_stage);
    CHECK(dev_stage == (tmp.path / "stage" / "aosp16-7b8-dev"));

    const auto kernel_path = tmp.path / "bzImage";
    const auto instances_dir = tmp.path / "instances";
    const auto derived_src = tmp.path / "derived-ramdisk.cpio.gz";

    const auto bz_bytes = make_pattern(2048u, 0x11u);
    const auto stock_sys = make_pattern(4096u, 0x22u);
    const auto stock_ven = make_pattern(4096u, 0x33u);
    const auto stock_rd = make_pattern(1024u, 0x44u);
    const auto stock_ud = make_pattern(8192u, 0x55u);

    const auto dev_sys = make_pattern(4096u, 0x66u);
    const auto dev_ven = make_pattern(4096u, 0x77u);
    const auto dev_pristine_rd = make_pattern(1024u, 0x88u);
    const auto dev_derived_rd = make_pattern(1536u, 0x99u);

    write_bytes(kernel_path, bz_bytes);
    write_bytes(stock_stage / "system.erofs.img", stock_sys);
    write_bytes(stock_stage / "vendor.erofs.img", stock_ven);
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", stock_rd);
    write_bytes(stock_stage / "userdata.ext4.img", stock_ud);

    write_bytes(dev_stage / "system.erofs.img", dev_sys);
    write_bytes(dev_stage / "vendor.erofs.img", dev_ven);
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", dev_pristine_rd);
    write_bytes(derived_src, dev_derived_rd);

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Test Dev", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());

    RootTupleEntry tuple{};
    tuple.tuple_id = "test-tuple";
    tuple.host_commit = "4f75169";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = sha256_hex(bz_bytes);
    tuple.system_sha256 = sha256_hex(dev_sys);
    tuple.vendor_sha256 = sha256_hex(dev_ven);
    tuple.pristine_ramdisk_sha256 = sha256_hex(dev_pristine_rd);
    tuple.userdata_template_sha256 = sha256_hex(stock_ud);
    tuple.derived_ramdisk_sha256 = sha256_hex(dev_derived_rd);
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = std::string(64u, 'a');
    tuple.magisk_signer_sha256 = std::string(64u, 'b');

    RootGenerationHashes hashes{};
    hashes.kernel_sha256 = tuple.kernel_sha256;
    hashes.system_sha256 = tuple.system_sha256;
    hashes.vendor_sha256 = tuple.vendor_sha256;
    hashes.ramdisk_sha256 = tuple.derived_ramdisk_sha256;
    hashes.initial_userdata_sha256 = tuple.userdata_template_sha256;

    RootWorkspaceStore store(mgr.developer_root());
    const std::string boot_id = generate_instance_uuid();
    {
        auto lock = mgr.acquire_lock(inst->id);
        REQUIRE(lock.has_value());
        auto beg = store.begin_enable(
            *lock, mgr, inst->id, derived_src, stock_stage / "userdata.ext4.img", hashes, boot_id);
        REQUIRE(beg.has_value());
        auto com = store.commit_candidate(*lock, inst->instance_uuid, boot_id, true, true);
        REQUIRE(com.has_value());
    }

    // 1. Missing approved tuple fails closed in Developer mode.
    {
        auto res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, nullptr, false);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == RootErrorCode::Incompatible);
    }

    // 2. Valid Developer verified-handle open returns 3 adopted disks + exact verified bytes.
    {
        auto res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, &tuple, false);
        REQUIRE(res.has_value());
        CHECK(res->mode == RootMode::Developer);
        CHECK(res->generation == 1u);
        REQUIRE(res->adopted_blks.size() == 3u);
        CHECK(res->adopted_blks[0]->read_only());
        CHECK(res->adopted_blks[1]->read_only());
        CHECK_FALSE(res->adopted_blks[2]->read_only());
        CHECK(res->verified_bzimage == bz_bytes);
        CHECK(res->verified_ramdisk == dev_derived_rd);
        // Handles automatically close on scope exit before tampering files below.
    }

    // 3. Flip 1 byte in committed developer ramdisk -> Incompatible, zero adopted_blks.
    const auto gen_rd_path =
        mgr.developer_instance_dir(inst->instance_uuid) / "generations" / "1" / "android-ramdisk.cpio.gz";
    {
        auto bad_rd = dev_derived_rd;
        bad_rd[16] ^= 0x01u;
        write_bytes(gen_rd_path, bad_rd);
        auto res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, &tuple, false);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == RootErrorCode::Incompatible);
        write_bytes(gen_rd_path, dev_derived_rd);
    }

    // 4. Flip 1 byte in dev system.erofs.img -> Incompatible.
    {
        auto bad_sys = dev_sys;
        bad_sys[32] ^= 0x01u;
        write_bytes(dev_stage / "system.erofs.img", bad_sys);
        auto res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, &tuple, false);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == RootErrorCode::Incompatible);
        write_bytes(dev_stage / "system.erofs.img", dev_sys);
    }

    // 5. Corrupt state.json -> normal boot fails closed; force_stock_offline=true succeeds with Stock.
    {
        const auto state_path = mgr.developer_instance_dir(inst->instance_uuid) / "state.json";
        const std::string garbage = "{corrupt-state";
        write_bytes(
            state_path,
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(garbage.data()), garbage.size()));

        auto normal_res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, &tuple, false);
        REQUIRE_FALSE(normal_res.has_value());
        CHECK(normal_res.error().code == RootErrorCode::AmbiguousPair);

        auto offline_res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, nullptr, true);
        REQUIRE(offline_res.has_value());
        CHECK(offline_res->mode == RootMode::Stock);
        CHECK(offline_res->generation == 0u);
        REQUIRE(offline_res->adopted_blks.size() == 3u);
        CHECK(offline_res->verified_bzimage == bz_bytes);
        CHECK(offline_res->verified_ramdisk == stock_rd);
    }

    // 6. Remove Stock userdata.ext4.img -> force_stock_offline returns StockMissing and NEVER recreates it.
    {
        const auto stock_inst_ud = mgr.userdata_path(inst->id);
        std::error_code ec;
        REQUIRE(std::filesystem::remove(stock_inst_ud, ec));
        REQUIRE_FALSE(ec);
        REQUIRE_FALSE(std::filesystem::exists(stock_inst_ud));

        auto missing_res = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, nullptr, true);
        REQUIRE_FALSE(missing_res.has_value());
        CHECK(missing_res.error().code == RootErrorCode::StockMissing);
        CHECK_FALSE(std::filesystem::exists(stock_inst_ud));
    }
}

TEST_CASE(
    "evaluate_probe_transition distinguishes active, degraded, and manager-only absent runtime",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    // Pending activation: Responding + Verified + matching version -> Active, commit_allowed=true.
    {
        const auto d = evaluate_probe_transition(
            true,
            RootProbeObservation{
                .runtime_state = RootRuntimeState::Responding,
                .manager_state = RootManagerState::Verified,
                .magisk_version = "31.1",
            },
            "31.1");
        CHECK(d.next_phase == RootPhase::Active);
        CHECK(d.error_code == RootErrorCode::None);
        CHECK(d.commit_allowed);
        CHECK(d.preserve_developer_data);
    }

    // Pending activation: Responding + Verified + wrong version -> RecoveryRequired, Incompatible.
    {
        const auto d = evaluate_probe_transition(
            true,
            RootProbeObservation{
                .runtime_state = RootRuntimeState::Responding,
                .manager_state = RootManagerState::Verified,
                .magisk_version = "30.0",
            },
            "31.1");
        CHECK(d.next_phase == RootPhase::RecoveryRequired);
        CHECK(d.error_code == RootErrorCode::Incompatible);
        CHECK_FALSE(d.commit_allowed);
        CHECK(d.preserve_developer_data);
    }

    // Pending activation: manager-only (Absent + Verified) -> RecoveryRequired, RuntimeUnavailable.
    {
        const auto d = evaluate_probe_transition(
            true,
            RootProbeObservation{
                .runtime_state = RootRuntimeState::Absent,
                .manager_state = RootManagerState::Verified,
                .magisk_version = std::nullopt,
                .guest_observed_ms = 0u,
            },
            "31.1");
        CHECK(d.next_phase == RootPhase::RecoveryRequired);
        CHECK(d.error_code == RootErrorCode::RuntimeUnavailable);
        CHECK_FALSE(d.commit_allowed);
        CHECK(d.preserve_developer_data);
    }

    // Resume: manager-only (Absent + Verified) -> Degraded, RuntimeUnavailable, data preserved.
    {
        const auto d = evaluate_probe_transition(
            false,
            RootProbeObservation{
                .runtime_state = RootRuntimeState::Absent,
                .manager_state = RootManagerState::Verified,
                .magisk_version = std::nullopt,
                .guest_observed_ms = 0u,
            },
            "31.1");
        CHECK(d.next_phase == RootPhase::Degraded);
        CHECK(d.error_code == RootErrorCode::RuntimeUnavailable);
        CHECK_FALSE(d.commit_allowed);
        CHECK(d.preserve_developer_data);
    }

    // Resume: manager uninstalled post-activation (Responding + Absent) -> Degraded, ManagerUnavailable, data preserved.
    {
        const auto d = evaluate_probe_transition(
            false,
            RootProbeObservation{
                .runtime_state = RootRuntimeState::Responding,
                .manager_state = RootManagerState::Absent,
                .magisk_version = "31.1",
            },
            "31.1");
        CHECK(d.next_phase == RootPhase::Degraded);
        CHECK(d.error_code == RootErrorCode::ManagerUnavailable);
        CHECK_FALSE(d.commit_allowed);
        CHECK(d.preserve_developer_data);
    }

    // Pending activation: Responding + Absent -> RecoveryRequired, ManagerUnavailable.
    {
        const auto d = evaluate_probe_transition(
            true,
            RootProbeObservation{
                .runtime_state = RootRuntimeState::Responding,
                .manager_state = RootManagerState::Absent,
                .magisk_version = "31.1",
            },
            "31.1");
        CHECK(d.next_phase == RootPhase::RecoveryRequired);
        CHECK(d.error_code == RootErrorCode::ManagerUnavailable);
        CHECK_FALSE(d.commit_allowed);
        CHECK(d.preserve_developer_data);
    }
}

TEST_CASE(
    "RootActivationController cancellation and graceful stop never force-terminate",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_ctrl_async");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = tmp.path / "stage" / "aosp16-7b8-dev";
    const auto kernel_path = tmp.path / "bzImage";
    const auto cache_dir = tmp.path / "cache";
    const auto instances_dir = tmp.path / "instances";

    write_bytes(kernel_path, make_pattern(1024u, 0x01u));
    write_bytes(stock_stage / "system.erofs.img", make_pattern(1024u, 0x02u));
    write_bytes(stock_stage / "vendor.erofs.img", make_pattern(1024u, 0x03u));
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", make_pattern(512u, 0x04u));
    write_bytes(stock_stage / "userdata.ext4.img", make_pattern(2048u, 0x05u));
    write_bytes(dev_stage / "system.erofs.img", make_pattern(1024u, 0x06u));
    write_bytes(dev_stage / "vendor.erofs.img", make_pattern(1024u, 0x07u));
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", make_pattern(512u, 0x08u));

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Async Test", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());
    RootWorkspaceStore store(mgr.developer_root());

    const std::string fake_hash(64u, 'a');
    RootTupleEntry tuple{};
    tuple.tuple_id = "async-test-tuple";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = fake_hash;
    tuple.system_sha256 = fake_hash;
    tuple.vendor_sha256 = fake_hash;
    tuple.pristine_ramdisk_sha256 = fake_hash;
    tuple.userdata_template_sha256 = fake_hash;
    tuple.derived_ramdisk_sha256 = fake_hash;
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = fake_hash;
    tuple.magisk_signer_sha256 = fake_hash;

    // 1. Cancel during download -> Idle, error_code=None, Stock untouched.
    {
        RootActivationController ctrl;
        std::atomic<bool> entered_download{false};
        RootActivationController::EnableRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_stage_dir = stock_stage;
        req.dev_stage_dir = dev_stage;
        req.kernel_path = kernel_path;
        req.cache_dir = cache_dir;
        req.tuple = tuple;
        req.download_magisk = [&entered_download](
                                  const RootTupleEntry&,
                                  const std::filesystem::path&,
                                  const std::atomic<bool>& cancel,
                                  std::function<void(uint64_t, uint64_t)> progress_cb)
            -> std::expected<std::filesystem::path, std::string> {
            entered_download.store(true, std::memory_order_release);
            if (progress_cb) {
                progress_cb(128u, 1024u);
            }
            while (!cancel.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return std::unexpected("cancelled");
        };

        REQUIRE(ctrl.start_enable(std::move(req)));
        const auto wait_dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!entered_download.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < wait_dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(entered_download.load(std::memory_order_acquire));
        ctrl.request_cancel();
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK_FALSE(st.in_progress);
        CHECK(st.stage == RootProgressStage::Idle);
        CHECK(st.error_code == RootErrorCode::None);
        CHECK(st.detail.find(":\\") == std::string::npos);

        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Stock);
        CHECK_FALSE(insp->has_developer_dir);
    }

    // 2. Graceful stop timeout -> Timeout, retryable=true, never calls TerminateProcess.
    {
        RootActivationController ctrl;
        RootActivationController::EnableRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_stage_dir = stock_stage;
        req.dev_stage_dir = dev_stage;
        req.kernel_path = kernel_path;
        req.cache_dir = cache_dir;
        req.tuple = tuple;
        req.stop_timeout_ms = 50u;
        req.stop_session = [](uint32_t, const std::atomic<bool>&) { return false; };

        REQUIRE(ctrl.start_enable(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK_FALSE(st.in_progress);
        CHECK(st.stage == RootProgressStage::Idle);
        CHECK(st.error_code == RootErrorCode::Timeout);
        CHECK(st.retryable);
        CHECK(st.detail.find(":\\") == std::string::npos);

        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Stock);
    }

    // 3. Return to Stock when Stock userdata is missing -> StockMissing, never recreated.
    {
        const auto stock_ud = mgr.userdata_path(inst->id);
        std::error_code ec;
        REQUIRE(std::filesystem::remove(stock_ud, ec));
        REQUIRE_FALSE(ec);

        RootActivationController ctrl;
        RootActivationController::ReturnToStockRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_ramdisk_path = stock_stage / "android-ramdisk.cpio.gz";
        REQUIRE(ctrl.start_return_to_stock(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK(st.error_code == RootErrorCode::StockMissing);
        CHECK_FALSE(std::filesystem::exists(stock_ud));
    }
}

TEST_CASE(
    "RootActivationController rejects userdata template hash mismatch and switches committed developer state back to Stock",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_ctrl_fix1");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = tmp.path / "stage" / "aosp16-7b8-dev";
    const auto kernel_path = tmp.path / "bzImage";
    const auto cache_dir = tmp.path / "cache";
    const auto instances_dir = tmp.path / "instances";
    const auto apk_path = tmp.path / "magisk.apk";
    const auto derived_src = tmp.path / "derived.cpio.gz";

    const auto apk = build_minimal_valid_magisk_apk();
    const auto bz_bytes = make_pattern(1024u, 0x10u);
    const auto dev_sys = make_pattern(1024u, 0x20u);
    const auto dev_ven = make_pattern(1024u, 0x30u);
    const auto dev_pristine_rd = make_pattern(512u, 0x40u);
    const auto dev_derived_rd = make_pattern(768u, 0x50u);
    const auto clean_ud = make_pattern(4096u, 0x60u);
    const auto tampered_ud = make_pattern(4096u, 0x70u);

    write_bytes(apk_path, apk.bytes);
    write_bytes(kernel_path, bz_bytes);
    write_bytes(stock_stage / "system.erofs.img", make_pattern(1024u, 0x01u));
    write_bytes(stock_stage / "vendor.erofs.img", make_pattern(1024u, 0x02u));
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", make_pattern(512u, 0x03u));
    write_bytes(stock_stage / "userdata.ext4.img", tampered_ud);
    write_bytes(dev_stage / "system.erofs.img", dev_sys);
    write_bytes(dev_stage / "vendor.erofs.img", dev_ven);
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", dev_pristine_rd);
    write_bytes(derived_src, dev_derived_rd);

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Fix1 Test", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());
    RootWorkspaceStore store(mgr.developer_root());

    RootTupleEntry tuple{};
    tuple.tuple_id = "fix1-test-tuple";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = sha256_hex(bz_bytes);
    tuple.system_sha256 = sha256_hex(dev_sys);
    tuple.vendor_sha256 = sha256_hex(dev_ven);
    tuple.pristine_ramdisk_sha256 = sha256_hex(dev_pristine_rd);
    tuple.userdata_template_sha256 = sha256_hex(clean_ud);
    tuple.derived_ramdisk_sha256 = sha256_hex(dev_derived_rd);
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = apk.apk_sha256;
    tuple.magisk_signer_sha256 = apk.signer_sha256;
    tuple.magisk_expected_bytes = static_cast<uint64_t>(apk.bytes.size());

    // 1. start_enable rejects mismatched fallback userdata.ext4.img template hash.
    {
        RootActivationController ctrl;
        RootActivationController::EnableRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_stage_dir = stock_stage;
        req.dev_stage_dir = dev_stage;
        req.kernel_path = kernel_path;
        req.cache_dir = cache_dir;
        req.tuple = tuple;
        req.download_magisk = [apk_path](
                                  const RootTupleEntry&,
                                  const std::filesystem::path&,
                                  const std::atomic<bool>&,
                                  std::function<void(uint64_t, uint64_t)>)
            -> std::expected<std::filesystem::path, std::string> {
            return apk_path;
        };
        req.derive_ramdisk = [dev_derived_rd](
                                 const std::filesystem::path&,
                                 const std::filesystem::path&,
                                 const std::filesystem::path& out_rd,
                                 const RootTupleEntry&,
                                 const std::atomic<bool>&)
            -> std::expected<std::filesystem::path, std::string> {
            if (!write_bytes_plain(out_rd, dev_derived_rd)) {
                return std::unexpected("failed writing derived ramdisk");
            }
            return out_rd;
        };

        REQUIRE(ctrl.start_enable(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK(st.error_code == RootErrorCode::Incompatible);
        CHECK_FALSE(st.retryable);
        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK_FALSE(insp->has_developer_dir);
    }

    // 2. start_return_to_stock switches committed Developer state.json to Stock while keeping gen1 for reopen.
    {
        write_bytes(stock_stage / "userdata.clean.ext4.img", clean_ud);
        RootGenerationHashes hashes{};
        hashes.kernel_sha256 = tuple.kernel_sha256;
        hashes.system_sha256 = tuple.system_sha256;
        hashes.vendor_sha256 = tuple.vendor_sha256;
        hashes.ramdisk_sha256 = tuple.derived_ramdisk_sha256;
        hashes.initial_userdata_sha256 = tuple.userdata_template_sha256;
        const std::string boot_id = generate_instance_uuid();
        {
            auto lock = mgr.acquire_lock(inst->id);
            REQUIRE(lock.has_value());
            REQUIRE(store.begin_enable(
                             *lock, mgr, inst->id, derived_src,
                             stock_stage / "userdata.clean.ext4.img", hashes, boot_id)
                        .has_value());
            REQUIRE(store.commit_candidate(*lock, inst->instance_uuid, boot_id, true, true).has_value());
        }

        RootActivationController ctrl;
        RootActivationController::ReturnToStockRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_ramdisk_path = stock_stage / "android-ramdisk.cpio.gz";
        REQUIRE(ctrl.start_return_to_stock(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK(st.error_code == RootErrorCode::None);
        CHECK_FALSE(st.in_progress);

        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Stock);
        CHECK_FALSE(insp->committed_generation.has_value());
        CHECK(insp->last_committed_generation == 1u);
        CHECK(insp->phase == RootPhase::Off);
    }
}

TEST_CASE(
    "pending activation boot pair verifies matching boot_id, offline stock bypasses corrupt metadata, and live_status roundtrips",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_pending_boot");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = resolve_developer_stage_dir(stock_stage);
    const auto kernel_path = tmp.path / "bzImage";
    const auto instances_dir = tmp.path / "instances";
    const auto cache_dir = tmp.path / "cache";
    const auto derived_src = tmp.path / "derived-ramdisk.cpio.gz";

    const auto bz_bytes = make_pattern(2048u, 0x21u);
    const auto stock_sys = make_pattern(4096u, 0x22u);
    const auto stock_ven = make_pattern(4096u, 0x23u);
    const auto stock_rd = make_pattern(1024u, 0x24u);
    const auto stock_ud = make_pattern(8192u, 0x25u);
    const auto dev_sys = make_pattern(4096u, 0x26u);
    const auto dev_ven = make_pattern(4096u, 0x27u);
    const auto dev_pristine_rd = make_pattern(1024u, 0x28u);
    const auto dev_derived_rd = make_pattern(1536u, 0x29u);

    write_bytes(kernel_path, bz_bytes);
    write_bytes(stock_stage / "system.erofs.img", stock_sys);
    write_bytes(stock_stage / "vendor.erofs.img", stock_ven);
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", stock_rd);
    write_bytes(stock_stage / "userdata.ext4.img", stock_ud);
    write_bytes(stock_stage / "userdata.clean.ext4.img", stock_ud);
    write_bytes(dev_stage / "system.erofs.img", dev_sys);
    write_bytes(dev_stage / "vendor.erofs.img", dev_ven);
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", dev_pristine_rd);
    write_bytes(derived_src, dev_derived_rd);

    const auto apk = build_minimal_valid_magisk_apk();
    const auto apk_path = cache_dir / "magisk.apk";
    write_bytes(apk_path, apk.bytes);

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Pending Test", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());

    RootTupleEntry tuple{};
    tuple.tuple_id = "pending-tuple";
    tuple.host_commit = "8c96fec";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = sha256_hex(bz_bytes);
    tuple.system_sha256 = sha256_hex(dev_sys);
    tuple.vendor_sha256 = sha256_hex(dev_ven);
    tuple.pristine_ramdisk_sha256 = sha256_hex(dev_pristine_rd);
    tuple.userdata_template_sha256 = sha256_hex(stock_ud);
    tuple.derived_ramdisk_sha256 = sha256_hex(dev_derived_rd);
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = apk.apk_sha256;
    tuple.magisk_signer_sha256 = apk.signer_sha256;
    tuple.magisk_expected_bytes = static_cast<uint64_t>(apk.bytes.size());

    RootWorkspaceStore store(mgr.developer_root());

    // 1. begin_enable + pending_activation_boot_id (matching vs mismatched).
    const std::string boot_id = generate_instance_uuid();
    const std::string wrong_boot_id = generate_instance_uuid();
    RootGenerationHashes hashes{};
    hashes.kernel_sha256 = tuple.kernel_sha256;
    hashes.system_sha256 = tuple.system_sha256;
    hashes.vendor_sha256 = tuple.vendor_sha256;
    hashes.ramdisk_sha256 = tuple.derived_ramdisk_sha256;
    hashes.initial_userdata_sha256 = tuple.userdata_template_sha256;
    {
        auto lock = mgr.acquire_lock(inst->id);
        REQUIRE(lock.has_value());
        REQUIRE(store.begin_enable(
                         *lock, mgr, inst->id, derived_src,
                         stock_stage / "userdata.clean.ext4.img", hashes, boot_id)
                    .has_value());
    }

    auto mismatch = prepare_verified_managed_boot_artifacts(
        store, mgr, inst->id, stock_stage, dev_stage, kernel_path, &tuple, false, wrong_boot_id);
    REQUIRE_FALSE(mismatch.has_value());
    CHECK(mismatch.error().code == RootErrorCode::Incompatible);

    {
        auto ok = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, &tuple, false, boot_id);
        REQUIRE(ok.has_value());
        CHECK(ok->mode == RootMode::Developer);
        CHECK(ok->generation == 1u);
        REQUIRE(ok->adopted_blks.size() == 3u);
        CHECK(ok->verified_bzimage == bz_bytes);
        CHECK(ok->verified_ramdisk == dev_derived_rd);
    }

    // 2. live_status.json roundtrip, UUID mismatch rejection, and clear.
    RootStatusSnapshot snap{};
    snap.schema = kRootStatusSchemaVersion;
    snap.instance_id = inst->instance_uuid;
    snap.generation = 1u;
    snap.boot_id = boot_id;
    snap.sequence = 2u;
    snap.selected_mode = RootMode::Stock;
    snap.requested_mode = RootMode::Developer;
    snap.running_mode = RootRunningMode::Developer;
    snap.phase = RootPhase::Verifying;
    snap.runtime.state = RootRuntimeState::Unknown;
    snap.runtime.source = std::string(kRootRuntimeSource);
    snap.runtime.observed_at_ms = 100u;
    snap.runtime.expires_at_ms = 100u + kMaxRootObservationTtlMs;
    snap.manager.state = RootManagerState::Unknown;
    snap.manager.source = std::string(kRootManagerSource);
    snap.manager.observed_at_ms = 100u;
    snap.manager.expires_at_ms = 100u + kMaxRootObservationTtlMs;
    snap.build_id = tuple.tuple_id;
    REQUIRE(store.write_live_status_snapshot(inst->instance_uuid, snap).has_value());
    auto read_ls = store.read_live_status_snapshot(inst->instance_uuid);
    REQUIRE(read_ls.has_value());
    REQUIRE(read_ls->has_value());
    CHECK((*read_ls)->snapshot.phase == RootPhase::Verifying);
    CHECK((*read_ls)->snapshot.boot_id == boot_id);
    CHECK((*read_ls)->file_age_ms < 5000u);
    CHECK_FALSE(store.write_live_status_snapshot(wrong_boot_id, snap).has_value());
    store.clear_live_status_snapshot(inst->instance_uuid);
    auto after_clear = store.read_live_status_snapshot(inst->instance_uuid);
    REQUIRE(after_clear.has_value());
    CHECK_FALSE(after_clear->has_value());

    // 3. start_enable() full 5-stage launch_pending with child_commits_candidate=true
    //    (auto-reconciles the prior uncommitted journal above!).
    {
        std::atomic<bool> saw_checking_runtime{false};
        RootActivationController ctrl;
        RootActivationController::EnableRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_stage_dir = stock_stage;
        req.dev_stage_dir = dev_stage;
        req.kernel_path = kernel_path;
        req.cache_dir = cache_dir;
        req.tuple = tuple;
        req.child_commits_candidate = true;
        req.download_magisk = [apk_path](
                                  const RootTupleEntry&,
                                  const std::filesystem::path&,
                                  const std::atomic<bool>&,
                                  std::function<void(uint64_t, uint64_t)>)
            -> std::expected<std::filesystem::path, std::string> {
            return apk_path;
        };
        req.derive_ramdisk = [dev_derived_rd](
                                 const std::filesystem::path&,
                                 const std::filesystem::path&,
                                 const std::filesystem::path& out_rd,
                                 const RootTupleEntry&,
                                 const std::atomic<bool>&)
            -> std::expected<std::filesystem::path, std::string> {
            if (!write_bytes_plain(out_rd, dev_derived_rd)) {
                return std::unexpected("failed writing derived ramdisk");
            }
            return out_rd;
        };
        req.launch_pending = [&](const std::string& pending_boot_id,
                                 const RootTupleEntry& t,
                                 const std::atomic<bool>&,
                                 const std::function<void()>& on_checking_runtime)
            -> std::expected<RootProbeObservation, std::string> {
            on_checking_runtime();
            saw_checking_runtime.store(true, std::memory_order_release);
            // Child acquires InstanceLock exclusively (proves controller released it!).
            auto child_lock = mgr.acquire_lock(inst->id);
            if (!child_lock.has_value()) {
                return std::unexpected("parent failed releasing InstanceLock");
            }
            auto com = store.commit_candidate(
                *child_lock, inst->instance_uuid, pending_boot_id, true, true);
            if (!com.has_value()) {
                return std::unexpected(com.error().message);
            }
            return RootProbeObservation{
                .runtime_state = RootRuntimeState::Responding,
                .manager_state = RootManagerState::Verified,
                .magisk_version = t.magisk_version,
                .guest_observed_ms = 500u,
            };
        };
        REQUIRE(ctrl.start_enable(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        CHECK(saw_checking_runtime.load(std::memory_order_acquire));
        CHECK(ctrl.status().error_code == RootErrorCode::None);
        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Developer);
        CHECK_FALSE(insp->pending_generation.has_value());
        CHECK(insp->committed_generation.has_value());
    }

    // 4. force_stock_offline=true boots Stock over corrupt .developer/ metadata without wiping it,
    //    and fails StockMissing without recreating deleted Stock userdata.ext4.img.
    const auto op_path = mgr.developer_instance_dir(inst->instance_uuid) / "operation.json";
    {
        const std::vector<uint8_t> corrupt = {'{', 'b', 'a', 'd'};
        write_bytes(op_path, corrupt);
        auto stock_ok = prepare_verified_managed_boot_artifacts(
            store, mgr, inst->id, stock_stage, dev_stage, kernel_path, nullptr, true);
        REQUIRE(stock_ok.has_value());
        CHECK(stock_ok->mode == RootMode::Stock);
        CHECK(std::filesystem::is_regular_file(op_path));
    }
    const auto stock_ud_path = mgr.userdata_path(inst->id);
    std::error_code rm_ec;
    std::filesystem::remove(stock_ud_path, rm_ec);
    REQUIRE_FALSE(std::filesystem::exists(stock_ud_path));
    auto missing = prepare_verified_managed_boot_artifacts(
        store, mgr, inst->id, stock_stage, dev_stage, kernel_path, nullptr, true);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == RootErrorCode::StockMissing);
    CHECK_FALSE(std::filesystem::exists(stock_ud_path));
}

TEST_CASE(
    "RootActivationController start_enable reconciles cleanly when launch_pending is cancelled",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_cancel_reconcile");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = resolve_developer_stage_dir(stock_stage);
    const auto kernel_path = tmp.path / "bzImage";
    const auto instances_dir = tmp.path / "instances";
    const auto cache_dir = tmp.path / "cache";

    const auto bz_bytes = make_pattern(2048u, 0x31u);
    const auto stock_sys = make_pattern(4096u, 0x32u);
    const auto stock_ven = make_pattern(4096u, 0x33u);
    const auto stock_rd = make_pattern(1024u, 0x34u);
    const auto stock_ud = make_pattern(8192u, 0x35u);
    const auto dev_sys = make_pattern(4096u, 0x36u);
    const auto dev_ven = make_pattern(4096u, 0x37u);
    const auto dev_pristine_rd = make_pattern(1024u, 0x38u);
    const auto dev_derived_rd = make_pattern(1536u, 0x39u);

    write_bytes(kernel_path, bz_bytes);
    write_bytes(stock_stage / "system.erofs.img", stock_sys);
    write_bytes(stock_stage / "vendor.erofs.img", stock_ven);
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", stock_rd);
    write_bytes(stock_stage / "userdata.ext4.img", stock_ud);
    write_bytes(stock_stage / "userdata.clean.ext4.img", stock_ud);
    write_bytes(dev_stage / "system.erofs.img", dev_sys);
    write_bytes(dev_stage / "vendor.erofs.img", dev_ven);
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", dev_pristine_rd);

    const auto apk = build_minimal_valid_magisk_apk();
    const auto apk_path = cache_dir / "magisk.apk";
    write_bytes(apk_path, apk.bytes);

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Cancel Test", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());

    RootTupleEntry tuple{};
    tuple.tuple_id = "cancel-tuple";
    tuple.host_commit = "8c96fec";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = sha256_hex(bz_bytes);
    tuple.system_sha256 = sha256_hex(dev_sys);
    tuple.vendor_sha256 = sha256_hex(dev_ven);
    tuple.pristine_ramdisk_sha256 = sha256_hex(dev_pristine_rd);
    tuple.userdata_template_sha256 = sha256_hex(stock_ud);
    tuple.derived_ramdisk_sha256 = sha256_hex(dev_derived_rd);
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = apk.apk_sha256;
    tuple.magisk_signer_sha256 = apk.signer_sha256;
    tuple.magisk_expected_bytes = static_cast<uint64_t>(apk.bytes.size());

    RootWorkspaceStore store(mgr.developer_root());
    std::atomic<bool> entered_launch{false};
    RootActivationController ctrl;
    RootActivationController::EnableRequest req{};
    req.store = &store;
    req.mgr = &mgr;
    req.instance_id = inst->id;
    req.stock_stage_dir = stock_stage;
    req.dev_stage_dir = dev_stage;
    req.kernel_path = kernel_path;
    req.cache_dir = cache_dir;
    req.tuple = tuple;
    req.child_commits_candidate = true;
    req.download_magisk = [apk_path](
                              const RootTupleEntry&,
                              const std::filesystem::path&,
                              const std::atomic<bool>&,
                              std::function<void(uint64_t, uint64_t)>)
        -> std::expected<std::filesystem::path, std::string> {
        return apk_path;
    };
    req.derive_ramdisk = [dev_derived_rd](
                             const std::filesystem::path&,
                             const std::filesystem::path&,
                             const std::filesystem::path& out_rd,
                             const RootTupleEntry&,
                             const std::atomic<bool>&)
        -> std::expected<std::filesystem::path, std::string> {
        if (!write_bytes_plain(out_rd, dev_derived_rd)) {
            return std::unexpected("failed writing derived ramdisk");
        }
        return out_rd;
    };
    req.launch_pending = [&](const std::string&,
                             const RootTupleEntry&,
                             const std::atomic<bool>& cancel,
                             const std::function<void()>&)
        -> std::expected<RootProbeObservation, std::string> {
        entered_launch.store(true, std::memory_order_release);
        while (!cancel.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::unexpected("cancelled");
    };

    REQUIRE(ctrl.start_enable(std::move(req)));
    const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!entered_launch.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < dl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(entered_launch.load(std::memory_order_acquire));
    ctrl.request_cancel();
    REQUIRE(wait_controller_idle(ctrl));
    CHECK(ctrl.status().error_code == RootErrorCode::None);
    const auto insp = store.inspect(inst->instance_uuid);
    REQUIRE(insp.has_value());
    CHECK(insp->selected_mode == RootMode::Stock);
    CHECK_FALSE(insp->pending_generation.has_value());
}

TEST_CASE(
    "start_enable does not mutate operation.json when InstanceLock stays held, and Degraded status omits empty magisk_version",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    // 1. Degraded/Absent RootStatusSnapshot serializes cleanly with magisk_version == std::nullopt
    //    and rejects engaged empty string "".
    {
        const std::string uuid = generate_instance_uuid();
        const std::string boot_id = generate_instance_uuid();
        RootStatusSnapshot snap{};
        snap.schema = kRootStatusSchemaVersion;
        snap.instance_id = uuid;
        snap.generation = 1u;
        snap.boot_id = boot_id;
        snap.sequence = 1u;
        snap.selected_mode = RootMode::Developer;
        snap.running_mode = RootRunningMode::Developer;
        snap.phase = RootPhase::Degraded;
        snap.runtime.state = RootRuntimeState::Absent;
        snap.runtime.source = std::string(kRootRuntimeSource);
        snap.runtime.observed_at_ms = 100u;
        snap.runtime.expires_at_ms = 100u + kMaxRootObservationTtlMs;
        snap.manager.state = RootManagerState::Unknown;
        snap.manager.source = std::string(kRootManagerSource);
        snap.manager.observed_at_ms = 100u;
        snap.manager.expires_at_ms = 100u + kMaxRootObservationTtlMs;
        snap.build_id = "test-build";
        snap.magisk_version = std::nullopt;
        snap.error_code = RootErrorCode::RuntimeUnavailable;
        snap.retryable = true;
        CHECK(serialize_root_status_json(snap).has_value());

        snap.magisk_version = std::string{};
        CHECK_FALSE(serialize_root_status_json(snap).has_value());

        // Default RootProbeObservation carries disengaged magisk_version.
        const RootProbeObservation default_obs{};
        CHECK_FALSE(default_obs.magisk_version.has_value());
    }

    // 2. Held InstanceLock on launch_pending timeout prevents record_writer_exit() mutation
    //    and returns RootErrorCode::Timeout (retryable = true).
    TempDir tmp("qiv_root_held_lock_timeout");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = resolve_developer_stage_dir(stock_stage);
    const auto kernel_path = tmp.path / "bzImage";
    const auto instances_dir = tmp.path / "instances";
    const auto cache_dir = tmp.path / "cache";

    const auto bz_bytes = make_pattern(2048u, 0x41u);
    const auto stock_sys = make_pattern(4096u, 0x42u);
    const auto stock_ven = make_pattern(4096u, 0x43u);
    const auto stock_rd = make_pattern(1024u, 0x44u);
    const auto stock_ud = make_pattern(8192u, 0x45u);
    const auto dev_sys = make_pattern(4096u, 0x46u);
    const auto dev_ven = make_pattern(4096u, 0x47u);
    const auto dev_pristine_rd = make_pattern(1024u, 0x48u);
    const auto dev_derived_rd = make_pattern(1536u, 0x49u);

    write_bytes(kernel_path, bz_bytes);
    write_bytes(stock_stage / "system.erofs.img", stock_sys);
    write_bytes(stock_stage / "vendor.erofs.img", stock_ven);
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", stock_rd);
    write_bytes(stock_stage / "userdata.ext4.img", stock_ud);
    write_bytes(stock_stage / "userdata.clean.ext4.img", stock_ud);
    write_bytes(dev_stage / "system.erofs.img", dev_sys);
    write_bytes(dev_stage / "vendor.erofs.img", dev_ven);
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", dev_pristine_rd);

    const auto apk = build_minimal_valid_magisk_apk();
    const auto apk_path = cache_dir / "magisk.apk";
    write_bytes(apk_path, apk.bytes);

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Held Lock Test", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());

    RootTupleEntry tuple{};
    tuple.tuple_id = "held-lock-tuple";
    tuple.host_commit = "4329635";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = sha256_hex(bz_bytes);
    tuple.system_sha256 = sha256_hex(dev_sys);
    tuple.vendor_sha256 = sha256_hex(dev_ven);
    tuple.pristine_ramdisk_sha256 = sha256_hex(dev_pristine_rd);
    tuple.userdata_template_sha256 = sha256_hex(stock_ud);
    tuple.derived_ramdisk_sha256 = sha256_hex(dev_derived_rd);
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = apk.apk_sha256;
    tuple.magisk_signer_sha256 = apk.signer_sha256;
    tuple.magisk_expected_bytes = static_cast<uint64_t>(apk.bytes.size());

    RootWorkspaceStore store(mgr.developer_root());
    InstanceLock held_child_lock;
    RootActivationController ctrl;
    RootActivationController::EnableRequest req{};
    req.store = &store;
    req.mgr = &mgr;
    req.instance_id = inst->id;
    req.stock_stage_dir = stock_stage;
    req.dev_stage_dir = dev_stage;
    req.kernel_path = kernel_path;
    req.cache_dir = cache_dir;
    req.tuple = tuple;
    req.child_commits_candidate = true;
    req.download_magisk = [apk_path](
                              const RootTupleEntry&,
                              const std::filesystem::path&,
                              const std::atomic<bool>&,
                              std::function<void(uint64_t, uint64_t)>)
        -> std::expected<std::filesystem::path, std::string> {
        return apk_path;
    };
    req.derive_ramdisk = [dev_derived_rd](
                             const std::filesystem::path&,
                             const std::filesystem::path&,
                             const std::filesystem::path& out_rd,
                             const RootTupleEntry&,
                             const std::atomic<bool>&)
        -> std::expected<std::filesystem::path, std::string> {
        if (!write_bytes_plain(out_rd, dev_derived_rd)) {
            return std::unexpected("failed writing derived ramdisk");
        }
        return out_rd;
    };
    req.launch_pending = [&](const std::string&,
                             const RootTupleEntry&,
                             const std::atomic<bool>&,
                             const std::function<void()>&)
        -> std::expected<RootProbeObservation, std::string> {
        auto lk = mgr.acquire_lock(inst->id);
        if (!lk.has_value()) {
            return std::unexpected("failed acquiring simulated child lock");
        }
        held_child_lock = std::move(*lk);
        return std::unexpected("timed out waiting for developer activation");
    };

    REQUIRE(ctrl.start_enable(std::move(req)));
    REQUIRE(wait_controller_idle(ctrl));
    const auto st = ctrl.status();
    CHECK(st.error_code == RootErrorCode::Timeout);
    CHECK(st.retryable);
    REQUIRE(held_child_lock.valid());

    // Confirm operation.json stayed unmutated (writerExited == false) while child held the lock.
    const auto op_path = mgr.developer_instance_dir(inst->instance_uuid) / "operation.json";
    std::ifstream ifs(op_path, std::ios::binary);
    REQUIRE(ifs.is_open());
    const std::string op_json((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = parse_root_operation_json(op_json);
    REQUIRE(parsed.has_value());
    CHECK_FALSE(parsed->writer_exited);
    CHECK(parsed->stage == RootOperationStage::Published);
    held_child_lock.release();
}

TEST_CASE(
    "should_bootstrap_default_instance and is_adb_ready_for_root_activation guard recovery and ADB preflight",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    // Fresh empty root bootstraps "default".
    CHECK(should_bootstrap_default_instance({
        .target_id = "default",
        .default_cfg_exists = false,
        .default_userdata_exists = false,
        .instances_empty = true,
    }));
    // Existing healthy "default" is allowed to pass through.
    CHECK(should_bootstrap_default_instance({
        .target_id = "default",
        .default_cfg_exists = true,
        .default_userdata_exists = true,
    }));
    // Non-default instances never bootstrap "default".
    CHECK_FALSE(should_bootstrap_default_instance({
        .target_id = "inst-2",
        .instances_empty = true,
    }));
    // Offline Stock recovery and pending activation never recreate default/userdata.ext4.img.
    CHECK_FALSE(should_bootstrap_default_instance({
        .target_id = "default",
        .default_cfg_exists = true,
        .default_userdata_exists = false,
        .force_stock_offline = true,
    }));
    CHECK_FALSE(should_bootstrap_default_instance({
        .target_id = "default",
        .default_cfg_exists = true,
        .default_userdata_exists = false,
        .activating_root_pending = true,
    }));
    // Existing .developer/<uuid>/ with missing default/userdata.ext4.img fails closed.
    CHECK_FALSE(should_bootstrap_default_instance({
        .target_id = "default",
        .default_cfg_exists = true,
        .default_userdata_exists = false,
        .default_has_developer_dir = true,
    }));

    // Local ADB preflight guard avoids 120 s timeout when disabled or unbound.
    CHECK(is_adb_ready_for_root_activation(true, 5555u));
    CHECK_FALSE(is_adb_ready_for_root_activation(false, 5555u));
    CHECK_FALSE(is_adb_ready_for_root_activation(true, 0u));
    CHECK_FALSE(is_adb_ready_for_root_activation(false, 0u));

    // End-to-end: missing default/userdata.ext4.img during offline recovery returns StockMissing without recreating.
    TempDir tmp("qiv_default_recovery_no_recreate");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto kernel_path = tmp.path / "bzImage";
    const auto instances_dir = tmp.path / "instances";
    write_bytes(kernel_path, make_pattern(1024u, 0x11u));
    write_bytes(stock_stage / "system.erofs.img", make_pattern(1024u, 0x12u));
    write_bytes(stock_stage / "vendor.erofs.img", make_pattern(1024u, 0x13u));
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", make_pattern(512u, 0x14u));
    write_bytes(stock_stage / "userdata.ext4.img", make_pattern(4096u, 0x15u));

    InstanceManager mgr(instances_dir);
    auto def = mgr.ensure_default_instance(stock_stage / "userdata.ext4.img");
    REQUIRE(def.has_value());
    const auto def_ud = mgr.userdata_path("default");
    std::error_code ec;
    REQUIRE(std::filesystem::remove(def_ud, ec));
    REQUIRE_FALSE(ec);
    std::filesystem::create_directories(mgr.developer_instance_dir(def->instance_uuid), ec);
    REQUIRE_FALSE(ec);
    CHECK_FALSE(should_bootstrap_default_instance({
        .target_id = "default",
        .default_cfg_exists = true,
        .default_userdata_exists = false,
        .force_stock_offline = true,
        .default_has_developer_dir = true,
    }));
    RootWorkspaceStore store(mgr.developer_root());
    auto res = prepare_verified_managed_boot_artifacts(
        store, mgr, "default", stock_stage, {}, kernel_path, nullptr, /*force_stock_offline=*/true);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == RootErrorCode::StockMissing);
    CHECK_FALSE(std::filesystem::exists(def_ud));
}

TEST_CASE(
    "RootActivationController handles cancel after commit, cancel during stop_session, and post-relock commit check",
    "[root_controller][phase7b8]") {
    using namespace qiv::app;

    TempDir tmp("qiv_root_cancel_races");
    const auto stock_stage = tmp.path / "stage" / "aosp16";
    const auto dev_stage = resolve_developer_stage_dir(stock_stage);
    const auto kernel_path = tmp.path / "bzImage";
    const auto instances_dir = tmp.path / "instances";
    const auto cache_dir = tmp.path / "cache";

    const auto bz_bytes = make_pattern(2048u, 0x51u);
    const auto stock_sys = make_pattern(4096u, 0x52u);
    const auto stock_ven = make_pattern(4096u, 0x53u);
    const auto stock_rd = make_pattern(1024u, 0x54u);
    const auto stock_ud = make_pattern(8192u, 0x55u);
    const auto dev_sys = make_pattern(4096u, 0x56u);
    const auto dev_ven = make_pattern(4096u, 0x57u);
    const auto dev_pristine_rd = make_pattern(1024u, 0x58u);
    const auto dev_derived_rd = make_pattern(1536u, 0x59u);

    write_bytes(kernel_path, bz_bytes);
    write_bytes(stock_stage / "system.erofs.img", stock_sys);
    write_bytes(stock_stage / "vendor.erofs.img", stock_ven);
    write_bytes(stock_stage / "android-ramdisk.cpio.gz", stock_rd);
    write_bytes(stock_stage / "userdata.ext4.img", stock_ud);
    write_bytes(stock_stage / "userdata.clean.ext4.img", stock_ud);
    write_bytes(dev_stage / "system.erofs.img", dev_sys);
    write_bytes(dev_stage / "vendor.erofs.img", dev_ven);
    write_bytes(dev_stage / "android-ramdisk.cpio.gz", dev_pristine_rd);

    const auto apk = build_minimal_valid_magisk_apk();
    const auto apk_path = cache_dir / "magisk.apk";
    write_bytes(apk_path, apk.bytes);

    InstanceManager mgr(instances_dir);
    auto inst = mgr.create_instance("Cancel Race Test", stock_stage / "userdata.ext4.img");
    REQUIRE(inst.has_value());
    RootWorkspaceStore store(mgr.developer_root());

    RootTupleEntry tuple{};
    tuple.tuple_id = "cancel-race-tuple";
    tuple.host_commit = "0c032d6";
    tuple.abi = "x86_64";
    tuple.kernel_sha256 = sha256_hex(bz_bytes);
    tuple.system_sha256 = sha256_hex(dev_sys);
    tuple.vendor_sha256 = sha256_hex(dev_ven);
    tuple.pristine_ramdisk_sha256 = sha256_hex(dev_pristine_rd);
    tuple.userdata_template_sha256 = sha256_hex(stock_ud);
    tuple.derived_ramdisk_sha256 = sha256_hex(dev_derived_rd);
    tuple.magisk_version = "31.1";
    tuple.magisk_version_code = 31100u;
    tuple.magisk_url = "https://github.com/topjohnwu/Magisk/releases/download/v31.1/Magisk-v31.1.apk";
    tuple.magisk_apk_sha256 = apk.apk_sha256;
    tuple.magisk_signer_sha256 = apk.signer_sha256;
    tuple.magisk_expected_bytes = static_cast<uint64_t>(apk.bytes.size());

    // 1. Cancel arrives after child commits -> reports honest Developer-completed message (never "Stock unchanged").
    {
        RootActivationController ctrl;
        RootActivationController::EnableRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_stage_dir = stock_stage;
        req.dev_stage_dir = dev_stage;
        req.kernel_path = kernel_path;
        req.cache_dir = cache_dir;
        req.tuple = tuple;
        req.child_commits_candidate = true;
        req.download_magisk = [apk_path](
                                  const RootTupleEntry&,
                                  const std::filesystem::path&,
                                  const std::atomic<bool>&,
                                  std::function<void(uint64_t, uint64_t)>)
            -> std::expected<std::filesystem::path, std::string> {
            return apk_path;
        };
        req.derive_ramdisk = [dev_derived_rd](
                                 const std::filesystem::path&,
                                 const std::filesystem::path&,
                                 const std::filesystem::path& out_rd,
                                 const RootTupleEntry&,
                                 const std::atomic<bool>&)
            -> std::expected<std::filesystem::path, std::string> {
            if (!write_bytes_plain(out_rd, dev_derived_rd)) {
                return std::unexpected("failed writing derived ramdisk");
            }
            return out_rd;
        };
        req.launch_pending = [&](const std::string& pending_boot_id,
                                 const RootTupleEntry&,
                                 const std::atomic<bool>&,
                                 const std::function<void()>&)
            -> std::expected<RootProbeObservation, std::string> {
            auto child_lock = mgr.acquire_lock(inst->id);
            if (!child_lock.has_value()) {
                return std::unexpected("failed acquiring lock in child");
            }
            auto com = store.commit_candidate(
                *child_lock, inst->instance_uuid, pending_boot_id, true, true);
            if (!com.has_value()) {
                return std::unexpected(com.error().message);
            }
            ctrl.request_cancel();
            return std::unexpected("cancelled after commit");
        };
        REQUIRE(ctrl.start_enable(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK(st.error_code == RootErrorCode::None);
        CHECK_FALSE(st.retryable);
        CHECK(st.detail ==
              "Developer activation completed before cancellation took effect. Use Return to stock to switch back.");
        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Developer);
        CHECK(insp->committed_generation.has_value());
    }

    // 2. finalize_child_commit_under_lock returns success without recording writer exit when committed.
    {
        auto lk = mgr.acquire_lock(inst->id);
        REQUIRE(lk.has_value());
        const std::expected<RootProbeObservation, std::string> failed_probe =
            std::unexpected("child exited right after commit");
        const auto res = finalize_child_commit_under_lock(
            store, *lk, inst->instance_uuid, "unused-boot-id", failed_probe, tuple.magisk_version);
        CHECK(res.error_code == RootErrorCode::None);
        CHECK_FALSE(res.retryable);
        CHECK(res.detail == "Developer root access is active.");
        const auto op_path = mgr.developer_instance_dir(inst->instance_uuid) / "operation.json";
        CHECK_FALSE(std::filesystem::exists(op_path));
        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Developer);
        CHECK_FALSE(insp->pending_generation.has_value());
        CHECK(insp->committed_generation.has_value());
    }

    // 3. start_return_to_stock cancelled during stop_session leaves Developer mode active.
    {
        RootActivationController ctrl;
        RootActivationController::ReturnToStockRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stock_ramdisk_path = stock_stage / "android-ramdisk.cpio.gz";
        req.stop_session = [&](uint32_t, const std::atomic<bool>&) {
            ctrl.request_cancel();
            return true;
        };
        REQUIRE(ctrl.start_return_to_stock(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK(st.error_code == RootErrorCode::None);
        CHECK_FALSE(st.retryable);
        CHECK(st.detail == "Cancelled.");
        const auto insp = store.inspect(inst->instance_uuid);
        REQUIRE(insp.has_value());
        CHECK(insp->selected_mode == RootMode::Developer);
    }

    // 4. start_remove_workspace cancelled during stop_session leaves .developer/<uuid>/ intact.
    {
        RootActivationController ctrl;
        RootActivationController::RemoveWorkspaceRequest req{};
        req.store = &store;
        req.mgr = &mgr;
        req.instance_id = inst->id;
        req.stop_session = [&](uint32_t, const std::atomic<bool>&) {
            ctrl.request_cancel();
            return true;
        };
        REQUIRE(ctrl.start_remove_workspace(std::move(req)));
        REQUIRE(wait_controller_idle(ctrl));
        const auto st = ctrl.status();
        CHECK(st.error_code == RootErrorCode::None);
        CHECK_FALSE(st.retryable);
        CHECK(st.detail == "Cancelled.");
        CHECK(std::filesystem::is_directory(mgr.developer_instance_dir(inst->instance_uuid)));
    }
}

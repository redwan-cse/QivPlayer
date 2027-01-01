// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/instance_manager.hpp"
#include "app/private_adb_supervisor.hpp"
#include "app/root_catalog.hpp"
#include "app/root_status_contract.hpp"
#include "app/root_workspace.hpp"
#include "devices/qiv_blk.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace qiv::app {

struct RootProbeObservation {
    RootRuntimeState runtime_state = RootRuntimeState::Unknown;
    RootManagerState manager_state = RootManagerState::Unknown;
    std::optional<std::string> magisk_version;
    uint64_t guest_observed_ms = 0u;
};

struct RootProbeTransitionDecision {
    RootPhase next_phase = RootPhase::Off;
    RootErrorCode error_code = RootErrorCode::None;
    bool commit_allowed = false;
    bool preserve_developer_data = true;
    bool retryable = false;
};

struct VerifiedManagedBootArtifacts {
    RootMode mode = RootMode::Stock;
    uint64_t generation = 0u;
    std::filesystem::path android_dir;
    std::filesystem::path kernel_path;
    std::filesystem::path ramdisk_path;
    std::filesystem::path system_img;
    std::filesystem::path vendor_img;
    std::filesystem::path userdata_img;
    std::vector<uint8_t> verified_bzimage;
    std::vector<uint8_t> verified_ramdisk;
    std::vector<std::unique_ptr<qiv::devices::QivBlkDevice>> adopted_blks;
};

[[nodiscard]] RootProbeTransitionDecision evaluate_probe_transition(
    bool is_pending_activation,
    const RootProbeObservation& obs,
    std::string_view expected_magisk_version) noexcept;

// Validates a guest APK path reported by `pm path --user 0 com.topjohnwu.magisk`
// (including Android 11-16 `/data/app/~~<b64>==/<pkg>-<b64>==/base.apk` paths).
[[nodiscard]] bool is_safe_guest_apk_path(std::string_view path) noexcept;

// Unprivileged guest health probe over PrivateAdbSupervisor (strict 127.0.0.1:<port>).
// Never invokes `su` or `adb root`.
[[nodiscard]] std::expected<RootProbeObservation, std::string> probe_developer_guest_health(
    const PrivateAdbSupervisor& adb,
    std::string_view serial,
    const RootTupleEntry& expected_tuple,
    const std::atomic<bool>* cancel = nullptr);

// Opens and verifies every boot artifact strictly once, returning pathless in-memory
// bzImage/ramdisk buffers and adopted QivBlkDevice handles (zero verify-to-boot TOCTOU).
// Never recreates missing Stock userdata.ext4.img during offline recovery.
[[nodiscard]] std::expected<VerifiedManagedBootArtifacts, RootWorkspaceError>
    prepare_verified_managed_boot_artifacts(
        const RootWorkspaceStore& store,
        const InstanceManager& mgr,
        std::string_view instance_id,
        const std::filesystem::path& stock_stage_dir,
        const std::filesystem::path& dev_stage_dir,
        const std::filesystem::path& kernel_path,
        const RootTupleEntry* approved_tuple,
        bool force_stock_offline,
        std::string_view pending_activation_boot_id = {});

[[nodiscard]] std::filesystem::path resolve_developer_stage_dir(
    const std::filesystem::path& stock_stage_dir);

struct RootControllerStatus {
    bool in_progress = false;
    bool retryable = false;
    RootProgressStage stage = RootProgressStage::Idle;
    RootErrorCode error_code = RootErrorCode::None;
    uint64_t bytes_done = 0u;
    uint64_t bytes_total = 0u;
    std::string detail; // sanitized, never host paths or keys
};

// Re-checks workspace state while holding the exclusive InstanceLock after a
// child_commits_candidate launch returns. Returns success without recording
// writer exit if the child committed between pre-lock inspection and relock.
[[nodiscard]] RootControllerStatus finalize_child_commit_under_lock(
    RootWorkspaceStore& store,
    const InstanceLock& lock,
    std::string_view instance_uuid,
    std::string_view boot_id,
    const std::expected<RootProbeObservation, std::string>& probe_res,
    std::string_view expected_magisk_version);

class RootActivationController {
public:
    using StopSessionCallback = std::function<bool(uint32_t timeout_ms, const std::atomic<bool>& cancel)>;
    using DeriveRamdiskCallback = std::function<std::expected<std::filesystem::path, std::string>(
        const std::filesystem::path& pristine_ramdisk,
        const std::filesystem::path& verified_magisk_apk,
        const std::filesystem::path& out_ramdisk,
        const RootTupleEntry& tuple,
        const std::atomic<bool>& cancel)>;
    using DownloadMagiskCallback = std::function<std::expected<std::filesystem::path, std::string>(
        const RootTupleEntry& tuple,
        const std::filesystem::path& cache_dir,
        const std::atomic<bool>& cancel,
        std::function<void(uint64_t done, uint64_t total)> progress_cb)>;
    using StartAndProbeCallback = std::function<std::expected<RootProbeObservation, std::string>(
        const std::string& boot_id,
        const RootTupleEntry& tuple,
        const std::atomic<bool>& cancel)>;
    using LaunchPendingCallback = std::function<std::expected<RootProbeObservation, std::string>(
        const std::string& boot_id,
        const RootTupleEntry& tuple,
        const std::atomic<bool>& cancel,
        const std::function<void()>& on_checking_runtime)>;

    struct EnableRequest {
        RootWorkspaceStore* store = nullptr;
        InstanceManager* mgr = nullptr;
        std::string instance_id;
        std::filesystem::path stock_stage_dir;
        std::filesystem::path dev_stage_dir;
        std::filesystem::path kernel_path;
        std::filesystem::path cache_dir;
        RootTupleEntry tuple{};
        uint32_t stop_timeout_ms = 15000u;
        bool child_commits_candidate = false;
        StopSessionCallback stop_session;
        DownloadMagiskCallback download_magisk;
        DeriveRamdiskCallback derive_ramdisk;
        StartAndProbeCallback start_and_probe;
        LaunchPendingCallback launch_pending;
    };

    struct ReturnToStockRequest {
        RootWorkspaceStore* store = nullptr;
        InstanceManager* mgr = nullptr;
        std::string instance_id;
        std::filesystem::path stock_ramdisk_path;
        uint32_t stop_timeout_ms = 15000u;
        StopSessionCallback stop_session;
    };

    struct RemoveWorkspaceRequest {
        RootWorkspaceStore* store = nullptr;
        InstanceManager* mgr = nullptr;
        std::string instance_id;
        uint32_t stop_timeout_ms = 15000u;
        StopSessionCallback stop_session;
    };

    RootActivationController() = default;
    ~RootActivationController() noexcept;

    RootActivationController(const RootActivationController&) = delete;
    RootActivationController& operator=(const RootActivationController&) = delete;
    RootActivationController(RootActivationController&&) = delete;
    RootActivationController& operator=(RootActivationController&&) = delete;

    [[nodiscard]] bool start_enable(EnableRequest req);
    [[nodiscard]] bool start_return_to_stock(ReturnToStockRequest req);
    [[nodiscard]] bool start_remove_workspace(RemoveWorkspaceRequest req);
    void request_cancel() noexcept;
    void join() noexcept;
    [[nodiscard]] RootControllerStatus status() const;

private:
    bool try_launch_operation(
        RootProgressStage initial_stage,
        std::string detail,
        std::function<void()> task);
    void set_progress(
        RootProgressStage stage,
        std::string detail,
        uint64_t bytes_done = 0u,
        uint64_t bytes_total = 0u);
    void finish_operation(
        RootErrorCode error_code,
        bool retryable,
        std::string detail);

    mutable std::mutex mu_;
    RootControllerStatus status_{};
    std::atomic<bool> cancel_{false};
    std::thread worker_;
};

} // namespace qiv::app

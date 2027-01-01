// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "app/instance_manager.hpp"
#include "app/root_status_contract.hpp"

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace qiv::app {

class PrivateAdbSupervisor;

enum class RootFaultPoint : uint8_t {
    None = 0,
    BeforePointerReplace = 1,
    AfterPointerReplace = 2,
    CorruptJournal = 3,
    AmbiguousPair = 4,
};

struct RootWorkspaceError {
    RootErrorCode code = RootErrorCode::None;
    std::string message;
};

struct RootBootPair {
    RootMode mode = RootMode::Stock;
    uint64_t generation = 0u;
    std::filesystem::path ramdisk_path;
    std::filesystem::path userdata_path;
    std::optional<RootGenerationHashes> boot_hashes;
};

struct RootLiveStatusRead {
    RootStatusSnapshot snapshot{};
    uint64_t file_age_ms = 0u;
};

struct RootWorkspaceInspection {
    std::string instance_uuid;
    RootMode selected_mode = RootMode::Stock;
    std::optional<uint64_t> committed_generation;
    std::optional<uint64_t> last_committed_generation;
    std::optional<uint64_t> pending_generation;
    RootPhase phase = RootPhase::Off;
    RootErrorCode error_code = RootErrorCode::None;
    bool has_developer_dir = false;
    bool journal_corrupt = false;
    bool pointer_ambiguous = false;
    uint64_t epoch = 0u;
};

// Returns true only when GetFileAttributesW explicitly reports operation.json is absent
// (ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND); all other Win32 errors fail closed.
[[nodiscard]] bool win32_op_file_is_absent(DWORD attrs, DWORD last_error) noexcept;

// Single-process operation serialization is guarded by an internal mutex; cross-process
// ownership of mutations must be proven via an exclusive InstanceLock.
class RootWorkspaceStore {
public:
    explicit RootWorkspaceStore(std::filesystem::path developer_root);

    [[nodiscard]] const std::filesystem::path& developer_root() const noexcept {
        return developer_root_;
    }

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> inspect(
        std::string_view instance_uuid) const;

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> begin_enable(
        const InstanceLock& lock,
        InstanceManager& mgr,
        std::string_view instance_id,
        const std::filesystem::path& derived_ramdisk,
        const std::filesystem::path& template_userdata,
        const RootGenerationHashes& hashes,
        std::string_view boot_id,
        RootFaultPoint fault = RootFaultPoint::None);

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> begin_update(
        const InstanceLock& lock,
        std::string_view instance_uuid,
        uint64_t source_generation,
        const std::filesystem::path& derived_ramdisk,
        const RootGenerationHashes& hashes,
        std::string_view boot_id,
        RootFaultPoint fault = RootFaultPoint::None);

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> begin_reopen(
        const InstanceLock& lock,
        std::string_view instance_uuid,
        uint64_t target_generation,
        std::string_view boot_id);

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> commit_candidate(
        const InstanceLock& lock,
        std::string_view instance_uuid,
        std::string_view boot_id,
        bool runtime_responding,
        bool manager_verified,
        RootFaultPoint fault = RootFaultPoint::None);

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> record_writer_exit(
        std::string_view instance_uuid,
        std::string_view boot_id);

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> evaluate_resume(
        std::string_view instance_uuid,
        bool runtime_responding,
        bool manager_verified) const;

    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> reconcile_after_crash(
        const InstanceLock& lock,
        std::string_view instance_uuid);

    // Switches a clean workspace back to Stock mode without deleting developer generations,
    // preserving last_committed_generation and incrementing epoch so begin_reopen() can restore it.
    [[nodiscard]] std::expected<RootWorkspaceInspection, RootWorkspaceError> switch_to_stock(
        const InstanceLock& lock,
        std::string_view instance_uuid);

    [[nodiscard]] std::expected<RootBootPair, RootWorkspaceError> select_stock_offline(
        const InstanceManager& mgr,
        std::string_view instance_id,
        const std::filesystem::path& stock_ramdisk) const;

    [[nodiscard]] std::expected<RootBootPair, RootWorkspaceError> resolve_boot_pair(
        const InstanceManager& mgr,
        std::string_view instance_id,
        const std::filesystem::path& stock_ramdisk) const;

    // Resolves an uncommitted Published candidate generation strictly matching pending_boot_id
    // (for managed --activate-root-pending child verification and commit).
    [[nodiscard]] std::expected<RootBootPair, RootWorkspaceError> resolve_pending_boot_pair(
        const InstanceManager& mgr,
        std::string_view instance_id,
        std::string_view pending_boot_id) const;

    // Atomically writes or reads the bounded (<= 4096 B) host-private live_status.json snapshot
    // inside an existing developer workspace directory. Never creates .developer/<uuid>/.
    [[nodiscard]] std::expected<void, RootWorkspaceError> write_live_status_snapshot(
        std::string_view instance_uuid,
        const RootStatusSnapshot& snapshot) const;
    [[nodiscard]] std::expected<std::optional<RootLiveStatusRead>, RootWorkspaceError>
        read_live_status_snapshot(std::string_view instance_uuid) const;
    void clear_live_status_snapshot(std::string_view instance_uuid) const noexcept;

    [[nodiscard]] std::expected<void, RootWorkspaceError> remove_developer_workspace(
        const InstanceManager& mgr,
        std::string_view instance_id);

private:
    std::filesystem::path developer_root_;
    mutable std::mutex op_mu_;
};

[[nodiscard]] std::expected<uint64_t, std::string> parse_guest_uptime_ms(
    std::string_view uptime_text) noexcept;

[[nodiscard]] std::expected<std::string, RootWorkspaceError> build_readonly_status_push_payload(
    const RootStatusSnapshot& snapshot,
    std::string_view serial);

[[nodiscard]] std::expected<uint64_t, std::string> read_guest_monotonic_ms(
    const PrivateAdbSupervisor& adb,
    std::string_view serial,
    const std::atomic<bool>* cancel = nullptr);

[[nodiscard]] std::expected<void, RootWorkspaceError> publish_readonly_status_snapshot(
    const PrivateAdbSupervisor& adb,
    std::string_view serial,
    const RootStatusSnapshot& snapshot);

} // namespace qiv::app

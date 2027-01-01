// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace qiv::app {

inline constexpr uint32_t kRootStatusSchemaVersion = 1u;
inline constexpr size_t kMaxRootStatusJsonBytes = 4096u;
inline constexpr size_t kMaxRootJournalJsonBytes = 8192u;
inline constexpr uint64_t kMaxRootObservationTtlMs = 30000u;
inline constexpr uint64_t kMaxRootSafeInt = 9007199254740991ULL; // 2^53 - 1
inline constexpr std::string_view kRootRuntimeSource = "daemonVersion";
inline constexpr std::string_view kRootManagerSource = "packageIdentity";

enum class RootMode : uint8_t {
    Stock = 0,
    Developer = 1,
};

enum class RootRunningMode : uint8_t {
    Stock = 0,
    Developer = 1,
    Stopped = 2,
    Unknown = 3,
};

enum class RootPhase : uint8_t {
    Off = 0,
    Preparing = 1,
    Booting = 2,
    Verifying = 3,
    Active = 4,
    Degraded = 5,
    Restoring = 6,
    RecoveryRequired = 7,
};

enum class RootRuntimeState : uint8_t {
    Responding = 0,
    Absent = 1,
    Unknown = 2,
    Incompatible = 3,
};

enum class RootManagerState : uint8_t {
    Verified = 0,
    Absent = 1,
    Unknown = 2,
    Incompatible = 3,
};

enum class RootErrorCode : uint8_t {
    None = 0,
    RuntimeUnavailable = 1,
    ManagerUnavailable = 2,
    Incompatible = 3,
    AmbiguousPair = 4,
    Busy = 5,
    Timeout = 6,
    StockMissing = 7,
};

enum class RootOperationKind : uint8_t {
    Enable = 0,
    Update = 1,
    Reopen = 2,
    Retry = 3,
    Stock = 4,
};

enum class RootOperationStage : uint8_t {
    Journal = 0,
    Copying = 1,
    Published = 2,
    Booting = 3,
    Verifying = 4,
    Committed = 5,
    Cancelled = 6,
};

enum class RootProgressStage : uint8_t {
    Idle = 0,
    CheckingCompatibility,
    VerifyingDownload,
    PreparingWorkspace,
    StartingAndroid,
    CheckingRuntime,
    ReturningToStock,
    RemovingWorkspace,
};

struct RootRuntimeObservation {
    RootRuntimeState state = RootRuntimeState::Unknown;
    std::string source = "daemonVersion";
    uint64_t observed_at_ms = 0u;
    uint64_t expires_at_ms = 0u;
};

struct RootManagerObservation {
    RootManagerState state = RootManagerState::Unknown;
    std::string source = "packageIdentity";
    uint64_t observed_at_ms = 0u;
    uint64_t expires_at_ms = 0u;
};

struct RootStatusSnapshot {
    uint32_t schema = kRootStatusSchemaVersion;
    std::string instance_id;
    uint64_t generation = 0u;
    std::string boot_id;
    uint64_t sequence = 1u;
    std::optional<RootMode> requested_mode;
    RootMode selected_mode = RootMode::Stock;
    RootRunningMode running_mode = RootRunningMode::Stopped;
    RootPhase phase = RootPhase::Off;
    RootRuntimeObservation runtime{};
    RootManagerObservation manager{};
    std::string build_id;
    std::optional<std::string> magisk_version;
    std::optional<std::string> qiv_root_version;
    RootErrorCode error_code = RootErrorCode::None;
    bool retryable = false;
};

struct RootSessionContext {
    std::string instance_id;
    uint64_t generation = 0u;
    std::string boot_id;
    uint64_t last_sequence = 0u;
    uint64_t now_ms = 0u;
};

struct RootStateRecord {
    uint32_t schema = kRootStatusSchemaVersion;
    std::string instance_uuid;
    RootMode selected_mode = RootMode::Stock;
    uint64_t generation = 0u;
    uint64_t last_committed_generation = 0u;
    uint64_t epoch = 0u;
    bool ambiguous = false;
};

struct RootOperationRecord {
    uint32_t schema = kRootStatusSchemaVersion;
    std::string instance_uuid;
    RootOperationKind kind = RootOperationKind::Enable;
    uint64_t epoch = 0u;
    uint64_t candidate_generation = 0u;
    uint64_t source_generation = 0u;
    std::string boot_id;
    RootOperationStage stage = RootOperationStage::Journal;
    bool writer_exited = false;
};

struct RootGenerationHashes {
    std::string kernel_sha256;
    std::string system_sha256;
    std::string vendor_sha256;
    std::string ramdisk_sha256;
    std::string initial_userdata_sha256;
};

struct RootBootManifest {
    uint32_t schema = kRootStatusSchemaVersion;
    std::string instance_uuid;
    uint64_t generation = 0u;
    RootGenerationHashes hashes{};
};

[[nodiscard]] const char* root_mode_to_string(RootMode v) noexcept;
[[nodiscard]] std::optional<RootMode> parse_root_mode(std::string_view s) noexcept;

[[nodiscard]] const char* root_running_mode_to_string(RootRunningMode v) noexcept;
[[nodiscard]] std::optional<RootRunningMode> parse_root_running_mode(std::string_view s) noexcept;

[[nodiscard]] const char* root_phase_to_string(RootPhase v) noexcept;
[[nodiscard]] std::optional<RootPhase> parse_root_phase(std::string_view s) noexcept;

[[nodiscard]] const char* root_runtime_state_to_string(RootRuntimeState v) noexcept;
[[nodiscard]] std::optional<RootRuntimeState> parse_root_runtime_state(std::string_view s) noexcept;

[[nodiscard]] const char* root_manager_state_to_string(RootManagerState v) noexcept;
[[nodiscard]] std::optional<RootManagerState> parse_root_manager_state(std::string_view s) noexcept;

[[nodiscard]] const char* root_error_code_to_string(RootErrorCode v) noexcept;
[[nodiscard]] std::optional<RootErrorCode> parse_root_error_code(std::string_view s) noexcept;

[[nodiscard]] const char* root_operation_kind_to_string(RootOperationKind v) noexcept;
[[nodiscard]] std::optional<RootOperationKind> parse_root_operation_kind(std::string_view s) noexcept;

[[nodiscard]] const char* root_operation_stage_to_string(RootOperationStage v) noexcept;
[[nodiscard]] std::optional<RootOperationStage> parse_root_operation_stage(std::string_view s) noexcept;

// Matches status.schema.json UUID regex: ^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}$.
[[nodiscard]] bool is_valid_root_contract_uuid(std::string_view uuid) noexcept;

// Matches lowercase 64-character SHA-256 hex digest.
[[nodiscard]] bool is_valid_sha256_hex(std::string_view digest) noexcept;

// Applies observation validity window [observed_at_ms, expires_at_ms); returns Unknown outside it.
[[nodiscard]] RootRuntimeState effective_runtime_state(
    const RootStatusSnapshot& s,
    uint64_t now_ms) noexcept;
[[nodiscard]] RootManagerState effective_manager_state(
    const RootStatusSnapshot& s,
    uint64_t now_ms) noexcept;

[[nodiscard]] std::expected<void, std::string> validate_root_status_snapshot(
    const RootStatusSnapshot& s);

[[nodiscard]] std::expected<std::string, std::string> serialize_root_status_json(
    const RootStatusSnapshot& s);

[[nodiscard]] std::expected<RootStatusSnapshot, std::string> parse_root_status_json(
    std::string_view json,
    std::optional<RootSessionContext> session = std::nullopt);

[[nodiscard]] std::string format_sanitized_root_diagnostic(
    const RootStatusSnapshot& s,
    std::string_view tuple_id);

[[nodiscard]] std::expected<void, std::string> validate_root_state_record(
    const RootStateRecord& r);
[[nodiscard]] std::expected<std::string, std::string> serialize_root_state_json(
    const RootStateRecord& r);
[[nodiscard]] std::expected<RootStateRecord, std::string> parse_root_state_json(
    std::string_view json);

[[nodiscard]] std::expected<void, std::string> validate_root_operation_record(
    const RootOperationRecord& r);
[[nodiscard]] std::expected<std::string, std::string> serialize_root_operation_json(
    const RootOperationRecord& r);
[[nodiscard]] std::expected<RootOperationRecord, std::string> parse_root_operation_json(
    std::string_view json);

[[nodiscard]] std::expected<void, std::string> validate_root_generation_hashes(
    const RootGenerationHashes& h);
[[nodiscard]] std::expected<void, std::string> validate_root_boot_manifest(
    const RootBootManifest& m);
[[nodiscard]] std::expected<std::string, std::string> serialize_root_boot_manifest_json(
    const RootBootManifest& m);
[[nodiscard]] std::expected<RootBootManifest, std::string> parse_root_boot_manifest_json(
    std::string_view json);

} // namespace qiv::app

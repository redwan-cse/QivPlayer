// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace qiv::app {

// Three GPU tiers since Phase 6I (decision D18). There is no "Default" tier: every instance reports
// one of the three tiers or a Custom identity.
enum class GpuPresetTier : uint8_t {
    Low = 0,
    Medium,
    High,
};

// Non-forced RAM / Storage / CPU suggestion tailored to a verified device preset.
struct RecommendedMemoryTier {
    const char* label = "";
    uint32_t vcpus = 4u;
    uint32_t ram_mb = 4096u;
    uint32_t storage_gb = 64u;
};

// Verified, manufacturer-accurate Android device identity preset (Option A: clean boot-time
// ro.product.* identity preserving genuine AOSP 16 ro.build.fingerprint).
struct DeviceModelPreset {
    const char* id = "";
    const char* display_name = "";
    const char* marketing_name = "";
    const char* brand = "";
    const char* manufacturer = "";
    const char* model = "";
    const char* device_code = "";
    const char* default_gpu_preset_id = "adreno_740";
    GpuPresetTier gpu_tier = GpuPresetTier::Medium;
    const char* real_specs = "";
    std::array<RecommendedMemoryTier, 3> recommended_tiers{};
    size_t recommended_tier_count = 0u;
};

// Selectable virtual GPU identity preset reported via GL_VENDOR/GL_RENDERER and Vulkan deviceName.
// Strictly identity-only: never alters rendering backend, resource limits, or advertises fake extensions.
struct GpuModelPreset {
    const char* id = "";
    const char* display_name = "";
    const char* vendor = "";
    const char* renderer = "";
    uint32_t vulkan_vendor_id = 0u;
    GpuPresetTier tier = GpuPresetTier::Medium;
    const char* chipset = "";
    const char* generation = "";
    const char* board_platform = "";
    const char* soc_manufacturer = "";
    const char* soc_model = "";
};

// Single compile-time identity policy switch (Phase 7A.5 S3.6 / #11, D9 + Phase 6I D17).
// Build-time controlled via -DQIV_IDENTITY_POLICY=PresetsOptIn|NeutralOnly|PresetsDefault.
// Public Release builds default to PresetsOptIn (with NeutralOnly as fallback) and reject
// PresetsDefault at configure time.
enum class IdentityPolicy : uint8_t {
    NeutralOnly = 0, // Neutral "QivPlayer" identity only; OEM presets are not offered.
    PresetsOptIn,    // D17 reference profile retained; neutral boot until user explicitly opts in.
    PresetsDefault,  // Internal developer mode: D17 activates automatically on new instances.
};

#if defined(QIV_IDENTITY_POLICY_NEUTRAL_ONLY) && QIV_IDENTITY_POLICY_NEUTRAL_ONLY
inline constexpr IdentityPolicy kIdentityPolicy = IdentityPolicy::NeutralOnly;
#elif defined(QIV_IDENTITY_POLICY_PRESETS_DEFAULT) && QIV_IDENTITY_POLICY_PRESETS_DEFAULT
inline constexpr IdentityPolicy kIdentityPolicy = IdentityPolicy::PresetsDefault;
#else
inline constexpr IdentityPolicy kIdentityPolicy = IdentityPolicy::PresetsOptIn;
#endif

// Identity of every new instance under PresetsDefault (decision D17).
inline constexpr std::string_view kDefaultModelPresetId = "samsung_s23_ultra";
inline constexpr std::string_view kDefaultGpuPresetId = "adreno_740";

// Preset id of a hand-entered identity. The same id is used for the device and for the GPU.
inline constexpr std::string_view kCustomPresetId = "custom";

// Engineering baseline: the ids InstanceConfig{} starts with. With them the launch plan adds no
// identity arguments and the image reports its own names. Tests and direct boots use the baseline.
// It is not in the catalog, the UI never offers it, and load_instance() never returns it.
inline constexpr std::string_view kBaselineModelPresetId = "qivplayer";
inline constexpr std::string_view kBaselineGpuPresetId = "default";

[[nodiscard]] std::span<const DeviceModelPreset> device_model_presets() noexcept;
[[nodiscard]] const DeviceModelPreset* find_device_model_preset(std::string_view id) noexcept;

[[nodiscard]] std::span<const GpuModelPreset> gpu_model_presets() noexcept;
[[nodiscard]] const GpuModelPreset* find_gpu_model_preset(std::string_view id) noexcept;

// The catalog entries behind kDefaultModelPresetId and kDefaultGpuPresetId.
[[nodiscard]] const DeviceModelPreset& default_device_model_preset() noexcept;
[[nodiscard]] const GpuModelPreset& default_gpu_model_preset() noexcept;

// Maps a stored preset id onto the Phase 6I catalog (decision D21). The result is always a catalog
// id or kCustomPresetId: retired, unknown, empty and baseline ids move to a current entry.
[[nodiscard]] std::string_view migrate_legacy_gpu_preset_id(std::string_view legacy_id) noexcept;
[[nodiscard]] std::string_view migrate_legacy_model_preset_id(std::string_view legacy_id) noexcept;

// Shared kernel-cmdline / UI / validation length limits for Option A boot identity props.
inline constexpr size_t kMaxBootIdentityShortLen = 32u; // brand, manufacturer, device_code, gpu_vendor
inline constexpr size_t kMaxBootIdentityLongLen = 48u;  // model, gpu_renderer

// Encodes a human-readable device/GPU string into a kernel-cmdline-safe token:
// permits only printable ASCII [A-Za-z0-9._()+- ] (spaces encoded as '~'), rejects '~',
// quotes, '=', ';', control chars, and values exceeding max_len.
[[nodiscard]] std::optional<std::string> encode_boot_prop_value(
    std::string_view raw,
    size_t max_len = kMaxBootIdentityLongLen);

// Decodes '~' back into spaces (matching guest init/HAL decoder).
[[nodiscard]] std::string decode_boot_prop_value(std::string_view encoded);

// Validates virtual SIM phone number (MSISDN): optional leading '+' followed by 4..17 ASCII digits.
[[nodiscard]] bool is_valid_msisdn(std::string_view phone) noexcept;

// The identity strings of one instance, without the rest of InstanceConfig, so the rules below can
// be tested without Windows headers.
struct DeviceIdentity {
    std::string preset_id;
    std::string brand;
    std::string manufacturer;
    std::string model;
    std::string device_code;
    [[nodiscard]] bool operator==(const DeviceIdentity&) const = default;
};

struct GpuIdentity {
    std::string preset_id;
    std::string vendor;
    std::string renderer;
    [[nodiscard]] bool operator==(const GpuIdentity&) const = default;
};

[[nodiscard]] DeviceIdentity default_device_identity();
[[nodiscard]] GpuIdentity default_gpu_identity();
[[nodiscard]] DeviceIdentity default_reference_device_identity();
[[nodiscard]] GpuIdentity default_reference_gpu_identity();
[[nodiscard]] DeviceIdentity default_device_identity_for_policy(IdentityPolicy policy);
[[nodiscard]] GpuIdentity default_gpu_identity_for_policy(IdentityPolicy policy);
[[nodiscard]] bool presets_allowed_under_policy(IdentityPolicy policy) noexcept;
[[nodiscard]] bool default_overrides_enabled_for_policy(IdentityPolicy policy) noexcept;
[[nodiscard]] bool should_emit_identity_overrides(IdentityPolicy policy, bool user_enabled) noexcept;

// True when every string is non-empty and can be passed on the kernel command line.
[[nodiscard]] bool is_valid_custom_device_identity(
    std::string_view brand,
    std::string_view manufacturer,
    std::string_view model,
    std::string_view device_code);
[[nodiscard]] bool is_valid_custom_gpu_identity(std::string_view vendor, std::string_view renderer);

// Returns an identity that is safe to store and to boot (decision D21):
// - the preset id goes through the migration map first;
// - a catalog id always carries the catalog's strings;
// - a Custom identity keeps its strings when they are valid, and falls back to the default
//   identity when they are not.
[[nodiscard]] DeviceIdentity normalize_device_identity(DeviceIdentity in);
[[nodiscard]] GpuIdentity normalize_gpu_identity(GpuIdentity in);

} // namespace qiv::app

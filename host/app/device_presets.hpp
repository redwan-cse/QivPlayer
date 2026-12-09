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

enum class GpuPresetTier : uint8_t {
    Default = 0,
    Low,
    Medium,
    High,
    Ultra,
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
    const char* default_gpu_preset_id = "default";
    GpuPresetTier gpu_tier = GpuPresetTier::Default;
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
    GpuPresetTier tier = GpuPresetTier::Default;
    const char* chipset = "";
    const char* generation = "";
    bool is_primary_tier = false;
};

[[nodiscard]] std::span<const DeviceModelPreset> device_model_presets() noexcept;
[[nodiscard]] const DeviceModelPreset* find_device_model_preset(std::string_view id) noexcept;

[[nodiscard]] std::span<const GpuModelPreset> gpu_model_presets() noexcept;
[[nodiscard]] const GpuModelPreset* find_gpu_model_preset(std::string_view id) noexcept;

// Maps legacy removed GPU/device preset IDs from pre-6G instance.json files onto the
// canonical 4-tier Adreno GPU (+ Default) and 14-model catalog non-destructively.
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

} // namespace qiv::app

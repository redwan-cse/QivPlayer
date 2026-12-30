// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/device_presets.hpp"

namespace qiv::app {

namespace {

constexpr std::array<DeviceModelPreset, 8> kDeviceModelPresets = {{
    // High Tier (Adreno 840 · Snapdragon 8 Elite Gen 5 · 2025-2026)
    {
        "samsung_s26_ultra",
        "Samsung Galaxy S26 Ultra (SM-S948B)",
        "Galaxy S26 Ultra",
        "samsung",
        "samsung",
        "SM-S948B",
        "m3q",
        "adreno_840",
        GpuPresetTier::High,
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Snapdragon 8 Elite Gen 5 · Adreno 840",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "oneplus_15",
        "OnePlus 15 (CPH2747)",
        "OnePlus 15",
        "OnePlus",
        "OnePlus",
        "CPH2747",
        "OP60FFL1",
        "adreno_840",
        GpuPresetTier::High,
        "Real hardware: 12-16 GB RAM / 256-512 GB · Snapdragon 8 Elite Gen 5 · Adreno 840",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "xiaomi_17",
        "Xiaomi 17 (25113PN0EG)",
        "Xiaomi 17",
        "Xiaomi",
        "Xiaomi",
        "25113PN0EG",
        "pudding",
        "adreno_840",
        GpuPresetTier::High,
        "Real hardware: 12-16 GB RAM / 256-512 GB · Snapdragon 8 Elite Gen 5 · Adreno 840",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    // Medium Tier, the default (Adreno 740 · Snapdragon 8 Gen 2 · 2022-2023)
    {
        "samsung_s23_ultra",
        "Samsung Galaxy S23 Ultra (SM-S918B)",
        "Galaxy S23 Ultra",
        "samsung",
        "samsung",
        "SM-S918B",
        "dm3q",
        "adreno_740",
        GpuPresetTier::Medium,
        "Real hardware: 8-12 GB RAM / 256 GB-1 TB · Snapdragon 8 Gen 2 · Adreno 740",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "oneplus_11",
        "OnePlus 11 (CPH2449)",
        "OnePlus 11",
        "OnePlus",
        "OnePlus",
        "CPH2449",
        "OP594DL1",
        "adreno_740",
        GpuPresetTier::Medium,
        "Real hardware: 8-16 GB RAM / 128-256 GB · Snapdragon 8 Gen 2 · Adreno 740",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "xiaomi_13",
        "Xiaomi 13 (2211133G)",
        "Xiaomi 13",
        "Xiaomi",
        "Xiaomi",
        "2211133G",
        "fuxi",
        "adreno_740",
        GpuPresetTier::Medium,
        "Real hardware: 8-12 GB RAM / 256 GB · Snapdragon 8 Gen 2 · Adreno 740",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "samsung_tab_s9_ultra",
        "Samsung Galaxy Tab S9 Ultra (SM-X910)",
        "Galaxy Tab S9 Ultra",
        "samsung",
        "samsung",
        "SM-X910",
        "gts9uwifi",
        "adreno_740",
        GpuPresetTier::Medium,
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Snapdragon 8 Gen 2 · Adreno 740",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    // Low Tier (Adreno 710 · Snapdragon 6 Gen 3 · 2025)
    {
        "samsung_a36_5g",
        "Samsung Galaxy A36 5G (SM-A366B)",
        "Galaxy A36 5G",
        "samsung",
        "samsung",
        "SM-A366B",
        "a36xq",
        "adreno_710",
        GpuPresetTier::Low,
        "Real hardware: 6-12 GB RAM / 128-256 GB · Snapdragon 6 Gen 3 · Adreno 710",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
}};

// Three tiers, in the order the GPU list shows them (decision D18).
constexpr std::array<GpuModelPreset, 3> kGpuModelPresets = {{
    {"adreno_710", "Low: Adreno (TM) 710", "Qualcomm", "Adreno (TM) 710", 0x5143u,
     GpuPresetTier::Low, "Snapdragon 6 Gen 3 / 7s Gen 2", "2023-2025",
     "parrot", "Qualcomm", "SM6475"},
    {"adreno_740", "Medium (Default): Adreno (TM) 740", "Qualcomm", "Adreno (TM) 740", 0x5143u,
     GpuPresetTier::Medium, "Snapdragon 8 Gen 2", "2022-2023",
     "kalama", "Qualcomm", "SM8550"},
    {"adreno_840", "High: Adreno (TM) 840", "Qualcomm", "Adreno (TM) 840", 0x5143u,
     GpuPresetTier::High, "Snapdragon 8 Elite Gen 5", "2025-2026",
     "sun", "Qualcomm", "SM8750"},
}};

} // namespace

std::span<const DeviceModelPreset> device_model_presets() noexcept {
    return kDeviceModelPresets;
}

const DeviceModelPreset* find_device_model_preset(std::string_view id) noexcept {
    for (const auto& preset : kDeviceModelPresets) {
        if (id == preset.id) {
            return &preset;
        }
    }
    return nullptr;
}

std::span<const GpuModelPreset> gpu_model_presets() noexcept {
    return kGpuModelPresets;
}

const GpuModelPreset* find_gpu_model_preset(std::string_view id) noexcept {
    for (const auto& preset : kGpuModelPresets) {
        if (id == preset.id) {
            return &preset;
        }
    }
    return nullptr;
}

const DeviceModelPreset& default_device_model_preset() noexcept {
    const DeviceModelPreset* preset = find_device_model_preset(kDefaultModelPresetId);
    // The unit tests prove the default id is in the catalog. The fallback keeps this total.
    return (preset != nullptr) ? *preset : kDeviceModelPresets.front();
}

const GpuModelPreset& default_gpu_model_preset() noexcept {
    const GpuModelPreset* preset = find_gpu_model_preset(kDefaultGpuPresetId);
    return (preset != nullptr) ? *preset : kGpuModelPresets.front();
}

std::string_view migrate_legacy_gpu_preset_id(std::string_view legacy_id) noexcept {
    if (legacy_id == kCustomPresetId || find_gpu_model_preset(legacy_id) != nullptr) {
        return legacy_id;
    }
    if (legacy_id == "adreno_830") {
        return "adreno_840";
    }
    // The retired Low tier and the id that an older catalog folded into it.
    if (legacy_id == "adreno_540" || legacy_id == "adreno_530") {
        return "adreno_710";
    }
    // Everything else moves to the default tier: the baseline id "default", an empty id, the retired
    // Medium tier (adreno_640) and the ids older catalogs folded into it (adreno_650, adreno_618),
    // adreno_750, the retired non-Adreno ids, and ids this build does not know.
    return kDefaultGpuPresetId;
}

std::string_view migrate_legacy_model_preset_id(std::string_view legacy_id) noexcept {
    if (legacy_id == kCustomPresetId || find_device_model_preset(legacy_id) != nullptr) {
        return legacy_id;
    }
    if (legacy_id == "samsung_s25_ultra") {
        return "samsung_s26_ultra";
    }
    if (legacy_id == "oneplus_13") {
        return "oneplus_15";
    }
    if (legacy_id == "xiaomi_14_ultra") {
        return "xiaomi_17";
    }
    // Same tier, same brand.
    if (legacy_id == "oneplus_12" || legacy_id == "oneplus_7t") {
        return "oneplus_11";
    }
    // The retired Low tier phones.
    if (legacy_id == "samsung_s8" || legacy_id == "pixel_2" || legacy_id == "oneplus_5t") {
        return "samsung_a36_5g";
    }
    // Everything else moves to the default device: the baseline id "qivplayer", an empty id, the
    // retired Medium tier phones (samsung_s10, pixel_4), the ids older catalogs folded into those
    // (pixel_9_pro_xl, pixel_8a, samsung_a55) or into this device (samsung_s24_ultra,
    // asus_rog_8_pro, redmagic_9_pro, sony_xperia_1_vi), and ids this build does not know.
    return kDefaultModelPresetId;
}

std::optional<std::string> encode_boot_prop_value(std::string_view raw, size_t max_len) {
    if (raw.empty() || raw.size() > max_len) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == ' ') {
            out.push_back('~');
            continue;
        }
        const bool ok = (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-' ||
                        c == '+' || c == '(' || c == ')';
        if (!ok) {
            return std::nullopt;
        }
        out.push_back(c);
    }
    return out;
}

std::string decode_boot_prop_value(std::string_view encoded) {
    std::string out(encoded);
    for (char& c : out) {
        if (c == '~') {
            c = ' ';
        }
    }
    return out;
}

bool is_valid_msisdn(std::string_view phone) noexcept {
    if (phone.size() < 4u || phone.size() > 18u) {
        return false;
    }
    size_t start = 0u;
    if (phone[0] == '+') {
        start = 1u;
        if (phone.size() < 5u) {
            return false;
        }
    }
    for (size_t i = start; i < phone.size(); ++i) {
        if (phone[i] < '0' || phone[i] > '9') {
            return false;
        }
    }
    return true;
}

DeviceIdentity default_reference_device_identity() {
    const DeviceModelPreset& preset = default_device_model_preset();
    return DeviceIdentity{preset.id, preset.brand, preset.manufacturer, preset.model, preset.device_code};
}

GpuIdentity default_reference_gpu_identity() {
    const GpuModelPreset& preset = default_gpu_model_preset();
    return GpuIdentity{preset.id, preset.vendor, preset.renderer};
}

DeviceIdentity default_device_identity_for_policy(IdentityPolicy policy) {
    if (policy != IdentityPolicy::PresetsDefault) {
        return DeviceIdentity{
            std::string(kBaselineModelPresetId),
            "QivPlayer",
            "QivPlayer",
            "QivPlayer",
            "qivplayer",
        };
    }
    return default_reference_device_identity();
}

GpuIdentity default_gpu_identity_for_policy(IdentityPolicy policy) {
    if (policy != IdentityPolicy::PresetsDefault) {
        return GpuIdentity{
            std::string(kBaselineGpuPresetId),
            "QivPlayer",
            "QivPlayer Virtual GPU",
        };
    }
    return default_reference_gpu_identity();
}

bool presets_allowed_under_policy(IdentityPolicy policy) noexcept {
    return policy != IdentityPolicy::NeutralOnly;
}

bool default_overrides_enabled_for_policy(IdentityPolicy policy) noexcept {
    return policy == IdentityPolicy::PresetsDefault;
}

bool should_emit_identity_overrides(IdentityPolicy policy, bool user_enabled) noexcept {
    switch (policy) {
        case IdentityPolicy::NeutralOnly:
            return false;
        case IdentityPolicy::PresetsOptIn:
            return user_enabled;
        case IdentityPolicy::PresetsDefault:
            return true;
    }
    return false;
}

DeviceIdentity default_device_identity() {
    return default_device_identity_for_policy(kIdentityPolicy);
}

GpuIdentity default_gpu_identity() {
    return default_gpu_identity_for_policy(kIdentityPolicy);
}

bool is_valid_custom_device_identity(
    std::string_view brand,
    std::string_view manufacturer,
    std::string_view model,
    std::string_view device_code) {
    return encode_boot_prop_value(brand, kMaxBootIdentityShortLen).has_value() &&
           encode_boot_prop_value(manufacturer, kMaxBootIdentityShortLen).has_value() &&
           encode_boot_prop_value(model, kMaxBootIdentityLongLen).has_value() &&
           encode_boot_prop_value(device_code, kMaxBootIdentityShortLen).has_value();
}

bool is_valid_custom_gpu_identity(std::string_view vendor, std::string_view renderer) {
    return encode_boot_prop_value(vendor, kMaxBootIdentityShortLen).has_value() &&
           encode_boot_prop_value(renderer, kMaxBootIdentityLongLen).has_value();
}

DeviceIdentity normalize_device_identity(DeviceIdentity in) {
    const std::string_view migrated = migrate_legacy_model_preset_id(in.preset_id);
    if (migrated == kCustomPresetId) {
        if (is_valid_custom_device_identity(in.brand, in.manufacturer, in.model, in.device_code)) {
            return in;
        }
        return default_reference_device_identity();
    }
    const DeviceModelPreset* preset = find_device_model_preset(migrated);
    if (preset == nullptr) {
        return default_reference_device_identity();
    }
    return DeviceIdentity{preset->id, preset->brand, preset->manufacturer, preset->model, preset->device_code};
}

GpuIdentity normalize_gpu_identity(GpuIdentity in) {
    const std::string_view migrated = migrate_legacy_gpu_preset_id(in.preset_id);
    if (migrated == kCustomPresetId) {
        if (is_valid_custom_gpu_identity(in.vendor, in.renderer)) {
            return in;
        }
        return default_reference_gpu_identity();
    }
    const GpuModelPreset* preset = find_gpu_model_preset(migrated);
    if (preset == nullptr) {
        return default_reference_gpu_identity();
    }
    return GpuIdentity{preset->id, preset->vendor, preset->renderer};
}

} // namespace qiv::app

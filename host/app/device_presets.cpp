// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/device_presets.hpp"

namespace qiv::app {

namespace {

constexpr std::array<DeviceModelPreset, 14> kDeviceModelPresets = {{
    // Base QivPlayer identity
    {
        "qivplayer",
        "QivPlayer (Default)",
        "QivPlayer",
        "QivPlayer",
        "QivPlayer",
        "QivPlayer",
        "qivplayer",
        "default",
        GpuPresetTier::Default,
        "Clean Base Model · Recommended 4-8 GB RAM / 64-128 GB Storage",
        {{
            {"2 GB / 64 GB (Light)", 2u, 2048u, 64u},
            {"4 GB / 64 GB (Balanced)", 4u, 4096u, 64u},
            {"8 GB / 128 GB (High)", 6u, 8192u, 128u},
        }},
        3u,
    },
    // Ultra Tier — Flagship (Adreno 840 · Snapdragon 8 Elite Gen 5 · 2025-2026)
    {
        "samsung_s26_ultra",
        "Samsung Galaxy S26 Ultra (SM-S948B)",
        "Galaxy S26 Ultra",
        "samsung",
        "samsung",
        "SM-S948B",
        "m3q",
        "adreno_840",
        GpuPresetTier::Ultra,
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
        GpuPresetTier::Ultra,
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
        GpuPresetTier::Ultra,
        "Real hardware: 12-16 GB RAM / 256-512 GB · Snapdragon 8 Elite Gen 5 · Adreno 840",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    // High Tier — Performance (Adreno 740 · Snapdragon 8 Gen 2 · 2022-2023)
    {
        "samsung_s23_ultra",
        "Samsung Galaxy S23 Ultra (SM-S918B)",
        "Galaxy S23 Ultra",
        "samsung",
        "samsung",
        "SM-S918B",
        "dm3q",
        "adreno_740",
        GpuPresetTier::High,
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
        GpuPresetTier::High,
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
        GpuPresetTier::High,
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
        GpuPresetTier::High,
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Snapdragon 8 Gen 2 · Adreno 740",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    // Medium Tier — Balanced (Adreno 640 · Snapdragon 855/855+ · 2019)
    {
        "samsung_s10",
        "Samsung Galaxy S10 (SM-G973U)",
        "Galaxy S10",
        "samsung",
        "samsung",
        "SM-G973U",
        "beyond1q",
        "adreno_640",
        GpuPresetTier::Medium,
        "Real hardware: 8 GB RAM / 128-512 GB · Snapdragon 855 · Adreno 640",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "pixel_4",
        "Google Pixel 4",
        "Pixel 4",
        "google",
        "Google",
        "Pixel 4",
        "flame",
        "adreno_640",
        GpuPresetTier::Medium,
        "Real hardware: 6 GB RAM / 64-128 GB · Snapdragon 855 · Adreno 640",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
        }},
        3u,
    },
    {
        "oneplus_7t",
        "OnePlus 7T (HD1905)",
        "OnePlus 7T",
        "OnePlus",
        "OnePlus",
        "HD1905",
        "OnePlus7T",
        "adreno_640",
        GpuPresetTier::Medium,
        "Real hardware: 8 GB RAM / 128-256 GB · Snapdragon 855+ · Adreno 640",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    // Low Tier — Legacy (Adreno 540 · Snapdragon 835 · 2017)
    {
        "samsung_s8",
        "Samsung Galaxy S8 (SM-G950U)",
        "Galaxy S8",
        "samsung",
        "samsung",
        "SM-G950U",
        "dreamqltesq",
        "adreno_540",
        GpuPresetTier::Low,
        "Real hardware: 4 GB RAM / 64 GB · Snapdragon 835 · Adreno 540",
        {{
            {"2 GB / 64 GB", 2u, 2048u, 64u},
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"4 GB / 128 GB", 4u, 4096u, 128u},
        }},
        3u,
    },
    {
        "pixel_2",
        "Google Pixel 2",
        "Pixel 2",
        "google",
        "Google",
        "Pixel 2",
        "walleye",
        "adreno_540",
        GpuPresetTier::Low,
        "Real hardware: 4 GB RAM / 64-128 GB · Snapdragon 835 · Adreno 540",
        {{
            {"2 GB / 64 GB", 2u, 2048u, 64u},
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"4 GB / 128 GB", 4u, 4096u, 128u},
        }},
        3u,
    },
    {
        "oneplus_5t",
        "OnePlus 5T (ONEPLUS A5010)",
        "OnePlus 5T",
        "OnePlus",
        "OnePlus",
        "ONEPLUS A5010",
        "OnePlus5T",
        "adreno_540",
        GpuPresetTier::Low,
        "Real hardware: 6-8 GB RAM / 64-128 GB · Snapdragon 835 · Adreno 540",
        {{
            {"2 GB / 64 GB", 2u, 2048u, 64u},
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
        }},
        3u,
    },
}};

constexpr std::array<GpuModelPreset, 5> kGpuModelPresets = {{
    // Default (Automatic / Native)
    {"default", "Default (Native QivPlayer)", "", "", 0u,
     GpuPresetTier::Default, "Native Host Virtual GPU", "Auto", false},
    // 4 Canonical Target Virtual GPU Tiers
    {"adreno_540", "Low (Legacy): Adreno (TM) 540", "Qualcomm", "Adreno (TM) 540", 0x5143u,
     GpuPresetTier::Low, "Snapdragon 835", "2017", true},
    {"adreno_640", "Medium (Balanced): Adreno (TM) 640", "Qualcomm", "Adreno (TM) 640", 0x5143u,
     GpuPresetTier::Medium, "Snapdragon 855/855+", "2019", true},
    {"adreno_740", "High (Performance): Adreno (TM) 740", "Qualcomm", "Adreno (TM) 740", 0x5143u,
     GpuPresetTier::High, "Snapdragon 8 Gen 2", "2022-2023", true},
    {"adreno_840", "Ultra (Flagship): Adreno (TM) 840", "Qualcomm", "Adreno (TM) 840", 0x5143u,
     GpuPresetTier::Ultra, "Snapdragon 8 Elite Gen 5", "2025-2026", true},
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

std::string_view migrate_legacy_gpu_preset_id(std::string_view legacy_id) noexcept {
    if (find_gpu_model_preset(legacy_id) != nullptr) {
        return legacy_id;
    }
    if (legacy_id == "adreno_830") {
        return "adreno_840";
    }
    if (legacy_id == "adreno_750") {
        return "adreno_740";
    }
    if (legacy_id == "adreno_650" || legacy_id == "adreno_618") {
        return "adreno_640";
    }
    if (legacy_id == "adreno_530") {
        return "adreno_540";
    }
    return "default";
}

std::string_view migrate_legacy_model_preset_id(std::string_view legacy_id) noexcept {
    if (legacy_id == "custom" || find_device_model_preset(legacy_id) != nullptr) {
        return legacy_id;
    }
    if (legacy_id == "samsung_s25_ultra") {
        return "samsung_s26_ultra";
    }
    if (legacy_id == "samsung_s24_ultra" || legacy_id == "asus_rog_8_pro" ||
        legacy_id == "redmagic_9_pro" || legacy_id == "sony_xperia_1_vi") {
        return "samsung_s23_ultra";
    }
    if (legacy_id == "oneplus_13") {
        return "oneplus_15";
    }
    if (legacy_id == "oneplus_12") {
        return "oneplus_11";
    }
    if (legacy_id == "xiaomi_14_ultra") {
        return "xiaomi_17";
    }
    if (legacy_id == "pixel_9_pro_xl" || legacy_id == "pixel_8a") {
        return "pixel_4";
    }
    if (legacy_id == "samsung_a55") {
        return "samsung_s10";
    }
    return "qivplayer";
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

} // namespace qiv::app

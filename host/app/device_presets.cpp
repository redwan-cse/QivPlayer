// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/device_presets.hpp"

namespace qiv::app {

namespace {

constexpr std::array<DeviceModelPreset, 26> kDeviceModelPresets = {{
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
    // Additional Verified OEM Models (retained with original GPU mappings)
    {
        "samsung_s25_ultra",
        "Samsung Galaxy S25 Ultra (SM-S938B)",
        "Galaxy S25 Ultra",
        "samsung",
        "samsung",
        "SM-S938B",
        "pa3q",
        "adreno_830",
        GpuPresetTier::Additional,
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Adreno 830",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "samsung_s24_ultra",
        "Samsung Galaxy S24 Ultra (SM-S928B)",
        "Galaxy S24 Ultra",
        "samsung",
        "samsung",
        "SM-S928B",
        "e3q",
        "adreno_750",
        GpuPresetTier::Additional,
        "Real hardware: 12 GB RAM / 256 GB-1 TB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "asus_rog_8_pro",
        "ASUS ROG Phone 8 Pro (ASUS_AI2401)",
        "ROG Phone 8 Pro",
        "asus",
        "asus",
        "ASUS_AI2401",
        "AI2401",
        "adreno_750",
        GpuPresetTier::Additional,
        "Real hardware: 16-24 GB RAM / 512 GB-1 TB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "pixel_9_pro_xl",
        "Google Pixel 9 Pro XL",
        "Pixel 9 Pro XL",
        "google",
        "Google",
        "Pixel 9 Pro XL",
        "komodo",
        "mali_g715",
        GpuPresetTier::Additional,
        "Real hardware: 16 GB RAM / 128 GB-1 TB · Mali-G715 MC7",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "oneplus_13",
        "OnePlus 13 (PJZ110)",
        "OnePlus 13",
        "OnePlus",
        "OnePlus",
        "PJZ110",
        "OP5D55L1",
        "adreno_830",
        GpuPresetTier::Additional,
        "Real hardware: 12-24 GB RAM / 256 GB-1 TB · Adreno 830",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "oneplus_12",
        "OnePlus 12 (CPH2581)",
        "OnePlus 12",
        "OnePlus",
        "OnePlus",
        "CPH2581",
        "OP555B1",
        "adreno_750",
        GpuPresetTier::Additional,
        "Real hardware: 12-16 GB RAM / 256-512 GB · Adreno 750",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "xiaomi_14_ultra",
        "Xiaomi 14 Ultra (24030PN60G)",
        "Xiaomi 14 Ultra",
        "Xiaomi",
        "Xiaomi",
        "24030PN60G",
        "aurora",
        "adreno_750",
        GpuPresetTier::Additional,
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "huawei_mate_x5",
        "Huawei Mate X5 (ALT-AL10)",
        "Huawei Mate X5",
        "HUAWEI",
        "HUAWEI",
        "ALT-AL10",
        "HWALT",
        "maleoon_910",
        GpuPresetTier::Advanced,
        "Real hardware: 12-16 GB RAM / 512 GB-1 TB · Maleoon 910",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "redmagic_9_pro",
        "RedMagic 9 Pro (NX769J)",
        "RedMagic 9 Pro",
        "nubia",
        "ZTE",
        "NX769J",
        "NX769J",
        "adreno_750",
        GpuPresetTier::Additional,
        "Real hardware: 8-16 GB RAM / 256-512 GB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
            {"12 GB / 256 GB", 8u, 12288u, 256u},
        }},
        3u,
    },
    {
        "sony_xperia_1_vi",
        "Sony Xperia 1 VI (XQ-EC54)",
        "Xperia 1 VI",
        "Sony",
        "Sony",
        "XQ-EC54",
        "XQ-EC54",
        "adreno_750",
        GpuPresetTier::Additional,
        "Real hardware: 12 GB RAM / 256-512 GB · Adreno 750",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 128 GB", 4u, 6144u, 128u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "samsung_a55",
        "Samsung Galaxy A55 (SM-A556B)",
        "Galaxy A55",
        "samsung",
        "samsung",
        "SM-A556B",
        "a55x",
        "xclipse_530",
        GpuPresetTier::Additional,
        "Real hardware: 8-12 GB RAM / 128-256 GB · Xclipse 530",
        {{
            {"4 GB / 64 GB", 2u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
    {
        "pixel_8a",
        "Google Pixel 8a",
        "Pixel 8a",
        "google",
        "Google",
        "Pixel 8a",
        "akita",
        "mali_g715",
        GpuPresetTier::Additional,
        "Real hardware: 8 GB RAM / 128-256 GB · Mali-G715",
        {{
            {"4 GB / 64 GB", 2u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 6u, 8192u, 128u},
        }},
        3u,
    },
}};

constexpr std::array<GpuModelPreset, 15> kGpuModelPresets = {{
    // Default (Automatic / Native)
    {"default", "Default (Native QivPlayer)", "", "", 0u,
     GpuPresetTier::Default, "Native Host Virtual GPU", "Auto", false, false},
    // 4 Primary Selectable Tiers
    {"adreno_540", "Low (Legacy): Adreno (TM) 540", "Qualcomm", "Adreno (TM) 540", 0x5143u,
     GpuPresetTier::Low, "Snapdragon 835", "2017", true, false},
    {"adreno_640", "Medium (Balanced): Adreno (TM) 640", "Qualcomm", "Adreno (TM) 640", 0x5143u,
     GpuPresetTier::Medium, "Snapdragon 855/855+", "2019", true, false},
    {"adreno_740", "High (Performance): Adreno (TM) 740", "Qualcomm", "Adreno (TM) 740", 0x5143u,
     GpuPresetTier::High, "Snapdragon 8 Gen 2", "2022-2023", true, false},
    {"adreno_840", "Ultra (Flagship): Adreno (TM) 840", "Qualcomm", "Adreno (TM) 840", 0x5143u,
     GpuPresetTier::Ultra, "Snapdragon 8 Elite Gen 5", "2025-2026", true, false},
    // Additional Presets (all existing retained + Adreno 650, Adreno 618, Mali-G615 MC2)
    {"adreno_830", "Qualcomm Adreno (TM) 830", "Qualcomm", "Adreno (TM) 830", 0x5143u,
     GpuPresetTier::Additional, "Snapdragon 8 Elite", "2024-2025", false, false},
    {"adreno_750", "Qualcomm Adreno (TM) 750", "Qualcomm", "Adreno (TM) 750", 0x5143u,
     GpuPresetTier::Additional, "Snapdragon 8 Gen 3", "2023-2024", false, false},
    {"adreno_650", "Qualcomm Adreno (TM) 650", "Qualcomm", "Adreno (TM) 650", 0x5143u,
     GpuPresetTier::Additional, "Snapdragon 865/870", "2020-2021", false, false},
    {"adreno_618", "Qualcomm Adreno (TM) 618", "Qualcomm", "Adreno (TM) 618", 0x5143u,
     GpuPresetTier::Additional, "Snapdragon 730G/732G", "2019-2020", false, false},
    {"adreno_530", "Qualcomm Adreno (TM) 530", "Qualcomm", "Adreno (TM) 530", 0x5143u,
     GpuPresetTier::Additional, "Snapdragon 820/821", "2016", false, false},
    {"immortalis_g720", "ARM Immortalis-G720", "ARM", "Immortalis-G720", 0x13B5u,
     GpuPresetTier::Additional, "Dimensity 9300", "2023-2024", false, false},
    {"mali_g715", "ARM Mali-G715", "ARM", "Mali-G715", 0x13B5u,
     GpuPresetTier::Additional, "Tensor G3/G4 · Dimensity 9200", "2023-2024", false, false},
    {"mali_g615_mc2", "ARM Mali-G615 MC2", "ARM", "Mali-G615 MC2", 0x13B5u,
     GpuPresetTier::Additional, "Dimensity 7300 / 8200 Lite", "2024", false, false},
    {"xclipse_530", "Samsung Xclipse 530", "Samsung", "Samsung Xclipse 530", 0x144Du,
     GpuPresetTier::Additional, "Exynos 1480", "2024", false, false},
    // Advanced Presets
    {"maleoon_910", "Advanced: Huawei Maleoon 910", "Huawei", "Maleoon 910", 0x19E5u,
     GpuPresetTier::Advanced, "Kirin 9000S", "2023", false, true},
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

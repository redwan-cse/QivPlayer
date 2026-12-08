// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/device_presets.hpp"

namespace qiv::app {

namespace {

constexpr std::array<DeviceModelPreset, 14> kDeviceModelPresets = {{
    {
        "qivplayer",
        "QivPlayer (Default)",
        "QivPlayer",
        "QivPlayer",
        "QivPlayer",
        "qivplayer",
        "default",
        "Clean Base Model · Recommended 4-8 GB RAM / 32-64 GB Storage",
        {{
            {"2 GB / 16 GB (Light)", 2u, 2048u, 16u},
            {"4 GB / 64 GB (Balanced)", 4u, 4096u, 64u},
            {"8 GB / 128 GB (High)", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "samsung_s25_ultra",
        "Samsung Galaxy S25 Ultra (SM-S938B)",
        "samsung",
        "samsung",
        "SM-S938B",
        "pa3q",
        "adreno_830",
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Adreno 830",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
            {"12 GB / 128 GB", 8u, 12288u, 128u},
        }},
        3u,
    },
    {
        "samsung_s24_ultra",
        "Samsung Galaxy S24 Ultra (SM-S928B)",
        "samsung",
        "samsung",
        "SM-S928B",
        "e3q",
        "adreno_750",
        "Real hardware: 12 GB RAM / 256 GB-1 TB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 64 GB", 6u, 8192u, 64u},
            {"12 GB / 128 GB", 8u, 12288u, 128u},
        }},
        3u,
    },
    {
        "samsung_tab_s9_ultra",
        "Samsung Galaxy Tab S9 Ultra (SM-X910)",
        "samsung",
        "samsung",
        "SM-X910",
        "gts9uwifi",
        "adreno_740",
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Adreno 740",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "asus_rog_8_pro",
        "ASUS ROG Phone 8 Pro (ASUS_AI2401)",
        "asus",
        "asus",
        "ASUS_AI2401",
        "AI2401",
        "adreno_750",
        "Real hardware: 16-24 GB RAM / 512 GB-1 TB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 64 GB", 8u, 8192u, 64u},
            {"12 GB / 128 GB", 8u, 12288u, 128u},
        }},
        3u,
    },
    {
        "pixel_9_pro_xl",
        "Google Pixel 9 Pro XL",
        "google",
        "Google",
        "Pixel 9 Pro XL",
        "komodo",
        "mali_g715",
        "Real hardware: 16 GB RAM / 128 GB-1 TB · Mali-G715 MC7",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "oneplus_13",
        "OnePlus 13 (PJZ110)",
        "OnePlus",
        "OnePlus",
        "PJZ110",
        "OP5D55L1",
        "adreno_830",
        "Real hardware: 12-24 GB RAM / 256 GB-1 TB · Adreno 830",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 64 GB", 6u, 8192u, 64u},
            {"12 GB / 128 GB", 8u, 12288u, 128u},
        }},
        3u,
    },
    {
        "oneplus_12",
        "OnePlus 12 (CPH2581)",
        "OnePlus",
        "OnePlus",
        "CPH2581",
        "OP555B1",
        "adreno_750",
        "Real hardware: 12-16 GB RAM / 256-512 GB · Adreno 750",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "xiaomi_14_ultra",
        "Xiaomi 14 Ultra (24030PN60G)",
        "Xiaomi",
        "Xiaomi",
        "24030PN60G",
        "aurora",
        "adreno_750",
        "Real hardware: 12-16 GB RAM / 256 GB-1 TB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 64 GB", 6u, 8192u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "huawei_mate_x5",
        "Huawei Mate X5 (ALT-AL10)",
        "HUAWEI",
        "HUAWEI",
        "ALT-AL10",
        "HWALT",
        "maleoon_910",
        "Real hardware: 12-16 GB RAM / 512 GB-1 TB · Maleoon 910",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "redmagic_9_pro",
        "RedMagic 9 Pro (NX769J)",
        "nubia",
        "ZTE",
        "NX769J",
        "NX769J",
        "adreno_750",
        "Real hardware: 8-16 GB RAM / 256-512 GB · Adreno 750",
        {{
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 64 GB", 8u, 8192u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "sony_xperia_1_vi",
        "Sony Xperia 1 VI (XQ-EC54)",
        "Sony",
        "Sony",
        "XQ-EC54",
        "XQ-EC54",
        "adreno_750",
        "Real hardware: 12 GB RAM / 256-512 GB · Adreno 750",
        {{
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
            {"8 GB / 128 GB", 8u, 8192u, 128u},
        }},
        3u,
    },
    {
        "samsung_a55",
        "Samsung Galaxy A55 (SM-A556B)",
        "samsung",
        "samsung",
        "SM-A556B",
        "a55x",
        "xclipse_530",
        "Real hardware: 8-12 GB RAM / 128-256 GB · Xclipse 530",
        {{
            {"3 GB / 32 GB", 2u, 3072u, 32u},
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"8 GB / 64 GB", 6u, 8192u, 64u},
        }},
        3u,
    },
    {
        "pixel_8a",
        "Google Pixel 8a",
        "google",
        "Google",
        "Pixel 8a",
        "akita",
        "mali_g715",
        "Real hardware: 8 GB RAM / 128-256 GB · Mali-G715",
        {{
            {"3 GB / 32 GB", 2u, 3072u, 32u},
            {"4 GB / 64 GB", 4u, 4096u, 64u},
            {"6 GB / 64 GB", 4u, 6144u, 64u},
        }},
        3u,
    },
}};

constexpr std::array<GpuModelPreset, 10> kGpuModelPresets = {{
    {"default", "Default (Native QivPlayer)", "", "", 0u},
    {"adreno_830", "Ultra: Adreno (TM) 830", "Qualcomm", "Adreno (TM) 830", 0x5143u},
    {"adreno_750", "High: Adreno (TM) 750", "Qualcomm", "Adreno (TM) 750", 0x5143u},
    {"adreno_740", "High: Adreno (TM) 740", "Qualcomm", "Adreno (TM) 740", 0x5143u},
    {"adreno_640", "Medium: Adreno (TM) 640", "Qualcomm", "Adreno (TM) 640", 0x5143u},
    {"adreno_530", "Low: Adreno (TM) 530", "Qualcomm", "Adreno (TM) 530", 0x5143u},
    {"mali_g715", "ARM Mali-G715", "ARM", "Mali-G715", 0x13B5u},
    {"immortalis_g720", "ARM Immortalis-G720", "ARM", "Immortalis-G720", 0x13B5u},
    {"xclipse_530", "Samsung Xclipse 530", "Samsung", "Samsung Xclipse 530", 0x144Du},
    {"maleoon_910", "Huawei Maleoon 910", "Huawei", "Maleoon 910", 0x19E5u},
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

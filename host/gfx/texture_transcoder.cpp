// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/texture_transcoder.hpp"
#include "gfx/shader_disk_cache.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <unordered_map>

namespace qiv::gfx {

namespace {

// OpenGL ES 3.0 / KHR / EXT compressed format constants
constexpr uint32_t kGlCompressedRgb8Etc2 = 0x9274u;
constexpr uint32_t kGlCompressedSrgb8Etc2 = 0x9275u;
constexpr uint32_t kGlCompressedRgb8PunchthroughAlpha1Etc2 = 0x9276u;
constexpr uint32_t kGlCompressedSrgb8PunchthroughAlpha1Etc2 = 0x9277u;
constexpr uint32_t kGlCompressedRgba8Etc2Eac = 0x9278u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Etc2Eac = 0x9279u;

constexpr uint32_t kGlCompressedRgbaAstc4x4Khr = 0x93B0u;
constexpr uint32_t kGlCompressedRgbaAstc5x4Khr = 0x93B1u;
constexpr uint32_t kGlCompressedRgbaAstc5x5Khr = 0x93B2u;
constexpr uint32_t kGlCompressedRgbaAstc6x5Khr = 0x93B3u;
constexpr uint32_t kGlCompressedRgbaAstc6x6Khr = 0x93B4u;
constexpr uint32_t kGlCompressedRgbaAstc8x5Khr = 0x93B5u;
constexpr uint32_t kGlCompressedRgbaAstc8x6Khr = 0x93B6u;
constexpr uint32_t kGlCompressedRgbaAstc8x8Khr = 0x93B7u;
constexpr uint32_t kGlCompressedRgbaAstc10x5Khr = 0x93B8u;
constexpr uint32_t kGlCompressedRgbaAstc10x6Khr = 0x93B9u;
constexpr uint32_t kGlCompressedRgbaAstc10x8Khr = 0x93BAu;
constexpr uint32_t kGlCompressedRgbaAstc10x10Khr = 0x93BBu;
constexpr uint32_t kGlCompressedRgbaAstc12x10Khr = 0x93BCu;
constexpr uint32_t kGlCompressedRgbaAstc12x12Khr = 0x93BDu;

constexpr uint32_t kGlCompressedSrgb8Alpha8Astc4x4Khr = 0x93D0u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc5x4Khr = 0x93D1u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc5x5Khr = 0x93D2u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc6x5Khr = 0x93D3u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc6x6Khr = 0x93D4u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc8x5Khr = 0x93D5u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc8x6Khr = 0x93D6u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc8x8Khr = 0x93D7u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc10x5Khr = 0x93D8u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc10x6Khr = 0x93D9u;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc10x8Khr = 0x93DAu;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc10x10Khr = 0x93DBu;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc12x10Khr = 0x93DCu;
constexpr uint32_t kGlCompressedSrgb8Alpha8Astc12x12Khr = 0x93DDu;

// Desktop GLES/ANGLE compressed target enums
constexpr uint32_t kGlCompressedRgbS3tcDxt1Ext = 0x83F0u;
constexpr uint32_t kGlCompressedSrgbS3tcDxt1Ext = 0x8C4Cu;
constexpr uint32_t kGlCompressedRgbaS3tcDxt5Ext = 0x83F3u;
constexpr uint32_t kGlCompressedSrgbAlphaS3tcDxt5Ext = 0x8C4Fu;
constexpr uint32_t kGlCompressedRedRgtc1Ext = 0x8DBBu;
constexpr uint32_t kGlCompressedSignedRedRgtc1Ext = 0x8DBCu;
constexpr uint32_t kGlCompressedRedGreenRgtc2Ext = 0x8DBDu;
constexpr uint32_t kGlCompressedSignedRedGreenRgtc2Ext = 0x8DBEu;
constexpr uint32_t kGlCompressedRgbaBptcUnormExt = 0x8E8Cu;
constexpr uint32_t kGlCompressedSrgbAlphaBptcUnormExt = 0x8E8Du;

// Khronos Vulkan VkFormat constants (matching <vulkan/vulkan_core.h> without linking vulkan-1.lib)
constexpr uint32_t kVkFormatBc1RgbUnormBlock = 131u;
constexpr uint32_t kVkFormatBc1RgbSrgbBlock = 132u;
constexpr uint32_t kVkFormatBc3UnormBlock = 137u;
constexpr uint32_t kVkFormatBc3SrgbBlock = 138u;
constexpr uint32_t kVkFormatBc4UnormBlock = 139u;
constexpr uint32_t kVkFormatBc4SnormBlock = 140u;
constexpr uint32_t kVkFormatBc5UnormBlock = 141u;
constexpr uint32_t kVkFormatBc5SnormBlock = 142u;
constexpr uint32_t kVkFormatBc7UnormBlock = 145u;
constexpr uint32_t kVkFormatBc7SrgbBlock = 146u;

constexpr uint32_t kVkFormatEtc2R8g8b8UnormBlock = 147u;
constexpr uint32_t kVkFormatAstc12x12SrgbBlock = 184u;

struct FormatInfo {
    CompressedTexFormat src_format;
    BcTargetFormat dst_format;
    uint32_t block_w;
    uint32_t block_h;
    uint32_t block_bytes;
};

constexpr std::array<FormatInfo, 38> kVkCompressedFormatTable = {{
    // 147..152: ETC2
    {CompressedTexFormat::Etc2Rgb8, BcTargetFormat::Bc1Unorm, 4u, 4u, 8u},
    {CompressedTexFormat::Etc2Srgb8, BcTargetFormat::Bc1Srgb, 4u, 4u, 8u},
    {CompressedTexFormat::Etc2Rgb8PunchthroughAlpha1, BcTargetFormat::Bc3Unorm, 4u, 4u, 8u},
    {CompressedTexFormat::Etc2Srgb8PunchthroughAlpha1, BcTargetFormat::Bc3Srgb, 4u, 4u, 8u},
    {CompressedTexFormat::Etc2Rgba8Eac, BcTargetFormat::Bc3Unorm, 4u, 4u, 16u},
    {CompressedTexFormat::Etc2Srgb8Alpha8Eac, BcTargetFormat::Bc3Srgb, 4u, 4u, 16u},
    // 153..156: EAC R11 / RG11
    {CompressedTexFormat::EacR11Unorm, BcTargetFormat::Bc4Unorm, 4u, 4u, 8u},
    {CompressedTexFormat::EacR11Snorm, BcTargetFormat::Bc4Snorm, 4u, 4u, 8u},
    {CompressedTexFormat::EacRg11Unorm, BcTargetFormat::Bc5Unorm, 4u, 4u, 16u},
    {CompressedTexFormat::EacRg11Snorm, BcTargetFormat::Bc5Snorm, 4u, 4u, 16u},
    // 157..184: ASTC LDR 4x4..12x12 UNORM/SRGB
    {CompressedTexFormat::Astc4x4, BcTargetFormat::Bc7Unorm, 4u, 4u, 16u},
    {CompressedTexFormat::Astc4x4Srgb, BcTargetFormat::Bc7Srgb, 4u, 4u, 16u},
    {CompressedTexFormat::Astc5x4, BcTargetFormat::Bc7Unorm, 5u, 4u, 16u},
    {CompressedTexFormat::Astc5x4Srgb, BcTargetFormat::Bc7Srgb, 5u, 4u, 16u},
    {CompressedTexFormat::Astc5x5, BcTargetFormat::Bc7Unorm, 5u, 5u, 16u},
    {CompressedTexFormat::Astc5x5Srgb, BcTargetFormat::Bc7Srgb, 5u, 5u, 16u},
    {CompressedTexFormat::Astc6x5, BcTargetFormat::Bc7Unorm, 6u, 5u, 16u},
    {CompressedTexFormat::Astc6x5Srgb, BcTargetFormat::Bc7Srgb, 6u, 5u, 16u},
    {CompressedTexFormat::Astc6x6, BcTargetFormat::Bc7Unorm, 6u, 6u, 16u},
    {CompressedTexFormat::Astc6x6Srgb, BcTargetFormat::Bc7Srgb, 6u, 6u, 16u},
    {CompressedTexFormat::Astc8x5, BcTargetFormat::Bc7Unorm, 8u, 5u, 16u},
    {CompressedTexFormat::Astc8x5Srgb, BcTargetFormat::Bc7Srgb, 8u, 5u, 16u},
    {CompressedTexFormat::Astc8x6, BcTargetFormat::Bc7Unorm, 8u, 6u, 16u},
    {CompressedTexFormat::Astc8x6Srgb, BcTargetFormat::Bc7Srgb, 8u, 6u, 16u},
    {CompressedTexFormat::Astc8x8, BcTargetFormat::Bc7Unorm, 8u, 8u, 16u},
    {CompressedTexFormat::Astc8x8Srgb, BcTargetFormat::Bc7Srgb, 8u, 8u, 16u},
    {CompressedTexFormat::Astc10x5, BcTargetFormat::Bc7Unorm, 10u, 5u, 16u},
    {CompressedTexFormat::Astc10x5Srgb, BcTargetFormat::Bc7Srgb, 10u, 5u, 16u},
    {CompressedTexFormat::Astc10x6, BcTargetFormat::Bc7Unorm, 10u, 6u, 16u},
    {CompressedTexFormat::Astc10x6Srgb, BcTargetFormat::Bc7Srgb, 10u, 6u, 16u},
    {CompressedTexFormat::Astc10x8, BcTargetFormat::Bc7Unorm, 10u, 8u, 16u},
    {CompressedTexFormat::Astc10x8Srgb, BcTargetFormat::Bc7Srgb, 10u, 8u, 16u},
    {CompressedTexFormat::Astc10x10, BcTargetFormat::Bc7Unorm, 10u, 10u, 16u},
    {CompressedTexFormat::Astc10x10Srgb, BcTargetFormat::Bc7Srgb, 10u, 10u, 16u},
    {CompressedTexFormat::Astc12x10, BcTargetFormat::Bc7Unorm, 12u, 10u, 16u},
    {CompressedTexFormat::Astc12x10Srgb, BcTargetFormat::Bc7Srgb, 12u, 10u, 16u},
    {CompressedTexFormat::Astc12x12, BcTargetFormat::Bc7Unorm, 12u, 12u, 16u},
    {CompressedTexFormat::Astc12x12Srgb, BcTargetFormat::Bc7Srgb, 12u, 12u, 16u},
}};
static_assert(kVkFormatAstc12x12SrgbBlock - kVkFormatEtc2R8g8b8UnormBlock + 1u == kVkCompressedFormatTable.size());

[[nodiscard]] bool lookup_compressed_vk_format(uint32_t vk_fmt, FormatInfo& out) noexcept {
    if (vk_fmt < kVkFormatEtc2R8g8b8UnormBlock || vk_fmt > kVkFormatAstc12x12SrgbBlock) {
        return false;
    }
    out = kVkCompressedFormatTable[vk_fmt - kVkFormatEtc2R8g8b8UnormBlock];
    return true;
}

[[nodiscard]] bool lookup_compressed_format(uint32_t gl_fmt, FormatInfo& out) noexcept {
    switch (gl_fmt) {
        case kGlCompressedRgb8Etc2:
            out = {CompressedTexFormat::Etc2Rgb8, BcTargetFormat::Bc1Unorm, 4u, 4u, 8u};
            return true;
        case kGlCompressedSrgb8Etc2:
            out = {CompressedTexFormat::Etc2Srgb8, BcTargetFormat::Bc1Srgb, 4u, 4u, 8u};
            return true;
        case kGlCompressedRgb8PunchthroughAlpha1Etc2:
            out = {CompressedTexFormat::Etc2Rgb8PunchthroughAlpha1, BcTargetFormat::Bc3Unorm, 4u, 4u, 8u};
            return true;
        case kGlCompressedSrgb8PunchthroughAlpha1Etc2:
            out = {CompressedTexFormat::Etc2Srgb8PunchthroughAlpha1, BcTargetFormat::Bc3Srgb, 4u, 4u, 8u};
            return true;
        case kGlCompressedRgba8Etc2Eac:
            out = {CompressedTexFormat::Etc2Rgba8Eac, BcTargetFormat::Bc3Unorm, 4u, 4u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Etc2Eac:
            out = {CompressedTexFormat::Etc2Srgb8Alpha8Eac, BcTargetFormat::Bc3Srgb, 4u, 4u, 16u};
            return true;
        case kGlCompressedRgbaAstc4x4Khr:
            out = {CompressedTexFormat::Astc4x4, BcTargetFormat::Bc7Unorm, 4u, 4u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc4x4Khr:
            out = {CompressedTexFormat::Astc4x4Srgb, BcTargetFormat::Bc7Srgb, 4u, 4u, 16u};
            return true;
        case kGlCompressedRgbaAstc5x4Khr:
            out = {CompressedTexFormat::Astc5x4, BcTargetFormat::Bc7Unorm, 5u, 4u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc5x4Khr:
            out = {CompressedTexFormat::Astc5x4Srgb, BcTargetFormat::Bc7Srgb, 5u, 4u, 16u};
            return true;
        case kGlCompressedRgbaAstc5x5Khr:
            out = {CompressedTexFormat::Astc5x5, BcTargetFormat::Bc7Unorm, 5u, 5u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc5x5Khr:
            out = {CompressedTexFormat::Astc5x5Srgb, BcTargetFormat::Bc7Srgb, 5u, 5u, 16u};
            return true;
        case kGlCompressedRgbaAstc6x5Khr:
            out = {CompressedTexFormat::Astc6x5, BcTargetFormat::Bc7Unorm, 6u, 5u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc6x5Khr:
            out = {CompressedTexFormat::Astc6x5Srgb, BcTargetFormat::Bc7Srgb, 6u, 5u, 16u};
            return true;
        case kGlCompressedRgbaAstc6x6Khr:
            out = {CompressedTexFormat::Astc6x6, BcTargetFormat::Bc7Unorm, 6u, 6u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc6x6Khr:
            out = {CompressedTexFormat::Astc6x6Srgb, BcTargetFormat::Bc7Srgb, 6u, 6u, 16u};
            return true;
        case kGlCompressedRgbaAstc8x5Khr:
            out = {CompressedTexFormat::Astc8x5, BcTargetFormat::Bc7Unorm, 8u, 5u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc8x5Khr:
            out = {CompressedTexFormat::Astc8x5Srgb, BcTargetFormat::Bc7Srgb, 8u, 5u, 16u};
            return true;
        case kGlCompressedRgbaAstc8x6Khr:
            out = {CompressedTexFormat::Astc8x6, BcTargetFormat::Bc7Unorm, 8u, 6u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc8x6Khr:
            out = {CompressedTexFormat::Astc8x6Srgb, BcTargetFormat::Bc7Srgb, 8u, 6u, 16u};
            return true;
        case kGlCompressedRgbaAstc8x8Khr:
            out = {CompressedTexFormat::Astc8x8, BcTargetFormat::Bc7Unorm, 8u, 8u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc8x8Khr:
            out = {CompressedTexFormat::Astc8x8Srgb, BcTargetFormat::Bc7Srgb, 8u, 8u, 16u};
            return true;
        case kGlCompressedRgbaAstc10x5Khr:
            out = {CompressedTexFormat::Astc10x5, BcTargetFormat::Bc7Unorm, 10u, 5u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc10x5Khr:
            out = {CompressedTexFormat::Astc10x5Srgb, BcTargetFormat::Bc7Srgb, 10u, 5u, 16u};
            return true;
        case kGlCompressedRgbaAstc10x6Khr:
            out = {CompressedTexFormat::Astc10x6, BcTargetFormat::Bc7Unorm, 10u, 6u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc10x6Khr:
            out = {CompressedTexFormat::Astc10x6Srgb, BcTargetFormat::Bc7Srgb, 10u, 6u, 16u};
            return true;
        case kGlCompressedRgbaAstc10x8Khr:
            out = {CompressedTexFormat::Astc10x8, BcTargetFormat::Bc7Unorm, 10u, 8u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc10x8Khr:
            out = {CompressedTexFormat::Astc10x8Srgb, BcTargetFormat::Bc7Srgb, 10u, 8u, 16u};
            return true;
        case kGlCompressedRgbaAstc10x10Khr:
            out = {CompressedTexFormat::Astc10x10, BcTargetFormat::Bc7Unorm, 10u, 10u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc10x10Khr:
            out = {CompressedTexFormat::Astc10x10Srgb, BcTargetFormat::Bc7Srgb, 10u, 10u, 16u};
            return true;
        case kGlCompressedRgbaAstc12x10Khr:
            out = {CompressedTexFormat::Astc12x10, BcTargetFormat::Bc7Unorm, 12u, 10u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc12x10Khr:
            out = {CompressedTexFormat::Astc12x10Srgb, BcTargetFormat::Bc7Srgb, 12u, 10u, 16u};
            return true;
        case kGlCompressedRgbaAstc12x12Khr:
            out = {CompressedTexFormat::Astc12x12, BcTargetFormat::Bc7Unorm, 12u, 12u, 16u};
            return true;
        case kGlCompressedSrgb8Alpha8Astc12x12Khr:
            out = {CompressedTexFormat::Astc12x12Srgb, BcTargetFormat::Bc7Srgb, 12u, 12u, 16u};
            return true;
        default:
            return false;
    }
}

struct alignas(16) TranscodeParamsCB {
    uint32_t width;
    uint32_t height;
    uint32_t src_block_w;
    uint32_t src_block_h;
    uint32_t src_blocks_x;
    uint32_t src_blocks_y;
    uint32_t dst_blocks_x;
    uint32_t dst_blocks_y;
    uint32_t mode_flags; // bit 0: punchthrough alpha1 (Bc3) or SNORM signed (Bc4/Bc5)
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};

static_assert(sizeof(TranscodeParamsCB) == 48u);

// HLSL cs_5_0 compute shader library implementing in-register ETC2/EAC/ASTC decoding
// and direct BC1/BC3/BC4/BC5/BC7 block encoding (zero RGBA8 VRAM allocation).
constexpr const char* kTranscodeHlslSource = R"HLSL(
cbuffer Params : register(b0) {
    uint g_width;
    uint g_height;
    uint g_src_block_w;
    uint g_src_block_h;
    uint g_src_blocks_x;
    uint g_src_blocks_y;
    uint g_dst_blocks_x;
    uint g_dst_blocks_y;
    uint g_mode_flags;
    uint g_pad0;
    uint g_pad1;
    uint g_pad2;
};

ByteAddressBuffer g_src : register(t0);
RWTexture2D<uint2> g_dst_bc64 : register(u0);
RWTexture2D<uint4> g_dst_bc128 : register(u0);

static const int kEtcMod[8][4] = {
    {  2,   8,  -2,   -8 },
    {  5,  17,  -5,  -17 },
    {  9,  29,  -9,  -29 },
    { 13,  42, -13,  -42 },
    { 18,  60, -18,  -60 },
    { 24,  80, -24,  -80 },
    { 33, 106, -33, -106 },
    { 47, 183, -47, -183 }
};

static const int kEtcDist[8] = { 3, 6, 11, 16, 23, 32, 41, 64 };

static const int kEacMod[16][8] = {
    { -3, -6,  -9, -15, 2, 5, 8, 14 },
    { -3, -7, -10, -13, 2, 6, 9, 12 },
    { -2, -5,  -8, -13, 1, 4, 7, 12 },
    { -2, -4,  -6, -13, 1, 3, 5, 12 },
    { -3, -6,  -8, -12, 2, 5, 7, 11 },
    { -3, -7,  -9, -11, 2, 6, 8, 10 },
    { -4, -7,  -8, -11, 3, 6, 7, 10 },
    { -3, -5,  -8, -11, 2, 4, 7, 10 },
    { -2, -6,  -8, -10, 1, 5, 7,  9 },
    { -2, -5,  -8, -10, 1, 4, 7,  9 },
    { -2, -4,  -8, -10, 1, 3, 7,  9 },
    { -2, -5,  -7, -10, 1, 4, 6,  9 },
    { -3, -4,  -7, -10, 2, 3, 6,  9 },
    { -1, -2,  -3, -10, 0, 1, 2,  9 },
    { -4, -6,  -8,  -9, 3, 5, 7,  8 },
    { -3, -5,  -7,  -9, 2, 4, 6,  8 }
};

static const uint kBc7Weights2[4] = {
    0u, 21u, 43u, 64u
};

static const uint kBc7Weights3[8] = {
    0u, 9u, 18u, 27u, 37u, 46u, 55u, 64u
};

static const uint kBc7Weights4[16] = {
    0u, 4u, 9u, 13u, 17u, 21u, 26u, 30u,
    34u, 38u, 43u, 47u, 51u, 55u, 60u, 64u
};

static const uint kBc7Part2[64] = {
    0x50505050u, 0x40404040u, 0x54545454u, 0x54505040u,
    0x50404000u, 0x55545450u, 0x55545040u, 0x54504000u,
    0x50400000u, 0x55555450u, 0x55544000u, 0x54400000u,
    0x55555440u, 0x55550000u, 0x55555500u, 0x55000000u,
    0x55150100u, 0x00004054u, 0x15010000u, 0x00405054u,
    0x00004050u, 0x15050100u, 0x05010000u, 0x40505054u,
    0x00404050u, 0x05010100u, 0x14141414u, 0x05141450u,
    0x01155440u, 0x00555500u, 0x15014054u, 0x05414150u,
    0x44444444u, 0x55005500u, 0x11441144u, 0x05055050u,
    0x05500550u, 0x11114444u, 0x41144114u, 0x44111144u,
    0x15055054u, 0x01055040u, 0x05041050u, 0x05455150u,
    0x14414114u, 0x50050550u, 0x41411414u, 0x00141400u,
    0x00041504u, 0x00105410u, 0x10541000u, 0x04150400u,
    0x50410514u, 0x41051450u, 0x05415014u, 0x14054150u,
    0x41050514u, 0x41505014u, 0x40011554u, 0x54150140u,
    0x50505500u, 0x00555050u, 0x15151010u, 0x54540404u
};

static const uint kBc7Part3[64] = {
    0xaa685050u, 0x6a5a5040u, 0x5a5a4200u, 0x5450a0a8u,
    0xa5a50000u, 0xa0a05050u, 0x5555a0a0u, 0x5a5a5050u,
    0xaa550000u, 0xaa555500u, 0xaaaa5500u, 0x90909090u,
    0x94949494u, 0xa4a4a4a4u, 0xa9a59450u, 0x2a0a4250u,
    0xa5945040u, 0x0a425054u, 0xa5a5a500u, 0x55a0a0a0u,
    0xa8a85454u, 0x6a6a4040u, 0xa4a45000u, 0x1a1a0500u,
    0x0050a4a4u, 0xaaa59090u, 0x14696914u, 0x69691400u,
    0xa08585a0u, 0xaa821414u, 0x50a4a450u, 0x6a5a0200u,
    0xa9a58000u, 0x5090a0a8u, 0xa8a09050u, 0x24242424u,
    0x00aa5500u, 0x24924924u, 0x24499224u, 0x50a50a50u,
    0x500aa550u, 0xaaaa4444u, 0x66660000u, 0xa5a0a5a0u,
    0x50a050a0u, 0x69286928u, 0x44aaaa44u, 0x66666600u,
    0xaa444444u, 0x54a854a8u, 0x95809580u, 0x96969600u,
    0xa85454a8u, 0x80959580u, 0xaa141414u, 0x96960000u,
    0xaaaa1414u, 0xa05050a0u, 0xa0a5a5a0u, 0x96000000u,
    0x40804080u, 0xa9a8a9a8u, 0xaaaaaa44u, 0x2a4a5254u
};

static const uint kBc7Anchor2[64] = {
    15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u,
    15u, 2u, 8u, 2u, 2u, 8u, 8u,15u, 2u, 8u, 2u, 2u, 8u, 8u, 2u, 2u,
    15u,15u, 6u, 8u, 2u, 8u,15u,15u, 2u, 8u, 2u, 2u, 2u,15u,15u, 6u,
     6u, 2u, 6u, 8u,15u,15u, 2u, 2u,15u,15u,15u,15u,15u, 2u, 2u,15u
};

static const uint kBc7Anchor3_1[64] = {
     3u, 3u,15u,15u, 8u, 3u,15u,15u, 8u, 8u, 6u, 6u, 6u, 5u, 3u, 3u,
     3u, 3u, 8u,15u, 3u, 3u, 6u,10u, 5u, 8u, 8u, 6u, 8u, 5u,15u,15u,
     8u,15u, 3u, 5u, 6u,10u, 8u,15u,15u, 3u,15u, 5u,15u,15u,15u,15u,
     3u,15u, 5u, 5u, 5u, 8u, 5u,10u, 5u,10u, 8u,13u,15u,12u, 3u, 3u
};

static const uint kBc7Anchor3_2[64] = {
    15u, 8u, 8u, 3u,15u,15u, 3u, 8u,15u,15u,15u,15u,15u,15u,15u, 8u,
    15u, 8u,15u, 3u,15u, 8u,15u, 8u, 3u,15u, 6u,10u,15u,15u,10u, 8u,
    15u, 3u,15u,10u,10u, 8u, 9u,10u, 6u,15u, 8u,15u, 3u, 6u, 6u, 8u,
    15u, 3u,15u,15u,15u,15u,15u,15u,15u,15u,15u,15u, 3u,15u,15u, 8u
};

static const uint3 kAstcWeightModes[16] = {
    uint3(0u, 0u, 0u), uint3(0u, 0u, 0u), uint3(1u, 0u, 0u), uint3(0u, 1u, 0u),
    uint3(2u, 0u, 0u), uint3(0u, 0u, 1u), uint3(1u, 1u, 0u), uint3(3u, 0u, 0u),
    uint3(0u, 0u, 0u), uint3(0u, 0u, 0u), uint3(1u, 0u, 1u), uint3(2u, 1u, 0u),
    uint3(4u, 0u, 0u), uint3(2u, 0u, 1u), uint3(3u, 1u, 0u), uint3(5u, 0u, 0u)
};

static const uint3 kAstcEndpointModes[17] = {
    uint3(8u, 0u, 0u), uint3(6u, 1u, 0u), uint3(5u, 0u, 1u), uint3(7u, 0u, 0u),
    uint3(5u, 1u, 0u), uint3(4u, 0u, 1u), uint3(6u, 0u, 0u), uint3(4u, 1u, 0u),
    uint3(3u, 0u, 1u), uint3(5u, 0u, 0u), uint3(3u, 1u, 0u), uint3(2u, 0u, 1u),
    uint3(4u, 0u, 0u), uint3(2u, 1u, 0u), uint3(1u, 0u, 1u), uint3(3u, 0u, 0u),
    uint3(1u, 1u, 0u)
};

uint bswap32(uint v) {
    return ((v & 0x000000FFu) << 24u) |
           ((v & 0x0000FF00u) << 8u)  |
           ((v & 0x00FF0000u) >> 8u)  |
           ((v & 0xFF000000u) >> 24u);
}

int sign_ext3(uint v) {
    return (v >= 4u) ? (int(v) - 8) : int(v);
}

uint ext4to8(uint v) { return (v << 4u) | v; }
uint ext5to8(uint v) { return (v << 3u) | (v >> 2u); }
uint ext6to8(uint v) { return (v << 2u) | (v >> 4u); }
uint ext7to8(uint v) { return (v << 1u) | (v >> 6u); }

uint3 clamp_rgb(int3 c) {
    return uint3(clamp(c, int3(0, 0, 0), int3(255, 255, 255)));
}

void decode_etc2_rgb_block(uint hi, uint lo, bool punchthrough, out uint4 pixels[16]) {
    uint diff = (hi >> 1u) & 1u;
    uint flip = hi & 1u;

    int r1 = int((hi >> 27u) & 0x1Fu);
    int dr = sign_ext3((hi >> 24u) & 7u);
    int g1 = int((hi >> 19u) & 0x1Fu);
    int dg = sign_ext3((hi >> 16u) & 7u);
    int b1 = int((hi >> 11u) & 0x1Fu);
    int db = sign_ext3((hi >> 8u) & 7u);

    bool use_t = (diff != 0u || punchthrough) && ((r1 + dr) < 0 || (r1 + dr) > 31);
    bool use_h = (diff != 0u || punchthrough) && !use_t && ((g1 + dg) < 0 || (g1 + dg) > 31);
    bool use_planar = (diff != 0u || punchthrough) && !use_t && !use_h && ((b1 + db) < 0 || (b1 + db) > 31);

    if (use_t) {
        uint tr1 = (((hi >> 27u) & 3u) << 2u) | ((hi >> 24u) & 3u);
        uint tg1 = (hi >> 20u) & 0xFu;
        uint tb1 = (hi >> 16u) & 0xFu;
        uint tr2 = (hi >> 12u) & 0xFu;
        uint tg2 = (hi >> 8u) & 0xFu;
        uint tb2 = (hi >> 4u) & 0xFu;
        uint da = (((hi >> 2u) & 3u) << 1u) | (hi & 1u);
        int dist = kEtcDist[da];
        int3 c0 = int3(ext4to8(tr1), ext4to8(tg1), ext4to8(tb1));
        int3 c2 = int3(ext4to8(tr2), ext4to8(tg2), ext4to8(tb2));
        uint3 pal[4];
        pal[0] = uint3(c0);
        pal[1] = clamp_rgb(c2 + dist);
        pal[2] = uint3(c2);
        pal[3] = clamp_rgb(c2 - dist);
        [unroll]
        for (uint y = 0u; y < 4u; ++y) {
            [unroll]
            for (uint x = 0u; x < 4u; ++x) {
                uint p = x * 4u + y;
                uint idx = (((lo >> (p + 16u)) & 1u) << 1u) | ((lo >> p) & 1u);
                bool transp = punchthrough && (diff == 0u) && (idx == 2u);
                pixels[y * 4u + x] = transp ? uint4(0u, 0u, 0u, 0u) : uint4(pal[idx], 255u);
            }
        }
        return;
    }

    if (use_h) {
        uint hr1 = (hi >> 27u) & 0xFu;
        uint hg1 = (((hi >> 24u) & 7u) << 1u) | ((hi >> 20u) & 1u);
        uint hb1 = (((hi >> 19u) & 1u) << 3u) | ((hi >> 15u) & 7u);
        uint hr2 = (hi >> 11u) & 0xFu;
        uint hg2 = (hi >> 7u) & 0xFu;
        uint hb2 = (hi >> 3u) & 0xFu;
        uint c0v = (hr1 << 8u) | (hg1 << 4u) | hb1;
        uint c1v = (hr2 << 8u) | (hg2 << 4u) | hb2;
        uint da = (((hi >> 2u) & 1u) << 2u) | ((hi & 1u) << 1u) | ((c0v >= c1v) ? 1u : 0u);
        int dist = kEtcDist[da];
        int3 base0 = int3(ext4to8(hr1), ext4to8(hg1), ext4to8(hb1));
        int3 base1 = int3(ext4to8(hr2), ext4to8(hg2), ext4to8(hb2));
        uint3 pal[4];
        pal[0] = clamp_rgb(base0 + dist);
        pal[1] = clamp_rgb(base0 - dist);
        pal[2] = clamp_rgb(base1 + dist);
        pal[3] = clamp_rgb(base1 - dist);
        [unroll]
        for (uint y = 0u; y < 4u; ++y) {
            [unroll]
            for (uint x = 0u; x < 4u; ++x) {
                uint p = x * 4u + y;
                uint idx = (((lo >> (p + 16u)) & 1u) << 1u) | ((lo >> p) & 1u);
                bool transp = punchthrough && (diff == 0u) && (idx == 2u);
                pixels[y * 4u + x] = transp ? uint4(0u, 0u, 0u, 0u) : uint4(pal[idx], 255u);
            }
        }
        return;
    }

    if (use_planar) {
        uint ro = (hi >> 25u) & 0x3Fu;
        uint go = (((hi >> 24u) & 1u) << 6u) | ((hi >> 17u) & 0x3Fu);
        uint bo = (((hi >> 16u) & 1u) << 5u) | (((hi >> 11u) & 3u) << 3u) | ((hi >> 7u) & 7u);
        uint rh = (((hi >> 2u) & 0x1Fu) << 1u) | (hi & 1u);
        uint gh = (lo >> 25u) & 0x7Fu;
        uint bh = (lo >> 19u) & 0x3Fu;
        uint rv = (lo >> 13u) & 0x3Fu;
        uint gv = (lo >> 6u) & 0x7Fu;
        uint bv = lo & 0x3Fu;
        int3 co = int3(ext6to8(ro), ext7to8(go), ext6to8(bo));
        int3 ch = int3(ext6to8(rh), ext7to8(gh), ext6to8(bh));
        int3 cv = int3(ext6to8(rv), ext7to8(gv), ext6to8(bv));
        [unroll]
        for (uint y = 0u; y < 4u; ++y) {
            [unroll]
            for (uint x = 0u; x < 4u; ++x) {
                int3 c = ((int(x) * (ch - co) + int(y) * (cv - co) + 2) >> 2) + co;
                pixels[y * 4u + x] = uint4(clamp_rgb(c), 255u);
            }
        }
        return;
    }

    int3 c_sub0;
    int3 c_sub1;
    if (diff != 0u || punchthrough) {
        c_sub0 = int3(ext5to8(uint(r1)), ext5to8(uint(g1)), ext5to8(uint(b1)));
        c_sub1 = int3(ext5to8(uint(r1 + dr)), ext5to8(uint(g1 + dg)), ext5to8(uint(b1 + db)));
    } else {
        c_sub0 = int3(ext4to8((hi >> 28u) & 0xFu), ext4to8((hi >> 20u) & 0xFu), ext4to8((hi >> 12u) & 0xFu));
        c_sub1 = int3(ext4to8((hi >> 24u) & 0xFu), ext4to8((hi >> 16u) & 0xFu), ext4to8((hi >> 8u) & 0xFu));
    }
    uint cw0 = (hi >> 5u) & 7u;
    uint cw1 = (hi >> 2u) & 7u;

    [unroll]
    for (uint y = 0u; y < 4u; ++y) {
        [unroll]
        for (uint x = 0u; x < 4u; ++x) {
            bool second = (flip == 0u) ? (x >= 2u) : (y >= 2u);
            int3 base_c = second ? c_sub1 : c_sub0;
            uint cw = second ? cw1 : cw0;
            uint p = x * 4u + y;
            uint lsb = (lo >> p) & 1u;
            uint msb = (lo >> (p + 16u)) & 1u;
            uint idx = (msb << 1u) | lsb;
            if (punchthrough && diff == 0u && idx == 2u) {
                pixels[y * 4u + x] = uint4(0u, 0u, 0u, 0u);
            } else {
                int m = (punchthrough && diff == 0u && idx == 0u) ? 0 : kEtcMod[cw][idx];
                pixels[y * 4u + x] = uint4(clamp_rgb(base_c + m), 255u);
            }
        }
    }
}

void decode_eac_alpha(uint ahi, uint alo, inout uint4 pixels[16]) {
    int base = int((ahi >> 24u) & 0xFFu);
    int mult = int((ahi >> 20u) & 0xFu);
    uint tbl = (ahi >> 16u) & 0xFu;
    [unroll]
    for (uint y = 0u; y < 4u; ++y) {
        [unroll]
        for (uint x = 0u; x < 4u; ++x) {
            uint p = x * 4u + y;
            uint bit_shift = 45u - p * 3u;
            uint idx = 0u;
            if (bit_shift >= 32u) {
                idx = (ahi >> (bit_shift - 32u)) & 7u;
            } else if (bit_shift + 3u <= 32u) {
                idx = (alo >> bit_shift) & 7u;
            } else {
                uint lo_bits = 32u - bit_shift;
                idx = ((alo >> bit_shift) | ((ahi & ((1u << (3u - lo_bits)) - 1u)) << lo_bits)) & 7u;
            }
            int mod = kEacMod[tbl][idx];
            int a = (mult == 0) ? (base + ((mod + 4) >> 3)) : (base + mod * mult);
            pixels[y * 4u + x].a = uint(clamp(a, 0, 255));
        }
    }
}

uint pack_rgb565(float3 c) {
    uint r = uint(clamp(round(c.r * (31.0 / 255.0)), 0.0, 31.0));
    uint g = uint(clamp(round(c.g * (63.0 / 255.0)), 0.0, 63.0));
    uint b = uint(clamp(round(c.b * (31.0 / 255.0)), 0.0, 31.0));
    return (r << 11u) | (g << 5u) | b;
}

float3 unpack_rgb565(uint c565) {
    uint r = (c565 >> 11u) & 31u;
    uint g = (c565 >> 5u) & 63u;
    uint b = c565 & 31u;
    return float3(float((r << 3u) | (r >> 2u)),
                  float((g << 2u) | (g >> 4u)),
                  float((b << 3u) | (b >> 2u)));
}

uint2 encode_bc1_opaque(uint4 pixels[16]) {
    float3 cmin = float3(255.0, 255.0, 255.0);
    float3 cmax = float3(0.0, 0.0, 0.0);
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        float3 c = float3(pixels[i].rgb);
        cmin = min(cmin, c);
        cmax = max(cmax, c);
    }

    uint c0 = pack_rgb565(cmax);
    uint c1 = pack_rgb565(cmin);
    if (c0 < c1) {
        uint tmp = c0;
        c0 = c1;
        c1 = tmp;
    }

    if (c0 == c1) {
        return uint2((c0 & 0xFFFFu) | (c1 << 16u), 0u);
    }

    float3 pal[4];
    pal[0] = unpack_rgb565(c0);
    pal[1] = unpack_rgb565(c1);
    pal[2] = (2.0 * pal[0] + pal[1]) / 3.0;
    pal[3] = (pal[0] + 2.0 * pal[1]) / 3.0;

    uint indices = 0u;
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        float3 c = float3(pixels[i].rgb);
        uint best = 0u;
        float best_d = 1e30;
        [unroll]
        for (uint k = 0u; k < 4u; ++k) {
            float3 d = c - pal[k];
            float dist = dot(d, d);
            if (dist < best_d) {
                best_d = dist;
                best = k;
            }
        }
        indices |= (best << (i * 2u));
    }
    return uint2((c0 & 0xFFFFu) | (c1 << 16u), indices);
}

uint2 encode_bc4_alpha(uint4 pixels[16]) {
    uint amin = 255u;
    uint amax = 0u;
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        amin = min(amin, pixels[i].a);
        amax = max(amax, pixels[i].a);
    }
    if (amax == amin) {
        return uint2(amax | (amin << 8u), 0u);
    }

    float a0 = float(amax);
    float a1 = float(amin);
    float pal[8];
    pal[0] = a0;
    pal[1] = a1;
    pal[2] = (6.0 * a0 + 1.0 * a1) / 7.0;
    pal[3] = (5.0 * a0 + 2.0 * a1) / 7.0;
    pal[4] = (4.0 * a0 + 3.0 * a1) / 7.0;
    pal[5] = (3.0 * a0 + 4.0 * a1) / 7.0;
    pal[6] = (2.0 * a0 + 5.0 * a1) / 7.0;
    pal[7] = (1.0 * a0 + 6.0 * a1) / 7.0;

    uint w0 = amax | (amin << 8u);
    uint w1 = 0u;
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        float a = float(pixels[i].a);
        uint best = 0u;
        float best_d = 1e30;
        [unroll]
        for (uint k = 0u; k < 8u; ++k) {
            float d = abs(a - pal[k]);
            if (d < best_d) {
                best_d = d;
                best = k;
            }
        }
        uint bit_pos = 16u + i * 3u;
        if (bit_pos < 32u) {
            w0 |= (best << bit_pos);
            if (bit_pos + 3u > 32u) {
                w1 |= (best >> (32u - bit_pos));
            }
        } else {
            w1 |= (best << (bit_pos - 32u));
        }
    }
    return uint2(w0, w1);
}

void pack_bits_128(inout uint4 blk, uint bit_pos, uint bit_count, uint val) {
    uint mask = (bit_count >= 32u) ? 0xFFFFFFFFu : ((1u << bit_count) - 1u);
    uint v = val & mask;
    uint word_idx = bit_pos >> 5u;
    uint bit_off = bit_pos & 31u;
    uint lo = v << bit_off;
    uint hi = (bit_off + bit_count > 32u) ? (v >> (32u - bit_off)) : 0u;
    blk.x |= (word_idx == 0u) ? lo : 0u;
    blk.y |= (word_idx == 1u) ? lo : ((word_idx == 0u) ? hi : 0u);
    blk.z |= (word_idx == 2u) ? lo : ((word_idx == 1u) ? hi : 0u);
    blk.w |= (word_idx == 3u) ? lo : ((word_idx == 2u) ? hi : 0u);
}

void fit_subset_endpoints_rgba(uint4 pixels[16], uint subset_mask, out float4 e0, out float4 e1) {
    float4 mean = float4(0.0, 0.0, 0.0, 0.0);
    float count = 0.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            mean += float4(pixels[i]);
            count += 1.0;
        }
    }
    if (count < 0.5) {
        e0 = float4(0.0, 0.0, 0.0, 255.0);
        e1 = float4(0.0, 0.0, 0.0, 255.0);
        return;
    }
    mean /= count;

    float4 pA = mean;
    float best_d = -1.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float4 d = float4(pixels[i]) - mean;
            float dist = dot(d, d);
            if (dist > best_d) {
                best_d = dist;
                pA = float4(pixels[i]);
            }
        }
    }

    float4 pB = pA;
    best_d = -1.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float4 d = float4(pixels[i]) - pA;
            float dist = dot(d, d);
            if (dist > best_d) {
                best_d = dist;
                pB = float4(pixels[i]);
            }
        }
    }

    float4 axis = pB - pA;
    float axis_len2 = dot(axis, axis);
    if (axis_len2 < 1e-4) {
        e0 = pA;
        e1 = pA;
        return;
    }

    // Refine axis with one power-iteration step of subset covariance.
    float4 cov_dir = float4(0.0, 0.0, 0.0, 0.0);
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float4 d = float4(pixels[i]) - mean;
            cov_dir += d * dot(d, axis);
        }
    }
    if (dot(cov_dir, cov_dir) > 1e-4) {
        axis = cov_dir;
    }

    float min_proj = 1e30;
    float max_proj = -1e30;
    e0 = pA;
    e1 = pB;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float4 c = float4(pixels[i]);
            float proj = dot(c - mean, axis);
            if (proj < min_proj) {
                min_proj = proj;
                e0 = c;
            }
            if (proj > max_proj) {
                max_proj = proj;
                e1 = c;
            }
        }
    }
}

void fit_subset_endpoints_rgb(uint4 pixels[16], uint subset_mask, out float3 e0, out float3 e1) {
    float3 mean = float3(0.0, 0.0, 0.0);
    float count = 0.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            mean += float3(pixels[i].rgb);
            count += 1.0;
        }
    }
    if (count < 0.5) {
        e0 = float3(0.0, 0.0, 0.0);
        e1 = float3(0.0, 0.0, 0.0);
        return;
    }
    mean /= count;

    float3 pA = mean;
    float best_d = -1.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float3 d = float3(pixels[i].rgb) - mean;
            float dist = dot(d, d);
            if (dist > best_d) {
                best_d = dist;
                pA = float3(pixels[i].rgb);
            }
        }
    }

    float3 pB = pA;
    best_d = -1.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float3 d = float3(pixels[i].rgb) - pA;
            float dist = dot(d, d);
            if (dist > best_d) {
                best_d = dist;
                pB = float3(pixels[i].rgb);
            }
        }
    }

    float3 axis = pB - pA;
    if (dot(axis, axis) < 1e-4) {
        e0 = pA;
        e1 = pA;
        return;
    }

    float min_proj = 1e30;
    float max_proj = -1e30;
    e0 = pA;
    e1 = pB;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float3 c = float3(pixels[i].rgb);
            float proj = dot(c - mean, axis);
            if (proj < min_proj) {
                min_proj = proj;
                e0 = c;
            }
            if (proj > max_proj) {
                max_proj = proj;
                e1 = c;
            }
        }
    }
}

float eval_subset_line_sse_rgb(uint4 pixels[16], uint subset_mask) {
    float3 e0, e1;
    fit_subset_endpoints_rgb(pixels, subset_mask, e0, e1);
    float3 dir = e1 - e0;
    float len2 = dot(dir, dir);
    float inv_len2 = (len2 > 1e-4) ? (1.0 / len2) : 0.0;
    float sse = 0.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if ((subset_mask & (1u << i)) != 0u) {
            float3 c = float3(pixels[i].rgb);
            float t = saturate(dot(c - e0, dir) * inv_len2);
            float3 d = c - (e0 + t * dir);
            sse += dot(d, d);
        }
    }
    return sse;
}

uint4 encode_bc7_mode6(uint4 pixels[16], out float out_sse) {
    float4 fe0, fe1;
    fit_subset_endpoints_rgba(pixels, 0xFFFFu, fe0, fe1);

    // 1-step least-squares refinement along 4-bit BC7 weights.
    float4 dir = fe1 - fe0;
    float len2 = dot(dir, dir);
    if (len2 > 1e-4) {
        float inv_len2 = 1.0 / len2;
        float a = 0.0, b = 0.0, c_acc = 0.0;
        float4 X = float4(0.0, 0.0, 0.0, 0.0);
        float4 Y = float4(0.0, 0.0, 0.0, 0.0);
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            float4 p = float4(pixels[i]);
            uint qi = uint(clamp(round(saturate(dot(p - fe0, dir) * inv_len2) * 15.0), 0.0, 15.0));
            float w = float(kBc7Weights4[qi]) * (1.0 / 64.0);
            float omw = 1.0 - w;
            a += omw * omw;
            b += w * omw;
            c_acc += w * w;
            X += omw * p;
            Y += w * p;
        }
        float det = a * c_acc - b * b;
        if (det > 1e-3) {
            fe0 = clamp((c_acc * X - b * Y) / det, 0.0, 255.0);
            fe1 = clamp((a * Y - b * X) / det, 0.0, 255.0);
        }
    }

    // Try all 4 (p0, p1) parity combinations to pick minimum quantized SSE.
    uint4 best_ep0 = uint4(0u, 0u, 0u, 0u);
    uint4 best_ep1 = uint4(0u, 0u, 0u, 0u);
    uint best_p0 = 0u;
    uint best_p1 = 0u;
    float best_sse = 1e30;

    [loop]
    for (uint pcomb = 0u; pcomb < 4u; ++pcomb) {
        uint p0 = pcomb & 1u;
        uint p1 = (pcomb >> 1u) & 1u;
        uint4 ep0 = uint4(clamp(round((fe0 - float(p0)) * 0.5), 0.0, 127.0));
        uint4 ep1 = uint4(clamp(round((fe1 - float(p1)) * 0.5), 0.0, 127.0));
        uint4 e0 = (ep0 << 1u) | p0;
        uint4 e1 = (ep1 << 1u) | p1;
        float sse = 0.0;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            float4 c = float4(pixels[i]);
            float4 ed = float4(e1) - float4(e0);
            float el2 = dot(ed, ed);
            uint approx = (el2 > 1e-4)
                ? uint(clamp(round(saturate(dot(c - float4(e0), ed) / el2) * 15.0), 0.0, 15.0))
                : 0u;
            uint k_lo = (approx > 0u) ? (approx - 1u) : 0u;
            uint k_hi = min(approx + 1u, 15u);
            float min_d = 1e30;
            [loop]
            for (uint k = k_lo; k <= k_hi; ++k) {
                uint w = kBc7Weights4[k];
                float4 interp = float4(((64u - w) * e0 + w * e1 + 32u) >> 6u);
                float4 d = c - interp;
                min_d = min(min_d, dot(d, d));
            }
            sse += min_d;
        }
        if (sse < best_sse) {
            best_sse = sse;
            best_ep0 = ep0;
            best_ep1 = ep1;
            best_p0 = p0;
            best_p1 = p1;
        }
    }

    uint4 e0 = (best_ep0 << 1u) | best_p0;
    uint4 e1 = (best_ep1 << 1u) | best_p1;
    uint idx[16];
    float exact_sse = 0.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        float4 c = float4(pixels[i]);
        uint best = 0u;
        float best_d = 1e30;
        [loop]
        for (uint k = 0u; k < 16u; ++k) {
            uint w = kBc7Weights4[k];
            float4 interp = float4(((64u - w) * e0 + w * e1 + 32u) >> 6u);
            float4 d = c - interp;
            float dist = dot(d, d);
            if (dist < best_d) {
                best_d = dist;
                best = k;
            }
        }
        idx[i] = best;
        exact_sse += best_d;
    }

    if (idx[0] >= 8u) {
        uint4 tep = best_ep0; best_ep0 = best_ep1; best_ep1 = tep;
        uint tp = best_p0; best_p0 = best_p1; best_p1 = tp;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            idx[i] = 15u - idx[i];
        }
    }

    uint4 out_blk = uint4(0u, 0u, 0u, 0u);
    pack_bits_128(out_blk, 0u,  7u, 0x40u); // Mode 6 header
    pack_bits_128(out_blk, 7u,  7u, best_ep0.r);
    pack_bits_128(out_blk, 14u, 7u, best_ep1.r);
    pack_bits_128(out_blk, 21u, 7u, best_ep0.g);
    pack_bits_128(out_blk, 28u, 7u, best_ep1.g);
    pack_bits_128(out_blk, 35u, 7u, best_ep0.b);
    pack_bits_128(out_blk, 42u, 7u, best_ep1.b);
    pack_bits_128(out_blk, 49u, 7u, best_ep0.a);
    pack_bits_128(out_blk, 56u, 7u, best_ep1.a);
    pack_bits_128(out_blk, 63u, 1u, best_p0);
    pack_bits_128(out_blk, 64u, 1u, best_p1);
    pack_bits_128(out_blk, 65u, 3u, idx[0] & 7u);
    [loop]
    for (uint i = 1u; i < 16u; ++i) {
        pack_bits_128(out_blk, 68u + (i - 1u) * 4u, 4u, idx[i] & 15u);
    }
    out_sse = exact_sse;
    return out_blk;
}

uint4 rotate_rgba_mode5(uint4 p, uint rot) {
    if (rot == 1u) return uint4(p.a, p.g, p.b, p.r);
    if (rot == 2u) return uint4(p.r, p.a, p.b, p.g);
    if (rot == 3u) return uint4(p.r, p.g, p.a, p.b);
    return p;
}

uint4 encode_bc7_mode4_best(uint4 pixels[16], out float out_sse) {
    uint4 best_blk = uint4(0u, 0u, 0u, 0u);
    float best_sse = 1e30;

    [loop]
    for (uint rot = 0u; rot < 4u; ++rot) {
        uint4 rp[16];
        uint amin = 255u;
        uint amax = 0u;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            rp[i] = rotate_rgba_mode5(pixels[i], rot);
            amin = min(amin, rp[i].a);
            amax = max(amax, rp[i].a);
        }

        float3 fe0, fe1;
        fit_subset_endpoints_rgb(rp, 0xFFFFu, fe0, fe1);

        [loop]
        for (uint idx_sel = 0u; idx_sel < 2u; ++idx_sel) {
            uint c_levels = (idx_sel == 0u) ? 4u : 8u;
            uint a_levels = (idx_sel == 0u) ? 8u : 4u;

            uint3 ep0 = uint3(clamp(round(fe0 * (31.0 / 255.0)), 0.0, 31.0));
            uint3 ep1 = uint3(clamp(round(fe1 * (31.0 / 255.0)), 0.0, 31.0));
            uint3 e0 = (ep0 << 3u) | (ep0 >> 2u);
            uint3 e1 = (ep1 << 3u) | (ep1 >> 2u);
            uint ap0 = uint(clamp(round(float(amin) * (63.0 / 255.0)), 0.0, 63.0));
            uint ap1 = uint(clamp(round(float(amax) * (63.0 / 255.0)), 0.0, 63.0));
            uint a0 = (ap0 << 2u) | (ap0 >> 4u);
            uint a1 = (ap1 << 2u) | (ap1 >> 4u);

            uint cidx[16];
            uint aidx[16];
            float sse = 0.0;
            [loop]
            for (uint i = 0u; i < 16u; ++i) {
                float3 c = float3(rp[i].rgb);
                uint bc = 0u;
                float bd = 1e30;
                [loop]
                for (uint k = 0u; k < c_levels; ++k) {
                    uint w = (c_levels == 4u) ? kBc7Weights2[k] : kBc7Weights3[k];
                    float3 interp = float3(((64u - w) * e0 + w * e1 + 32u) >> 6u);
                    float3 d = c - interp;
                    float dist = dot(d, d);
                    if (dist < bd) {
                        bd = dist;
                        bc = k;
                    }
                }
                cidx[i] = bc;
                sse += bd;

                float fa = float(rp[i].a);
                uint ba = 0u;
                float bad = 1e30;
                [loop]
                for (uint k = 0u; k < a_levels; ++k) {
                    uint w = (a_levels == 4u) ? kBc7Weights2[k] : kBc7Weights3[k];
                    float interp = float(((64u - w) * a0 + w * a1 + 32u) >> 6u);
                    float da = fa - interp;
                    float dist = da * da;
                    if (dist < bad) {
                        bad = dist;
                        ba = k;
                    }
                }
                aidx[i] = ba;
                sse += bad;
            }

            if (sse < best_sse) {
                best_sse = sse;
                uint c_half = c_levels >> 1u;
                uint a_half = a_levels >> 1u;
                if (cidx[0] >= c_half) {
                    uint3 t = ep0; ep0 = ep1; ep1 = t;
                    [loop]
                    for (uint i = 0u; i < 16u; ++i) cidx[i] = (c_levels - 1u) - cidx[i];
                }
                if (aidx[0] >= a_half) {
                    uint t = ap0; ap0 = ap1; ap1 = t;
                    [loop]
                    for (uint i = 0u; i < 16u; ++i) aidx[i] = (a_levels - 1u) - aidx[i];
                }
                uint4 blk = uint4(0u, 0u, 0u, 0u);
                pack_bits_128(blk, 0u,  5u, 0x10u); // Mode 4 header
                pack_bits_128(blk, 5u,  2u, rot);
                pack_bits_128(blk, 7u,  1u, idx_sel);
                pack_bits_128(blk, 8u,  5u, ep0.r);
                pack_bits_128(blk, 13u, 5u, ep1.r);
                pack_bits_128(blk, 18u, 5u, ep0.g);
                pack_bits_128(blk, 23u, 5u, ep1.g);
                pack_bits_128(blk, 28u, 5u, ep0.b);
                pack_bits_128(blk, 33u, 5u, ep1.b);
                pack_bits_128(blk, 38u, 6u, ap0);
                pack_bits_128(blk, 44u, 6u, ap1);
                if (idx_sel == 0u) {
                    pack_bits_128(blk, 50u, 1u, cidx[0] & 1u);
                    [loop]
                    for (uint i = 1u; i < 16u; ++i) pack_bits_128(blk, 51u + (i - 1u) * 2u, 2u, cidx[i] & 3u);
                    pack_bits_128(blk, 81u, 2u, aidx[0] & 3u);
                    [loop]
                    for (uint i = 1u; i < 16u; ++i) pack_bits_128(blk, 83u + (i - 1u) * 3u, 3u, aidx[i] & 7u);
                } else {
                    pack_bits_128(blk, 50u, 1u, aidx[0] & 1u);
                    [loop]
                    for (uint i = 1u; i < 16u; ++i) pack_bits_128(blk, 51u + (i - 1u) * 2u, 2u, aidx[i] & 3u);
                    pack_bits_128(blk, 81u, 2u, cidx[0] & 3u);
                    [loop]
                    for (uint i = 1u; i < 16u; ++i) pack_bits_128(blk, 83u + (i - 1u) * 3u, 3u, cidx[i] & 7u);
                }
                best_blk = blk;
            }
        }
    }

    out_sse = best_sse;
    return best_blk;
}

uint4 encode_bc7_mode5_best(uint4 pixels[16], out float out_sse) {
    uint4 best_blk = uint4(0u, 0u, 0u, 0u);
    float best_sse = 1e30;

    [loop]
    for (uint rot = 0u; rot < 4u; ++rot) {
        uint4 rp[16];
        uint amin = 255u;
        uint amax = 0u;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            rp[i] = rotate_rgba_mode5(pixels[i], rot);
            amin = min(amin, rp[i].a);
            amax = max(amax, rp[i].a);
        }

        float3 fe0, fe1;
        fit_subset_endpoints_rgb(rp, 0xFFFFu, fe0, fe1);

        // 1-step LS refinement on 2-bit RGB weights.
        float3 dir = fe1 - fe0;
        float len2 = dot(dir, dir);
        if (len2 > 1e-4) {
            float inv_len2 = 1.0 / len2;
            float a = 0.0, b = 0.0, c_acc = 0.0;
            float3 X = float3(0.0, 0.0, 0.0);
            float3 Y = float3(0.0, 0.0, 0.0);
            [loop]
            for (uint i = 0u; i < 16u; ++i) {
                float3 p = float3(rp[i].rgb);
                uint qi = uint(clamp(round(saturate(dot(p - fe0, dir) * inv_len2) * 3.0), 0.0, 3.0));
                float w = float(kBc7Weights2[qi]) * (1.0 / 64.0);
                float omw = 1.0 - w;
                a += omw * omw;
                b += w * omw;
                c_acc += w * w;
                X += omw * p;
                Y += w * p;
            }
            float det = a * c_acc - b * b;
            if (det > 1e-3) {
                fe0 = clamp((c_acc * X - b * Y) / det, 0.0, 255.0);
                fe1 = clamp((a * Y - b * X) / det, 0.0, 255.0);
            }
        }

        uint3 ep0 = uint3(clamp(round(fe0 * (127.0 / 255.0)), 0.0, 127.0));
        uint3 ep1 = uint3(clamp(round(fe1 * (127.0 / 255.0)), 0.0, 127.0));
        uint3 e0 = (ep0 << 1u) | (ep0 >> 6u);
        uint3 e1 = (ep1 << 1u) | (ep1 >> 6u);
        uint a0 = amin;
        uint a1 = amax;

        uint cidx[16];
        uint aidx[16];
        float sse = 0.0;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            float3 c = float3(rp[i].rgb);
            uint bc = 0u;
            float bd = 1e30;
            [loop]
            for (uint k = 0u; k < 4u; ++k) {
                uint w = kBc7Weights2[k];
                float3 interp = float3(((64u - w) * e0 + w * e1 + 32u) >> 6u);
                float3 d = c - interp;
                float dist = dot(d, d);
                if (dist < bd) {
                    bd = dist;
                    bc = k;
                }
            }
            cidx[i] = bc;
            sse += bd;

            float fa = float(rp[i].a);
            uint ba = 0u;
            float bad = 1e30;
            [loop]
            for (uint k = 0u; k < 4u; ++k) {
                uint w = kBc7Weights2[k];
                float interp = float(((64u - w) * a0 + w * a1 + 32u) >> 6u);
                float da = fa - interp;
                float dist = da * da;
                if (dist < bad) {
                    bad = dist;
                    ba = k;
                }
            }
            aidx[i] = ba;
            sse += bad;
        }

        if (sse < best_sse) {
            best_sse = sse;
            if (cidx[0] >= 2u) {
                uint3 t = ep0; ep0 = ep1; ep1 = t;
                [loop]
                for (uint i = 0u; i < 16u; ++i) cidx[i] = 3u - cidx[i];
            }
            if (aidx[0] >= 2u) {
                uint t = a0; a0 = a1; a1 = t;
                [loop]
                for (uint i = 0u; i < 16u; ++i) aidx[i] = 3u - aidx[i];
            }
            uint4 blk = uint4(0u, 0u, 0u, 0u);
            pack_bits_128(blk, 0u,  6u, 0x20u); // Mode 5 header
            pack_bits_128(blk, 6u,  2u, rot);
            pack_bits_128(blk, 8u,  7u, ep0.r);
            pack_bits_128(blk, 15u, 7u, ep1.r);
            pack_bits_128(blk, 22u, 7u, ep0.g);
            pack_bits_128(blk, 29u, 7u, ep1.g);
            pack_bits_128(blk, 36u, 7u, ep0.b);
            pack_bits_128(blk, 43u, 7u, ep1.b);
            pack_bits_128(blk, 50u, 8u, a0);
            pack_bits_128(blk, 58u, 8u, a1);
            pack_bits_128(blk, 66u, 1u, cidx[0] & 1u);
            [loop]
            for (uint i = 1u; i < 16u; ++i) {
                pack_bits_128(blk, 67u + (i - 1u) * 2u, 2u, cidx[i] & 3u);
            }
            pack_bits_128(blk, 97u, 1u, aidx[0] & 1u);
            [loop]
            for (uint i = 1u; i < 16u; ++i) {
                pack_bits_128(blk, 98u + (i - 1u) * 2u, 2u, aidx[i] & 3u);
            }
            best_blk = blk;
        }
    }

    out_sse = best_sse;
    return best_blk;
}

void fit_mode1_subset(
    uint4 pixels[16],
    uint mask,
    out uint3 out_ep0,
    out uint3 out_ep1,
    out uint out_p,
    out float out_sse) {
    float3 fe0, fe1;
    fit_subset_endpoints_rgb(pixels, mask, fe0, fe1);

    // 1-step LS refinement along 3-bit BC7 weights.
    float3 dir = fe1 - fe0;
    float len2 = dot(dir, dir);
    if (len2 > 1e-4) {
        float inv_len2 = 1.0 / len2;
        float a = 0.0, b = 0.0, c_acc = 0.0;
        float3 X = float3(0.0, 0.0, 0.0);
        float3 Y = float3(0.0, 0.0, 0.0);
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            if ((mask & (1u << i)) != 0u) {
                float3 p = float3(pixels[i].rgb);
                uint qi = uint(clamp(round(saturate(dot(p - fe0, dir) * inv_len2) * 7.0), 0.0, 7.0));
                float w = float(kBc7Weights3[qi]) * (1.0 / 64.0);
                float omw = 1.0 - w;
                a += omw * omw;
                b += w * omw;
                c_acc += w * w;
                X += omw * p;
                Y += w * p;
            }
        }
        float det = a * c_acc - b * b;
        if (det > 1e-3) {
            fe0 = clamp((c_acc * X - b * Y) / det, 0.0, 255.0);
            fe1 = clamp((a * Y - b * X) / det, 0.0, 255.0);
        }
    }

    out_ep0 = uint3(0u, 0u, 0u);
    out_ep1 = uint3(0u, 0u, 0u);
    out_p = 0u;
    out_sse = 1e30;

    [loop]
    for (uint pbit = 0u; pbit < 2u; ++pbit) {
        uint3 c0 = uint3(clamp(round((fe0 * 0.5 - float(pbit)) * 0.5), 0.0, 63.0));
        uint3 c1 = uint3(clamp(round((fe1 * 0.5 - float(pbit)) * 0.5), 0.0, 63.0));
        uint3 e0_7 = (c0 << 1u) | pbit;
        uint3 e1_7 = (c1 << 1u) | pbit;
        uint3 e0 = (e0_7 << 1u) | (e0_7 >> 6u);
        uint3 e1 = (e1_7 << 1u) | (e1_7 >> 6u);
        float sse = 0.0;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            if ((mask & (1u << i)) != 0u) {
                float3 c = float3(pixels[i].rgb);
                float best_d = 1e30;
                [loop]
                for (uint k = 0u; k < 8u; ++k) {
                    uint w = kBc7Weights3[k];
                    float3 interp = float3(((64u - w) * e0 + w * e1 + 32u) >> 6u);
                    float3 d = c - interp;
                    best_d = min(best_d, dot(d, d));
                }
                sse += best_d;
            }
        }
        if (sse < out_sse) {
            out_sse = sse;
            out_ep0 = c0;
            out_ep1 = c1;
            out_p = pbit;
        }
    }
}

uint4 encode_bc7_mode1_best(uint4 pixels[16], out float out_sse) {
    uint best_part = 0u;
    float best_est = 1e30;
    [loop]
    for (uint p = 0u; p < 64u; ++p) {
        uint pbits = kBc7Part2[p];
        uint masks[2] = { 0u, 0u };
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            if (((pbits >> (i * 2u)) & 3u) == 0u) masks[0] |= (1u << i);
            else masks[1] |= (1u << i);
        }
        float est = 0.0;
        [loop]
        for (uint s = 0u; s < 2u; ++s) {
            est += eval_subset_line_sse_rgb(pixels, masks[s]);
        }
        if (est < best_est) {
            best_est = est;
            best_part = p;
        }
    }

    uint pbits = kBc7Part2[best_part];
    uint m0 = 0u;
    uint m1 = 0u;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if (((pbits >> (i * 2u)) & 3u) == 0u) m0 |= (1u << i);
        else m1 |= (1u << i);
    }

    uint3 ep00, ep01, ep10, ep11;
    uint p0, p1;
    float sse0, sse1;
    fit_mode1_subset(pixels, m0, ep00, ep01, p0, sse0);
    fit_mode1_subset(pixels, m1, ep10, ep11, p1, sse1);

    uint3 e00 = (((ep00 << 1u) | p0) << 1u) | (((ep00 << 1u) | p0) >> 6u);
    uint3 e01 = (((ep01 << 1u) | p0) << 1u) | (((ep01 << 1u) | p0) >> 6u);
    uint3 e10 = (((ep10 << 1u) | p1) << 1u) | (((ep10 << 1u) | p1) >> 6u);
    uint3 e11 = (((ep11 << 1u) | p1) << 1u) | (((ep11 << 1u) | p1) >> 6u);

    uint idx[16];
    float exact_sse = 0.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        bool s1 = (((pbits >> (i * 2u)) & 3u) != 0u);
        uint3 ea = s1 ? e10 : e00;
        uint3 eb = s1 ? e11 : e01;
        float3 c = float3(pixels[i].rgb);
        uint best = 0u;
        float best_d = 1e30;
        [loop]
        for (uint k = 0u; k < 8u; ++k) {
            uint w = kBc7Weights3[k];
            float3 interp = float3(((64u - w) * ea + w * eb + 32u) >> 6u);
            float3 d = c - interp;
            float dist = dot(d, d);
            if (dist < best_d) {
                best_d = dist;
                best = k;
            }
        }
        idx[i] = best;
        float da = 255.0 - float(pixels[i].a);
        exact_sse += best_d + da * da;
    }

    uint a1 = kBc7Anchor2[best_part];
    if (idx[0] >= 4u) {
        uint3 t = ep00; ep00 = ep01; ep01 = t;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            if ((m0 & (1u << i)) != 0u) idx[i] = 7u - idx[i];
        }
    }
    if (idx[a1] >= 4u) {
        uint3 t = ep10; ep10 = ep11; ep11 = t;
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            if ((m1 & (1u << i)) != 0u) idx[i] = 7u - idx[i];
        }
    }

    uint4 out_blk = uint4(0u, 0u, 0u, 0u);
    pack_bits_128(out_blk, 0u,  2u, 0x2u); // Mode 1 header
    pack_bits_128(out_blk, 2u,  6u, best_part);
    pack_bits_128(out_blk, 8u,  6u, ep00.r);
    pack_bits_128(out_blk, 14u, 6u, ep01.r);
    pack_bits_128(out_blk, 20u, 6u, ep10.r);
    pack_bits_128(out_blk, 26u, 6u, ep11.r);
    pack_bits_128(out_blk, 32u, 6u, ep00.g);
    pack_bits_128(out_blk, 38u, 6u, ep01.g);
    pack_bits_128(out_blk, 44u, 6u, ep10.g);
    pack_bits_128(out_blk, 50u, 6u, ep11.g);
    pack_bits_128(out_blk, 56u, 6u, ep00.b);
    pack_bits_128(out_blk, 62u, 6u, ep01.b);
    pack_bits_128(out_blk, 68u, 6u, ep10.b);
    pack_bits_128(out_blk, 74u, 6u, ep11.b);
    pack_bits_128(out_blk, 80u, 1u, p0);
    pack_bits_128(out_blk, 81u, 1u, p1);
    uint bit_pos = 82u;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        uint nb = (i == 0u || i == a1) ? 2u : 3u;
        pack_bits_128(out_blk, bit_pos, nb, idx[i]);
        bit_pos += nb;
    }
    out_sse = exact_sse;
    return out_blk;
}

uint4 encode_bc7_mode2_best(uint4 pixels[16], out float out_sse) {
    uint best_part = 0u;
    float best_est = 1e30;
    [loop]
    for (uint p = 0u; p < 64u; ++p) {
        uint pbits = kBc7Part3[p];
        uint masks[3] = { 0u, 0u, 0u };
        [loop]
        for (uint i = 0u; i < 16u; ++i) {
            uint s = (pbits >> (i * 2u)) & 3u;
            if (s == 0u) masks[0] |= (1u << i);
            else if (s == 1u) masks[1] |= (1u << i);
            else masks[2] |= (1u << i);
        }
        float est = 0.0;
        [loop]
        for (uint s = 0u; s < 3u; ++s) {
            est += eval_subset_line_sse_rgb(pixels, masks[s]);
        }
        if (est < best_est) {
            best_est = est;
            best_part = p;
        }
    }

    uint pbits = kBc7Part3[best_part];
    uint masks[3] = { 0u, 0u, 0u };
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        uint s = (pbits >> (i * 2u)) & 3u;
        if (s == 0u) masks[0] |= (1u << i);
        else if (s == 1u) masks[1] |= (1u << i);
        else masks[2] |= (1u << i);
    }

    uint3 ep[6];
    uint3 exp_e[6];
    [loop]
    for (uint s = 0u; s < 3u; ++s) {
        float3 fe0, fe1;
        fit_subset_endpoints_rgb(pixels, masks[s], fe0, fe1);
        uint3 c0 = uint3(clamp(round(fe0 * (31.0 / 255.0)), 0.0, 31.0));
        uint3 c1 = uint3(clamp(round(fe1 * (31.0 / 255.0)), 0.0, 31.0));
        ep[s * 2u + 0u] = c0;
        ep[s * 2u + 1u] = c1;
        exp_e[s * 2u + 0u] = (c0 << 3u) | (c0 >> 2u);
        exp_e[s * 2u + 1u] = (c1 << 3u) | (c1 >> 2u);
    }

    uint idx[16];
    float exact_sse = 0.0;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        uint s = (pbits >> (i * 2u)) & 3u;
        uint3 ea = exp_e[s * 2u + 0u];
        uint3 eb = exp_e[s * 2u + 1u];
        float3 c = float3(pixels[i].rgb);
        uint best = 0u;
        float best_d = 1e30;
        [loop]
        for (uint k = 0u; k < 4u; ++k) {
            uint w = kBc7Weights2[k];
            float3 interp = float3(((64u - w) * ea + w * eb + 32u) >> 6u);
            float3 d = c - interp;
            float dist = dot(d, d);
            if (dist < best_d) {
                best_d = dist;
                best = k;
            }
        }
        idx[i] = best;
        float da = 255.0 - float(pixels[i].a);
        exact_sse += best_d + da * da;
    }

    uint a1 = kBc7Anchor3_1[best_part];
    uint a2 = kBc7Anchor3_2[best_part];
    uint anchors[3] = { 0u, a1, a2 };
    [loop]
    for (uint s = 0u; s < 3u; ++s) {
        if (idx[anchors[s]] >= 2u) {
            uint3 t = ep[s * 2u + 0u];
            ep[s * 2u + 0u] = ep[s * 2u + 1u];
            ep[s * 2u + 1u] = t;
            [loop]
            for (uint i = 0u; i < 16u; ++i) {
                if ((masks[s] & (1u << i)) != 0u) idx[i] = 3u - idx[i];
            }
        }
    }

    uint4 out_blk = uint4(0u, 0u, 0u, 0u);
    pack_bits_128(out_blk, 0u, 3u, 0x4u); // Mode 2 header
    pack_bits_128(out_blk, 3u, 6u, best_part);
    [loop]
    for (uint e = 0u; e < 6u; ++e) {
        pack_bits_128(out_blk, 9u  + e * 5u, 5u, ep[e].r);
        pack_bits_128(out_blk, 39u + e * 5u, 5u, ep[e].g);
        pack_bits_128(out_blk, 69u + e * 5u, 5u, ep[e].b);
    }
    uint bit_pos = 99u;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        uint nb = (i == 0u || i == a1 || i == a2) ? 1u : 2u;
        pack_bits_128(out_blk, bit_pos, nb, idx[i]);
        bit_pos += nb;
    }
    out_sse = exact_sse;
    return out_blk;
}

uint4 encode_bc7_best(uint4 pixels[16]) {
    float best_sse = 1e30;
    uint4 best_blk = encode_bc7_mode6(pixels, best_sse);
    if (best_sse <= 16.0) {
        return best_blk;
    }

    // Mode 5 & Mode 4: 1-subset rotated independent channel (ideal for ASTC dual-plane blocks).
    if (best_sse > 64.0) {
        float m5_sse = 1e30;
        uint4 m5_blk = encode_bc7_mode5_best(pixels, m5_sse);
        if (m5_sse < best_sse) {
            best_sse = m5_sse;
            best_blk = m5_blk;
        }
        if (best_sse > 64.0) {
            float m4_sse = 1e30;
            uint4 m4_blk = encode_bc7_mode4_best(pixels, m4_sse);
            if (m4_sse < best_sse) {
                best_sse = m4_sse;
                best_blk = m4_blk;
            }
        }
    }

    bool all_opaque = true;
    [loop]
    for (uint i = 0u; i < 16u; ++i) {
        if (pixels[i].a != 255u) all_opaque = false;
    }

    if (all_opaque && best_sse > 64.0) {
        // Mode 1: 2-subset 64-partition RGB (ideal for 2-partition & high-contrast edges).
        float m1_sse = 1e30;
        uint4 m1_blk = encode_bc7_mode1_best(pixels, m1_sse);
        if (m1_sse < best_sse) {
            best_sse = m1_sse;
            best_blk = m1_blk;
        }
        // Mode 2: 3-subset 64-partition RGB (ideal for 3- and 4-partition high-contrast blocks).
        if (best_sse > 256.0) {
            float m2_sse = 1e30;
            uint4 m2_blk = encode_bc7_mode2_best(pixels, m2_sse);
            if (m2_sse < best_sse) {
                best_sse = m2_sse;
                best_blk = m2_blk;
            }
        }
    }
    return best_blk;
}

uint4 build_bitmask_128(uint bits) {
    uint4 m = uint4(0u, 0u, 0u, 0u);
    m.x = (bits >= 32u) ? 0xFFFFFFFFu : ((bits == 0u) ? 0u : ((1u << bits) - 1u));
    uint b1 = (bits > 32u) ? (bits - 32u) : 0u;
    m.y = (b1 >= 32u) ? 0xFFFFFFFFu : ((b1 == 0u) ? 0u : ((1u << b1) - 1u));
    uint b2 = (bits > 64u) ? (bits - 64u) : 0u;
    m.z = (b2 >= 32u) ? 0xFFFFFFFFu : ((b2 == 0u) ? 0u : ((1u << b2) - 1u));
    uint b3 = (bits > 96u) ? (bits - 96u) : 0u;
    m.w = (b3 >= 32u) ? 0xFFFFFFFFu : ((b3 == 0u) ? 0u : ((1u << b3) - 1u));
    return m;
}

uint read_bits_128(uint4 blk, uint bit_pos, uint count) {
    if (count == 0u || bit_pos >= 128u) return 0u;
    uint word_idx = bit_pos >> 5u;
    uint bit_off = bit_pos & 31u;
    uint w = (word_idx == 0u) ? blk.x : ((word_idx == 1u) ? blk.y : ((word_idx == 2u) ? blk.z : blk.w));
    uint val = w >> bit_off;
    if (bit_off + count > 32u && word_idx < 3u) {
        uint wn = (word_idx == 0u) ? blk.y : ((word_idx == 1u) ? blk.z : blk.w);
        val |= wn << (32u - bit_off);
    }
    uint mask = (count >= 32u) ? 0xFFFFFFFFu : ((1u << count) - 1u);
    return val & mask;
}

uint astc_bise_bits(uint count, uint3 q) {
    return count * q.x +
           ((count * q.y * 8u + 4u) / 5u) +
           ((count * q.z * 7u + 2u) / 3u);
}

uint astc_decode_trit(uint T, uint offset) {
    uint C, t4, t3;
    if (((T >> 2u) & 7u) == 7u) {
        C = (((T >> 5u) & 7u) << 2u) | (T & 3u);
        t4 = 2u;
        t3 = 2u;
    } else {
        C = T & 0x1Fu;
        if (((T >> 5u) & 3u) == 3u) {
            t4 = 2u;
            t3 = (T >> 7u) & 1u;
        } else {
            t4 = (T >> 7u) & 1u;
            t3 = (T >> 5u) & 3u;
        }
    }
    uint t2, t1, t0;
    if ((C & 3u) == 3u) {
        t2 = 2u;
        t1 = (C >> 4u) & 1u;
        t0 = (((C >> 3u) & 1u) << 1u) | (((C >> 2u) & 1u) & ~((C >> 3u) & 1u));
    } else if (((C >> 2u) & 3u) == 3u) {
        t2 = 2u;
        t1 = 2u;
        t0 = C & 3u;
    } else {
        t2 = (C >> 4u) & 1u;
        t1 = (C >> 2u) & 3u;
        t0 = (((C >> 1u) & 1u) << 1u) | ((C & 1u) & ~((C >> 1u) & 1u));
    }
    if (offset == 0u) return t0;
    if (offset == 1u) return t1;
    if (offset == 2u) return t2;
    if (offset == 3u) return t3;
    return t4;
}

uint astc_decode_quint(uint Q, uint offset) {
    uint q0, q1, q2;
    if (((Q >> 1u) & 3u) == 3u && ((Q >> 5u) & 3u) == 0u) {
        q2 = ((Q & 1u) << 2u) | ((((Q >> 4u) & 1u) & ~(Q & 1u)) << 1u) |
             (((Q >> 3u) & 1u) & ~(Q & 1u));
        q1 = 4u;
        q0 = 4u;
    } else {
        uint C;
        if (((Q >> 1u) & 3u) == 3u) {
            q2 = 4u;
            C = (((Q >> 3u) & 3u) << 3u) | ((~(Q >> 5u) & 3u) << 1u) | (Q & 1u);
        } else {
            q2 = (Q >> 5u) & 3u;
            C = Q & 0x1Fu;
        }
        if ((C & 7u) == 5u) {
            q1 = 4u;
            q0 = (C >> 3u) & 3u;
        } else {
            q1 = (C >> 3u) & 3u;
            q0 = C & 7u;
        }
    }
    if (offset == 0u) return q0;
    if (offset == 1u) return q1;
    return q2;
}

uint astc_decode_bise_elem(uint4 payload, uint start_bit, uint index, uint3 q) {
    if (q.y != 0u) {
        uint block = index / 5u;
        uint offset = index - block * 5u;
        uint sb = start_bit + block * (5u * q.x + 8u);
        uint T = (read_bits_128(payload, sb + q.x * 1u + 0u, 2u) << 0u) |
                 (read_bits_128(payload, sb + q.x * 2u + 2u, 2u) << 2u) |
                 (read_bits_128(payload, sb + q.x * 3u + 4u, 1u) << 4u) |
                 (read_bits_128(payload, sb + q.x * 4u + 5u, 2u) << 5u) |
                 (read_bits_128(payload, sb + q.x * 5u + 7u, 1u) << 7u);
        uint t = astc_decode_trit(T, offset);
        if (q.x != 0u) {
            uint m_off = sb + offset * q.x + ((offset * 8u + 4u) / 5u);
            uint m = read_bits_128(payload, m_off, q.x);
            return (t << q.x) | m;
        }
        return t;
    }
    if (q.z != 0u) {
        uint block = index / 3u;
        uint offset = index - block * 3u;
        uint sb = start_bit + block * (3u * q.x + 7u);
        uint Q = (read_bits_128(payload, sb + q.x * 1u + 0u, 3u) << 0u) |
                 (read_bits_128(payload, sb + q.x * 2u + 3u, 2u) << 3u) |
                 (read_bits_128(payload, sb + q.x * 3u + 5u, 2u) << 5u);
        uint qv = astc_decode_quint(Q, offset);
        if (q.x != 0u) {
            uint m_off = sb + offset * q.x + ((offset * 7u + 2u) / 3u);
            uint m = read_bits_128(payload, m_off, q.x);
            return (qv << q.x) | m;
        }
        return qv;
    }
    return read_bits_128(payload, start_bit + index * q.x, q.x);
}

uint astc_unquantize_weight(uint val, uint3 q) {
    uint v = 0u;
    if (q.y == 0u && q.z == 0u) {
        if (q.x == 1u) v = val * 63u;
        else if (q.x == 2u) v = val * 21u;
        else if (q.x == 3u) v = val * 9u;
        else if (q.x == 4u) v = (val << 2u) | (val >> 2u);
        else if (q.x == 5u) v = (val << 1u) | (val >> 4u);
    } else if (q.x == 0u) {
        v = (q.y != 0u) ? (32u * val) : (16u * val);
    } else {
        uint A = 0x7Fu * (val & 1u);
        uint b = (val >> 1u) & 1u;
        uint c = (val >> 2u) & 1u;
        uint D = val >> q.x;
        uint B = 0u;
        uint C = 0u;
        if (q.y != 0u) {
            if (q.x == 1u) { C = 50u; }
            else if (q.x == 2u) { C = 23u; B = 0x45u * b; }
            else { C = 11u; B = 0x21u * b + 0x42u * c; }
        } else {
            if (q.x == 1u) { C = 28u; }
            else { C = 13u; B = 0x42u * b; }
        }
        uint unq = (D * C + B) ^ A;
        v = (A & 0x20u) | (unq >> 2u);
    }
    if (q.x != 0u && v > 32u) v += 1u;
    return v;
}

uint astc_unquantize_color(uint val, uint3 q) {
    if (q.y == 0u && q.z == 0u) {
        if (q.x == 1u) return val * 0xFFu;
        if (q.x == 2u) return val * 0x55u;
        if (q.x == 3u) return (val << 5u) | (val << 2u) | (val >> 1u);
        if (q.x == 4u) return val * 0x11u;
        if (q.x == 5u) return (val << 3u) | (val >> 2u);
        if (q.x == 6u) return (val << 2u) | (val >> 4u);
        if (q.x == 7u) return (val << 1u) | (val >> 6u);
        return val & 0xFFu;
    }
    uint A = (val & 1u) * 0x1FFu;
    uint b = (val >> 1u) & 1u;
    uint c = (val >> 2u) & 1u;
    uint d = (val >> 3u) & 1u;
    uint e = (val >> 4u) & 1u;
    uint f = (val >> 5u) & 1u;
    uint D = val >> q.x;
    uint B = 0u;
    uint C = 0u;
    if (q.y != 0u) {
        if (q.x == 1u) { C = 204u; }
        else if (q.x == 2u) { C = 93u; B = b * 0x116u; }
        else if (q.x == 3u) { C = 44u; B = b * 0x85u + c * 0x10Au; }
        else if (q.x == 4u) { C = 22u; B = b * 0x41u + c * 0x82u + d * 0x104u; }
        else if (q.x == 5u) { C = 11u; B = b * 0x20u + c * 0x40u + d * 0x81u + e * 0x102u; }
        else { C = 5u; B = b * 0x10u + c * 0x20u + d * 0x40u + e * 0x80u + f * 0x101u; }
    } else {
        if (q.x == 1u) { C = 113u; }
        else if (q.x == 2u) { C = 54u; B = b * 0x10Cu; }
        else if (q.x == 3u) { C = 26u; B = b * 0x82u + c * 0x105u; }
        else if (q.x == 4u) { C = 13u; B = b * 0x40u + c * 0x81u + d * 0x102u; }
        else { C = 6u; B = b * 0x20u + c * 0x40u + d * 0x80u + e * 0x101u; }
    }
    uint unq = (D * C + B) ^ A;
    return (A & 0x80u) | (unq >> 2u);
}

uint astc_hash52(uint p) {
    p ^= p >> 15u; p -= p << 17u; p += p << 7u; p += p << 4u;
    p ^= p >> 5u;  p += p << 16u; p ^= p >> 7u; p ^= p >> 3u;
    p ^= p << 6u;  p ^= p >> 17u;
    return p;
}

uint astc_select_partition(uint seed, uint x, uint y, uint part_cnt, bool small_blk) {
    if (small_blk) {
        x <<= 1u;
        y <<= 1u;
    }
    seed += (part_cnt - 1u) * 1024u;
    uint rnum = astc_hash52(seed);
    uint s1 = rnum & 0xFu;
    uint s2 = (rnum >> 4u) & 0xFu;
    uint s3 = (rnum >> 8u) & 0xFu;
    uint s4 = (rnum >> 12u) & 0xFu;
    uint s5 = (rnum >> 16u) & 0xFu;
    uint s6 = (rnum >> 20u) & 0xFu;
    uint s7 = (rnum >> 24u) & 0xFu;
    uint s8 = (rnum >> 28u) & 0xFu;
    s1 *= s1; s2 *= s2; s3 *= s3; s4 *= s4;
    s5 *= s5; s6 *= s6; s7 *= s7; s8 *= s8;
    uint sh1, sh2;
    if ((seed & 1u) != 0u) {
        sh1 = ((seed & 2u) != 0u) ? 4u : 5u;
        sh2 = (part_cnt == 3u) ? 6u : 5u;
    } else {
        sh1 = (part_cnt == 3u) ? 6u : 5u;
        sh2 = ((seed & 2u) != 0u) ? 4u : 5u;
    }
    s1 >>= sh1; s2 >>= sh2; s3 >>= sh1; s4 >>= sh2;
    s5 >>= sh1; s6 >>= sh2; s7 >>= sh1; s8 >>= sh2;
    uint a = (s1 * x + s2 * y + (rnum >> 14u)) & 0x3Fu;
    uint b = (s3 * x + s4 * y + (rnum >> 10u)) & 0x3Fu;
    uint c = (part_cnt < 3u) ? 0u : ((s5 * x + s6 * y + (rnum >> 6u)) & 0x3Fu);
    uint d = (part_cnt < 4u) ? 0u : ((s7 * x + s8 * y + (rnum >> 2u)) & 0x3Fu);
    if (a >= b && a >= c && a >= d) return 0u;
    if (b >= c && b >= d) return 1u;
    if (c >= d) return 2u;
    return 3u;
}

void astc_bit_transfer_signed(inout int a, inout int b) {
    b = (b >> 1) | (a & 0x80);
    a = (a >> 1) & 0x3F;
    if ((a & 0x20) != 0) a -= 64;
}

int4 astc_blue_contract(int r, int g, int b, int a) {
    return int4((r + b) >> 1, (g + b) >> 1, b, a);
}

uint astc_decode_weight_bilinear(
    uint4 w_payload,
    uint2 coord,
    uint gw,
    uint stride,
    uint plane,
    uint2 frac,
    uint3 wq) {
    uint base_idx = coord.y * gw + coord.x;
    uint p00 = astc_unquantize_weight(astc_decode_bise_elem(w_payload, 0u, stride * base_idx + plane, wq), wq);
    uint p10 = (frac.x != 0u)
        ? astc_unquantize_weight(astc_decode_bise_elem(w_payload, 0u, stride * (base_idx + 1u) + plane, wq), wq)
        : p00;
    uint p01 = p00;
    uint p11 = p10;
    if (frac.y != 0u) {
        p01 = astc_unquantize_weight(astc_decode_bise_elem(w_payload, 0u, stride * (base_idx + gw) + plane, wq), wq);
        p11 = (frac.x != 0u)
            ? astc_unquantize_weight(astc_decode_bise_elem(w_payload, 0u, stride * (base_idx + gw + 1u) + plane, wq), wq)
            : p01;
    }
    uint w11 = (frac.x * frac.y + 8u) >> 4u;
    uint w10 = frac.x - w11;
    uint w01 = frac.y - w11;
    uint w00 = 16u - frac.x - frac.y + w11;
    return (p00 * w00 + p10 * w10 + p01 * w01 + p11 * w11 + 8u) >> 4u;
}

uint4 decode_astc_pixel(uint px, uint py) {
    static const uint4 kAstcErrorColor = uint4(255u, 0u, 255u, 255u);
    uint cx = min(px, g_width - 1u);
    uint cy = min(py, g_height - 1u);
    uint bx = cx / g_src_block_w;
    uint by = cy / g_src_block_h;
    uint lx = cx - bx * g_src_block_w;
    uint ly = cy - by * g_src_block_h;
    uint blk_off = (by * g_src_blocks_x + bx) * 16u;
    uint4 blk = g_src.Load4(blk_off);

    // 1. ASTC 2D Void-Extent block (bits [8:0] == 0x1FC)
    if ((blk.x & 0x1FFu) == 0x1FCu) {
        if (read_bits_128(blk, 10u, 2u) != 3u) {
            return kAstcErrorColor;
        }
        uint min_s = read_bits_128(blk, 12u, 13u);
        uint max_s = read_bits_128(blk, 25u, 13u);
        uint min_t = read_bits_128(blk, 38u, 13u);
        uint max_t = read_bits_128(blk, 51u, 13u);
        if (!(min_s == 0x1FFFu && max_s == 0x1FFFu && min_t == 0x1FFFu && max_t == 0x1FFFu)) {
            if (min_s >= max_s || min_t >= max_t) {
                return kAstcErrorColor;
            }
        }
        uint r = (blk.z >> 8u) & 0xFFu;
        uint g = (blk.z >> 24u) & 0xFFu;
        uint b = (blk.w >> 8u) & 0xFFu;
        uint a = (blk.w >> 24u) & 0xFFu;
        return uint4(r, g, b, a);
    }

    // 2. Parse 11-bit ASTC block mode (weight grid + weight quantizer + dual_plane)
    bool dual_plane = ((blk.x >> 10u) & 1u) != 0u;
    uint lower = blk.x & 3u;
    uint higher = (blk.x >> 2u) & 3u;
    uint gw = 0u, gh = 0u, wmode_idx = 0u;

    if (lower != 0u) {
        wmode_idx = ((blk.x >> 4u) & 1u) | ((blk.x << 1u) & 6u) | ((blk.x >> 6u) & 8u);
        if (higher < 2u) {
            gw = ((blk.x >> 7u) & 3u) + 4u + 4u * higher;
            gh = ((blk.x >> 5u) & 3u) + 2u;
        } else if (higher == 2u) {
            gw = ((blk.x >> 5u) & 3u) + 2u;
            gh = ((blk.x >> 7u) & 3u) + 8u;
        } else {
            if (((blk.x >> 8u) & 1u) != 0u) {
                gw = ((blk.x >> 7u) & 1u) + 2u;
                gh = ((blk.x >> 5u) & 3u) + 2u;
            } else {
                gw = ((blk.x >> 5u) & 3u) + 2u;
                gh = ((blk.x >> 7u) & 1u) + 6u;
            }
        }
    } else {
        uint p3 = (blk.x >> 9u) & 1u;
        uint hi = (blk.x >> 7u) & 3u;
        uint lo = (blk.x >> 5u) & 3u;
        if (hi == 0u) {
            gw = 12u;
            gh = lo + 2u;
        } else if (hi == 1u) {
            gw = lo + 2u;
            gh = 12u;
        } else if (hi == 2u) {
            dual_plane = false;
            p3 = 0u;
            gw = lo + 6u;
            gh = ((blk.x >> 9u) & 3u) + 6u;
        } else {
            if (lo == 0u) { gw = 6u; gh = 10u; }
            else if (lo == 1u) { gw = 10u; gh = 6u; }
            else return kAstcErrorColor;
        }
        uint p0 = (blk.x >> 4u) & 1u;
        uint p1 = (blk.x >> 2u) & 1u;
        uint p2 = (blk.x >> 3u) & 1u;
        wmode_idx = p0 | (p1 << 1u) | (p2 << 2u) | (p3 << 3u);
    }

    uint3 wq = kAstcWeightModes[wmode_idx];
    if ((wq.x == 0u && wq.y == 0u && wq.z == 0u) || gw > g_src_block_w || gh > g_src_block_h) {
        return kAstcErrorColor;
    }

    uint num_partitions = ((blk.x >> 11u) & 3u) + 1u;
    if (dual_plane && num_partitions > 3u) {
        return kAstcErrorColor;
    }

    uint stride = dual_plane ? 2u : 1u;
    uint num_weights = gw * gh * stride;
    uint weight_bits = astc_bise_bits(num_weights, wq);
    if (num_weights > 64u || weight_bits < 24u || weight_bits > 96u) {
        return kAstcErrorColor;
    }

    // 3. Partition & CEM configuration bits
    uint seed = 0u;
    uint raw_cem = 0u;
    uint config_bits = 17u;
    uint primary_config_bits = 17u;
    uint extra_cem_bits = 0u;
    uint num_ep_pairs = 0u;

    if (num_partitions > 1u) {
        seed = read_bits_128(blk, 13u, 10u);
        raw_cem = read_bits_128(blk, 23u, 6u);
        primary_config_bits = 29u;
        if ((raw_cem & 3u) == 0u) {
            config_bits = 29u;
            num_ep_pairs = ((raw_cem >> 4u) + 1u) * num_partitions;
        } else {
            extra_cem_bits = num_partitions * 3u - 4u;
            config_bits = 25u + num_partitions * 3u;
            uint pmask = (1u << num_partitions) - 1u;
            num_ep_pairs = (raw_cem & 3u) * num_partitions + countbits((raw_cem >> 2u) & pmask);
        }
    } else {
        raw_cem = read_bits_128(blk, 13u, 4u);
        num_ep_pairs = (raw_cem >> 2u) + 1u;
    }
    if (dual_plane) {
        config_bits += 2u;
    }
    if (num_ep_pairs == 0u || num_ep_pairs > 9u || (config_bits + weight_bits) > 128u) {
        return kAstcErrorColor;
    }

    // 4. Select highest-precision endpoint BISE quantizer fitting remaining bits
    uint avail_ep_bits = 128u - config_bits - weight_bits;
    uint num_ep_vals = num_ep_pairs * 2u;
    uint3 eq = uint3(0u, 0u, 0u);
    uint used_ep_bits = 0u;
    [loop]
    for (uint qi = 0u; qi < 17u; ++qi) {
        uint3 cand = kAstcEndpointModes[qi];
        uint need = astc_bise_bits(num_ep_vals, cand);
        if (need <= avail_ep_bits) {
            eq = cand;
            used_ep_bits = need;
            break;
        }
    }
    if (eq.x == 0u && eq.y == 0u && eq.z == 0u) {
        return kAstcErrorColor;
    }

    // 5. Partition index & active partition CEM + base endpoint value index
    uint part_idx = 0u;
    if (num_partitions > 1u) {
        part_idx = astc_select_partition(seed, lx, ly, num_partitions, (g_src_block_w * g_src_block_h) < 31u);
    }

    uint cem = raw_cem;
    uint base_ep_idx = 0u;
    if (num_partitions > 1u) {
        if ((raw_cem & 3u) == 0u) {
            cem = raw_cem >> 2u;
            base_ep_idx = ((cem >> 2u) + 1u) * part_idx * 2u;
        } else {
            if (part_idx != 0u) {
                uint pmask = (1u << part_idx) - 1u;
                base_ep_idx = ((raw_cem & 3u) * part_idx + countbits((raw_cem >> 2u) & pmask)) * 2u;
            }
            uint base_class = (raw_cem & 3u) - 1u;
            uint xbits = read_bits_128(blk, 128u - weight_bits - extra_cem_bits, extra_cem_bits);
            uint packed = (xbits << 4u) | (raw_cem >> 2u);
            uint class_off = (packed >> part_idx) & 1u;
            uint ep_bits = (packed >> (num_partitions + 2u * part_idx)) & 3u;
            cem = 4u * (base_class + class_off) + ep_bits;
        }
    }

    // 6. Decode endpoint BISE values (masked to exact endpoint bit budget)
    uint4 ep_payload = blk & build_bitmask_128(primary_config_bits + used_ep_bits);
    uint ep_count = 2u * ((cem >> 2u) + 1u);
    int v[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    [loop]
    for (uint ei = 0u; ei < ep_count; ++ei) {
        uint raw_v = astc_decode_bise_elem(ep_payload, primary_config_bits, base_ep_idx + ei, eq);
        v[ei] = int(astc_unquantize_color(raw_v, eq));
    }

    int4 ep0 = int4(0, 0, 0, 255);
    int4 ep1 = int4(255, 255, 255, 255);
    if (cem == 0u) {
        ep0 = int4(v[0], v[0], v[0], 255);
        ep1 = int4(v[1], v[1], v[1], 255);
    } else if (cem == 1u) {
        int l0 = (v[0] >> 2) | (v[1] & 0xC0);
        int l1 = min(l0 + (v[1] & 0x3F), 255);
        ep0 = int4(l0, l0, l0, 255);
        ep1 = int4(l1, l1, l1, 255);
    } else if (cem == 4u) {
        ep0 = int4(v[0], v[0], v[0], v[2]);
        ep1 = int4(v[1], v[1], v[1], v[3]);
    } else if (cem == 5u) {
        int a0 = v[0], a1 = v[1], a2 = v[2], a3 = v[3];
        astc_bit_transfer_signed(a1, a0);
        astc_bit_transfer_signed(a3, a2);
        ep0 = clamp(int4(a0, a0, a0, a2), int4(0, 0, 0, 0), int4(255, 255, 255, 255));
        ep1 = clamp(int4(a0 + a1, a0 + a1, a0 + a1, a2 + a3), int4(0, 0, 0, 0), int4(255, 255, 255, 255));
    } else if (cem == 6u) {
        ep0 = int4((v[0] * v[3]) >> 8, (v[1] * v[3]) >> 8, (v[2] * v[3]) >> 8, 255);
        ep1 = int4(v[0], v[1], v[2], 255);
    } else if (cem == 8u) {
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            ep0 = int4(v[0], v[2], v[4], 255);
            ep1 = int4(v[1], v[3], v[5], 255);
        } else {
            ep0 = astc_blue_contract(v[1], v[3], v[5], 255);
            ep1 = astc_blue_contract(v[0], v[2], v[4], 255);
        }
    } else if (cem == 9u) {
        int r0 = v[0], r1 = v[1], g0 = v[2], g1 = v[3], b0 = v[4], b1 = v[5];
        astc_bit_transfer_signed(r1, r0);
        astc_bit_transfer_signed(g1, g0);
        astc_bit_transfer_signed(b1, b0);
        if (r1 + g1 + b1 >= 0) {
            ep0 = int4(r0, g0, b0, 255);
            ep1 = int4(r0 + r1, g0 + g1, b0 + b1, 255);
        } else {
            ep0 = astc_blue_contract(r0 + r1, g0 + g1, b0 + b1, 255);
            ep1 = astc_blue_contract(r0, g0, b0, 255);
        }
        ep0 = clamp(ep0, int4(0, 0, 0, 0), int4(255, 255, 255, 255));
        ep1 = clamp(ep1, int4(0, 0, 0, 0), int4(255, 255, 255, 255));
    } else if (cem == 10u) {
        ep0 = int4((v[0] * v[3]) >> 8, (v[1] * v[3]) >> 8, (v[2] * v[3]) >> 8, v[4]);
        ep1 = int4(v[0], v[1], v[2], v[5]);
    } else if (cem == 12u) {
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            ep0 = int4(v[0], v[2], v[4], v[6]);
            ep1 = int4(v[1], v[3], v[5], v[7]);
        } else {
            ep0 = astc_blue_contract(v[1], v[3], v[5], v[7]);
            ep1 = astc_blue_contract(v[0], v[2], v[4], v[6]);
        }
    } else if (cem == 13u) {
        int r0 = v[0], r1 = v[1], g0 = v[2], g1 = v[3], b0 = v[4], b1 = v[5], a0 = v[6], a1 = v[7];
        astc_bit_transfer_signed(r1, r0);
        astc_bit_transfer_signed(g1, g0);
        astc_bit_transfer_signed(b1, b0);
        astc_bit_transfer_signed(a1, a0);
        if (r1 + g1 + b1 >= 0) {
            ep0 = int4(r0, g0, b0, a0);
            ep1 = int4(r0 + r1, g0 + g1, b0 + b1, a0 + a1);
        } else {
            ep0 = astc_blue_contract(r0 + r1, g0 + g1, b0 + b1, a0 + a1);
            ep1 = astc_blue_contract(r0, g0, b0, a0);
        }
        ep0 = clamp(ep0, int4(0, 0, 0, 0), int4(255, 255, 255, 255));
        ep1 = clamp(ep1, int4(0, 0, 0, 0), int4(255, 255, 255, 255));
    } else {
        // HDR CEM in LDR profile -> Khronos error color
        return kAstcErrorColor;
    }

    // 7. Decode reversed BISE weight grid with bilinear infill & dual-plane CCS
    uint4 w_payload = uint4(reversebits(blk.w), reversebits(blk.z), reversebits(blk.y), reversebits(blk.x)) &
                      build_bitmask_128(weight_bits);
    uint dx = (1024u + (g_src_block_w >> 1u)) / (g_src_block_w - 1u);
    uint dy = (1024u + (g_src_block_h >> 1u)) / (g_src_block_h - 1u);
    uint2 fx = ((uint2(dx * lx, dy * ly) * uint2(gw - 1u, gh - 1u)) + 32u) >> 6u;
    uint2 wi = fx >> 4u;
    uint2 wf = fx & 15u;

    uint w0 = astc_decode_weight_bilinear(w_payload, wi, gw, stride, 0u, wf, wq);
    uint4 w4 = uint4(w0, w0, w0, w0);
    if (dual_plane) {
        uint ccs = read_bits_128(blk, 126u - weight_bits - extra_cem_bits, 2u);
        uint w1 = astc_decode_weight_bilinear(w_payload, wi, gw, 2u, 1u, wf, wq);
        if (ccs == 0u) w4.r = w1;
        else if (ccs == 1u) w4.g = w1;
        else if (ccs == 2u) w4.b = w1;
        else w4.a = w1;
    }

    // 8. Final UNORM8 LDR interpolation
    uint4 c0 = uint4(ep0) * 257u;
    uint4 c1 = uint4(ep1) * 257u;
    uint4 interp = (c0 * (64u - w4) + c1 * w4 + 32u) >> 6u;
    return interp >> 8u;
}

[numthreads(8, 8, 1)]
void CS_Etc2ToBc1(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dst_blocks_x || tid.y >= g_dst_blocks_y) {
        return;
    }
    uint blk_off = (tid.y * g_src_blocks_x + tid.x) * 8u;
    uint2 raw = g_src.Load2(blk_off);
    uint4 pixels[16];
    decode_etc2_rgb_block(bswap32(raw.x), bswap32(raw.y), false, pixels);
    g_dst_bc64[tid.xy] = encode_bc1_opaque(pixels);
}

[numthreads(8, 8, 1)]
void CS_Etc2EacToBc3(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dst_blocks_x || tid.y >= g_dst_blocks_y) {
        return;
    }
    uint4 pixels[16];
    if ((g_mode_flags & 1u) != 0u) {
        uint blk_off = (tid.y * g_src_blocks_x + tid.x) * 8u;
        uint2 raw = g_src.Load2(blk_off);
        decode_etc2_rgb_block(bswap32(raw.x), bswap32(raw.y), true, pixels);
    } else {
        uint blk_off = (tid.y * g_src_blocks_x + tid.x) * 16u;
        uint4 raw = g_src.Load4(blk_off);
        decode_etc2_rgb_block(bswap32(raw.z), bswap32(raw.w), false, pixels);
        decode_eac_alpha(bswap32(raw.x), bswap32(raw.y), pixels);
    }
    uint2 bc4 = encode_bc4_alpha(pixels);
    uint2 bc1 = encode_bc1_opaque(pixels);
    g_dst_bc128[tid.xy] = uint4(bc4.x, bc4.y, bc1.x, bc1.y);
}

void decode_eac_r11_block(uint ahi, uint alo, bool is_signed, out float vals[16]) {
    int base = 0;
    if (is_signed) {
        uint raw_b = (ahi >> 24u) & 0xFFu;
        base = (raw_b >= 128u) ? (int(raw_b) - 256) : int(raw_b);
        if (base == -128) {
            base = -127;
        }
    } else {
        base = int((ahi >> 24u) & 0xFFu);
    }
    int mult = int((ahi >> 20u) & 0xFu);
    uint tbl = (ahi >> 16u) & 0xFu;

    [unroll]
    for (uint y = 0u; y < 4u; ++y) {
        [unroll]
        for (uint x = 0u; x < 4u; ++x) {
            uint p = x * 4u + y;
            uint bit_shift = 45u - p * 3u;
            uint idx = 0u;
            if (bit_shift >= 32u) {
                idx = (ahi >> (bit_shift - 32u)) & 7u;
            } else if (bit_shift + 3u <= 32u) {
                idx = (alo >> bit_shift) & 7u;
            } else {
                uint lo_bits = 32u - bit_shift;
                idx = ((alo >> bit_shift) | ((ahi & ((1u << (3u - lo_bits)) - 1u)) << lo_bits)) & 7u;
            }
            int mod = kEacMod[tbl][idx];
            int delta = (mult == 0) ? mod : (mod * mult * 8);
            if (is_signed) {
                int v11 = clamp(base * 8 + delta, -1023, 1023);
                vals[y * 4u + x] = float(v11) / 1023.0;
            } else {
                int v11 = clamp(base * 8 + 4 + delta, 0, 2047);
                vals[y * 4u + x] = float(v11) / 2047.0;
            }
        }
    }
}

uint2 encode_bc4_channel(float vals[16], bool is_signed) {
    float vmin = vals[0];
    float vmax = vals[0];
    [unroll]
    for (uint i = 1u; i < 16u; ++i) {
        vmin = min(vmin, vals[i]);
        vmax = max(vmax, vals[i]);
    }

    int e0_i = 0;
    int e1_i = 0;
    float f0 = 0.0;
    float f1 = 0.0;
    if (is_signed) {
        e0_i = int(clamp(round(vmax * 127.0), -127.0, 127.0));
        e1_i = int(clamp(round(vmin * 127.0), -127.0, 127.0));
        if (e0_i < e1_i) {
            int tmp = e0_i;
            e0_i = e1_i;
            e1_i = tmp;
        }
        f0 = float(e0_i) / 127.0;
        f1 = float(e1_i) / 127.0;
    } else {
        e0_i = int(clamp(round(vmax * 255.0), 0.0, 255.0));
        e1_i = int(clamp(round(vmin * 255.0), 0.0, 255.0));
        if (e0_i < e1_i) {
            int tmp = e0_i;
            e0_i = e1_i;
            e1_i = tmp;
        }
        f0 = float(e0_i) / 255.0;
        f1 = float(e1_i) / 255.0;
    }

    uint b0 = uint(e0_i) & 0xFFu;
    uint b1 = uint(e1_i) & 0xFFu;
    uint w0 = b0 | (b1 << 8u);
    if (e0_i == e1_i) {
        return uint2(w0, 0u);
    }

    float pal[8];
    pal[0] = f0;
    pal[1] = f1;
    pal[2] = (6.0 * f0 + 1.0 * f1) / 7.0;
    pal[3] = (5.0 * f0 + 2.0 * f1) / 7.0;
    pal[4] = (4.0 * f0 + 3.0 * f1) / 7.0;
    pal[5] = (3.0 * f0 + 4.0 * f1) / 7.0;
    pal[6] = (2.0 * f0 + 5.0 * f1) / 7.0;
    pal[7] = (1.0 * f0 + 6.0 * f1) / 7.0;

    uint w1 = 0u;
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        float v = vals[i];
        uint best = 0u;
        float best_d = 1e30;
        [unroll]
        for (uint k = 0u; k < 8u; ++k) {
            float d = abs(v - pal[k]);
            if (d < best_d) {
                best_d = d;
                best = k;
            }
        }
        uint bit_pos = 16u + i * 3u;
        if (bit_pos < 32u) {
            w0 |= (best << bit_pos);
            if (bit_pos + 3u > 32u) {
                w1 |= (best >> (32u - bit_pos));
            }
        } else {
            w1 |= (best << (bit_pos - 32u));
        }
    }
    return uint2(w0, w1);
}

[numthreads(8, 8, 1)]
void CS_EacToBc4(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dst_blocks_x || tid.y >= g_dst_blocks_y) {
        return;
    }
    uint blk_off = (tid.y * g_src_blocks_x + tid.x) * 8u;
    uint2 raw = g_src.Load2(blk_off);
    float vals[16];
    bool is_signed = (g_mode_flags & 1u) != 0u;
    decode_eac_r11_block(bswap32(raw.x), bswap32(raw.y), is_signed, vals);
    g_dst_bc64[tid.xy] = encode_bc4_channel(vals, is_signed);
}

[numthreads(8, 8, 1)]
void CS_EacToBc5(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dst_blocks_x || tid.y >= g_dst_blocks_y) {
        return;
    }
    uint blk_off = (tid.y * g_src_blocks_x + tid.x) * 16u;
    uint4 raw = g_src.Load4(blk_off);
    float r_vals[16];
    float g_vals[16];
    bool is_signed = (g_mode_flags & 1u) != 0u;
    decode_eac_r11_block(bswap32(raw.x), bswap32(raw.y), is_signed, r_vals);
    decode_eac_r11_block(bswap32(raw.z), bswap32(raw.w), is_signed, g_vals);
    uint2 r_bc4 = encode_bc4_channel(r_vals, is_signed);
    uint2 g_bc4 = encode_bc4_channel(g_vals, is_signed);
    g_dst_bc128[tid.xy] = uint4(r_bc4.x, r_bc4.y, g_bc4.x, g_bc4.y);
}

[numthreads(8, 8, 1)]
void CS_AstcToBc7(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dst_blocks_x || tid.y >= g_dst_blocks_y) {
        return;
    }
    uint base_x = tid.x * 4u;
    uint base_y = tid.y * 4u;
    uint4 pixels[16];
    [loop]
    for (uint y = 0u; y < 4u; ++y) {
        [loop]
        for (uint x = 0u; x < 4u; ++x) {
            pixels[y * 4u + x] = decode_astc_pixel(base_x + x, base_y + y);
        }
    }
    g_dst_bc128[tid.xy] = encode_bc7_best(pixels);
}

[numthreads(8, 8, 1)]
void CS_AstcDecodeRgba8(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }
    g_dst_bc128[tid.xy] = decode_astc_pixel(tid.x, tid.y);
}
)HLSL";

uint64_t fnv1a64_bytes(const void* data, size_t len) noexcept {
    uint64_t h = 14695981039346656037ULL;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

std::filesystem::path transcoder_dxbc_cache_path(const char* entry_point, uint64_t src_hash) noexcept {
    try {
        const auto root = default_shader_cache_dir(LUID{0u, 0L}, 0ULL).parent_path() / "transcoder_dxbc";
        char name[96];
        std::snprintf(name, sizeof(name), "%s_%016llx.dxbc", entry_point, static_cast<unsigned long long>(src_hash));
        return root / name;
    } catch (...) {
        return {};
    }
}

[[nodiscard]] std::expected<Microsoft::WRL::ComPtr<ID3D11ComputeShader>, std::string> compile_cs(
    ID3D11Device* device,
    const char* entry_point) {
    static std::mutex s_cache_mu;
    static std::unordered_map<std::string, std::vector<uint8_t>> s_dxbc_cache;

    const size_t src_len = std::strlen(kTranscodeHlslSource);
    const uint64_t src_hash = fnv1a64_bytes(kTranscodeHlslSource, src_len) ^
                              fnv1a64_bytes(entry_point, std::strlen(entry_point));
    const auto disk_path = transcoder_dxbc_cache_path(entry_point, src_hash);

    std::vector<uint8_t> cached_bytes;
    {
        std::lock_guard lock(s_cache_mu);
        if (auto it = s_dxbc_cache.find(entry_point); it != s_dxbc_cache.end()) {
            cached_bytes = it->second;
        }
    }

    // Attempt warm DXBC load from %LOCALAPPDATA%\QivPlayer\shader_cache\transcoder_dxbc\.
    if (cached_bytes.empty() && !disk_path.empty()) {
        auto disk_blob = read_file_bounded(disk_path, 4ULL * 1024ULL * 1024ULL);
        if (disk_blob.size() > 16u && std::memcmp(disk_blob.data(), "QDXB", 4u) == 0) {
            uint32_t stored_version = 0u;
            uint64_t stored_hash = 0ULL;
            std::memcpy(&stored_version, disk_blob.data() + 4u, sizeof(stored_version));
            std::memcpy(&stored_hash, disk_blob.data() + 8u, sizeof(stored_hash));
            const size_t payload_len = disk_blob.size() - 16u;
            if (stored_version == 1u &&
                stored_hash == fnv1a64_bytes(disk_blob.data() + 16u, payload_len)) {
                Microsoft::WRL::ComPtr<ID3D11ComputeShader> disk_shader;
                if (SUCCEEDED(device->CreateComputeShader(disk_blob.data() + 16u, payload_len, nullptr, &disk_shader)) &&
                    disk_shader) {
                    cached_bytes.assign(disk_blob.begin() + 16, disk_blob.end());
                    std::lock_guard lock(s_cache_mu);
                    s_dxbc_cache.emplace(entry_point, cached_bytes);
                    return disk_shader;
                }
            }
        }
    }

    if (cached_bytes.empty()) {
        Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
        Microsoft::WRL::ComPtr<ID3DBlob> errors;
        const UINT compile_flags =
            (std::strcmp(entry_point, "CS_AstcToBc7") == 0)
                ? D3DCOMPILE_OPTIMIZATION_LEVEL0
                : D3DCOMPILE_OPTIMIZATION_LEVEL1;
        const HRESULT hr = D3DCompile(
            kTranscodeHlslSource,
            src_len,
            "qiv_texture_transcoder.hlsl",
            nullptr,
            nullptr,
            entry_point,
            "cs_5_0",
            compile_flags,
            0u,
            &bytecode,
            &errors);
        if (FAILED(hr) || !bytecode) {
            std::string msg = std::string("D3DCompile(") + entry_point + ") failed";
            if (errors && errors->GetBufferPointer() != nullptr) {
                msg += ": ";
                msg.append(
                    static_cast<const char*>(errors->GetBufferPointer()),
                    errors->GetBufferSize());
            }
            return std::unexpected(std::move(msg));
        }
        const auto* ptr = static_cast<const uint8_t*>(bytecode->GetBufferPointer());
        cached_bytes.assign(ptr, ptr + bytecode->GetBufferSize());
        {
            std::lock_guard lock(s_cache_mu);
            s_dxbc_cache.emplace(entry_point, cached_bytes);
        }
        if (!disk_path.empty()) {
            std::vector<uint8_t> wrapped(16u + cached_bytes.size(), 0u);
            std::memcpy(wrapped.data(), "QDXB\x01\x00\x00\x00", 8u);
            const uint64_t payload_hash = fnv1a64_bytes(cached_bytes.data(), cached_bytes.size());
            std::memcpy(wrapped.data() + 8u, &payload_hash, sizeof(payload_hash));
            std::memcpy(wrapped.data() + 16u, cached_bytes.data(), cached_bytes.size());
            (void)write_file_atomic(disk_path, wrapped);
        }
    }

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
    const HRESULT create_hr = device->CreateComputeShader(
        cached_bytes.data(),
        cached_bytes.size(),
        nullptr,
        &shader);
    if (FAILED(create_hr) || !shader) {
        char buf[128];
        std::snprintf(
            buf,
            sizeof(buf),
            "CreateComputeShader(%s) failed (0x%08X)",
            entry_point,
            static_cast<unsigned>(create_hr));
        return std::unexpected(std::string(buf));
    }
    return shader;
}

[[nodiscard]] std::expected<CompressedTexPlan, std::string> build_compressed_plan(
    const FormatInfo& info,
    uint32_t width,
    uint32_t height,
    uint64_t payload_bytes,
    uint32_t gl_internalformat,
    uint32_t vk_format) {
    const uint64_t src_bx = (static_cast<uint64_t>(width) + info.block_w - 1ULL) / info.block_w;
    const uint64_t src_by = (static_cast<uint64_t>(height) + info.block_h - 1ULL) / info.block_h;
    const uint64_t src_blocks = src_bx * src_by;
    const uint64_t expected_src_bytes = src_blocks * static_cast<uint64_t>(info.block_bytes);
    if (expected_src_bytes == 0ULL ||
        expected_src_bytes > TextureTranscoder::kMaxCompressedPayloadBytes) {
        return std::unexpected("compressed texture payload exceeds safety limit");
    }
    if (payload_bytes < expected_src_bytes) {
        return std::unexpected("compressed texture payload truncated (payload_bytes < expected_src_bytes)");
    }

    const uint64_t dst_bx = (static_cast<uint64_t>(width) + 3ULL) / 4ULL;
    const uint64_t dst_by = (static_cast<uint64_t>(height) + 3ULL) / 4ULL;
    const uint32_t dst_bpb = bc_block_bytes(info.dst_format);
    const uint64_t dst_bc_bytes = dst_bx * dst_by * static_cast<uint64_t>(dst_bpb);
    const uint64_t rgba8_bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4ULL;

    CompressedTexPlan plan{};
    plan.src_format = info.src_format;
    plan.dst_bc_format = info.dst_format;
    plan.gl_internalformat = gl_internalformat;
    plan.dst_gl_format = bc_target_gl_format(info.dst_format);
    plan.vk_format = vk_format;
    plan.dst_vk_format = bc_target_vk_format(info.dst_format);
    plan.width = width;
    plan.height = height;
    plan.src_block_w = info.block_w;
    plan.src_block_h = info.block_h;
    plan.src_block_bytes = info.block_bytes;
    plan.src_blocks_x = static_cast<uint32_t>(src_bx);
    plan.src_blocks_y = static_cast<uint32_t>(src_by);
    plan.dst_blocks_x = static_cast<uint32_t>(dst_bx);
    plan.dst_blocks_y = static_cast<uint32_t>(dst_by);
    plan.dst_block_bytes = dst_bpb;
    plan.expected_src_bytes = expected_src_bytes;
    plan.dst_bc_bytes = dst_bc_bytes;
    plan.uncompressed_rgba8_bytes = rgba8_bytes;
    return plan;
}

} // namespace

DXGI_FORMAT bc_target_dxgi_format(BcTargetFormat fmt) noexcept {
    switch (fmt) {
        case BcTargetFormat::Bc1Unorm: return DXGI_FORMAT_BC1_UNORM;
        case BcTargetFormat::Bc1Srgb:  return DXGI_FORMAT_BC1_UNORM_SRGB;
        case BcTargetFormat::Bc3Unorm: return DXGI_FORMAT_BC3_UNORM;
        case BcTargetFormat::Bc3Srgb:  return DXGI_FORMAT_BC3_UNORM_SRGB;
        case BcTargetFormat::Bc4Unorm: return DXGI_FORMAT_BC4_UNORM;
        case BcTargetFormat::Bc4Snorm: return DXGI_FORMAT_BC4_SNORM;
        case BcTargetFormat::Bc5Unorm: return DXGI_FORMAT_BC5_UNORM;
        case BcTargetFormat::Bc5Snorm: return DXGI_FORMAT_BC5_SNORM;
        case BcTargetFormat::Bc7Unorm: return DXGI_FORMAT_BC7_UNORM;
        case BcTargetFormat::Bc7Srgb:  return DXGI_FORMAT_BC7_UNORM_SRGB;
    }
    return DXGI_FORMAT_BC7_UNORM;
}

uint32_t bc_target_gl_format(BcTargetFormat fmt) noexcept {
    switch (fmt) {
        case BcTargetFormat::Bc1Unorm: return kGlCompressedRgbS3tcDxt1Ext;
        case BcTargetFormat::Bc1Srgb:  return kGlCompressedSrgbS3tcDxt1Ext;
        case BcTargetFormat::Bc3Unorm: return kGlCompressedRgbaS3tcDxt5Ext;
        case BcTargetFormat::Bc3Srgb:  return kGlCompressedSrgbAlphaS3tcDxt5Ext;
        case BcTargetFormat::Bc4Unorm: return kGlCompressedRedRgtc1Ext;
        case BcTargetFormat::Bc4Snorm: return kGlCompressedSignedRedRgtc1Ext;
        case BcTargetFormat::Bc5Unorm: return kGlCompressedRedGreenRgtc2Ext;
        case BcTargetFormat::Bc5Snorm: return kGlCompressedSignedRedGreenRgtc2Ext;
        case BcTargetFormat::Bc7Unorm: return kGlCompressedRgbaBptcUnormExt;
        case BcTargetFormat::Bc7Srgb:  return kGlCompressedSrgbAlphaBptcUnormExt;
    }
    return kGlCompressedRgbaBptcUnormExt;
}

uint32_t bc_target_vk_format(BcTargetFormat fmt) noexcept {
    switch (fmt) {
        case BcTargetFormat::Bc1Unorm: return kVkFormatBc1RgbUnormBlock;
        case BcTargetFormat::Bc1Srgb:  return kVkFormatBc1RgbSrgbBlock;
        case BcTargetFormat::Bc3Unorm: return kVkFormatBc3UnormBlock;
        case BcTargetFormat::Bc3Srgb:  return kVkFormatBc3SrgbBlock;
        case BcTargetFormat::Bc4Unorm: return kVkFormatBc4UnormBlock;
        case BcTargetFormat::Bc4Snorm: return kVkFormatBc4SnormBlock;
        case BcTargetFormat::Bc5Unorm: return kVkFormatBc5UnormBlock;
        case BcTargetFormat::Bc5Snorm: return kVkFormatBc5SnormBlock;
        case BcTargetFormat::Bc7Unorm: return kVkFormatBc7UnormBlock;
        case BcTargetFormat::Bc7Srgb:  return kVkFormatBc7SrgbBlock;
    }
    return kVkFormatBc7UnormBlock;
}

uint32_t bc_block_bytes(BcTargetFormat fmt) noexcept {
    switch (fmt) {
        case BcTargetFormat::Bc1Unorm:
        case BcTargetFormat::Bc1Srgb:
        case BcTargetFormat::Bc4Unorm:
        case BcTargetFormat::Bc4Snorm:
            return 8u;
        case BcTargetFormat::Bc3Unorm:
        case BcTargetFormat::Bc3Srgb:
        case BcTargetFormat::Bc5Unorm:
        case BcTargetFormat::Bc5Snorm:
        case BcTargetFormat::Bc7Unorm:
        case BcTargetFormat::Bc7Srgb:
            return 16u;
    }
    return 16u;
}

bool is_transcodable_compressed_gl_format(uint32_t gl_internalformat) noexcept {
    FormatInfo info{};
    return lookup_compressed_format(gl_internalformat, info);
}

bool is_transcodable_compressed_vk_format(uint32_t vk_format) noexcept {
    FormatInfo info{};
    return lookup_compressed_vk_format(vk_format, info);
}

std::expected<CompressedTexPlan, std::string> validate_compressed_upload(
    uint32_t gl_internalformat,
    uint32_t width,
    uint32_t height,
    uint32_t image_size) {
    if (width == 0u || height == 0u ||
        width > TextureTranscoder::kMaxDimension ||
        height > TextureTranscoder::kMaxDimension) {
        return std::unexpected("compressed texture dimensions out of bounds (1..8192)");
    }

    FormatInfo info{};
    if (!lookup_compressed_format(gl_internalformat, info)) {
        return std::unexpected("unsupported compressed texture internalformat");
    }

    return build_compressed_plan(
        info, width, height, static_cast<uint64_t>(image_size), gl_internalformat, 0u);
}

std::expected<CompressedTexPlan, std::string> validate_compressed_vk_upload(
    uint32_t vk_format,
    uint32_t width,
    uint32_t height,
    uint64_t payload_bytes) {
    if (width == 0u || height == 0u ||
        width > TextureTranscoder::kMaxDimension ||
        height > TextureTranscoder::kMaxDimension) {
        return std::unexpected("compressed texture dimensions out of bounds (1..8192)");
    }

    FormatInfo info{};
    if (!lookup_compressed_vk_format(vk_format, info)) {
        return std::unexpected("unsupported compressed Vulkan VkFormat");
    }

    return build_compressed_plan(info, width, height, payload_bytes, 0u, vk_format);
}

std::expected<std::unique_ptr<TextureTranscoder>, std::string> TextureTranscoder::create(
    ID3D11Device* device) {
    if (device == nullptr) {
        return std::unexpected("TextureTranscoder::create: null ID3D11Device");
    }

    auto tc = std::unique_ptr<TextureTranscoder>(new TextureTranscoder());
    tc->device_ = device;

    auto s1 = compile_cs(device, "CS_Etc2ToBc1");
    if (!s1) {
        return std::unexpected(s1.error());
    }
    tc->cs_etc2_to_bc1_ = std::move(*s1);

    auto s2 = compile_cs(device, "CS_Etc2EacToBc3");
    if (!s2) {
        return std::unexpected(s2.error());
    }
    tc->cs_etc2_eac_to_bc3_ = std::move(*s2);

    // CS_AstcToBc7 is compiled lazily on first ASTC upload (and DXBC-cached process-wide)
    // to keep host startup latency and working set minimal when only ETC2/uncompressed textures run.

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(TranscodeParamsCB);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    const HRESULT hr = device->CreateBuffer(&cb_desc, nullptr, &tc->cbuffer_);
    if (FAILED(hr) || !tc->cbuffer_) {
        return std::unexpected("TextureTranscoder::create: failed to create constant buffer");
    }

    return tc;
}

std::expected<TextureTranscoder::TranscodeDispatchResult, std::string> TextureTranscoder::dispatch_compute_locked(
    ID3D11DeviceContext* ctx,
    const CompressedTexPlan& plan,
    const void* src_bytes,
    size_t src_len) {
    if (ctx == nullptr || src_bytes == nullptr) {
        return std::unexpected("TextureTranscoder: null context or source buffer");
    }
    if (plan.width == 0u || plan.height == 0u || plan.dst_blocks_x == 0u || plan.dst_blocks_y == 0u ||
        plan.expected_src_bytes == 0ULL || src_len < plan.expected_src_bytes) {
        return std::unexpected("TextureTranscoder: invalid plan or truncated source payload");
    }

    // Raw ByteAddressBuffer requires 4-byte multiple ByteWidth (all ETC2/ASTC block sizes are 8 or 16B).
    const UINT src_byte_width = static_cast<UINT>((plan.expected_src_bytes + 3ULL) & ~3ULL);
    D3D11_BUFFER_DESC src_desc{};
    src_desc.ByteWidth = src_byte_width;
    src_desc.Usage = D3D11_USAGE_IMMUTABLE;
    src_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    src_desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = src_bytes;

    Microsoft::WRL::ComPtr<ID3D11Buffer> src_buf;
    HRESULT hr = device_->CreateBuffer(&src_desc, &init_data, &src_buf);
    if (FAILED(hr) || !src_buf) {
        return std::unexpected("TextureTranscoder: failed to create source raw buffer");
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    srv_desc.BufferEx.FirstElement = 0u;
    srv_desc.BufferEx.NumElements = src_byte_width / 4u;
    srv_desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> src_srv;
    hr = device_->CreateShaderResourceView(src_buf.Get(), &srv_desc, &src_srv);
    if (FAILED(hr) || !src_srv) {
        return std::unexpected("TextureTranscoder: failed to create source raw SRV");
    }

    // Output UAV texture sized strictly in BC blocks (64-bit for BC1, 128-bit for BC3/BC7).
    // ZERO uncompressed RGBA8 VRAM is ever allocated!
    const bool is_64bit_bc = (plan.dst_block_bytes == 8u);
    D3D11_TEXTURE2D_DESC uav_desc{};
    uav_desc.Width = plan.dst_blocks_x;
    uav_desc.Height = plan.dst_blocks_y;
    uav_desc.MipLevels = 1u;
    uav_desc.ArraySize = 1u;
    uav_desc.Format = is_64bit_bc ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32B32A32_UINT;
    uav_desc.SampleDesc.Count = 1u;
    uav_desc.Usage = D3D11_USAGE_DEFAULT;
    uav_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> uav_tex;
    hr = device_->CreateTexture2D(&uav_desc, nullptr, &uav_tex);
    if (FAILED(hr) || !uav_tex) {
        return std::unexpected("TextureTranscoder: failed to create BC UAV texture");
    }

    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    hr = device_->CreateUnorderedAccessView(uav_tex.Get(), nullptr, &uav);
    if (FAILED(hr) || !uav) {
        return std::unexpected("TextureTranscoder: failed to create BC UAV");
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = ctx->Map(cbuffer_.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped);
    if (FAILED(hr) || mapped.pData == nullptr) {
        return std::unexpected("TextureTranscoder: failed to map constant buffer");
    }
    TranscodeParamsCB cb{};
    cb.width = plan.width;
    cb.height = plan.height;
    cb.src_block_w = plan.src_block_w;
    cb.src_block_h = plan.src_block_h;
    cb.src_blocks_x = plan.src_blocks_x;
    cb.src_blocks_y = plan.src_blocks_y;
    cb.dst_blocks_x = plan.dst_blocks_x;
    cb.dst_blocks_y = plan.dst_blocks_y;
    const bool is_punchthrough =
        plan.src_format == CompressedTexFormat::Etc2Rgb8PunchthroughAlpha1 ||
        plan.src_format == CompressedTexFormat::Etc2Srgb8PunchthroughAlpha1;
    const bool is_eac_snorm =
        plan.src_format == CompressedTexFormat::EacR11Snorm ||
        plan.src_format == CompressedTexFormat::EacRg11Snorm;
    cb.mode_flags = (is_punchthrough || is_eac_snorm) ? 1u : 0u;
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    ctx->Unmap(cbuffer_.Get(), 0u);

    ID3D11ComputeShader* shader = nullptr;
    switch (plan.dst_bc_format) {
        case BcTargetFormat::Bc1Unorm:
        case BcTargetFormat::Bc1Srgb:
            shader = cs_etc2_to_bc1_.Get();
            break;
        case BcTargetFormat::Bc3Unorm:
        case BcTargetFormat::Bc3Srgb:
            shader = cs_etc2_eac_to_bc3_.Get();
            break;
        case BcTargetFormat::Bc4Unorm:
        case BcTargetFormat::Bc4Snorm:
            if (!cs_eac_to_bc4_) {
                auto compiled = compile_cs(device_.Get(), "CS_EacToBc4");
                if (!compiled) {
                    return std::unexpected(compiled.error());
                }
                cs_eac_to_bc4_ = std::move(*compiled);
            }
            shader = cs_eac_to_bc4_.Get();
            break;
        case BcTargetFormat::Bc5Unorm:
        case BcTargetFormat::Bc5Snorm:
            if (!cs_eac_to_bc5_) {
                auto compiled = compile_cs(device_.Get(), "CS_EacToBc5");
                if (!compiled) {
                    return std::unexpected(compiled.error());
                }
                cs_eac_to_bc5_ = std::move(*compiled);
            }
            shader = cs_eac_to_bc5_.Get();
            break;
        case BcTargetFormat::Bc7Unorm:
        case BcTargetFormat::Bc7Srgb:
            if (!cs_astc_to_bc7_) {
                auto compiled = compile_cs(device_.Get(), "CS_AstcToBc7");
                if (!compiled) {
                    return std::unexpected(compiled.error());
                }
                cs_astc_to_bc7_ = std::move(*compiled);
            }
            shader = cs_astc_to_bc7_.Get();
            break;
    }

    ID3D11Buffer* cb_ptr = cbuffer_.Get();
    ID3D11ShaderResourceView* srv_ptr = src_srv.Get();
    ID3D11UnorderedAccessView* uav_ptr = uav.Get();
    ctx->CSSetShader(shader, nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &cb_ptr);
    ctx->CSSetShaderResources(0u, 1u, &srv_ptr);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav_ptr, nullptr);

    const UINT groups_x = (plan.dst_blocks_x + 7u) / 8u;
    const UINT groups_y = (plan.dst_blocks_y + 7u) / 8u;
    ctx->Dispatch(groups_x, groups_y, 1u);

    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11UnorderedAccessView* null_uav = nullptr;
    ID3D11Buffer* null_cb = nullptr;
    ctx->CSSetShaderResources(0u, 1u, &null_srv);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    ctx->CSSetConstantBuffers(0u, 1u, &null_cb);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    const uint64_t saved =
        (plan.uncompressed_rgba8_bytes > plan.dst_bc_bytes)
            ? (plan.uncompressed_rgba8_bytes - plan.dst_bc_bytes)
            : 0ULL;

    TranscodeDispatchResult out{};
    out.uav_tex = std::move(uav_tex);
    out.dst_blocks_x = plan.dst_blocks_x;
    out.dst_blocks_y = plan.dst_blocks_y;
    out.dst_block_bytes = plan.dst_block_bytes;
    out.vram_saved_bytes = saved;
    return out;
}

std::expected<TranscodedTexture, std::string> TextureTranscoder::transcode(
    ID3D11DeviceContext* ctx,
    const CompressedTexPlan& plan,
    const void* src_bytes,
    size_t src_len) {
    std::lock_guard lock(mutex_);
    auto dispatched = dispatch_compute_locked(ctx, plan, src_bytes, src_len);
    if (!dispatched) {
        return std::unexpected(dispatched.error());
    }

    const DXGI_FORMAT dst_dxgi = bc_target_dxgi_format(plan.dst_bc_format);
    const uint32_t aligned_w = plan.dst_blocks_x * 4u;
    const uint32_t aligned_h = plan.dst_blocks_y * 4u;

    D3D11_TEXTURE2D_DESC dst_desc{};
    dst_desc.Width = aligned_w;
    dst_desc.Height = aligned_h;
    dst_desc.MipLevels = 1u;
    dst_desc.ArraySize = 1u;
    dst_desc.Format = dst_dxgi;
    dst_desc.SampleDesc.Count = 1u;
    dst_desc.Usage = D3D11_USAGE_DEFAULT;
    dst_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
    const HRESULT hr = device_->CreateTexture2D(&dst_desc, nullptr, &dst_tex);
    if (FAILED(hr) || !dst_tex) {
        return std::unexpected("TextureTranscoder::transcode: failed to create destination BC texture");
    }

    // GPU-to-GPU block copy from R32G32_UINT / R32G32B32A32_UINT UAV directly into BC1/BC3/BC7 texture.
    D3D11_BOX src_box{0u, 0u, 0u, dispatched->dst_blocks_x, dispatched->dst_blocks_y, 1u};
    ctx->CopySubresourceRegion(dst_tex.Get(), 0u, 0u, 0u, 0u, dispatched->uav_tex.Get(), 0u, &src_box);

    transcoded_count_.fetch_add(1ULL, std::memory_order_relaxed);
    vram_saved_bytes_.fetch_add(dispatched->vram_saved_bytes, std::memory_order_relaxed);

    TranscodedTexture result{};
    result.texture = std::move(dst_tex);
    result.format = plan.dst_bc_format;
    result.dxgi_format = dst_dxgi;
    result.width = plan.width;
    result.height = plan.height;
    result.aligned_width = aligned_w;
    result.aligned_height = aligned_h;
    result.bc_bytes = plan.dst_bc_bytes;
    result.vram_saved_bytes = dispatched->vram_saved_bytes;
    return result;
}

std::expected<std::vector<uint8_t>, std::string> TextureTranscoder::transcode_to_bc_bytes(
    ID3D11DeviceContext* ctx,
    const CompressedTexPlan& plan,
    const void* src_bytes,
    size_t src_len) {
    std::lock_guard lock(mutex_);
    auto dispatched = dispatch_compute_locked(ctx, plan, src_bytes, src_len);
    if (!dispatched) {
        return std::unexpected(dispatched.error());
    }

    D3D11_TEXTURE2D_DESC stg_desc{};
    dispatched->uav_tex->GetDesc(&stg_desc);
    stg_desc.Usage = D3D11_USAGE_STAGING;
    stg_desc.BindFlags = 0u;
    stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    HRESULT hr = device_->CreateTexture2D(&stg_desc, nullptr, &staging);
    if (FAILED(hr) || !staging) {
        return std::unexpected("TextureTranscoder::transcode_to_bc_bytes: staging allocation failed");
    }

    ctx->CopyResource(staging.Get(), dispatched->uav_tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped);
    if (FAILED(hr) || mapped.pData == nullptr) {
        return std::unexpected("TextureTranscoder::transcode_to_bc_bytes: staging map failed");
    }

    const size_t row_bytes =
        static_cast<size_t>(dispatched->dst_blocks_x) * static_cast<size_t>(dispatched->dst_block_bytes);
    std::vector<uint8_t> out(row_bytes * static_cast<size_t>(dispatched->dst_blocks_y));
    const auto* src_ptr = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t row = 0u; row < dispatched->dst_blocks_y; ++row) {
        std::memcpy(
            out.data() + static_cast<size_t>(row) * row_bytes,
            src_ptr + static_cast<size_t>(row) * mapped.RowPitch,
            row_bytes);
    }
    ctx->Unmap(staging.Get(), 0u);

    transcoded_count_.fetch_add(1ULL, std::memory_order_relaxed);
    vram_saved_bytes_.fetch_add(dispatched->vram_saved_bytes, std::memory_order_relaxed);
    return out;
}

std::expected<std::vector<uint8_t>, std::string> TextureTranscoder::decode_astc_to_rgba8_for_test(
    ID3D11DeviceContext* ctx,
    const CompressedTexPlan& plan,
    const void* src_bytes,
    size_t src_len) {
    std::lock_guard lock(mutex_);
    if (ctx == nullptr || src_bytes == nullptr) {
        return std::unexpected("decode_astc_to_rgba8_for_test: null context or source buffer");
    }
    if (plan.dst_bc_format != BcTargetFormat::Bc7Unorm && plan.dst_bc_format != BcTargetFormat::Bc7Srgb) {
        return std::unexpected("decode_astc_to_rgba8_for_test: plan must be an ASTC format");
    }
    if (plan.width == 0u || plan.height == 0u || plan.expected_src_bytes == 0ULL ||
        src_len < plan.expected_src_bytes) {
        return std::unexpected("decode_astc_to_rgba8_for_test: invalid plan or truncated payload");
    }

    if (!cs_astc_decode_rgba8_) {
        auto compiled = compile_cs(device_.Get(), "CS_AstcDecodeRgba8");
        if (!compiled) {
            return std::unexpected(compiled.error());
        }
        cs_astc_decode_rgba8_ = std::move(*compiled);
    }

    const UINT src_byte_width = static_cast<UINT>((plan.expected_src_bytes + 3ULL) & ~3ULL);
    D3D11_BUFFER_DESC src_desc{};
    src_desc.ByteWidth = src_byte_width;
    src_desc.Usage = D3D11_USAGE_IMMUTABLE;
    src_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    src_desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = src_bytes;

    Microsoft::WRL::ComPtr<ID3D11Buffer> src_buf;
    HRESULT hr = device_->CreateBuffer(&src_desc, &init_data, &src_buf);
    if (FAILED(hr) || !src_buf) {
        return std::unexpected("decode_astc_to_rgba8_for_test: failed to create source buffer");
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    srv_desc.BufferEx.FirstElement = 0u;
    srv_desc.BufferEx.NumElements = src_byte_width / 4u;
    srv_desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> src_srv;
    hr = device_->CreateShaderResourceView(src_buf.Get(), &srv_desc, &src_srv);
    if (FAILED(hr) || !src_srv) {
        return std::unexpected("decode_astc_to_rgba8_for_test: failed to create source SRV");
    }

    D3D11_TEXTURE2D_DESC uav_desc{};
    uav_desc.Width = plan.width;
    uav_desc.Height = plan.height;
    uav_desc.MipLevels = 1u;
    uav_desc.ArraySize = 1u;
    uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    uav_desc.SampleDesc.Count = 1u;
    uav_desc.Usage = D3D11_USAGE_DEFAULT;
    uav_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> uav_tex;
    hr = device_->CreateTexture2D(&uav_desc, nullptr, &uav_tex);
    if (FAILED(hr) || !uav_tex) {
        return std::unexpected("decode_astc_to_rgba8_for_test: failed to create test RGBA8_UINT UAV texture");
    }

    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    hr = device_->CreateUnorderedAccessView(uav_tex.Get(), nullptr, &uav);
    if (FAILED(hr) || !uav) {
        return std::unexpected("decode_astc_to_rgba8_for_test: failed to create test UAV");
    }

    D3D11_MAPPED_SUBRESOURCE cb_mapped{};
    hr = ctx->Map(cbuffer_.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &cb_mapped);
    if (FAILED(hr) || cb_mapped.pData == nullptr) {
        return std::unexpected("decode_astc_to_rgba8_for_test: failed to map constant buffer");
    }
    TranscodeParamsCB cb{};
    cb.width = plan.width;
    cb.height = plan.height;
    cb.src_block_w = plan.src_block_w;
    cb.src_block_h = plan.src_block_h;
    cb.src_blocks_x = plan.src_blocks_x;
    cb.src_blocks_y = plan.src_blocks_y;
    cb.dst_blocks_x = plan.dst_blocks_x;
    cb.dst_blocks_y = plan.dst_blocks_y;
    std::memcpy(cb_mapped.pData, &cb, sizeof(cb));
    ctx->Unmap(cbuffer_.Get(), 0u);

    ID3D11Buffer* cb_ptr = cbuffer_.Get();
    ID3D11ShaderResourceView* srv_ptr = src_srv.Get();
    ID3D11UnorderedAccessView* uav_ptr = uav.Get();
    ctx->CSSetShader(cs_astc_decode_rgba8_.Get(), nullptr, 0u);
    ctx->CSSetConstantBuffers(0u, 1u, &cb_ptr);
    ctx->CSSetShaderResources(0u, 1u, &srv_ptr);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav_ptr, nullptr);
    ctx->Dispatch((plan.width + 7u) / 8u, (plan.height + 7u) / 8u, 1u);

    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11UnorderedAccessView* null_uav = nullptr;
    ID3D11Buffer* null_cb = nullptr;
    ctx->CSSetShaderResources(0u, 1u, &null_srv);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    ctx->CSSetConstantBuffers(0u, 1u, &null_cb);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    D3D11_TEXTURE2D_DESC stg_desc = uav_desc;
    stg_desc.Usage = D3D11_USAGE_STAGING;
    stg_desc.BindFlags = 0u;
    stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    hr = device_->CreateTexture2D(&stg_desc, nullptr, &staging);
    if (FAILED(hr) || !staging) {
        return std::unexpected("decode_astc_to_rgba8_for_test: staging allocation failed");
    }

    ctx->CopyResource(staging.Get(), uav_tex.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped);
    if (FAILED(hr) || mapped.pData == nullptr) {
        return std::unexpected("decode_astc_to_rgba8_for_test: staging map failed");
    }

    const size_t row_bytes = static_cast<size_t>(plan.width) * 4u;
    std::vector<uint8_t> out(row_bytes * static_cast<size_t>(plan.height));
    const auto* src_ptr = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0u; y < plan.height; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * row_bytes,
            src_ptr + static_cast<size_t>(y) * mapped.RowPitch,
            row_bytes);
    }
    ctx->Unmap(staging.Get(), 0u);
    return out;
}

} // namespace qiv::gfx

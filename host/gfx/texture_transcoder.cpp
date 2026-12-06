// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/texture_transcoder.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>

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
constexpr uint32_t kGlCompressedRgbaBptcUnormExt = 0x8E8Cu;
constexpr uint32_t kGlCompressedSrgbAlphaBptcUnormExt = 0x8E8Du;

struct FormatInfo {
    CompressedTexFormat src_format;
    BcTargetFormat dst_format;
    uint32_t block_w;
    uint32_t block_h;
    uint32_t block_bytes;
};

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
    uint32_t mode_flags; // bit 0: punchthrough alpha1 (vs full EAC alpha)
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};

static_assert(sizeof(TranscodeParamsCB) == 48u);

// HLSL cs_5_0 compute shader library implementing in-register ETC2/EAC/ASTC decoding
// and direct BC1/BC3/BC7 Mode 6 block encoding (zero RGBA8 VRAM allocation).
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

static const uint kBc7Weights4[16] = {
    0u, 4u, 9u, 13u, 17u, 21u, 26u, 30u,
    34u, 38u, 43u, 47u, 51u, 55u, 60u, 64u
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
    if (word_idx == 0u) blk.x |= lo;
    else if (word_idx == 1u) blk.y |= lo;
    else if (word_idx == 2u) blk.z |= lo;
    else blk.w |= lo;
    if (bit_off + bit_count > 32u) {
        uint hi = v >> (32u - bit_off);
        uint next_idx = word_idx + 1u;
        if (next_idx == 1u) blk.y |= hi;
        else if (next_idx == 2u) blk.z |= hi;
        else if (next_idx == 3u) blk.w |= hi;
    }
}

uint4 encode_bc7_mode6(uint4 pixels[16]) {
    uint4 cmin = uint4(255u, 255u, 255u, 255u);
    uint4 cmax = uint4(0u, 0u, 0u, 0u);
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        cmin = min(cmin, pixels[i]);
        cmax = max(cmax, pixels[i]);
    }

    uint4 ep0 = cmin >> 1u;
    uint4 ep1 = cmax >> 1u;
    uint p0 = (cmin.r & 1u);
    uint p1 = (cmax.r & 1u);

    // For constant blocks, pick best p0/p1 pair by majority LSB across channels.
    if (all(cmin == cmax)) {
        uint lsb_sum = (cmin.r & 1u) + (cmin.g & 1u) + (cmin.b & 1u) + (cmin.a & 1u);
        p0 = (lsb_sum >= 2u) ? 1u : 0u;
        p1 = p0;
    }

    uint4 e0 = (ep0 << 1u) | p0;
    uint4 e1 = (ep1 << 1u) | p1;

    uint idx[16];
    [unroll]
    for (uint i = 0u; i < 16u; ++i) {
        float4 c = float4(pixels[i]);
        uint best = 0u;
        float best_d = 1e30;
        [unroll]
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
    }

    // BC7 Mode 6 anchor bit rule: pixel 0 MSB must be 0 (idx[0] <= 7).
    if (idx[0] >= 8u) {
        uint4 tep = ep0; ep0 = ep1; ep1 = tep;
        uint tp = p0; p0 = p1; p1 = tp;
        [unroll]
        for (uint i = 0u; i < 16u; ++i) {
            idx[i] = 15u - idx[i];
        }
    }

    uint4 out_blk = uint4(0u, 0u, 0u, 0u);
    pack_bits_128(out_blk, 0u,  7u, 0x40u); // Mode 6 header
    pack_bits_128(out_blk, 7u,  7u, ep0.r);
    pack_bits_128(out_blk, 14u, 7u, ep1.r);
    pack_bits_128(out_blk, 21u, 7u, ep0.g);
    pack_bits_128(out_blk, 28u, 7u, ep1.g);
    pack_bits_128(out_blk, 35u, 7u, ep0.b);
    pack_bits_128(out_blk, 42u, 7u, ep1.b);
    pack_bits_128(out_blk, 49u, 7u, ep0.a);
    pack_bits_128(out_blk, 56u, 7u, ep1.a);
    pack_bits_128(out_blk, 63u, 1u, p0);
    pack_bits_128(out_blk, 64u, 1u, p1);
    pack_bits_128(out_blk, 65u, 3u, idx[0] & 7u);
    [unroll]
    for (uint i = 1u; i < 16u; ++i) {
        pack_bits_128(out_blk, 68u + (i - 1u) * 4u, 4u, idx[i] & 15u);
    }
    return out_blk;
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

uint4 decode_astc_pixel(uint px, uint py) {
    uint cx = min(px, g_width - 1u);
    uint cy = min(py, g_height - 1u);
    uint bx = cx / g_src_block_w;
    uint by = cy / g_src_block_h;
    uint lx = cx - bx * g_src_block_w;
    uint ly = cy - by * g_src_block_h;
    uint blk_off = (by * g_src_blocks_x + bx) * 16u;
    uint4 blk = g_src.Load4(blk_off);

    // ASTC 2D Void-Extent block (bits [8:0] == 0x1FC)
    if ((blk.x & 0x1FFu) == 0x1FCu) {
        uint r = (blk.z >> 8u) & 0xFFu;
        uint g = (blk.z >> 24u) & 0xFFu;
        uint b = (blk.w >> 8u) & 0xFFu;
        uint a = (blk.w >> 24u) & 0xFFu;
        return uint4(r, g, b, a);
    }

    // General ASTC LDR 2D single-partition endpoint/weight fallback approximation
    // Extracts CEM (bits [16:13]) and unquantizes direct 8-bit LDR endpoint bytes
    // when block uses standard 1-partition LDR RGB/RGBA direct encoding.
    uint part_cnt = ((blk.x >> 11u) & 3u) + 1u;
    uint bit_off = (part_cnt == 1u) ? 13u : 23u;
    uint cem = read_bits_128(blk, bit_off, 4u);
    uint ep_off = bit_off + 4u;

    uint4 e0 = uint4(0u, 0u, 0u, 255u);
    uint4 e1 = uint4(255u, 255u, 255u, 255u);
    if (cem == 0u) {
        uint l0 = read_bits_128(blk, ep_off, 8u);
        uint l1 = read_bits_128(blk, ep_off + 8u, 8u);
        e0 = uint4(l0, l0, l0, 255u);
        e1 = uint4(l1, l1, l1, 255u);
    } else if (cem == 8u) {
        e0 = uint4(read_bits_128(blk, ep_off, 8u),
                   read_bits_128(blk, ep_off + 16u, 8u),
                   read_bits_128(blk, ep_off + 32u, 8u),
                   255u);
        e1 = uint4(read_bits_128(blk, ep_off + 8u, 8u),
                   read_bits_128(blk, ep_off + 24u, 8u),
                   read_bits_128(blk, ep_off + 40u, 8u),
                   255u);
    } else if (cem == 12u) {
        e0 = uint4(read_bits_128(blk, ep_off, 8u),
                   read_bits_128(blk, ep_off + 16u, 8u),
                   read_bits_128(blk, ep_off + 32u, 8u),
                   read_bits_128(blk, ep_off + 48u, 8u));
        e1 = uint4(read_bits_128(blk, ep_off + 8u, 8u),
                   read_bits_128(blk, ep_off + 24u, 8u),
                   read_bits_128(blk, ep_off + 40u, 8u),
                   read_bits_128(blk, ep_off + 56u, 8u));
    } else {
        e0 = uint4(read_bits_128(blk, ep_off, 8u),
                   read_bits_128(blk, ep_off + 8u, 8u),
                   read_bits_128(blk, ep_off + 16u, 8u),
                   255u);
        e1 = uint4(read_bits_128(blk, ep_off + 24u, 8u),
                   read_bits_128(blk, ep_off + 32u, 8u),
                   read_bits_128(blk, ep_off + 40u, 8u),
                   255u);
    }

    // Read reversed weight bits from the MSB end of the 128-bit ASTC block.
    uint texel_idx = ly * g_src_block_w + lx;
    uint w_bit = (texel_idx * 2u) & 31u;
    uint rev = reversebits(blk.w);
    uint w2 = (rev >> w_bit) & 3u;
    uint w64 = (w2 * 64u) / 3u;
    return ((64u - w64) * e0 + w64 * e1 + 32u) >> 6u;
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

[numthreads(8, 8, 1)]
void CS_AstcToBc7(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_dst_blocks_x || tid.y >= g_dst_blocks_y) {
        return;
    }
    uint base_x = tid.x * 4u;
    uint base_y = tid.y * 4u;
    uint4 pixels[16];
    [unroll]
    for (uint y = 0u; y < 4u; ++y) {
        [unroll]
        for (uint x = 0u; x < 4u; ++x) {
            pixels[y * 4u + x] = decode_astc_pixel(base_x + x, base_y + y);
        }
    }
    g_dst_bc128[tid.xy] = encode_bc7_mode6(pixels);
}
)HLSL";

[[nodiscard]] std::expected<Microsoft::WRL::ComPtr<ID3D11ComputeShader>, std::string> compile_cs(
    ID3D11Device* device,
    const char* entry_point) {
    Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const HRESULT hr = D3DCompile(
        kTranscodeHlslSource,
        std::strlen(kTranscodeHlslSource),
        "qiv_texture_transcoder.hlsl",
        nullptr,
        nullptr,
        entry_point,
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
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

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
    const HRESULT create_hr = device->CreateComputeShader(
        bytecode->GetBufferPointer(),
        bytecode->GetBufferSize(),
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

} // namespace

DXGI_FORMAT bc_target_dxgi_format(BcTargetFormat fmt) noexcept {
    switch (fmt) {
        case BcTargetFormat::Bc1Unorm: return DXGI_FORMAT_BC1_UNORM;
        case BcTargetFormat::Bc1Srgb:  return DXGI_FORMAT_BC1_UNORM_SRGB;
        case BcTargetFormat::Bc3Unorm: return DXGI_FORMAT_BC3_UNORM;
        case BcTargetFormat::Bc3Srgb:  return DXGI_FORMAT_BC3_UNORM_SRGB;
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
        case BcTargetFormat::Bc7Unorm: return kGlCompressedRgbaBptcUnormExt;
        case BcTargetFormat::Bc7Srgb:  return kGlCompressedSrgbAlphaBptcUnormExt;
    }
    return kGlCompressedRgbaBptcUnormExt;
}

uint32_t bc_block_bytes(BcTargetFormat fmt) noexcept {
    switch (fmt) {
        case BcTargetFormat::Bc1Unorm:
        case BcTargetFormat::Bc1Srgb:
            return 8u;
        case BcTargetFormat::Bc3Unorm:
        case BcTargetFormat::Bc3Srgb:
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

    const uint64_t src_bx = (static_cast<uint64_t>(width) + info.block_w - 1ULL) / info.block_w;
    const uint64_t src_by = (static_cast<uint64_t>(height) + info.block_h - 1ULL) / info.block_h;
    const uint64_t src_blocks = src_bx * src_by;
    const uint64_t expected_src_bytes = src_blocks * static_cast<uint64_t>(info.block_bytes);
    if (expected_src_bytes == 0ULL ||
        expected_src_bytes > TextureTranscoder::kMaxCompressedPayloadBytes) {
        return std::unexpected("compressed texture payload exceeds safety limit");
    }
    if (static_cast<uint64_t>(image_size) < expected_src_bytes) {
        return std::unexpected("compressed texture payload truncated (image_size < expected_src_bytes)");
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

    auto s3 = compile_cs(device, "CS_AstcToBc7");
    if (!s3) {
        return std::unexpected(s3.error());
    }
    tc->cs_astc_to_bc7_ = std::move(*s3);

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
    cb.mode_flags =
        (plan.src_format == CompressedTexFormat::Etc2Rgb8PunchthroughAlpha1 ||
         plan.src_format == CompressedTexFormat::Etc2Srgb8PunchthroughAlpha1)
            ? 1u
            : 0u;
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
        case BcTargetFormat::Bc7Unorm:
        case BcTargetFormat::Bc7Srgb:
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

} // namespace qiv::gfx

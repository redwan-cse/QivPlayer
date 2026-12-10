// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "gfx/texture_transcoder.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

#include <d3d11.h>
#include <d3dcompiler.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

// Build a valid ETC2 RGB8 individual-mode 4x4 solid-color block (8 bytes, big-endian).
std::array<uint8_t, 8> make_etc2_rgb_solid_block(uint8_t r8, uint8_t g8, uint8_t b8) noexcept {
    // Individual mode (diff=0, flip=0): R1/R2 = 4-bit top nibble, G1/G2, B1/B2, modifier table 0 (+2,+8,-2,-8)
    const uint8_t r4 = static_cast<uint8_t>(r8 >> 4);
    const uint8_t g4 = static_cast<uint8_t>(g8 >> 4);
    const uint8_t b4 = static_cast<uint8_t>(b8 >> 4);
    std::array<uint8_t, 8> blk{};
    blk[0] = static_cast<uint8_t>((r4 << 4) | r4);
    blk[1] = static_cast<uint8_t>((g4 << 4) | g4);
    blk[2] = static_cast<uint8_t>((b4 << 4) | b4);
    blk[3] = 0x00u; // cw1=0, cw2=0, diff=0, flip=0
    // All pixel indices = 0 (+2 modifier -> within +/-2 of quantized color -> >40 dB PSNR)
    blk[4] = 0x00u;
    blk[5] = 0x00u;
    blk[6] = 0x00u;
    blk[7] = 0x00u;
    return blk;
}

// Build a valid ETC2 RGBA8 EAC 4x4 solid-color block (16 bytes: 8B EAC alpha + 8B ETC2 RGB).
std::array<uint8_t, 16> make_etc2_rgba_solid_block(uint8_t r8, uint8_t g8, uint8_t b8, uint8_t a8) noexcept {
    std::array<uint8_t, 16> blk{};
    // EAC alpha: byte0 = base_codeword, byte1 = (multiplier=0 << 4) | table=0 -> constant base alpha!
    blk[0] = a8;
    blk[1] = 0x00u;
    const auto rgb = make_etc2_rgb_solid_block(r8, g8, b8);
    std::memcpy(blk.data() + 8u, rgb.data(), 8u);
    return blk;
}

// Build a valid ASTC LDR 2D void-extent constant-color block (16 bytes, little-endian).
std::array<uint8_t, 16> make_astc_void_extent_block(uint8_t r8, uint8_t g8, uint8_t b8, uint8_t a8) noexcept {
    std::array<uint8_t, 16> blk{};
    // Void-extent header: bits [8:0] = 0b111111100 (0x1FC), bit 9 = 0 (2D LDR), bits [11:10] = 0b11
    blk[0] = 0xFCu;
    blk[1] = 0xFDu;
    // Unused coord fields set to 0xFF (all-1s canonical void-extent)
    for (size_t i = 2u; i < 8u; ++i) {
        blk[i] = 0xFFu;
    }
    auto u8_to_u16 = [](uint8_t v) noexcept -> uint16_t {
        return static_cast<uint16_t>((static_cast<uint16_t>(v) << 8) | v);
    };
    const uint16_t r16 = u8_to_u16(r8);
    const uint16_t g16 = u8_to_u16(g8);
    const uint16_t b16 = u8_to_u16(b8);
    const uint16_t a16 = u8_to_u16(a8);
    blk[8]  = static_cast<uint8_t>(r16 & 0xFFu); blk[9]  = static_cast<uint8_t>(r16 >> 8);
    blk[10] = static_cast<uint8_t>(g16 & 0xFFu); blk[11] = static_cast<uint8_t>(g16 >> 8);
    blk[12] = static_cast<uint8_t>(b16 & 0xFFu); blk[13] = static_cast<uint8_t>(b16 >> 8);
    blk[14] = static_cast<uint8_t>(a16 & 0xFFu); blk[15] = static_cast<uint8_t>(a16 >> 8);
    return blk;
}

std::vector<uint8_t> sample_compressed_texture_rgba(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* bc_tex,
    uint32_t w,
    uint32_t h) {
    static constexpr const char* kReadbackCs = R"(
Texture2D<float4> g_in : register(t0);
RWTexture2D<unorm float4> g_out : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint w, h;
    g_out.GetDimensions(w, h);
    if (tid.x < w && tid.y < h) {
        g_out[tid.xy] = g_in.Load(int3(tid.xy, 0));
    }
}
)";
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    REQUIRE(SUCCEEDED(D3DCompile(
        kReadbackCs, std::strlen(kReadbackCs), "bc_readback.hlsl", nullptr, nullptr,
        "main", "cs_5_0", 0u, 0u, &blob, nullptr)));
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs;
    REQUIRE(SUCCEEDED(device->CreateComputeShader(
        blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs)));

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    REQUIRE(SUCCEEDED(device->CreateShaderResourceView(bc_tex, nullptr, &srv)));

    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = w;
    rt_desc.Height = h;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rt;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&rt_desc, nullptr, &rt)));
    REQUIRE(SUCCEEDED(device->CreateUnorderedAccessView(rt.Get(), nullptr, &uav)));

    ID3D11ShaderResourceView* srv_ptr = srv.Get();
    ID3D11UnorderedAccessView* uav_ptr = uav.Get();
    ctx->CSSetShader(cs.Get(), nullptr, 0u);
    ctx->CSSetShaderResources(0u, 1u, &srv_ptr);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav_ptr, nullptr);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11UnorderedAccessView* null_uav = nullptr;
    ctx->CSSetShaderResources(0u, 1u, &null_srv);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    D3D11_TEXTURE2D_DESC sd = rt_desc;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &stg)));
    ctx->CopyResource(stg.Get(), rt.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    REQUIRE(SUCCEEDED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)));
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4u);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0u; y < h; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * w * 4u, src + static_cast<size_t>(y) * mapped.RowPitch, static_cast<size_t>(w) * 4u);
    }
    ctx->Unmap(stg.Get(), 0u);
    return out;
}

std::vector<float> sample_compressed_texture_float(
    ID3D11Device* device,
    ID3D11DeviceContext* ctx,
    ID3D11Texture2D* bc_tex,
    uint32_t w,
    uint32_t h) {
    static constexpr const char* kReadbackFloatCs = R"(
Texture2D<float4> g_in : register(t0);
RWTexture2D<float4> g_out : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint w, h;
    g_out.GetDimensions(w, h);
    if (tid.x < w && tid.y < h) {
        g_out[tid.xy] = g_in.Load(int3(tid.xy, 0));
    }
}
)";
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    REQUIRE(SUCCEEDED(D3DCompile(
        kReadbackFloatCs, std::strlen(kReadbackFloatCs), "bc_readback_float.hlsl", nullptr, nullptr,
        "main", "cs_5_0", 0u, 0u, &blob, nullptr)));
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs;
    REQUIRE(SUCCEEDED(device->CreateComputeShader(
        blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs)));

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    REQUIRE(SUCCEEDED(device->CreateShaderResourceView(bc_tex, nullptr, &srv)));

    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = w;
    rt_desc.Height = h;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rt;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&rt_desc, nullptr, &rt)));
    REQUIRE(SUCCEEDED(device->CreateUnorderedAccessView(rt.Get(), nullptr, &uav)));

    ID3D11ShaderResourceView* srv_ptr = srv.Get();
    ID3D11UnorderedAccessView* uav_ptr = uav.Get();
    ctx->CSSetShader(cs.Get(), nullptr, 0u);
    ctx->CSSetShaderResources(0u, 1u, &srv_ptr);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &uav_ptr, nullptr);
    ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11UnorderedAccessView* null_uav = nullptr;
    ctx->CSSetShaderResources(0u, 1u, &null_srv);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
    ctx->CSSetShader(nullptr, nullptr, 0u);

    D3D11_TEXTURE2D_DESC sd = rt_desc;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0u;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stg;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &stg)));
    ctx->CopyResource(stg.Get(), rt.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    REQUIRE(SUCCEEDED(ctx->Map(stg.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)));
    std::vector<float> out(static_cast<size_t>(w) * h * 4u);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0u; y < h; ++y) {
        std::memcpy(
            out.data() + static_cast<size_t>(y) * w * 4u,
            src + static_cast<size_t>(y) * mapped.RowPitch,
            static_cast<size_t>(w) * 4u * sizeof(float));
    }
    ctx->Unmap(stg.Get(), 0u);
    return out;
}

std::array<uint8_t, 8> make_eac_r11_block(
    uint8_t base_byte,
    uint8_t multiplier,
    uint8_t table_idx,
    const std::array<uint8_t, 16>& row_major_indices) noexcept {
    uint64_t word = (static_cast<uint64_t>(base_byte) << 56u) |
                    (static_cast<uint64_t>(multiplier & 0xFu) << 52u) |
                    (static_cast<uint64_t>(table_idx & 0xFu) << 48u);
    for (uint32_t y = 0u; y < 4u; ++y) {
        for (uint32_t x = 0u; x < 4u; ++x) {
            const uint32_t idx = row_major_indices[y * 4u + x] & 7u;
            const uint32_t p = x * 4u + y;
            word |= static_cast<uint64_t>(idx) << (45u - p * 3u);
        }
    }
    std::array<uint8_t, 8> blk{};
    for (size_t i = 0u; i < 8u; ++i) {
        blk[i] = static_cast<uint8_t>((word >> (56u - i * 8u)) & 0xFFu);
    }
    return blk;
}

std::array<float, 16> decode_eac_r11_ref(
    const std::array<uint8_t, 8>& blk,
    bool is_signed) noexcept {
    static constexpr int kEacMod[16][8] = {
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
        { -3, -5,  -7,  -9, 2, 4, 6,  8 },
    };
    uint64_t word = 0ULL;
    for (size_t i = 0u; i < 8u; ++i) {
        word = (word << 8u) | static_cast<uint64_t>(blk[i]);
    }
    int base = 0;
    if (is_signed) {
        const auto signed_b = static_cast<int8_t>(blk[0]);
        base = (signed_b == -128) ? -127 : static_cast<int>(signed_b);
    } else {
        base = static_cast<int>(blk[0]);
    }
    const int mult = static_cast<int>((blk[1] >> 4u) & 0xFu);
    const uint32_t tbl = blk[1] & 0xFu;

    std::array<float, 16> out{};
    for (uint32_t y = 0u; y < 4u; ++y) {
        for (uint32_t x = 0u; x < 4u; ++x) {
            const uint32_t p = x * 4u + y;
            const uint32_t idx = static_cast<uint32_t>((word >> (45u - p * 3u)) & 7ULL);
            const int mod = kEacMod[tbl][idx];
            const int delta = (mult == 0) ? mod : (mod * mult * 8);
            if (is_signed) {
                const int v11 = std::clamp(base * 8 + delta, -1023, 1023);
                out[y * 4u + x] = static_cast<float>(v11) / 1023.0f;
            } else {
                const int v11 = std::clamp(base * 8 + 4 + delta, 0, 2047);
                out[y * 4u + x] = static_cast<float>(v11) / 2047.0f;
            }
        }
    }
    return out;
}

double compute_rgb_psnr_db(
    const std::vector<uint8_t>& actual,
    const std::vector<uint8_t>& expected,
    uint32_t w,
    uint32_t h) noexcept {
    double mse = 0.0;
    const size_t n = static_cast<size_t>(w) * h;
    for (size_t i = 0u; i < n; ++i) {
        for (size_t c = 0u; c < 3u; ++c) {
            const double d = static_cast<double>(actual[i * 4u + c]) - static_cast<double>(expected[i * 4u + c]);
            mse += d * d;
        }
    }
    mse /= static_cast<double>(n * 3u);
    if (mse <= 1e-9) {
        return 99.0;
    }
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

double compute_rgba_psnr_db(
    const std::vector<uint8_t>& actual,
    const std::vector<uint8_t>& expected,
    uint32_t w,
    uint32_t h) noexcept {
    double mse = 0.0;
    const size_t n = static_cast<size_t>(w) * h;
    for (size_t i = 0u; i < n; ++i) {
        for (size_t c = 0u; c < 4u; ++c) {
            const double d = static_cast<double>(actual[i * 4u + c]) - static_cast<double>(expected[i * 4u + c]);
            mse += d * d;
        }
    }
    mse /= static_cast<double>(n * 4u);
    if (mse <= 1e-9) {
        return 99.0;
    }
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

// ============================================================================
// Khronos ASTC LDR specification encoder helpers for deterministic GPU tests
// ============================================================================

struct AstcQuantSpec {
    uint32_t bits;
    uint32_t trits;
    uint32_t quints;
};

constexpr AstcQuantSpec kAstcWeightModes[16] = {
    {0u, 0u, 0u}, {0u, 0u, 0u}, {1u, 0u, 0u}, {0u, 1u, 0u},
    {2u, 0u, 0u}, {0u, 0u, 1u}, {1u, 1u, 0u}, {3u, 0u, 0u},
    {0u, 0u, 0u}, {0u, 0u, 0u}, {1u, 0u, 1u}, {2u, 1u, 0u},
    {4u, 0u, 0u}, {2u, 0u, 1u}, {3u, 1u, 0u}, {5u, 0u, 0u},
};

constexpr AstcQuantSpec kAstcEndpointModes[17] = {
    {8u, 0u, 0u}, {6u, 1u, 0u}, {5u, 0u, 1u}, {7u, 0u, 0u},
    {5u, 1u, 0u}, {4u, 0u, 1u}, {6u, 0u, 0u}, {4u, 1u, 0u},
    {3u, 0u, 1u}, {5u, 0u, 0u}, {3u, 1u, 0u}, {2u, 0u, 1u},
    {4u, 0u, 0u}, {2u, 1u, 0u}, {1u, 0u, 1u}, {3u, 0u, 0u},
    {1u, 1u, 0u},
};

uint32_t bise_bit_count(uint32_t count, AstcQuantSpec q) noexcept {
    return count * q.bits +
           ((count * q.trits * 8u) + 4u) / 5u +
           ((count * q.quints * 7u) + 2u) / 3u;
}

uint32_t bise_value_range(AstcQuantSpec q) noexcept {
    uint32_t r = 1u << q.bits;
    if (q.trits != 0u) r *= 3u;
    if (q.quints != 0u) r *= 5u;
    return r;
}

uint8_t astc_unquantize_weight(uint32_t val, AstcQuantSpec q) noexcept {
    uint32_t v = 0u;
    if (q.trits == 0u && q.quints == 0u) {
        switch (q.bits) {
            case 1u: v = val * 63u; break;
            case 2u: v = val * 0x15u; break;
            case 3u: v = val * 9u; break;
            case 4u: v = (val << 2u) | (val >> 2u); break;
            case 5u: v = (val << 1u) | (val >> 4u); break;
            default: v = 0u; break;
        }
    } else if (q.bits == 0u) {
        v = (q.trits != 0u) ? (32u * val) : (16u * val);
    } else {
        const uint32_t a = (val & 1u) * 0x7Fu;
        const uint32_t b = (val >> 1u) & 1u;
        const uint32_t c = (val >> 2u) & 1u;
        const uint32_t d = val >> q.bits;
        uint32_t big_b = 0u;
        uint32_t big_c = 0u;
        if (q.trits != 0u) {
            constexpr uint32_t kCs[3] = {50u, 23u, 11u};
            big_c = kCs[q.bits - 1u];
            if (q.bits == 2u) big_b = 0x45u * b;
            else if (q.bits == 3u) big_b = 0x21u * b + 0x42u * c;
        } else {
            constexpr uint32_t kCs[2] = {28u, 13u};
            big_c = kCs[q.bits - 1u];
            if (q.bits == 2u) big_b = 0x42u * b;
        }
        uint32_t unq = d * big_c + big_b;
        unq ^= a;
        v = (a & 0x20u) | (unq >> 2u);
    }
    if (q.bits != 0u && v > 32u) {
        v += 1u;
    }
    return static_cast<uint8_t>(v);
}

uint8_t astc_unquantize_color(uint32_t val, AstcQuantSpec q) noexcept {
    if (q.trits == 0u && q.quints == 0u) {
        switch (q.bits) {
            case 1u: return static_cast<uint8_t>(val * 0xFFu);
            case 2u: return static_cast<uint8_t>(val * 0x55u);
            case 3u: return static_cast<uint8_t>((val << 5u) | (val << 2u) | (val >> 1u));
            case 4u: return static_cast<uint8_t>(val * 0x11u);
            case 5u: return static_cast<uint8_t>((val << 3u) | (val >> 2u));
            case 6u: return static_cast<uint8_t>((val << 2u) | (val >> 4u));
            case 7u: return static_cast<uint8_t>((val << 1u) | (val >> 6u));
            default: return static_cast<uint8_t>(val & 0xFFu);
        }
    }
    const uint32_t a = (val & 1u) * 0x1FFu;
    const uint32_t b = (val >> 1u) & 1u;
    const uint32_t c = (val >> 2u) & 1u;
    const uint32_t d = (val >> 3u) & 1u;
    const uint32_t e = (val >> 4u) & 1u;
    const uint32_t f = (val >> 5u) & 1u;
    const uint32_t big_d = val >> q.bits;
    uint32_t big_b = 0u;
    uint32_t big_c = 0u;
    if (q.trits != 0u) {
        constexpr uint32_t kCs[6] = {204u, 93u, 44u, 22u, 11u, 5u};
        big_c = kCs[q.bits - 1u];
        switch (q.bits) {
            case 2u: big_b = b * 0x116u; break;
            case 3u: big_b = b * 0x85u + c * 0x10Au; break;
            case 4u: big_b = b * 0x41u + c * 0x82u + d * 0x104u; break;
            case 5u: big_b = b * 0x20u + c * 0x40u + d * 0x81u + e * 0x102u; break;
            case 6u: big_b = b * 0x10u + c * 0x20u + d * 0x40u + e * 0x80u + f * 0x101u; break;
            default: break;
        }
    } else {
        constexpr uint32_t kCs[5] = {113u, 54u, 26u, 13u, 6u};
        big_c = kCs[q.bits - 1u];
        switch (q.bits) {
            case 2u: big_b = b * 0x10Cu; break;
            case 3u: big_b = b * 0x82u + c * 0x105u; break;
            case 4u: big_b = b * 0x40u + c * 0x81u + d * 0x102u; break;
            case 5u: big_b = b * 0x20u + c * 0x40u + d * 0x80u + e * 0x101u; break;
            default: break;
        }
    }
    uint32_t unq = big_d * big_c + big_b;
    unq ^= a;
    return static_cast<uint8_t>((a & 0x80u) | (unq >> 2u));
}

uint32_t quantize_color_closest(uint8_t target, AstcQuantSpec q) noexcept {
    const uint32_t range = bise_value_range(q);
    uint32_t best = 0u;
    int best_err = 9999;
    for (uint32_t i = 0u; i < range; ++i) {
        const int err = std::abs(static_cast<int>(astc_unquantize_color(i, q)) - static_cast<int>(target));
        if (err < best_err) {
            best_err = err;
            best = i;
        }
    }
    return best;
}

uint8_t encode_5_trits(uint32_t t0, uint32_t t1, uint32_t t2, uint32_t t3, uint32_t t4) noexcept {
    static const auto kTable = []() {
        std::array<uint8_t, 243> tbl{};
        for (uint32_t T = 0u; T < 256u; ++T) {
            uint32_t C = 0u;
            uint32_t r0 = 0u, r1 = 0u, r2 = 0u, r3 = 0u, r4 = 0u;
            if (((T >> 2u) & 7u) == 7u) {
                C = (((T >> 5u) & 7u) << 2u) | (T & 3u);
                r4 = 2u;
                r3 = 2u;
            } else {
                C = T & 0x1Fu;
                if (((T >> 5u) & 3u) == 3u) {
                    r4 = 2u;
                    r3 = (T >> 7u) & 1u;
                } else {
                    r4 = (T >> 7u) & 1u;
                    r3 = (T >> 5u) & 3u;
                }
            }
            if ((C & 3u) == 3u) {
                r2 = 2u;
                r1 = (C >> 4u) & 1u;
                r0 = (((C >> 3u) & 1u) << 1u) | (((C >> 2u) & 1u) & ~((C >> 3u) & 1u));
            } else if (((C >> 2u) & 3u) == 3u) {
                r2 = 2u;
                r1 = 2u;
                r0 = C & 3u;
            } else {
                r2 = (C >> 4u) & 1u;
                r1 = (C >> 2u) & 3u;
                r0 = (((C >> 1u) & 1u) << 1u) | ((C & 1u) & ~((C >> 1u) & 1u));
            }
            if (r0 < 3u && r1 < 3u && r2 < 3u && r3 < 3u && r4 < 3u) {
                tbl[r0 + 3u * r1 + 9u * r2 + 27u * r3 + 81u * r4] = static_cast<uint8_t>(T);
            }
        }
        return tbl;
    }();
    return kTable[t0 + 3u * t1 + 9u * t2 + 27u * t3 + 81u * t4];
}

uint8_t encode_3_quints(uint32_t q0, uint32_t q1, uint32_t q2) noexcept {
    static const auto kTable = []() {
        std::array<uint8_t, 125> tbl{};
        for (uint32_t Q = 0u; Q < 128u; ++Q) {
            uint32_t C = 0u;
            uint32_t r0 = 0u, r1 = 0u, r2 = 0u;
            if (((Q >> 1u) & 3u) == 3u && ((Q >> 5u) & 3u) == 0u) {
                r2 = ((Q & 1u) << 2u) | ((((Q >> 4u) & 1u) & ~(Q & 1u)) << 1u) |
                     (((Q >> 3u) & 1u) & ~(Q & 1u));
                r1 = 4u;
                r0 = 4u;
            } else {
                if (((Q >> 1u) & 3u) == 3u) {
                    r2 = 4u;
                    C = (((Q >> 3u) & 3u) << 3u) | ((~(Q >> 5u) & 3u) << 1u) | (Q & 1u);
                } else {
                    r2 = (Q >> 5u) & 3u;
                    C = Q & 0x1Fu;
                }
                if ((C & 7u) == 5u) {
                    r1 = 4u;
                    r0 = (C >> 3u) & 3u;
                } else {
                    r1 = (C >> 3u) & 3u;
                    r0 = C & 7u;
                }
            }
            if (r0 < 5u && r1 < 5u && r2 < 5u) {
                tbl[r0 + 5u * r1 + 25u * r2] = static_cast<uint8_t>(Q);
            }
        }
        return tbl;
    }();
    return kTable[q0 + 5u * q1 + 25u * q2];
}

void set_bits_128(std::array<uint8_t, 16>& blk, uint32_t bit_pos, uint32_t count, uint32_t val) noexcept {
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t pos = bit_pos + i;
        if (pos < 128u && ((val >> i) & 1u) != 0u) {
            blk[pos >> 3u] |= static_cast<uint8_t>(1u << (pos & 7u));
        }
    }
}

void set_bits_128_rev(std::array<uint8_t, 16>& blk, uint32_t rev_bit_pos, uint32_t count, uint32_t val) noexcept {
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t rpos = rev_bit_pos + i;
        if (rpos < 128u && ((val >> i) & 1u) != 0u) {
            const uint32_t pos = 127u - rpos;
            blk[pos >> 3u] |= static_cast<uint8_t>(1u << (pos & 7u));
        }
    }
}

void pack_bise_sequence(
    std::array<uint8_t, 16>& blk,
    uint32_t start_bit,
    bool reversed,
    AstcQuantSpec q,
    const std::vector<uint32_t>& vals) noexcept {
    auto emit = [&](uint32_t pos, uint32_t count, uint32_t v) {
        if (reversed) set_bits_128_rev(blk, pos, count, v);
        else set_bits_128(blk, pos, count, v);
    };
    const uint32_t total_bits = bise_bit_count(static_cast<uint32_t>(vals.size()), q);
    const uint32_t end_bit = start_bit + total_bits;
    auto emit_clamped = [&](uint32_t pos, uint32_t count, uint32_t v) {
        if (pos >= end_bit) return;
        const uint32_t c = std::min(count, end_bit - pos);
        emit(pos, c, v);
    };
    if (q.trits != 0u) {
        const uint32_t mask = (1u << q.bits) - 1u;
        for (size_t base = 0u; base < vals.size(); base += 5u) {
            uint32_t m[5]{}, t[5]{};
            for (size_t k = 0u; k < 5u; ++k) {
                const uint32_t v = (base + k < vals.size()) ? vals[base + k] : 0u;
                m[k] = v & mask;
                t[k] = v >> q.bits;
            }
            const uint8_t T = encode_5_trits(t[0], t[1], t[2], t[3], t[4]);
            const uint32_t bpos = start_bit + static_cast<uint32_t>(base / 5u) * (5u * q.bits + 8u);
            emit_clamped(bpos + q.bits * 0u + 0u, q.bits, m[0]);
            emit_clamped(bpos + q.bits * 1u + 0u, 2u, T & 3u);
            emit_clamped(bpos + q.bits * 1u + 2u, q.bits, m[1]);
            emit_clamped(bpos + q.bits * 2u + 2u, 2u, (T >> 2u) & 3u);
            emit_clamped(bpos + q.bits * 2u + 4u, q.bits, m[2]);
            emit_clamped(bpos + q.bits * 3u + 4u, 1u, (T >> 4u) & 1u);
            emit_clamped(bpos + q.bits * 3u + 5u, q.bits, m[3]);
            emit_clamped(bpos + q.bits * 4u + 5u, 2u, (T >> 5u) & 3u);
            emit_clamped(bpos + q.bits * 4u + 7u, q.bits, m[4]);
            emit_clamped(bpos + q.bits * 5u + 7u, 1u, (T >> 7u) & 1u);
        }
    } else if (q.quints != 0u) {
        const uint32_t mask = (1u << q.bits) - 1u;
        for (size_t base = 0u; base < vals.size(); base += 3u) {
            uint32_t m[3]{}, qv[3]{};
            for (size_t k = 0u; k < 3u; ++k) {
                const uint32_t v = (base + k < vals.size()) ? vals[base + k] : 0u;
                m[k] = v & mask;
                qv[k] = v >> q.bits;
            }
            const uint8_t Q = encode_3_quints(qv[0], qv[1], qv[2]);
            const uint32_t bpos = start_bit + static_cast<uint32_t>(base / 3u) * (3u * q.bits + 7u);
            emit_clamped(bpos + q.bits * 0u + 0u, q.bits, m[0]);
            emit_clamped(bpos + q.bits * 1u + 0u, 3u, Q & 7u);
            emit_clamped(bpos + q.bits * 1u + 3u, q.bits, m[1]);
            emit_clamped(bpos + q.bits * 2u + 3u, 2u, (Q >> 3u) & 3u);
            emit_clamped(bpos + q.bits * 2u + 5u, q.bits, m[2]);
            emit_clamped(bpos + q.bits * 3u + 5u, 2u, (Q >> 5u) & 3u);
        }
    } else {
        for (size_t i = 0u; i < vals.size(); ++i) {
            emit_clamped(start_bit + static_cast<uint32_t>(i) * q.bits, q.bits, vals[i]);
        }
    }
}

uint32_t encode_astc_block_mode(uint32_t gw, uint32_t gh, uint32_t weight_mode_idx, bool dual_plane) noexcept {
    // Lower != 0 layout:
    // weight_mode_idx = p0 | (p1<<1) | (p2<<2) | (p3<<3)
    // bit 4 = p0, bits [1:0] = (p2<<1)|p1, bit 9 = p3, bit 10 = dual_plane
    const uint32_t p0 = weight_mode_idx & 1u;
    const uint32_t p1 = (weight_mode_idx >> 1u) & 1u;
    const uint32_t p2 = (weight_mode_idx >> 2u) & 1u;
    const uint32_t p3 = (weight_mode_idx >> 3u) & 1u;
    const uint32_t lower = (p2 << 1u) | p1;
    REQUIRE(lower != 0u);
    REQUIRE((gw >= 4u && gw <= 7u && gh >= 2u && gh <= 5u));
    // higher = 0: gw = bits[8:7] + 4 (4..7), gh = bits[6:5] + 2 (2..5)
    uint32_t bm = lower | (0u << 2u) | (p0 << 4u) | ((gh - 2u) << 5u) | ((gw - 4u) << 7u) |
                  (p3 << 9u) | ((dual_plane ? 1u : 0u) << 10u);
    return bm;
}

uint32_t test_astc_hash52(uint32_t p) noexcept {
    p ^= p >> 15u; p -= p << 17u; p += p << 7u; p += p << 4u;
    p ^= p >> 5u;  p += p << 16u; p ^= p >> 7u; p ^= p >> 3u;
    p ^= p << 6u;  p ^= p >> 17u;
    return p;
}

uint32_t test_astc_select_partition(uint32_t seed, uint32_t x, uint32_t y, uint32_t part_cnt, bool small_blk) noexcept {
    if (small_blk) {
        x <<= 1u;
        y <<= 1u;
    }
    seed += (part_cnt - 1u) * 1024u;
    const uint32_t rnum = test_astc_hash52(seed);
    uint32_t s1 = rnum & 0xFu;
    uint32_t s2 = (rnum >> 4u) & 0xFu;
    uint32_t s3 = (rnum >> 8u) & 0xFu;
    uint32_t s4 = (rnum >> 12u) & 0xFu;
    uint32_t s5 = (rnum >> 16u) & 0xFu;
    uint32_t s6 = (rnum >> 20u) & 0xFu;
    uint32_t s7 = (rnum >> 24u) & 0xFu;
    uint32_t s8 = (rnum >> 28u) & 0xFu;
    s1 *= s1; s2 *= s2; s3 *= s3; s4 *= s4;
    s5 *= s5; s6 *= s6; s7 *= s7; s8 *= s8;
    uint32_t sh1 = 0u, sh2 = 0u;
    if ((seed & 1u) != 0u) {
        sh1 = ((seed & 2u) != 0u) ? 4u : 5u;
        sh2 = (part_cnt == 3u) ? 6u : 5u;
    } else {
        sh1 = (part_cnt == 3u) ? 6u : 5u;
        sh2 = ((seed & 2u) != 0u) ? 4u : 5u;
    }
    s1 >>= sh1; s2 >>= sh2; s3 >>= sh1; s4 >>= sh2;
    s5 >>= sh1; s6 >>= sh2; s7 >>= sh1; s8 >>= sh2;
    const uint32_t a = (s1 * x + s2 * y + (rnum >> 14u)) & 0x3Fu;
    const uint32_t b = (s3 * x + s4 * y + (rnum >> 10u)) & 0x3Fu;
    const uint32_t c = (part_cnt < 3u) ? 0u : ((s5 * x + s6 * y + (rnum >> 6u)) & 0x3Fu);
    const uint32_t d = (part_cnt < 4u) ? 0u : ((s7 * x + s8 * y + (rnum >> 2u)) & 0x3Fu);
    if (a >= b && a >= c && a >= d) return 0u;
    if (b >= c && b >= d) return 1u;
    if (c >= d) return 2u;
    return 3u;
}

struct AstcEncodedTestBlock {
    std::array<uint8_t, 16> bytes{};
    std::vector<uint8_t> expected_rgba; // bw * bh * 4
};

uint32_t test_bilinear_weight(
    const std::vector<uint32_t>& raw_weights,
    AstcQuantSpec wq,
    uint32_t bw,
    uint32_t bh,
    uint32_t gw,
    uint32_t gh,
    uint32_t stride,
    uint32_t plane,
    uint32_t lx,
    uint32_t ly) noexcept {
    const uint32_t dx = (1024u + (bw >> 1u)) / (bw - 1u);
    const uint32_t dy = (1024u + (bh >> 1u)) / (bh - 1u);
    const uint32_t cx = dx * lx;
    const uint32_t cy = dy * ly;
    const uint32_t fx = (cx * (gw - 1u) + 32u) >> 6u;
    const uint32_t fy = (cy * (gh - 1u) + 32u) >> 6u;
    const uint32_t ix = fx >> 4u;
    const uint32_t iy = fy >> 4u;
    const uint32_t frac_x = fx & 0xFu;
    const uint32_t frac_y = fy & 0xFu;
    auto fetch = [&](uint32_t x, uint32_t y) -> uint32_t {
        return astc_unquantize_weight(raw_weights[(y * gw + x) * stride + plane], wq);
    };
    const uint32_t p00 = fetch(ix, iy);
    const uint32_t p10 = (frac_x != 0u) ? fetch(ix + 1u, iy) : p00;
    const uint32_t p01 = (frac_y != 0u) ? fetch(ix, iy + 1u) : p00;
    const uint32_t p11 = (frac_x != 0u && frac_y != 0u) ? fetch(ix + 1u, iy + 1u) : ((frac_y != 0u) ? p01 : p10);
    const uint32_t w11 = (frac_x * frac_y + 8u) >> 4u;
    const uint32_t w10 = frac_x - w11;
    const uint32_t w01 = frac_y - w11;
    const uint32_t w00 = 16u - frac_x - frac_y + w11;
    return (p00 * w00 + p10 * w10 + p01 * w01 + p11 * w11 + 8u) >> 4u;
}

uint8_t interp_astc_channel(uint8_t e0, uint8_t e1, uint32_t w64) noexcept {
    const uint32_t c0 = static_cast<uint32_t>(e0) * 257u;
    const uint32_t c1 = static_cast<uint32_t>(e1) * 257u;
    const uint32_t interp = (c0 * (64u - w64) + c1 * w64 + 32u) >> 6u;
    return static_cast<uint8_t>(interp >> 8u);
}

// Build a single-CEM (1..4 partition) or dual-plane ASTC LDR block with exact Khronos reference RGBA8.
AstcEncodedTestBlock make_astc_ldr_block(
    uint32_t bw,
    uint32_t bh,
    uint32_t gw,
    uint32_t gh,
    uint32_t weight_mode_idx,
    uint32_t num_partitions,
    uint32_t seed,
    uint32_t cem, // 0 (luma), 4 (luma+alpha), 6 (rgb base+scale), 8 (rgb direct), 12 (rgba direct)
    bool dual_plane,
    uint32_t ccs,
    const std::vector<std::array<uint8_t, 4>>& ep0_in,
    const std::vector<std::array<uint8_t, 4>>& ep1_in,
    const std::vector<uint32_t>& raw_weights) {
    const AstcQuantSpec wq = kAstcWeightModes[weight_mode_idx];
    const uint32_t stride = dual_plane ? 2u : 1u;
    const uint32_t num_weights = gw * gh * stride;
    REQUIRE(raw_weights.size() == num_weights);
    const uint32_t weight_bits = bise_bit_count(num_weights, wq);
    REQUIRE(weight_bits >= 24u);
    REQUIRE(weight_bits <= 96u);

    const uint32_t primary_cfg = (num_partitions == 1u) ? 17u : 29u;
    const uint32_t cfg_bits = primary_cfg + (dual_plane ? 2u : 0u);
    REQUIRE(cfg_bits + weight_bits <= 128u);
    const uint32_t avail_ep_bits = 128u - cfg_bits - weight_bits;

    const uint32_t ep_vals_per_part = 2u * ((cem >> 2u) + 1u);
    const uint32_t total_ep_vals = ep_vals_per_part * num_partitions;
    REQUIRE(total_ep_vals <= 18u);

    AstcQuantSpec eq{0u, 0u, 0u};
    bool found_eq = false;
    for (const auto& candidate : kAstcEndpointModes) {
        if (bise_bit_count(total_ep_vals, candidate) <= avail_ep_bits) {
            eq = candidate;
            found_eq = true;
            break;
        }
    }
    REQUIRE(found_eq);

    // Quantize endpoint values in Khronos order per partition.
    std::vector<uint32_t> q_ep_vals;
    std::vector<std::array<uint8_t, 4>> ref_e0(num_partitions);
    std::vector<std::array<uint8_t, 4>> ref_e1(num_partitions);
    for (uint32_t p = 0u; p < num_partitions; ++p) {
        if (cem == 0u) {
            const uint32_t q0 = quantize_color_closest(ep0_in[p][0], eq);
            const uint32_t q1 = quantize_color_closest(ep1_in[p][0], eq);
            q_ep_vals.push_back(q0);
            q_ep_vals.push_back(q1);
            const uint8_t u0 = astc_unquantize_color(q0, eq);
            const uint8_t u1 = astc_unquantize_color(q1, eq);
            ref_e0[p] = {u0, u0, u0, 255u};
            ref_e1[p] = {u1, u1, u1, 255u};
        } else if (cem == 4u) {
            const uint32_t q0 = quantize_color_closest(ep0_in[p][0], eq);
            const uint32_t q1 = quantize_color_closest(ep1_in[p][0], eq);
            const uint32_t qa0 = quantize_color_closest(ep0_in[p][3], eq);
            const uint32_t qa1 = quantize_color_closest(ep1_in[p][3], eq);
            q_ep_vals.push_back(q0);
            q_ep_vals.push_back(q1);
            q_ep_vals.push_back(qa0);
            q_ep_vals.push_back(qa1);
            const uint8_t u0 = astc_unquantize_color(q0, eq);
            const uint8_t u1 = astc_unquantize_color(q1, eq);
            ref_e0[p] = {u0, u0, u0, astc_unquantize_color(qa0, eq)};
            ref_e1[p] = {u1, u1, u1, astc_unquantize_color(qa1, eq)};
        } else if (cem == 6u) {
            const uint32_t qr = quantize_color_closest(ep1_in[p][0], eq);
            const uint32_t qg = quantize_color_closest(ep1_in[p][1], eq);
            const uint32_t qb = quantize_color_closest(ep1_in[p][2], eq);
            const uint32_t qs = quantize_color_closest(ep0_in[p][0], eq); // pass scale in ep0_in[p][0]
            q_ep_vals.push_back(qr);
            q_ep_vals.push_back(qg);
            q_ep_vals.push_back(qb);
            q_ep_vals.push_back(qs);
            const uint8_t ur = astc_unquantize_color(qr, eq);
            const uint8_t ug = astc_unquantize_color(qg, eq);
            const uint8_t ub = astc_unquantize_color(qb, eq);
            const uint8_t us = astc_unquantize_color(qs, eq);
            ref_e0[p] = {
                static_cast<uint8_t>((static_cast<uint32_t>(ur) * us) >> 8u),
                static_cast<uint8_t>((static_cast<uint32_t>(ug) * us) >> 8u),
                static_cast<uint8_t>((static_cast<uint32_t>(ub) * us) >> 8u),
                255u};
            ref_e1[p] = {ur, ug, ub, 255u};
        } else if (cem == 8u || cem == 12u) {
            const uint32_t qr0 = quantize_color_closest(ep0_in[p][0], eq);
            const uint32_t qr1 = quantize_color_closest(ep1_in[p][0], eq);
            const uint32_t qg0 = quantize_color_closest(ep0_in[p][1], eq);
            const uint32_t qg1 = quantize_color_closest(ep1_in[p][1], eq);
            const uint32_t qb0 = quantize_color_closest(ep0_in[p][2], eq);
            const uint32_t qb1 = quantize_color_closest(ep1_in[p][2], eq);
            uint32_t qa0 = 0u, qa1 = 0u;
            q_ep_vals.push_back(qr0);
            q_ep_vals.push_back(qr1);
            q_ep_vals.push_back(qg0);
            q_ep_vals.push_back(qg1);
            q_ep_vals.push_back(qb0);
            q_ep_vals.push_back(qb1);
            if (cem == 12u) {
                qa0 = quantize_color_closest(ep0_in[p][3], eq);
                qa1 = quantize_color_closest(ep1_in[p][3], eq);
                q_ep_vals.push_back(qa0);
                q_ep_vals.push_back(qa1);
            }
            const uint8_t v0 = astc_unquantize_color(qr0, eq);
            const uint8_t v1 = astc_unquantize_color(qr1, eq);
            const uint8_t v2 = astc_unquantize_color(qg0, eq);
            const uint8_t v3 = astc_unquantize_color(qg1, eq);
            const uint8_t v4 = astc_unquantize_color(qb0, eq);
            const uint8_t v5 = astc_unquantize_color(qb1, eq);
            const uint8_t v6 = (cem == 12u) ? astc_unquantize_color(qa0, eq) : 255u;
            const uint8_t v7 = (cem == 12u) ? astc_unquantize_color(qa1, eq) : 255u;
            if (static_cast<uint32_t>(v1) + v3 + v5 >= static_cast<uint32_t>(v0) + v2 + v4) {
                ref_e0[p] = {v0, v2, v4, v6};
                ref_e1[p] = {v1, v3, v5, v7};
            } else {
                // Khronos blue contraction when s1 < s0
                ref_e0[p] = {
                    static_cast<uint8_t>((static_cast<uint32_t>(v1) + v5) >> 1u),
                    static_cast<uint8_t>((static_cast<uint32_t>(v3) + v5) >> 1u),
                    v5,
                    v7};
                ref_e1[p] = {
                    static_cast<uint8_t>((static_cast<uint32_t>(v0) + v4) >> 1u),
                    static_cast<uint8_t>((static_cast<uint32_t>(v2) + v4) >> 1u),
                    v4,
                    v6};
            }
        }
    }

    AstcEncodedTestBlock out{};
    const uint32_t bm = encode_astc_block_mode(gw, gh, weight_mode_idx, dual_plane);
    set_bits_128(out.bytes, 0u, 11u, bm);
    set_bits_128(out.bytes, 11u, 2u, num_partitions - 1u);
    if (num_partitions == 1u) {
        set_bits_128(out.bytes, 13u, 4u, cem);
    } else {
        set_bits_128(out.bytes, 13u, 10u, seed);
        // Single shared CEM across partitions: bits [24:23] = 00, bits [28:25] = cem
        set_bits_128(out.bytes, 23u, 2u, 0u);
        set_bits_128(out.bytes, 25u, 4u, cem);
    }
    if (dual_plane) {
        set_bits_128(out.bytes, 126u - weight_bits, 2u, ccs & 3u);
    }
    pack_bise_sequence(out.bytes, primary_cfg, false, eq, q_ep_vals);
    pack_bise_sequence(out.bytes, 0u, true, wq, raw_weights);

    out.expected_rgba.resize(static_cast<size_t>(bw) * bh * 4u);
    const bool small_blk = (bw * bh) < 31u;
    for (uint32_t y = 0u; y < bh; ++y) {
        for (uint32_t x = 0u; x < bw; ++x) {
            const uint32_t part = (num_partitions > 1u)
                                      ? test_astc_select_partition(seed, x, y, num_partitions, small_blk)
                                      : 0u;
            const uint32_t w0 = test_bilinear_weight(raw_weights, wq, bw, bh, gw, gh, stride, 0u, x, y);
            const uint32_t w1 = dual_plane
                                    ? test_bilinear_weight(raw_weights, wq, bw, bh, gw, gh, stride, 1u, x, y)
                                    : w0;
            const size_t off = (static_cast<size_t>(y) * bw + x) * 4u;
            for (uint32_t c = 0u; c < 4u; ++c) {
                const uint32_t w = (dual_plane && c == ccs) ? w1 : w0;
                out.expected_rgba[off + c] = interp_astc_channel(ref_e0[part][c], ref_e1[part][c], w);
            }
        }
    }
    return out;
}

} // namespace

TEST_CASE("Compressed texture upload validation rejects invalid dims, overflows, and truncated payloads", "[gfx][transcode]") {
    // Valid ETC2 RGB8 64x64 -> 16x16 blocks * 8 bytes = 2048 bytes -> BC1
    auto p1 = qiv::gfx::validate_compressed_upload(0x9274u /*GL_COMPRESSED_RGB8_ETC2*/, 64u, 64u, 2048u);
    REQUIRE(p1.has_value());
    REQUIRE(p1->dst_bc_format == qiv::gfx::BcTargetFormat::Bc1Unorm);
    REQUIRE(p1->expected_src_bytes == 2048u);
    REQUIRE(p1->dst_bc_bytes == 2048u);

    // Valid ASTC 8x8 64x64 -> 8x8 blocks * 16 bytes = 1024 bytes -> BC7 (16x16 BC blocks * 16 = 4096B vs 16384B RGBA8)
    auto p2 = qiv::gfx::validate_compressed_upload(0x93B7u /*GL_COMPRESSED_RGBA_ASTC_8x8_KHR*/, 64u, 64u, 1024u);
    REQUIRE(p2.has_value());
    REQUIRE(p2->dst_bc_format == qiv::gfx::BcTargetFormat::Bc7Unorm);
    REQUIRE(p2->src_block_w == 8u);
    REQUIRE(p2->src_block_h == 8u);
    REQUIRE(p2->expected_src_bytes == 1024u);
    REQUIRE(p2->dst_bc_bytes == 4096u);

    // Non-multiple mip level (e.g., 10x6 ASTC 4x4 -> 3x2 blocks * 16 = 96 bytes) must succeed.
    auto p3 = qiv::gfx::validate_compressed_upload(0x93B0u /*ASTC 4x4*/, 10u, 6u, 96u);
    REQUIRE(p3.has_value());
    REQUIRE(p3->expected_src_bytes == 96u);

    // Review Focus #3: zero dims, oversized dims, truncated image_size, unknown enum MUST fail cleanly.
    REQUIRE_FALSE(qiv::gfx::validate_compressed_upload(0x9274u, 0u, 64u, 2048u).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_upload(0x9274u, 16384u, 64u, 1000000u).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_upload(0x9274u, 64u, 64u, 2047u).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_upload(0x93B0u, 64u, 64u, 100u).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_upload(0xDEADBEEFu, 64u, 64u, 4096u).has_value());
}

TEST_CASE("TextureTranscoder GPU compute transcodes ETC2 and ASTC directly to BC1/BC3/BC7 without RGBA8 VRAM expansion", "[gfx][transcode][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer Transcoder Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    auto tc_res = qiv::gfx::TextureTranscoder::create(sc_res->device());
    REQUIRE(tc_res.has_value());
    auto tc = std::move(*tc_res);

    constexpr uint32_t kW = 64u;
    constexpr uint32_t kH = 64u;
    std::vector<uint8_t> expected_rgba(kW * kH * 4u, 0u);
    for (uint32_t y = 0u; y < kH; ++y) {
        for (uint32_t x = 0u; x < kW; ++x) {
            const bool right = (x >= kW / 2u);
            const bool lower = (y >= kH / 2u);
            const size_t off = (static_cast<size_t>(y) * kW + x) * 4u;
            expected_rgba[off + 0u] = right ? 0x22u : 0xDDu;
            expected_rgba[off + 1u] = lower ? 0xCCu : 0x33u;
            expected_rgba[off + 2u] = (right ^ lower) ? 0xEEu : 0x11u;
            expected_rgba[off + 3u] = 0xFFu;
        }
    }

    // 1. ETC2 RGB8 -> BC1 (DXGI_FORMAT_BC1_UNORM, 8x smaller than RGBA8)
    std::vector<uint8_t> etc2_rgb;
    etc2_rgb.reserve((kW / 4u) * (kH / 4u) * 8u);
    for (uint32_t by = 0u; by < kH / 4u; ++by) {
        for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
            const size_t off = (static_cast<size_t>(by * 4u) * kW + bx * 4u) * 4u;
            const auto blk = make_etc2_rgb_solid_block(expected_rgba[off], expected_rgba[off + 1u], expected_rgba[off + 2u]);
            etc2_rgb.insert(etc2_rgb.end(), blk.begin(), blk.end());
        }
    }
    auto plan_bc1 = qiv::gfx::validate_compressed_upload(0x9274u, kW, kH, static_cast<uint32_t>(etc2_rgb.size()));
    REQUIRE(plan_bc1.has_value());
    auto res_bc1 = tc->transcode(sc_res->context(), *plan_bc1, etc2_rgb.data(), etc2_rgb.size());
    REQUIRE(res_bc1.has_value());
    D3D11_TEXTURE2D_DESC d1{};
    res_bc1->texture->GetDesc(&d1);
    REQUIRE(d1.Format == DXGI_FORMAT_BC1_UNORM);
    const auto sampled_bc1 = sample_compressed_texture_rgba(sc_res->device(), sc_res->context(), res_bc1->texture.Get(), kW, kH);
    const double psnr_bc1 = compute_rgb_psnr_db(sampled_bc1, expected_rgba, kW, kH);
    INFO("ETC2 RGB8 -> BC1 PSNR=" << psnr_bc1 << " dB");
    REQUIRE(psnr_bc1 >= 32.0);

    // 2. ETC2 RGBA8 EAC -> BC3 (DXGI_FORMAT_BC3_UNORM, 4x smaller than RGBA8)
    std::vector<uint8_t> etc2_rgba;
    etc2_rgba.reserve((kW / 4u) * (kH / 4u) * 16u);
    for (uint32_t by = 0u; by < kH / 4u; ++by) {
        for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
            const size_t off = (static_cast<size_t>(by * 4u) * kW + bx * 4u) * 4u;
            const auto blk = make_etc2_rgba_solid_block(expected_rgba[off], expected_rgba[off + 1u], expected_rgba[off + 2u], 200u);
            etc2_rgba.insert(etc2_rgba.end(), blk.begin(), blk.end());
        }
    }
    auto plan_bc3 = qiv::gfx::validate_compressed_upload(0x9278u, kW, kH, static_cast<uint32_t>(etc2_rgba.size()));
    REQUIRE(plan_bc3.has_value());
    auto res_bc3 = tc->transcode(sc_res->context(), *plan_bc3, etc2_rgba.data(), etc2_rgba.size());
    REQUIRE(res_bc3.has_value());
    D3D11_TEXTURE2D_DESC d3{};
    res_bc3->texture->GetDesc(&d3);
    REQUIRE(d3.Format == DXGI_FORMAT_BC3_UNORM);
    const auto sampled_bc3 = sample_compressed_texture_rgba(sc_res->device(), sc_res->context(), res_bc3->texture.Get(), kW, kH);
    const double psnr_bc3 = compute_rgb_psnr_db(sampled_bc3, expected_rgba, kW, kH);
    INFO("ETC2 RGBA8 -> BC3 PSNR=" << psnr_bc3 << " dB");
    REQUIRE(psnr_bc3 >= 32.0);
    // Verify EAC alpha decoded accurately into BC3 alpha block (expected ~200).
    for (size_t i = 0u; i < static_cast<size_t>(kW) * kH; ++i) {
        const int diff_a = std::abs(static_cast<int>(sampled_bc3[i * 4u + 3u]) - 200);
        REQUIRE(diff_a <= 2);
    }

    // 3. ASTC 4x4 LDR -> BC7 (DXGI_FORMAT_BC7_UNORM, 4x smaller than RGBA8)
    std::vector<uint8_t> astc_4x4;
    astc_4x4.reserve((kW / 4u) * (kH / 4u) * 16u);
    for (uint32_t by = 0u; by < kH / 4u; ++by) {
        for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
            const size_t off = (static_cast<size_t>(by * 4u) * kW + bx * 4u) * 4u;
            const auto blk = make_astc_void_extent_block(expected_rgba[off], expected_rgba[off + 1u], expected_rgba[off + 2u], 255u);
            astc_4x4.insert(astc_4x4.end(), blk.begin(), blk.end());
        }
    }
    auto plan_bc7_4x4 = qiv::gfx::validate_compressed_upload(0x93B0u, kW, kH, static_cast<uint32_t>(astc_4x4.size()));
    REQUIRE(plan_bc7_4x4.has_value());
    auto res_bc7_4x4 = tc->transcode(sc_res->context(), *plan_bc7_4x4, astc_4x4.data(), astc_4x4.size());
    REQUIRE(res_bc7_4x4.has_value());
    D3D11_TEXTURE2D_DESC d7_4{};
    res_bc7_4x4->texture->GetDesc(&d7_4);
    REQUIRE(d7_4.Format == DXGI_FORMAT_BC7_UNORM);
    const auto sampled_bc7_4 = sample_compressed_texture_rgba(sc_res->device(), sc_res->context(), res_bc7_4x4->texture.Get(), kW, kH);
    const double psnr_bc7_4 = compute_rgb_psnr_db(sampled_bc7_4, expected_rgba, kW, kH);
    INFO("ASTC 4x4 -> BC7 PSNR=" << psnr_bc7_4 << " dB");
    REQUIRE(psnr_bc7_4 >= 32.0);

    // 4. ASTC 8x8 LDR -> BC7 (DXGI_FORMAT_BC7_UNORM, 4x smaller than RGBA8)
    std::vector<uint8_t> astc_8x8;
    astc_8x8.reserve((kW / 8u) * (kH / 8u) * 16u);
    for (uint32_t by = 0u; by < kH / 8u; ++by) {
        for (uint32_t bx = 0u; bx < kW / 8u; ++bx) {
            const size_t off = (static_cast<size_t>(by * 8u) * kW + bx * 8u) * 4u;
            const auto blk = make_astc_void_extent_block(expected_rgba[off], expected_rgba[off + 1u], expected_rgba[off + 2u], 255u);
            astc_8x8.insert(astc_8x8.end(), blk.begin(), blk.end());
        }
    }
    auto plan_bc7 = qiv::gfx::validate_compressed_upload(0x93B7u, kW, kH, static_cast<uint32_t>(astc_8x8.size()));
    REQUIRE(plan_bc7.has_value());
    auto res_bc7 = tc->transcode(sc_res->context(), *plan_bc7, astc_8x8.data(), astc_8x8.size());
    REQUIRE(res_bc7.has_value());
    D3D11_TEXTURE2D_DESC d7{};
    res_bc7->texture->GetDesc(&d7);
    REQUIRE(d7.Format == DXGI_FORMAT_BC7_UNORM);
    const auto sampled_bc7 = sample_compressed_texture_rgba(sc_res->device(), sc_res->context(), res_bc7->texture.Get(), kW, kH);
    const double psnr_bc7 = compute_rgb_psnr_db(sampled_bc7, expected_rgba, kW, kH);
    INFO("ASTC 8x8 -> BC7 PSNR=" << psnr_bc7 << " dB");
    REQUIRE(psnr_bc7 >= 32.0);

    // 5. Non-multiple-of-4 mip (10x6 ASTC 4x4) + tight BC byte output for ANGLE upload.
    std::vector<uint8_t> astc_mip;
    for (size_t i = 0u; i < 6u; ++i) {
        const auto blk = make_astc_void_extent_block(0x40u, 0xA0u, 0xF0u, 0xFFu);
        astc_mip.insert(astc_mip.end(), blk.begin(), blk.end());
    }
    auto plan_mip = qiv::gfx::validate_compressed_upload(0x93B0u, 10u, 6u, static_cast<uint32_t>(astc_mip.size()));
    REQUIRE(plan_mip.has_value());
    auto mip_bc_bytes = tc->transcode_to_bc_bytes(sc_res->context(), *plan_mip, astc_mip.data(), astc_mip.size());
    REQUIRE(mip_bc_bytes.has_value());
    REQUIRE(mip_bc_bytes->size() == plan_mip->dst_bc_bytes);

    REQUIRE(tc->transcoded_count() == 5u);
    REQUIRE(tc->vram_saved_bytes() > 0u);
    // >= 75% VRAM reduction across the four 64x64 textures (65536 RGBA8 bytes -> 14336 BC bytes).
    REQUIRE(tc->vram_saved_bytes() >= 49152ULL);
}

TEST_CASE("TextureTranscoder ASTC LDR full BISE multi-partition dual-plane decode and BC7 transcode PSNR gates", "[gfx][transcode][astc][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer ASTC BISE Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    auto tc_res = qiv::gfx::TextureTranscoder::create(sc_res->device());
    REQUIRE(tc_res.has_value());
    auto tc = std::move(*tc_res);

    auto tile_and_verify = [&](
        const char* label,
        uint32_t gl_fmt,
        uint32_t bw,
        uint32_t bh,
        const AstcEncodedTestBlock& blk,
        double min_decode_psnr,
        double min_bc7_psnr,
        bool check_rgba) {
        const uint32_t tiles_x = 2u;
        const uint32_t tiles_y = 2u;
        const uint32_t w = bw * tiles_x;
        const uint32_t h = bh * tiles_y;
        std::vector<uint8_t> astc_bytes;
        astc_bytes.reserve(static_cast<size_t>(tiles_x) * tiles_y * 16u);
        for (uint32_t i = 0u; i < tiles_x * tiles_y; ++i) {
            astc_bytes.insert(astc_bytes.end(), blk.bytes.begin(), blk.bytes.end());
        }
        std::vector<uint8_t> expected(static_cast<size_t>(w) * h * 4u, 0u);
        for (uint32_t ty = 0u; ty < tiles_y; ++ty) {
            for (uint32_t tx = 0u; tx < tiles_x; ++tx) {
                for (uint32_t y = 0u; y < bh; ++y) {
                    for (uint32_t x = 0u; x < bw; ++x) {
                        const size_t src_off = (static_cast<size_t>(y) * bw + x) * 4u;
                        const size_t dst_off = (static_cast<size_t>(ty * bh + y) * w + (tx * bw + x)) * 4u;
                        std::memcpy(&expected[dst_off], &blk.expected_rgba[src_off], 4u);
                    }
                }
            }
        }

        auto plan = qiv::gfx::validate_compressed_upload(gl_fmt, w, h, static_cast<uint32_t>(astc_bytes.size()));
        REQUIRE(plan.has_value());

        // 1. Direct ASTC decode verification path (strictly test-only RGBA8 readout).
        auto decoded = tc->decode_astc_to_rgba8_for_test(sc_res->context(), *plan, astc_bytes.data(), astc_bytes.size());
        REQUIRE(decoded.has_value());
        REQUIRE(decoded->size() == expected.size());
        const double decode_psnr = check_rgba
                                       ? compute_rgba_psnr_db(*decoded, expected, w, h)
                                       : compute_rgb_psnr_db(*decoded, expected, w, h);
        INFO(label << " ASTC decode PSNR=" << decode_psnr << " dB (min=" << min_decode_psnr << ")");
        REQUIRE(decode_psnr >= min_decode_psnr);

        // 2. End-to-end production ASTC -> BC7 transcode (ZERO RGBA8 VRAM allocation).
        auto res = tc->transcode(sc_res->context(), *plan, astc_bytes.data(), astc_bytes.size());
        REQUIRE(res.has_value());
        D3D11_TEXTURE2D_DESC desc{};
        res->texture->GetDesc(&desc);
        REQUIRE(desc.Format == DXGI_FORMAT_BC7_UNORM);
        const auto sampled = sample_compressed_texture_rgba(sc_res->device(), sc_res->context(), res->texture.Get(), w, h);
        const double bc7_psnr = check_rgba
                                    ? compute_rgba_psnr_db(sampled, expected, w, h)
                                    : compute_rgb_psnr_db(sampled, expected, w, h);
        INFO(label << " ASTC->BC7 PSNR=" << bc7_psnr << " dB (min=" << min_bc7_psnr << ")");
        REQUIRE(bc7_psnr >= min_bc7_psnr);
    };

    // 1a. ASTC 4x4 1-partition BISE trit weights (mode 3: 0b+1t, range 0..2), anti-correlated RGB gradient + blue contraction
    {
        std::vector<uint32_t> w(16u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 4u; ++x) {
                w[y * 4u + x] = (x + y) % 3u;
            }
        }
        const auto blk = make_astc_ldr_block(
            4u, 4u, 4u, 4u, 3u, 1u, 0u, 8u, false, 0u,
            {{220u, 40u, 240u, 255u}}, {{20u, 210u, 30u, 255u}}, w);
        tile_and_verify("ASTC 4x4 1-part BISE trit RGB (blue contract)", 0x93B0u, 4u, 4u, blk, 45.0, 40.0, false);
    }

    // 1b. ASTC 6x6 1-partition BISE trit weights (mode 3) on 4x4 weight grid -> bilinear infill + CEM 12 RGBA
    {
        std::vector<uint32_t> w(16u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 4u; ++x) {
                w[y * 4u + x] = (x >= 2u) ? 2u : (y >= 2u ? 1u : 0u);
            }
        }
        const auto blk = make_astc_ldr_block(
            6u, 6u, 4u, 4u, 3u, 1u, 0u, 12u, false, 0u,
            {{24u, 80u, 210u, 60u}}, {{235u, 190u, 40u, 240u}}, w);
        tile_and_verify("ASTC 6x6 1-part BISE trit bilinear RGBA", 0x93B4u, 6u, 6u, blk, 45.0, 40.0, true);
    }

    // 1c. ASTC 8x8 1-partition BISE quint weights (mode 5: 0b+1q, range 0..4) on 5x5 weight grid + BISE quint/trit endpoints
    {
        std::vector<uint32_t> w(25u);
        for (uint32_t y = 0u; y < 5u; ++y) {
            for (uint32_t x = 0u; x < 5u; ++x) {
                w[y * 5u + x] = (x + y) / 2u; // 0..4 smooth ramp
            }
        }
        const auto blk = make_astc_ldr_block(
            8u, 8u, 5u, 5u, 5u, 1u, 0u, 12u, false, 0u,
            {{16u, 32u, 200u, 120u}}, {{240u, 220u, 48u, 255u}}, w);
        tile_and_verify("ASTC 8x8 1-part BISE quint 5x5 infill RGBA", 0x93B7u, 8u, 8u, blk, 45.0, 40.0, true);
    }

    // 1d. ASTC 10x8 1-partition BISE 1b+trit weights (mode 6: range 0..5) on 5x4 weight grid + CEM 6 RGB base+scale
    {
        std::vector<uint32_t> w(20u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 5u; ++x) {
                w[y * 5u + x] = std::min(5u, x + (y / 2u));
            }
        }
        const auto blk = make_astc_ldr_block(
            10u, 8u, 5u, 4u, 6u, 1u, 0u, 6u, false, 0u,
            {{64u, 0u, 0u, 255u}}, {{240u, 160u, 80u, 255u}}, w);
        tile_and_verify("ASTC 10x8 1-part BISE 1b+trit CEM6", 0x93BAu, 10u, 8u, blk, 45.0, 40.0, false);
    }

    // 1e. ASTC 12x12 1-partition BISE 1b+quint weights (mode 10: range 0..9) on 4x4 weight grid + CEM 4 Luma+Alpha
    {
        std::vector<uint32_t> w(16u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 4u; ++x) {
                w[y * 4u + x] = std::min(9u, x * 2u + y);
            }
        }
        const auto blk = make_astc_ldr_block(
            12u, 12u, 4u, 4u, 10u, 1u, 0u, 4u, false, 0u,
            {{30u, 30u, 30u, 80u}}, {{230u, 230u, 230u, 250u}}, w);
        tile_and_verify("ASTC 12x12 1-part BISE 1b+quint CEM4", 0x93BDu, 12u, 12u, blk, 45.0, 40.0, true);
    }

    // 2a. ASTC 4x4 2-partition high-contrast RGB block (seed 17, CEM 8)
    {
        std::vector<uint32_t> w(16u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            w[i] = i & 3u;
        }
        const auto blk = make_astc_ldr_block(
            4u, 4u, 4u, 4u, 4u, 2u, 17u, 8u, false, 0u,
            {{220u, 20u, 20u, 255u}, {20u, 210u, 40u, 255u}},
            {{250u, 160u, 40u, 255u}, {40u, 180u, 240u, 255u}},
            w);
        tile_and_verify("ASTC 4x4 2-part high-contrast RGB", 0x93B0u, 4u, 4u, blk, 45.0, 34.0, false);
    }

    // 2b. ASTC 4x4 3-partition high-contrast RGB block (seed 137, CEM 6)
    {
        std::vector<uint32_t> w(16u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            w[i] = (i % 3u);
        }
        const auto blk = make_astc_ldr_block(
            4u, 4u, 4u, 4u, 3u, 3u, 137u, 6u, false, 0u,
            {{180u, 0u, 0u, 255u}, {180u, 0u, 0u, 255u}, {180u, 0u, 0u, 255u}},
            {{240u, 30u, 30u, 255u}, {30u, 230u, 40u, 255u}, {40u, 60u, 245u, 255u}},
            w);
        tile_and_verify("ASTC 4x4 3-part high-contrast RGB", 0x93B0u, 4u, 4u, blk, 45.0, 34.0, false);
    }

    // 2c. ASTC 8x8 4-partition high-contrast RGB block (seed 513, CEM 6, 4x4 weight grid)
    {
        std::vector<uint32_t> w(16u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 4u; ++x) {
                w[y * 4u + x] = (x + y) % 3u;
            }
        }
        const auto blk = make_astc_ldr_block(
            8u, 8u, 4u, 4u, 3u, 4u, 513u, 6u, false, 0u,
            {{200u, 0u, 0u, 255u}, {200u, 0u, 0u, 255u}, {200u, 0u, 0u, 255u}, {200u, 0u, 0u, 255u}},
            {{245u, 40u, 40u, 255u}, {40u, 235u, 40u, 255u}, {40u, 80u, 245u, 255u}, {240u, 225u, 40u, 255u}},
            w);
        tile_and_verify("ASTC 8x8 4-part high-contrast RGB", 0x93B7u, 8u, 8u, blk, 45.0, 34.0, false);
    }

    // 3a. ASTC 4x4 dual-plane block (ccs=3: Alpha independent vertical gradient, RGB horizontal gradient)
    {
        std::vector<uint32_t> w(32u);
        for (uint32_t y = 0u; y < 4u; ++y) {
            for (uint32_t x = 0u; x < 4u; ++x) {
                const uint32_t idx = (y * 4u + x) * 2u;
                w[idx + 0u] = x; // plane 0 (RGB): 0..3 left-to-right
                w[idx + 1u] = y; // plane 1 (Alpha): 0..3 top-to-bottom
            }
        }
        const auto blk = make_astc_ldr_block(
            4u, 4u, 4u, 4u, 4u, 1u, 0u, 12u, true, 3u,
            {{20u, 60u, 220u, 20u}}, {{240u, 200u, 40u, 245u}}, w);
        tile_and_verify("ASTC 4x4 dual-plane ccs=3 RGBA", 0x93B0u, 4u, 4u, blk, 45.0, 34.0, true);
    }

    // 3b. ASTC 6x6 dual-plane block (ccs=2: Blue independent vertical gradient, RG horizontal gradient, bilinear infill)
    // Build a continuous 2x2 mirrored 12x12 texture (4 distinct 6x6 ASTC blocks meeting smoothly at x=6, y=6).
    {
        constexpr uint32_t kW = 12u;
        constexpr uint32_t kH = 12u;
        std::vector<uint8_t> astc_bytes;
        std::vector<uint8_t> expected(kW * kH * 4u, 0u);
        for (uint32_t ty = 0u; ty < 2u; ++ty) {
            for (uint32_t tx = 0u; tx < 2u; ++tx) {
                std::vector<uint32_t> w(32u);
                for (uint32_t y = 0u; y < 4u; ++y) {
                    for (uint32_t x = 0u; x < 4u; ++x) {
                        const uint32_t idx = (y * 4u + x) * 2u;
                        w[idx + 0u] = (tx == 0u) ? x : (3u - x); // continuous RG tent across x=0..11
                        w[idx + 1u] = (ty == 0u) ? y : (3u - y); // continuous Blue tent across y=0..11
                    }
                }
                const auto blk = make_astc_ldr_block(
                    6u, 6u, 4u, 4u, 4u, 1u, 0u, 8u, true, 2u,
                    {{30u, 210u, 20u, 255u}}, {{235u, 45u, 240u, 255u}}, w);
                astc_bytes.insert(astc_bytes.end(), blk.bytes.begin(), blk.bytes.end());
                for (uint32_t y = 0u; y < 6u; ++y) {
                    for (uint32_t x = 0u; x < 6u; ++x) {
                        const size_t src_off = (static_cast<size_t>(y) * 6u + x) * 4u;
                        const size_t dst_off = (static_cast<size_t>(ty * 6u + y) * kW + (tx * 6u + x)) * 4u;
                        std::memcpy(&expected[dst_off], &blk.expected_rgba[src_off], 4u);
                    }
                }
            }
        }
        auto plan = qiv::gfx::validate_compressed_upload(0x93B4u, kW, kH, static_cast<uint32_t>(astc_bytes.size()));
        REQUIRE(plan.has_value());
        auto decoded = tc->decode_astc_to_rgba8_for_test(sc_res->context(), *plan, astc_bytes.data(), astc_bytes.size());
        REQUIRE(decoded.has_value());
        const double dec_psnr = compute_rgb_psnr_db(*decoded, expected, kW, kH);
        INFO("ASTC 6x6 dual-plane ccs=2 RGB bilinear decode PSNR=" << dec_psnr << " dB");
        REQUIRE(dec_psnr >= 45.0);
        auto res = tc->transcode(sc_res->context(), *plan, astc_bytes.data(), astc_bytes.size());
        REQUIRE(res.has_value());
        const auto sampled = sample_compressed_texture_rgba(sc_res->device(), sc_res->context(), res->texture.Get(), kW, kH);
        const double bc7_psnr = compute_rgb_psnr_db(sampled, expected, kW, kH);
        INFO("ASTC 6x6 dual-plane ccs=2 RGB bilinear ASTC->BC7 PSNR=" << bc7_psnr << " dB");
        REQUIRE(bc7_psnr >= 34.0);
    }

    // 4. Malformed / degenerate ASTC blocks + non-multiple dimensions (13x9 ASTC 5x5 -> 3x2 blocks)
    // Review Focus #3: zero GPU TDR/crash, magenta error color on invalid blocks.
    {
        std::vector<uint8_t> malformed(3u * 2u * 16u, 0u);
        // Block 0: all-zero reserved block mode 0x000
        // Block 1: weight_grid > 64 weights (lower=0, hi=2 -> gw=9, gh=9 -> 81 weights > 64)
        malformed[16u + 0u] = 0xE0u; // lower=0, p=something, hi=2, lo=3 -> gw=9
        malformed[16u + 1u] = 0x07u; // gh=9
        // Block 2: dual_plane=1 with 4 partitions (illegal in ASTC spec)
        const uint32_t bm_dp = encode_astc_block_mode(4u, 4u, 4u, true);
        std::array<uint8_t, 16> bad_dp{};
        set_bits_128(bad_dp, 0u, 11u, bm_dp);
        set_bits_128(bad_dp, 11u, 2u, 3u); // 4 partitions + dual_plane = illegal
        std::memcpy(&malformed[32u], bad_dp.data(), 16u);
        // Block 3: invalid void-extent (bits[8:0]=0x1FC, reserved bits[11:10]=0 instead of 3)
        malformed[48u + 0u] = 0xFCu;
        malformed[48u + 1u] = 0x01u;
        // Block 4 & 5: valid void-extent blocks to confirm neighboring blocks decode normally
        const auto valid_ve = make_astc_void_extent_block(0x30u, 0x90u, 0xE0u, 0xFFu);
        std::memcpy(&malformed[64u], valid_ve.data(), 16u);
        std::memcpy(&malformed[80u], valid_ve.data(), 16u);

        auto plan_bad = qiv::gfx::validate_compressed_upload(0x93B2u /*ASTC 5x5*/, 13u, 9u, static_cast<uint32_t>(malformed.size()));
        REQUIRE(plan_bad.has_value());

        auto dec_bad = tc->decode_astc_to_rgba8_for_test(sc_res->context(), *plan_bad, malformed.data(), malformed.size());
        REQUIRE(dec_bad.has_value());
        REQUIRE(dec_bad->size() == 13u * 9u * 4u);
        // Pixel (0, 0) belongs to Block 0 (reserved 0x000) -> Khronos error color magenta (255, 0, 255, 255)
        REQUIRE((*dec_bad)[0u] == 255u);
        REQUIRE((*dec_bad)[1u] == 0u);
        REQUIRE((*dec_bad)[2u] == 255u);
        REQUIRE((*dec_bad)[3u] == 255u);
        // Pixel (10, 5) belongs to Block 5 (valid void extent) -> (0x30, 0x90, 0xE0, 0xFF)
        const size_t ok_off = (5u * 13u + 10u) * 4u;
        REQUIRE((*dec_bad)[ok_off + 0u] == 0x30u);
        REQUIRE((*dec_bad)[ok_off + 1u] == 0x90u);
        REQUIRE((*dec_bad)[ok_off + 2u] == 0xE0u);
        REQUIRE((*dec_bad)[ok_off + 3u] == 0xFFu);

        // Production transcode must also complete cleanly without GPU hang/failure.
        auto bc7_bad = tc->transcode(sc_res->context(), *plan_bad, malformed.data(), malformed.size());
        REQUIRE(bc7_bad.has_value());
        REQUIRE(bc7_bad->aligned_width == 16u);
        REQUIRE(bc7_bad->aligned_height == 12u);
    }
}

TEST_CASE("Vulkan compressed VkFormat validation covers ETC2, EAC, ASTC LDR, non-multiple dimensions, and 1x1 mip tails", "[gfx][transcoder][transcode]") {
    using qiv::gfx::BcTargetFormat;
    using qiv::gfx::CompressedTexFormat;
    using qiv::gfx::TextureTranscoder;

    // 1. Target format mapping checks (DXGI, Vulkan VkFormat, block bytes)
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc1Unorm) == static_cast<uint32_t>(VK_FORMAT_BC1_RGB_UNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc1Srgb) == static_cast<uint32_t>(VK_FORMAT_BC1_RGB_SRGB_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc3Unorm) == static_cast<uint32_t>(VK_FORMAT_BC3_UNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc3Srgb) == static_cast<uint32_t>(VK_FORMAT_BC3_SRGB_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc4Unorm) == static_cast<uint32_t>(VK_FORMAT_BC4_UNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc4Snorm) == static_cast<uint32_t>(VK_FORMAT_BC4_SNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc5Unorm) == static_cast<uint32_t>(VK_FORMAT_BC5_UNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc5Snorm) == static_cast<uint32_t>(VK_FORMAT_BC5_SNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc7Unorm) == static_cast<uint32_t>(VK_FORMAT_BC7_UNORM_BLOCK));
    REQUIRE(qiv::gfx::bc_target_vk_format(BcTargetFormat::Bc7Srgb) == static_cast<uint32_t>(VK_FORMAT_BC7_SRGB_BLOCK));

    REQUIRE(qiv::gfx::bc_target_dxgi_format(BcTargetFormat::Bc4Unorm) == DXGI_FORMAT_BC4_UNORM);
    REQUIRE(qiv::gfx::bc_target_dxgi_format(BcTargetFormat::Bc4Snorm) == DXGI_FORMAT_BC4_SNORM);
    REQUIRE(qiv::gfx::bc_target_dxgi_format(BcTargetFormat::Bc5Unorm) == DXGI_FORMAT_BC5_UNORM);
    REQUIRE(qiv::gfx::bc_target_dxgi_format(BcTargetFormat::Bc5Snorm) == DXGI_FORMAT_BC5_SNORM);
    REQUIRE(qiv::gfx::bc_block_bytes(BcTargetFormat::Bc4Unorm) == 8u);
    REQUIRE(qiv::gfx::bc_block_bytes(BcTargetFormat::Bc4Snorm) == 8u);
    REQUIRE(qiv::gfx::bc_block_bytes(BcTargetFormat::Bc5Unorm) == 16u);
    REQUIRE(qiv::gfx::bc_block_bytes(BcTargetFormat::Bc5Snorm) == 16u);

    // 2. Transcodable VkFormat predicate: ETC2 (147..152), EAC (153..156), ASTC LDR (157..184)
    for (uint32_t fmt = static_cast<uint32_t>(VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK);
         fmt <= static_cast<uint32_t>(VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
         ++fmt) {
        REQUIRE(qiv::gfx::is_transcodable_compressed_vk_format(fmt));
    }
    REQUIRE_FALSE(qiv::gfx::is_transcodable_compressed_vk_format(static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM)));
    REQUIRE_FALSE(qiv::gfx::is_transcodable_compressed_vk_format(static_cast<uint32_t>(VK_FORMAT_BC7_UNORM_BLOCK)));
    REQUIRE_FALSE(qiv::gfx::is_transcodable_compressed_vk_format(static_cast<uint32_t>(VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK)));
    REQUIRE_FALSE(qiv::gfx::is_transcodable_compressed_vk_format(0xDEADBEEFu));

    // 3. ETC2 & EAC format mapping checks (64x64)
    struct ExpectedCase {
        uint32_t vk_fmt;
        CompressedTexFormat src;
        BcTargetFormat dst;
        uint32_t src_bpb;
        uint32_t dst_bpb;
    };
    const std::array<ExpectedCase, 10> cases = {{
        {VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, CompressedTexFormat::Etc2Rgb8, BcTargetFormat::Bc1Unorm, 8u, 8u},
        {VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, CompressedTexFormat::Etc2Srgb8, BcTargetFormat::Bc1Srgb, 8u, 8u},
        {VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, CompressedTexFormat::Etc2Rgb8PunchthroughAlpha1, BcTargetFormat::Bc3Unorm, 8u, 16u},
        {VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, CompressedTexFormat::Etc2Srgb8PunchthroughAlpha1, BcTargetFormat::Bc3Srgb, 8u, 16u},
        {VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, CompressedTexFormat::Etc2Rgba8Eac, BcTargetFormat::Bc3Unorm, 16u, 16u},
        {VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, CompressedTexFormat::Etc2Srgb8Alpha8Eac, BcTargetFormat::Bc3Srgb, 16u, 16u},
        {VK_FORMAT_EAC_R11_UNORM_BLOCK, CompressedTexFormat::EacR11Unorm, BcTargetFormat::Bc4Unorm, 8u, 8u},
        {VK_FORMAT_EAC_R11_SNORM_BLOCK, CompressedTexFormat::EacR11Snorm, BcTargetFormat::Bc4Snorm, 8u, 8u},
        {VK_FORMAT_EAC_R11G11_UNORM_BLOCK, CompressedTexFormat::EacRg11Unorm, BcTargetFormat::Bc5Unorm, 16u, 16u},
        {VK_FORMAT_EAC_R11G11_SNORM_BLOCK, CompressedTexFormat::EacRg11Snorm, BcTargetFormat::Bc5Snorm, 16u, 16u},
    }};
    for (const auto& c : cases) {
        const uint64_t expected_src = 16ULL * 16ULL * c.src_bpb;
        auto plan = qiv::gfx::validate_compressed_vk_upload(c.vk_fmt, 64u, 64u, expected_src);
        REQUIRE(plan.has_value());
        REQUIRE(plan->src_format == c.src);
        REQUIRE(plan->dst_bc_format == c.dst);
        REQUIRE(plan->src_block_w == 4u);
        REQUIRE(plan->src_block_h == 4u);
        REQUIRE(plan->src_block_bytes == c.src_bpb);
        REQUIRE(plan->dst_block_bytes == c.dst_bpb);
        REQUIRE(plan->expected_src_bytes == expected_src);
        REQUIRE(plan->dst_bc_bytes == 16ULL * 16ULL * c.dst_bpb);
    }

    // 4. All ASTC LDR block sizes (4x4..12x12 UNORM & SRGB)
    struct AstcSpecCase {
        uint32_t vk_unorm;
        uint32_t vk_srgb;
        uint32_t bw;
        uint32_t bh;
    };
    const std::array<AstcSpecCase, 14> astc_cases = {{
        {VK_FORMAT_ASTC_4x4_UNORM_BLOCK, VK_FORMAT_ASTC_4x4_SRGB_BLOCK, 4u, 4u},
        {VK_FORMAT_ASTC_5x4_UNORM_BLOCK, VK_FORMAT_ASTC_5x4_SRGB_BLOCK, 5u, 4u},
        {VK_FORMAT_ASTC_5x5_UNORM_BLOCK, VK_FORMAT_ASTC_5x5_SRGB_BLOCK, 5u, 5u},
        {VK_FORMAT_ASTC_6x5_UNORM_BLOCK, VK_FORMAT_ASTC_6x5_SRGB_BLOCK, 6u, 5u},
        {VK_FORMAT_ASTC_6x6_UNORM_BLOCK, VK_FORMAT_ASTC_6x6_SRGB_BLOCK, 6u, 6u},
        {VK_FORMAT_ASTC_8x5_UNORM_BLOCK, VK_FORMAT_ASTC_8x5_SRGB_BLOCK, 8u, 5u},
        {VK_FORMAT_ASTC_8x6_UNORM_BLOCK, VK_FORMAT_ASTC_8x6_SRGB_BLOCK, 8u, 6u},
        {VK_FORMAT_ASTC_8x8_UNORM_BLOCK, VK_FORMAT_ASTC_8x8_SRGB_BLOCK, 8u, 8u},
        {VK_FORMAT_ASTC_10x5_UNORM_BLOCK, VK_FORMAT_ASTC_10x5_SRGB_BLOCK, 10u, 5u},
        {VK_FORMAT_ASTC_10x6_UNORM_BLOCK, VK_FORMAT_ASTC_10x6_SRGB_BLOCK, 10u, 6u},
        {VK_FORMAT_ASTC_10x8_UNORM_BLOCK, VK_FORMAT_ASTC_10x8_SRGB_BLOCK, 10u, 8u},
        {VK_FORMAT_ASTC_10x10_UNORM_BLOCK, VK_FORMAT_ASTC_10x10_SRGB_BLOCK, 10u, 10u},
        {VK_FORMAT_ASTC_12x10_UNORM_BLOCK, VK_FORMAT_ASTC_12x10_SRGB_BLOCK, 12u, 10u},
        {VK_FORMAT_ASTC_12x12_UNORM_BLOCK, VK_FORMAT_ASTC_12x12_SRGB_BLOCK, 12u, 12u},
    }};
    for (const auto& ac : astc_cases) {
        auto pu = qiv::gfx::validate_compressed_vk_upload(ac.vk_unorm, ac.bw * 2u, ac.bh * 2u, 64ULL);
        REQUIRE(pu.has_value());
        REQUIRE(pu->dst_bc_format == BcTargetFormat::Bc7Unorm);
        REQUIRE(pu->src_block_w == ac.bw);
        REQUIRE(pu->src_block_h == ac.bh);

        auto ps = qiv::gfx::validate_compressed_vk_upload(ac.vk_srgb, ac.bw * 2u, ac.bh * 2u, 64ULL);
        REQUIRE(ps.has_value());
        REQUIRE(ps->dst_bc_format == BcTargetFormat::Bc7Srgb);
        REQUIRE(ps->src_block_w == ac.bw);
        REQUIRE(ps->src_block_h == ac.bh);
    }

    // 5. Review Focus #4: Non-multiple-of-block dimensions & 1x1 mip tails (13x17, 1x1, 3x5)
    {
        // 13x17 EAC R11 -> 4x5 src & BC4 blocks * 8B = 160B
        auto p_r11_13x17 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, 13u, 17u, 160ULL);
        REQUIRE(p_r11_13x17.has_value());
        REQUIRE(p_r11_13x17->src_blocks_x == 4u);
        REQUIRE(p_r11_13x17->src_blocks_y == 5u);
        REQUIRE(p_r11_13x17->dst_blocks_x == 4u);
        REQUIRE(p_r11_13x17->dst_blocks_y == 5u);
        REQUIRE(p_r11_13x17->expected_src_bytes == 160ULL);
        REQUIRE(p_r11_13x17->dst_bc_bytes == 160ULL);

        // 13x17 ASTC 5x5 -> 3x4 src blocks (192B), padded to 4x5 BC7 blocks (320B)
        auto p_astc_13x17 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_ASTC_5x5_UNORM_BLOCK, 13u, 17u, 192ULL);
        REQUIRE(p_astc_13x17.has_value());
        REQUIRE(p_astc_13x17->src_blocks_x == 3u);
        REQUIRE(p_astc_13x17->src_blocks_y == 4u);
        REQUIRE(p_astc_13x17->dst_blocks_x == 4u);
        REQUIRE(p_astc_13x17->dst_blocks_y == 5u);
        REQUIRE(p_astc_13x17->expected_src_bytes == 192ULL);
        REQUIRE(p_astc_13x17->dst_bc_bytes == 320ULL);

        // 1x1 mip tail across EAC R11, EAC RG11, ETC2 RGB8, ASTC 12x12
        auto p_r11_1x1 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_SNORM_BLOCK, 1u, 1u, 8ULL);
        REQUIRE(p_r11_1x1.has_value());
        REQUIRE(p_r11_1x1->src_blocks_x == 1u);
        REQUIRE(p_r11_1x1->src_blocks_y == 1u);
        REQUIRE(p_r11_1x1->dst_blocks_x == 1u);
        REQUIRE(p_r11_1x1->dst_blocks_y == 1u);
        REQUIRE(p_r11_1x1->expected_src_bytes == 8ULL);
        REQUIRE(p_r11_1x1->dst_bc_bytes == 8ULL);

        auto p_rg11_1x1 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11G11_SNORM_BLOCK, 1u, 1u, 16ULL);
        REQUIRE(p_rg11_1x1.has_value());
        REQUIRE(p_rg11_1x1->expected_src_bytes == 16ULL);
        REQUIRE(p_rg11_1x1->dst_bc_bytes == 16ULL);

        auto p_astc_1x1 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_ASTC_12x12_UNORM_BLOCK, 1u, 1u, 16ULL);
        REQUIRE(p_astc_1x1.has_value());
        REQUIRE(p_astc_1x1->expected_src_bytes == 16ULL);
        REQUIRE(p_astc_1x1->dst_bc_bytes == 16ULL);

        // 3x5 mip tail: ASTC 8x6 -> 1x1 src block (16B) -> 1x2 BC7 blocks (32B); EAC RG11 -> 1x2 blocks (32B)
        auto p_astc_3x5 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_ASTC_8x6_SRGB_BLOCK, 3u, 5u, 16ULL);
        REQUIRE(p_astc_3x5.has_value());
        REQUIRE(p_astc_3x5->src_blocks_x == 1u);
        REQUIRE(p_astc_3x5->src_blocks_y == 1u);
        REQUIRE(p_astc_3x5->dst_blocks_x == 1u);
        REQUIRE(p_astc_3x5->dst_blocks_y == 2u);
        REQUIRE(p_astc_3x5->expected_src_bytes == 16ULL);
        REQUIRE(p_astc_3x5->dst_bc_bytes == 32ULL);

        auto p_rg11_3x5 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11G11_UNORM_BLOCK, 3u, 5u, 32ULL);
        REQUIRE(p_rg11_3x5.has_value());
        REQUIRE(p_rg11_3x5->src_blocks_x == 1u);
        REQUIRE(p_rg11_3x5->src_blocks_y == 2u);
        REQUIRE(p_rg11_3x5->dst_blocks_x == 1u);
        REQUIRE(p_rg11_3x5->dst_blocks_y == 2u);
        REQUIRE(p_rg11_3x5->expected_src_bytes == 32ULL);
        REQUIRE(p_rg11_3x5->dst_bc_bytes == 32ULL);
    }

    // 6. Bounds & truncation checks
    REQUIRE_FALSE(qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, 0u, 4u, 64ULL).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, 4u, 0u, 64ULL).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, 8193u, 4u, 1048576ULL).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, 13u, 17u, 159ULL).has_value());
    REQUIRE_FALSE(qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_R8G8B8A8_UNORM, 64u, 64u, 16384ULL).has_value());
    REQUIRE(qiv::gfx::validate_compressed_vk_upload(
                VK_FORMAT_EAC_R11G11_UNORM_BLOCK,
                TextureTranscoder::kMaxDimension,
                TextureTranscoder::kMaxDimension,
                TextureTranscoder::kMaxCompressedPayloadBytes)
                .has_value());
}

TEST_CASE("TextureTranscoder GPU compute transcodes EAC R11/RG11 UNORM and SNORM directly to BC4/BC5 accurately", "[gfx][transcoder][transcode][hw]") {
    qiv::shell::WindowConfig wcfg{};
    wcfg.title = L"QivPlayer EAC Transcoder Test";
    wcfg.width = 128;
    wcfg.height = 128;
    wcfg.visible = false;
    auto win_res = qiv::shell::Win32Window::create(wcfg);
    REQUIRE(win_res.has_value());
    auto sc_res = qiv::shell::D3D11SwapChain::create(win_res->hwnd(), 128, 128, false);
    REQUIRE(sc_res.has_value());

    auto tc_res = qiv::gfx::TextureTranscoder::create(sc_res->device());
    REQUIRE(tc_res.has_value());
    auto tc = std::move(*tc_res);

    const std::array<uint8_t, 16> ramp_indices = {
        0u, 1u, 2u, 3u,
        4u, 5u, 6u, 7u,
        7u, 6u, 5u, 4u,
        3u, 2u, 1u, 0u,
    };
    const std::array<uint8_t, 16> zero_indices{};

    // 1. EAC R11 UNORM -> BC4_UNORM (64x64: mixed constant boundary + gradient blocks)
    {
        constexpr uint32_t kW = 64u;
        constexpr uint32_t kH = 64u;
        std::vector<uint8_t> src;
        std::vector<float> expected(static_cast<size_t>(kW) * kH, 0.0f);
        src.reserve((kW / 4u) * (kH / 4u) * 8u);
        for (uint32_t by = 0u; by < kH / 4u; ++by) {
            for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
                std::array<uint8_t, 8> blk{};
                if ((bx + by) % 3u == 0u) {
                    // Fine constant (mult=0, tbl=14 index 0 -> mod=-4 => base=0 hits 0.0; index 4 -> mod=+3 => base=255 hits 1.0)
                    const bool full = ((bx % 2u) != 0u);
                    const uint8_t base = full ? 255u : 0u;
                    const std::array<uint8_t, 16> idx = full ? std::array<uint8_t, 16>{4u,4u,4u,4u,4u,4u,4u,4u,4u,4u,4u,4u,4u,4u,4u,4u} : zero_indices;
                    blk = make_eac_r11_block(base, 0u, 14u, idx);
                } else {
                    const uint8_t base = static_cast<uint8_t>(40u + ((bx + by * 3u) & 0x7Fu));
                    blk = make_eac_r11_block(base, 4u, 0u, ramp_indices);
                }
                src.insert(src.end(), blk.begin(), blk.end());
                const auto ref = decode_eac_r11_ref(blk, false);
                for (uint32_t y = 0u; y < 4u; ++y) {
                    for (uint32_t x = 0u; x < 4u; ++x) {
                        expected[(by * 4u + y) * kW + (bx * 4u + x)] = ref[y * 4u + x];
                    }
                }
            }
        }

        auto plan = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, kW, kH, src.size());
        REQUIRE(plan.has_value());
        auto bc_tex = tc->transcode(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_tex.has_value());
        REQUIRE(bc_tex->dxgi_format == DXGI_FORMAT_BC4_UNORM);
        REQUIRE(bc_tex->bc_bytes == 2048ULL);
        D3D11_TEXTURE2D_DESC desc{};
        bc_tex->texture->GetDesc(&desc);
        REQUIRE(desc.Format == DXGI_FORMAT_BC4_UNORM);

        const auto sampled = sample_compressed_texture_float(sc_res->device(), sc_res->context(), bc_tex->texture.Get(), kW, kH);
        float max_err = 0.0f;
        for (size_t i = 0u; i < expected.size(); ++i) {
            const float r = sampled[i * 4u + 0u];
            REQUIRE(r >= 0.0f);
            REQUIRE(r <= 1.0f);
            max_err = std::max(max_err, std::abs(r - expected[i]));
        }
        INFO("EAC R11 UNORM -> BC4_UNORM max_err=" << max_err);
        REQUIRE(max_err <= 0.035f);

        auto bc_bytes = tc->transcode_to_bc_bytes(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_bytes.has_value());
        REQUIRE(bc_bytes->size() == 2048u);
    }

    // 2. EAC R11 SNORM -> BC4_SNORM (64x64: negative/zero/positive constants including base=-128 clamp + signed gradient)
    {
        constexpr uint32_t kW = 64u;
        constexpr uint32_t kH = 64u;
        std::vector<uint8_t> src;
        std::vector<float> expected(static_cast<size_t>(kW) * kH, 0.0f);
        src.reserve((kW / 4u) * (kH / 4u) * 8u);
        bool saw_negative = false;
        bool saw_positive = false;
        for (uint32_t by = 0u; by < kH / 4u; ++by) {
            for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
                std::array<uint8_t, 8> blk{};
                if (bx == 0u && by == 0u) {
                    // Explicit base_codeword = -128 (0x80), must clamp to -127, mod=0 -> -1016/1023 (~-0.993)
                    blk = make_eac_r11_block(0x80u, 0u, 13u, zero_indices);
                } else if (bx == 1u && by == 0u) {
                    // Exact 0.0 block (base=0, mult=0, mod=0 -> 0/1023 = 0.0)
                    blk = make_eac_r11_block(0x00u, 0u, 13u, zero_indices);
                } else if (bx == 2u && by == 0u) {
                    // Exact -1.0 block (base=-127, mult=1, mod=-7 -> -1023/1023 = -1.0)
                    blk = make_eac_r11_block(static_cast<uint8_t>(static_cast<int8_t>(-127)), 1u, 15u, std::array<uint8_t, 16>{2u,2u,2u,2u,2u,2u,2u,2u,2u,2u,2u,2u,2u,2u,2u,2u});
                } else if (bx == 3u && by == 0u) {
                    // Exact +1.0 block (base=+127, mult=1, mod=+8 -> +1023/1023 = +1.0)
                    blk = make_eac_r11_block(127u, 1u, 15u, std::array<uint8_t, 16>{7u,7u,7u,7u,7u,7u,7u,7u,7u,7u,7u,7u,7u,7u,7u,7u});
                } else {
                    const int8_t sb = static_cast<int8_t>(-80 + static_cast<int>((bx + by) % 10u) * 16);
                    blk = make_eac_r11_block(static_cast<uint8_t>(sb), 3u, 0u, ramp_indices);
                }
                src.insert(src.end(), blk.begin(), blk.end());
                const auto ref = decode_eac_r11_ref(blk, true);
                for (uint32_t y = 0u; y < 4u; ++y) {
                    for (uint32_t x = 0u; x < 4u; ++x) {
                        const float v = ref[y * 4u + x];
                        if (v < -0.5f) saw_negative = true;
                        if (v > 0.5f) saw_positive = true;
                        expected[(by * 4u + y) * kW + (bx * 4u + x)] = v;
                    }
                }
            }
        }
        REQUIRE(saw_negative);
        REQUIRE(saw_positive);

        auto plan = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_SNORM_BLOCK, kW, kH, src.size());
        REQUIRE(plan.has_value());
        auto bc_tex = tc->transcode(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_tex.has_value());
        REQUIRE(bc_tex->dxgi_format == DXGI_FORMAT_BC4_SNORM);
        REQUIRE(bc_tex->bc_bytes == 2048ULL);

        const auto sampled = sample_compressed_texture_float(sc_res->device(), sc_res->context(), bc_tex->texture.Get(), kW, kH);
        // Verify exact special blocks first:
        // Block (1, 0) at x=4, y=0 -> 0.0
        REQUIRE(std::abs(sampled[4u * 4u + 0u] - 0.0f) <= 1e-4f);
        // Block (2, 0) at x=8, y=0 -> -1.0
        REQUIRE(std::abs(sampled[8u * 4u + 0u] - (-1.0f)) <= 1e-4f);
        // Block (3, 0) at x=12, y=0 -> +1.0
        REQUIRE(std::abs(sampled[12u * 4u + 0u] - 1.0f) <= 1e-4f);
        // Block (0, 0) at x=0, y=0 -> -1016/1023 (~-0.993)
        REQUIRE(std::abs(sampled[0u] - expected[0u]) <= 0.005f);

        float max_err = 0.0f;
        float min_actual = 10.0f;
        float max_actual = -10.0f;
        for (size_t i = 0u; i < expected.size(); ++i) {
            const float r = sampled[i * 4u + 0u];
            REQUIRE(r >= -1.0f);
            REQUIRE(r <= 1.0f);
            min_actual = std::min(min_actual, r);
            max_actual = std::max(max_actual, r);
            max_err = std::max(max_err, std::abs(r - expected[i]));
        }
        INFO("EAC R11 SNORM -> BC4_SNORM min=" << min_actual << " max=" << max_actual << " max_err=" << max_err);
        REQUIRE(min_actual < -0.9f);
        REQUIRE(max_actual > 0.9f);
        REQUIRE(max_err <= 0.055f);

        auto bc_bytes = tc->transcode_to_bc_bytes(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_bytes.has_value());
        REQUIRE(bc_bytes->size() == 2048u);
    }

    // 3. EAC RG11 UNORM -> BC5_UNORM (64x64 dual channel)
    {
        constexpr uint32_t kW = 64u;
        constexpr uint32_t kH = 64u;
        std::vector<uint8_t> src;
        std::vector<float> expected_r(static_cast<size_t>(kW) * kH, 0.0f);
        std::vector<float> expected_g(static_cast<size_t>(kW) * kH, 0.0f);
        src.reserve((kW / 4u) * (kH / 4u) * 16u);
        for (uint32_t by = 0u; by < kH / 4u; ++by) {
            for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
                const auto r_blk = make_eac_r11_block(static_cast<uint8_t>(32u + bx * 10u), 3u, 0u, ramp_indices);
                const auto g_blk = make_eac_r11_block(static_cast<uint8_t>(220u - by * 10u), 2u, 4u, ramp_indices);
                src.insert(src.end(), r_blk.begin(), r_blk.end());
                src.insert(src.end(), g_blk.begin(), g_blk.end());
                const auto ref_r = decode_eac_r11_ref(r_blk, false);
                const auto ref_g = decode_eac_r11_ref(g_blk, false);
                for (uint32_t y = 0u; y < 4u; ++y) {
                    for (uint32_t x = 0u; x < 4u; ++x) {
                        const size_t idx = (by * 4u + y) * kW + (bx * 4u + x);
                        expected_r[idx] = ref_r[y * 4u + x];
                        expected_g[idx] = ref_g[y * 4u + x];
                    }
                }
            }
        }

        auto plan = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11G11_UNORM_BLOCK, kW, kH, src.size());
        REQUIRE(plan.has_value());
        auto bc_tex = tc->transcode(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_tex.has_value());
        REQUIRE(bc_tex->dxgi_format == DXGI_FORMAT_BC5_UNORM);
        REQUIRE(bc_tex->bc_bytes == 4096ULL);

        const auto sampled = sample_compressed_texture_float(sc_res->device(), sc_res->context(), bc_tex->texture.Get(), kW, kH);
        float max_err = 0.0f;
        for (size_t i = 0u; i < expected_r.size(); ++i) {
            max_err = std::max(max_err, std::abs(sampled[i * 4u + 0u] - expected_r[i]));
            max_err = std::max(max_err, std::abs(sampled[i * 4u + 1u] - expected_g[i]));
        }
        INFO("EAC RG11 UNORM -> BC5_UNORM max_err=" << max_err);
        REQUIRE(max_err <= 0.03f);

        auto bc_bytes = tc->transcode_to_bc_bytes(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_bytes.has_value());
        REQUIRE(bc_bytes->size() == 4096u);
    }

    // 4. EAC RG11 SNORM -> BC5_SNORM (64x64 dual signed channels)
    {
        constexpr uint32_t kW = 64u;
        constexpr uint32_t kH = 64u;
        std::vector<uint8_t> src;
        std::vector<float> expected_r(static_cast<size_t>(kW) * kH, 0.0f);
        std::vector<float> expected_g(static_cast<size_t>(kW) * kH, 0.0f);
        src.reserve((kW / 4u) * (kH / 4u) * 16u);
        for (uint32_t by = 0u; by < kH / 4u; ++by) {
            for (uint32_t bx = 0u; bx < kW / 4u; ++bx) {
                const int8_t sr = static_cast<int8_t>(-90 + static_cast<int>(bx) * 12);
                const int8_t sg = static_cast<int8_t>(90 - static_cast<int>(by) * 12);
                const auto r_blk = make_eac_r11_block(static_cast<uint8_t>(sr), 2u, 1u, ramp_indices);
                const auto g_blk = make_eac_r11_block(static_cast<uint8_t>(sg), 2u, 2u, ramp_indices);
                src.insert(src.end(), r_blk.begin(), r_blk.end());
                src.insert(src.end(), g_blk.begin(), g_blk.end());
                const auto ref_r = decode_eac_r11_ref(r_blk, true);
                const auto ref_g = decode_eac_r11_ref(g_blk, true);
                for (uint32_t y = 0u; y < 4u; ++y) {
                    for (uint32_t x = 0u; x < 4u; ++x) {
                        const size_t idx = (by * 4u + y) * kW + (bx * 4u + x);
                        expected_r[idx] = ref_r[y * 4u + x];
                        expected_g[idx] = ref_g[y * 4u + x];
                    }
                }
            }
        }

        auto plan = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11G11_SNORM_BLOCK, kW, kH, src.size());
        REQUIRE(plan.has_value());
        auto bc_tex = tc->transcode(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_tex.has_value());
        REQUIRE(bc_tex->dxgi_format == DXGI_FORMAT_BC5_SNORM);
        REQUIRE(bc_tex->bc_bytes == 4096ULL);

        const auto sampled = sample_compressed_texture_float(sc_res->device(), sc_res->context(), bc_tex->texture.Get(), kW, kH);
        float max_err = 0.0f;
        float min_r = 10.0f;
        float min_g = 10.0f;
        for (size_t i = 0u; i < expected_r.size(); ++i) {
            const float r = sampled[i * 4u + 0u];
            const float g = sampled[i * 4u + 1u];
            REQUIRE(r >= -1.0f);
            REQUIRE(r <= 1.0f);
            REQUIRE(g >= -1.0f);
            REQUIRE(g <= 1.0f);
            min_r = std::min(min_r, r);
            min_g = std::min(min_g, g);
            max_err = std::max(max_err, std::abs(r - expected_r[i]));
            max_err = std::max(max_err, std::abs(g - expected_g[i]));
        }
        INFO("EAC RG11 SNORM -> BC5_SNORM min_r=" << min_r << " min_g=" << min_g << " max_err=" << max_err);
        REQUIRE(min_r < -0.5f);
        REQUIRE(min_g < -0.5f);
        REQUIRE(max_err <= 0.04f);

        auto bc_bytes = tc->transcode_to_bc_bytes(sc_res->context(), *plan, src.data(), src.size());
        REQUIRE(bc_bytes.has_value());
        REQUIRE(bc_bytes->size() == 4096u);
    }

    // 5. Non-multiple-of-4 & 1x1 mip-tail GPU transcode (13x17, 1x1, 3x5 — Review Focus #4)
    {
        // 13x17 EAC R11 UNORM -> 20 BC4 blocks = 160 bytes
        std::vector<uint8_t> r11_13x17;
        for (size_t i = 0u; i < 20u; ++i) {
            const auto blk = make_eac_r11_block(static_cast<uint8_t>(100u + i * 5u), 1u, 0u, ramp_indices);
            r11_13x17.insert(r11_13x17.end(), blk.begin(), blk.end());
        }
        auto p_13x17 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11_UNORM_BLOCK, 13u, 17u, r11_13x17.size());
        REQUIRE(p_13x17.has_value());
        auto b_13x17 = tc->transcode_to_bc_bytes(sc_res->context(), *p_13x17, r11_13x17.data(), r11_13x17.size());
        REQUIRE(b_13x17.has_value());
        REQUIRE(b_13x17->size() == 160u);

        // 1x1 EAC RG11 SNORM -> 1 BC5 block = 16 bytes
        const auto r_1x1 = make_eac_r11_block(static_cast<uint8_t>(static_cast<int8_t>(-64)), 0u, 13u, zero_indices);
        const auto g_1x1 = make_eac_r11_block(64u, 0u, 13u, zero_indices);
        std::vector<uint8_t> rg11_1x1;
        rg11_1x1.insert(rg11_1x1.end(), r_1x1.begin(), r_1x1.end());
        rg11_1x1.insert(rg11_1x1.end(), g_1x1.begin(), g_1x1.end());
        auto p_1x1 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_EAC_R11G11_SNORM_BLOCK, 1u, 1u, rg11_1x1.size());
        REQUIRE(p_1x1.has_value());
        auto b_1x1 = tc->transcode_to_bc_bytes(sc_res->context(), *p_1x1, rg11_1x1.data(), rg11_1x1.size());
        REQUIRE(b_1x1.has_value());
        REQUIRE(b_1x1->size() == 16u);
        auto t_1x1 = tc->transcode(sc_res->context(), *p_1x1, rg11_1x1.data(), rg11_1x1.size());
        REQUIRE(t_1x1.has_value());
        REQUIRE(t_1x1->aligned_width == 4u);
        REQUIRE(t_1x1->aligned_height == 4u);
        const auto s_1x1 = sample_compressed_texture_float(sc_res->device(), sc_res->context(), t_1x1->texture.Get(), 1u, 1u);
        REQUIRE(std::abs(s_1x1[0u] - (-512.0f / 1023.0f)) <= 0.01f);
        REQUIRE(std::abs(s_1x1[1u] - (512.0f / 1023.0f)) <= 0.01f);

        // 3x5 ASTC 8x8 -> 1 src block -> 2 BC7 blocks = 32 bytes
        const auto ve_3x5 = make_astc_void_extent_block(0x50u, 0xA0u, 0xF0u, 0xFFu);
        auto p_3x5 = qiv::gfx::validate_compressed_vk_upload(VK_FORMAT_ASTC_8x8_UNORM_BLOCK, 3u, 5u, ve_3x5.size());
        REQUIRE(p_3x5.has_value());
        auto b_3x5 = tc->transcode_to_bc_bytes(sc_res->context(), *p_3x5, ve_3x5.data(), ve_3x5.size());
        REQUIRE(b_3x5.has_value());
        REQUIRE(b_3x5->size() == 32u);
    }

    // 4 transcode() + 4 transcode_to_bc_bytes() (64x64) + 4 mip-tail calls = 12 total dispatches
    REQUIRE(tc->transcoded_count() == 12ULL);
    // All four 64x64 tests saved substantial VRAM:
    // 4 * (16384 - 2048) + 4 * (16384 - 4096) = 57344 + 49152 = 106496 bytes
    REQUIRE(tc->vram_saved_bytes() >= 106496ULL);
}

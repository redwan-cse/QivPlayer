// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <catch2/catch_test_macros.hpp>

#include "gfx/texture_transcoder.hpp"
#include "shell/d3d11_swapchain.hpp"
#include "shell/win32_window.hpp"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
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

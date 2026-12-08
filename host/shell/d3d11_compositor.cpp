// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "shell/d3d11_compositor.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace qiv::shell {

namespace {

struct alignas(16) CompositorConstants {
    float scale_x;
    float scale_y;
    float y_flip;
    float pad0;
    float inv_src_w;
    float inv_src_h;
    float downscale_x;
    float downscale_y;
};

constexpr const char* kCompositorHlsl = R"(
cbuffer Params : register(b0) {
    float2 uScale;
    float  uYFlip;
    float  uPad0;
    float2 uInvSrc;
    float2 uDownscale;
};

struct VsOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VsOut vs_main(uint vid : SV_VertexID) {
    float2 pos[4] = {
        float2(-1.0,  1.0),
        float2( 1.0,  1.0),
        float2(-1.0, -1.0),
        float2( 1.0, -1.0)
    };
    float2 uv[4] = {
        float2(0.0, 0.0),
        float2(1.0, 0.0),
        float2(0.0, 1.0),
        float2(1.0, 1.0)
    };
    VsOut o;
    o.pos = float4(pos[vid].x * uScale.x, pos[vid].y * uScale.y, 0.0, 1.0);
    float v = uv[vid].y;
    o.uv = float2(uv[vid].x, uYFlip > 0.5 ? (1.0 - v) : v);
    return o;
}

Texture2D uTex : register(t0);
SamplerState uSamp : register(s0);

float4 ps_main(VsOut i) : SV_TARGET {
    // 4-tap rotated/box supersample when downscaling high-res (1440p/4K) guest into smaller host window.
    if (uDownscale.x > 1.5 || uDownscale.y > 1.5) {
        float2 step = 0.25 * uDownscale * uInvSrc;
        float3 c = 0.25 * (
            uTex.Sample(uSamp, i.uv + float2(-step.x, -step.y)).rgb +
            uTex.Sample(uSamp, i.uv + float2( step.x, -step.y)).rgb +
            uTex.Sample(uSamp, i.uv + float2(-step.x,  step.y)).rgb +
            uTex.Sample(uSamp, i.uv + float2( step.x,  step.y)).rgb);
        return float4(c, 1.0);
    }
    return float4(uTex.Sample(uSamp, i.uv).rgb, 1.0);
}
)";

std::string format_hr(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

} // namespace

std::expected<D3D11Compositor, std::string> D3D11Compositor::create(ID3D11Device* device) {
    if (device == nullptr) {
        return std::unexpected("D3D11Compositor::create: null ID3D11Device");
    }

    D3D11Compositor out;
    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> ps_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> err_blob;

    HRESULT hr = D3DCompile(
        kCompositorHlsl,
        std::strlen(kCompositorHlsl),
        "qiv_compositor.hlsl",
        nullptr,
        nullptr,
        "vs_main",
        "vs_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &vs_blob,
        &err_blob);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("D3DCompile(vs_main)", hr));
    }

    hr = D3DCompile(
        kCompositorHlsl,
        std::strlen(kCompositorHlsl),
        "qiv_compositor.hlsl",
        nullptr,
        nullptr,
        "ps_main",
        "ps_4_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &ps_blob,
        &err_blob);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("D3DCompile(ps_main)", hr));
    }

    hr = device->CreateVertexShader(
        vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &out.vs_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreateVertexShader", hr));
    }

    hr = device->CreatePixelShader(
        ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &out.ps_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreatePixelShader", hr));
    }

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device->CreateSamplerState(&samp, &out.sampler_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreateSamplerState", hr));
    }

    D3D11_RASTERIZER_DESC rast{};
    rast.FillMode = D3D11_FILL_SOLID;
    rast.CullMode = D3D11_CULL_NONE;
    rast.DepthClipEnable = FALSE;
    hr = device->CreateRasterizerState(&rast, &out.rasterizer_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreateRasterizerState", hr));
    }

    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable = FALSE;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device->CreateBlendState(&blend, &out.blend_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreateBlendState", hr));
    }

    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = FALSE;
    ds.StencilEnable = FALSE;
    hr = device->CreateDepthStencilState(&ds, &out.depth_stencil_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreateDepthStencilState", hr));
    }

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(CompositorConstants);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device->CreateBuffer(&cb, nullptr, &out.cbuffer_);
    if (FAILED(hr)) {
        return std::unexpected(format_hr("CreateBuffer(cbuffer)", hr));
    }

    return out;
}

void D3D11Compositor::draw(
    ID3D11DeviceContext* context,
    ID3D11ShaderResourceView* srv,
    uint32_t dst_width,
    uint32_t dst_height,
    uint32_t src_width,
    uint32_t src_height,
    bool y_flip,
    IDXGIKeyedMutex* keyed_mutex,
    uint32_t dst_y_offset,
    uint32_t dst_right_inset) noexcept {
    if (context == nullptr || srv == nullptr || !vs_ || !ps_ ||
        dst_width <= dst_right_inset || dst_height <= dst_y_offset ||
        src_width == 0 || src_height == 0) {
        return;
    }

    const uint32_t view_w = dst_width - dst_right_inset;
    const uint32_t view_h = dst_height - dst_y_offset;

    bool mutex_acquired = false;
    if (keyed_mutex != nullptr) {
        if (keyed_mutex->AcquireSync(0, 100) != S_OK) {
            return;
        }
        mutex_acquired = true;
    }

    const float dst_aspect = static_cast<float>(view_w) / static_cast<float>(view_h);
    const float src_aspect = static_cast<float>(src_width) / static_cast<float>(src_height);
    CompositorConstants params{1.0f, 1.0f, y_flip ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f};
    if (src_aspect > dst_aspect) {
        params.scale_y = dst_aspect / src_aspect;
    } else if (src_aspect < dst_aspect) {
        params.scale_x = src_aspect / dst_aspect;
    }
    const float drawn_w = std::max(1.0f, static_cast<float>(view_w) * params.scale_x);
    const float drawn_h = std::max(1.0f, static_cast<float>(view_h) * params.scale_y);
    params.inv_src_w = 1.0f / static_cast<float>(src_width);
    params.inv_src_h = 1.0f / static_cast<float>(src_height);
    params.downscale_x = static_cast<float>(src_width) / drawn_w;
    params.downscale_y = static_cast<float>(src_height) / drawn_h;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(cbuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &params, sizeof(params));
        context->Unmap(cbuffer_.Get(), 0);
    }

    const bool custom_vp = (dst_y_offset > 0u || dst_right_inset > 0u);
    D3D11_VIEWPORT guest_vp{};
    guest_vp.TopLeftX = 0.0f;
    guest_vp.TopLeftY = static_cast<float>(dst_y_offset);
    guest_vp.Width = static_cast<float>(view_w);
    guest_vp.Height = static_cast<float>(view_h);
    guest_vp.MinDepth = 0.0f;
    guest_vp.MaxDepth = 1.0f;
    if (custom_vp) {
        context->RSSetViewports(1, &guest_vp);
    }

    ID3D11Buffer* cb = cbuffer_.Get();
    ID3D11SamplerState* samp = sampler_.Get();
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vs_.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &cb);
    context->PSSetShader(ps_.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &cb);
    context->PSSetSamplers(0, 1, &samp);
    context->PSSetShaderResources(0, 1, &srv);
    context->RSSetState(rasterizer_.Get());
    context->OMSetBlendState(blend_.Get(), blend_factor, 0xFFFFFFFFu);
    context->OMSetDepthStencilState(depth_stencil_.Get(), 0);

    context->Draw(4, 0);

    if (custom_vp) {
        D3D11_VIEWPORT full_vp{};
        full_vp.TopLeftX = 0.0f;
        full_vp.TopLeftY = 0.0f;
        full_vp.Width = static_cast<float>(dst_width);
        full_vp.Height = static_cast<float>(dst_height);
        full_vp.MinDepth = 0.0f;
        full_vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &full_vp);
    }

    // Unbind SRV immediately so ANGLE never encounters a D3D11 RTV/SRV bind hazard on rotation.
    ID3D11ShaderResourceView* null_srv = nullptr;
    context->PSSetShaderResources(0, 1, &null_srv);

    if (mutex_acquired) {
        (void)keyed_mutex->ReleaseSync(0);
    }
}

} // namespace qiv::shell

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstdint>
#include <expected>
#include <string>

namespace qiv::shell {

// Zero-copy D3D11 fullscreen-triangle textured blit pass compositing a guest
// ANGLE/Vulkan ID3D11ShaderResourceView directly onto the DXGI swapchain backbuffer
// underneath Dear ImGui with aspect-ratio preservation and optional Y-flip.
class D3D11Compositor {
public:
    D3D11Compositor() = default;
    ~D3D11Compositor() = default;

    D3D11Compositor(D3D11Compositor&&) noexcept = default;
    D3D11Compositor& operator=(D3D11Compositor&&) noexcept = default;
    D3D11Compositor(const D3D11Compositor&) = delete;
    D3D11Compositor& operator=(const D3D11Compositor&) = delete;

    [[nodiscard]] static std::expected<D3D11Compositor, std::string> create(ID3D11Device* device);

    void draw(
        ID3D11DeviceContext* context,
        ID3D11ShaderResourceView* srv,
        uint32_t dst_width,
        uint32_t dst_height,
        uint32_t src_width,
        uint32_t src_height,
        bool y_flip,
        IDXGIKeyedMutex* keyed_mutex = nullptr,
        uint32_t dst_y_offset = 0u,
        uint32_t dst_right_inset = 0u) noexcept;

private:
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_stencil_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbuffer_;
};

} // namespace qiv::shell

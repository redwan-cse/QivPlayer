// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace qiv::gfx {

enum class CompressedTexFormat : uint8_t {
    Etc2Rgb8 = 0,
    Etc2Srgb8,
    Etc2Rgb8PunchthroughAlpha1,
    Etc2Srgb8PunchthroughAlpha1,
    Etc2Rgba8Eac,
    Etc2Srgb8Alpha8Eac,
    Astc4x4,
    Astc4x4Srgb,
    Astc5x4,
    Astc5x4Srgb,
    Astc5x5,
    Astc5x5Srgb,
    Astc6x5,
    Astc6x5Srgb,
    Astc6x6,
    Astc6x6Srgb,
    Astc8x5,
    Astc8x5Srgb,
    Astc8x6,
    Astc8x6Srgb,
    Astc8x8,
    Astc8x8Srgb,
    Astc10x5,
    Astc10x5Srgb,
    Astc10x6,
    Astc10x6Srgb,
    Astc10x8,
    Astc10x8Srgb,
    Astc10x10,
    Astc10x10Srgb,
    Astc12x10,
    Astc12x10Srgb,
    Astc12x12,
    Astc12x12Srgb,
    EacR11Unorm,
    EacR11Snorm,
    EacRg11Unorm,
    EacRg11Snorm,
};

enum class BcTargetFormat : uint8_t {
    Bc1Unorm = 0,
    Bc1Srgb,
    Bc3Unorm,
    Bc3Srgb,
    Bc4Unorm,
    Bc4Snorm,
    Bc5Unorm,
    Bc5Snorm,
    Bc7Unorm,
    Bc7Srgb,
};

struct CompressedTexPlan {
    CompressedTexFormat src_format = CompressedTexFormat::Etc2Rgb8;
    BcTargetFormat dst_bc_format = BcTargetFormat::Bc1Unorm;
    uint32_t gl_internalformat = 0u;
    uint32_t dst_gl_format = 0u;
    uint32_t vk_format = 0u;
    uint32_t dst_vk_format = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t src_block_w = 4u;
    uint32_t src_block_h = 4u;
    uint32_t src_block_bytes = 8u;
    uint32_t src_blocks_x = 0u;
    uint32_t src_blocks_y = 0u;
    uint32_t dst_blocks_x = 0u;
    uint32_t dst_blocks_y = 0u;
    uint32_t dst_block_bytes = 8u;
    uint64_t expected_src_bytes = 0ULL;
    uint64_t dst_bc_bytes = 0ULL;
    uint64_t uncompressed_rgba8_bytes = 0ULL;
};

struct TranscodedTexture {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    BcTargetFormat format = BcTargetFormat::Bc7Unorm;
    DXGI_FORMAT dxgi_format = DXGI_FORMAT_BC7_UNORM;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t aligned_width = 0u;
    uint32_t aligned_height = 0u;
    uint64_t bc_bytes = 0ULL;
    uint64_t vram_saved_bytes = 0ULL;
};

[[nodiscard]] DXGI_FORMAT bc_target_dxgi_format(BcTargetFormat fmt) noexcept;
[[nodiscard]] uint32_t bc_target_gl_format(BcTargetFormat fmt) noexcept;
[[nodiscard]] uint32_t bc_target_vk_format(BcTargetFormat fmt) noexcept;
[[nodiscard]] uint32_t bc_block_bytes(BcTargetFormat fmt) noexcept;
[[nodiscard]] bool is_transcodable_compressed_gl_format(uint32_t gl_internalformat) noexcept;
[[nodiscard]] bool is_transcodable_compressed_vk_format(uint32_t vk_format) noexcept;

// Pure C++23 validator (no D3D11 dependency) checking dimensions (1..8192),
// block alignment, overflow-safe byte counts, and guest buffer size.
[[nodiscard]] std::expected<CompressedTexPlan, std::string> validate_compressed_upload(
    uint32_t gl_internalformat,
    uint32_t width,
    uint32_t height,
    uint32_t image_size);

// Pure C++23 validator for Vulkan compressed VkFormat uploads (ETC2, EAC, ASTC LDR).
[[nodiscard]] std::expected<CompressedTexPlan, std::string> validate_compressed_vk_upload(
    uint32_t vk_format,
    uint32_t width,
    uint32_t height,
    uint64_t payload_bytes);

// D3D11 Compute Shader (cs_5_0) transcoder turning mobile ASTC/ETC2/EAC blocks directly
// into desktop BC1/BC3/BC4/BC5/BC7 GPU textures without ever allocating uncompressed RGBA8 VRAM.
class TextureTranscoder {
public:
    static constexpr uint32_t kMaxDimension = 8192u;
    static constexpr uint64_t kMaxCompressedPayloadBytes = 64ULL * 1024ULL * 1024ULL;

    ~TextureTranscoder() = default;

    TextureTranscoder(const TextureTranscoder&) = delete;
    TextureTranscoder& operator=(const TextureTranscoder&) = delete;
    TextureTranscoder(TextureTranscoder&&) = delete;
    TextureTranscoder& operator=(TextureTranscoder&&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<TextureTranscoder>, std::string> create(
        ID3D11Device* device);

    // Transcodes compressed mobile blocks directly to a BC1/BC3/BC7 ID3D11Texture2D on GPU.
    // Zero CPU decompression, zero RGBA8 VRAM expansion.
    [[nodiscard]] std::expected<TranscodedTexture, std::string> transcode(
        ID3D11DeviceContext* ctx,
        const CompressedTexPlan& plan,
        const void* src_bytes,
        size_t src_len);

    // Transcodes compressed mobile blocks on GPU and returns the tight BC1/BC3/BC7 block
    // bytes for forwarding to GLES/ANGLE glCompressedTexImage2D / glCompressedTexSubImage2D.
    [[nodiscard]] std::expected<std::vector<uint8_t>, std::string> transcode_to_bc_bytes(
        ID3D11DeviceContext* ctx,
        const CompressedTexPlan& plan,
        const void* src_bytes,
        size_t src_len);

    // Strictly verification/test helper: runs CS_AstcDecodeRgba8 to measure raw ASTC LDR
    // decode PSNR independently of BC7 re-encoding. Production transcode() NEVER allocates
    // uncompressed RGBA8 VRAM.
    [[nodiscard]] std::expected<std::vector<uint8_t>, std::string> decode_astc_to_rgba8_for_test(
        ID3D11DeviceContext* ctx,
        const CompressedTexPlan& plan,
        const void* src_bytes,
        size_t src_len);

    [[nodiscard]] uint64_t transcoded_count() const noexcept {
        return transcoded_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t vram_saved_bytes() const noexcept {
        return vram_saved_bytes_.load(std::memory_order_acquire);
    }

private:
    TextureTranscoder() = default;

    struct TranscodeDispatchResult {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> uav_tex;
        uint32_t dst_blocks_x = 0u;
        uint32_t dst_blocks_y = 0u;
        uint32_t dst_block_bytes = 8u;
        uint64_t vram_saved_bytes = 0ULL;
    };

    [[nodiscard]] std::expected<TranscodeDispatchResult, std::string> dispatch_compute_locked(
        ID3D11DeviceContext* ctx,
        const CompressedTexPlan& plan,
        const void* src_bytes,
        size_t src_len);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_etc2_to_bc1_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_etc2_eac_to_bc3_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_eac_to_bc4_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_eac_to_bc5_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_astc_to_bc7_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_astc_decode_rgba8_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbuffer_;

    std::mutex mutex_;
    std::atomic<uint64_t> transcoded_count_{0ULL};
    std::atomic<uint64_t> vram_saved_bytes_{0ULL};
};

} // namespace qiv::gfx

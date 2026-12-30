// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "devices/qiv_video_backend.hpp"
#include "gfx/video_cb_importer.hpp"

#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>

namespace qiv::gfx {

// Hardware video decode (H.264/HEVC/VP9/AV1) & encode (H.264/HEVC) host backend
// backed by Windows D3D11VA + runtime-loaded Media Foundation (IMFDXGIDeviceManager)
// on the exact DXGI adapter LUID used by AngleBackend.
// Decodes and encodes ColorBuffer surfaces strictly GPU-to-GPU (0 CPU readbacks)
// via ID3D11VideoProcessor + keyed-mutex NT-handle shared textures.
class MfD3D11VideoBackend final : public qiv::devices::IVideoCodecBackend {
public:
    ~MfD3D11VideoBackend() override;

    MfD3D11VideoBackend(const MfD3D11VideoBackend&) = delete;
    MfD3D11VideoBackend& operator=(const MfD3D11VideoBackend&) = delete;
    MfD3D11VideoBackend(MfD3D11VideoBackend&&) = delete;
    MfD3D11VideoBackend& operator=(MfD3D11VideoBackend&&) = delete;

    static constexpr uint32_t kEncoderInputPoolSize = 12u;

    [[nodiscard]] static bool is_warp_or_software_adapter(const DXGI_ADAPTER_DESC1& desc) noexcept;
    [[nodiscard]] static bool should_release_keyed_mutex_on_error(HRESULT acquire_hr) noexcept;
    [[nodiscard]] static bool codec_has_d3d11_decoder_profile(
        uint32_t codec_id,
        std::span<const GUID> available_profiles) noexcept;
    [[nodiscard]] static DXGI_COLOR_SPACE_TYPE select_dxgi_ycbcr_color_space(
        uint32_t color_aspect) noexcept;

    [[nodiscard]] static std::expected<std::unique_ptr<MfD3D11VideoBackend>, std::string> create(
        IVideoColorBufferImporter* cb_importer,
        LUID adapter_luid);

    [[nodiscard]] uint32_t supported_codecs_mask() const noexcept override;
    [[nodiscard]] int32_t create_session(
        uint32_t session_id,
        const qiv::devices::VideoCreateParams& params) override;
    void destroy_session(uint32_t session_id) noexcept override;
    [[nodiscard]] qiv::devices::VideoSubmitResult configure_session(
        uint32_t session_id,
        const qiv::devices::VideoSubmitRequest& req) override;
    [[nodiscard]] qiv::devices::VideoSubmitResult submit_decode(
        uint32_t session_id,
        const qiv::devices::VideoSubmitRequest& req) override;
    [[nodiscard]] qiv::devices::VideoSubmitResult submit_encode(
        uint32_t session_id,
        const qiv::devices::VideoSubmitRequest& req) override;
    [[nodiscard]] qiv::devices::VideoSubmitResult flush_session(uint32_t session_id) override;
    [[nodiscard]] qiv::devices::VideoSubmitResult drain_session(
        uint32_t session_id,
        const qiv::devices::VideoSubmitRequest& req) override;

    [[nodiscard]] uint32_t live_sessions() const noexcept override;
    [[nodiscard]] uint32_t live_surfaces() const noexcept override;
    void shutdown() noexcept override;

private:
    struct Impl;
    explicit MfD3D11VideoBackend(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace qiv::gfx

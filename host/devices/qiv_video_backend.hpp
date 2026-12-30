// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_video_abi.h>

#include <array>
#include <cstdint>
#include <span>

namespace qiv::devices {

struct VideoCreateParams {
    uint32_t codec_id = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t bitrate_bps = 0u;
    uint32_t fps = 30u;
    uint32_t intra_period = 30u;
    uint32_t color_aspect = QIV_VIDEO_COLOR_BT709;
    uint32_t flags = 0u;
};

struct VideoSubmitRequest {
    uint32_t opcode = 0u;
    uint32_t flags = 0u;
    uint32_t color_buffer_id = 0u;
    std::array<uint8_t, QIV_VIDEO_TOKEN_BYTES> cb_token{};
    std::span<const uint8_t> in_bytes;
    std::span<uint8_t> out_buffer;
    uint64_t pts_us = 0ULL;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t bitrate_bps = 0u;
    uint32_t fps = 0u;
    uint32_t intra_period = 0u;
    uint32_t color_aspect = 0u;
};

struct VideoSubmitResult {
    int32_t status = QIV_VIDEO_STATUS_OK;
    uint32_t out_flags = 0u;
    uint32_t out_bytes = 0u;
    uint32_t coded_width = 0u;
    uint32_t coded_height = 0u;
    uint16_t crop_left = 0u;
    uint16_t crop_top = 0u;
    uint16_t crop_right = 0u;
    uint16_t crop_bottom = 0u;
    uint64_t pts_us = 0ULL;
    uint32_t color_aspect = 0u;
};

// Pure abstract hardware video codec host backend injected into QivVideoDevice
// (breaks any circular dependency between qiv_devices and qiv_gfx, and enables
// deterministic ~[hw] unit testing of QivVideoDevice).
class IVideoCodecBackend {
public:
    virtual ~IVideoCodecBackend() = default;

    [[nodiscard]] virtual uint32_t supported_codecs_mask() const noexcept = 0;
    [[nodiscard]] virtual int32_t create_session(uint32_t session_id, const VideoCreateParams& params) = 0;
    virtual void destroy_session(uint32_t session_id) noexcept = 0;
    [[nodiscard]] virtual VideoSubmitResult configure_session(
        uint32_t session_id,
        const VideoSubmitRequest& req) = 0;
    [[nodiscard]] virtual VideoSubmitResult submit_decode(
        uint32_t session_id,
        const VideoSubmitRequest& req) = 0;
    [[nodiscard]] virtual VideoSubmitResult submit_encode(
        uint32_t session_id,
        const VideoSubmitRequest& req) = 0;
    [[nodiscard]] virtual VideoSubmitResult flush_session(uint32_t session_id) = 0;
    [[nodiscard]] virtual VideoSubmitResult drain_session(
        uint32_t session_id,
        const VideoSubmitRequest& req) = 0;

    [[nodiscard]] virtual uint32_t live_sessions() const noexcept = 0;
    [[nodiscard]] virtual uint32_t live_surfaces() const noexcept = 0;
    virtual void shutdown() noexcept = 0;
};

} // namespace qiv::devices

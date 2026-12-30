// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "../gralloc/qiv_gralloc_handle.h"

#include <qiv/abi/qiv_video_abi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace qiv::codec2 {

struct QivC2CodecDescriptor {
    uint32_t codec_id = 0u;
    uint32_t cap_bit = 0u;
    const char* name = "";
    const char* media_type = "";
    bool is_encoder = false;
    uint32_t rank = 0x80u;
};

inline constexpr std::array<QivC2CodecDescriptor, QIV_VIDEO_CODEC_COUNT> kQivC2AllCodecs = {{
    {QIV_VIDEO_CODEC_ID_AVC_DEC,  QIV_VIDEO_CODEC_AVC_DEC,  "c2.qiv.avc.decoder",  "video/avc",           false, 0x80u},
    {QIV_VIDEO_CODEC_ID_HEVC_DEC, QIV_VIDEO_CODEC_HEVC_DEC, "c2.qiv.hevc.decoder", "video/hevc",          false, 0x80u},
    {QIV_VIDEO_CODEC_ID_VP9_DEC,  QIV_VIDEO_CODEC_VP9_DEC,  "c2.qiv.vp9.decoder",  "video/x-vnd.on2.vp9", false, 0x80u},
    {QIV_VIDEO_CODEC_ID_AV1_DEC,  QIV_VIDEO_CODEC_AV1_DEC,  "c2.qiv.av1.decoder",  "video/av01",          false, 0x80u},
    {QIV_VIDEO_CODEC_ID_AVC_ENC,  QIV_VIDEO_CODEC_AVC_ENC,  "c2.qiv.avc.encoder",  "video/avc",           true,  0x80u},
    {QIV_VIDEO_CODEC_ID_HEVC_ENC, QIV_VIDEO_CODEC_HEVC_ENC, "c2.qiv.hevc.encoder", "video/hevc",          true,  0x80u},
}};

[[nodiscard]] inline std::vector<QivC2CodecDescriptor> qiv_c2_list_enabled_codecs(
    uint32_t supported_codecs_mask) {
    std::vector<QivC2CodecDescriptor> out;
    out.reserve(kQivC2AllCodecs.size());
    for (const auto& desc : kQivC2AllCodecs) {
        if ((supported_codecs_mask & desc.cap_bit) != 0u) {
            out.push_back(desc);
        }
    }
    return out;
}

[[nodiscard]] inline const QivC2CodecDescriptor* qiv_c2_find_codec_by_name(
    std::string_view name,
    uint32_t supported_codecs_mask) noexcept {
    for (const auto& desc : kQivC2AllCodecs) {
        if ((supported_codecs_mask & desc.cap_bit) != 0u && name == desc.name) {
            return &desc;
        }
    }
    return nullptr;
}

// Safely unpacks a raw Android native_handle_t layout (where data[0..num_fds-1] are fds and
// data[num_fds..num_fds+num_ints-1] are the 12 ints starting at QivGrallocHandle::magic) into a
// validated QivGrallocHandle struct. Handles both num_fds == 0 (GPU-only) and num_fds == 1.
[[nodiscard]] inline bool qiv_c2_unpack_gralloc_handle(
    int32_t version,
    int32_t num_fds,
    int32_t num_ints,
    const int32_t* data,
    QivGrallocHandle& out) noexcept {
    if (data == nullptr || num_ints != QIV_GRALLOC_HANDLE_NUM_INTS ||
        (num_fds != 0 && num_fds != 1)) {
        return false;
    }
    std::memset(&out, 0, sizeof(out));
    out.version = version;
    out.num_fds = num_fds;
    out.num_ints = num_ints;
    out.shadow_fd = (num_fds == 1) ? data[0] : -1;
    std::memcpy(&out.magic, &data[num_fds], static_cast<size_t>(num_ints) * sizeof(uint32_t));
    return qiv_gralloc_handle_is_valid(&out);
}

// Extracts Annex-B parameter-set NALUs (H.264 SPS=7, PPS=8; HEVC VPS=32, SPS=33, PPS=34)
// from an encoded access unit so Codec2 encoders can emit C2StreamInitDataInfo::output (CSD).
[[nodiscard]] inline std::vector<uint8_t> qiv_c2_extract_annexb_csd(
    std::span<const uint8_t> bitstream,
    bool is_hevc) {
    struct NalSpan {
        size_t sc_pos;
        size_t hdr_pos;
        size_t end_pos;
    };
    std::vector<NalSpan> nals;
    const size_t n = bitstream.size();
    size_t i = 0u;
    while (i + 3u < n) {
        size_t sc_len = 0u;
        if (bitstream[i] == 0u && bitstream[i + 1u] == 0u && bitstream[i + 2u] == 1u) {
            sc_len = 3u;
        } else if (i + 4u <= n && bitstream[i] == 0u && bitstream[i + 1u] == 0u &&
                   bitstream[i + 2u] == 0u && bitstream[i + 3u] == 1u) {
            sc_len = 4u;
        }
        if (sc_len > 0u) {
            if (!nals.empty()) {
                nals.back().end_pos = i;
            }
            nals.push_back(NalSpan{i, i + sc_len, n});
            i += sc_len;
        } else {
            ++i;
        }
    }

    std::vector<uint8_t> csd;
    for (const auto& nal : nals) {
        if (nal.hdr_pos >= nal.end_pos) {
            continue;
        }
        const uint8_t b0 = bitstream[nal.hdr_pos];
        bool is_param_set = false;
        if (!is_hevc) {
            const uint8_t nal_type = static_cast<uint8_t>(b0 & 0x1Fu);
            is_param_set = (nal_type == 7u || nal_type == 8u);
        } else {
            const uint8_t nal_type = static_cast<uint8_t>((b0 >> 1u) & 0x3Fu);
            is_param_set = (nal_type == 32u || nal_type == 33u || nal_type == 34u);
        }
        if (is_param_set) {
            const auto* begin = bitstream.data() + nal.sc_pos;
            const auto* end = bitstream.data() + nal.end_pos;
            csd.insert(csd.end(), begin, end);
        }
    }
    return csd;
}

struct QivC2VisibleDims {
    uint32_t width = 0u;
    uint32_t height = 0u;
};

// Computes the tightly cropped visible dimensions produced by the host D3D11 video backend
// (both Surface mode and QIV_VIDEO_FLAG_CPU_YUV_OUT mode crop coded_w x coded_h to
// [crop_left..crop_right, crop_top..crop_bottom], e.g. 1920x1088 -> 1920x1080, 640x368 -> 640x360).
[[nodiscard]] inline QivC2VisibleDims qiv_c2_visible_dims(
    uint32_t coded_w,
    uint32_t coded_h,
    uint16_t crop_left,
    uint16_t crop_top,
    uint16_t crop_right,
    uint16_t crop_bottom,
    uint32_t fallback_w,
    uint32_t fallback_h) noexcept {
    const uint32_t base_w = (coded_w >= QIV_VIDEO_MIN_DIM && coded_w <= QIV_VIDEO_MAX_WIDTH)
        ? coded_w : fallback_w;
    const uint32_t base_h = (coded_h >= QIV_VIDEO_MIN_DIM && coded_h <= QIV_VIDEO_MAX_HEIGHT)
        ? coded_h : fallback_h;
    uint32_t vis_w = (crop_right > crop_left)
        ? static_cast<uint32_t>(crop_right - crop_left) : base_w;
    uint32_t vis_h = (crop_bottom > crop_top)
        ? static_cast<uint32_t>(crop_bottom - crop_top) : base_h;
    if (vis_w < QIV_VIDEO_MIN_DIM || vis_w > QIV_VIDEO_MAX_WIDTH) {
        vis_w = base_w;
    }
    if (vis_h < QIV_VIDEO_MIN_DIM || vis_h > QIV_VIDEO_MAX_HEIGHT) {
        vis_h = base_h;
    }
    return QivC2VisibleDims{vis_w, vis_h};
}

// Determines whether a guest Codec2 component should retry submitting the current input
// packet due to host async MFT backpressure (EAGAIN or OUTPUT_READY + INPUT_NOT_CONSUMED).
[[nodiscard]] constexpr bool qiv_c2_should_retry_submit(
    int32_t status,
    uint32_t out_flags,
    uint32_t attempt,
    uint32_t max_attempts) noexcept {
    if (attempt >= max_attempts) {
        return false;
    }
    if (status == QIV_VIDEO_STATUS_EAGAIN) {
        return true;
    }
    return (status == QIV_VIDEO_STATUS_OK) &&
           ((out_flags & QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED) != 0u);
}

// Overflow-safe YUV420 (NV12/NV21/I420) destination plane stride bounds check before writing
// decoded chroma samples into a Codec2 C2GraphicView.
[[nodiscard]] constexpr bool qiv_c2_validate_yuv420_strides(
    uint32_t copy_w,
    uint32_t copy_h,
    int32_t y_row_inc,
    int32_t u_row_inc,
    int32_t v_row_inc,
    int32_t u_col_inc,
    int32_t v_col_inc) noexcept {
    if (copy_w == 0u || copy_h == 0u) {
        return false;
    }
    if (y_row_inc <= 0 || u_row_inc <= 0 || v_row_inc <= 0 || u_col_inc <= 0 || v_col_inc <= 0) {
        return false;
    }
    if (static_cast<uint64_t>(y_row_inc) < static_cast<uint64_t>(copy_w)) {
        return false;
    }
    const uint64_t chroma_w = (static_cast<uint64_t>(copy_w) + 1ULL) / 2ULL;
    const uint64_t min_u_row = (chroma_w - 1ULL) * static_cast<uint64_t>(u_col_inc) + 1ULL;
    const uint64_t min_v_row = (chroma_w - 1ULL) * static_cast<uint64_t>(v_col_inc) + 1ULL;
    return static_cast<uint64_t>(u_row_inc) >= min_u_row &&
           static_cast<uint64_t>(v_row_inc) >= min_v_row;
}

} // namespace qiv::codec2

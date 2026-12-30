// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_bus_abi.h>
#include <qiv/abi/qiv_video_abi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>

namespace qiv::video {

[[nodiscard]] constexpr bool is_encoder_codec(uint32_t codec_id) noexcept {
    return codec_id == QIV_VIDEO_CODEC_ID_AVC_ENC || codec_id == QIV_VIDEO_CODEC_ID_HEVC_ENC;
}

[[nodiscard]] constexpr bool is_valid_codec_id(uint32_t codec_id) noexcept {
    return codec_id < QIV_VIDEO_CODEC_COUNT;
}

[[nodiscard]] constexpr uint32_t codec_bit(uint32_t codec_id) noexcept {
    return is_valid_codec_id(codec_id) ? (1u << codec_id) : 0u;
}

[[nodiscard]] constexpr bool is_valid_dimensions(uint32_t width, uint32_t height) noexcept {
    if (width < QIV_VIDEO_MIN_DIM || height < QIV_VIDEO_MIN_DIM) {
        return false;
    }
    if (width > QIV_VIDEO_MAX_WIDTH || height > QIV_VIDEO_MAX_HEIGHT) {
        return false;
    }
    return ((width & 1u) == 0u) && ((height & 1u) == 0u);
}

[[nodiscard]] constexpr bool token_is_zero(const uint8_t (&token)[QIV_VIDEO_TOKEN_BYTES]) noexcept {
    uint8_t acc = 0u;
    for (uint8_t b : token) {
        acc = static_cast<uint8_t>(acc | b);
    }
    return acc == 0u;
}

[[nodiscard]] constexpr uint32_t compute_nv12_size(uint32_t width, uint32_t height) noexcept {
    if (!is_valid_dimensions(width, height)) {
        return 0u;
    }
    const uint64_t y_bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    const uint64_t uv_bytes = y_bytes / 2ULL;
    const uint64_t total = y_bytes + uv_bytes;
    if (total == 0ULL || total > QIV_VIDEO_MAX_RAW_YUV_BYTES) {
        return 0u;
    }
    return static_cast<uint32_t>(total);
}

struct VideoCropRect {
    uint16_t left = 0u;
    uint16_t top = 0u;
    uint16_t right = 0u;
    uint16_t bottom = 0u;
};

// Overflow-safe, NV12 4:2:0 even-aligned display-aperture crop clamping.
[[nodiscard]] constexpr VideoCropRect clamp_video_crop_rect(
    uint32_t coded_w,
    uint32_t coded_h,
    int64_t off_x,
    int64_t off_y,
    int64_t area_w,
    int64_t area_h) noexcept {
    const uint32_t safe_w = (coded_w <= QIV_VIDEO_MAX_WIDTH) ? (coded_w & ~1u) : QIV_VIDEO_MAX_WIDTH;
    const uint32_t safe_h = (coded_h <= QIV_VIDEO_MAX_HEIGHT) ? (coded_h & ~1u) : QIV_VIDEO_MAX_HEIGHT;
    if (safe_w < QIV_VIDEO_MIN_DIM || safe_h < QIV_VIDEO_MIN_DIM) {
        return VideoCropRect{};
    }
    const VideoCropRect full{0u, 0u, static_cast<uint16_t>(safe_w), static_cast<uint16_t>(safe_h)};

    if (area_w <= 0 || area_h <= 0 || off_x >= static_cast<int64_t>(safe_w) ||
        off_y >= static_cast<int64_t>(safe_h)) {
        return full;
    }
    const uint64_t clamped_l = (off_x > 0) ? (static_cast<uint64_t>(off_x) & ~1ULL) : 0ULL;
    const uint64_t clamped_t = (off_y > 0) ? (static_cast<uint64_t>(off_y) & ~1ULL) : 0ULL;
    const uint64_t aw = static_cast<uint64_t>(area_w);
    const uint64_t ah = static_cast<uint64_t>(area_h);

    const uint64_t max_w = static_cast<uint64_t>(safe_w) - clamped_l;
    const uint64_t max_h = static_cast<uint64_t>(safe_h) - clamped_t;
    const uint64_t vis_w = std::min(max_w, aw) & ~1ULL;
    const uint64_t vis_h = std::min(max_h, ah) & ~1ULL;
    if (vis_w < QIV_VIDEO_MIN_DIM || vis_h < QIV_VIDEO_MIN_DIM) {
        return full;
    }
    return VideoCropRect{
        static_cast<uint16_t>(clamped_l),
        static_cast<uint16_t>(clamped_t),
        static_cast<uint16_t>(clamped_l + vis_w),
        static_cast<uint16_t>(clamped_t + vis_h),
    };
}

// Bounds-checked strided NV12 crop copy supporting padded IMF2DBuffer / D3D11 pitches.
[[nodiscard]] inline bool copy_strided_nv12_crop(
    std::span<const uint8_t> src_y,
    uint32_t src_y_pitch,
    std::span<const uint8_t> src_uv,
    uint32_t src_uv_pitch,
    uint32_t coded_w,
    uint32_t coded_h,
    uint32_t crop_l,
    uint32_t crop_t,
    uint32_t crop_r,
    uint32_t crop_b,
    std::span<uint8_t> dst,
    uint32_t& out_bytes) noexcept {
    out_bytes = 0u;
    if (!is_valid_dimensions(coded_w, coded_h)) {
        return false;
    }
    if (src_y_pitch < coded_w || src_uv_pitch < coded_w) {
        return false;
    }
    if ((crop_l & 1u) != 0u || (crop_t & 1u) != 0u || (crop_r & 1u) != 0u || (crop_b & 1u) != 0u) {
        return false;
    }
    if (crop_r <= crop_l || crop_b <= crop_t || crop_r > coded_w || crop_b > coded_h) {
        return false;
    }
    const uint32_t crop_w = crop_r - crop_l;
    const uint32_t crop_h = crop_b - crop_t;
    const uint32_t nv12_bytes = compute_nv12_size(crop_w, crop_h);
    if (nv12_bytes == 0u || dst.size() < nv12_bytes) {
        return false;
    }

    const uint64_t last_y_end =
        static_cast<uint64_t>(crop_b - 1u) * static_cast<uint64_t>(src_y_pitch) + crop_r;
    const uint64_t last_uv_row = static_cast<uint64_t>((crop_b / 2u) - 1u);
    const uint64_t last_uv_end = last_uv_row * static_cast<uint64_t>(src_uv_pitch) + crop_r;
    if (last_y_end > src_y.size() || last_uv_end > src_uv.size()) {
        return false;
    }

    uint8_t* dst_y = dst.data();
    for (uint32_t y = 0u; y < crop_h; ++y) {
        const size_t src_off =
            static_cast<size_t>(crop_t + y) * static_cast<size_t>(src_y_pitch) + crop_l;
        std::memcpy(dst_y + static_cast<size_t>(y) * crop_w, src_y.data() + src_off, crop_w);
    }

    uint8_t* dst_uv = dst.data() + static_cast<size_t>(crop_w) * crop_h;
    const uint32_t chroma_h = crop_h / 2u;
    const uint32_t uv_top = crop_t / 2u;
    for (uint32_t y = 0u; y < chroma_h; ++y) {
        const size_t src_off =
            static_cast<size_t>(uv_top + y) * static_cast<size_t>(src_uv_pitch) + crop_l;
        std::memcpy(dst_uv + static_cast<size_t>(y) * crop_w, src_uv.data() + src_off, crop_w);
    }

    out_bytes = nv12_bytes;
    return true;
}

[[nodiscard]] constexpr int32_t validate_create_req(
    const QivVideoReq& req,
    uint32_t supported_codecs_mask) noexcept {
    if (req.opcode != QIV_VIDEO_OP_CREATE_SESSION) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    if (!is_valid_codec_id(req.codec_id)) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    if (!is_valid_dimensions(req.width, req.height)) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    if ((supported_codecs_mask & codec_bit(req.codec_id)) == 0u) {
        return QIV_VIDEO_STATUS_ENODEV;
    }
    if (req.fps > 240u) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    if (req.bitrate_bps > 200'000'000u) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    return QIV_VIDEO_STATUS_OK;
}

[[nodiscard]] constexpr int32_t validate_submit_req(const QivVideoReq& req) noexcept {
    if (req.session_id == 0u) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    if (req.opcode != QIV_VIDEO_OP_SUBMIT_DECODE &&
        req.opcode != QIV_VIDEO_OP_SUBMIT_ENCODE &&
        req.opcode != QIV_VIDEO_OP_CONFIGURE &&
        req.opcode != QIV_VIDEO_OP_FLUSH &&
        req.opcode != QIV_VIDEO_OP_DRAIN) {
        return QIV_VIDEO_STATUS_EINVAL;
    }

    if (req.opcode == QIV_VIDEO_OP_CONFIGURE) {
        if (req.width != 0u || req.height != 0u) {
            if (!is_valid_dimensions(req.width, req.height)) {
                return QIV_VIDEO_STATUS_EINVAL;
            }
        }
        if (req.fps > 240u || req.bitrate_bps > 200'000'000u) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
        return (req.sg_page_count == 0u && req.payload_bytes == 0u && req.out_capacity_bytes == 0u)
                   ? QIV_VIDEO_STATUS_OK
                   : QIV_VIDEO_STATUS_EINVAL;
    }

    if (req.opcode == QIV_VIDEO_OP_FLUSH) {
        return (req.sg_page_count == 0u && req.payload_bytes == 0u && req.out_capacity_bytes == 0u)
                   ? QIV_VIDEO_STATUS_OK
                   : QIV_VIDEO_STATUS_EINVAL;
    }

    if (req.color_buffer_id != 0u && token_is_zero(req.cb_token)) {
        return QIV_VIDEO_STATUS_EACCES;
    }

    const bool cpu_yuv_out = (req.flags & QIV_VIDEO_FLAG_CPU_YUV_OUT) != 0u;
    const bool cpu_yuv_in = (req.flags & QIV_VIDEO_FLAG_CPU_YUV_IN) != 0u;

    const uint32_t max_in = (req.opcode == QIV_VIDEO_OP_SUBMIT_ENCODE && cpu_yuv_in)
                                ? QIV_VIDEO_MAX_RAW_YUV_BYTES
                                : QIV_VIDEO_MAX_COMPRESSED_BYTES;
    const uint32_t max_out = ((req.opcode == QIV_VIDEO_OP_SUBMIT_DECODE || req.opcode == QIV_VIDEO_OP_DRAIN) && cpu_yuv_out)
                                 ? QIV_VIDEO_MAX_RAW_YUV_BYTES
                                 : QIV_VIDEO_MAX_COMPRESSED_BYTES;

    if (req.payload_bytes > max_in || req.out_capacity_bytes > max_out) {
        return QIV_VIDEO_STATUS_EINVAL;
    }

    if (req.opcode == QIV_VIDEO_OP_SUBMIT_DECODE) {
        if (cpu_yuv_out) {
            if (req.color_buffer_id != 0u) {
                return QIV_VIDEO_STATUS_EINVAL;
            }
        } else if (req.color_buffer_id == 0u && (req.flags & (QIV_VIDEO_FLAG_CODEC_CONFIG | QIV_VIDEO_FLAG_EOS)) == 0u) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
    } else if (req.opcode == QIV_VIDEO_OP_SUBMIT_ENCODE) {
        if (cpu_yuv_in) {
            if (req.color_buffer_id != 0u || req.payload_bytes == 0u) {
                return QIV_VIDEO_STATUS_EINVAL;
            }
        } else if (req.color_buffer_id == 0u && (req.flags & QIV_VIDEO_FLAG_EOS) == 0u) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
        if (req.out_capacity_bytes == 0u && (req.flags & QIV_VIDEO_FLAG_EOS) == 0u) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
    }

    const uint32_t transfer_bytes = (req.payload_bytes > req.out_capacity_bytes)
                                        ? req.payload_bytes
                                        : req.out_capacity_bytes;
    if (transfer_bytes == 0u) {
        return (req.sg_page_count == 0u) ? QIV_VIDEO_STATUS_OK : QIV_VIDEO_STATUS_EINVAL;
    }

    if (req.sg_slot >= QIV_VIDEO_SG_SLOT_COUNT) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    const uint32_t expected_pages = static_cast<uint32_t>((static_cast<uint64_t>(transfer_bytes) + 4095ULL) / 4096ULL);
    if (expected_pages == 0u || expected_pages > QIV_VIDEO_MAX_SG_PAGES || req.sg_page_count != expected_pages) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    return QIV_VIDEO_STATUS_OK;
}

[[nodiscard]] constexpr bool is_valid_guest_ram_page_gpa(uint64_t gpa) noexcept {
    if (gpa == 0ULL || (gpa & 0xFFFULL) != 0ULL) {
        return false;
    }
    // Reject low bootstrap/BIOS area (< 1 MiB) and the 3 GiB..4 GiB MMIO/ASG hole.
    if (gpa < 0x00100000ULL) {
        return false;
    }
    if (gpa >= QIV_GPA_LOW_RAM_LIMIT && gpa < QIV_GPA_HIGH_RAM_BASE) {
        return false;
    }
    // Guard against 4 KiB page wrap-around near UINT64_MAX.
    if (gpa > UINT64_MAX - 4096ULL) {
        return false;
    }
    return true;
}

[[nodiscard]] inline int32_t validate_sg_page_list(
    std::span<const uint64_t> page_gpas,
    uint32_t transfer_bytes) noexcept {
    if (transfer_bytes == 0u) {
        return page_gpas.empty() ? QIV_VIDEO_STATUS_OK : QIV_VIDEO_STATUS_EINVAL;
    }
    if (transfer_bytes > QIV_VIDEO_MAX_RAW_YUV_BYTES) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    const uint64_t needed_pages = (static_cast<uint64_t>(transfer_bytes) + 4095ULL) / 4096ULL;
    if (needed_pages == 0ULL || needed_pages > QIV_VIDEO_MAX_SG_PAGES || page_gpas.size() != needed_pages) {
        return QIV_VIDEO_STATUS_EINVAL;
    }
    for (uint64_t gpa : page_gpas) {
        if (!is_valid_guest_ram_page_gpa(gpa)) {
            return QIV_VIDEO_STATUS_EINVAL;
        }
    }
    return QIV_VIDEO_STATUS_OK;
}

[[nodiscard]] constexpr bool is_system_uid(uint32_t uid) noexcept {
    return (uid % 100000u) < 10000u;
}

[[nodiscard]] constexpr uint32_t charged_video_uid(uint32_t caller_uid, uint32_t on_behalf_uid) noexcept {
    return (is_system_uid(caller_uid) && on_behalf_uid != 0u) ? on_behalf_uid : caller_uid;
}

// Per-UID + global hardware codec session quota tracker (prevents a single app UID from
// exhausting consumer GPU NVENC/NVDEC session limits).
class VideoSessionQuota {
public:
    struct Limits {
        uint32_t total = QIV_VIDEO_MAX_SESSIONS;
        uint32_t per_app_decoders = QIV_VIDEO_MAX_APP_DEC_SESSIONS;
        uint32_t per_app_encoders = QIV_VIDEO_MAX_APP_ENC_SESSIONS;
    };

    VideoSessionQuota() noexcept = default;
    explicit VideoSessionQuota(Limits limits) noexcept : limits_(limits) {}

    [[nodiscard]] bool try_acquire(uint32_t caller_uid, uint32_t on_behalf_uid, bool is_encoder) {
        if (total_ >= limits_.total) {
            return false;
        }
        const uint32_t uid = charged_video_uid(caller_uid, on_behalf_uid);
        auto& entry = per_uid_[uid];
        if (!is_system_uid(uid)) {
            const uint32_t cur = is_encoder ? entry.encoders : entry.decoders;
            const uint32_t cap = is_encoder ? limits_.per_app_encoders : limits_.per_app_decoders;
            if (cur >= cap) {
                if (entry.decoders == 0u && entry.encoders == 0u) {
                    per_uid_.erase(uid);
                }
                return false;
            }
        }
        if (is_encoder) {
            ++entry.encoders;
        } else {
            ++entry.decoders;
        }
        ++total_;
        return true;
    }

    void release(uint32_t caller_uid, uint32_t on_behalf_uid, bool is_encoder) noexcept {
        const uint32_t uid = charged_video_uid(caller_uid, on_behalf_uid);
        const auto it = per_uid_.find(uid);
        if (it == per_uid_.end()) {
            return;
        }
        uint32_t& field = is_encoder ? it->second.encoders : it->second.decoders;
        if (field == 0u) {
            return;
        }
        --field;
        if (total_ > 0u) {
            --total_;
        }
        if (it->second.decoders == 0u && it->second.encoders == 0u) {
            per_uid_.erase(it);
        }
    }

    void clear() noexcept {
        per_uid_.clear();
        total_ = 0u;
    }

    [[nodiscard]] uint32_t total_sessions() const noexcept { return total_; }
    [[nodiscard]] uint32_t uid_decoders(uint32_t uid) const noexcept {
        const auto it = per_uid_.find(uid);
        return (it == per_uid_.end()) ? 0u : it->second.decoders;
    }
    [[nodiscard]] uint32_t uid_encoders(uint32_t uid) const noexcept {
        const auto it = per_uid_.find(uid);
        return (it == per_uid_.end()) ? 0u : it->second.encoders;
    }

private:
    struct UidCounts {
        uint32_t decoders = 0u;
        uint32_t encoders = 0u;
    };

    Limits limits_{};
    uint32_t total_ = 0u;
    std::unordered_map<uint32_t, UidCounts> per_uid_;
};

} // namespace qiv::video

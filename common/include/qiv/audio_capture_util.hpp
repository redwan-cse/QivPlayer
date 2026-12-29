// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_ring.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace qiv::audio {

[[nodiscard]] inline bool compute_effective_audio_mute(
    bool manual_muted,
    bool minimized_muted) noexcept {
    return manual_muted || minimized_muted;
}

[[nodiscard]] inline bool validate_audio_ring_span(
    uint32_t offset,
    uint32_t size,
    uint64_t ring_total_size) noexcept {
    if ((offset % QIV_CACHE_LINE_SIZE) != 0u) {
        return false;
    }
    if (size <= sizeof(QivRingHeader)) {
        return false;
    }
    const uint32_t data_cap = size - static_cast<uint32_t>(sizeof(QivRingHeader));
    if (!qiv::abi::SpscRingView::is_power_of_two(data_cap)) {
        return false;
    }
    const uint64_t off64 = offset;
    const uint64_t size64 = size;
    if (off64 > ring_total_size || size64 > ring_total_size - off64) {
        return false;
    }
    return true;
}

[[nodiscard]] inline bool validate_audio_control_page(
    const QivAudioControlPage& ctrl,
    uint64_t ring_total_size) noexcept {
    if (ctrl.magic != QIV_AUDIO_MAGIC || ctrl.version != QIV_AUDIO_VERSION) {
        return false;
    }
    if (!validate_audio_ring_span(ctrl.g2h_ring_offset, ctrl.g2h_ring_size, ring_total_size)) {
        return false;
    }
    const bool has_capture =
        ((ctrl.features & QIV_AUDIO_FEAT_CAPTURE) != 0u) || (ctrl.h2g_ring_size != 0u);
    if (!has_capture) {
        return true;
    }
    if (!validate_audio_ring_span(ctrl.h2g_ring_offset, ctrl.h2g_ring_size, ring_total_size)) {
        return false;
    }
    // Reject any overlap between g2h and h2g rings.
    const uint64_t g_start = ctrl.g2h_ring_offset;
    const uint64_t g_end = g_start + ctrl.g2h_ring_size;
    const uint64_t h_start = ctrl.h2g_ring_offset;
    const uint64_t h_end = h_start + ctrl.h2g_ring_size;
    if (g_start < h_end && h_start < g_end) {
        return false;
    }
    return true;
}

// Converts host WASAPI capture PCM bytes (float32 / int16 / int32, 1..8 ch, 8..192 kHz)
// into 48 kHz stereo S16_LE frames for the h2g capture ring. Fails closed (returns 0)
// on invalid format parameters or truncated buffers without out-of-bounds reads.
[[nodiscard]] inline size_t convert_capture_pcm_to_48k_s16le(
    std::span<const std::byte> src,
    uint32_t src_rate,
    uint16_t src_channels,
    uint16_t src_bits,
    bool src_is_float,
    bool is_silent,
    std::vector<int16_t>& out_stereo_48k) {
    out_stereo_48k.clear();
    if (src_rate < 8000u || src_rate > 192000u || src_channels == 0u || src_channels > 8u) {
        return 0u;
    }
    const bool valid_fmt =
        (src_is_float && src_bits == 32u) ||
        (!src_is_float && (src_bits == 16u || src_bits == 32u));
    if (!valid_fmt) {
        return 0u;
    }

    const size_t bytes_per_sample = static_cast<size_t>(src_bits / 8u);
    const size_t bytes_per_frame = bytes_per_sample * static_cast<size_t>(src_channels);
    if (bytes_per_frame == 0u || src.size() < bytes_per_frame) {
        return 0u;
    }

    const size_t src_frames = src.size() / bytes_per_frame;
    if (src_frames == 0u || src_frames > 65536u) {
        return 0u;
    }

    const uint64_t dst_frames_u64 =
        (static_cast<uint64_t>(src_frames) * QIV_AUDIO_SAMPLE_RATE + (src_rate / 2u)) / src_rate;
    // Fail closed rather than silently truncating extreme upsampled packets beyond 65536 frames.
    if (dst_frames_u64 == 0ULL || dst_frames_u64 > 65536ULL) {
        return 0u;
    }
    const auto dst_frames = static_cast<size_t>(dst_frames_u64);
    out_stereo_48k.resize(dst_frames * QIV_AUDIO_CHANNELS, 0);
    if (is_silent) {
        return dst_frames;
    }

    auto read_sample = [&](size_t frame_idx, uint16_t ch_idx) noexcept -> float {
        const size_t byte_off = frame_idx * bytes_per_frame + static_cast<size_t>(ch_idx) * bytes_per_sample;
        if (src_is_float) {
            float v = 0.0f;
            std::memcpy(&v, src.data() + byte_off, sizeof(float));
            return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
        }
        if (src_bits == 32u) {
            int32_t v = 0;
            std::memcpy(&v, src.data() + byte_off, sizeof(int32_t));
            return static_cast<float>(v) / 2147483648.0f;
        }
        int16_t v = 0;
        std::memcpy(&v, src.data() + byte_off, sizeof(int16_t));
        return static_cast<float>(v) / 32768.0f;
    };

    auto to_s16 = [](float v) noexcept -> int16_t {
        const float clamped = std::clamp(v, -1.0f, 1.0f);
        const float scaled = clamped * 32767.0f;
        return static_cast<int16_t>(std::clamp(scaled, -32768.0f, 32767.0f));
    };

    const uint16_t right_ch = (src_channels >= 2u) ? 1u : 0u;
    if (src_rate == QIV_AUDIO_SAMPLE_RATE) {
        for (size_t f = 0u; f < dst_frames; ++f) {
            out_stereo_48k[f * 2u] = to_s16(read_sample(f, 0u));
            out_stereo_48k[f * 2u + 1u] = to_s16(read_sample(f, right_ch));
        }
        return dst_frames;
    }

    const double step = static_cast<double>(src_rate) / static_cast<double>(QIV_AUDIO_SAMPLE_RATE);
    for (size_t f = 0u; f < dst_frames; ++f) {
        const double pos = static_cast<double>(f) * step;
        const size_t i0 = std::min<size_t>(static_cast<size_t>(pos), src_frames - 1u);
        const size_t i1 = std::min<size_t>(i0 + 1u, src_frames - 1u);
        const float frac = static_cast<float>(pos - static_cast<double>(i0));

        const float l = read_sample(i0, 0u) * (1.0f - frac) + read_sample(i1, 0u) * frac;
        const float r = read_sample(i0, right_ch) * (1.0f - frac) + read_sample(i1, right_ch) * frac;
        out_stereo_48k[f * 2u] = to_s16(l);
        out_stereo_48k[f * 2u + 1u] = to_s16(r);
    }
    return dst_frames;
}

} // namespace qiv::audio

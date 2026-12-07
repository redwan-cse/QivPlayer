// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace qiv::audio {

inline constexpr uint32_t kDefaultSampleRate = 48000u;
inline constexpr uint32_t kDefaultChannels = 2u;
inline constexpr uint32_t kDefaultBytesPerSample = 2u; // S16_LE
inline constexpr size_t kMaxPcmWriteBytes = 1024u * 1024u; // 1 MiB safety cap per write

struct QivAudioConfig {
    uint32_t sample_rate = kDefaultSampleRate;
    uint32_t channels = kDefaultChannels;
    uint32_t bytes_per_sample = kDefaultBytesPerSample;

    [[nodiscard]] constexpr uint32_t frame_bytes() const noexcept {
        return channels * bytes_per_sample;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return sample_rate >= 8000u && sample_rate <= 192000u &&
               (channels == 1u || channels == 2u) &&
               (bytes_per_sample == 2u || bytes_per_sample == 4u);
    }
};

[[nodiscard]] inline bool validate_pcm_buffer(
    const QivAudioConfig& cfg,
    size_t byte_len) noexcept {
    if (!cfg.is_valid() || byte_len == 0u || byte_len > kMaxPcmWriteBytes) {
        return false;
    }
    const uint32_t fb = cfg.frame_bytes();
    return fb > 0u && (byte_len % fb) == 0u;
}

// Host-testable PCM stream writer targeting /dev/qiv_audio (or a mock sink in unit tests).
class QivAudioSink {
public:
    using WriteFn = std::function<int64_t(const uint8_t* data, size_t len)>;

    QivAudioSink(QivAudioConfig cfg, WriteFn write_fn)
        : cfg_(cfg), write_fn_(std::move(write_fn)) {}

    [[nodiscard]] size_t write_pcm(const uint8_t* data, size_t len) {
        if (data == nullptr || !write_fn_ || !validate_pcm_buffer(cfg_, len)) {
            return 0u;
        }
        size_t total = 0u;
        while (total < len) {
            const int64_t rc = write_fn_(data + total, len - total);
            if (rc <= 0) {
                break;
            }
            const size_t n = std::min<size_t>(static_cast<size_t>(rc), len - total);
            total += n;
        }
        if (total > 0u) {
            frames_written_.fetch_add(total / cfg_.frame_bytes(), std::memory_order_relaxed);
        }
        return total;
    }

    [[nodiscard]] uint64_t frames_written() const noexcept {
        return frames_written_.load(std::memory_order_acquire);
    }

    [[nodiscard]] const QivAudioConfig& config() const noexcept { return cfg_; }

private:
    QivAudioConfig cfg_{};
    WriteFn write_fn_;
    std::atomic<uint64_t> frames_written_{0ULL};
};

} // namespace qiv::audio

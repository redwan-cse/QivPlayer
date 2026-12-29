// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <qiv/abi/qiv_audio_abi.h>
#include <qiv/abi/qiv_ring.h>
#include <qiv/audio_capture_util.hpp>
#include <qiv/battery_model.hpp>
#include <qiv/sensor_model.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u) {
        return 0;
    }

    // 1. Fuzz QivAudioControlPage validation with hostile offsets, sizes, and ring total bounds.
    if (size >= sizeof(QivAudioControlPage) / 16u) {
        QivAudioControlPage ctrl{};
        const size_t copy_n = size < sizeof(ctrl) ? size : sizeof(ctrl);
        std::memcpy(&ctrl, data, copy_n);
        uint64_t total = QIV_AUDIO_RING_TOTAL_SIZE;
        if (size >= 8u) {
            std::memcpy(&total, data, sizeof(total));
            total &= 0x1FFFFFu;
        }
        (void)qiv::audio::validate_audio_control_page(ctrl, total);
    }

    // 2. Fuzz SpscRingView::attach + push/pop against guest-corrupted ring header fields.
    alignas(64) std::byte ring_buf[sizeof(QivRingHeader) + 256u]{};
    const size_t hdr_copy = size < sizeof(ring_buf) ? size : sizeof(ring_buf);
    std::memcpy(ring_buf, data, hdr_copy);
    if (auto ring = qiv::abi::SpscRingView::attach(ring_buf, sizeof(ring_buf)); ring.has_value()) {
        std::byte out[64]{};
        (void)ring->pop(out);
        bool doorbell = false;
        const size_t push_n = size < 32u ? size : 32u;
        (void)ring->push(
            std::as_bytes(std::span<const uint8_t>(data, push_n)), doorbell);
        (void)ring->readable_bytes();
        (void)ring->writable_bytes();
    }

    // 3. Fuzz capture PCM conversion/resampling across hostile format descriptors.
    if (size >= 8u) {
        static constexpr uint32_t kRates[] = {0u, 8000u, 16000u, 22050u, 44100u, 48000u, 96000u, 192000u};
        static constexpr uint16_t kBits[] = {0u, 8u, 16u, 24u, 32u, 64u};
        const uint32_t src_rate = kRates[data[0] % 8u];
        const uint16_t src_ch = static_cast<uint16_t>(data[1] % 9u);
        const uint16_t src_bits = kBits[data[2] % 6u];
        const bool is_float = (data[3] & 1u) != 0u;
        const bool is_silent = (data[3] & 2u) != 0u;
        std::vector<int16_t> out_pcm;
        const size_t frames = qiv::audio::convert_capture_pcm_to_48k_s16le(
            std::as_bytes(std::span<const uint8_t>(data + 4u, size - 4u)),
            src_rate,
            src_ch,
            src_bits,
            is_float,
            is_silent,
            out_pcm);
        if (out_pcm.size() != frames * QIV_AUDIO_CHANNELS) {
            __builtin_trap();
        }
    }

    // 4. Fuzz BatteryModel & MemsSensorModel invariants on arbitrary seeds and timestamps.
    if (size >= 16u) {
        uint64_t seed = 0u;
        int64_t t_boot = 0;
        std::memcpy(&seed, data, sizeof(seed));
        std::memcpy(&t_boot, data + 8u, sizeof(t_boot));
        qiv::battery::BatteryModel bm(seed, t_boot);
        int64_t t_now = t_boot;
        if (size >= 24u) {
            std::memcpy(&t_now, data + 16u, sizeof(t_now));
        }
        const auto snap = bm.sample(t_now);
        if (snap.level_pct < 1 || snap.level_pct > 100 ||
            snap.voltage_mv < 3000 || snap.voltage_mv > 4600) {
            __builtin_trap();
        }
        qiv::sensors::MemsSensorModel sm(seed);
        const auto a = sm.sample_accel(static_cast<int32_t>(data[0] % 4u) * 90);
        const auto g = sm.sample_gyro();
        const auto m = sm.sample_magnetometer();
        if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(a.z) ||
            !std::isfinite(g.x) || !std::isfinite(g.y) || !std::isfinite(g.z) ||
            !std::isfinite(m.x) || !std::isfinite(m.y) || !std::isfinite(m.z)) {
            __builtin_trap();
        }
    }

    return 0;
}
